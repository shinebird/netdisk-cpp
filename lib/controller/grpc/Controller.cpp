#include "netdisk-cpp/controller/grpc/Controller.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/generic/runtime/ServerMonitor.hpp" // IWYU pragma: keep
#include "netdisk-cpp/service/generic/session/SessionService.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveReader.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveUpload.hpp"
#include "netdisk-cpp/service/generic/transfer/BatchDownloadService.hpp"
#include "netdisk-cpp/service/generic/transfer/ContentPreflight.hpp"
#include "netdisk-cpp/service/generic/transfer/FileDelta.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferResourceManager.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferTaskService.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/grpc/ArchiveConflict.hpp"
#include "netdisk-cpp/service/grpc/ArchiveLinks.hpp"
#include "netdisk-cpp/service/grpc/ArchivePreflight.hpp"
#include "netdisk-cpp/service/grpc/Capabilities.hpp"
#include "netdisk-cpp/service/grpc/Download.hpp"
#include "netdisk-cpp/service/grpc/FileService.hpp"
#include "netdisk-cpp/service/grpc/Integrity.hpp"
#include "netdisk-cpp/service/grpc/ServerStatus.hpp"
#include "netdisk-cpp/service/grpc/Upload.hpp"

#include <chrono>
#include <cstdint>
#include <deque>
#include <expected>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <agrpc/reactor_ptr.hpp>
#include <agrpc/server_callback.hpp>

#include <boost/asio/detached.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/uses_executor.hpp>
#include <boost/cobalt.hpp>
#include <boost/scope/scope_exit.hpp>

namespace netdisk::controller::grpc
{
    namespace
    {
        namespace asio = boost::asio;
        namespace cobalt = boost::cobalt;
        namespace v1 = transfer::v1;
        namespace work = core::work;
        namespace tx = service::transfer;

        auto preflightId(const ::grpc::CallbackServerContext& context) -> std::string
        {
            auto [first, last] = context.client_metadata().equal_range("netdisk-preflight-id");
            if (first == last)
                return {};
            if (std::next(first) != last || first->second.size() != 32)
                throw std::invalid_argument("Invalid preflight ID");
            return {first->second.data(), first->second.size()};
        }
        auto bearer(const ::grpc::CallbackServerContext& context) -> std::string
        {
            const auto& metadata = context.client_metadata();
            const auto [first, last] = metadata.equal_range("authorization");
            if (first == last || std::next(first) != last)
            {
                return {};
            }
            const std::string_view value(first->second.data(), first->second.size());
            constexpr std::string_view prefix = "Bearer ";
            if (!value.starts_with(prefix))
            {
                return {};
            }
            return std::string(value.substr(prefix.size()));
        }

        enum class Permission : std::uint8_t
        {
            logout,
            query_capabilities,
            query_server_status,
            query_files,
            download_file,
            upload_file,
        };
        auto allowed(const security::Principal& principal, Permission permission) -> bool
        {
            if (permission == Permission::query_server_status)
                return principal.id_ != data::User::invalid_id_ &&
                       principal.auth_ == data::User::Auth::administrator;
            if (principal.id_ == data::User::invalid_id_ ||
                (permission != Permission::logout && permission != Permission::query_capabilities &&
                 permission != Permission::query_files && permission != Permission::download_file &&
                 permission != Permission::upload_file))
            {
                return false;
            }
            return principal.auth_ == data::User::Auth::normal ||
                   principal.auth_ == data::User::Auth::administrator;
        }

        auto authorize(security::Authentication& authentication, const std::string& token,
                       bool ready, Permission permission, std::int64_t* owner = nullptr,
                       bool* administrator = nullptr) -> ::grpc::Status
        {
            using enum ::grpc::StatusCode;
            if (!ready)
                return {UNAVAILABLE, "Server unavailable"};
            auto principal = authentication.authenticate(token);
            if (!principal)
                return {UNAUTHENTICATED, "Authentication required"};
            if (!allowed(*principal, permission))
                return {PERMISSION_DENIED, "Permission denied"};
            if (administrator)
                *administrator = allowed(*principal, Permission::query_server_status);
            if (owner)
                *owner = principal->id_;
            return ::grpc::Status::OK;
        }

        auto failure() -> ::grpc::Status
        {
            using enum ::grpc::StatusCode;
            try
            {
                throw;
            }
            catch (const tx::SessionError& error)
            {
                return {error.missing_ ? NOT_FOUND : FAILED_PRECONDITION, error.what()};
            }
            catch (const tx::BatchBusy&)
            {
                return {RESOURCE_EXHAUSTED, "Too many batch downloads"};
            }
            catch (const tx::PartialPublication& error)
            {
                return {INTERNAL,
                        "Partial archive publication: " + std::to_string(error.published_)};
            }
            catch (const tx::UploadError& error)
            {
                using enum tx::Issue;
                switch (error.issue_)
                {
                case invalid:
                    return {INVALID_ARGUMENT, error.what()};
                case missing:
                    return {NOT_FOUND, error.what()};
                case conflict:
                case expired:
                case uncertain:
                    return {FAILED_PRECONDITION, error.what()};
                case digest:
                    return {DATA_LOSS, error.what()};
                case exists:
                    return {ALREADY_EXISTS, error.what()};
                case busy:
                    return {ABORTED, error.what()};
                case limit:
                    return {RESOURCE_EXHAUSTED, error.what()};
                case denied:
                    return {PERMISSION_DENIED, error.what()};
                }
            }
            catch (const work::WorkException& error)
            {
                switch (error.code())
                {
                case work::WorkError::busy:
                    return {RESOURCE_EXHAUSTED, "File service busy"};
                case work::WorkError::cancelled:
                    return {CANCELLED, "Request cancelled"};
                case work::WorkError::timed_out:
                case work::WorkError::stopping:
                    return {UNAVAILABLE, "Server stopping"};
                }
            }
            catch (const std::invalid_argument&)
            {
                return {INVALID_ARGUMENT, "Expected an absolute path"};
            }
            catch (const std::length_error&)
            {
                return {RESOURCE_EXHAUSTED, "File entry too large"};
            }
            catch (const std::system_error& error)
            {
                const auto code = error.code();
                if (code == std::errc::no_such_file_or_directory ||
                    code == std::errc::not_a_directory)
                    return {NOT_FOUND, "Path not found"};
                if (code == std::errc::permission_denied ||
                    code == std::errc::operation_not_permitted)
                    return {PERMISSION_DENIED, "Permission denied"};
                if (code == std::errc::invalid_argument || code == std::errc::filename_too_long ||
                    code == std::errc::illegal_byte_sequence)
                    return {INVALID_ARGUMENT, "Invalid path"};
                if (code == std::errc::no_space_on_device)
                    return {RESOURCE_EXHAUSTED, "Insufficient disk space"};
                if (code == std::errc::operation_not_supported)
                    return {FAILED_PRECONDITION, "Unsupported file type"};
            }
            catch (...)
            {
            }
            // Filesystem exceptions may contain the complete path.
            return {INTERNAL, "File operation failed"};
        }

        struct Request
        {
                ::grpc::CallbackServerContext& context_;
                security::Authentication& authentication_;
                work::WorkManager& workers_;
                bool ready_;
                std::string token_;
                Permission permission_ = Permission::query_files;
                std::int64_t owner_{};

                void check(std::stop_token stop) const
                {
                    if (workers_.stopToken().stop_requested())
                        throw work::WorkException(work::WorkError::stopping);
                    if (stop.stop_requested() || context_.IsCancelled())
                        throw work::WorkException(work::WorkError::cancelled);
                }
        };

        using SearchWriter = agrpc::ServerWriteReactor<v1::SearchFilesResponse>;
        auto searchFiles(SearchWriter& reactor, Request& call, std::stop_token stop,
                         const v1::SearchFilesRequest& request,
                         service::files::SearchBudget& budget) -> cobalt::task<::grpc::Status>
        {
            service::files::SearchPermit permit(budget, call.owner_);
            std::optional<service::files::FileSearch> cursor;
            auto read = [&]() -> std::optional<v1::SearchFilesResponse>
            {
                call.check(stop);
                if (!cursor)
                    cursor.emplace(service::grpc::searchOptions(request));
                auto batch = cursor->next(stop);
                if (batch.files_.empty() && !batch.notify_)
                    return {};
                return service::grpc::searchResponse(std::move(batch));
            };
            for (;;)
            {
                call.check(stop);
                auto response = co_await work::run(call.workers_, work::WorkKind::file, read, stop);
                call.check(stop);
                if (!response)
                    continue;
                reactor.initiate_write(*response);
                if (!(co_await reactor.wait_for_write(cobalt::use_op)))
                    throw work::WorkException(work::WorkError::cancelled);
                if (response->has_summary())
                    co_return ::grpc::Status::OK;
            }
        }

        using Writer = agrpc::ServerWriteReactor<v1::ListFilesResponse>;

        auto listFiles(Writer& reactor, Request& call, std::stop_token stop,
                       const v1::ListFilesRequest& request, std::counting_semaphore<32>& listings)
            -> cobalt::task<::grpc::Status>
        {
            if (!listings.try_acquire())
                throw work::WorkException(work::WorkError::busy);
            boost::scope::scope_exit release([&] { listings.release(); });
            std::optional<service::grpc::FileListing> cursor;
            do
            {
                call.check(stop);
                auto next = [&]
                {
                    call.check(stop);
                    if (!cursor)
                        cursor.emplace(request.path(), request.inspect_links());
                    return cursor->next(stop);
                };
                auto batch =
                    co_await work::run(call.workers_, work::WorkKind::file, std::move(next), stop);
                call.check(stop);
                if (batch.files_size() == 0)
                    break;

                // The file permit has been released. Keep the message alive through OnWriteDone.
                reactor.initiate_write(batch);
                if (!(co_await reactor.wait_for_write(cobalt::use_op)))
                    throw work::WorkException(work::WorkError::cancelled);
            }
            while (!cursor->done());
            co_return ::grpc::Status::OK;
        }

        auto getFileInfo(Request& call, std::stop_token stop, const v1::GetFileInfoRequest& request,
                         v1::GetFileInfoResponse& response) -> cobalt::task<::grpc::Status>
        {
            auto query = [&]
            {
                call.check(stop);
                return service::grpc::getFileInfo(request);
            };
            response =
                co_await work::run(call.workers_, work::WorkKind::file, std::move(query), stop);
            co_return ::grpc::Status::OK;
        }

        using ArchiveWriter = agrpc::ServerWriteReactor<v1::DownloadArchiveResponse>;

        auto archiveFailure(tx::ArchiveError error) -> ::grpc::Status
        {
            using enum ::grpc::StatusCode;
            using enum tx::ArchiveError;
            switch (error)
            {
            case invalid:
                return {INVALID_ARGUMENT, "Invalid archive request"};
            case missing:
                return {NOT_FOUND, "Source not found"};
            case denied:
                return {PERMISSION_DENIED, "Permission denied"};
            case conflict:
                return {ALREADY_EXISTS, "Conflicting archive entries"};
            case too_large:
                return {RESOURCE_EXHAUSTED, "Archive request too large"};
            default:
                return {INTERNAL, "Cannot prepare archive"};
            }
        }
        auto downloadArchive(ArchiveWriter& reactor, Request& call, std::stop_token stop,
                             const v1::DownloadArchiveRequest& request,
                             std::counting_semaphore<32>& downloads, tx::TransferTaskService* tasks)
            -> cobalt::task<::grpc::Status>
        {
            if (!downloads.try_acquire())
                throw work::WorkException(work::WorkError::busy);
            boost::scope::scope_exit release([&] { downloads.release(); });
            auto flow = tx::admit(call.workers_.transfers_, call.owner_, tx::Direction::send);
            if (!flow)
                throw work::WorkException(work::WorkError::busy);
            const auto active = call.workers_.trackTransfer();
            auto prepare = [&]() -> std::expected<tx::ArchivePlan, tx::ArchiveError>
            {
                call.check(stop);
                tx::ArchiveRequest options;

                if (request.has_incremental())
                {
                    if (!tasks || request.has_tree() || request.has_linked() ||
                        request.paths_size())
                        return std::unexpected(tx::ArchiveError::invalid);
                    auto p = tasks->incremental_.consume(
                        call.owner_, service::grpc::decodeTicket(request.incremental()), true);
                    auto plan = p->sending();
                    if (!plan || request.method() != plan->profile_->method_ ||
                        request.codec() != plan->profile_->codec_ || !request.has_level() ||
                        request.level() != plan->level_)
                        return std::unexpected(tx::ArchiveError::invalid);
                    return plan;
                }
                if ((request.has_tree() || request.has_linked()) &&
                    (request.ByteSizeLong() > tx::archive_request_bytes ||
                     request.tree().paths_size() > static_cast<int>(tx::archive_tree_selections) ||
                     request.linked().tree().paths_size() >
                         static_cast<int>(tx::archive_tree_selections)))
                    return std::unexpected(tx::ArchiveError::too_large);
                if (!service::grpc::linkwire::readSelection(options, request,
                                                            tx::archive_tree_selections) ||
                    options.links_ == utils::compression::ArchiveLinks::copy)
                    return std::unexpected(tx::ArchiveError::invalid);
                options.method_ = request.method();
                options.codec_ = request.codec();
                if (request.has_level())
                    options.level_ = request.level();
                return tx::prepareArchive(options, stop);
            };
            auto plan = co_await work::run(call.workers_, work::WorkKind::file, prepare, stop);
            if (!plan)
                co_return archiveFailure(plan.error());
            auto permit = co_await call.workers_.acquire(work::WorkKind::stream_output, stop);
            call.check(stop);
            v1::DownloadArchiveResponse message;
            auto* header = message.mutable_header();
            header->set_relative_paths(plan->relative_ || request.has_tree() ||
                                       request.linked().has_tree());
            if (!plan->plan_digest_.empty())
                header->set_plan_sha256(plan->plan_digest_);
            header->set_preserve_links(plan->links_);
            header->set_method(plan->profile_->method_);
            header->set_codec(plan->profile_->codec_);
            header->set_extension(plan->profile_->extension_);
            header->set_level(plan->level_);
            tx::ArchiveReader archive(std::move(*plan), permit,
                                      co_await cobalt::this_coro::executor, stop);
            std::uint64_t offset{};
            for (;;)
            {
                call.check(stop);
                reactor.initiate_write(message);
                if (!co_await reactor.wait_for_write(cobalt::use_op))
                    throw work::WorkException(work::WorkError::cancelled);
                call.check(stop);
                auto* chunk = message.mutable_chunk();
                auto& bytes = *chunk->mutable_data();
                std::optional<tx::RateGrant> grant;
                if (flow->limited())
                    grant.emplace(co_await flow->acquire(tx::chunk_bytes, stop));
                bytes.resize(grant ? grant->size() : tx::chunk_bytes);
                const auto n = co_await archive.read(bytes);
                if (grant)
                    grant->commit(n);
                if (!n)
                    break;
                bytes.resize(n);
                chunk->set_offset(offset);
                offset += n;
            }
            co_return ::grpc::Status::OK;
        }
        using DownloadWriter = agrpc::ServerWriteReactor<v1::DownloadFileResponse>;

