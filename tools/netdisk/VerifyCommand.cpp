#include "Commands.hpp"
#include "TransferCommand.hpp"
#include "netdisk-cpp/client/IntegrityClient.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/http/Integrity.hpp"

#include <iostream>

namespace netdisk::tools
{
    auto runVerify(std::vector<std::string> args) -> int
    {
        namespace po = boost::program_options;
        namespace ig = service::integrity;
        ig::Request q;
        client::ClientOptions control, peer;
        std::string mode, work = "auto", links = "strict", protocol = "http", remote = "http";
        unsigned port{}, peer_port{};
        po::options_description desc(
            "netdisk verify --mode MODE --source PATH (--destination PATH | --sha256 HEX)");
        desc.add_options()("help,h", "Show usage")(
            "mode", po::value(&mode), "local, local-server, server-local, server or server-peer")(
            "source", po::value(&q.source_), "Absolute source file or directory")(
            "destination", po::value(&q.destination_), "Exact absolute destination root")(
            "sha256", po::value<std::string>(), "Expected file SHA-256 (64 hex characters)")(
            "ignore-extra", po::bool_switch(&q.ignore_extra_), "Report extra entries as warnings")(
            "hard-links", po::value(&links), "strict (default) or content")(
            "report-limit", po::value(&q.limit_), "Issue samples, 0-1000 (default 100)")(
            "work-mode", po::value(&work), "auto, dedicated, compact or shared")(
            "server", po::value(&control.server_),
            "HTTPS login origin")("username", po::value(&control.username_), "Account")(
            "protocol", po::value(&protocol),
            "http (default) or grpc")("grpc-port", po::value(&port), "gRPC TLS port")(
            "peer", po::value(&peer.server_), "Second HTTPS login origin (server-peer)")(
            "peer-username", po::value(&peer.username_),
            "Peer account")("peer-protocol", po::value(&remote), "http (default) or grpc")(
            "peer-grpc-port", po::value(&peer_port), "Peer gRPC TLS port")(
            "tls-ca-file", po::value<std::string>(), "Trusted PEM certificates")(
            "password-stdin", "Read account, peer and optional proxy passwords in order");
        addNetworkOptions(desc);
        addNetworkOptions(desc, true);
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
        bool local = mode == "local", both = mode == "server-peer", run = mode == "server" || both;
        if (!local && !run && mode != "server-local" && mode != "local-server")
            throw std::invalid_argument("Check --mode");
        if (vm.count("destination") + vm.count("sha256") != 1 ||
            ((!local && mode != "server") && vm.count("sha256")))
            throw std::invalid_argument("Specify --destination or a single-file --sha256");
        if (vm.count("sha256"))
            q.expected_ = service::transfer::binary(vm.at("sha256").as<std::string>(), 32);
        if (links != "content" && links != "strict")
            throw std::invalid_argument("Check --hard-links");
        q.content_only_ = links == "content";
        q.validate();
        for (auto& [name, value] : vm)
        {
            if (!both && (name.starts_with("peer") || name.starts_with("control-")))
                throw std::invalid_argument("Peer and control options require server-peer");
            if (local && (name == "username" || name == "server" || name == "protocol" ||
                          name == "grpc-port" || name.starts_with("tls-") ||
                          name.starts_with("proxy-") || name == "password-stdin"))
                throw std::invalid_argument("Local verification does not use network options");
        }
        auto configure = [&](client::ClientOptions& opt, const std::string& proto, unsigned n,
                             bool explicit_port)
        {
            if (opt.server_.empty() || opt.username_.empty())
                throw std::invalid_argument("Specify server and account");
            if (proto == "grpc" && n && n <= 65535)
            {
                opt.protocol_ = client::Protocol::grpc;
                opt.grpc_port_ = static_cast<std::uint16_t>(n);
            }
            else if (proto != "http" || explicit_port)
                throw std::invalid_argument("Check protocol and gRPC port");
        };
        if (!local)
        {
            configure(control, protocol, port, vm.count("grpc-port"));
            if (vm.count("tls-ca-file"))
                control.trust_ = utils::ssl::TrustStore(vm.at("tls-ca-file").as<std::string>());
            readNetworkOptions(control, vm, both);
            if (both)
            {
                configure(peer, remote, peer_port, vm.count("peer-grpc-port"));
                readNetworkOptions(peer, vm);
                peer.trust_ = control.trust_;
            }
        }
        TransferRuntime runtime(control, work);
        auto last = std::chrono::steady_clock::now();
        ig::Context c{
            runtime.workers_, control.stop_, [&](std::string_view phase, const ig::Counts& progress)
            {
                auto now = std::chrono::steady_clock::now();
                if (now - last < std::chrono::milliseconds(500))
                    return;
                last = now;
                std::cerr << phase
                          << " entries=" << progress.source_entries_ + progress.destination_entries_
                          << " hashed="
                          << progress.source_hashed_bytes_ + progress.destination_hashed_bytes_
                          << '\n';
            }};
        int result{};
        if (local)
            result = runtime.run(ig::verify(c, q));
        else
        {
            const bool pipe = vm.count("password-stdin");
            if (!pipe)
                std::cerr << "Signing in to " << control.server_ << '\n';
            auto secret = password(pipe);
            std::string other;
            if (both)
            {
                if (!pipe)
                    std::cerr << "Signing in to " << peer.server_ << '\n';
                other = password(pipe);
                peer.stop_ = control.stop_;
                readProxyPassword(peer, pipe);
            }
            readProxyPassword(control, pipe);
            result = runtime.run(client::verifyIntegrity(
                c, q, control, std::move(secret), run, mode == "server-local",
                both ? &peer : nullptr, std::move(other), vm.count("tls-hello-record-bytes")));
        }
        if (result)
            return result;
        if (!(std::cout << boost::json::serialize(service::http::integrity_wire::encode(c.report_))
                        << '\n'
                        << std::flush))
            throw std::runtime_error("Cannot write verification report");
        return c.report_.errors_ ? 2 : c.report_.differences_ ? 1 : 0;
    }
} // namespace netdisk::tools
