#include "netdisk-cpp/service/generic/transfer/ArchivePush.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveIncremental.hpp" // IWYU pragma: keep
#include "netdisk-cpp/utils/compression/CompressUtil.hpp"

#include <algorithm>
#include <filesystem>
#include <stdexcept>
#include <utility>

#include <boost/url.hpp>

namespace netdisk::service::transfer
{
    namespace
    {
        auto clean(std::string_view value) -> bool
        {
            return !value.empty() && !value.contains('\0') &&
                   value.find_first_of("\r\n") == value.npos;
        }
        auto absolutePath(const std::string& value) -> std::filesystem::path
        {
            std::filesystem::path path(std::u8string(value.begin(), value.end()));
            if (!clean(value) || !path.is_absolute())
                throw std::invalid_argument("Expected an absolute path");
            return path;
        }
    } // namespace

    auto uploadExecutor(core::work::WorkManager& workers, utils::ssl::TrustStore trust,
                        ArchiveSender send, PushPlanner plan) -> TransferTaskService::Prepare
    {
        return [&workers, plan, trust = std::move(trust),
                send](TaskRequest request) -> TransferTaskService::Operation
        {
            const auto port = request.verified_https_port_.value_or(request.peer_grpc_port_);
            const auto host = boost::urls::parse_authority(request.host_);
            const auto* profile = utils::compression::findProfile(request.method_, request.codec_);
            if (!host || host->has_port() || host->has_userinfo() || host->host().empty() ||
                request.host_.contains('%') || !port || port > 65535 || !clean(request.username_) ||
                request.token_.empty() ||
                !std::ranges::all_of(request.token_,
                                     [](unsigned char c) { return c > 32 && c < 127; }) ||
                !profile || request.level_ < profile->min_level_ ||
                request.level_ > profile->max_level_ || request.paths_.empty())
                throw std::invalid_argument("Invalid archive upload");
            client::ArchiveUploadRequest input;
            input.links_ = request.links_;
            input.incremental_ = request.incremental_;
            input.delta_ = request.delta_;
            if (request.base_path_)
                input.base_path_ = absolutePath(*request.base_path_);
            for (const auto& source : request.paths_)
                input.sources_.push_back(absolutePath(source));
            absolutePath(request.destination_);
            input.directory_ = std::move(request.destination_);
            input.method_ = profile->method_;
            input.codec_ = profile->codec_;
            input.level_ = request.level_;
            input.conflict_ = request.conflict_;
            client::ClientOptions options;
            options.server_ = "https://" + request.host_;
            options.username_ = std::move(request.username_);
            if (request.uploadMode() == UploadMode::grpc)
            {
                options.grpc_port_ = static_cast<std::uint16_t>(port);
                options.protocol_ = client::Protocol::grpc;
            }
            else
                options.server_ += ":" + std::to_string(port);
            options.mode_ = client::ResumeMode::off;
            if (request.resume_)
            {
                options.resume_id_ = request.resume_id_;
                options.resume_policy_ = "compare";
                options.recovering_ = !request.previous_task_.empty();
                options.archive_store_ = request.archive_store_;
                options.resume_owner_ = request.resume_owner_;
            }

            options.trust_ = trust;
            options.outbound_ = request.outbound();
            return [&workers, plan, send, options = std::move(options), input = std::move(input),
                    token = std::move(request.token_)](
                       std::shared_ptr<TaskSession> session,
                       core::work::WorkPermit& permit) mutable -> boost::cobalt::task<void>
            {
                options.stop_ = session->stop_.get_token();
                options.flow_ = session->flow_;
                if (input.delta_)
                    options.progress_ = [ptr = session.get()](const client::Progress& p)
                    { ptr->deltaProgress(p.phase_); };
                if (input.incremental_)
                    co_await plan(options, workers, token, input);
                if (input.plan_)
                {
                    session->held_files_ = input.plan_->held_files_;
                    session->held_bytes_ = input.plan_->held_bytes_;
                }
                if (input.delta_)
                {
                    options.progress_ = {};
                    session->deltaProgress("sending");
                }
                co_await send(options, input, token, permit, std::move(session));
            };
        };
    }
} // namespace netdisk::service::transfer