        auto downloadFile(DownloadWriter& reactor, Request& call, std::stop_token stop,
                          const v1::DownloadFileRequest& request,
                          std::counting_semaphore<32>& downloads) -> cobalt::task<::grpc::Status>
        {
            if (!downloads.try_acquire())
                throw work::WorkException(work::WorkError::busy);
            boost::scope::scope_exit release([&] { downloads.release(); });
            auto flow = tx::admit(call.workers_.transfers_, call.owner_, tx::Direction::send);
            if (!flow)
                throw work::WorkException(work::WorkError::busy);
            const auto active = call.workers_.trackTransfer();
            const auto executor = co_await cobalt::this_coro::executor;
            auto file = std::make_shared<service::grpc::Download>(executor);
            v1::DownloadFileResponse message;
            auto open = [&]
            {
                call.check(stop);
                return file->open(request, *message.mutable_header());
            };
            auto status = co_await work::run(call.workers_, work::WorkKind::file, open, stop,
                                             work::WorkPolicy::admitted_transfer);
            if (!status.ok())
                co_return status;

            {
                // Cancellation may originate on the shutdown thread. Only the strand can
                // interrupt a read, and a posted cancellation must not keep a file open.
                std::stop_callback cancel(stop,
                                          [executor, weak = std::weak_ptr(file)]
                                          {
                                              asio::post(executor,
                                                         [weak]
                                                         {
                                                             if (auto current = weak.lock())
                                                                 current->cancel();
                                                         });
                                          });
                for (;;)
                {
                    call.check(stop);
                    reactor.initiate_write(message);
                    if (!(co_await reactor.wait_for_write(cobalt::use_op)))
                        throw work::WorkException(work::WorkError::cancelled);
                    if (file->done())
                        break;

                    // Replace the header or reuse the last payload only after OnWriteDone.
                    call.check(stop);
                    const std::size_t max_chunk =
                        request.max_chunk_bytes()
                            ? std::clamp<std::size_t>(request.max_chunk_bytes(), 1,
                                                      tx::stream_chunk_bytes)
                            : tx::chunk_bytes;
                    std::optional<tx::RateGrant> grant;
                    if (flow->limited())
                        grant.emplace(co_await flow->acquire(max_chunk, stop));
                    status = co_await file->read(*message.mutable_chunk(),
                                                 grant ? grant->size() : max_chunk);
                    if (grant && status.ok())
                        grant->commit(message.chunk().data().size());
                    if (!status.ok())
                        co_return status;
                }
            }
            call.check(stop);
            auto verify = [&]
            {
                call.check(stop);
                return file->verify();
            };
            co_return co_await work::run(call.workers_, work::WorkKind::file, verify, stop,
                                         work::WorkPolicy::admitted_transfer);
        }

        using ArchiveUploadReader = agrpc::ServerReadReactor<v1::UploadArchiveRequest>;
        struct ArchiveSource
        {
                ArchiveUploadReader& reactor_;
                tx::TransferFlow& flow_;
                Request& call_;
                std::stop_token stop_;
                auto receive(tx::ArchiveReceiver& receiver) -> cobalt::task<std::string>
                {
                    std::string digest;
                    v1::UploadArchiveRequest message;
                    for (;;)
                    {
                        call_.check(stop_);
                        message.Clear();
                        reactor_.initiate_read(message);
                        const auto read = co_await reactor_.wait_for_read(cobalt::use_op);
                        call_.check(stop_);
                        if (!read)
                            break;
                        if (!digest.empty())
                            throw tx::UploadError(tx::Issue::invalid,
                                                  "Message after archive commit");
                        if (message.has_chunk())
                        {
                            const auto& chunk = message.chunk();
                            if (flow_.limited())
                                co_await flow_.consume(chunk.data().size(), stop_);
                            if (!co_await receiver.append(chunk.offset(), std::span(chunk.data())))
                                co_return std::string{};
                        }
                        else if (message.has_commit() && message.commit().sha256().size() == 32 &&
                                 message.commit().archive_size() == receiver.received())
                        {
                            digest = message.commit().sha256();
                        }
                        else
                            throw tx::UploadError(tx::Issue::invalid, "Invalid archive message");
                    }
                    if (digest.empty())
                        throw tx::UploadError(tx::Issue::invalid, "Missing archive commit");
                    co_return digest;
                }
        };
        void describeArchive(const tx::ArchiveReceipt& r, v1::UploadArchiveResponse& out)
        {
            out.set_archive_size(r.archive_size_);
            out.set_extracted_size(r.extracted_size_);
            out.set_file_count(r.files_);
            out.set_directory_count(r.directories_);
            if (r.skipped_)
                service::grpc::skipwire::describe(out, *r.skipped_);
            if (r.links_)
            {
                auto* stats = out.mutable_links();
                stats->set_symbolic(r.links_->symbolic_);
                stats->set_hard(r.links_->hard_);
                stats->set_copied_symbolic(r.links_->copied_symbolic_);
                stats->set_copied_hard(r.links_->copied_hard_);
                stats->set_copied_bytes(r.links_->copied_bytes_);
            }
            if (r.incremental_)
                service::grpc::encodeIncremental(*r.incremental_, *out.mutable_incremental());
            out.set_sha256(r.digest_);
        }
        auto uploadArchive(ArchiveUploadReader& reactor, Request& call, std::stop_token stop,
                           tx::TransferTaskService* tasks, v1::UploadArchiveResponse& response)
            -> cobalt::task<::grpc::Status>
        {
            v1::UploadArchiveRequest first;
            reactor.initiate_read(first);
            const auto read = co_await reactor.wait_for_read(cobalt::use_op);
            call.check(stop);
            if (!read || !first.has_header())
                co_return ::grpc::Status(::grpc::INVALID_ARGUMENT, "Expected archive header");
            const auto& in = first.header();
            tx::ArchiveUploadHeader header{in.directory(),
                                           in.method(),
                                           in.codec(),
                                           {},
                                           utils::compression::archiveConflict(in.confirmed())};

            if (in.has_incremental())
            {
                if (!tasks || !in.directory().empty() || in.has_linked() || in.confirmed() ||
                    in.has_skip_existing_directory() || in.has_skip_identical_directory() ||
                    in.has_overwrite_if_different_directory())
                    co_return ::grpc::Status(::grpc::INVALID_ARGUMENT,
                                             "Invalid incremental header");
                header.plan_ = tasks->incremental_.consume(
                    call.owner_, service::grpc::decodeTicket(in.incremental()), false);
                header.directory_ = header.plan_->target_.directory_;
                header.conflict_ = header.plan_->target_.conflict_;
            }
            else if (!service::grpc::skipwire::readDirectory(in, header.conflict_,
                                                             header.directory_) ||
                     (in.has_linked() && skipsExisting(header.conflict_)))
                co_return ::grpc::Status(::grpc::INVALID_ARGUMENT, "Invalid archive destination");
            if (in.has_level())
                header.level_ = in.level();
            if (in.has_linked())
            {
                if (!tasks || !tasks->allow_archive_links_)
                    co_return ::grpc::Status(::grpc::PERMISSION_DENIED,
                                             "Link restoration disabled");
                header.links_ = service::grpc::linkwire::decode(in.linked().options());
                if (!in.directory().empty() ||
                    header.links_ == utils::compression::ArchiveLinks::off)
                    co_return ::grpc::Status(::grpc::INVALID_ARGUMENT,
                                             "Invalid archive link options");
                header.directory_ = in.linked().directory();
            }
            if (in.has_receipt_id())
            {
                header.receipt_id_ = in.receipt_id();
                header.owner_ = call.owner_;
                if (tasks)
                    header.receipts_ = &tasks->receipts_;
            }
            auto flow = tx::admit(call.workers_.transfers_, call.owner_, tx::Direction::receive);
            if (!flow)
                throw work::WorkException(work::WorkError::busy);
            ArchiveSource source{reactor, *flow, call, stop};
            auto receipt = co_await tx::receiveArchive(
                call.workers_, header, pro::make_proxy_view<tx::ArchiveUploadSource>(source), stop);
            describeArchive(receipt, response);
            if (header.receipt_id_)
                response.set_receipt_id(*header.receipt_id_);
            co_return ::grpc::Status::OK;
        }

        using UploadReader = agrpc::ServerReadReactor<v1::UploadFileRequest>;

        auto uploadFile(UploadReader& reactor, Request& call, std::stop_token stop,
                        v1::UploadFileResponse& response, std::counting_semaphore<32>& uploads)
            -> cobalt::task<::grpc::Status>
        {
            if (!uploads.try_acquire())
                throw work::WorkException(work::WorkError::busy);
            boost::scope::scope_exit release([&] { uploads.release(); });
            auto flow = tx::admit(call.workers_.transfers_, call.owner_, tx::Direction::receive);
            if (!flow)
                throw work::WorkException(work::WorkError::busy);
            const auto active = call.workers_.trackTransfer();
            const auto executor = co_await cobalt::this_coro::executor;
            v1::UploadFileRequest message;
            reactor.initiate_read(message);
            const bool first = co_await reactor.wait_for_read(cobalt::use_op);
            call.check(stop);
            if (!first || !message.has_header())
                co_return ::grpc::Status(::grpc::INVALID_ARGUMENT, "Expected upload header");

            std::optional<service::grpc::Upload> upload;
            auto open = [&]
            {
                call.check(stop);
                return upload.emplace().open(message.header(), executor);
            };
            auto status = co_await work::run(call.workers_, work::WorkKind::file, open, stop,
                                             work::WorkPolicy::admitted_transfer);
            if (!status.ok())
                co_return status;

            try
            {
                while (status.ok())
                {
                    // Retain the protobuf storage through async_write, with only one read
                    // outstanding. A commit still requires a clean end of stream.
                    call.check(stop);
                    message.Clear();
                    reactor.initiate_read(message);
                    const bool read = co_await reactor.wait_for_read(cobalt::use_op);
                    call.check(stop);
                    if (!read)
                        break;
                    if (flow->limited() && message.has_chunk() &&
                        message.chunk().data().size() <= tx::stream_chunk_bytes)
                        co_await flow->consume(message.chunk().data().size(), stop);
                    status = co_await upload->accept(message, tx::stream_chunk_bytes);
                }
            }
            catch (...)
            {
                status = failure();
            }

            // Even a cancelled reader needs cleanup. Check again after close, immediately
            // before the no-replace move or the explicitly confirmed replacement.
            auto finish = [&]() -> ::grpc::Status
            {
                boost::scope::scope_exit cleanup([&] { upload.reset(); });
                if (!status.ok())
                    return status;
                call.check(stop);
                auto closed = upload->close();
                if (!closed.ok())
                    return closed;
                call.check(stop);
                if (std::chrono::system_clock::now() >= call.context_.deadline())
                    return {::grpc::DEADLINE_EXCEEDED, "Upload deadline exceeded"};
                return upload->publish(response);
            };
            co_return co_await work::run(call.workers_, work::WorkKind::file, finish, {},
                                         work::WorkPolicy::admitted_transfer);
        }

        // asio-grpc signals the finish event from OnCancel as well as OnDone. Register
        // once, before admission, so that a cancelled waiter leaves the worker queue.
        template <class Reactor>
        auto watchFinish(asio::executor_arg_t, cobalt::executor, Reactor& reactor,
                         std::stop_source stop) -> cobalt::promise<void>
        {
            if (!(co_await reactor.wait_for_finish(cobalt::use_op)))
                stop.request_stop();
        }

        template <class Reactor, class Query>
        auto serve(agrpc::ReactorPtr<Reactor> reactor, Request call, Query query)
            -> cobalt::task<void>
        {
            const auto executor = co_await cobalt::this_coro::executor;
            std::stop_source stop;
            std::stop_callback shutdown(call.workers_.stopToken(), [&] { stop.request_stop(); });
            auto finished = watchFinish(asio::executor_arg, executor, *reactor, stop);
            decltype(call.workers_.admit(executor)) activity;
            ::grpc::Status status;
            try
            {
                status = authorize(call.authentication_, call.token_, call.ready_, call.permission_,
                                   &call.owner_);
                if (status.ok())
                {
                    call.check(stop.get_token());
                    activity = call.workers_.admit(executor);
                    status = co_await query(*reactor, call, stop.get_token());
                    call.check(stop.get_token());
                }
            }
            catch (...)
            {
                status = failure();
            }
            reactor->initiate_finish(std::move(status));
            co_await finished;
        }

        template <class Reactor, class Query>
        auto startCall(const asio::any_io_executor& executor, Request call, Query query)
        {
            auto strand = asio::make_strand(executor);
            auto reactor = agrpc::make_reactor<Reactor>(strand);
            auto* result = reactor->get();
            asio::post(strand,
                       [strand, operation = std::move(reactor), call = std::move(call),
                        query = std::move(query)]() mutable
                       {
                           cobalt::spawn(
                               strand,
                               serve(std::move(operation), std::move(call), std::move(query)),
                               asio::detached);
                       });
            return result;
        }

        void writeTask(const tx::TaskSnapshot& in, v1::TransferTask& out)
        {
            out.set_receipt_id(in.receipt_id_);
            out.set_receipt_recovered(in.recovered_);
            out.set_restored(in.restored_);
            out.set_progress_incomplete(in.progress_incomplete_);
            out.set_skip_existing(skipsExisting(in.conflict_));
            if (comparesExisting(in.conflict_))
                out.set_conflict_policy(std::string(comparisonName(in.conflict_)));
            if (in.compared_)
                out.set_compared_bytes(*in.compared_);
            if (in.skipping_)
                service::grpc::skipwire::describe(*out.mutable_skipping(), *in.skipping_);
            if (in.can_verify_)
                out.set_can_verify(*in.can_verify_);
            out.set_task_id(tx::binary(in.id_, 16));
            out.set_instance_id(tx::binary(in.instance_id_, 16));
            out.set_hidden(in.hidden_);
            out.set_display_name(in.display_name_);
            out.set_name_version(in.name_version_);
            out.set_limit_bytes_per_second(in.limit_);
            out.set_effective_limit_bytes_per_second(in.effective_limit_);
            out.set_rate_limited(in.rate_limited_);
            out.set_throttle_wait_ms(in.throttle_wait_ms_);
            out.set_limit_version(in.limit_version_);
            out.set_proxy_type(in.proxy_type_);
            out.set_delta_phase(in.delta_phase_);
            out.set_resume_id(in.resume_id_);
            out.set_previous_task(in.previous_task_);
            out.set_can_resume(in.can_resume_);
            out.set_retained_files(in.retained_files_);
            out.set_retained_bytes(in.retained_bytes_);
            if (in.hello_bytes_)
                out.set_tls_hello_record_bytes(*in.hello_bytes_);
            if (in.peer_protocol_)
            {
                const bool grpc = *in.peer_protocol_ == tx::PeerProtocol::grpc;
                out.set_peer_protocol(grpc ? v1::PEER_GRPC : v1::PEER_HTTPS);
                if (grpc)
                    out.set_confirmed(in.conflict_ ==
                                      utils::compression::ArchiveConflictPolicy::overwrite);
            }
            auto* pull = in.pull_protocol_ ? out.mutable_archive_pull() : nullptr;
            if (pull)
            {
                pull->set_protocol(*in.pull_protocol_ == tx::PeerProtocol::grpc ? v1::PEER_GRPC
                                                                                : v1::PEER_HTTPS);
                pull->set_confirmed(in.conflict_ ==
                                    utils::compression::ArchiveConflictPolicy::overwrite);
                pull->set_digest_verified(in.digest_verified_);
            }
            auto* verified = in.verified_https_ ? out.mutable_verified_https_upload() : nullptr;
            if (verified)
                verified->set_confirmed(in.conflict_ ==
                                        utils::compression::ArchiveConflictPolicy::overwrite);
            if (in.receipt_)
            {
                auto* r = pull       ? pull->mutable_receipt()
                          : verified ? verified->mutable_receipt()
                                     : out.mutable_archive_receipt();
                describeArchive(*in.receipt_, *r);
            }
            if (in.published_)
            {
                if (pull)
                    pull->set_published_files(*in.published_);
                else if (verified)
                    verified->set_published_files(*in.published_);
                else
                    out.set_published_files(*in.published_);
            }
            out.set_kind(in.kind_ == tx::TaskKind::batch_upload ? v1::BATCH_UPLOAD
                                                                : v1::DOWNLOAD_AND_EXTRACT);
            switch (in.state_)
            {
            case tx::TaskState::queued:
                out.set_state(v1::QUEUED);
                break;
            case tx::TaskState::running:
                out.set_state(v1::RUNNING);
                break;
            case tx::TaskState::stopping:
                out.set_state(v1::STOPPING);
                break;
            case tx::TaskState::succeeded:
                out.set_state(v1::SUCCEEDED);
                break;
            case tx::TaskState::failed:
                out.set_state(v1::FAILED);
                break;
            case tx::TaskState::stopped:
                out.set_state(v1::STOPPED);
                break;
            case tx::TaskState::uncertain:
                out.set_state(v1::UNCERTAIN);
                break;
            }
            out.set_created_at_ms(in.created_);
            if (in.started_)
                out.set_started_at_ms(in.started_);
            if (in.finished_)
                out.set_finished_at_ms(in.finished_);
            if (!in.error_.empty())
                out.set_error_code(in.error_);
            auto& p = *out.mutable_progress();
            p.set_current_file(in.file_);
            p.set_current_file_bytes(in.written_);
            if (in.size_)
                p.set_current_file_size(*in.size_);
            p.set_processed_files(in.files_);
            if (in.count_)
                p.set_total_files(*in.count_);
            p.set_transferred_bytes(in.transferred_);
            p.set_processed_bytes(in.processed_);
            if (in.received_)
                p.set_received_files(*in.received_);
        }

