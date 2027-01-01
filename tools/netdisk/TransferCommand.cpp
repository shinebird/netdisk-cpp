#include "TransferCommand.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferResourceManager.hpp"
#include "netdisk-cpp/service/http/ArchiveConflict.hpp"
#include "netdisk-cpp/utils/ssl/HelloRecord.hpp"
#include "netdisk-cpp/utils/string/StringUtils.hpp"

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <utility>

#include <boost/asio/bind_executor.hpp>
#include <boost/asio/experimental/concurrent_channel.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/signal_set.hpp>
#include <boost/cobalt.hpp>
#include <boost/json.hpp>
#include <boost/scope/scope_exit.hpp>

#ifdef _WIN32
    #include <windows.h>
#else
    #include <termios.h>
    #include <unistd.h>
#endif

namespace netdisk::tools
{
    namespace asio = boost::asio;
    namespace json = boost::json;
    namespace cobalt = boost::cobalt;
    namespace fs = std::filesystem;
    namespace work = core::work;
    namespace po = boost::program_options;
    void addNetworkOptions(po::options_description& desc, bool control)
    {
        const std::string prefix = control ? "control-" : "";
        desc.add_options()((prefix + "proxy-type").c_str(), po::value<std::string>(),
                           "Connection proxy: http or socks5")(
            (prefix + "proxy-host").c_str(), po::value<std::string>(), "Connection proxy host")(
            (prefix + "proxy-port").c_str(), po::value<unsigned>(),
            "Connection proxy port")((prefix + "proxy-username").c_str(), po::value<std::string>(),
                                     "SOCKS5 username (password follows account credentials)")(
            (prefix + "tls-hello-record-bytes").c_str(), po::value<unsigned>(),
            "Initial ClientHello record payload limit (0 or 64-16384)");
    }
    void readNetworkOptions(client::ClientOptions& options, const po::variables_map& vm,
                            bool control)
    {
        const std::string prefix = control ? "control-" : "";
        auto& out = options.outbound_;
        auto str = [&](const std::string& k)
        { return vm.count(prefix + k) ? vm.at(prefix + k).as<std::string>() : std::string{}; };
        if (vm.count(prefix + "tls-hello-record-bytes"))
        {
            out.tls_hello_record_bytes_ = vm.at(prefix + "tls-hello-record-bytes").as<unsigned>();
            utils::ssl::validateHelloLimit(out.tls_hello_record_bytes_);
        }
        if (!vm.count(prefix + "proxy-type") && !vm.count(prefix + "proxy-host") &&
            !vm.count(prefix + "proxy-port") && !vm.count(prefix + "proxy-username"))
            return;
        const auto type = str("proxy-type");
        out.host_ = str("proxy-host");
        out.username_ = str("proxy-username");
        const auto port =
            vm.count(prefix + "proxy-port") ? vm.at(prefix + "proxy-port").as<unsigned>() : 0;
        if ((type != "http" && type != "socks5") || out.host_.empty() ||
            out.host_.find_first_of(" /@?#\\\r\n\t") != std::string::npos || !port ||
            port > 65535 ||
            (vm.count(prefix + "proxy-username") &&
             (type != "socks5" || out.username_.empty() || out.username_.size() > 255)))
            throw std::invalid_argument("Invalid proxy configuration");
        using service::generic::network::tcp::ProxyType;
        out.type_ = type == "http" ? ProxyType::http : ProxyType::socks5;
        out.port_ = std::to_string(port);
    }
    void readProxyPassword(client::ClientOptions& options, bool pipe)
    {
        auto& out = options.outbound_;
        if (out.username_.empty())
            return;
        if (!pipe)
            std::cerr << "Connection SOCKS5 ";
        out.password_ = password(pipe);
        if (out.password_.empty() || out.password_.size() > 255)
            throw std::invalid_argument("Invalid SOCKS5 password length");
    }
    auto stateDirectory(const char* name) -> fs::path
    {
#ifdef _WIN32
        if (auto* base = _wgetenv(L"LOCALAPPDATA"))
            return fs::path(base) / "Netdisk" / name;
#else
        if (auto* base = std::getenv("XDG_STATE_HOME"))
            return fs::path(base) / "netdisk" / name;
        if (auto* base = std::getenv("HOME"))
            return fs::path(base) / ".local" / "state" / "netdisk" / name;
#endif
        throw std::runtime_error("Specify --state-dir");
    }
    auto password(bool pipe) -> std::string
    {
        std::string value;
        if (!pipe)
        {
#ifdef _WIN32
            auto console = GetStdHandle(STD_INPUT_HANDLE);
            DWORD mode{};
            if (!GetConsoleMode(console, &mode) ||
                !SetConsoleMode(console, mode & ~ENABLE_ECHO_INPUT))
                throw std::runtime_error("For redirected input use --password-stdin");
            boost::scope::scope_exit restore([&] { SetConsoleMode(console, mode); });
            std::cerr << "Password: ";
            std::wstring wide(4096, L'\0');
            DWORD n{};
            if (!ReadConsoleW(console, wide.data(), static_cast<DWORD>(wide.size()), &n, nullptr) ||
                !n)
                throw std::runtime_error("Password input failed");
            wide.resize(n);
            while (!wide.empty() && (wide.back() == L'\n' || wide.back() == L'\r'))
                wide.pop_back();
            const std::u8string u = fs::path(wide).u8string();
            value.assign(u.begin(), u.end());
#else
            termios old{};
            if (tcgetattr(STDIN_FILENO, &old))
                throw std::runtime_error("For redirected input use --password-stdin");
            auto disabled = old;
            disabled.c_lflag &= ~ECHO;
            if (tcsetattr(STDIN_FILENO, TCSANOW, &disabled))
                throw std::runtime_error("Cannot disable echo");
            boost::scope::scope_exit restore([&] { tcsetattr(STDIN_FILENO, TCSANOW, &old); });
            std::cerr << "Password: ";
            std::getline(std::cin, value);
#endif
            std::cerr << '\n';
        }
        else
            std::getline(std::cin, value);
        if (!value.empty() && value.back() == '\r')
            value.pop_back();
        if (value.empty())
            throw std::runtime_error("Missing password");
        return value;
    }
    void describeDelta(boost::json::object& doc, const repository::FileDeltaRecord& d)
    {
        if (d.enabled_)
            doc["delta"] = boost::json::object{
                {       "version",                             1},
                {      "fallback",                   d.fallback_},
                {   "reusedBytes",     std::to_string(d.reused_)},
                {  "literalBytes",    std::to_string(d.literal_)},
                {"signatureBytes", std::to_string(d.signatures_)}
            };
    }
    void Display::operator()(const client::Progress& p)
    {
        const auto now = Clock::now();
        if (!initialized_)
        {
            start_ = now;
            base_ = p.confirmed_;
            initialized_ = true;
        }
        const bool receiving = p.phase_ == "receiving";
        if ((p.phase_ == "transferring" || p.phase_ == "sending" ||
             (receiving && confirmed_ == p.confirmed_)) &&
            now - last_ < std::chrono::milliseconds(200))
            return;
        last_ = now;
        confirmed_ = p.confirmed_;
        const auto seconds = std::chrono::duration<double>(now - start_).count();
        const auto rate = seconds > 0 && p.sent_ > base_ ? (p.sent_ - base_) / seconds : 0.;
        json::object info{
            {                                           "phase",     p.phase_},
            {                                            "task",      p.task_},
            {                                        "fileName",      p.name_},
            {                                            "size",      p.size_},
            {(receiving || p.extracting_) ? "received" : "sent",      p.sent_},
            {                                       "confirmed", p.confirmed_},
            {                                  "bytesPerSecond",         rate}
        };
        if (p.delta_.enabled_)
        {
            describeDelta(info, p.delta_);
            info["logicalBytes"] = p.sent_;
        }
        if (p.archive_upload_)
        {
            info["currentFile"] = p.name_;
            if (!p.receipt_id_.empty())
                info["receiptId"] = p.receipt_id_;
            if (!p.archive_digest_.empty())
            {
                info["sha256"] = p.archive_digest_;
                info["directoryCount"] = p.directories_;
            }
            info["filesProcessed"] = p.files_;
            info["archiveBytes"] = p.sent_;
            info["sourceBytes"] = p.source_bytes_;
            info.erase("confirmed");
        }
        netdisk::service::http::skipwire::describe(info, p.skipping_, "skipping");
        if (p.compared_)
            info["comparedBytes"] = std::to_string(*p.compared_);
        if (p.extracting_)
        {
            info["currentFile"] = p.name_;
            info["filesStarted"] = p.files_;
            info["archiveBytes"] = p.sent_;
            info["extractedBytes"] = p.source_bytes_;
            info.erase("confirmed");
            info.erase("task");
        }
        if (p.unknown_size_)
            info["size"] = nullptr;
        else if (rate > 0 && p.sent_ <= p.size_)
            info["etaSeconds"] = (p.size_ - p.sent_) / rate;
        std::cerr << json::serialize(info) << '\n';
    }
    namespace
    {
        auto transferWorkers(const std::string& mode, unsigned jobs) -> work::WorkOptions
        {
            work::WorkOptions options{.mode_ = work::parseWorkMode(mode)};
            // All lanes can submit their first file operation before any lane resumes.
            if (jobs > options.general_capacity_)
                options.general_waiting_ =
                    std::max(options.general_waiting_, jobs - options.general_capacity_);
            return options;
        }
    } // namespace

