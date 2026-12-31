#include "ArchiveLinkOptions.hpp"
#include "ArchiveResume.hpp"
#include "Commands.hpp"
#include "Preflight.hpp"
#include "TransferCommand.hpp"
#include "netdisk-cpp/client/ArchivePreflight.hpp"
#include "netdisk-cpp/client/DeltaPreflight.hpp"
#include "netdisk-cpp/client/UploadClient.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferLimits.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadJournal.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadSource.hpp"
#include "netdisk-cpp/service/http/ArchiveConflict.hpp"
#include "netdisk-cpp/service/http/ArchiveLinks.hpp"
#include "netdisk-cpp/service/http/ArchivePreflight.hpp"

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
    using client::Action;
    using client::Protocol;
    using client::ResumeMode;

    void outputArchive(const client::ArchiveUploadResult& r,
                       const client::ArchiveUploadRequest& req, Protocol protocol)
    {
        json::object doc{
            {         "state",                                                         "COMMITTED"},
            {      "protocol", protocol == Protocol::grpc         ? "grpc"
 : protocol == Protocol::http3      ? "http3"
 : protocol == Protocol::http3_auto ? "http3-auto"
 : "http"                                                           },
            {     "directory",                                                      req.directory_},
            {        "method",                                                           r.method_},
            {         "codec",                                                            r.codec_},
            {         "level",                                                            r.level_},
            {   "archiveSize",                                     std::to_string(r.archive_size_)},
            { "extractedSize",                                   std::to_string(r.extracted_size_)},
            {     "fileCount",                                            std::to_string(r.files_)},
            {"directoryCount",                                      std::to_string(r.directories_)},
            {        "sha256",                                                           r.sha256_}
        };
        netdisk::service::http::linkwire::describe(doc, r.links_);
        netdisk::service::http::skipwire::describe(doc, r.skipped_);
        if (r.incremental_)
            doc["incremental"] = netdisk::service::http::encodeIncremental(*r.incremental_);
        if (!r.receipt_id_.empty())
        {
            doc["receiptId"] = r.receipt_id_;
            doc["receiptRecovered"] = r.recovered_;
        }
        std::cout << json::serialize(doc) << std::endl;
    }

    auto queryReceipt(client::UploadClient& api, std::string secret, std::string id)
        -> cobalt::task<void>
    {
        co_await api.login(std::move(secret));
        auto status = co_await api.receipt(std::move(id));
        json::object doc{
            {  "receiptId",            tx::hex(status.id_)},
            {      "state", tx::receiptName(status.state_)},
            {"createdAtMs",                status.created_}
        };
        if (status.finished_)
            doc["finishedAtMs"] = status.finished_;
        if (auto code = status.failure_.empty() ? tx::receiptError(status.state_)
                                                : std::string_view(status.failure_);
            !code.empty())
            doc["errorCode"] = code;
        if (status.published_)
            doc["publishedFiles"] = std::to_string(status.published_);
        if (auto& r = status.receipt_)
        {
            doc["archiveSize"] = std::to_string(r->archive_size_);
            doc["extractedSize"] = std::to_string(r->extracted_size_);
            doc["fileCount"] = std::to_string(r->files_);
            doc["directoryCount"] = std::to_string(r->directories_);
            netdisk::service::http::linkwire::describe(doc, r->links_);
            netdisk::service::http::skipwire::describe(doc, r->skipped_);
            if (r->incremental_)
                doc["incremental"] = netdisk::service::http::encodeIncremental(*r->incremental_);
            doc["sha256"] = tx::hex(r->digest_);
        }
        std::cout << json::serialize(doc) << std::endl;
    }

    auto processArchive(client::UploadClient& api, std::string secret,
                        const client::ArchiveUploadRequest& request, Protocol protocol)
        -> cobalt::task<void>
    {
        co_await api.login(std::move(secret));
        auto result = co_await api.uploadArchive(request);
        outputArchive(result, request, protocol);
    }
    void output(const client::Result& r)
    {
        json::object doc{
            {          "state",                  r.state_},
            {           "task",                   r.task_},
            {       "uploadId",              r.upload_id_},
            {      "directory",              r.directory_},
            {       "fileName",                   r.name_},
            {       "fileSize",   std::to_string(r.size_)},
            {"committedOffset", std::to_string(r.offset_)},
            {         "sha256",                 r.sha256_},
            {  "committedAtMs",           r.committed_at_}
        };
        netdisk::tools::describeDelta(doc, r.delta_);
        std::cout << json::serialize(doc) << std::endl;
    }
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
} // namespace

