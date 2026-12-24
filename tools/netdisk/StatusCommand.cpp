#include "Commands.hpp"
#include "TransferCommand.hpp"
#include "netdisk-cpp/client/ServerStatusClient.hpp"
#include "netdisk-cpp/service/http/ServerStatus.hpp"

#include <charconv>
#include <format>
#include <iostream>

namespace netdisk::tools
{
    namespace
    {
        void printStatus(const service::runtime::ServerStatus& s)
        {
            const auto& w = s.work_;
            const auto& t = s.transfer_;
            const auto& l = t.limits_;
            const auto cpu = w.cpu_busy_ ? std::format("{:.2f}%", *w.cpu_busy_ / 100.0) : "N/A";
            std::cout << std::format(
                "Sample {}   uptime {}s   CPU {}   mode {}   last change {}   cooldown {}s\n",
                s.sequence_, s.uptime_ms_ / 1000, cpu, core::work::modeName(w.mode_),
                w.last_adjustment_, w.cooldown_seconds_);
            std::cout << "Pool        Threads/target  Running  Queued  Waiting   Avg ms   Max ms   "
                         "Rejected\n";
            auto pool = [](std::string_view name, const core::work::PoolStatistics& p)
            {
                std::cout << std::format(
                    "{:<12} {:>4}/{:<6} {:>7} {:>7} {:>8} {:>8.2f} {:>8.2f} {:>10}\n", name,
                    p.threads_, p.target_, p.running_, p.queued_, p.waiting_,
                    p.averageWait().count() / 1e6, p.max_wait_.count() / 1e6, p.rejected_);
            };
            pool("General", w.general_);
            pool("Archive", w.archive_);
            pool("Upload", w.upload_);
            pool("Extraction", w.extraction_);
            pool("Login", w.login_);
            auto limit = [](std::uint64_t n)
            { return n ? std::to_string(n) : std::string("unlimited"); };
            std::cout << std::format(
                "Sending {}/{}   receiving {}/{}   per user {}   rejected (send/receive/user) "
                "{}/{}/{}\n"
                "Rate limits (B/s)   send {}   receive {}   per user send {}   receive {}\n",
                t.sending_, limit(l.sending_), t.receiving_, limit(l.receiving_),
                limit(l.per_user_), t.rejected_send_, t.rejected_receive_, t.rejected_user_,
                limit(l.send_), limit(l.receive_), limit(l.user_send_), limit(l.user_receive_));
        }
    } // namespace

    auto runStatus(std::vector<std::string> args) -> int
    {
        namespace po = boost::program_options;
        client::ClientOptions options;
        client::StatusOptions mode;
        std::string protocol = "http", watch = "websocket";
        unsigned port{};
        po::options_description desc(
            "netdisk status --server HTTPS_ORIGIN --username ADMIN [--watch] [--json]");
        desc.add_options()("help,h", "Show usage")("server", po::value(&options.server_),
                                                   "HTTPS origin")(
            "username", po::value(&options.username_),
            "Administrator account")("protocol", po::value(&protocol), "http (default) or grpc")(
            "grpc-port", po::value(&port), "gRPC TLS port")("watch", po::bool_switch(&mode.watch_),
                                                            "Observe until interrupted")(
            "watch-mode", po::value(&watch), "websocket (default) or poll")(
            "count", po::value<std::string>(), "Stop after N samples")(
            "json", "Print JSON, one object per sample")("tls-ca-file", po::value<std::string>(),
                                                         "Trusted PEM certificates")(
            "password-stdin", "Read account and optional proxy password from stdin");
        addNetworkOptions(desc);
        po::variables_map vm;
        po::store(po::command_line_parser(args)
                      .options(desc)
                      .style(po::command_line_style::default_style &
                             ~po::command_line_style::allow_guessing)
                      .run(),
                  vm);
        po::notify(vm);
        if (vm.count("help"))
        {
            std::cout << desc << '\n';
            return 0;
        }
        if (options.server_.empty() || options.username_.empty())
            throw std::invalid_argument("Specify --server and --username");
        if (!mode.watch_ && (vm.count("count") || vm.count("watch-mode")))
            throw std::invalid_argument("--count and --watch-mode require --watch");
        if (watch != "websocket" && watch != "poll")
            throw std::invalid_argument("Check --watch-mode");
        mode.poll_ = watch == "poll";
        if (vm.count("count"))
        {
            const auto& text = vm["count"].as<std::string>();
            auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), mode.count_);
            if (ec != std::errc{} || end != text.data() + text.size() || !mode.count_)
                throw std::invalid_argument("Expected positive --count");
        }
        if (protocol == "grpc" && port && port <= 65535)
        {
            options.grpc_port_ = static_cast<std::uint16_t>(port);
            options.protocol_ = client::Protocol::grpc;
        }
        else if (protocol != "http" || vm.count("grpc-port"))
            throw std::invalid_argument("Check protocol and gRPC port");
        if (vm.count("tls-ca-file"))
            options.trust_ = utils::ssl::TrustStore(vm["tls-ca-file"].as<std::string>());
        readNetworkOptions(options, vm);
        const bool pipe = vm.count("password-stdin");
        auto secret = password(pipe);
        readProxyPassword(options, pipe);
        TransferRuntime runtime(options, "compact");
        auto show = [json = vm.count("json") != 0](const service::runtime::ServerStatus& s)
        {
            if (json)
                std::cout << boost::json::serialize(service::http::status_wire::encode(s)) << '\n';
            else
                printStatus(s);
            if (!std::cout.flush())
                throw std::runtime_error("Cannot write server status");
        };
        return runtime.run(client::serverStatus(options, std::move(secret), mode, show));
    }
} // namespace netdisk::tools
