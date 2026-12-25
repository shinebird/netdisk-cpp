#include "netdisk-cpp/controller/http/FileController.hpp"
#include "netdisk-cpp/controller/http/Common.hpp"
#include "netdisk-cpp/controller/http/security/VerifyUserToken.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/mime_types/MimeTypes.hpp"
#include "netdisk-cpp/service/generic/files/FileSearch.hpp"
#include "netdisk-cpp/service/generic/runtime/ServerMonitor.hpp" // IWYU pragma: keep
#include "netdisk-cpp/service/generic/transfer/ArchivePreflight.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferTaskService.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/http/ArchiveLinks.hpp"
#include "netdisk-cpp/service/http/FileService.hpp"
#include "netdisk-cpp/service/http/ServerStatus.hpp"
#include "netdisk-cpp/utils/Config.h"
#include "netdisk-cpp/utils/filesystem/FileQuery.hpp"
#include "netdisk-cpp/utils/string/StringUtils.hpp"
#include "netdisk-cpp/utils/url/HTTPParamEncodings.hpp"

#include <algorithm>
#include <charconv>
#include <expected>
#include <filesystem>
#include <flat_map>
#include <optional>
#include <string>
#include <utility>

#include <boost/beast/http/field.hpp>
#include <boost/json.hpp>
#include <boost/url.hpp>

#include <spdlog/spdlog.h>

namespace netdisk::controller::http
{
    namespace request
    {
        namespace
        {
            auto utf8Path(std::string_view text) -> std::filesystem::path
            {
                return std::u8string(text.begin(), text.end());
            }
        } // namespace

        NETDISK_CONTROLLER_REQUEST(getShareableFiles)
        {
            boost::beast::http::request_parser<boost::beast::http::string_body> new_parser{
                std::move(parser)};
            co_await boost::beast::http::async_read(stream, buffer, new_parser);
            const auto& body = new_parser.get().body();
            boost::system::error_code parse_error;
            const auto json_value = boost::json::parse(body, parse_error);
            if (const auto* path = findStringField(json_value, "path"))
            {
                std::expected<std::filesystem::path, std::string> result;
                if (path->size() <= 1 || *path == "root")
                {
                    result = std::unexpected("root");
                }
                else
                {
                    std::string new_path = path->c_str();
#ifdef _WIN32
                    if (new_path.ends_with(':'))
                    {
                        new_path += "/";
                    }
#endif
                    const auto fs_path = utf8Path(new_path);
                    if (fs_path.is_absolute())
                    {
                        result = fs_path;
                    }
                    else
                    {
                        result = std::unexpected("root");
                    }
                }
                extra_data = result;
            }
            else
            {
                [&]() NO_INLINE
                {
                    SPDLOG_LOGGER_DEBUG(
                        spdlog::get("multi_logger"),
                        "[POST] /service/file/listFiles: Invalid JSON body received: {}",
                        body.c_str());
                }();
            }
            co_return pro::make_proxy<core::http::proxy::Request>(std::move(new_parser.get()));
        }

        NETDISK_CONTROLLER_REQUEST(checkFileExists)
        {
            boost::beast::http::request_parser<boost::beast::http::string_body> new_parser{
                std::move(parser)};
            co_await boost::beast::http::async_read(stream, buffer, new_parser);
            const auto& body = new_parser.get().body();
            boost::system::error_code parse_error;
            const auto json_value = boost::json::parse(body, parse_error);
            std::optional<std::filesystem::path> fs_path = std::nullopt;
            if (const auto* path = findStringField(json_value, "path"))
            {
                std::u8string new_path(path->begin(), path->end());
#ifdef _WIN32
                if (new_path.ends_with(u8':'))
                {
                    new_path += u8'/';
                }
#endif
                fs_path.emplace(new_path);
            }
            else
            {
                [&]() NO_INLINE
                {
                    SPDLOG_LOGGER_DEBUG(
                        spdlog::get("multi_logger"),
                        "[POST] /service/file/checkFileExists: Invalid JSON body received: {}",
                        body.c_str());
                }();
            }
            extra_data = fs_path;
            co_return pro::make_proxy<core::http::proxy::Request>(std::move(new_parser.get()));
        }

