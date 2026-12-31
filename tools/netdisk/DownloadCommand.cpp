#include "ArchiveLinkOptions.hpp"
#include "ArchiveResume.hpp"
#include "Commands.hpp"
#include "Preflight.hpp"
#include "TransferCommand.hpp"
#include "netdisk-cpp/client/ArchivePreflight.hpp"
#include "netdisk-cpp/client/DeltaPreflight.hpp"
#include "netdisk-cpp/client/DownloadClient.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferLimits.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadSource.hpp"
#include "netdisk-cpp/service/http/ArchiveConflict.hpp"
#include "netdisk-cpp/service/http/ArchiveLinks.hpp"
#include "netdisk-cpp/service/http/ArchivePreflight.hpp"

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/algorithm/string/predicate.hpp>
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
        json::object doc{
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
        };
        netdisk::tools::describeDelta(doc, r.delta_);
        std::cout << json::serialize(doc) << std::endl;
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
    auto isLink(const std::string& value) -> bool
    {
        return boost::istarts_with(value, "http://") || boost::istarts_with(value, "https://");
    }

    void outputExtraction(const client::ExtractionResult& r, const client::DownloadRequest& request,
                          std::size_t index, std::string_view protocol)
    {
        json::object result{
            {         "state",                        "EXTRACTED"},
            {   "sourceIndex",                              index},
            {          "path", tx::pathText(request.destination_)},
            {        "format",                          r.format_},
            {        "filter",                          r.filter_},
            {   "archiveSize",    std::to_string(r.archive_size_)},
            { "extractedSize",  std::to_string(r.extracted_size_)},
            {     "fileCount",           std::to_string(r.files_)},
            {"directoryCount",     std::to_string(r.directories_)},
            {        "sha256",                          r.sha256_}
        };
        result["protocol"] = protocol;
        netdisk::service::http::linkwire::describe(result, r.links_);
        netdisk::service::http::skipwire::describe(result, r.skipped_);
        if (r.incremental_)
            result["incremental"] = netdisk::service::http::encodeIncremental(*r.incremental_);
        result["sha256Verified"] = !request.expected_.empty();
        std::cout << json::serialize(result) << std::endl;
    }

    auto extractUrls(const client::ClientOptions& options,
                     netdisk::core::work::WorkManager& workers,
                     const std::vector<client::DownloadRequest>& queue, Display& display)
        -> cobalt::task<void>
    {
        std::size_t index{};
        for (const auto& request : queue)
        {
            display = {};
            std::cerr << "Extracting URL " << ++index << " of " << queue.size() << '\n';
            const auto result = co_await client::extractUrl(options, workers, request);
            outputExtraction(result, request, index,
                             boost::istarts_with(request.source_, "https:") ? "https" : "http");
        }
    }

    auto process(client::DownloadClient& api, std::string secret, bool extract,
                 client::Protocol protocol, const std::vector<client::DownloadRequest>& queue,
                 Display& display) -> cobalt::task<void>
    {
        co_await api.login(std::move(secret));
        for (const auto& request : queue)
        {
            display = {};
            if (extract)
            {
                const auto result = co_await api.extract(request);
                std::string_view proto_name = "http";
                if (protocol == client::Protocol::grpc)
                    proto_name = "grpc";
                else if (protocol == client::Protocol::http3)
                    proto_name = "http3";
                else if (protocol == client::Protocol::http3_auto)
                    proto_name = "http3-auto";
                outputExtraction(result, request, 1, proto_name);
                continue;
            }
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
    unsigned http3_port = 0;
    std::size_t http3_max_packet = 1452UZ;
    std::string http3_uso = "auto";
    client::ArchiveSelection archive;
    int level{};
    std::vector<std::string> sources;
    po::options_description desc("netdisk download [resume|status|abort|list] [options]");
    desc.add_options()("jobs", po::value<int>()->default_value(1),
                       "Concurrent ordinary files (1-16)")(
        "limit-rate", po::value<std::string>(),
        "Shared data rate (B/s, KiB/s, MiB/s, GiB/s, Mbps or Gbps, 0 unlimited)")(
        "help,h", "Show usage")("command", po::value(&command), "Operation")(
        "server", po::value(&server), "HTTPS origin for login, e.g. https://localhost:8443")(
        "username", po::value(&username), "Account")("password-stdin",
                                                     "Read one password line from stdin")(
        "tls-ca-file", po::value<std::string>(), "Trusted PEM certificates for HTTPS and gRPC")(
        "protocol", po::value(&protocol), "http (default), grpc, http3, or http3-auto")(
        "grpc-port", po::value(&port), "gRPC TLS port on the same host")(
        "http3-port", po::value(&http3_port), "HTTP/3 UDP port on the same host")(
        "http3-max-packet", po::value(&http3_max_packet)->default_value(1452UZ),
        "HTTP/3 max TX UDP payload size in bytes (1200-16384, default 1452)")(
        "http3-uso", po::value(&http3_uso)->default_value("auto"),
        "HTTP/3 client UDP Segmentation Offload mode (auto, on, off)")(
        "source", po::value(&sources)->composing(),
        "Remote absolute path or HTTP(S) archive URL with --archive --extract, repeatable")(
        "destination", po::value(&directory), "Local directory")(
        "on-conflict", po::value<std::string>(),
        "Archive extraction conflicts: error (default), overwrite, skip, skip-identical or "
        "overwrite-if-different")("confirmed", "Explicitly allow replacement")(
        "resume-mode", po::value(&resume), "auto (default), required or off")(
        "task", po::value(&task), "Local task ID")("sha256", po::value(&digest),
                                                   "Expected SHA-256 hex for one file or archive")(
        "delta", "Reuse blocks in resumable files or overwrite-if-different archives")(
        "incremental", "Omit identical files during verified tar transfers")(
        "compare-content", "Preflight only: hash same-size regular files on both sides")(
        "preflight", "Inspect an archive or delta transfer without sending file data")(
        "archive", "Stream files and directories into one archive (resume with --extract and "
                   "--resume-mode required)")("preserve-links",
                                              "Preserve file links in tar archives (default zstd)")(
        "link-fallback", po::value<std::string>(),
        "If link creation is unsupported: error (default) or copy")(
        "relative-to", po::value<std::string>(),
        "Keep paths below this remote directory in --archive")(
        "extract", "Extract into the destination instead of saving the archive")(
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
    netdisk::tools::addNetworkOptions(desc);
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
    client::ClientOptions options;
    options.state_dir_ =
        state.empty() ? stateDirectory("downloads") : fs::absolute(tx::localPath(state));
    ArchiveResume recovery;
    if (recovery.load(options, false, command, task, desc, vm))
        return 0;
    const bool fileDelta = vm.count("delta") && !vm.count("archive");
    if (fileDelta && (command != "download" || resume == "off"))
        throw std::invalid_argument("--delta requires a new resumable file transfer");
    const bool batch = vm.count("archive") != 0;
    if (vm.count("preflight") && ((!batch && !fileDelta) || command != "download"))
        throw std::invalid_argument("--preflight requires download --archive or --delta");
    const bool extract = vm.count("extract") != 0;
    if (extract && (!batch || vm.count("name")))
        throw std::invalid_argument("--extract requires --archive and cannot use --name");
    const bool direct = std::ranges::any_of(sources, isLink);
    archive.request_.links_ = archiveLinks(vm, archive.request_.method_, batch && !direct, extract);
    using Policy = netdisk::utils::compression::ArchiveConflictPolicy;
    auto conflict = archiveConflictPolicy(vm, batch && extract && command == "download",
                                          archive.request_.links_);
    const bool delta = batch && vm.count("delta") != 0;
    if (delta &&
        conflict != netdisk::utils::compression::ArchiveConflictPolicy::overwrite_if_different)
        throw std::invalid_argument("--delta requires --on-conflict overwrite-if-different");
    bool incremental = vm.count("incremental") != 0 || (batch && vm.count("delta") != 0);
    recovery.configure(options, conflict, archive.request_.method_, incremental);
    if (incremental &&
        (vm.count("compare-content") || vm.count("sha256") || !batch || !extract || direct ||
         !comparesExisting(conflict) ||
         !netdisk::utils::compression::supportsIncremental(archive.request_.method_)))
        throw std::invalid_argument("--incremental requires direct verified tar transfer with "
                                    "skip-identical or overwrite-if-different");

    if (vm.count("relative-to"))
    {
        const auto& base = vm.at("relative-to").as<std::string>();
        if (!batch || direct || base.empty() || isLink(base))
            throw std::invalid_argument("--relative-to requires --archive with Netdisk paths");
        archive.request_.base_path_ = base;
    }
    if (direct &&
        (!extract || !std::ranges::all_of(sources, isLink) || vm.count("server") ||
         vm.count("username") || (vm.count("password-stdin") && !vm.count("proxy-username")) ||
         vm.count("grpc-port") || (!protocol.empty() && protocol != "http") || vm.count("method") ||
         vm.count("codec") || vm.count("level") || (vm.count("sha256") && sources.size() != 1)))
        throw std::invalid_argument(
            "Use --archive --extract with only HTTP(S) links, no Netdisk login or compression "
            "options, and --sha256 only for a single link");
    if (!batch &&
        (vm.count("method") || vm.count("codec") || vm.count("level") || vm.count("name")))
        throw std::invalid_argument("Archive options require --archive");
    if (batch && command != "download")
        throw std::invalid_argument(
            "Generated archives cannot be resumed or managed as local tasks");

    if (vm.count("grpc-port") && (!port || port > 65535))
        throw std::invalid_argument("Invalid --grpc-port");
    if (vm.count("http3-port") && (!http3_port || http3_port > 65535))
        throw std::invalid_argument("Invalid --http3-port");
    if (http3_max_packet < 1200UZ || http3_max_packet > 16384UZ)
        throw std::invalid_argument("Invalid --http3-max-packet");
    if (http3_uso != "auto" && http3_uso != "on" && http3_uso != "off")
        throw std::invalid_argument("Invalid --http3-uso");
    std::vector<client::DownloadRequest> queue;
    if (command == "download")
    {
        if (sources.empty() || directory.empty() || vm.count("task") ||
            (!batch && vm.count("sha256") && sources.size() != 1))
            throw std::invalid_argument(
                "Specify --source and --destination, --sha256 requires one output");
        const auto expected = vm.count("sha256") ? tx::binary(digest, 32) : std::string{};
        auto parent = fs::absolute(tx::localPath(directory));
        if (extract)
            parent = parent.lexically_normal();
        if (direct)
        {
            for (const auto& url : sources)
                queue.push_back({url,
                                 {},
                                 expected,
                                 parent,
                                 conflict == Policy::overwrite,
                                 {},
                                 conflict == Policy::overwrite ? Policy::error : conflict});
        }
        else if (batch)
        {
            archive.request_.paths_ = std::move(sources);
            if (vm.count("level"))
                archive.request_.level_ = level;
            if (!tx::selectArchive(archive.request_))
                throw std::invalid_argument("Invalid archive selection, method, codec or level");
            queue.push_back({{},
                             {},
                             expected,
                             parent,
                             conflict == Policy::overwrite,
                             std::move(archive),
                             conflict == Policy::overwrite ? Policy::error : conflict});
            queue.back().incremental_ = incremental;
            queue.back().delta_ = delta;
        }
        else
            for (const auto& source : sources)
            {
                queue.push_back({source, {}, expected, parent, vm.count("confirmed") != 0});
                queue.back().delta_ = fileDelta;
            }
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
        options.limit_ = local.limit_;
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
    else if (protocol == "http3")
        options.protocol_ = client::Protocol::http3;
    else if (protocol == "http3-auto")
        options.protocol_ = client::Protocol::http3_auto;
    else if (!protocol.empty() && protocol != "http")
        throw std::invalid_argument("Invalid protocol");
    if (resume == "required")
        options.mode_ = client::ResumeMode::required;
    else if (resume == "off")
        options.mode_ = client::ResumeMode::off;
    else if (resume != "auto")
        throw std::invalid_argument("Invalid resume mode");
    if (!direct &&
        (server.empty() || username.empty() || port > 65535 || (vm.count("grpc-port") && !port)))
        throw std::invalid_argument("Check --server, --username and --grpc-port");
    options.server_ = server;
    options.username_ = username;
    options.grpc_port_ = static_cast<std::uint16_t>(port);
    options.http3_port_ = static_cast<std::uint16_t>(http3_port);
    options.http3_max_packet_ = http3_max_packet;
    options.http3_uso_ = http3_uso;
    Display display;
    options.progress_ = std::ref(display);
    netdisk::tools::readNetworkOptions(options, vm);
    if (vm.count("tls-ca-file"))
        options.trust_ = netdisk::utils::ssl::TrustStore(vm.at("tls-ca-file").as<std::string>());
    options.compare_content_ = vm.count("compare-content") != 0;
    if (options.compare_content_ &&
        (!vm.count("preflight") || !comparesExisting(conflict) || !extract || direct))
        throw std::invalid_argument("--compare-content requires --preflight with skip-identical or "
                                    "overwrite-if-different and verified archive extraction");
    netdisk::tools::PreflightDisplay preflight_display;
    if (vm.count("preflight"))
        options.preflight_progress_ = std::ref(preflight_display);
    const auto jobs = netdisk::tools::jobCount(
        vm, !batch && command == "download" && !vm.count("preflight"), sources);
    if (vm.count("limit-rate"))
        options.limit_ = tx::parseRate(vm.at("limit-rate").as<std::string>());
    TransferRuntime runtime(options, mode, true, jobs);
    if (auto rc = recovery.start(options, runtime, vm))
        return *rc;
    if (vm.count("preflight"))
    {
        int code = 0;
        auto run = [&]() -> cobalt::task<void>
        {
            auto secret = direct ? std::string{} : password(vm.count("password-stdin") != 0);
            netdisk::tools::readProxyPassword(options, vm.count("password-stdin") != 0);
            if (fileDelta)
            {
                auto report = co_await client::inspectFiles(options, runtime.workers_,
                                                            std::move(secret), {}, queue);
                code = netdisk::tools::outputPreflight(report);
                co_return;
            }

            for (auto& req : queue)
            {
                auto report = co_await client::inspectDownload(options, runtime.workers_,
                                                               std::move(secret), req, extract);
                auto result = netdisk::tools::outputPreflight(report);
                if (code != 1 && result)
                    code = result;
            }
        };
        auto rc = runtime.run(run());
        return rc ? rc : code;
    }
    if (direct)
    {
        netdisk::tools::readProxyPassword(options, vm.count("password-stdin") != 0);
        return runtime.run(extractUrls(options, runtime.workers_, queue, display));
    }

    std::cerr << "Signing in to " << server << " as " << username << '\n';
    auto secret = password(vm.count("password-stdin") != 0);
    netdisk::tools::readProxyPassword(options, vm.count("password-stdin") != 0);
    auto run = [&]() -> cobalt::task<void>
    {
        const auto reuse = !batch && !fileDelta && queue.size() > 1
                               ? fileReuse(options, jobs, tx::Direction::receive)
                               : client::FileReuse{};
        client::DownloadClient api(options, runtime.workers_, reuse);
        if (jobs > 1)
        {
            co_await api.login(std::move(secret));
            std::vector<TransferLane<client::DownloadClient>> lanes(jobs);
            auto job = [&](unsigned laneId, std::size_t i) -> cobalt::task<void>
            {
                auto& lane = lanes[laneId];
                output(co_await lane.start(api).execute(queue[i]));
                if (!reuse.enabled())
                    lane.child_.reset();
            };
            co_await runtime.runJobs(jobs, queue.size(), job);
        }
        else
            co_await process(api, std::move(secret), extract, options.protocol_, queue, display);
    };
    return recovery.finish(options, runtime.run(run()));
}
