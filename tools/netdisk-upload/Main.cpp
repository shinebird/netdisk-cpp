#include "netdisk-cpp/client/UploadClient.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadJournal.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadSource.hpp"

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <utility>
#include <vector>

#include <boost/asio/bind_executor.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/signal_set.hpp>
#include <boost/asio/strand.hpp>
#include <boost/cobalt.hpp>
#include <boost/json.hpp>
#include <boost/program_options.hpp>
#include <boost/scope/scope_exit.hpp>

#ifdef _WIN32
    #include <windows.h>
#else
    #include <termios.h>
    #include <unistd.h>
#endif

namespace
{
    namespace asio = boost::asio;
    namespace cobalt = boost::cobalt;
    namespace po = boost::program_options;
    namespace json = boost::json;
    namespace fs = std::filesystem;
    namespace client = netdisk::client;
    namespace work = netdisk::core::work;
    namespace tx = netdisk::service::transfer;
    using client::Action;
    using client::Protocol;
    using client::ResumeMode;

    auto stateDirectory() -> fs::path
    {
#ifdef _WIN32
        if (auto* base = _wgetenv(L"LOCALAPPDATA"))
            return fs::path(base) / "Netdisk" / "uploads";
#else
        if (auto* base = std::getenv("XDG_STATE_HOME"))
            return fs::path(base) / "netdisk" / "uploads";
        if (auto* base = std::getenv("HOME"))
            return fs::path(base) / ".local" / "state" / "netdisk" / "uploads";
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
    void output(const client::Result& r)
    {
        std::cout << json::serialize(json::object{
                         {          "state",                  r.state_},
                         {           "task",                   r.task_},
                         {       "uploadId",              r.upload_id_},
                         {      "directory",              r.directory_},
                         {       "fileName",                   r.name_},
                         {       "fileSize",   std::to_string(r.size_)},
                         {"committedOffset", std::to_string(r.offset_)},
                         {         "sha256",                 r.sha256_},
                         {  "committedAtMs",           r.committed_at_}
        })
                  << std::endl;
    }
    class Display
    {
            using Clock = std::chrono::steady_clock;
            Clock::time_point start_{}, last_{};
            std::uint64_t base_{};
            bool initialized_{};

        public:
            void operator()(const client::Progress& p)
            {
                const auto now = Clock::now();
                if (!initialized_)
                {
                    start_ = now;
                    base_ = p.confirmed_;
                    initialized_ = true;
                }
                if (p.phase_ == "sending" && now - last_ < std::chrono::milliseconds(200))
                    return;
                last_ = now;
                const auto seconds = std::chrono::duration<double>(now - start_).count();
                const auto rate = seconds > 0 && p.sent_ > base_ ? (p.sent_ - base_) / seconds : 0.;
                json::object info{
                    {         "phase",     p.phase_},
                    {          "task",      p.task_},
                    {      "fileName",      p.name_},
                    {          "size",      p.size_},
                    {          "sent",      p.sent_},
                    {     "confirmed", p.confirmed_},
                    {"bytesPerSecond",         rate}
                };
                if (rate > 0 && p.sent_ <= p.size_)
                    info["etaSeconds"] = (p.size_ - p.sent_) / rate;
                std::cerr << json::serialize(info) << '\n';
            }
    };
    auto process(client::UploadClient& api, std::string secret,
                 const std::vector<client::Request>& queue, Display& display) -> cobalt::task<void>
    {
        co_await api.login(std::move(secret));
        for (const auto& req : queue)
        {
            display = {};
            output(co_await api.execute(req));
        }
    }
    auto run(std::vector<std::string> args) -> int
    {
        std::string command, server, username, protocol, mode = "auto", resume = "auto", task, id,
                                                         directory, state;
        unsigned port = 0;
        std::vector<std::string> sources;
        po::options_description desc("netdisk-upload upload|resume|status|abort|list [options]");
        desc.add_options()("help,h", "Show usage")("command", po::value(&command), "Operation")(
            "server", po::value(&server), "HTTPS origin for login, e.g. https://localhost:8443")(
            "username", po::value(&username), "Account")(
            "password-stdin", "Read one password line from stdin")("protocol", po::value(&protocol),
                                                                   "http (default) or grpc")(
            "grpc-port", po::value(&port), "gRPC TLS port on the same host")(
            "source", po::value(&sources)->composing(), "Local file, repeat for multiple files")(
            "destination", po::value(&directory),
            "Remote absolute directory")("confirmed", "Explicitly allow replacement")(
            "resume-mode", po::value(&resume),
            "auto (default), required or off")("task", po::value(&task), "Local task ID")(
            "upload-id", po::value(&id), "Remote upload ID")("state-dir", po::value(&state),
                                                             "Local client task directory")(
            "work-mode", po::value(&mode), "auto, compact, dedicated or shared");
        po::positional_options_description positional;
        positional.add("command", 1);
        po::variables_map vm;
        po::store(po::command_line_parser(args)
                      .options(desc)
                      .positional(positional)
                      .style(po::command_line_style::default_style &
                             ~po::command_line_style::allow_guessing)
                      .run(),
                  vm);
        po::notify(vm);
        if (vm.count("help") || command.empty())
        {
            std::cout << desc << '\n';
            return command.empty() && !vm.count("help") ? 1 : 0;
        }
        client::ClientOptions options;
        options.state_dir_ = state.empty() ? stateDirectory() : fs::absolute(tx::localPath(state));
        tx::UploadJournal journal(options.state_dir_);
        if (command == "list")
        {
            for (const auto& t : journal.list())
            {
                std::cout << json::serialize(json::object{
                                 {     "task",                 t.task_},
                                 { "uploadId",          tx::hex(t.id_)},
                                 {   "server",               t.server_},
                                 { "username",             t.username_},
                                 {   "source",               t.source_},
                                 {"directory",            t.directory_},
                                 { "fileName",                 t.name_},
                                 { "fileSize", std::to_string(t.size_)}
                })
                          << '\n';
            }
            return 0;
        }
        std::vector<client::Request> queue;
        if (command == "upload")
        {
            if (sources.empty() || directory.empty() || !id.empty() || !task.empty())
                throw std::invalid_argument("Specify --source and --destination");
            for (const auto& source : sources)
                queue.push_back({Action::upload,
                                 tx::localPath(source),
                                 directory,
                                 {},
                                 {},
                                 vm.count("confirmed") != 0});
        }
        else
        {
            if (command != "resume" && command != "status" && command != "abort")
                throw std::invalid_argument("Unknown operation");
            if (task.empty() == id.empty() || vm.count("confirmed") || vm.count("resume-mode") ||
                !directory.empty())
                throw std::invalid_argument("Specify --task or --upload-id without creation flags");
            if ((command != "resume" && !sources.empty()) || sources.size() > 1 ||
                (command == "resume" && task.empty() && sources.empty()))
                throw std::invalid_argument("Remote resume requires one original file");
            if (!task.empty())
            {
                auto local = journal.load(task);
                if (server.empty())
                    server = local.server_;
                if (username.empty())
                    username = local.username_;
                if (server != local.server_ || username != local.username_)
                    throw std::invalid_argument("Task belongs to a different account or server");
                if (protocol.empty())
                    protocol = local.protocol_ == Protocol::grpc ? "grpc" : "http";
                if (!port)
                    port = local.grpc_port_;
            }
            auto action = command == "resume"   ? Action::resume
                          : command == "status" ? Action::status
                                                : Action::abort;
            queue.push_back({action,
                             sources.empty() ? fs::path{} : tx::localPath(sources.front()),
                             {},
                             task,
                             id,
                             false});
        }
        if (protocol == "grpc")
            options.protocol_ = Protocol::grpc;
        else if (!protocol.empty() && protocol != "http")
            throw std::invalid_argument("Invalid protocol");
        if (resume == "required")
            options.mode_ = ResumeMode::required;
        else if (resume == "off")
            options.mode_ = ResumeMode::off;
        else if (resume != "auto")
            throw std::invalid_argument("Invalid resume mode");
        if (server.empty() || username.empty() || port > 65535 || (vm.count("grpc-port") && !port))
            throw std::invalid_argument("Check --server, --username and --grpc-port");
        options.server_ = server;
        options.username_ = username;
        options.grpc_port_ = static_cast<std::uint16_t>(port);
        Display display;
        options.progress_ = std::ref(display);
        asio::io_context io{1};
        auto strand = asio::make_strand(io);
        std::stop_source stop;
        options.stop_ = stop.get_token();
        work::WorkOptions settings;
        settings.mode_ = work::parseWorkMode(mode);
        work::WorkManager workers(io.get_executor(), settings);
        client::UploadClient api(options, workers);
        std::cerr << "Signing in to " << server << " as " << username << '\n';
        auto secret = password(vm.count("password-stdin") != 0);
        workers.start();
        asio::signal_set signals(io, SIGINT, SIGTERM);
#ifdef SIGBREAK
        signals.add(SIGBREAK);
#endif
        signals.async_wait(
            [&](boost::system::error_code ec, int)
            {
                if (!ec)
                    stop.request_stop();
            });
        std::exception_ptr error;
        cobalt::this_thread::set_executor(io.get_executor());
        cobalt::spawn(strand, process(api, std::move(secret), queue, display),
                      asio::bind_executor(strand,
                                          [&](std::exception_ptr e)
                                          {
                                              error = e;
                                              signals.cancel();
                                              workers.requestStop();
                                          }));
        io.run();
        if (stop.stop_requested())
            return 130;
        if (error)
            std::rethrow_exception(error);
        return 0;
    }
} // namespace
#ifdef _WIN32
int wmain(int argc, wchar_t** argv)
#else
int main(int argc, char** argv)
#endif
{
    try
    {
        std::vector<std::string> args;
        for (int i = 1; i < argc; i++)
            args.push_back(tx::pathText(fs::path(argv[i])));
        return run(std::move(args));
    }
    catch (const std::exception& e)
    {
        std::cerr << "netdisk-upload: " << e.what() << '\n';
        return 1;
    }
}