        NETDISK_CONTROLLER_REQUEST(batchDownloadFile)
        {
            const auto target = parser.get().target();
            const boost::urls::url_view url_view = boost::urls::parse_uri_reference(target).value();
            const auto params = url_view.params();
            const auto username = getParam(params, "username");
            const auto token = getParam(params, "token");
            const auto path = getParam(params, "path");
            const auto domain = getParam(params, "domain");
            const auto move_path = getParam(params, "movePath");
            if (!hasAllRequestParams(username, token, path, domain))
            {
                extra_data = false;
            }
            else
            {
                const auto decoded_path = utils::url::decodeBase64(path).value_or("");
                const auto decoded_domain = utils::url::decodeBase64(domain).value_or("");
                bool valid_params = hasAllRequestParams(decoded_path, decoded_domain);
                if (!valid_params)
                {
                    extra_data = false;
                }
                else
                {
                    const std::flat_map<std::string, std::string> result = {
                        { "username",       username},
                        {    "token",          token},
                        {     "path",   decoded_path},
                        {   "domain", decoded_domain},
                        {"move_path",      move_path},
                    };
                    extra_data = result;
                }
            }
            co_return pro::make_proxy<core::http::proxy::Request>(std::move(parser.get()));
        }

        namespace
        {
            auto parseBatchPaths(std::string_view text)
                -> std::optional<std::vector<std::filesystem::path>>
            {
                boost::system::error_code error;
                const auto json = boost::json::parse(text, error);
                const auto* paths = json.if_array();
                if (error || paths == nullptr)
                {
                    return {};
                }
                std::vector<std::filesystem::path> sources;
                sources.reserve(paths->size());
                for (const auto& item : *paths)
                {
                    const auto* value = item.if_string();
                    if (value == nullptr || value->empty() ||
                        value->find('\0') != boost::json::string::npos)
                    {
                        return {};
                    }
                    sources.push_back(utf8Path(*value));
                }
                return sources;
            }

            auto parseDownload(std::string_view target, bool batch)
                -> std::optional<service::http::DownloadOptions>
            {
                const auto url = boost::urls::parse_origin_form(target);
                if (!url)
                {
                    return {};
                }
                // Preserve literal '+' in the outer Base64 query, including older hand-built links.
                const auto encoded_path =
                    getParam(url->params(boost::urls::encoding_opts{false}), "path");
                const auto path = utils::url::decodeBase64(encoded_path, true);
                if (!path || path->empty() || path->contains('\0'))
                {
                    return {};
                }
                const auto params = url->params();
                service::http::DownloadOptions options;
                try
                {
                    if (batch)
                    {
                        auto paths = parseBatchPaths(*path);
                        if (!paths)
                        {
                            return {};
                        }
                        options.source_ = std::move(*paths);
                    }
                    else
                    {
                        options.source_ = utf8Path(*path);
                    }
                }
                catch (const std::filesystem::filesystem_error&)
                {
                    return {};
                }
                options.alias_ = getParam(params, "alias");
                if (!batch && getParam(params, "useZip") != "true")
                {
                    return options;
                }
                const auto method = getParam(params, "compressMethod");
                const auto codec = getParam(params, "codec");
                options.profile_ =
                    utils::compression::findProfile(method.empty() ? "zip" : method, codec);
                if ((options.profile_ == nullptr) && codec.empty())
                {
                    options.profile_ = utils::compression::findProfile("zip", "");
                }
                if (options.profile_ == nullptr)
                {
                    return {};
                }
                options.level_ = options.profile_->default_level_;
                const auto level = getParam(params, "level");
                if (!level.empty())
                {
                    const auto [end, error] =
                        std::from_chars(level.data(), level.data() + level.size(), options.level_);
                    if (error != std::errc{} || end != level.data() + level.size())
                    {
                        return {};
                    }
                    // The legacy frontend offers bzip2 level zero; bzip2's minimum is one.
                    if (method == "bzip2" && options.level_ == 0)
                    {
                        options.level_ = 1;
                    }
                    if (options.level_ < options.profile_->min_level_ ||
                        options.level_ > options.profile_->max_level_)
                    {
                        return {};
                    }
                }
                return options;
            }
        } // namespace

