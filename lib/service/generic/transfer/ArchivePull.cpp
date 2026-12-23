#include "netdisk-cpp/service/generic/transfer/ArchivePull.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveIncremental.hpp" // IWYU pragma: keep
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadSource.hpp"

#include <algorithm>
#include <stdexcept>
#include <utility>

#include <boost/scope/scope_exit.hpp>
#include <boost/url.hpp>

namespace netdisk::service::transfer
{
    namespace cobalt = boost::cobalt;
    namespace
    {
        auto clean(std::string_view value) -> bool
        {
            return !value.empty() && !value.contains('\0') &&
                   value.find_first_of("\r\n") == value.npos;
        }

        struct Pull
        {
                core::work::WorkManager& workers_;
                PullReader read_;
                PullPlanner plan_;
                client::ClientOptions options_;
                client::DownloadRequest request_;
                std::string token_;

                auto operator()(std::shared_ptr<TaskSession> session,
                                core::work::WorkPermit& permit) -> cobalt::task<void>
                {
                    options_.stop_ = session->stop_.get_token();
                    options_.flow_ = session->flow_;
                    if (request_.delta_)
                        options_.progress_ = [ptr = session.get()](const client::Progress& p)
                        { ptr->deltaProgress(p.phase_); };
                    if (request_.incremental_)
                        co_await plan_(options_, workers_, token_, request_);
                    if (request_.plan_)
                    {
                        session->held_files_ = request_.plan_->held_files_;
                        session->held_bytes_ = request_.plan_->held_bytes_;
                    }
                    if (request_.delta_)
                    {
                        options_.progress_ = {};
                        session->deltaProgress("sending");
                    }
                    ArchiveTransfer x(options_, workers_, request_);
                    struct Body
                    {
                            Pull& pull_;
                            ArchiveTransfer& transfer_;
                            TaskSession& session_;
                            auto receive(ArchiveReceiver& receiver) -> cobalt::task<std::string>
                            {
                                transfer_.receiver_ = &receiver;
                                boost::scope::scope_exit reset([&]
                                                               { transfer_.receiver_ = nullptr; });
                                co_await pull_.read_(transfer_, pull_.token_, session_);
                                co_return pull_.request_.expected_;
                            }
                    };
                    Body body{*this, x, *session};
                    detail::ExtractionTarget target{request_.destination_,
                                                    x.plan_.profile_->method_, request_.conflict(),
                                                    &options_};
                    target.task_ = session.get();
                    target.plan_ = request_.plan_;
                    target.links_ = x.request_.links_;
                    try
                    {
                        session->receipt_ = co_await detail::receiveStaged(
                            permit, target, pro::make_proxy_view<ArchiveBodySource>(body),
                            options_.stop_);
                        session->digest_verified_ = !request_.expected_.empty();
                    }
                    catch (const UploadError& error)
                    {
                        session->digest_mismatch_ = error.issue_ == Issue::digest;
                        throw;
                    }
                    catch (const PartialPublication& error)
                    {
                        session->published_ = error.published_;
                        throw;
                    }
                }
        };
    } // namespace

    auto pullExecutor(core::work::WorkManager& workers, utils::ssl::TrustStore trust,
                      PullReader read, PullPlanner plan) -> TransferTaskService::Prepare
    {
        return [&workers, trust = std::move(trust), read,
                plan](TaskRequest in) -> TransferTaskService::Operation
        {
            const auto host = boost::urls::parse_authority(in.host_);
            if (!host || host->has_userinfo() || host->has_port() || host->host().empty() ||
                in.host_.contains('%') || !in.pull_port_ || !*in.pull_port_ ||
                *in.pull_port_ > 65535 || !clean(in.username_) || in.token_.empty() ||
                !std::ranges::all_of(in.token_,
                                     [](unsigned char c) { return c > 32 && c < 127; }) ||
                !clean(in.destination_) || !std::ranges::all_of(in.paths_, clean) ||
                (!in.expected_.empty() && in.expected_.size() != 32))
                throw std::invalid_argument("Invalid archive pull");
            Pull job{workers, read, plan};
            auto& input = job.request_;
            input.destination_ = localPath(in.destination_);
            input.incremental_ = in.incremental_;
            input.delta_ = in.delta_;
            input.expected_ = std::move(in.expected_);
            input.archive_conflict_ = in.conflict_;
            auto& selection = input.archive_.emplace().request_;
            // Remote paths are interpreted by the peer in its own filesystem namespace.
            selection = {std::move(in.paths_),     std::move(in.method_),
                         std::move(in.codec_),     in.level_,
                         std::move(in.base_path_), in.links_};
            if (!input.destination_.is_absolute() || selection.method_.empty() ||
                !selectArchive(selection))
                throw std::invalid_argument("Invalid archive selection");
            auto& options = job.options_;
            options.server_ = "https://" + in.host_ + ":" + std::to_string(*in.pull_port_);
            if (in.peer_protocol_ == PeerProtocol::grpc)
            {
                options.protocol_ = client::Protocol::grpc;
                options.grpc_port_ = static_cast<std::uint16_t>(*in.pull_port_);
            }
            options.username_ = std::move(in.username_);
            options.trust_ = trust;
            options.outbound_ = in.outbound();
            options.mode_ = client::ResumeMode::off;
            if (in.resume_)
            {
                options.resume_id_ = in.resume_id_;
                options.resume_policy_ = "compare";
                options.recovering_ = !in.previous_task_.empty();
                options.archive_store_ = in.archive_store_;
                options.resume_owner_ = in.resume_owner_;
            }

            job.token_ = std::move(in.token_);
            return job;
        };
    }
} // namespace netdisk::service::transfer