        auto taskFailure(tx::TaskError error) -> ::grpc::Status
        {
            using enum ::grpc::StatusCode;
            switch (error)
            {
            case tx::TaskError::missing:
                return {NOT_FOUND, "Task unavailable"};
            case tx::TaskError::invalid:
                return {INVALID_ARGUMENT, "Invalid task request"};
            case tx::TaskError::conflict:
                return {ABORTED, "Task instance or name has changed"};
            case tx::TaskError::duplicate:
                return {ALREADY_EXISTS, "Task ID already registered"};
            case tx::TaskError::busy:
                return {RESOURCE_EXHAUSTED, "Transfer queue full"};
            case tx::TaskError::unavailable:
                return {UNAVAILABLE, "Task history unavailable"};
            case tx::TaskError::draining:
                return {UNAVAILABLE, "Server stopping"};
            }
            return {INTERNAL, "Task error"};
        }

        auto taskReply(tx::TaskResult result, v1::TransferTask& out) -> ::grpc::Status
        {
            if (result)
            {
                writeTask(*result, out);
                return ::grpc::Status::OK;
            }
            return taskFailure(result.error());
        }

        void setProxy(tx::TaskRequest& in, const v1::TransferProxy& proxy)
        {
            in.proxy_type_ = proxy.type();
            in.proxy_host_ = proxy.host();
            in.proxy_port_ = proxy.port();
            in.proxy_username_ = proxy.username();
            in.proxy_password_ = proxy.password();
        }

        void describeBatch(const tx::BatchInfo& in, v1::BatchDownloadInfo& out)
        {
            out.set_batch_id(in.id_);
            out.set_path(in.path_);
            out.set_file_count(in.files_);
            out.set_directory_count(in.directories_);
            out.set_expires_at_ms(in.expires_);
            out.set_total_bytes(in.bytes_);
        }

        auto batchControl(Request& call, std::stop_token stop, tx::BatchDownloadService* batches,
                          const v1::CreateBatchDownloadLinksRequest* create,
                          v1::CreateBatchDownloadLinksResponse* result,
                          v1::ListBatchDownloadLinksResponse* list,
                          const v1::RevokeBatchDownloadLinksRequest* revoke)
            -> cobalt::task<::grpc::Status>
        {
            if (!batches)
                co_return ::grpc::Status(::grpc::UNAVAILABLE, "Service unavailable");
            asio::random_access_file file(co_await cobalt::this_coro::executor);
            auto invoke = [&]() -> ::grpc::Status
            {
                auto check = [&] { call.check(stop); };
                check();
                if (create)
                {
                    auto batch =
                        batches->create(call.owner_, call.token_, create->path(), file, check);
                    describeBatch(batch.info_, *result->mutable_batch());
                    for (auto& item : batch.items_)
                    {
                        auto* out = result->add_items();
                        out->set_name(std::move(item.name_));
                        out->set_key(std::move(item.key_));
                    }
                }
                else if (list)
                {
                    for (const auto& batch : batches->list(call.owner_))
                        describeBatch(batch, *list->add_batches());
                }
                else
                {
                    if (revoke->batch_id().size() != 32 ||
                        revoke->batch_id().find_first_not_of("0123456789abcdef") !=
                            std::string::npos)
                        return {::grpc::INVALID_ARGUMENT, "Invalid batch id"};
                    if (!batches->revoke(call.owner_, revoke->batch_id()))
                        return {::grpc::NOT_FOUND, "Batch not found"};
                }
                return ::grpc::Status::OK;
            };
            co_return co_await work::run(call.workers_, work::WorkKind::file, invoke, stop);
        }

        void stats(const repository::FileDeltaRecord& d, v1::FileDeltaStats& out)
        {
            out.set_version(1);
            out.set_fallback(d.fallback_);
            out.set_reused_bytes(d.reused_);
            out.set_literal_bytes(d.literal_);
            out.set_signature_bytes(d.signatures_);
            out.set_source_sha256(d.digest_);
        }
        void receipt(const tx::UploadRecord& r, v1::UploadReceipt& out)
        {
            out.set_upload_id(r.id_);
            out.set_bytes_written(r.size_);
            out.set_sha256(r.digest_);
            out.set_committed_at_ms(r.committed_);
            if (r.delta_.enabled_)
                stats(r.delta_, *out.mutable_delta());
        }
        void describe(const tx::UploadRecord& r, v1::UploadStatus& out)
        {
            out.set_upload_id(r.id_);
            out.set_state(r.state_);
            out.set_file_size(r.size_);
            out.set_committed_offset(r.offset_);
            out.set_expires_at_ms(r.expires_);
            if (!r.digest_.empty())
                receipt(r, *out.mutable_receipt());
            out.set_prefix_sha256(r.prefix_);
            out.set_directory(r.directory_);
            out.set_file_name(r.name_);
            out.set_digest_mode(r.expected_.empty() ? v1::STREAMING : v1::PRECOMPUTED);
            out.set_verified_bytes(r.state_ == "VERIFYING" ? r.verified_ : r.offset_);
            if (r.delta_.enabled_)
                stats(r.delta_, *out.mutable_delta());
        }
        auto
        control(Request& call, std::stop_token stop, tx::UploadService* uploads,
                std::function<void(tx::UploadService&, std::int64_t, const std::function<void()>&)>
                    operation) -> cobalt::task<::grpc::Status>
        {
            if (!uploads)
                co_return ::grpc::Status(::grpc::PERMISSION_DENIED, "Resumable upload disabled");
            auto invoke = [&]
            {
                auto check = [&]
                {
                    call.check(stop);
                    if (std::chrono::system_clock::now() >= call.context_.deadline())
                        throw work::WorkException(work::WorkError::cancelled);
                };
                check();
                operation(*uploads, call.owner_, check);
            };
            co_await work::run(call.workers_, work::WorkKind::file, invoke, stop);
            co_return ::grpc::Status::OK;
        }
        using DeltaReader = agrpc::ServerReadReactor<v1::WriteUploadDeltaRequest>;
        auto writeDelta(DeltaReader& reactor, Request& call, std::stop_token stop,
                        tx::UploadService* uploads, v1::UploadStatus& response)
            -> cobalt::task<::grpc::Status>
        {
            if (!uploads)
                co_return ::grpc::Status(::grpc::PERMISSION_DENIED, "Resumable upload disabled");
            if (!uploads->writers_.try_acquire())
                throw work::WorkException(work::WorkError::busy);
            boost::scope::scope_exit release([&] { uploads->writers_.release(); });
            auto flow = tx::admit(call.workers_.transfers_, call.owner_, tx::Direction::receive);
            if (!flow)
                throw work::WorkException(work::WorkError::busy);
            const auto active = call.workers_.trackTransfer();
            std::unique_ptr<tx::UploadWriter> writer;
            ::grpc::Status result;
            v1::WriteUploadDeltaRequest input;
            v1::UploadPartDigest part;
            try
            {
                unsigned count{};
                auto check = [&] { call.check(stop); };
                for (;;)
                {
                    input.Clear();
                    reactor.initiate_read(input);
                    const bool ok = co_await reactor.wait_for_read(cobalt::use_op);
                    check();
                    if (!ok)
                        break;
                    if (flow->limited() && (input.has_copy() || input.has_literal()))
                        co_await flow->consume(16 + input.literal().data().size(), stop);
                    auto accept = [&]
                    {
                        check();
                        if (part.length() || ++count > 4098)
                            throw tx::UploadError(tx::Issue::invalid, "Excess delta records");
                        if (!writer && input.has_header() && input.header().has_offset())
                        {
                            auto& header = input.header();
                            writer = uploads->open(call.owner_, header.upload_id(), header.offset(),
                                                   true, header.source_sha256(), header.fallback(),
                                                   header.prefix_digest());
                        }
                        else if (writer && input.has_copy())
                            writer->copy(input.copy().output_offset(), input.copy().basis_offset(),
                                         input.copy().length(), check);
                        else if (writer && input.has_literal())
                            writer->append(input.literal().offset(), input.literal().data(), check);
                        else if (writer && input.has_part_digest() && input.part_digest().length())
                            part = input.part_digest();
                        else
                            throw tx::UploadError(tx::Issue::invalid, "Invalid delta sequence");
                    };
                    co_await work::run(call.workers_, work::WorkKind::file, accept, stop);
                }
                if (!writer || !part.length())
                    throw tx::UploadError(tx::Issue::invalid, "Incomplete delta");
                auto finish = [&]
                {
                    check();
                    writer->checkpoint(part.offset(), part.length(), part.sha256(), part.prefix());
                    describe(writer->finish(), response);
                };
                co_await work::run(call.workers_, work::WorkKind::file, finish, stop);
            }
            catch (...)
            {
                result = failure();
            }
            auto cleanup = [&] { writer.reset(); };
            co_await work::run(call.workers_, work::WorkKind::file, cleanup);
            co_return result;
        }
        using PartReader = agrpc::ServerReadReactor<v1::WriteUploadRequest>;
        auto writeParts(PartReader& reactor, Request& call, std::stop_token stop,
                        tx::UploadService* uploads, v1::UploadStatus& response)
            -> cobalt::task<::grpc::Status>
        {
            if (!uploads)
                co_return ::grpc::Status(::grpc::PERMISSION_DENIED, "Resumable upload disabled");
            if (!uploads->writers_.try_acquire())
                throw work::WorkException(work::WorkError::busy);
            boost::scope::scope_exit release([&] { uploads->writers_.release(); });
            auto flow = tx::admit(call.workers_.transfers_, call.owner_, tx::Direction::receive);
            if (!flow)
                throw work::WorkException(work::WorkError::busy);
            const auto active = call.workers_.trackTransfer();
            v1::WriteUploadRequest input;
            std::unique_ptr<tx::UploadWriter> writer;
            ::grpc::Status result;
            try
            {
                struct WriteItem
                {
                        int kind_{};
                        std::uint64_t offset_{};
                        std::uint64_t length_{};
                        std::string data_;
                        bool flag_{};
                };
                constexpr std::size_t max_slots = 16;
                struct PipeState
                {
                        std::mutex mu_;
                        std::deque<WriteItem> q_;
                        std::exception_ptr err_;
                };
                auto pipe = std::make_shared<PipeState>();
                const auto conn_ex = co_await cobalt::this_coro::executor;
                std::optional<cobalt::promise<void>> active;
                auto drain = [&](asio::executor_arg_t, cobalt::executor) -> cobalt::promise<void>
                {
                    auto job = [pipe, &writer, &call, uploads, stop]()
                    {
                        while (true)
                        {
                            WriteItem item;
                            {
                                std::lock_guard lk(pipe->mu_);
                                if (pipe->q_.empty())
                                    return;
                                item = std::move(pipe->q_.front());
                                pipe->q_.pop_front();
                            }
                            call.check(stop);
                            if (item.kind_ == 0 && !writer)
                                writer = uploads->open(call.owner_, item.data_, item.offset_, false,
                                                       {}, false, item.flag_);
                            else if (item.kind_ == 1 && writer)
                                writer->append(item.offset_, item.data_, [&] { call.check(stop); });
                            else if (item.kind_ == 2 && writer)
                                writer->checkpoint(item.offset_, item.length_, item.data_,
                                                   item.flag_);
                            else
                                throw tx::UploadError(tx::Issue::invalid, "Invalid write sequence");
                        }
                    };
                    try
                    {
                        co_await work::run(call.workers_, work::WorkKind::file, job, stop);
                    }
                    catch (...)
                    {
                        std::lock_guard lk(pipe->mu_);
                        if (!pipe->err_)
                            pipe->err_ = std::current_exception();
                    }
                };
                auto flush_pipe = [&]() -> cobalt::task<void>
                {
                    while (true)
                    {
                        if (active)
                        {
                            co_await *active;
                            active.reset();
                        }
                        std::lock_guard lk(pipe->mu_);
                        if (pipe->err_)
                            std::rethrow_exception(pipe->err_);
                        if (pipe->q_.empty())
                            break;
                        active.emplace(drain(asio::executor_arg, conn_ex));
                    }
                };
                std::exception_ptr loop_err;
                try
                {
                    for (;;)
                    {
                        input.Clear();
                        reactor.initiate_read(input);
                        bool read = co_await reactor.wait_for_read(cobalt::use_op);
                        call.check(stop);
                        if (!read)
                            break;
                        if (flow->limited() && input.has_chunk())
                            co_await flow->consume(input.chunk().data().size(), stop);
                        WriteItem item;
                        if (input.has_header() && input.header().has_offset())
                        {
                            item.kind_ = 0;
                            item.offset_ = input.header().offset();
                            item.data_ = std::move(*input.mutable_header()->mutable_upload_id());
                            item.flag_ = input.header().prefix_digest();
                        }
                        else if (input.has_chunk())
                        {
                            item.kind_ = 1;
                            item.offset_ = input.chunk().offset();
                            item.data_ = std::move(*input.mutable_chunk()->mutable_data());
                        }
                        else if (input.has_part_digest())
                        {
                            item.kind_ = 2;
                            auto& d = *input.mutable_part_digest();
                            item.offset_ = d.offset();
                            item.length_ = d.length();
                            item.data_ = std::move(*d.mutable_sha256());
                            item.flag_ = d.prefix();
                        }
                        else
                            throw tx::UploadError(tx::Issue::invalid, "Invalid write sequence");
                        std::size_t qsz{};
                        {
                            std::lock_guard lk(pipe->mu_);
                            if (pipe->err_)
                                std::rethrow_exception(pipe->err_);
                            qsz = pipe->q_.size();
                        }
                        if (qsz >= max_slots && active)
                        {
                            co_await *active;
                            active.reset();
                            std::lock_guard lk(pipe->mu_);
                            if (pipe->err_)
                                std::rethrow_exception(pipe->err_);
                        }
                        bool need_spawn = false;
                        {
                            std::lock_guard lk(pipe->mu_);
                            pipe->q_.push_back(std::move(item));
                            need_spawn = !active.has_value();
                        }
                        if (active && active->ready())
                        {
                            co_await *active;
                            active.reset();
                            std::lock_guard lk(pipe->mu_);
                            if (pipe->err_)
                                std::rethrow_exception(pipe->err_);
                            need_spawn = !pipe->q_.empty();
                        }
                        if (need_spawn)
                            active.emplace(drain(asio::executor_arg, conn_ex));
                    }
                    co_await flush_pipe();
                }
                catch (...)
                {
                    loop_err = std::current_exception();
                }
                if (loop_err)
                {
                    try
                    {
                        co_await flush_pipe();
                    }
                    catch (...)
                    {
                    }
                    std::rethrow_exception(loop_err);
                }
                if (!writer)
                    throw tx::UploadError(tx::Issue::invalid, "Missing header");
                describe(writer->finish(), response);
            }
            catch (...)
            {
                result = failure();
            }
            auto cleanup = [&] { writer.reset(); };
            co_await work::run(call.workers_, work::WorkKind::file, cleanup);
            co_return result;
        }