auto netdisk::tools::runUpload(std::vector<std::string> args, bool legacy) -> int
{
    std::string command, server, username, protocol, mode = "auto", resume = "auto", task, id,
                                                     directory, state;
    std::string receipt_id;
    client::ArchiveUploadRequest archive;
    int level{};
    unsigned port = 0;
    unsigned http3_port = 0;
    std::size_t http3_max_packet = 1452UZ;
    std::string http3_uso = "auto";
    std::vector<std::string> sources;
    po::options_description desc(
        legacy ? "netdisk-upload upload|resume|status|abort|list|receipt|pause [options]"
               : "netdisk upload [resume|status|abort|list|receipt|pause] [options]");
    desc.add_options()("jobs", po::value<int>()->default_value(1),
                       "Concurrent ordinary files (1-16)")(
        "limit-rate", po::value<std::string>(),
        "Shared data rate (B/s, KiB/s, MiB/s, GiB/s, Mbps or Gbps, 0 unlimited)")(
        "help,h", "Show usage")("command", po::value(&command), "Operation")(
        "server", po::value(&server), "HTTPS origin for login, e.g. https://localhost:8443")(
        "username", po::value(&username), "Account")("password-stdin",
                                                     "Read one password line from stdin")(
        "tls-ca-file", po::value<std::string>(), "Trusted PEM certificates for HTTPS and gRPC")(
        "protocol", po::value(&protocol), "http (default), grpc, http3 or http3-auto")(
        "grpc-port", po::value(&port), "gRPC TLS port on the same host")(
        "http3-port", po::value(&http3_port), "Explicit HTTP/3 UDP port on the same host")(
        "http3-max-packet", po::value(&http3_max_packet),
        "HTTP/3 max TX UDP payload size (1200-16384, default 1452)")(
        "http3-uso", po::value(&http3_uso)->default_value("auto"),
        "HTTP/3 client UDP Segmentation Offload mode (auto, on, off)")(
        "source", po::value(&sources)->composing(),
        "Local file or archive source, repeat for multiple paths")(
        "destination", po::value(&directory), "Remote absolute directory")(
        "on-conflict", po::value<std::string>(),
        "Archive extraction conflicts: error (default), overwrite, skip, skip-identical or "
        "overwrite-if-different")("confirmed", "Explicitly allow replacement")(
        "resume-mode", po::value(&resume), "auto (default), required or off")(
        "task", po::value(&task), "Local task ID")("upload-id", po::value(&id), "Remote upload ID")(
        "state-dir", po::value(&state), "Local client task directory")(
        "work-mode", po::value(&mode), "auto, compact, dedicated or shared");
    desc.add_options()("receipt-id", po::value(&receipt_id),
                       "Archive receipt ID for receipt query")(
        "delta", "Reuse blocks in resumable files or overwrite-if-different archives")(
        "incremental", "Omit identical files during verified tar transfers")(
        "compare-content", "Preflight only: hash same-size regular files on both sides")(
        "preflight", "Inspect an archive or delta transfer without sending file data")(
        "archive", "Send files and directories as one archive for remote extraction")(
        "preserve-links", "Preserve file links in tar archives (default zstd)")(
        "link-fallback", po::value<std::string>(),
        "If link creation is unsupported: error (default) or copy")(
        "relative-to", po::value<std::string>(),
        "Keep paths below this local directory in --archive")("method", po::value(&archive.method_),
                                                              "Archive method (default zip)")(
        "codec", po::value(&archive.codec_), "Archive codec")("level", po::value(&level),
                                                              "Compression level");
    if (!legacy && (args.empty() || args.front().starts_with("-")))
        args.insert(args.begin(), "upload");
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
    if (vm.count("help") || command.empty())
    {
        std::cout << desc << '\n';
        return command.empty() && !vm.count("help") ? 1 : 0;
    }
    client::ClientOptions options;
    options.state_dir_ =
        state.empty() ? stateDirectory("uploads") : fs::absolute(tx::localPath(state));
    ArchiveResume recovery;
    if (recovery.load(options, true, command, task, desc, vm))
        return 0;
    const bool query = command == "receipt";
    if (query)
    {
        if (vm.count("task") || vm.count("upload-id") || vm.count("resume-mode") ||
            vm.count("confirmed") || vm.count("on-conflict") || vm.count("archive") ||
            vm.count("source") || vm.count("destination") || vm.count("state-dir") ||
            receipt_id.size() != 32)
            throw std::invalid_argument("Specify --receipt-id without upload options");
        receipt_id = tx::binary(receipt_id, 16);
    }
    else if (vm.count("receipt-id"))
        throw std::invalid_argument("--receipt-id requires receipt");
    const bool fileDelta = vm.count("delta") && !vm.count("archive");
    if (fileDelta && (command != "upload" || resume == "off"))
        throw std::invalid_argument("--delta requires a new resumable file transfer");
    const bool batch = vm.count("archive") != 0;
    if (vm.count("preflight") && ((!batch && !fileDelta) || command != "upload"))
        throw std::invalid_argument("--preflight requires upload --archive or --delta");
    archive.links_ = archiveLinks(vm, archive.method_, batch && command == "upload");
    archive.conflict_ = archiveConflictPolicy(vm, batch && command == "upload", archive.links_);
    archive.delta_ = batch && vm.count("delta") != 0;
    if (archive.delta_ &&
        archive.conflict_ !=
            netdisk::utils::compression::ArchiveConflictPolicy::overwrite_if_different)
        throw std::invalid_argument("--delta requires --on-conflict overwrite-if-different");
    archive.incremental_ = vm.count("incremental") != 0 || (batch && vm.count("delta") != 0);
    recovery.configure(options, archive.conflict_, archive.method_, archive.incremental_);
    if (archive.incremental_ &&
        (vm.count("compare-content") || !batch || !comparesExisting(archive.conflict_) ||
         !netdisk::utils::compression::supportsIncremental(archive.method_)))
        throw std::invalid_argument("--incremental requires direct verified tar transfer with "
                                    "skip-identical or overwrite-if-different");

    if (vm.count("relative-to"))
    {
        const auto& base = vm.at("relative-to").as<std::string>();
        if (!batch || command != "upload" || base.empty())
            throw std::invalid_argument(
                "--relative-to requires upload --archive and a local directory");
        archive.base_path_ = tx::localPath(base);
    }
    if (batch)
    {
        if (command != "upload" || !task.empty() || !id.empty())
            throw std::invalid_argument(
                "Archive uploads cannot be resumed or combined with task operations");
        if (vm.count("level"))
            archive.level_ = level;

        archive.directory_ = directory;
    }
    else if (vm.count("method") || vm.count("level") || vm.count("codec"))
        throw std::invalid_argument("Compression options require --archive");

    if (command == "list")
    {
        for (const auto& t : tx::UploadJournal(options.state_dir_).list())
        {
            std::cout << json::serialize(json::object{
                             {     "task",                 t.task_},
                             { "uploadId",          tx::hex(t.id_)},
                             {    "delta",                t.delta_},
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
            if (batch)
            {
                if (source.empty())
                    throw std::invalid_argument("Empty archive source");
                archive.sources_.push_back(tx::localPath(source));
            }
            else
                queue.push_back({Action::upload,
                                 tx::localPath(source),
                                 directory,
                                 {},
                                 {},
                                 vm.count("confirmed") != 0,
                                 fileDelta});
    }
    else if (!query)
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
            auto local = tx::UploadJournal(options.state_dir_).load(task);
            options.limit_ = local.limit_;
            if (server.empty())
                server = local.server_;
            if (username.empty())
                username = local.username_;
            if (server != local.server_ || username != local.username_)
                throw std::invalid_argument("Task belongs to a different account or server");
            if (protocol.empty())
                protocol = local.protocol_ == Protocol::grpc         ? "grpc"
                           : local.protocol_ == Protocol::http3      ? "http3"
                           : local.protocol_ == Protocol::http3_auto ? "http3-auto"
                                                                     : "http";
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
    else if (protocol == "http3")
        options.protocol_ = Protocol::http3;
    else if (protocol == "http3-auto")
        options.protocol_ = Protocol::http3_auto;
    else if (!protocol.empty() && protocol != "http")
        throw std::invalid_argument("Invalid protocol");
    if (resume == "required")
        options.mode_ = ResumeMode::required;
    else if (resume == "off")
        options.mode_ = ResumeMode::off;
    else if (resume != "auto")
        throw std::invalid_argument("Invalid resume mode");
    if (server.empty() || username.empty() || port > 65535 || (vm.count("grpc-port") && !port) ||
        http3_port > 65535 || (vm.count("http3-port") && !http3_port))
        throw std::invalid_argument("Check --server, --username, --grpc-port and --http3-port");
    options.server_ = server;
    options.username_ = username;
    options.grpc_port_ = static_cast<std::uint16_t>(port);
    options.http3_port_ = static_cast<std::uint16_t>(http3_port);
    if (http3_uso != "auto" && http3_uso != "on" && http3_uso != "off")
        throw std::invalid_argument("Invalid --http3-uso");
    options.http3_max_packet_ = http3_max_packet;
    options.http3_uso_ = http3_uso;
    Display display;
    options.progress_ = std::ref(display);
    netdisk::tools::readNetworkOptions(options, vm);
    if (vm.count("tls-ca-file"))
        options.trust_ = netdisk::utils::ssl::TrustStore(vm.at("tls-ca-file").as<std::string>());
    options.compare_content_ = vm.count("compare-content") != 0;
    if (options.compare_content_ &&
        (!vm.count("preflight") || !comparesExisting(archive.conflict_)))
        throw std::invalid_argument("--compare-content requires --preflight with skip-identical or "
                                    "overwrite-if-different and verified archive extraction");
    netdisk::tools::PreflightDisplay preflight_display;
    if (vm.count("preflight"))
        options.preflight_progress_ = std::ref(preflight_display);
    const auto jobs = netdisk::tools::jobCount(
        vm, !batch && command == "upload" && !vm.count("preflight"), sources);
    if (vm.count("limit-rate"))
        options.limit_ = tx::parseRate(vm.at("limit-rate").as<std::string>());
    TransferRuntime runtime(options, mode, false, jobs);
    if (auto rc = recovery.start(options, runtime, vm))
        return *rc;
    if (vm.count("preflight"))
    {
        int code = 0;
        auto run = [&]() -> cobalt::task<void>
        {
            auto secret = password(vm.count("password-stdin") != 0);
            netdisk::tools::readProxyPassword(options, vm.count("password-stdin") != 0);
            if (fileDelta)
            {
                auto report = co_await client::inspectFiles(options, runtime.workers_,
                                                            std::move(secret), queue, {});
                code = netdisk::tools::outputPreflight(report);
                co_return;
            }

            auto report = co_await client::inspectUpload(options, runtime.workers_,
                                                         std::move(secret), archive);
            code = netdisk::tools::outputPreflight(report);
        };
        auto rc = runtime.run(run());
        return rc ? rc : code;
    }

    std::cerr << "Signing in to " << server << " as " << username << '\n';
    auto secret = password(vm.count("password-stdin") != 0);
    netdisk::tools::readProxyPassword(options, vm.count("password-stdin") != 0);
    auto run = [&]() -> cobalt::task<void>
    {
        const auto reuse = !batch && !fileDelta && queue.size() > 1
                               ? fileReuse(options, jobs, tx::Direction::send)
                               : client::FileReuse{};
        client::UploadClient api(options, runtime.workers_, reuse);
        if (query)
            co_await queryReceipt(api, std::move(secret), std::move(receipt_id));
        else if (batch)
            co_await processArchive(api, std::move(secret), archive, options.protocol_);
        else if (jobs > 1)
        {
            co_await api.login(std::move(secret));
            std::vector<TransferLane<client::UploadClient>> lanes(jobs);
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
            co_await process(api, std::move(secret), queue, display);
    };
    return recovery.finish(options, runtime.run(run()));
}