        NETDISK_CONTROLLER_REQUEST(download)
        {
            const auto& req = parser.get();
            auto opts = parseDownload(req.target(), false);
            if (opts && (req.count("Netdisk-Download") || req.count("Netdisk-If-Version")))
            {
                if (req.count("Netdisk-Download") != 1 || req["Netdisk-Download"] != "file-v1" ||
                    req.count("Netdisk-If-Version") > 1 ||
                    req.count(boost::beast::http::field::range) > 1 ||
                    (req.count("Netdisk-If-Version") && req["Netdisk-If-Version"].empty()) ||
                    opts->profile_ || !std::get<std::filesystem::path>(opts->source_).is_absolute())
                    opts.reset();
                else
                {
                    opts->versioned_ = true;
                    opts->if_version_ = req["Netdisk-If-Version"];
                }
            }
            extra_data = std::move(opts);
            co_return co_await internal::defaultHandler<boost::beast::http::dynamic_body, true>(
                parser, stream, buffer);
        }

        NETDISK_CONTROLLER_REQUEST(batchDownloadZip)
        {
            extra_data = parseDownload(parser.get().target(), true);
            co_return co_await internal::defaultHandler<boost::beast::http::dynamic_body, true>(
                parser, stream, buffer);
        }

        NETDISK_CONTROLLER_REQUEST(capabilities)
        {
            co_return co_await internal::defaultHandler<boost::beast::http::dynamic_body, true>(
                parser, stream, buffer);
        }
    } // namespace request

    namespace response
    {
        NETDISK_CONTROLLER_RESPONSE(getShareableFiles)
        {
            if (!extra_data.has_value())
            {
                std::string_view msg = "400 Bad Request";
                co_return co_await connection.errorReply(boost::beast::http::status::bad_request,
                                                         msg, config);
            }
            using Path = std::expected<std::filesystem::path, std::string>;
            auto& workers = config.workers();
            auto shared = workers.statistics().mode_ == core::work::WorkMode::shared;
            // Keep enumeration and large replies on the worker, even in shared mode.
            std::vector<data::ShareableFile> small;
            auto list = [path = std::any_cast<Path>(std::move(extra_data)), shared,
                         &small]() -> std::string
            {
                auto files = service::http::getShareableFiles(path);
                if (shared && files.size() <= 32 &&
                    std::ranges::all_of(files,
                                        [](const auto& file)
                                        {
                                            return file.file_name_.native().size() <= 256 &&
                                                   file.absolute_path_.native().size() <= 512;
                                        }))
                {
                    small = std::move(files);
                    return {};
                }
                return boost::json::serialize(boost::json::value_from(files));
            };
            auto json_string =
                co_await core::work::run(workers, core::work::WorkKind::file, std::move(list));
            if (json_string.empty())
            {
                auto encode = [&]
                { return boost::json::serialize(boost::json::value_from(small)); };
                json_string =
                    co_await core::work::run(workers, core::work::WorkKind::compute, encode, {},
                                             core::work::WorkPolicy::shareable);
            }
            co_return co_await connection.staticBodyReply(boost::beast::http::status::ok,
                                                          json_string, json_string.size(),
                                                          "application/json", config);
        }

        NETDISK_CONTROLLER_RESPONSE(checkFileExists)
        {
            const auto& path = std::any_cast<std::optional<std::filesystem::path>&>(extra_data);
            if (!path)
            {
                std::string_view msg = "400 Bad Request";
                co_return co_await connection.errorReply(boost::beast::http::status::bad_request,
                                                         msg, config);
            }
            auto exists = [&] { return service::http::checkFileExists(*path); };
            const bool file_exists =
                co_await core::work::run(config.workers(), core::work::WorkKind::file, exists);
            boost::json::value json_value = file_exists;
            const auto json_string = boost::json::serialize(json_value);
            co_return co_await connection.staticBodyReply(boost::beast::http::status::ok,
                                                          json_string, json_string.size(),
                                                          "application/json", config);
        }