        auto respond(agrpc::ReactorPtr<agrpc::ServerUnaryReactor> reactor,
                     transfer::v1::GetCapabilitiesResponse* response,
                     security::Authentication& authentication, std::string token, bool ready,
                     tx::UploadService* uploads, bool batches, bool sessions, bool tasks,
                     bool persistent, bool persistent_tasks, bool grpc_upload, bool pull,
                     bool grpc_pull, bool verified_upload, bool restore_links, bool resume,
                     bool monitor) -> cobalt::task<void>
        {
            ::grpc::Status status;
            try
            {
                bool administrator{};
                status = authorize(authentication, token, ready, Permission::query_capabilities,
                                   nullptr, &administrator);
                if (status.ok())
                {
                    service::grpc::getCapabilities(*response);
                    response->set_server_status(monitor && administrator);
                    response->set_batch_download_links(batches);
                    response->set_transfer_tasks(tasks);
                    response->mutable_archive_preflight()->set_peer(tasks);
                    response->mutable_archive_preflight()->set_content_peer(tasks);
                    response->mutable_archive_delta()->set_background_push(tasks);
                    response->mutable_archive_delta()->set_background_pull(tasks);
                    response->mutable_archive_incremental()->set_background_push(tasks);
                    response->mutable_archive_incremental()->set_background_pull(tasks);
                    if (tasks)
                    {
                        response->mutable_archive_conflicts()->set_background_push(true);
                        response->mutable_archive_conflicts()->set_background_pull(true);
                        response->mutable_archive_links()->set_extract_archive(restore_links);
                        *response->mutable_background_archive_links() = response->archive_links();
                        *response->mutable_background_archive_tree() = response->archive_tree();
                        response->set_task_rate_limit(true);
                        auto* naming = response->mutable_task_naming();
                        naming->set_version(1);
                        naming->set_max_code_points(tx::task_name_points);
                        naming->set_max_bytes(tx::task_name_bytes);
                        naming->set_rename(true);
                        auto* management = response->mutable_task_management();
                        management->set_version(1);
                        management->set_batch_stop(true);
                        management->set_history_visibility(true);
                        management->set_max_items(tx::task_management_limit);
                        auto* history = response->mutable_task_history();
                        history->set_persistent(persistent_tasks);
                        history->set_retention_seconds(repository::task_retention_seconds);
                        history->set_max_per_user(repository::task_owner_limit);
                        history->set_max_total(repository::task_total_limit);
                        auto* caps = response->mutable_archive_receipts();
                        caps->set_retention_seconds(tx::archive_retention_seconds);
                        caps->set_cross_protocol(true);
                        caps->set_persistent(persistent);
                    }
                    response->set_background_extraction(tasks);
                    response->set_background_batch_upload(tasks);
                    response->set_background_grpc_upload(grpc_upload);
                    response->set_background_verified_https_upload(verified_upload);
                    response->set_outbound_version(1);
                    response->set_background_archive_pull(pull);
                    response->set_background_grpc_pull(grpc_pull);
                    response->set_session_logout(sessions);
                    response->set_logout_all_sessions(sessions);
                    if (resume)
                    {
                        auto* caps = response->mutable_archive_resume();
                        caps->set_version(1);
                        caps->set_upload(persistent);
                        caps->set_download(true);
                        caps->set_peer(persistent_tasks);
                        caps->set_persistent(true);
                        caps->set_incremental(true);
                        caps->set_delta(true);
                        caps->set_retention_seconds(86400);
                        for (const auto& profile : utils::compression::archiveProfiles())
                            if (utils::compression::supportsIncremental(profile.method_))
                                caps->add_methods(std::string(profile.method_));
                    }
                    auto* estimate = response->mutable_delta_preflight();
                    estimate->set_version(1);
                    estimate->set_file_upload(uploads != nullptr);
                    estimate->set_file_download(true);
                    estimate->set_archive_upload(bool(tasks));
                    estimate->set_archive_download(bool(tasks));
                    estimate->set_archive_peer(bool(tasks));
                    estimate->set_storage_estimate(true);
                    estimate->set_traffic_estimate(true);
                    auto* delta = response->mutable_file_delta();
                    delta->set_version(1);
                    delta->set_upload(uploads != nullptr);
                    delta->set_download(true);
                    delta->set_weak_algorithm("rollsum32");
                    delta->set_strong_algorithm("sha256");
                    delta->set_min_file_bytes(4194304);
                    delta->set_max_file_bytes(68719476736ULL);
                    delta->set_max_blocks(65536);
                    delta->set_checkpoint_bytes(tx::checkpoint_bytes);
                    if (uploads)
                    {
                        auto* caps = response->mutable_resumable_upload();
                        caps->set_max_chunk_bytes(tx::chunk_bytes);
                        caps->set_checkpoint_bytes(tx::checkpoint_bytes);
                        caps->set_session_ttl_seconds(tx::session_seconds);
                        caps->set_receipt_ttl_seconds(tx::receipt_seconds);
                        caps->set_persistent(true);
                        caps->set_cross_protocol(uploads->cross_);
                        caps->set_prefix_digest(true);
                        caps->set_stream_upload(true);
                        caps->set_stream_chunk_bytes(tx::stream_chunk_bytes);
                    }
                }
            }
            catch (...)
            {
                status = {::grpc::StatusCode::INTERNAL, "Could not build transfer capabilities"};
            }
            reactor->initiate_finish(std::move(status));
            co_await reactor->wait_for_finish(cobalt::use_op);
        }
    } // namespace

    TransferController::TransferController(
        boost::asio::any_io_executor executor, security::Authentication& authentication,
        netdisk::core::work::WorkManager& workers, tx::UploadService* resumable,
        tx::BatchDownloadService* batches, service::session::SessionService* sessions,
        tx::TransferTaskService* tasks, std::shared_ptr<service::files::SearchBudget> searches)
        : executor_(std::move(executor)), authentication_(authentication), workers_(workers),
          resumable_(resumable), batches_(batches), sessions_(sessions), tasks_(tasks),
          searches_(searches ? std::move(searches)
                             : std::make_shared<service::files::SearchBudget>())
    {
    }

    auto
    TransferController::GetCapabilities(::grpc::CallbackServerContext* context,
                                        const transfer::v1::GetCapabilitiesRequest* /*request*/,
                                        transfer::v1::GetCapabilitiesResponse* response)
        -> ::grpc::ServerUnaryReactor*
    {
        auto strand = asio::make_strand(executor_);
        auto reactor = agrpc::make_reactor<agrpc::ServerUnaryReactor>(strand);
        auto* result = reactor->get();
        // Construct the Cobalt task on the application executor, off the gRPC callback thread.
        asio::post(
            strand,
            [strand, operation = std::move(reactor), response, auth = &authentication_,
             token = bearer(*context), ready = ready_.load(), uploads = resumable_,
             batches = batches_ != nullptr, sessions = sessions_ != nullptr,
             tasks = tasks_ != nullptr, persistent = tasks_ && tasks_->receipts_.persistent(),
             persistent_tasks = tasks_ && tasks_->persistent(),
             grpc_upload = tasks_ && tasks_->supportsGrpcUpload(),
             pull = tasks_ && tasks_->supportsPull(),
             grpc_pull = tasks_ && tasks_->supportsGrpcPull(), monitor = tasks_ && tasks_->monitor_,
             resume = tasks_ && tasks_->incremental_.resume_enabled_,
             restore_links = tasks_ && tasks_->allow_archive_links_,
             verified_upload = tasks_ && tasks_->supportsVerifiedHttpsUpload()]() mutable -> void
            {
                cobalt::spawn(strand,
                              respond(std::move(operation), response, *auth, std::move(token),
                                      ready, uploads, batches, sessions, tasks, persistent,
                                      persistent_tasks, grpc_upload, pull, grpc_pull,
                                      verified_upload, restore_links, resume, monitor),
                              asio::detached);
            });
        return result;
    }

