#include "Commands.hpp"
#include "TransferCommand.hpp"
#include "netdisk-cpp/client/TransferTaskClient.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/http/TaskMessage.hpp"

#include <chrono>
#include <iostream>
#include <stdexcept>
#include <utility>

#include <boost/cobalt.hpp>
#include <boost/json.hpp>
#include <boost/program_options.hpp>

namespace
{
    namespace client = netdisk::client;
    namespace tx = netdisk::service::transfer;
    namespace cobalt = boost::cobalt;
    namespace json = boost::json;
    using netdisk::service::http::taskMessage;

    void output(const client::TaskSnapshot& task)
    {
        if (!(std::cout << json::serialize(taskMessage(task)) << std::endl))
            throw std::runtime_error("Cannot write task snapshot");
    }

    auto watch(client::TransferTaskClient& api, client::TaskSnapshot item, client::WatchMode mode)
        -> cobalt::task<int>
    {
        using Clock = std::chrono::steady_clock;
        auto last = Clock::now();
        std::uint64_t previous{};
        auto report = [&](const client::TaskSnapshot& update, bool reset)
        {
            const auto now = Clock::now();
            const auto seconds = std::chrono::duration<double>(now - last).count();
            auto message = taskMessage(update);
            message["bytesPerSecond"] =
                !reset && seconds > 0 ? (update.transferred_ - previous) / seconds : 0.;
            std::cerr << json::serialize(message) << '\n';
            last = now;
            previous = update.transferred_;
        };
        const auto id = item.id_;
        client::TaskSnapshot result;
        try
        {
            result = co_await api.watch(std::move(item), report, mode);
        }
        catch (...)
        {
            std::cerr << "Observation interrupted. The task may still be running. "
                         "Check with netdisk task status --task "
                      << id << " and the original server options.\n";
            throw;
        }
        output(result);
        if (result.progress_incomplete_)
            std::cerr << "Progress is incomplete. Check the destination before retrying.\n";
        if (result.state_ == tx::TaskState::uncertain)
        {
            std::cerr << "Check destination before retrying this transfer.\n";
            co_return 2;
        }
        co_return result.state_ == tx::TaskState::succeeded ? 0 : 1;
    }

    struct Command
    {
            std::string action_, id_, password_;
            client::ExtractionOptions extraction_;
            client::PeerArchiveOptions peer_;
            std::string expected_;
            bool wait_{}, watch_list_{};
            client::WatchMode watch_mode_{client::WatchMode::automatic};
    };

    auto run(client::TransferTaskClient& api, Command& cmd, int& code) -> cobalt::task<void>
    {
        co_await api.login(std::move(cmd.password_));
        if (cmd.action_ == "list")
        {
            if (cmd.watch_list_)
            {
                std::uint64_t sequence{};
                auto report = [&](const client::TaskListUpdate& update)
                {
                    if (update.snapshot_)
                        sequence = 0;
                    auto message = netdisk::service::http::taskListMessage(update, ++sequence);
                    if (!(std::cout << json::serialize(message) << std::endl))
                        throw std::runtime_error("Cannot write task list update");
                };
                co_return co_await api.watchList(report, cmd.watch_mode_);
            }
            const auto tasks = co_await api.list();
            for (const auto& task : tasks)
                output(task);
            co_return;
        }
        client::TaskSnapshot item;
        if (cmd.action_ == "verify")
        {
            item = co_await api.verify(cmd.id_, std::move(cmd.peer_));
            code = item.state_ == tx::TaskState::succeeded   ? 0
                   : item.state_ == tx::TaskState::uncertain ? 2
                                                             : 1;
        }
        else if (cmd.action_ == "upload")
            item = co_await api.startUpload(std::move(cmd.peer_));
        else if (cmd.action_ == "extract" && !cmd.peer_.peer_.empty())
            item = co_await api.startPull(std::move(cmd.peer_), std::move(cmd.expected_));
        else if (cmd.action_ == "extract")
            item = co_await api.startExtraction(std::move(cmd.extraction_));
        else if (cmd.action_ == "stop")
            item = co_await api.stop(cmd.id_);
        else
            item = co_await api.status(cmd.id_);
        if (cmd.wait_ || cmd.action_ == "watch")
            code = co_await watch(api, std::move(item), cmd.watch_mode_);
        else
            output(item);
    }
} // namespace

