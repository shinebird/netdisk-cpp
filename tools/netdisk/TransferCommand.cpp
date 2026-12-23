#include "TransferCommand.hpp"
#include "netdisk-cpp/service/http/ArchiveConflict.hpp"

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <utility>

#include <boost/asio/bind_executor.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/signal_set.hpp>
#include <boost/asio/strand.hpp>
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
    TransferRuntime::TransferRuntime(client::ClientOptions& options, const std::string& mode)
        : workers_(io_.get_executor(), work::WorkOptions{.mode_ = work::parseWorkMode(mode)})
    {
        options.stop_ = stop_.get_token();
    }
    auto TransferRuntime::run(cobalt::task<void> task) -> int
    {
        auto strand = asio::make_strand(io_);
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
        cobalt::spawn(strand, std::move(task),
                      asio::bind_executor(strand,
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