        NETDISK_CONTROLLER_RESPONSE(batchDownloadFile)
        {
            if (std::any_cast<bool>(&extra_data) != nullptr)
            {
                std::string_view msg = "400 Bad Request";
                co_return co_await connection.errorReply(boost::beast::http::status::bad_request,
                                                         msg, config);
            }
            auto params =
                std::any_cast<std::flat_map<std::string, std::string>>(std::move(extra_data));
            const bool move_path = params.at("move_path") == "true";
            auto build = [arguments = std::move(params), port = config.getPort(),
                          move_path] -> std::optional<std::string>
            {
                const auto file_path = request::utf8Path(arguments.at("path"));
                if (!(std::filesystem::exists(file_path) &&
                      utils::filesystem::isDirectory(file_path).value_or(false)))
                {
                    return std::nullopt;
                }
                try
                {
                    return utils::string::joinWithNewline(service::http::legacyBatch(
                        file_path, arguments.at("username"), arguments.at("token"),
                        arguments.at("domain"), port, move_path));
                }
                catch (const std::exception&)
                {
                    return std::nullopt;
                }
            };
            const auto content = co_await core::work::run(
                config.workers(), core::work::WorkKind::file, std::move(build));
            if (!content)
            {
                co_return co_await connection.errorReply(boost::beast::http::status::bad_request,
                                                         "400 Bad Request", config);
            }
            boost::beast::http::fields extra_fields;
            extra_fields.insert(boost::beast::http::field::content_disposition,
                                [&]() NO_INLINE -> std::string
                                {
                                    return std::format("attachment; {}",
                                                       utils::url::encodeContentDispositionFileName(
                                                           move_path ? "move_path.ps1"
                                                                     : "batch_download_link.txt"));
                                }());
            co_return co_await connection.staticBodyReply(
                boost::beast::http::status::ok, *content, content->size(),
                *utils::mime_type::getMimeTypes(move_path ? ".ps1" : ".txt").begin(), config,
                extra_fields);
        }

        NETDISK_CONTROLLER_RESPONSE(download)
        {
            const auto& options =
                std::any_cast<const std::optional<service::http::DownloadOptions>&>(extra_data);
            if (!options)
            {
                co_return co_await connection.errorReply(boost::beast::http::status::bad_request,
                                                         "Invalid download parameters", config);
            }
            co_await service::http::downloadFile(*options, connection, config);
        }

        NETDISK_CONTROLLER_RESPONSE(serverStatus)
        {
            namespace wire = boost::beast::http;
            if (!security::isAdministrator(connection, config))
                co_return co_await connection.errorReply(wire::status::forbidden,
                                                         "Administrator required", config);
            if (!config.tasks_ || !config.tasks_->monitor_)
                co_return co_await connection.errorReply(wire::status::service_unavailable,
                                                         "Status unavailable", config);
            auto body = boost::json::serialize(
                service::http::status_wire::encode(config.tasks_->monitor_->snapshot()));
            wire::fields fields;
            fields.set(wire::field::cache_control, "private, no-store");
            co_await connection.staticBodyReply(wire::status::ok, body, body.size(),
                                                "application/json", config, fields);
        }

