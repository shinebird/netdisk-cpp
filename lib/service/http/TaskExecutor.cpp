#include "netdisk-cpp/service/http/TaskExecutor.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/http/ArchiveConflict.hpp"
#include "netdisk-cpp/service/http/ArchiveLinks.hpp"
#include "netdisk-cpp/service/http/ArchivePreflight.hpp"
#include "netdisk-cpp/service/http/DownloadAndExtract.hpp"
#include "netdisk-cpp/service/http/SendBatchUpload.hpp"
#include "netdisk-cpp/service/http/TaskMessage.hpp"
#include "netdisk-cpp/utils/url/HTTPParamEncodings.hpp"

#include <filesystem>
#include <stdexcept>
#include <utility>

#include <boost/algorithm/string/predicate.hpp>
#include <boost/json.hpp>
#include <boost/url.hpp>

namespace netdisk::service::http
{
    namespace
    {
        void require(bool condition)
        {
            if (!condition)
                throw std::invalid_argument("Invalid background task");
        }
        auto clean(std::string_view value) -> bool
        {
            return !value.empty() && !value.contains('\0') &&
                   value.find_first_of("\r\n") == value.npos;
        }
        auto path(std::string_view value) -> std::filesystem::path
        {
            require(clean(value));
            std::filesystem::path file(std::u8string(value.begin(), value.end()));
            require(file.is_absolute());
            return file;
        }
        auto proxy(const transfer::TaskRequest& in) -> TransferProxy
        {
            TransferProxy result;
            if (in.proxy_type_.empty())
            {
                require(in.proxy_host_.empty() && !in.proxy_port_ && in.proxy_username_.empty() &&
                        in.proxy_password_.empty());
                return result;
            }
            require(in.proxy_type_ == "http" || in.proxy_type_ == "socks5");
            result.type_ = in.proxy_type_ == "http" ? ProxyType::http : ProxyType::socks5;
            require(clean(in.proxy_host_) && in.proxy_port_ > 0 && in.proxy_port_ <= 65535);
            result.host_ = in.proxy_host_;
            if (result.host_.starts_with('[') && result.host_.ends_with(']'))
                result.host_ = result.host_.substr(1, result.host_.size() - 2);
            require(!result.host_.empty());
            result.port_ = std::to_string(in.proxy_port_);
            if (!in.proxy_username_.empty() || !in.proxy_password_.empty())
            {
                require(result.type_ == ProxyType::socks5 && clean(in.proxy_username_) &&
                        clean(in.proxy_password_) && in.proxy_username_.size() <= 255 &&
                        in.proxy_password_.size() <= 255);
                result.username_ = in.proxy_username_;
                result.password_ = in.proxy_password_;
            }
            return result;
        }
    } // namespace