    static auto readOutbound(const v1::OutboundOptions& route, tx::TaskRequest& in,
                             std::string& address) -> ::grpc::Status
    {
        if (!address.empty() || route.address().empty() || !in.proxy_type_.empty() ||
            (route.has_proxy() && route.proxy().type().empty()) ||
            (!route.has_proxy() && !route.has_tls_hello_record_bytes()))
            return ::grpc::Status(::grpc::INVALID_ARGUMENT, "Invalid outbound configuration");
        address = route.address();
        setProxy(in, route.proxy());
        if (route.has_tls_hello_record_bytes())
            in.hello_bytes_ = route.tls_hello_record_bytes();
        return ::grpc::Status::OK;
    }
    static auto readTask(const transfer::v1::StartDownloadAndExtractRequest* request,
                         tx::TaskRequest& in, bool start) -> ::grpc::Status
    {
        if ((start ? request->task_id().size() != 16 : !request->task_id().empty()) ||
            request->ByteSizeLong() > 1024U * 1024U ||
            (request->has_proxy() && request->proxy().type().empty()))
            return ::grpc::Status(::grpc::INVALID_ARGUMENT, "Invalid task request");

        in.id_ = tx::hex(request->task_id());
        if (start && request->compare_content())
            return ::grpc::Status(::grpc::INVALID_ARGUMENT,
                                  "Content comparison requires preflight");
        in.compare_content_ = request->compare_content();

        in.delta_ = request->has_delta();
        if (in.delta_ && request->has_incremental())
            return ::grpc::Status(::grpc::INVALID_ARGUMENT, "Mixed delta destination");
        if (request->has_recovery())
        {
            auto& d = request->recovery();
            if (request->has_incremental() || in.delta_ || !request->destination().empty() ||
                request->has_skip_existing_destination() ||
                request->has_skip_identical_destination() ||
                request->has_overwrite_if_different_destination() || in.compare_content_ ||
                !d.resume_id().empty())
                return ::grpc::Status(::grpc::INVALID_ARGUMENT, "Mixed recovery destination");
            in.resume_ = in.incremental_ = true;
            in.previous_task_ = d.previous_task();
            in.delta_ = d.delta();
            in.destination_ = d.directory();
            in.conflict_ = utils::compression::comparisonPolicy(d.policy());
        }
        else if (request->has_incremental() || in.delta_)
        {
            if ((!start && in.compare_content_) || !request->destination().empty() ||
                request->has_skip_existing_destination() ||
                request->has_skip_identical_destination() ||
                request->has_overwrite_if_different_destination())
                return ::grpc::Status(::grpc::INVALID_ARGUMENT, "Mixed incremental destination");
            in.incremental_ = true;
            const auto& dest = in.delta_ ? request->delta() : request->incremental();
            in.destination_ = dest.directory();
            in.conflict_ = utils::compression::comparisonPolicy(dest.policy());
        }
        else if (!service::grpc::skipwire::readDestination(*request, in.conflict_, in.destination_))
            return ::grpc::Status(::grpc::INVALID_ARGUMENT, "Invalid archive destination");
        in.display_name_ = request->display_name();
        setProxy(in, request->proxy());
        in.source_ = request->source();
        if (request->has_peer_archive())
        {
            const auto& peer = request->peer_archive();
            if (!in.source_.empty() || request->has_proxy() ||
                (peer.protocol() != v1::PEER_HTTPS && peer.protocol() != v1::PEER_GRPC) ||
                (peer.has_sha256() && peer.sha256().size() != 32))
                return ::grpc::Status(::grpc::INVALID_ARGUMENT, "Invalid archive source");
            in.peer_protocol_ =
                peer.protocol() == v1::PEER_GRPC ? tx::PeerProtocol::grpc : tx::PeerProtocol::https;
            in.pull_port_ = peer.port();
            in.host_ = peer.host();
            in.username_ = peer.username();
            in.token_ = peer.token();
            if (!service::grpc::linkwire::readSelection(in, peer, tx::archive_tree_selections))
                return ::grpc::Status(::grpc::INVALID_ARGUMENT, "Invalid archive selection");
            in.method_ = peer.method();
            in.codec_ = peer.codec();
            in.setPullLevel(peer.has_level() ? std::optional(peer.level()) : std::nullopt);
            if (peer.confirmed())
            {
                if (skipsExisting(in.conflict_))
                    return ::grpc::Status(::grpc::INVALID_ARGUMENT,
                                          "Contradictory conflict options");
                in.conflict_ = utils::compression::ArchiveConflictPolicy::overwrite;
            }
            in.expected_ = peer.sha256();
        }
        if (request->has_outbound())
            return readOutbound(request->outbound(), in, in.pull_port_ ? in.host_ : in.source_);
        return ::grpc::Status::OK;
    }
    auto TransferController::StartDownloadAndExtract(
        ::grpc::CallbackServerContext* context,
        const transfer::v1::StartDownloadAndExtractRequest* request,
        transfer::v1::TransferTask* response) -> ::grpc::ServerUnaryReactor*
    {
        return startCall<agrpc::ServerUnaryReactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::download_file},
            [tasks = tasks_, request,
             response](agrpc::ServerUnaryReactor&, Request& call,
                       std::stop_token stop) -> cobalt::task<::grpc::Status>
            {
                if (!tasks)
                    co_return ::grpc::Status(::grpc::UNAVAILABLE, "Task service unavailable");
                call.check(stop);
                tx::TaskRequest in;
                auto valid = readTask(request, in, true);
                if (!valid.ok())
                    co_return valid;
                if (request->has_limit_bytes_per_second())
                    in.limit_ = request->limit_bytes_per_second();
                auto result = co_await tasks->start(call.owner_, std::move(in));
                co_return taskReply(std::move(result), *response);
            });
    }

    static auto readTask(const transfer::v1::StartBatchUploadRequest* request, tx::TaskRequest& in,
                         bool start) -> ::grpc::Status
    {
        if ((start ? request->task_id().size() != 16 : !request->task_id().empty()) ||
            request->ByteSizeLong() > 1024U * 1024U ||
            (request->has_proxy() && request->proxy().type().empty()) || !request->has_level())
            return ::grpc::Status(::grpc::INVALID_ARGUMENT, "Invalid task request");

        in.id_ = tx::hex(request->task_id());
        if (start && request->compare_content())
            return ::grpc::Status(::grpc::INVALID_ARGUMENT,
                                  "Content comparison requires preflight");
        in.compare_content_ = request->compare_content();

        in.delta_ = request->has_delta();
        if (in.delta_ && request->has_incremental())
            return ::grpc::Status(::grpc::INVALID_ARGUMENT, "Mixed delta destination");
        if (request->has_recovery())
        {
            auto& d = request->recovery();
            if (request->has_incremental() || in.delta_ || !request->destination().empty() ||
                request->has_skip_existing_destination() ||
                request->has_skip_identical_destination() ||
                request->has_overwrite_if_different_destination() || in.compare_content_ ||
                !d.resume_id().empty())
                return ::grpc::Status(::grpc::INVALID_ARGUMENT, "Mixed recovery destination");
            in.resume_ = in.incremental_ = true;
            in.previous_task_ = d.previous_task();
            in.delta_ = d.delta();
            in.destination_ = d.directory();
            in.conflict_ = utils::compression::comparisonPolicy(d.policy());
        }
        else if (request->has_incremental() || in.delta_)
        {
            if ((!start && in.compare_content_) || !request->destination().empty() ||
                request->has_skip_existing_destination() ||
                request->has_skip_identical_destination() ||
                request->has_overwrite_if_different_destination())
                return ::grpc::Status(::grpc::INVALID_ARGUMENT, "Mixed incremental destination");
            in.incremental_ = true;
            const auto& dest = in.delta_ ? request->delta() : request->incremental();
            in.destination_ = dest.directory();
            in.conflict_ = utils::compression::comparisonPolicy(dest.policy());
        }
        else if (!service::grpc::skipwire::readDestination(*request, in.conflict_, in.destination_))
            return ::grpc::Status(::grpc::INVALID_ARGUMENT, "Invalid archive destination");
        in.display_name_ = request->display_name();
        setProxy(in, request->proxy());
        in.kind_ = tx::TaskKind::batch_upload;
        in.java_compatible_ = request->java_compatible();
        if (request->has_verified_https_target())
        {
            if (!request->host().empty() || request->has_proxy() || request->has_grpc_target())
                return ::grpc::Status(::grpc::INVALID_ARGUMENT, "Invalid HTTPS target");
            const auto& target = request->verified_https_target();
            in.host_ = target.host();
            in.verified_https_port_ = target.port();
            if (target.confirmed())
            {
                if (skipsExisting(in.conflict_))
                    return ::grpc::Status(::grpc::INVALID_ARGUMENT,
                                          "Contradictory conflict options");
                in.conflict_ = utils::compression::ArchiveConflictPolicy::overwrite;
            }
        }
        else if (request->has_grpc_target())
        {
            if (!request->host().empty() || request->has_proxy())
                return ::grpc::Status(::grpc::INVALID_ARGUMENT, "Invalid gRPC target");
            const auto& target = request->grpc_target();
            in.peer_protocol_ = tx::PeerProtocol::grpc;
            in.host_ = target.host();
            in.peer_grpc_port_ = target.port();
            if (target.confirmed())
            {
                if (skipsExisting(in.conflict_))
                    return ::grpc::Status(::grpc::INVALID_ARGUMENT,
                                          "Contradictory conflict options");
                in.conflict_ = utils::compression::ArchiveConflictPolicy::overwrite;
            }
        }
        else
            in.host_ = request->host();
        in.username_ = request->username();
        in.token_ = request->token();
        if (!service::grpc::linkwire::readSelection(in, *request, tx::archive_tree_selections))
            return ::grpc::Status(::grpc::INVALID_ARGUMENT, "Invalid archive selection");
        in.method_ = request->method();
        in.codec_ = request->codec();
        in.level_ = request->level();
        if (request->has_outbound())
            return readOutbound(request->outbound(), in, in.host_);
        return ::grpc::Status::OK;
    }
    auto TransferController::StartBatchUpload(::grpc::CallbackServerContext* context,
                                              const transfer::v1::StartBatchUploadRequest* request,
                                              transfer::v1::TransferTask* response)
        -> ::grpc::ServerUnaryReactor*
    {
        return startCall<agrpc::ServerUnaryReactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::upload_file},
            [tasks = tasks_, request,
             response](agrpc::ServerUnaryReactor&, Request& call,
                       std::stop_token stop) -> cobalt::task<::grpc::Status>
            {
                if (!tasks)
                    co_return ::grpc::Status(::grpc::UNAVAILABLE, "Task service unavailable");
                call.check(stop);
                tx::TaskRequest in;
                auto valid = readTask(request, in, true);
                if (!valid.ok())
                    co_return valid;
                if (request->has_limit_bytes_per_second())
                    in.limit_ = request->limit_bytes_per_second();
                auto result = co_await tasks->start(call.owner_, std::move(in));
                co_return taskReply(std::move(result), *response);
            });
    }

    auto
    TransferController::ListTransferTasks(::grpc::CallbackServerContext* context,
                                          const transfer::v1::ListTransferTasksRequest* /*request*/,
                                          transfer::v1::ListTransferTasksResponse* response)
        -> ::grpc::ServerUnaryReactor*
    {
        return startCall<agrpc::ServerUnaryReactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::query_files},
            [tasks = tasks_, response](agrpc::ServerUnaryReactor&, Request& call,
                                       std::stop_token stop) -> cobalt::task<::grpc::Status>
            {
                if (!tasks)
                    co_return ::grpc::Status(::grpc::UNAVAILABLE, "Task service unavailable");
                call.check(stop);
                for (const auto& entry : co_await tasks->list(call.owner_))
                    writeTask(entry, *response->add_tasks());
                co_return ::grpc::Status::OK;
            });
    }

    auto TransferController::GetTransferTask(::grpc::CallbackServerContext* context,
                                             const transfer::v1::TransferTaskReference* request,
                                             transfer::v1::TransferTask* response)
        -> ::grpc::ServerUnaryReactor*
    {
        return startCall<agrpc::ServerUnaryReactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::query_files},
            [tasks = tasks_, request,
             response](agrpc::ServerUnaryReactor&, Request& call,
                       std::stop_token stop) -> cobalt::task<::grpc::Status>
            {
                if (!tasks)
                    co_return ::grpc::Status(::grpc::UNAVAILABLE, "Task service unavailable");
                call.check(stop);
                if (request->task_id().size() != 16)
                    co_return ::grpc::Status(::grpc::INVALID_ARGUMENT, "Invalid task request");
                auto result =
                    co_await tasks->status(call.owner_, tx::hex(request->task_id()), false);
                co_return taskReply(std::move(result), *response);
            });
    }

    auto
    TransferController::VerifyTransferTask(::grpc::CallbackServerContext* context,
                                           const transfer::v1::VerifyTransferTaskRequest* request,
                                           transfer::v1::TransferTask* response)
        -> ::grpc::ServerUnaryReactor*
    {
        return startCall<agrpc::ServerUnaryReactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::upload_file},
            [tasks = tasks_, request,
             response](agrpc::ServerUnaryReactor&, Request& call,
                       std::stop_token stop) -> cobalt::task<::grpc::Status>
            {
                if (!tasks)
                    co_return ::grpc::Status(::grpc::UNAVAILABLE, "Task service unavailable");
                call.check(stop);
                if (request->task_id().size() != 16 || request->ByteSizeLong() > 1024U * 1024U)
                    co_return ::grpc::Status(::grpc::INVALID_ARGUMENT, "Invalid task request");
                tx::TaskRequest in;
                in.id_ = tx::hex(request->task_id());
                in.receipt_id_ = request->receipt_id();
                in.host_ = request->host();
                in.username_ = request->username();
                in.token_ = request->token();
                if (request->has_outbound())
                {
                    auto status = readOutbound(request->outbound(), in, in.host_);
                    if (!status.ok())
                        co_return status;
                }
                auto result = co_await tasks->verify(call.owner_, std::move(in), stop);
                co_return taskReply(std::move(result), *response);
            });
    }

    auto
    TransferController::SetTransferTaskRate(::grpc::CallbackServerContext* context,
                                            const transfer::v1::SetTransferTaskRateRequest* request,
                                            transfer::v1::TransferTask* response)
        -> ::grpc::ServerUnaryReactor*
    {
        return startCall<agrpc::ServerUnaryReactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::query_files},
            [tasks = tasks_, request,
             response](agrpc::ServerUnaryReactor&, Request& call,
                       std::stop_token stop) -> cobalt::task<::grpc::Status>
            {
                if (!tasks)
                    co_return ::grpc::Status(::grpc::UNAVAILABLE, "Task service unavailable");
                call.check(stop);
                const auto& ref = request->task();
                if (ref.task_id().size() != 16 || ref.instance_id().size() != 16 ||
                    !request->has_limit_version() || !request->has_limit_bytes_per_second() ||
                    request->ByteSizeLong() > 1024U * 1024U)
                    co_return taskFailure(tx::TaskError::invalid);
                tx::TaskRateRequest input{
                    {tx::hex(ref.task_id()), tx::hex(ref.instance_id())},
                    request->limit_bytes_per_second(),
                    request->limit_version()
                };
                co_return taskReply(co_await tasks->setRate(call.owner_, std::move(input)),
                                    *response);
            });
    }
    auto TransferController::StartLimitedBatchUpload(
        ::grpc::CallbackServerContext* context,
        const transfer::v1::StartBatchUploadRequest* request, transfer::v1::TransferTask* response)
        -> ::grpc::ServerUnaryReactor*
    {
        return StartBatchUpload(context, request, response);
    }
    auto TransferController::StartLimitedDownloadAndExtract(
        ::grpc::CallbackServerContext* context,
        const transfer::v1::StartDownloadAndExtractRequest* request,
        transfer::v1::TransferTask* response) -> ::grpc::ServerUnaryReactor*
    {
        return StartDownloadAndExtract(context, request, response);
    }
    auto
    TransferController::RenameTransferTask(::grpc::CallbackServerContext* context,
                                           const transfer::v1::RenameTransferTaskRequest* request,
                                           transfer::v1::TransferTask* response)
        -> ::grpc::ServerUnaryReactor*
    {
        return startCall<agrpc::ServerUnaryReactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::query_files},
            [tasks = tasks_, request,
             response](agrpc::ServerUnaryReactor&, Request& call,
                       std::stop_token stop) -> cobalt::task<::grpc::Status>
            {
                if (!tasks)
                    co_return ::grpc::Status(::grpc::UNAVAILABLE, "Task service unavailable");
                call.check(stop);
                const auto& ref = request->task();
                if (ref.task_id().size() != 16 || ref.instance_id().size() != 16 ||
                    !request->has_expected_name_version() || !request->has_display_name() ||
                    request->ByteSizeLong() > 1024U * 1024U)
                    co_return taskFailure(tx::TaskError::invalid);
                tx::RenameTaskRequest input{
                    {tx::hex(ref.task_id()), tx::hex(ref.instance_id())},
                    request->display_name(),
                    request->expected_name_version()
                };
                co_return taskReply(co_await tasks->rename(call.owner_, std::move(input)),
                                    *response);
            });
    }

    auto
    TransferController::ManageTransferTasks(::grpc::CallbackServerContext* context,
                                            const transfer::v1::ManageTransferTasksRequest* request,
                                            transfer::v1::ManageTransferTasksResponse* response)
        -> ::grpc::ServerUnaryReactor*
    {
        return startCall<agrpc::ServerUnaryReactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::query_files},
            [tasks = tasks_, request,
             response](agrpc::ServerUnaryReactor&, Request& call,
                       std::stop_token stop) -> cobalt::task<::grpc::Status>
            {
                if (!tasks)
                    co_return ::grpc::Status(::grpc::UNAVAILABLE, "Task service unavailable");
                call.check(stop);
                if (request->tasks_size() > static_cast<int>(tx::task_management_limit) ||
                    !v1::TaskManagementAction_IsValid(request->action()))
                    co_return taskFailure(tx::TaskError::invalid);
                tx::TaskManagementRequest input;
                input.action_ = static_cast<tx::TaskManagementAction>(request->action());
                for (const auto& ref : request->tasks())
                {
                    if (ref.task_id().size() != 16 || ref.instance_id().size() != 16)
                        co_return taskFailure(tx::TaskError::invalid);
                    input.tasks_.push_back({tx::hex(ref.task_id()), tx::hex(ref.instance_id())});
                }
                auto reply = co_await tasks->manage(call.owner_, std::move(input));
                if (!reply)
                    co_return taskFailure(reply.error());
                for (const auto& [ref, outcome] : *reply)
                {
                    auto* item = response->add_results();
                    item->mutable_task()->set_task_id(tx::binary(ref.id_, 16));
                    item->mutable_task()->set_instance_id(tx::binary(ref.instance_id_, 16));
                    item->set_result(static_cast<v1::ManagedTaskResult::Result>(outcome));
                }
                co_return ::grpc::Status::OK;
            });
    }

    auto TransferController::StopTransferTask(::grpc::CallbackServerContext* context,
                                              const transfer::v1::TransferTaskReference* request,
                                              transfer::v1::TransferTask* response)
        -> ::grpc::ServerUnaryReactor*
    {
        return startCall<agrpc::ServerUnaryReactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::query_files},
            [tasks = tasks_, request,
             response](agrpc::ServerUnaryReactor&, Request& call,
                       std::stop_token stop) -> cobalt::task<::grpc::Status>
            {
                if (!tasks)
                    co_return ::grpc::Status(::grpc::UNAVAILABLE, "Task service unavailable");
                call.check(stop);
                if (request->task_id().size() != 16)
                    co_return ::grpc::Status(::grpc::INVALID_ARGUMENT, "Invalid task request");
                auto result =
                    co_await tasks->status(call.owner_, tx::hex(request->task_id()), true);
                co_return taskReply(std::move(result), *response);
            });
    }

    auto TransferController::Logout(::grpc::CallbackServerContext* context,
                                    const transfer::v1::LogoutRequest* request,
                                    transfer::v1::LogoutResponse* response)
        -> ::grpc::ServerUnaryReactor*
    {
        return startCall<agrpc::ServerUnaryReactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::logout},
            [sessions = sessions_, request,
             response](agrpc::ServerUnaryReactor&, Request& call,
                       std::stop_token stop) -> cobalt::task<::grpc::Status>
            {
                using enum ::grpc::StatusCode;
                namespace session = service::session;
                if (!sessions)
                    co_return ::grpc::Status(UNAVAILABLE, "Session service unavailable");
                const auto scope = request->scope();
                if (scope != v1::CURRENT && scope != v1::ALL &&
                    scope != v1::LOGOUT_SCOPE_UNSPECIFIED)
                    co_return ::grpc::Status(INVALID_ARGUMENT, "Invalid logout scope");
                std::optional<std::string_view> password;
                if (request->has_password())
                    password = request->password();
                const auto result = co_await sessions->logout(
                    call.owner_, call.token_,
                    scope == v1::ALL ? session::Scope::all : session::Scope::current, password,
                    stop);
                if (!result)
                {
                    if (result.error() == session::Error::expired)
                        co_return ::grpc::Status(UNAUTHENTICATED, "Login expired");
                    if (result.error() == session::Error::denied)
                        co_return ::grpc::Status(PERMISSION_DENIED, "Password verification failed");
                    co_return ::grpc::Status(INVALID_ARGUMENT, "Invalid logout request");
                }
                response->set_scope(scope == v1::ALL ? v1::ALL : v1::CURRENT);
                response->set_revoked_sessions(*result);
                co_return ::grpc::Status::OK;
            });
    }

    auto TransferController::OpenIncrementalPreflight(
        ::grpc::CallbackServerContext* context,
        const transfer::v1::ArchiveIncrementalFrame* request,
        transfer::v1::ArchiveIncrementalFrame* response) -> ::grpc::ServerUnaryReactor*
    {
        return incrementalCall(context, request, response, "preflight/open");
    }
    auto TransferController::FinishIncrementalPreflight(
        ::grpc::CallbackServerContext* context,
        const transfer::v1::ArchiveIncrementalFrame* request,
        transfer::v1::ArchiveIncrementalFrame* response) -> ::grpc::ServerUnaryReactor*
    {
        return incrementalCall(context, request, response, "preflight/finish");
    }
    auto TransferController::incrementalCall(::grpc::CallbackServerContext* context,
                                             const transfer::v1::ArchiveIncrementalFrame* request,
                                             transfer::v1::ArchiveIncrementalFrame* response,
                                             std::string_view action) -> ::grpc::ServerUnaryReactor*
    {
        return startCall<agrpc::ServerUnaryReactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::query_files},
            [tasks = tasks_, action, request,
             response](agrpc::ServerUnaryReactor&, Request& call,
                       std::stop_token stop) -> cobalt::task<::grpc::Status>
            {
                if (!tasks)
                    co_return ::grpc::Status(::grpc::UNAVAILABLE, "Preflight unavailable");
                call.check(stop);

                auto frame = service::grpc::decodeFrame(*request);
                auto result = co_await tasks->incremental_.exchange(call.workers_, call.owner_,
                                                                    action, frame, stop);
                service::grpc::encodeFrame(result, *response);
                co_return ::grpc::Status::OK;
            });
    }
    auto
    TransferController::OpenArchiveIncremental(::grpc::CallbackServerContext* context,
                                               const transfer::v1::ArchiveIncrementalFrame* request,
                                               transfer::v1::ArchiveIncrementalFrame* response)
        -> ::grpc::ServerUnaryReactor*
    {
        return incrementalCall(context, request, response, "open");
    }
    auto TransferController::OpenArchiveResume(::grpc::CallbackServerContext* context,
                                               const transfer::v1::ArchiveIncrementalFrame* request,
                                               transfer::v1::ArchiveIncrementalFrame* response)
        -> ::grpc::ServerUnaryReactor*
    {
        return incrementalCall(context, request, response, "resume/open");
    }
    auto
    TransferController::PrepareArchiveResume(::grpc::CallbackServerContext* context,
                                             const transfer::v1::ArchiveIncrementalFrame* request,
                                             transfer::v1::ArchiveIncrementalFrame* response)
        -> ::grpc::ServerUnaryReactor*
    {
        return incrementalCall(context, request, response, "resume/prepare");
    }
    auto TransferController::GetArchiveResume(::grpc::CallbackServerContext* context,
                                              const transfer::v1::ArchiveIncrementalFrame* request,
                                              transfer::v1::ArchiveIncrementalFrame* response)
        -> ::grpc::ServerUnaryReactor*
    {
        return incrementalCall(context, request, response, "resume/status");
    }
    auto
    TransferController::ListArchiveCheckpoints(::grpc::CallbackServerContext* context,
                                               const transfer::v1::ArchiveIncrementalFrame* request,
                                               transfer::v1::ArchiveIncrementalFrame* response)
        -> ::grpc::ServerUnaryReactor*
    {
        return incrementalCall(context, request, response, "resume/checkpoints");
    }
    auto
    TransferController::PauseArchiveResume(::grpc::CallbackServerContext* context,
                                           const transfer::v1::ArchiveIncrementalFrame* request,
                                           transfer::v1::ArchiveIncrementalFrame* response)
        -> ::grpc::ServerUnaryReactor*
    {
        return incrementalCall(context, request, response, "resume/pause");
    }
    auto
    TransferController::AbortArchiveResume(::grpc::CallbackServerContext* context,
                                           const transfer::v1::ArchiveIncrementalFrame* request,
                                           transfer::v1::ArchiveIncrementalFrame* response)
        -> ::grpc::ServerUnaryReactor*
    {
        return incrementalCall(context, request, response, "resume/abort");
    }
    auto
    TransferController::PreflightArchiveResume(::grpc::CallbackServerContext* context,
                                               const transfer::v1::ArchiveIncrementalFrame* request,
                                               transfer::v1::ArchiveIncrementalFrame* response)
        -> ::grpc::ServerUnaryReactor*
    {
        return incrementalCall(context, request, response, "resume/preflight");
    }
    auto TransferController::AdvanceArchiveIncremental(
        ::grpc::CallbackServerContext* context,
        const transfer::v1::ArchiveIncrementalFrame* request,
        transfer::v1::ArchiveIncrementalFrame* response) -> ::grpc::ServerUnaryReactor*
    {
        return incrementalCall(context, request, response, "step");
    }
    auto
    TransferController::SealArchiveIncremental(::grpc::CallbackServerContext* context,
                                               const transfer::v1::ArchiveIncrementalFrame* request,
                                               transfer::v1::ArchiveIncrementalFrame* response)
        -> ::grpc::ServerUnaryReactor*
    {
        return incrementalCall(context, request, response, "seal");
    }
    auto TransferController::GetArchiveIncrementalStatus(
        ::grpc::CallbackServerContext* context,
        const transfer::v1::ArchiveIncrementalFrame* request,
        transfer::v1::ArchiveIncrementalFrame* response) -> ::grpc::ServerUnaryReactor*
    {
        return incrementalCall(context, request, response, "status");
    }
    auto TransferController::CancelArchiveIncremental(
        ::grpc::CallbackServerContext* context,
        const transfer::v1::ArchiveIncrementalFrame* request,
        transfer::v1::ArchiveIncrementalFrame* response) -> ::grpc::ServerUnaryReactor*
    {
        return incrementalCall(context, request, response, "cancel");
    }
    auto TransferController::GetServerStatus(::grpc::CallbackServerContext* context,
                                             const transfer::v1::GetServerStatusRequest*,
                                             transfer::v1::GetServerStatusResponse* response)
        -> ::grpc::ServerUnaryReactor*
    {
        using Reactor = agrpc::ServerUnaryReactor;
        return startCall<Reactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::query_server_status},
            [tasks = tasks_, response](Reactor&, Request& call,
                                       std::stop_token stop) -> cobalt::task<::grpc::Status>
            {
                call.check(stop);
                if (!tasks || !tasks->monitor_)
                    co_return ::grpc::Status(::grpc::UNAVAILABLE, "Status unavailable");
                service::grpc::status_wire::encode(tasks->monitor_->snapshot(), *response);
                co_return ::grpc::Status::OK;
            });
    }

    auto TransferController::OpenIntegrityVerification(
        ::grpc::CallbackServerContext* context, const transfer::v1::OpenIntegrityRequest* request,
        transfer::v1::IntegrityProgress* response) -> ::grpc::ServerUnaryReactor*
    {
        using Reactor = agrpc::ServerUnaryReactor;
        return startCall<Reactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::download_file},
            [tasks = tasks_, request, response](
                Reactor&, Request& call, std::stop_token stop) -> cobalt::task<::grpc::Status>
            {
                namespace ig = service::integrity;
                namespace codec = service::grpc::integrity_wire;
                if (!tasks)
                    co_return ::grpc::Status(::grpc::UNAVAILABLE, "Verification unavailable");
                call.check(stop);
                ig::require(request->ByteSizeLong() <= 1024 * 1024);
                auto& registry = tasks->integrity_;

                codec::encode(registry.open(call.owner_), *response);
                co_return ::grpc::Status::OK;
            });
    }

    auto TransferController::RunIntegrityVerification(::grpc::CallbackServerContext* context,
                                                      const transfer::v1::IntegrityRequest* request,
                                                      transfer::v1::IntegrityReport* response)
        -> ::grpc::ServerUnaryReactor*
    {
        using Reactor = agrpc::ServerUnaryReactor;
        return startCall<Reactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::download_file},
            [tasks = tasks_, request, response](
                Reactor&, Request& call, std::stop_token stop) -> cobalt::task<::grpc::Status>
            {
                namespace ig = service::integrity;
                namespace codec = service::grpc::integrity_wire;
                if (!tasks)
                    co_return ::grpc::Status(::grpc::UNAVAILABLE, "Verification unavailable");
                call.check(stop);
                ig::require(request->ByteSizeLong() <= 1024 * 1024);
                auto& registry = tasks->integrity_;
                auto id = tx::hex(request->verification_id());
                ig::Partner partner;
                auto q = codec::parse(*request, partner);
                ig::Run run(registry, tasks->preflight_, call.workers_, call.owner_, id, stop);
                if (partner.host_.empty())
                    co_await ig::verify(run.context_, q);
                else
                    co_await registry.peer_(run.context_, q, std::move(partner), call.owner_);
                codec::encode(run.context_.report_, *response);
                run.complete(false);
                co_return ::grpc::Status::OK;
            });
    }

    auto TransferController::ScanIntegrityEntries(::grpc::CallbackServerContext* context,
                                                  const transfer::v1::IntegrityScan* request)
        -> ::grpc::ServerWriteReactor<transfer::v1::IntegrityBatch>*
    {
        using Reactor = agrpc::ServerWriteReactor<v1::IntegrityBatch>;
        return startCall<Reactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::download_file},
            [tasks = tasks_, request](Reactor& reactor, Request& call,
                                      std::stop_token stop) -> cobalt::task<::grpc::Status>
            {
                namespace ig = service::integrity;
                namespace codec = service::grpc::integrity_wire;
                if (!tasks)
                    co_return ::grpc::Status(::grpc::UNAVAILABLE, "Verification unavailable");
                call.check(stop);
                ig::require(request->ByteSizeLong() <= 1024 * 1024);
                auto& registry = tasks->integrity_;
                auto id = tx::hex(request->verification_id());
                auto& resources = call.workers_.transfers_;

                ig::Run run(registry, tasks->preflight_, call.workers_, call.owner_, id, stop);
                stop = run.context_.stop_;
                std::stop_callback interrupt(stop, [&] { call.context_.TryCancel(); });
                co_await run.start(request->root());
                for (;;)
                {
                    call.check(stop);
                    auto batch = co_await run.next();
                    v1::IntegrityBatch message;
                    codec::encode(batch, message);
                    ig::require(message.ByteSizeLong() <= ig::batch_bytes);
                    if (resources)
                        co_await resources->charge(call.owner_, tx::Direction::send,
                                                   message.ByteSizeLong(), stop);
                    if (batch.last_)
                        run.complete(true);
                    reactor.initiate_write(message);
                    if (!co_await reactor.wait_for_write(cobalt::use_op))
                        throw work::WorkException(work::WorkError::cancelled);
                    if (batch.last_)
                        break;
                }
                co_return ::grpc::Status::OK;
            });
    }

    auto TransferController::GetIntegrityDigests(::grpc::CallbackServerContext* context,
                                                 const transfer::v1::IntegritySelection* request)
        -> ::grpc::ServerWriteReactor<transfer::v1::IntegrityBatch>*
    {
        using Reactor = agrpc::ServerWriteReactor<v1::IntegrityBatch>;
        return startCall<Reactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::download_file},
            [tasks = tasks_, request](Reactor& reactor, Request& call,
                                      std::stop_token stop) -> cobalt::task<::grpc::Status>
            {
                namespace ig = service::integrity;
                namespace codec = service::grpc::integrity_wire;
                if (!tasks)
                    co_return ::grpc::Status(::grpc::UNAVAILABLE, "Verification unavailable");
                call.check(stop);
                ig::require(request->ByteSizeLong() <= 1024 * 1024);
                auto& registry = tasks->integrity_;
                auto id = tx::hex(request->verification_id());
                auto& resources = call.workers_.transfers_;
                ig::Selection selection{id, tx::hex(request->manifest_token()),
                                        request->selected_entries()};
                if (resources)
                    co_await resources->charge(call.owner_, tx::Direction::receive,
                                               request->ByteSizeLong(), stop);
                ig::Run run(registry, tasks->preflight_, call.workers_, call.owner_, id, stop,
                            &selection);
                stop = run.context_.stop_;
                std::stop_callback interrupt(stop, [&] { call.context_.TryCancel(); });
                co_await run.start(std::string{});
                for (;;)
                {
                    call.check(stop);
                    auto batch = co_await run.next();
                    v1::IntegrityBatch message;
                    codec::encode(batch, message);
                    ig::require(message.ByteSizeLong() <= ig::batch_bytes);
                    if (resources)
                        co_await resources->charge(call.owner_, tx::Direction::send,
                                                   message.ByteSizeLong(), stop);
                    if (batch.last_)
                        run.complete(true);
                    reactor.initiate_write(message);
                    if (!co_await reactor.wait_for_write(cobalt::use_op))
                        throw work::WorkException(work::WorkError::cancelled);
                    if (batch.last_)
                        break;
                }
                co_return ::grpc::Status::OK;
            });
    }

    auto TransferController::GetIntegrityStatus(::grpc::CallbackServerContext* context,
                                                const transfer::v1::IntegrityReference* request,
                                                transfer::v1::IntegrityProgress* response)
        -> ::grpc::ServerUnaryReactor*
    {
        using Reactor = agrpc::ServerUnaryReactor;
        return startCall<Reactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::download_file},
            [tasks = tasks_, request, response](
                Reactor&, Request& call, std::stop_token stop) -> cobalt::task<::grpc::Status>
            {
                namespace ig = service::integrity;
                namespace codec = service::grpc::integrity_wire;
                if (!tasks)
                    co_return ::grpc::Status(::grpc::UNAVAILABLE, "Verification unavailable");
                call.check(stop);
                ig::require(request->ByteSizeLong() <= 1024 * 1024);
                auto& registry = tasks->integrity_;
                auto id = tx::hex(request->verification_id());
                auto session = registry.find(call.owner_, id);

                codec::encode(session->status(true), *response);
                co_return ::grpc::Status::OK;
            });
    }

    auto TransferController::CancelIntegrityVerification(
        ::grpc::CallbackServerContext* context, const transfer::v1::IntegrityReference* request,
        transfer::v1::IntegrityProgress* response) -> ::grpc::ServerUnaryReactor*
    {
        using Reactor = agrpc::ServerUnaryReactor;
        return startCall<Reactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::download_file},
            [tasks = tasks_, request, response](
                Reactor&, Request& call, std::stop_token stop) -> cobalt::task<::grpc::Status>
            {
                namespace ig = service::integrity;
                namespace codec = service::grpc::integrity_wire;
                if (!tasks)
                    co_return ::grpc::Status(::grpc::UNAVAILABLE, "Verification unavailable");
                call.check(stop);
                ig::require(request->ByteSizeLong() <= 1024 * 1024);
                auto& registry = tasks->integrity_;
                auto id = tx::hex(request->verification_id());
                auto session = registry.find(call.owner_, id);
                session->cancel();
                codec::encode(session->status(true), *response);
                co_return ::grpc::Status::OK;
            });
    }

    auto TransferController::OpenArchivePreflight(
        ::grpc::CallbackServerContext* context,
        const transfer::v1::OpenArchivePreflightRequest* request,
        transfer::v1::ArchivePreflightStatus* response) -> ::grpc::ServerUnaryReactor*
    {
        return startCall<agrpc::ServerUnaryReactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::query_files},
            [tasks = tasks_, request,
             response](agrpc::ServerUnaryReactor&, Request& call,
                       std::stop_token stop) -> cobalt::task<::grpc::Status>
            {
                if (!tasks)
                    co_return ::grpc::Status(::grpc::UNAVAILABLE, "Preflight unavailable");
                call.check(stop);
                service::grpc::encodeProgress(tasks->sessions_.open(call.owner_, request->kind()),
                                              *response);
                co_return ::grpc::Status::OK;
            });
    }
    auto TransferController::GetArchivePreflightStatus(
        ::grpc::CallbackServerContext* context,
        const transfer::v1::ArchivePreflightReference* request,
        transfer::v1::ArchivePreflightStatus* response) -> ::grpc::ServerUnaryReactor*
    {
        return startCall<agrpc::ServerUnaryReactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::query_files},
            [tasks = tasks_, request,
             response](agrpc::ServerUnaryReactor&, Request& call,
                       std::stop_token stop) -> cobalt::task<::grpc::Status>
            {
                if (!tasks)
                    co_return ::grpc::Status(::grpc::UNAVAILABLE, "Preflight unavailable");
                call.check(stop);

                if (request->preflight_id().size() != 16)
                    co_return ::grpc::Status(::grpc::INVALID_ARGUMENT, "Invalid preflight ID");
                auto session = tasks->sessions_.find(call.owner_, tx::hex(request->preflight_id()));

                session->touch();
                service::grpc::encodeProgress(session->snapshot(), *response);
                co_return ::grpc::Status::OK;
            });
    }
    auto TransferController::SelectArchivePreflightEntries(
        ::grpc::CallbackServerContext* context,
        const transfer::v1::SelectArchivePreflightEntriesRequest* request,
        transfer::v1::ArchivePreflightStatus* response) -> ::grpc::ServerUnaryReactor*
    {
        return startCall<agrpc::ServerUnaryReactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::query_files},
            [tasks = tasks_, request,
             response](agrpc::ServerUnaryReactor&, Request& call,
                       std::stop_token stop) -> cobalt::task<::grpc::Status>
            {
                if (!tasks)
                    co_return ::grpc::Status(::grpc::UNAVAILABLE, "Preflight unavailable");
                call.check(stop);

                if (request->preflight_id().size() != 16)
                    co_return ::grpc::Status(::grpc::INVALID_ARGUMENT, "Invalid preflight ID");
                auto session = tasks->sessions_.find(call.owner_, tx::hex(request->preflight_id()));
                if (request->batch_token().size() != 16 ||
                    request->indexes_size() > static_cast<int>(tx::manifest_batch))
                    throw std::invalid_argument("Invalid selection");
                session->select(tx::hex(request->batch_token()),
                                tx::Indexes(request->indexes().begin(), request->indexes().end()));
                service::grpc::encodeProgress(session->snapshot(), *response);
                co_return ::grpc::Status::OK;
            });
    }
    auto TransferController::CancelArchivePreflight(
        ::grpc::CallbackServerContext* context,
        const transfer::v1::ArchivePreflightReference* request,
        transfer::v1::ArchivePreflightStatus* response) -> ::grpc::ServerUnaryReactor*
    {
        return startCall<agrpc::ServerUnaryReactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::query_files},
            [tasks = tasks_, request,
             response](agrpc::ServerUnaryReactor&, Request& call,
                       std::stop_token stop) -> cobalt::task<::grpc::Status>
            {
                if (!tasks)
                    co_return ::grpc::Status(::grpc::UNAVAILABLE, "Preflight unavailable");
                call.check(stop);

                if (request->preflight_id().size() != 16)
                    co_return ::grpc::Status(::grpc::INVALID_ARGUMENT, "Invalid preflight ID");
                auto session = tasks->sessions_.find(call.owner_, tx::hex(request->preflight_id()));
                session->cancel();
                service::grpc::encodeProgress(session->snapshot(), *response);
                co_return ::grpc::Status::OK;
            });
    }
    auto TransferController::PreflightDownloadAndExtract(
        ::grpc::CallbackServerContext* context,
        const transfer::v1::StartDownloadAndExtractRequest* request,
        transfer::v1::ArchivePreflightReport* response) -> ::grpc::ServerUnaryReactor*
    {
        return startCall<agrpc::ServerUnaryReactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::download_file},
            [tasks = tasks_, request,
             response](agrpc::ServerUnaryReactor&, Request& call,
                       std::stop_token stop) -> cobalt::task<::grpc::Status>
            {
                if (!tasks || !tasks->inspect_peer_)
                    co_return ::grpc::Status(::grpc::UNAVAILABLE, "Preflight unavailable");
                call.check(stop);
                tx::TaskRequest in;
                auto valid = readTask(request, in, false);
                if (!valid.ok())
                    co_return valid;
                tx::PreflightRun session(tasks->sessions_, tasks->preflight_, call.owner_,
                                         "extract", preflightId(call.context_), stop);
                stop = session.token();
                co_await tasks->prepareResume(call.owner_, in);
                auto report =
                    co_await tasks->inspect_peer_(std::move(in), stop, session.progress());
                session.complete(report);
                service::grpc::encodeReport(report, *response);
                co_return ::grpc::Status::OK;
            });
    }
    auto
    TransferController::PreflightBatchUpload(::grpc::CallbackServerContext* context,
                                             const transfer::v1::StartBatchUploadRequest* request,
                                             transfer::v1::ArchivePreflightReport* response)
        -> ::grpc::ServerUnaryReactor*
    {
        return startCall<agrpc::ServerUnaryReactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::upload_file},
            [tasks = tasks_, request,
             response](agrpc::ServerUnaryReactor&, Request& call,
                       std::stop_token stop) -> cobalt::task<::grpc::Status>
            {
                if (!tasks || !tasks->inspect_peer_)
                    co_return ::grpc::Status(::grpc::UNAVAILABLE, "Preflight unavailable");
                call.check(stop);
                tx::TaskRequest in;
                auto valid = readTask(request, in, false);
                if (!valid.ok())
                    co_return valid;
                tx::PreflightRun session(tasks->sessions_, tasks->preflight_, call.owner_, "upload",
                                         preflightId(call.context_), stop);
                stop = session.token();
                co_await tasks->prepareResume(call.owner_, in);
                auto report =
                    co_await tasks->inspect_peer_(std::move(in), stop, session.progress());
                session.complete(report);
                service::grpc::encodeReport(report, *response);
                co_return ::grpc::Status::OK;
            });
    }
    auto TransferController::PreflightArchiveSource(
        ::grpc::CallbackServerContext* context,
        const transfer::v1::PreflightArchiveSourceRequest* request)
        -> ::grpc::ServerWriteReactor<transfer::v1::ArchivePreflightEvent>*
    {
        using Writer = agrpc::ServerWriteReactor<v1::ArchivePreflightEvent>;
        return startCall<Writer>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::download_file},
            [tasks = tasks_, request](Writer& reactor, Request& call,
                                      std::stop_token stop) -> cobalt::task<::grpc::Status>
            {
                if (!tasks)
                    co_return ::grpc::Status(::grpc::UNAVAILABLE, "Preflight unavailable");
                tx::PreflightRun session(tasks->sessions_, tasks->preflight_, call.owner_, "source",
                                         preflightId(call.context_), stop);
                stop = session.token();
                const auto& input = request->selection();
                tx::ArchiveRequest options;
                if (input.ByteSizeLong() > tx::archive_request_bytes ||
                    !service::grpc::linkwire::readSelection(options, input,
                                                            tx::archive_tree_selections) ||
                    options.links_ == utils::compression::ArchiveLinks::copy)
                    co_return ::grpc::Status(::grpc::INVALID_ARGUMENT, "Invalid archive selection");
                options.method_ = input.method();
                options.codec_ = input.codec();
                if (input.has_level())
                    options.level_ = input.level();
                auto content = request->compare_content();
                if (content &&
                    (!request->include_manifest() || session.progress().snapshot().id_.empty() ||
                     options.links_ != utils::compression::ArchiveLinks::off))
                    throw std::invalid_argument("Invalid content source");
                tx::PreflightScan scan(std::move(options), &session.progress(), content);
                tx::ContentStream stream{content};
                std::stop_callback interrupt(stop, [&] { call.context_.TryCancel(); });
                for (;;)
                {
                    call.check(stop);
                    auto batch = co_await stream.next(call.workers_, scan, session);
                    v1::ArchivePreflightEvent message;
                    message.set_scanned(batch.scanned_);
                    if (content)
                        message.set_content_version(1);
                    if (!batch.token_.empty())
                        message.set_batch_token(tx::binary(batch.token_, 16));
                    if (batch.digests_)
                    {
                        message.set_digest_batch(true);
                        service::grpc::encodeDigests(*batch.digests_, *message.mutable_digests());
                    }
                    else if (batch.summary_)
                    {
                        session.complete(*batch.summary_);
                        service::grpc::encodeReport(*batch.summary_, *message.mutable_summary());
                    }
                    else if (request->include_manifest())
                        service::grpc::encodeEntries(batch.entries_, *message.mutable_entries());
                    reactor.initiate_write(message);
                    if (!(co_await reactor.wait_for_write(cobalt::use_op)))
                        throw work::WorkException(work::WorkError::cancelled);
                    if (batch.summary_)
                        co_return ::grpc::Status::OK;
                }
            });
    }
    auto TransferController::PreflightArchiveDestination(
        ::grpc::CallbackServerContext* context,
        const transfer::v1::PreflightArchiveDestinationRequest* request,
        transfer::v1::ArchivePreflightReport* response) -> ::grpc::ServerUnaryReactor*
    {
        return startCall<agrpc::ServerUnaryReactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::upload_file},
            [tasks = tasks_, request,
             response](agrpc::ServerUnaryReactor&, Request& call,
                       std::stop_token stop) -> cobalt::task<::grpc::Status>
            {
                if (!tasks)
                    co_return ::grpc::Status(::grpc::UNAVAILABLE, "Preflight unavailable");

                auto id = preflightId(call.context_);
                auto& mode = request->content_mode();
                if ((!mode.empty() && (id.empty() || (mode != "probe" && mode != "compare"))) ||
                    (mode == "compare") != !request->batch_token().empty() ||
                    (!request->batch_token().empty() && request->batch_token().size() != 16) ||
                    request->ByteSizeLong() > 1024U * 1024U)
                    throw std::invalid_argument("Invalid content mode");
                tx::PreflightRun session(tasks->sessions_, tasks->preflight_, call.owner_,
                                         "destination", id, stop, tx::hex(request->batch_token()));
                tx::DestinationCheck check;
                tx::Manifest manifest;
                if (mode != "compare")
                {

                    if (request->ByteSizeLong() > 1024U * 1024U ||
                        request->ByteSizeLong() - request->directory().size() -
                                request->skip_existing_directory().size() -
                                request->skip_identical_directory().size() -
                                request->overwrite_if_different_directory().size() >
                            tx::manifest_bytes)
                        throw std::invalid_argument("Manifest too large");
                    check = {request->directory(), request->method(), request->codec()};
                    if (request->has_level())
                        check.level_ = request->level();
                    check.links_ = tx::linkMode(request->links());
                    if (!service::grpc::skipwire::readDirectory(*request, check.conflict_,
                                                                check.directory_))
                        throw std::invalid_argument("Mixed archive destinations");

                    if (mode == "probe")
                        check.mode_ = tx::PreflightMode::content;
                    manifest = service::grpc::decodeEntries(request->entries());
                }
                else if (request->entries_size() || !request->directory().empty() ||
                         !request->skip_existing_directory().empty() ||
                         !request->skip_identical_directory().empty() ||
                         !request->overwrite_if_different_directory().empty() ||
                         !request->method().empty() || !request->codec().empty() ||
                         !request->links().empty() || request->has_level())
                    throw std::invalid_argument("Unexpected comparison fields");
                auto digests = service::grpc::decodeDigests(request->digests());
                auto result = co_await tx::destinationBatch(call.workers_, session, check, manifest,
                                                            tasks->allow_archive_links_, digests);
                service::grpc::encodeReport(result, *response);
                co_return ::grpc::Status::OK;
            });
    }
    auto TransferController::SearchFiles(::grpc::CallbackServerContext* context,
                                         const transfer::v1::SearchFilesRequest* request)
        -> ::grpc::ServerWriteReactor<transfer::v1::SearchFilesResponse>*
    {
        return startCall<SearchWriter>(
            executor_, {*context, authentication_, workers_, ready_.load(), bearer(*context)},
            [request, budget = searches_](SearchWriter& reactor, Request& call,
                                          std::stop_token stop)
            { return searchFiles(reactor, call, stop, *request, *budget); });
    }

    auto TransferController::ListFiles(::grpc::CallbackServerContext* context,
                                       const transfer::v1::ListFilesRequest* request)
        -> ::grpc::ServerWriteReactor<transfer::v1::ListFilesResponse>*
    {
        return startCall<Writer>(
            executor_, {*context, authentication_, workers_, ready_.load(), bearer(*context)},
            [request, slots = &listings_](Writer& reactor, Request& call, std::stop_token stop)
            { return listFiles(reactor, call, stop, *request, *slots); });
    }

    auto TransferController::GetFileInfo(::grpc::CallbackServerContext* context,
                                         const transfer::v1::GetFileInfoRequest* request,
                                         transfer::v1::GetFileInfoResponse* response)
        -> ::grpc::ServerUnaryReactor*
    {
        return startCall<agrpc::ServerUnaryReactor>(
            executor_, {*context, authentication_, workers_, ready_.load(), bearer(*context)},
            [request, response](agrpc::ServerUnaryReactor&, Request& call, std::stop_token stop)
            { return getFileInfo(call, stop, *request, *response); });
    }

    auto TransferController::DownloadFile(::grpc::CallbackServerContext* context,
                                          const transfer::v1::DownloadFileRequest* request)
        -> ::grpc::ServerWriteReactor<transfer::v1::DownloadFileResponse>*
    {
        return startCall<DownloadWriter>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::download_file},
            [request, slots = &downloads_](DownloadWriter& reactor, Request& call,
                                           std::stop_token stop)
            { return downloadFile(reactor, call, stop, *request, *slots); });
    }

    auto TransferController::DownloadArchive(::grpc::CallbackServerContext* context,
                                             const transfer::v1::DownloadArchiveRequest* request)
        -> ::grpc::ServerWriteReactor<transfer::v1::DownloadArchiveResponse>*
    {
        return startCall<ArchiveWriter>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::download_file},
            [request, tasks = tasks_, slots = &downloads_](ArchiveWriter& reactor, Request& call,
                                                           std::stop_token stop)
            { return downloadArchive(reactor, call, stop, *request, *slots, tasks); });
    }

    auto TransferController::UploadFile(::grpc::CallbackServerContext* context,
                                        transfer::v1::UploadFileResponse* response)
        -> ::grpc::ServerReadReactor<transfer::v1::UploadFileRequest>*
    {
        return startCall<UploadReader>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::upload_file},
            [response, slots = resumable_ ? &resumable_->writers_ : &uploads_](
                UploadReader& reactor, Request& call, std::stop_token stop)
            { return uploadFile(reactor, call, stop, *response, *slots); });
    }

    auto TransferController::UploadArchive(::grpc::CallbackServerContext* context,
                                           transfer::v1::UploadArchiveResponse* response)
        -> ::grpc::ServerReadReactor<transfer::v1::UploadArchiveRequest>*
    {
        return startCall<ArchiveUploadReader>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::upload_file},
            [response, tasks = tasks_](ArchiveUploadReader& reactor, Request& call,
                                       std::stop_token stop)
            { return uploadArchive(reactor, call, stop, tasks, *response); });
    }

    auto TransferController::GetArchiveUploadReceipt(
        ::grpc::CallbackServerContext* context, const transfer::v1::ArchiveReceiptRequest* request,
        transfer::v1::ArchiveReceiptStatus* response) -> ::grpc::ServerUnaryReactor*
    {
        return startCall<agrpc::ServerUnaryReactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::upload_file},
            [tasks = tasks_, request,
             response](agrpc::ServerUnaryReactor&, Request& call,
                       std::stop_token stop) -> cobalt::task<::grpc::Status>
            {
                call.check(stop);
                if (!tasks)
                    co_return ::grpc::Status(::grpc::UNAVAILABLE, "Receipt service unavailable");
                const auto r = co_await tasks->receipts_.query(call.workers_, call.owner_,
                                                               request->receipt_id(), stop);
                response->set_receipt_id(r.id_);
                response->set_created_at_ms(r.created_);
                if (r.finished_)
                    response->set_finished_at_ms(r.finished_);
                if (auto code = r.failure_.empty() ? tx::receiptError(r.state_)
                                                   : std::string_view(r.failure_);
                    !code.empty())
                    response->set_error_code(std::string(code));
                switch (r.state_)
                {
                case tx::ReceiptState::receiving:
                    response->set_state(v1::ARCHIVE_RECEIVING);
                    break;
                case tx::ReceiptState::publishing:
                    response->set_state(v1::ARCHIVE_PUBLISHING);
                    break;
                case tx::ReceiptState::committed:
                    response->set_state(v1::ARCHIVE_COMMITTED);
                    describeArchive(*r.receipt_, *response->mutable_receipt());
                    response->mutable_receipt()->set_receipt_id(r.id_);
                    break;
                case tx::ReceiptState::partial:
                    response->set_state(v1::ARCHIVE_PARTIAL);
                    response->set_published_files(r.published_);
                    break;
                case tx::ReceiptState::in_doubt:
                    response->set_state(v1::ARCHIVE_IN_DOUBT);
                    break;
                case tx::ReceiptState::failed:
                    response->set_state(v1::ARCHIVE_FAILED);
                    break;
                }
                co_return ::grpc::Status::OK;
            });
    }

    auto TransferController::PlanDeltaDownload(::grpc::CallbackServerContext* context,
                                               const v1::FilePlanRequest* request,
                                               v1::FilePlanReply* response)
        -> ::grpc::ServerUnaryReactor*
    {
        return startCall<agrpc::ServerUnaryReactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::download_file},
            [response, request](agrpc::ServerUnaryReactor&, Request& call,
                                std::stop_token stop) -> cobalt::task<::grpc::Status>
            {
                auto active = call.workers_.trackTransfer();
                asio::random_access_file file(co_await cobalt::this_coro::executor);
                auto plan = [&]
                {
                    call.check(stop);
                    auto r = tx::planDownload(file,
                                              {request->path(), request->if_version(),
                                               request->basis_size(), request->signatures()},
                                              stop);
                    response->set_version(r.version_);
                    response->set_file_size(r.size_);
                    response->set_scanned_bytes(r.scanned_);
                    response->set_fallback_reason(r.reason_);
                    response->set_instructions(std::move(r.instructions_));
                };
                if (auto& resources = call.workers_.transfers_)
                    co_await resources->charge(call.owner_, tx::Direction::receive,
                                               request->signatures().size(), stop);
                co_await work::run(call.workers_, work::WorkKind::file, plan, stop);
                if (auto& resources = call.workers_.transfers_)
                    co_await resources->charge(call.owner_, tx::Direction::send,
                                               response->instructions().size(), stop);
                co_return ::grpc::Status::OK;
            });
    }
    auto TransferController::PreflightDeltaUpload(::grpc::CallbackServerContext* context,
                                                  const v1::PreflightDeltaUploadRequest* request,
                                                  v1::PreflightFileReply* response)
        -> ::grpc::ServerUnaryReactor*
    {
        return startCall<agrpc::ServerUnaryReactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::upload_file},
            [uploads = resumable_, response, request](agrpc::ServerUnaryReactor&, Request& call,
                                                      std::stop_token stop)
            {
                return control(call, stop, uploads,
                               [request, response, stop](tx::UploadService& service,
                                                         std::int64_t owner,
                                                         const std::function<void()>& check)
                               {
                                   tx::FileProbe q;
                                   q.action_ = "open";
                                   q.directory_ = request->directory();
                                   q.name_ = request->file_name();
                                   q.confirmed_ = request->confirmed();
                                   q.size_ = request->file_size();
                                   auto r = service.inspect(owner, q, stop);
                                   check();
                                   response->set_preflight_id(r.id_);
                                   response->set_signatures(std::move(r.signatures_));
                                   response->set_basis_size(r.basis_);
                                   response->set_exists(r.exists_);
                                   response->set_issue(r.issue_);
                                   if (r.available_)
                                       response->set_available_bytes(*r.available_);
                               });
            });
    }
    auto TransferController::GetPreflightUploadSignatures(
        ::grpc::CallbackServerContext* context, const v1::PreflightUploadSignaturesRequest* request,
        v1::PreflightFileReply* response) -> ::grpc::ServerUnaryReactor*
    {
        return startCall<agrpc::ServerUnaryReactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::upload_file},
            [uploads = resumable_, response, request](agrpc::ServerUnaryReactor&, Request& call,
                                                      std::stop_token stop)
            {
                return control(call, stop, uploads,
                               [request, response, stop](tx::UploadService& service,
                                                         std::int64_t owner,
                                                         const std::function<void()>& check)
                               {
                                   tx::FileProbe q;
                                   q.id_ = request->preflight_id();
                                   q.action_ = request->action();
                                   q.first_ = request->first_block();
                                   if (q.action_ == "open")
                                       throw std::invalid_argument("Invalid action");
                                   auto r = service.inspect(owner, q, stop);
                                   check();
                                   response->set_preflight_id(r.id_);
                                   response->set_signatures(std::move(r.signatures_));
                                   response->set_basis_size(r.basis_);
                                   response->set_exists(r.exists_);
                                   response->set_issue(r.issue_);
                                   if (r.available_)
                                       response->set_available_bytes(*r.available_);
                               });
            });
    }
    auto TransferController::GetUploadSignatures(::grpc::CallbackServerContext* context,
                                                 const v1::FileSignatureRequest* request,
                                                 v1::FileSignatures* response)
        -> ::grpc::ServerUnaryReactor*
    {
        return startCall<agrpc::ServerUnaryReactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::upload_file},
            [uploads = resumable_, response,
             request](agrpc::ServerUnaryReactor&, Request& call,
                      std::stop_token stop) -> cobalt::task<::grpc::Status>
            {
                auto status = co_await control(
                    call, stop, uploads,
                    [request, response, stop](tx::UploadService& service, std::int64_t owner,
                                              const std::function<void()>& check)
                    {
                        auto page = service.signatures(owner, request->upload_id(),
                                                       request->first_block(), stop);
                        check();
                        response->set_first_block(request->first_block());
                        response->set_basis_size(page.size_);
                        response->set_signatures(std::move(page.bytes_));
                    });
                if (status.ok() && call.workers_.transfers_)
                    co_await call.workers_.transfers_->charge(call.owner_, tx::Direction::send,
                                                              response->signatures().size(), stop);
                co_return status;
            });
    }
    auto TransferController::WriteUploadDelta(::grpc::CallbackServerContext* context,
                                              v1::UploadStatus* response)
        -> ::grpc::ServerReadReactor<v1::WriteUploadDeltaRequest>*
    {
        return startCall<DeltaReader>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::upload_file},
            [uploads = resumable_, response](DeltaReader& reactor, Request& call,
                                             std::stop_token stop)
            { return writeDelta(reactor, call, stop, uploads, *response); });
    }
    auto TransferController::BeginUpload(::grpc::CallbackServerContext* context,
                                         const transfer::v1::BeginUploadRequest* request,
                                         transfer::v1::UploadStatus* response)
        -> ::grpc::ServerUnaryReactor*
    {
        return startCall<agrpc::ServerUnaryReactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::upload_file},
            [uploads = resumable_, response, request](agrpc::ServerUnaryReactor&, Request& call,
                                                      std::stop_token stop)
            {
                return control(
                    call, stop, uploads,
                    [request, response](tx::UploadService& service, std::int64_t owner,
                                        const std::function<void()>&)
                    {
                        const auto& in = *request;
                        const auto& file = in.file();
                        if (!file.has_file_size() || !v1::DigestMode_IsValid(in.digest_mode()) ||
                            (in.digest_mode() == v1::PRECOMPUTED ? in.sha256().size() != 32
                                                                 : !in.sha256().empty()))
                            throw tx::UploadError(tx::Issue::invalid, "Invalid upload header");
                        describe(
                            service.begin(owner, {in.request_id(), file.directory(),
                                                  file.file_name(), in.sha256(), file.file_size(),
                                                  file.confirmed(), in.delta()}),
                            *response);
                    });
            });
    }
    auto TransferController::GetUploadStatus(::grpc::CallbackServerContext* context,
                                             const transfer::v1::UploadReference* request,
                                             transfer::v1::UploadStatus* response)
        -> ::grpc::ServerUnaryReactor*
    {
        return startCall<agrpc::ServerUnaryReactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::upload_file},
            [uploads = resumable_, response, request](agrpc::ServerUnaryReactor&, Request& call,
                                                      std::stop_token stop)
            {
                return control(call, stop, uploads,
                               [request, response](tx::UploadService& service, std::int64_t owner,
                                                   const std::function<void()>&)
                               {
                                   const auto& in = *request;
                                   describe(service.get(owner, in.upload_id()), *response);
                               });
            });
    }
    auto TransferController::ListUploads(::grpc::CallbackServerContext* context,
                                         const transfer::v1::ListUploadsRequest* request,
                                         transfer::v1::ListUploadsResponse* response)
        -> ::grpc::ServerUnaryReactor*
    {
        return startCall<agrpc::ServerUnaryReactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::upload_file},
            [uploads = resumable_, response, request](agrpc::ServerUnaryReactor&, Request& call,
                                                      std::stop_token stop)
            {
                return control(call, stop, uploads,
                               [request, response](tx::UploadService& service, std::int64_t owner,
                                                   const std::function<void()>&)
                               {
                                   const auto& in = *request;
                                   const auto page =
                                       service.list(owner, in.state(), in.after_id(), in.limit());
                                   for (const auto& item : page.items_)
                                       describe(item, *response->add_uploads());
                                   response->set_next_id(page.next_);
                               });
            });
    }
    auto TransferController::AbortUpload(::grpc::CallbackServerContext* context,
                                         const transfer::v1::UploadReference* request,
                                         transfer::v1::UploadStatus* response)
        -> ::grpc::ServerUnaryReactor*
    {
        return startCall<agrpc::ServerUnaryReactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::upload_file},
            [uploads = resumable_, response, request](agrpc::ServerUnaryReactor&, Request& call,
                                                      std::stop_token stop)
            {
                return control(call, stop, uploads,
                               [request, response](tx::UploadService& service, std::int64_t owner,
                                                   const std::function<void()>&)
                               {
                                   const auto& in = *request;
                                   describe(service.abort(owner, in.upload_id()), *response);
                               });
            });
    }
    auto TransferController::CommitUpload(::grpc::CallbackServerContext* context,
                                          const transfer::v1::CommitUploadRequest* request,
                                          transfer::v1::UploadReceipt* response)
        -> ::grpc::ServerUnaryReactor*
    {
        return startCall<agrpc::ServerUnaryReactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::upload_file},
            [uploads = resumable_, response, request](agrpc::ServerUnaryReactor&, Request& call,
                                                      std::stop_token stop)
            {
                return control(call, stop, uploads,
                               [request, response](tx::UploadService& service, std::int64_t owner,
                                                   const std::function<void()>& check)
                               {
                                   const auto& in = *request;
                                   receipt(
                                       service.commit(owner, in.upload_id(), in.sha256(), check),
                                       *response);
                               });
            });
    }
    auto TransferController::WriteUpload(::grpc::CallbackServerContext* context,
                                         transfer::v1::UploadStatus* response)
        -> ::grpc::ServerReadReactor<transfer::v1::WriteUploadRequest>*
    {
        return startCall<PartReader>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::upload_file},
            [uploads = resumable_, response](PartReader& reactor, Request& call,
                                             std::stop_token stop)
            { return writeParts(reactor, call, stop, uploads, *response); });
    }

    auto TransferController::CreateBatchDownloadLinks(
        ::grpc::CallbackServerContext* context, const v1::CreateBatchDownloadLinksRequest* request,
        v1::CreateBatchDownloadLinksResponse* response) -> ::grpc::ServerUnaryReactor*
    {
        return startCall<agrpc::ServerUnaryReactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::download_file},
            [batches = batches_, request, response](agrpc::ServerUnaryReactor&, Request& call,
                                                    std::stop_token stop)
            { return batchControl(call, stop, batches, request, response, nullptr, nullptr); });
    }
    auto TransferController::ListBatchDownloadLinks(::grpc::CallbackServerContext* context,
                                                    const v1::ListBatchDownloadLinksRequest*,
                                                    v1::ListBatchDownloadLinksResponse* response)
        -> ::grpc::ServerUnaryReactor*
    {
        return startCall<agrpc::ServerUnaryReactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::download_file},
            [batches = batches_, response](agrpc::ServerUnaryReactor&, Request& call,
                                           std::stop_token stop)
            { return batchControl(call, stop, batches, nullptr, nullptr, response, nullptr); });
    }
    auto TransferController::RevokeBatchDownloadLinks(
        ::grpc::CallbackServerContext* context, const v1::RevokeBatchDownloadLinksRequest* request,
        v1::RevokeBatchDownloadLinksResponse*) -> ::grpc::ServerUnaryReactor*
    {
        return startCall<agrpc::ServerUnaryReactor>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::download_file},
            [batches = batches_, request](agrpc::ServerUnaryReactor&, Request& call,
                                          std::stop_token stop)
            { return batchControl(call, stop, batches, nullptr, nullptr, nullptr, request); });
    }
    namespace
    {
        using BidiWriter = agrpc::ServerBidiReactor<v1::WriteUploadRequest, v1::UploadStatus>;
        auto streamParts(BidiWriter& reactor, Request& call, std::stop_token stop,
                         tx::UploadService* uploads) -> cobalt::task<::grpc::Status>
        {
            if (!uploads)
                co_return ::grpc::Status(::grpc::PERMISSION_DENIED, "Resumable upload disabled");
            if (!uploads->writers_.try_acquire())
                throw work::WorkException(work::WorkError::busy);
            boost::scope::scope_exit release([&] { uploads->writers_.release(); });
            auto flow = tx::admit(call.workers_.transfers_, call.owner_, tx::Direction::receive);
            if (!flow)
                throw work::WorkException(work::WorkError::busy);
            const auto active = call.workers_.trackTransfer();
            struct SItem
            {
                    int kind_{};
                    std::uint64_t off_{};
                    std::uint64_t len_{};
                    std::string data_;
                    bool flag_{};
            };
            constexpr std::size_t smax_bytes = 4U * 1024U * 1024U;
            struct SPipe
            {
                    std::mutex mu_;
                    std::deque<SItem> q_;
                    std::vector<std::string> pool_;
                    std::size_t bytes_{};
                    std::size_t pool_bytes_{};
                    std::exception_ptr err_;
            };
            auto spipe = std::make_shared<SPipe>();
            const auto conn_ex = co_await cobalt::this_coro::executor;
            std::unique_ptr<tx::UploadWriter> writer;
            std::optional<cobalt::promise<void>> sactive;
            auto sdrain = [&](asio::executor_arg_t, cobalt::executor) -> cobalt::promise<void>
            {
                try
                {
                    while (true)
                    {
                        v1::UploadStatus ack;
                        auto job = [spipe, &writer, &call, uploads, stop, &ack]() -> bool
                        {
                            while (true)
                            {
                                SItem item;
                                {
                                    std::lock_guard lk(spipe->mu_);
                                    if (spipe->q_.empty())
                                        return false;
                                    item = std::move(spipe->q_.front());
                                    if (item.kind_ == 1)
                                        spipe->bytes_ -= item.data_.size();
                                    spipe->q_.pop_front();
                                }
                                call.check(stop);
                                if (item.kind_ == 0 && !writer)
                                    writer = uploads->open(call.owner_, item.data_, item.off_,
                                                           false, {}, false, item.flag_);
                                else if (item.kind_ == 1 && writer)
                                {
                                    writer->append(
                                        item.off_, item.data_, [&] { call.check(stop); },
                                        tx::stream_chunk_bytes);
                                    item.data_.clear();
                                    std::lock_guard lk(spipe->mu_);
                                    if (spipe->pool_bytes_ + item.data_.capacity() <=
                                        smax_bytes + tx::stream_chunk_bytes)
                                    {
                                        spipe->pool_bytes_ += item.data_.capacity();
                                        spipe->pool_.push_back(std::move(item.data_));
                                    }
                                }
                                else if (item.kind_ == 2 && writer)
                                {
                                    writer->checkpoint(item.off_, item.len_, item.data_,
                                                       item.flag_);
                                    describe(writer->finish(), ack);
                                    return true;
                                }
                                else
                                    throw tx::UploadError(tx::Issue::invalid,
                                                          "Invalid write sequence");
                            }
                        };
                        bool has_ack =
                            co_await work::run(call.workers_, work::WorkKind::file, job, stop);
                        if (has_ack)
                        {
                            reactor.initiate_write(ack);
                            if (!co_await reactor.wait_for_write(cobalt::use_op))
                                throw tx::UploadError(tx::Issue::invalid, "Write closed");
                        }
                        std::lock_guard lk(spipe->mu_);
                        if (spipe->q_.empty())
                            break;
                    }
                }
                catch (...)
                {
                    std::lock_guard lk(spipe->mu_);
                    if (!spipe->err_)
                        spipe->err_ = std::current_exception();
                }
            };
            auto sflush = [&]() -> cobalt::task<void>
            {
                while (true)
                {
                    if (sactive)
                    {
                        co_await *sactive;
                        sactive.reset();
                    }
                    std::lock_guard lk(spipe->mu_);
                    if (spipe->err_)
                        std::rethrow_exception(spipe->err_);
                    if (spipe->q_.empty())
                        break;
                    sactive.emplace(sdrain(asio::executor_arg, conn_ex));
                }
            };
            v1::WriteUploadRequest input;
            bool opened = false;
            ::grpc::Status result;
            try
            {
                for (;;)
                {
                    input.Clear();
                    if (opened)
                    {
                        std::string recycled;
                        {
                            std::lock_guard lk(spipe->mu_);
                            if (!spipe->pool_.empty())
                            {
                                recycled = std::move(spipe->pool_.back());
                                spipe->pool_bytes_ -= recycled.capacity();
                                spipe->pool_.pop_back();
                            }
                        }
                        if (recycled.capacity() > 0)
                            input.mutable_chunk()->mutable_data()->swap(recycled);
                    }
                    reactor.initiate_read(input);
                    bool ok = co_await reactor.wait_for_read(cobalt::use_op);
                    call.check(stop);
                    if (!ok)
                        break;
                    if (flow->limited() && input.has_chunk())
                        co_await flow->consume(input.chunk().data().size(), stop);
                    SItem item;
                    if (input.has_header() && input.header().has_offset())
                    {
                        opened = true;
                        item.kind_ = 0;
                        item.off_ = input.header().offset();
                        item.data_ = std::move(*input.mutable_header()->mutable_upload_id());
                        item.flag_ = input.header().prefix_digest();
                    }
                    else if (input.has_chunk())
                    {
                        item.kind_ = 1;
                        item.off_ = input.chunk().offset();
                        item.data_ = std::move(*input.mutable_chunk()->mutable_data());
                    }
                    else if (input.has_part_digest())
                    {
                        item.kind_ = 2;
                        auto& d = *input.mutable_part_digest();
                        item.off_ = d.offset();
                        item.len_ = d.length();
                        item.data_ = std::move(*d.mutable_sha256());
                        item.flag_ = d.prefix();
                    }
                    else
                        throw tx::UploadError(tx::Issue::invalid, "Invalid write sequence");
                    std::size_t queued_bytes{};
                    {
                        std::lock_guard lk(spipe->mu_);
                        if (spipe->err_)
                            std::rethrow_exception(spipe->err_);
                        queued_bytes = spipe->bytes_;
                    }
                    if (queued_bytes >= smax_bytes && sactive)
                    {
                        co_await *sactive;
                        sactive.reset();
                        std::lock_guard lk(spipe->mu_);
                        if (spipe->err_)
                            std::rethrow_exception(spipe->err_);
                    }
                    bool need = false;
                    const int item_kind = item.kind_;
                    {
                        std::lock_guard lk(spipe->mu_);
                        if (item.kind_ == 1)
                            spipe->bytes_ += item.data_.size();
                        spipe->q_.push_back(std::move(item));
                        need = !sactive.has_value() && item_kind != 0;
                    }
                    if (sactive && sactive->ready())
                    {
                        co_await *sactive;
                        sactive.reset();
                        std::lock_guard lk(spipe->mu_);
                        if (spipe->err_)
                            std::rethrow_exception(spipe->err_);
                        need = !spipe->q_.empty();
                    }
                    if (need)
                        sactive.emplace(sdrain(asio::executor_arg, conn_ex));
                }
                co_await sflush();
                if (!writer)
                    throw tx::UploadError(tx::Issue::invalid, "Missing header");
            }
            catch (...)
            {
                result = failure();
            }
            if (sactive)
            {
                try
                {
                    co_await *sactive;
                }
                catch (...)
                {
                }
                sactive.reset();
            }
            auto cleanup = [&] { writer.reset(); };
            co_await work::run(call.workers_, work::WorkKind::file, cleanup);
            co_return result;
        }
    } // namespace

    auto TransferController::StreamUpload(::grpc::CallbackServerContext* context)
        -> ::grpc::ServerBidiReactor<transfer::v1::WriteUploadRequest, transfer::v1::UploadStatus>*
    {
        return startCall<BidiWriter>(
            executor_,
            {*context, authentication_, workers_, ready_.load(), bearer(*context),
             Permission::upload_file},
            [uploads = resumable_](BidiWriter& reactor, Request& call, std::stop_token stop)
            { return streamParts(reactor, call, stop, uploads); });
    }
    void registerAll(::grpc::ServerBuilder& builder, TransferController& controller)
    {
        builder.RegisterService(&controller);
    }
} // namespace netdisk::controller::grpc
