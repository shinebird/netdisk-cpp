#include "Commands.hpp"
#include "TransferCommand.hpp"
#include "netdisk-cpp/client/DownloadClient.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadSource.hpp"

#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <utility>
#include <vector>

#include <boost/cobalt.hpp>
#include <boost/json.hpp>
#include <boost/program_options.hpp>

namespace
{
    namespace cobalt = boost::cobalt;
    namespace po = boost::program_options;
    namespace json = boost::json;
    namespace fs = std::filesystem;
    namespace client = netdisk::client;
    using netdisk::tools::Display;
    namespace tx = netdisk::service::transfer;

    void output(const client::DownloadResult& r)
    {
        std::cout << json::serialize(json::object{
                         {           "task",                      r.task_},
                         {          "state",                     r.state_},
                         {         "server",                    r.server_},
                         {       "username",                  r.username_},
                         {       "protocol",                  r.protocol_},
                         {       "grpcPort",                 r.grpc_port_},
                         {         "source",                    r.remote_},
                         {           "path",                    r.target_},
                         {       "fileSize",      std::to_string(r.size_)},
                         {"confirmedOffset", std::to_string(r.confirmed_)},
                         {        "version",                   r.version_},
                         {         "sha256",           tx::hex(r.digest_)}
        })
                  << std::endl;
    }

    void outputArchive(const client::DownloadResult& r, const client::ArchiveSelection& archive)
    {
        const auto plan = tx::selectArchive(archive.request_).value();
        json::array sources;
        for (const auto& path : archive.request_.paths_)
            sources.emplace_back(path);
        std::cout << json::serialize(json::object{
                         {   "state",                r.state_},
                         {"protocol",             r.protocol_},
                         {    "path",               r.target_},
                         { "sources",      std::move(sources)},
                         {"fileSize", std::to_string(r.size_)},
                         {  "sha256",      tx::hex(r.digest_)},
                         {  "method",  plan.profile_->method_},
                         {   "codec",   plan.profile_->codec_},
                         {   "level",             plan.level_}
        })
                  << std::endl;
    }
    auto process(client::DownloadClient& api, std::string secret,
                 const std::vector<client::DownloadRequest>& queue, Display& display)
        -> cobalt::task<void>
    {
        co_await api.login(std::move(secret));
        for (const auto& request : queue)
        {
            display = {};
            const auto result = co_await api.execute(request);
            if (request.archive_)
                outputArchive(result, *request.archive_);
            else
                output(result);
        }
    }
} // namespace

