#include "Commands.hpp"
#include "TransferCommand.hpp"
#include "netdisk-cpp/client/FileClient.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/http/FileQuery.hpp"

#include <iostream>
#include <stdexcept>
#include <utility>

#include <boost/cobalt.hpp>
#include <boost/program_options.hpp>

namespace
{
    namespace cobalt = boost::cobalt;
    namespace client = netdisk::client;
    namespace work = netdisk::core::work;
    using netdisk::service::http::fileJson;

    void output(const std::string& data)
    {
        if (!(std::cout << data << std::flush))
            throw std::runtime_error("Cannot write file information");
    }

    auto query(client::FileClient& api, work::WorkManager& workers, std::string secret,
               const std::string& path, bool list, std::stop_token stop) -> cobalt::task<void>
    {
        co_await api.login(std::move(secret));
        if (!list)
        {
            const auto info = co_await api.stat(path);
            output(fileJson(info) + "\n");
            co_return;
        }
        auto consume = [&](std::span<const client::FileInfo> files)
        {
            // A slow output pipe must not keep reading unbounded batches from the server.
            auto write = [files]
            {
                std::string lines;
                for (const auto& file : files)
                {
                    lines += fileJson(file);
                    lines += '\n';
                }
                output(lines);
            };
            return work::run(workers, work::WorkKind::file, write, stop);
        };
        co_await api.list(path, consume);
    }
} // namespace

auto netdisk::tools::runFileCommand(std::vector<std::string> args) -> int
{
    namespace po = boost::program_options;
    const bool list = args.front() == "ls";
    args.erase(args.begin());
    client::ClientOptions options;
    std::string protocol = "http", path = "root", mode = "auto";
    unsigned port = 0;
    po::options_description desc(list ? "netdisk ls [--path PATH] [options]"
                                      : "netdisk stat --path PATH [options]");
    desc.add_options()("help,h",
                       "Show usage")("server", po::value(&options.server_),
                                     "HTTPS origin for login, e.g. https://localhost:8443")(
        "username", po::value(&options.username_), "Account")("password-stdin",
                                                              "Read one password line from stdin")(
        "tls-ca-file", po::value<std::string>(), "Trusted PEM certificates for HTTPS and gRPC")(
        "protocol", po::value(&protocol),
        "http (default) or grpc")("grpc-port", po::value(&port), "gRPC TLS port on the same host")(
        "path", po::value(&path),
        list ? "Remote absolute path or root (default)" : "Remote absolute path")(
        "work-mode", po::value(&mode), "auto, compact, dedicated or shared");
    po::variables_map vm;
    po::store(
        po::command_line_parser(args)
            .options(desc)
            .style(po::command_line_style::default_style & ~po::command_line_style::allow_guessing)
            .run(),
        vm);
    po::notify(vm);
    if (vm.count("help"))
    {
        std::cout << desc << '\n';
        return 0;
    }
    if (path.empty() || (!list && path == "root"))
        throw std::invalid_argument("Specify a remote --path");
    if (options.server_.empty() || options.username_.empty())
        throw std::invalid_argument("Specify --server and --username");
    if (protocol == "grpc")
    {
        if (!port || port > 65535)
            throw std::invalid_argument("Specify a valid --grpc-port");
        options.protocol_ = client::Protocol::grpc;
        options.grpc_port_ = static_cast<std::uint16_t>(port);
    }
    else if (protocol != "http" || vm.count("grpc-port"))
        throw std::invalid_argument("Check --protocol and --grpc-port");

    if (vm.count("tls-ca-file"))
        options.trust_ = netdisk::utils::ssl::TrustStore(vm.at("tls-ca-file").as<std::string>());
    TransferRuntime runtime(options, mode);
    client::FileClient api(options);
    std::cerr << "Signing in to " << options.server_ << " as " << options.username_ << '\n';
    auto secret = password(vm.count("password-stdin") != 0);
    return runtime.run(query(api, runtime.workers_, std::move(secret), path, list, options.stop_));
}