    TransferRuntime::TransferRuntime(client::ClientOptions& options, const std::string& mode,
                                     bool download, unsigned jobs)
        : options_(options), workers_(io_.get_executor(), transferWorkers(mode, jobs))
    {
        options.stop_ = stop_.get_token();
        if (auto rate = options.limit_.value_or(0))
        {
            workers_.transfers_ = std::make_shared<service::transfer::TransferResourceManager>(
                io_.get_executor(), service::transfer::TransferLimits{rate, rate}, options.stop_);
            options.flow_ =
                *workers_.transfers_->open(0, download ? service::transfer::Direction::receive
                                                       : service::transfer::Direction::send);
        }
    }
    TransferRuntime::~TransferRuntime() { options_.flow_ = {}; }

    auto jobCount(const po::variables_map& vm, bool ordinary,
                  const std::vector<std::string>& sources) -> unsigned
    {
        auto count = vm.at("jobs").as<int>();
        if (count < 1 || count > 16 || (count != 1 && !ordinary))
            throw std::invalid_argument("--jobs requires 1 to 16 ordinary file transfers");
        if (count > 1)
        {
            std::vector<std::string_view> names;
            for (const auto& source : sources)
            {
                auto name = std::string_view(source).substr(source.find_last_of("/\\") + 1);
                if (name.empty() ||
                    std::ranges::any_of(names, [&](auto n)
                                        { return netdisk::utils::string::iequalsAscii(n, name); }))
                    throw std::invalid_argument(
                        "Duplicate or invalid destination for parallel transfer");
                names.push_back(name);
            }
        }
        return static_cast<unsigned>(count);
    }