auto netdisk::tools::runDownload(std::vector<std::string> args) -> int
{
    std::string command, server, username, protocol, mode = "auto", resume = "auto", task, digest,
                                                     directory, state;
    unsigned port = 0;
    client::ArchiveSelection archive;
    int level{};
    std::vector<std::string> sources;
    po::options_description desc("netdisk download [resume|status|abort|list] [options]");
    desc.add_options()("help,h", "Show usage")("command", po::value(&command), "Operation")(
        "server", po::value(&server), "HTTPS origin for login, e.g. https://localhost:8443")(
        "username", po::value(&username), "Account")("password-stdin",
                                                     "Read one password line from stdin")(
        "protocol", po::value(&protocol),
        "http (default) or grpc")("grpc-port", po::value(&port), "gRPC TLS port on the same host")(
        "source", po::value(&sources)->composing(),
        "Remote absolute path, repeat for multiple inputs")("destination", po::value(&directory),
                                                            "Local directory")(
        "confirmed", "Explicitly allow replacement")("resume-mode", po::value(&resume),
                                                     "auto (default), required or off")(
        "task", po::value(&task), "Local task ID")("sha256", po::value(&digest),
                                                   "Expected SHA-256 hex for one file or archive")(
        "archive", "Stream files and directories into one archive (no resume)")(
        "method", po::value(&archive.request_.method_), "Archive method (default zip)")(
        "codec", po::value(&archive.request_.codec_), "Archive codec")("level", po::value(&level),
                                                                       "Compression level")(
        "name", po::value(&archive.name_), "Local base name without extension (default files)")(
        "state-dir", po::value(&state), "Local client task directory")(
        "work-mode", po::value(&mode), "auto, compact, dedicated or shared");
    if (args.empty() || args.front().starts_with("-"))
        args.insert(args.begin(), "download");
    po::positional_options_description positional;
    positional.add("command", 1);
    po::variables_map vm;
    po::store(
        po::command_line_parser(args)
            .options(desc)
            .positional(positional)
            .style(po::command_line_style::default_style & ~po::command_line_style::allow_guessing)
            .run(),
        vm);
    po::notify(vm);

    if (vm.count("help"))
    {
        std::cout << desc << '\n';
        return 0;
    }
    const bool batch = vm.count("archive") != 0;
    if (!batch &&
        (vm.count("method") || vm.count("codec") || vm.count("level") || vm.count("name")))
        throw std::invalid_argument("Archive options require --archive");
    if (batch && (command != "download" || resume == "required"))
        throw std::invalid_argument(
            "Generated archives cannot be resumed or managed as local tasks");
    client::ClientOptions options;
    options.state_dir_ =
        state.empty() ? stateDirectory("downloads") : fs::absolute(tx::localPath(state));
    if (vm.count("grpc-port") && (!port || port > 65535))
        throw std::invalid_argument("Invalid --grpc-port");
    std::vector<client::DownloadRequest> queue;
    if (command == "download")
    {
        if (sources.empty() || directory.empty() || vm.count("task") ||
            (!batch && vm.count("sha256") && sources.size() != 1))
            throw std::invalid_argument(
                "Specify --source and --destination, --sha256 requires one output");
        const auto expected = vm.count("sha256") ? tx::binary(digest, 32) : std::string{};
        const auto parent = fs::absolute(tx::localPath(directory));
        if (batch)
        {
            archive.request_.paths_ = std::move(sources);
            if (vm.count("level"))
                archive.request_.level_ = level;
            if (!tx::selectArchive(archive.request_))
                throw std::invalid_argument("Unsupported archive method, codec or level");
            queue.push_back(
                {{}, {}, expected, parent, vm.count("confirmed") != 0, std::move(archive)});
        }
        else
            for (const auto& source : sources)
                queue.push_back({source, {}, expected, parent, vm.count("confirmed") != 0});
    }
    else
    {
        if (!sources.empty() || vm.count("destination") || vm.count("sha256") ||
            vm.count("confirmed") || vm.count("resume-mode"))
            throw std::invalid_argument("Creation options cannot change an existing download");
        if (command == "list")
        {
            if (vm.count("task"))
                throw std::invalid_argument("Use status to inspect one task");
            for (const auto& row : client::downloads(options.state_dir_))
                output(row);
            return 0;
        }
        if (command != "resume" && command != "status" && command != "abort")
            throw std::invalid_argument("Unknown operation");
        if (task.empty())
            throw std::invalid_argument("Specify --task");
        auto local = client::downloadStatus(options.state_dir_, task);
        if ((!server.empty() && server != local.server_) ||
            (!username.empty() && username != local.username_))
            throw std::invalid_argument("Task belongs to another server or account");
        if (command == "abort")
        {
            client::abortDownload(options.state_dir_, task);
            local.state_ = "ABORTED";
            output(local);
            return 0;
        }
        if (command == "status")
        {
            output(local);
            return 0;
        }
        server = local.server_;
        username = local.username_;
        if (protocol.empty())
            protocol = local.protocol_;
        if (!port)
            port = local.grpc_port_;
        resume = "required";
        queue.push_back({.task_ = task});
    }
    if (protocol == "grpc")
        options.protocol_ = client::Protocol::grpc;
    else if (!protocol.empty() && protocol != "http")
        throw std::invalid_argument("Invalid protocol");
    if (resume == "required")
        options.mode_ = client::ResumeMode::required;
    else if (resume == "off")
        options.mode_ = client::ResumeMode::off;
    else if (resume != "auto")
        throw std::invalid_argument("Invalid resume mode");
    if (server.empty() || username.empty() || port > 65535 || (vm.count("grpc-port") && !port))
        throw std::invalid_argument("Check --server, --username and --grpc-port");
    options.server_ = server;
    options.username_ = username;
    options.grpc_port_ = static_cast<std::uint16_t>(port);
    Display display;
    options.progress_ = std::ref(display);
    TransferRuntime runtime(options, mode);
    client::DownloadClient api(options, runtime.workers_);
    std::cerr << "Signing in to " << server << " as " << username << '\n';
    auto secret = password(vm.count("password-stdin") != 0);
    return runtime.run(process(api, std::move(secret), queue, display));
}