    auto taskMessage(const transfer::TaskSnapshot& item) -> boost::json::object
    {
        boost::json::object progress{
            {     "currentFile",                        item.file_},
            {"currentFileBytes",     std::to_string(item.written_)},
            {"transferredBytes", std::to_string(item.transferred_)},
            {  "processedBytes",   std::to_string(item.processed_)},
            {  "processedFiles",                       item.files_}
        };
        if (item.count_)
            progress["totalFiles"] = *item.count_;
        if (item.size_)
            progress["currentFileSize"] = std::to_string(*item.size_);
        if (item.received_)
            progress["receivedFiles"] = *item.received_;
        boost::json::object out{
            {     "taskId",                         item.id_},
            {       "kind",   transfer::taskName(item.kind_)},
            {      "state", transfer::stateName(item.state_)},
            {"createdAtMs",                    item.created_},
            {   "progress",              std::move(progress)}
        };
        if (!item.instance_id_.empty())
        {
            out["instanceId"] = item.instance_id_;
            out["hidden"] = item.hidden_;
            out["displayName"] = item.display_name_;
            out["nameVersion"] = item.name_version_;
        }
        if (item.restored_)
            out["restored"] = true;
        if (item.progress_incomplete_)
            out["progressIncomplete"] = true;
        if (item.can_verify_)
            out["canVerify"] = *item.can_verify_;
        if (!item.receipt_id_.empty())
        {
            out["receiptId"] = transfer::hex(item.receipt_id_);
            out["receiptRecovered"] = item.recovered_;
        }
        if (item.peer_protocol_)
        {
            const bool grpc = *item.peer_protocol_ == transfer::PeerProtocol::grpc;
            out["peerProtocol"] = grpc ? "grpc" : "http";
            if (grpc)
                out["confirmed"] =
                    item.conflict_ == utils::compression::ArchiveConflictPolicy::overwrite;
        }
        if (skipsExisting(item.conflict_))
            out["skipExisting"] = true;
        if (comparesExisting(item.conflict_))
            out["conflictPolicy"] = comparisonName(item.conflict_);
        if (item.compared_)
            out["comparedBytes"] = std::to_string(*item.compared_);
        skipwire::describe(out, item.skipping_, "skipping");
        auto* details = &out;
        if (item.pull_protocol_)
        {
            auto& pull = out["archivePull"].emplace_object();
            pull["protocol"] =
                *item.pull_protocol_ == transfer::PeerProtocol::grpc ? "grpc" : "http";
            pull["confirmed"] =
                item.conflict_ == utils::compression::ArchiveConflictPolicy::overwrite;
            pull["digestVerified"] = item.digest_verified_;
            details = &pull;
        }
        else if (item.verified_https_)
        {
            details = &out["verifiedHttpsUpload"].emplace_object();
            (*details)["confirmed"] =
                item.conflict_ == utils::compression::ArchiveConflictPolicy::overwrite;
        }
        if (item.receipt_)
        {
            const auto& r = *item.receipt_;
            (*details)[details == &out ? "archiveReceipt" : "receipt"] = boost::json::object{
                {   "archiveSize",   std::to_string(r.archive_size_)},
                { "extractedSize", std::to_string(r.extracted_size_)},
                {     "fileCount",          std::to_string(r.files_)},
                {"directoryCount",    std::to_string(r.directories_)},
                {        "sha256",          transfer::hex(r.digest_)}
            };
            skipwire::describe(
                (*details)[details == &out ? "archiveReceipt" : "receipt"].as_object(), r.skipped_);
            linkwire::describe(
                (*details)[details == &out ? "archiveReceipt" : "receipt"].as_object(), r.links_);
            if (r.incremental_)
                (*details)[details == &out ? "archiveReceipt" : "receipt"]
                    .as_object()["incremental"] = encodeIncremental(*r.incremental_);
        }
        if (item.published_)
            (*details)["publishedFiles"] = std::to_string(*item.published_);
        if (item.started_)
            out["startedAtMs"] = item.started_;
        if (item.finished_)
            out["finishedAtMs"] = item.finished_;
        if (!item.error_.empty())
            out["errorCode"] = item.error_;
        return out;
    }
    auto taskListMessage(const transfer::TaskListUpdate& update, std::uint64_t sequence)
        -> boost::json::object
    {
        namespace json = boost::json;
        json::object message{
            {    "type", update.snapshot_ ? "snapshot" : "delta"},
            {"sequence",                std::to_string(sequence)}
        };
        auto& tasks = message[update.snapshot_ ? "tasks" : "upsert"].emplace_array();
        for (const auto& item : update.upsert_)
            tasks.emplace_back(taskMessage(item));
        if (update.snapshot_)
            message["version"] = 1;
        else
        {
            message["removed"] = json::value_from(update.removed_);
            if (update.order_)
                message["order"] = json::value_from(*update.order_);
        }
        return message;
    }
    auto taskUpdate(transfer::TransferTaskService& tasks, std::int64_t owner, std::string id,
                    transfer::TaskKind kind) -> boost::cobalt::task<boost::json::object>
    {
        auto item = co_await tasks.status(owner, id);
        if (!item || item->kind_ != kind)
            co_return boost::json::object{
                {   "taskId",          id},
                {"errorCode", "NOT_FOUND"}
            };
        co_return taskMessage(*item);
    }

    auto taskExecutor(core::http::Config& config) -> transfer::TransferTaskService::Prepare
    {
        return [&config](transfer::TaskRequest request) -> transfer::TransferTaskService::Operation
        {
            if (request.kind_ == transfer::TaskKind::download_and_extract)
            {
                require(clean(request.source_));
                if (boost::istarts_with(request.source_, "https://") ||
                    boost::istarts_with(request.source_, "http://"))
                {
                    const auto url = boost::urls::parse_uri(request.source_);
                    require(url && !url->has_userinfo() && !url->host().empty() &&
                            (!url->has_port() || url->port_number()));
                }
                else
                    path(request.source_);
                ExtractionRequest input{std::move(request.source_), path(request.destination_),
                                        proxy(request)};
                return [&config, input = std::move(input)](std::shared_ptr<TransferSession> session,
                                                           core::work::WorkPermit& permit)
                { return downloadAndExtract(input, config, std::move(session), permit); };
            }
            auto host = boost::urls::parse_authority(request.host_);
            require(host && !host->has_userinfo() && !host->host().empty() &&
                    (!host->has_port() || host->port_number()));
            require(clean(request.username_) && clean(request.token_) && !request.paths_.empty());
            require(clean(request.destination_));
            BatchUploadRequest input;
            input.host_ = std::move(request.host_);
            input.username_ = std::move(request.username_);
            input.token_ = std::move(request.token_);
            input.destination_ = utils::url::encodeBase64(request.destination_).value();
            input.profile_ = utils::compression::findProfile(request.method_, request.codec_);
            require(input.profile_ && request.level_ >= input.profile_->min_level_ &&
                    request.level_ <= input.profile_->max_level_);
            input.java_compatible_ = request.java_compatible_;
            if (input.java_compatible_)
                require(transfer::isJavaArchive(input.profile_->method_, input.profile_->codec_));
            input.level_ = request.level_;
            input.proxy_ = proxy(request);
            for (auto& item : request.paths_)
                input.paths_.push_back(path(item));
            return [&config, input = std::move(input)](std::shared_ptr<TransferSession> session,
                                                       core::work::WorkPermit& permit)
            { return sendBatchUpload(input, config, std::move(session), permit); };
        };
    }
} // namespace netdisk::service::http