    auto fileReuse(const client::ClientOptions& options, unsigned jobs,
                   service::transfer::Direction /*direction*/) -> client::FileReuse
    {
        return {options.mode_ != client::ResumeMode::required,
                options.mode_ != client::ResumeMode::off, jobs > 1};
    }

    auto TransferRuntime::runJobs(unsigned count, std::size_t size,
                                  std::function<cobalt::task<void>(unsigned, std::size_t)> job)
        -> cobalt::task<void>
    {
        // All lanes execute on this runtime's single application thread.
        asio::experimental::concurrent_channel<void(boost::system::error_code, unsigned)> done(
            io_, count);
        std::size_t next = 0;
        std::exception_ptr failed;
        auto lane = [&](unsigned laneId) -> cobalt::task<void>
        {
            while (!failed && !stop_.stop_requested() && next < size)
            {
                auto index = next++;
                co_await job(laneId, index);
            }
        };
        for (unsigned i = 0; i < count; ++i)
        {
            auto ex = io_.get_executor();
            cobalt::spawn(ex, lane(i),
                          asio::bind_executor(ex,
                                              [&, i](std::exception_ptr error)
                                              {
                                                  if (error && !failed)
                                                      failed = error;
                                                  done.try_send(boost::system::error_code{}, i);
                                              }));
        }
        for (unsigned i = 0; i < count; ++i)
            co_await done.async_receive(cobalt::use_op);
        if (failed)
            std::rethrow_exception(failed);
    }
    auto TransferRuntime::run(cobalt::task<void> task) -> int
    {
        auto executor = io_.get_executor();
        workers_.start();
        asio::signal_set signals(io_, SIGINT, SIGTERM);
#ifdef SIGBREAK
        signals.add(SIGBREAK);
#endif
        signals.async_wait(
            [&](boost::system::error_code ec, int)
            {
                if (!ec)
                    stop_.request_stop();
            });
        std::exception_ptr error;
        cobalt::this_thread::set_executor(io_.get_executor());
        cobalt::spawn(executor, std::move(task),
                      asio::bind_executor(executor,
                                          [&](std::exception_ptr e)
                                          {
                                              error = e;
                                              signals.cancel();
                                              workers_.requestStop();
                                          }));
        io_.run();
        if (stop_.stop_requested())
            return 130;
        if (error)
            std::rethrow_exception(error);
        return 0;
    }

} // namespace netdisk::tools