        NETDISK_CONTROLLER_RESPONSE(capabilities)
        {
            const std::string body = [&] -> std::string
            {
                boost::json::array profiles;
                for (const auto& profile : utils::compression::archiveProfiles())
                {
                    profiles.emplace_back(boost::json::object{
                        {      "method",        profile.method_},
                        {       "codec",         profile.codec_},
                        {    "minLevel",     profile.min_level_},
                        {    "maxLevel",     profile.max_level_},
                        {"defaultLevel", profile.default_level_},
                    });
                }
                boost::json::object result{
                    {                      "version",1                                                     },
                    {                     "download",                                  std::move(profiles)},
                    {                  "socks5Proxy",                                                 true},
                    {                "websocketAuth",                                                 true},
                    {                    "listFiles",                                                 true},
                    {                  "getFileInfo",                                                 true},
                    {         "batchDownloadArchive",                                                 true},
                    {           "batchDownloadLinks",                           config.batches_ != nullptr},
                    {                "transferTasks",                             config.tasks_ != nullptr},
                    {        "backgroundBatchUpload",                             config.tasks_ != nullptr},
                    {        "backgroundArchivePull",       config.tasks_ && config.tasks_->supportsPull()},
                    {           "backgroundGrpcPull",   config.tasks_ && config.tasks_->supportsGrpcPull()},
                    {              "outboundVersion",                                                    1},
                    {"backgroundVerifiedHttpsUpload",
                     config.tasks_ && config.tasks_->supportsVerifiedHttpsUpload()                        },
                    {         "backgroundGrpcUpload", config.tasks_ && config.tasks_->supportsGrpcUpload()},
                    {         "backgroundExtraction",                             config.tasks_ != nullptr},
                    {                "sessionLogout",                          config.sessions_ != nullptr},
                    {            "logoutAllSessions",                          config.sessions_ != nullptr},
                    {                 "downloadFile",                                                 true},
                    {            "versionedDownload",                                                 true},
                    {              "downloadArchive",                                                 true},
                    {       "browserArchiveDownload",                                                 true},
                    {          "browserFileDownload",                                                 true},
                    {           "browserFilePreview",                                                 true},
                    {                "uploadArchive",                                                 true},
                    {           "batchUploadArchive",                                                 true},
                };
                if (config.tasks_ && config.tasks_->incremental_.resume_enabled_)
                {
                    boost::json::array methods;
                    for (const auto& profile : utils::compression::archiveProfiles())
                        if (utils::compression::supportsIncremental(profile.method_))
                            methods.emplace_back(profile.method_);
                    result["archiveResume"] = boost::json::object{
                        {         "version",                                     1},
                        {          "upload", config.tasks_->receipts_.persistent()},
                        {        "download",                                  true},
                        {            "peer",           config.tasks_->persistent()},
                        {      "persistent",                                  true},
                        {     "incremental",                                  true},
                        {           "delta",                                  true},
                        {"retentionSeconds",                                 86400},
                        {         "methods",                    std::move(methods)}
                    };
                }
                result["deltaPreflight"] = boost::json::object{
                    {        "version",                          1},
                    {     "fileUpload", config.uploads_ != nullptr},
                    {   "fileDownload",                       true},
                    {  "archiveUpload",   config.tasks_ != nullptr},
                    {"archiveDownload",   config.tasks_ != nullptr},
                    {    "archivePeer",   config.tasks_ != nullptr},
                    {"storageEstimate",                       true},
                    {"trafficEstimate",                       true}
                };
                result["fileDelta"] = boost::json::object{
                    {        "version",                                   1},
                    {         "upload",          config.uploads_ != nullptr},
                    {       "download",                                true},
                    {  "weakAlgorithm",                         "rollsum32"},
                    {"strongAlgorithm",                            "sha256"},
                    {   "minFileBytes",                             4194304},
                    {   "maxFileBytes",                      68719476736ULL},
                    {      "maxBlocks",                               65536},
                    {"checkpointBytes", service::transfer::checkpoint_bytes}
                };
                result["archiveDelta"] = boost::json::object{
                    {           "version",                        1},
                    {"incrementalVersion",                        2},
                    {     "weakAlgorithm",              "rollsum32"},
                    {   "strongAlgorithm",                 "sha256"},
                    {            "upload",                     true},
                    {          "download",                     true},
                    {    "backgroundPush", config.tasks_ != nullptr},
                    {    "backgroundPull", config.tasks_ != nullptr},
                    {      "minFileBytes",                  4194304},
                    {         "maxBlocks",                    65536}
                };
                result["archiveIncremental"] = boost::json::object{
                    {        "version",                                                         1},
                    {      "algorithm",                                                  "sha256"},
                    {        "methods", boost::json::value_from(utils::compression::link_methods)},
                    {         "upload",                                                      true},
                    {       "download",                                                      true},
                    { "backgroundPush",                                  config.tasks_ != nullptr},
                    { "backgroundPull",                                  config.tasks_ != nullptr},
                    {"maxBatchEntries",                         service::transfer::manifest_batch},
                    {  "maxBatchBytes",                         service::transfer::manifest_bytes}
                };
                result["archiveConflicts"] = boost::json::object{
                    {             "version",                        1},
                    {       "skipIdentical",                     true},
                    {"overwriteIfDifferent",                     true},
                    {        "skipExisting",                     true},
                    {       "skipWithLinks",                    false},
                    {      "backgroundPush", config.tasks_ != nullptr},
                    {      "backgroundPull", config.tasks_ != nullptr}
                };
                result["archiveLinks"] = service::http::linkwire::capabilities(
                    config.tasks_ && config.tasks_->allow_archive_links_);
                result["archiveTree"] = boost::json::object{
                    {        "version",    service::transfer::archive_tree_version},
                    {  "maxSelections", service::transfer::archive_tree_selections},
                    {"maxRequestBytes",   service::transfer::archive_request_bytes}
                };
                if (config.tasks_)
                    result["integrityVerification"] = boost::json::object{
                        {          "version",        1},
                        {        "algorithm", "sha256"},
                        {             "file",     true},
                        {        "directory",     true},
                        {            "links",     true},
                        {             "peer",     true},
                        {"progressWebSocket",     true},
                        {       "maxEntries",  1000000},
                        {        "maxIssues",     1000}
                    };
                result["serverStatus"] = config.tasks_ && config.tasks_->monitor_ &&
                                         security::isAdministrator(connection, config);
                result["archivePreflight"] = boost::json::object{
                    {            "version",                                    1},
                    {             "source",                                 true},
                    {        "destination",                                 true},
                    {               "peer",             config.tasks_ != nullptr},
                    {          "maxIssues",       service::transfer::issue_limit},
                    {"issueSummaryVersion",                                    1},
                    {       "issueContext",                                 true},
                    {     "contentVersion",                                    1},
                    {      "contentSource",                                 true},
                    { "contentDestination",                                 true},
                    {        "contentPeer",             config.tasks_ != nullptr},
                    {   "contentAlgorithm",                             "sha256"},
                    {     "maxIssueGroups", service::transfer::issue_group_limit},
                    {     "sessionVersion",                                    1},
                    {  "progressWebSocket",                                 true},
                    {       "cancellation",                                 true},
                    {    "maxBatchEntries",                                  256},
                    {      "maxBatchBytes",                               262144}
                };
                result["fileLinks"] = boost::json::object{
                    {"version",    1},
                    {"inspect", true},
                    {"compare", true}
                };
                result["fileSearch"] = boost::json::object{
                    {   "version",                           1},
                    {"maxResults", service::files::max_results},
                    {  "maxDepth",   service::files::max_depth},
                    {"maxScanned", service::files::max_scanned}
                };
                if (config.tasks_)
                {
                    result.emplace("backgroundArchiveLinks",
                                   boost::json::value(result.at("archiveLinks")));
                    result.emplace("backgroundArchiveTree",
                                   boost::json::value(result.at("archiveTree")));
                    result["taskListWebSocket"] = boost::json::object{
                        {         "version",   1},
                        {"sampleIntervalMs", 500}
                    };
                    result["transferLimits"] = boost::json::object{
                        {        "version",    1},
                        {       "taskRate", true},
                        {"dynamicTaskRate", true}
                    };
                    result["taskNaming"] = boost::json::object{
                        {      "version",                                   1},
                        {"maxCodePoints", service::transfer::task_name_points},
                        {     "maxBytes",  service::transfer::task_name_bytes},
                        {       "rename",                                true}
                    };
                    result["taskManagement"] = boost::json::object{
                        {          "version",                                        1},
                        {         "maxItems", service::transfer::task_management_limit},
                        {        "batchStop",                                     true},
                        {"historyVisibility",                                     true}
                    };
                    result["taskHistory"] = boost::json::object{
                        {      "persistent",        config.tasks_->persistent()},
                        {"retentionSeconds", repository::task_retention_seconds},
                        {      "maxPerUser",       repository::task_owner_limit},
                        {        "maxTotal",       repository::task_total_limit}
                    };
                    result["archiveReceipts"] = boost::json::object{
                        {"retentionSeconds", service::transfer::archive_retention_seconds},
                        {      "persistent",        config.tasks_->receipts_.persistent()},
                        {   "crossProtocol",              config.tasks_->receipts_.cross_}
                    };
                }
                if (config.uploads_)
                {
                    namespace tx = service::transfer;
                    result["resumableUpload"] = boost::json::object{
                        {    "maxChunkBytes",         tx::chunk_bytes},
                        {  "checkpointBytes",    tx::checkpoint_bytes},
                        {"sessionTtlSeconds",     tx::session_seconds},
                        {"receiptTtlSeconds",     tx::receipt_seconds},
                        {       "persistent",                    true},
                        {    "crossProtocol", config.uploads_->cross_},
                        {     "prefixDigest",                    true},
                        {     "streamUpload",                    true}
                    };
                }
                return boost::json::serialize(result);
            }();
            boost::beast::http::fields fields;
            fields.set(boost::beast::http::field::cache_control, "private, no-store");
            co_await connection.staticBodyReply(boost::beast::http::status::ok, body, body.size(),
                                                "application/json", config, fields);
        }
    } // namespace response
} // namespace netdisk::controller::http
