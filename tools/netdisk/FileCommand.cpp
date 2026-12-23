#include "Commands.hpp"
#include "TransferCommand.hpp"
#include "netdisk-cpp/client/FileClient.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/http/FileQuery.hpp"

#include <chrono>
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
    namespace files = netdisk::service::files;
    using netdisk::service::http::fileJson;

    void output(const std::string& data)
    {
        if (!(std::cout << data << std::flush))
            throw std::runtime_error("Cannot write file information");
    }

    auto query(client::FileClient& api, work::WorkManager& workers, std::string secret,
               const std::string& path, const files::QueryOptions& inspection, bool list,
               const files::SearchOptions* search, int& result, std::stop_token stop)
        -> cobalt::task<void>
    {
        co_await api.login(std::move(secret));
        if (!list && !search)
        {
            const auto info = co_await api.stat(path, inspection);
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
        if (!search)
            co_return co_await api.list(path, consume, inspection.inspect_links_);
        auto last = std::chrono::steady_clock::now();
        auto report = [&](const files::SearchProgress& progress)
        {
            const auto now = std::chrono::steady_clock::now();
            if (!progress.end_ && now - last < std::chrono::milliseconds(500))
                return;
            last = now;
            std::cerr << (progress.end_ ? files::searchReason(*progress.end_) : "Searching")
                      << " scanned=" << progress.scanned_ << " matched=" << progress.matched_
                      << " skipped=" << progress.skipped_ << '\n';
        };
        const auto summary = co_await api.search(*search, consume, report);
        report(summary);
        if (summary.skipped_ || summary.end_ != files::SearchEnd::completed)
            result = 2;
    }
} // namespace

auto netdisk::tools::runFileCommand(std::vector<std::string> args) -> int
{
    namespace po = boost::program_options;
    files::SearchOptions search;
    files::QueryOptions inspection;
    std::string type = "all";
    const bool find = args.front() == "find";
    const bool list = args.front() == "ls";
    args.erase(args.begin());
    client::ClientOptions options;
    std::string protocol = "http", path = "root", mode = "auto";
    unsigned port = 0;
    po::options_description desc(find   ? "netdisk find --path PATH --name TEXT [options]"
                                 : list ? "netdisk ls [--path PATH] [options]"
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
    desc.add_options()("inspect-links", po::bool_switch(&inspection.inspect_links_),
                       "Inspect entries without following links");
    if (!list && !find)
        desc.add_options()("same-file-as", po::value<std::string>(),
                           "Compare two regular files by identity (implies --inspect-links)");
    if (find)
    {
        desc.add_options()("name", po::value(&search.name_),
                           "Literal substring of the file or directory name")(
            "type", po::value(&type), "all (default), file, directory, symlink or hardlinked")(
            "recursive", po::bool_switch(&search.recursive_), "Search subdirectories")(
            "case-sensitive", po::bool_switch(&search.case_sensitive_), "Match ASCII letter case")(
            "limit", po::value(&search.limit_), "Maximum results (default 1000, up to 10000)")(
            "max-depth", po::value(&search.max_depth_), "Recursive depth (default 32, up to 64)");
    }
    netdisk::tools::addNetworkOptions(desc);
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
    if (vm.count("same-file-as"))
    {
        inspection.same_file_as_ = vm.at("same-file-as").as<std::string>();
        if (inspection.same_file_as_->empty() || *inspection.same_file_as_ == "root")
            throw std::invalid_argument("Specify a file for --same-file-as");
        inspection.inspect_links_ = true;
    }
    if (path.empty() || (!list && path == "root"))
        throw std::invalid_argument("Specify a remote --path");
    if (find)
    {
        search.path_ = path;
        if (type == "file")
            search.type_ = files::SearchType::file;
        else if (type == "directory")
            search.type_ = files::SearchType::directory;
        else if (type == "symlink")
            search.type_ = files::SearchType::symlink;
        else if (type == "hardlinked")
            search.type_ = files::SearchType::hardlinked;
        else if (type != "all")
            throw std::invalid_argument("Invalid --type");
        search.inspect_links_ =
            inspection.inspect_links_ || type == "symlink" || type == "hardlinked";
        files::validateSearch(search);
    }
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

    netdisk::tools::readNetworkOptions(options, vm);
    if (vm.count("tls-ca-file"))
        options.trust_ = netdisk::utils::ssl::TrustStore(vm.at("tls-ca-file").as<std::string>());
    TransferRuntime runtime(options, mode);

    std::cerr << "Signing in to " << options.server_ << " as " << options.username_ << '\n';
    auto secret = password(vm.count("password-stdin") != 0);
    netdisk::tools::readProxyPassword(options, vm.count("password-stdin") != 0);
    client::FileClient api(options);
    int result = 0;
    const auto status =
        runtime.run(query(api, runtime.workers_, std::move(secret), path, inspection, list,
                          find ? &search : nullptr, result, options.stop_));
    return status ? status : result;
}