auto netdisk::tools::runTaskCommand(std::vector<std::string> args) -> int
{
    namespace po = boost::program_options;
    if (args.empty() || args.front() == "--help" || args.front() == "-h")
    {
        std::cout << "Usage: netdisk task upload|extract|list|status|watch|stop|verify [options]\n"
                     "Use netdisk task COMMAND --help for details. Paths belong to the servers.\n"
                     "Ctrl+C exits the local command only. Use stop to cancel a remote task.\n";
        return args.empty() ? 1 : 0;
    }
    Command cmd;
    cmd.action_ = args.front();
    args.erase(args.begin());
    const bool upload = cmd.action_ == "upload";
    const bool create = upload || cmd.action_ == "extract";
    const bool reference = cmd.action_ == "verify" || cmd.action_ == "watch" ||
                           cmd.action_ == "status" || cmd.action_ == "stop";
    if (!create && !reference && cmd.action_ != "list")
        throw std::invalid_argument("Unknown task command");
    client::ClientOptions options;
    auto& peer = cmd.peer_;
    auto& proxy = upload ? peer.proxy_ : cmd.extraction_.proxy_;
    std::string protocol = "http", mode = "auto";
    std::string peer_protocol = "http";
    unsigned port{}, proxy_port{}, peer_port{};
    int level{};
    po::options_description desc("netdisk task " + cmd.action_ + " [options]");
    desc.add_options()("help,h", "Show usage")("server", po::value(&options.server_),
                                               "Executing server HTTPS origin")(
        "username", po::value(&options.username_), "Executing server account")(
        "password-stdin", "Read passwords in order: server, peer, authenticated SOCKS5 proxy")(
        "tls-ca-file", po::value<std::string>(), "Trusted PEM certificates for HTTPS and gRPC")(
        "protocol", po::value(&protocol), "Control protocol: http (default) or grpc")(
        "grpc-port", po::value(&port), "gRPC TLS port on --server")(
        "work-mode", po::value(&mode), "auto, compact, dedicated or shared");
    if (cmd.action_ == "list")
        desc.add_options()("watch", po::bool_switch(&cmd.watch_list_),
                           "Stream task list changes as JSON Lines until interrupted");
    if (create || cmd.action_ == "watch" || cmd.action_ == "list")
        desc.add_options()(
            "watch-mode", po::value<std::string>(),
            "Progress with watch, list --watch or --wait: auto (default), wss or poll");
    if (reference)
        desc.add_options()("task", po::value(&cmd.id_), "32 lowercase hex digits");
    if (cmd.action_ == "verify")
        desc.add_options()("peer", po::value(&peer.peer_),
                           "Original receiving server HTTPS origin")(
            "peer-username", po::value(&peer.username_), "Original peer account");
    if (create)
    {
        desc.add_options()("directory",
                           po::value(upload ? &peer.directory_ : &cmd.extraction_.directory_),
                           "Destination directory on receiving server")(
            "wait", "Wait for completion. Interrupting detaches without stopping the task")(
            "proxy-type", po::value(&proxy.type_), "http or socks5 on the server data path")(
            "proxy-host", po::value(&proxy.host_),
            "Proxy host")("proxy-port", po::value(&proxy_port),
                          "Proxy port")("proxy-username", po::value(&proxy.username_),
                                        "SOCKS5 username (also read proxy password)");
        desc.add_options()(
            "source", po::value(&peer.sources_)->composing(),
            upload ? "File or directory on --server (repeatable)"
                   : "Local archive, HTTP(S) URL or path on --peer (repeatable with --peer)")(
            "peer", po::value(&peer.peer_), "Peer server HTTPS origin")(
            "peer-username", po::value(&peer.username_),
            "Peer account")("peer-protocol", po::value(&peer_protocol),
                            "Server-to-server data protocol: http (HTTPS, default) or grpc")(
            "peer-grpc-port", po::value(&peer_port), "Peer gRPC TLS port (direct only)")(
            "confirmed", "Allow replacement on verified HTTPS or gRPC upload or peer extraction")(
            "method", po::value(&peer.method_), "Archive method (default zip)")(
            "codec", po::value(&peer.codec_), "Archive codec")("level", po::value(&level),
                                                               "Compression level");
        if (upload)
            desc.add_options()("https-mode", po::value<std::string>(),
                               "HTTPS upload: verified (direct, with receipt), legacy (default) or "
                               "java (original Java server). Legacy and Java may overwrite");
        else
            desc.add_options()("sha256", po::value<std::string>(),
                               "Expected SHA-256 of the archive from --peer")(
                "source-stdin", "Read one source line after passwords, e.g. a private URL");
    }
    po::variables_map vm;
    try
    {
        po::store(po::command_line_parser(args)
                      .options(desc)
                      .style(po::command_line_style::default_style &
                             ~po::command_line_style::allow_guessing)
                      .run(),
                  vm);
        po::notify(vm);
    }
    catch (const po::error&)
    {
        throw std::invalid_argument("Invalid task options. See netdisk task " + cmd.action_ +
                                    " --help");
    }
    if (vm.count("help"))
    {
        std::cout << desc << '\n';
        return 0;
    }
    if (vm.count("watch-mode"))
    {
        if (cmd.action_ == "list" && !cmd.watch_list_)
            throw std::invalid_argument("--watch-mode requires list --watch");
        if (create && !vm.count("wait"))
            throw std::invalid_argument("--watch-mode requires watch or --wait");
        const auto& value = vm.at("watch-mode").as<std::string>();
        if (value == "poll")
            cmd.watch_mode_ = client::WatchMode::poll;
        else if (value == "wss")
            cmd.watch_mode_ = client::WatchMode::wss;
        else if (value != "auto")
            throw std::invalid_argument("Expected --watch-mode auto, wss or poll");
    }
    if (options.server_.empty() || options.username_.empty())
        throw std::invalid_argument("Specify --server and --username");
    if (protocol == "grpc" && port && port <= 65535)
    {
        options.protocol_ = client::Protocol::grpc;
        options.grpc_port_ = static_cast<std::uint16_t>(port);
    }
    else if (protocol != "http" || vm.count("grpc-port"))
        throw std::invalid_argument("Check --protocol and --grpc-port");
    if (cmd.action_ == "verify" && (peer.peer_.empty() || peer.username_.empty()))
        throw std::invalid_argument("Specify --peer and --peer-username");
    if (reference && !tx::validTaskId(cmd.id_))
        throw std::invalid_argument("Specify a valid --task");
    if (create)
    {
        if (!vm.count("directory") ||
            (upload ? peer.directory_ : cmd.extraction_.directory_).empty())
            throw std::invalid_argument("Specify --directory");
        if (vm.count("source") + vm.count("source-stdin") != 1)
            throw std::invalid_argument("Specify one source option");
        const bool pull = !upload && vm.count("peer");
        if ((upload || pull) && (peer.peer_.empty() || peer.username_.empty()))
            throw std::invalid_argument("Specify --peer and --peer-username");
        if (pull)
        {
            if (vm.count("source-stdin") || vm.count("proxy-type") || vm.count("proxy-host") ||
                vm.count("proxy-port") || vm.count("proxy-username"))
                throw std::invalid_argument(
                    "Archive pull requires --source and a direct connection");
            peer.directory_ = std::move(cmd.extraction_.directory_);
            peer.confirmed_ = vm.count("confirmed") != 0;
            if (vm.count("sha256"))
                cmd.expected_ = tx::binary(vm.at("sha256").as<std::string>(), 32);
        }
        else if (!upload)
        {
            if (vm.count("peer-username") || vm.count("peer-protocol") ||
                vm.count("peer-grpc-port") || vm.count("method") || vm.count("codec") ||
                vm.count("level") || vm.count("confirmed") || vm.count("sha256") ||
                peer.sources_.size() > 1)
                throw std::invalid_argument("Multiple paths and archive options require --peer");
            if (!peer.sources_.empty())
                cmd.extraction_.source_ = std::move(peer.sources_.front());
        }
        if (vm.count("level"))
            peer.level_ = level;
        if (vm.count("proxy-type") || vm.count("proxy-host") || vm.count("proxy-port") ||
            vm.count("proxy-username"))
        {
            if (proxy.host_.empty() || !proxy_port || proxy_port > 65535 ||
                (proxy.type_ != "http" && proxy.type_ != "socks5") ||
                (vm.count("proxy-username") &&
                 (proxy.type_ != "socks5" || proxy.username_.empty())))
                throw std::invalid_argument("Check proxy options");
            proxy.port_ = static_cast<std::uint16_t>(proxy_port);
        }
        if (vm.count("https-mode"))
        {
            const auto& https = vm.at("https-mode").as<std::string>();
            if (peer_protocol != "http" ||
                (https != "verified" && https != "legacy" && https != "java"))
                throw std::invalid_argument(
                    "Expected --https-mode verified, legacy or java with HTTPS");
            peer.verified_https_ = https == "verified";
            peer.java_compatible_ = https == "java";
        }
        if (peer.verified_https_)
        {
            if (vm.count("peer-grpc-port") || !proxy.type_.empty())
                throw std::invalid_argument("Verified HTTPS upload requires a direct HTTPS target");
            peer.confirmed_ = vm.count("confirmed") != 0;
        }
        else if (peer_protocol == "grpc" && peer_port && peer_port <= 65535 && proxy.type_.empty())
        {
            peer.peer_protocol_ = tx::PeerProtocol::grpc;
            peer.peer_grpc_port_ = static_cast<std::uint16_t>(peer_port);
            peer.confirmed_ = vm.count("confirmed") != 0;
        }
        else if (peer_protocol != "http" || vm.count("peer-grpc-port") ||
                 (!pull && vm.count("confirmed")))
            throw std::invalid_argument(
                "Check --peer-protocol, --peer-grpc-port, --confirmed and proxy options");
        cmd.wait_ = vm.count("wait") != 0;
    }
    options.progress_ = [](const client::Progress& p)
    {
        std::cerr << json::serialize(json::object{
                         { "phase", p.phase_},
                         {"taskId",  p.task_}
        })
                  << std::endl;
    };
    if (vm.count("tls-ca-file"))
        options.trust_ = netdisk::utils::ssl::TrustStore(vm.at("tls-ca-file").as<std::string>());
    TransferRuntime runtime(options, mode);
    client::TransferTaskClient api(options);
    const bool pipe = vm.count("password-stdin") != 0;
    if (!pipe)
        std::cerr << "Executing server ";
    cmd.password_ = password(pipe);
    if (upload || !peer.peer_.empty())
    {
        if (!pipe)
            std::cerr << (upload || cmd.action_ == "verify" ? "Receiving server "
                                                            : "Source server ");
        peer.password_ = password(pipe);
    }
    if (!proxy.username_.empty())
    {
        if (!pipe)
            std::cerr << "SOCKS5 ";
        proxy.password_ = password(pipe);
    }
    if (vm.count("source-stdin"))
    {
        if (!pipe)
            std::cerr << "Archive source ";
        cmd.extraction_.source_ = password(pipe);
    }
    int code = 0;
    try
    {
        const int rc = runtime.run(run(api, cmd, code));
        return rc ? rc : code;
    }
    catch (const client::UnconfirmedTask& error)
    {
        std::cerr << error.what() << '\n';
        return 2;
    }
}
