#include "netdisk-cpp/service/grpc/FileClient.hpp"
#include "netdisk/transfer/v1/transfer.grpc.pb.h"

#include <chrono>
#include <exception>
#include <memory>
#include <stdexcept>
#include <vector>

#include <agrpc/client_callback.hpp>
#include <agrpc/reactor_ptr.hpp>

#include <boost/asio/strand.hpp>
#include <boost/cobalt.hpp>
#include <boost/url.hpp>

#include <grpcpp/create_channel.h>
#include <grpcpp/security/credentials.h>

namespace netdisk::service::grpc
{
    namespace
    {
        namespace pb = netdisk::transfer::v1;
        namespace cobalt = boost::cobalt;
        using Stub = pb::Transfer::Stub;

        auto makeStub(const client::ClientOptions& options) -> std::unique_ptr<Stub>
        {
            const auto url = boost::urls::parse_uri(options.server_).value();
            const auto target =
                std::string(url.encoded_host()) + ":" + std::to_string(options.grpc_port_);
            return pb::Transfer::NewStub(::grpc::CreateChannel(
                target, ::grpc::SslCredentials({options.trust_.pem(), {}, {}})));
        }

        void checkStatus(const ::grpc::Status& status)
        {
            using enum ::grpc::StatusCode;
            switch (status.error_code())
            {
            case OK:
                return;
            case UNAUTHENTICATED:
                throw std::runtime_error("Login expired");
            case PERMISSION_DENIED:
                throw std::runtime_error("Permission denied");
            case INVALID_ARGUMENT:
                throw std::runtime_error("Invalid remote path");
            case NOT_FOUND:
                throw std::runtime_error("Remote path not found");
            case FAILED_PRECONDITION:
                throw std::runtime_error("Unsupported file type");
            case RESOURCE_EXHAUSTED:
                throw std::runtime_error("File service busy or query limit exceeded");
            case UNAVAILABLE:
                throw std::runtime_error("File service unavailable");
            default:
                throw std::runtime_error("File query failed with gRPC status " +
                                         std::to_string(status.error_code()));
            }
        }

        auto requireLinks(Stub& stub, const client::ClientOptions& options,
                          const std::string& token, bool compare) -> cobalt::task<void>
        {
            pb::GetCapabilitiesRequest request;
            pb::GetCapabilitiesResponse response;
            auto ex = boost::asio::make_strand(co_await cobalt::this_coro::executor);
            auto op = agrpc::make_reactor<agrpc::ClientUnaryReactor>(ex);
            op->context().AddMetadata("authorization", "Bearer " + token);
            op->context().set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(60));
            op->start(&Stub::async::GetCapabilities, stub.async(), request, response);
            std::stop_callback cancel(options.stop_, [&] { op->context().TryCancel(); });
            checkStatus(co_await op->wait_for_finish(cobalt::use_op));
            const auto& caps = response.file_links();
            if (caps.version() != 1 || !caps.inspect() || (compare && !caps.compare()))
                throw std::runtime_error("Server does not support link inspection or comparison");
        }

        auto decode(const pb::FileInfo& input) -> files::FileInfo
        {
            if (input.absolute_path().empty() || input.absolute_path().contains('\0') ||
                input.file_name().contains('\0'))
                throw std::runtime_error("Invalid file metadata");
            files::FileInfo file;
            file.file_name_ = input.file_name();
            file.absolute_path_ = input.absolute_path();
            if (input.has_file_size())
                file.file_size_ = input.file_size();
            file.is_directory_ = input.is_directory();
            file.last_modified_ms_ = input.last_modified_ms();
            if (input.has_link_info())
            {
                auto& links = file.link_info_.emplace();
                const auto& info = input.link_info();
                using Kind = utils::filesystem::EntryKind;
                switch (info.kind())
                {
                case pb::FileLinkInfo::REGULAR:
                    links.kind_ = Kind::regular;
                    break;
                case pb::FileLinkInfo::DIRECTORY:
                    links.kind_ = Kind::directory;
                    break;
                case pb::FileLinkInfo::SYMBOLIC_LINK:
                    links.kind_ = Kind::symbolic_link;
                    break;
                case pb::FileLinkInfo::REPARSE_POINT:
                    links.kind_ = Kind::reparse_point;
                    break;
                case pb::FileLinkInfo::OTHER:
                    links.kind_ = Kind::other;
                    break;
                default:
                    throw std::runtime_error("Invalid file kind");
                }
                if (info.has_hard_link_count())
                    links.hard_link_count_ = info.hard_link_count();
                if (info.has_target())
                    links.target_ = info.target();
            }
            return file;
        }
    } // namespace

    template <class Message, class Request, class Method, class Receive>
    static auto readStream(const client::ClientOptions& options, const std::string& token,
                           const Request& request, Method method, Receive& receive)
        -> cobalt::task<void>
    {
        auto stub = makeStub(options);
        if (request.inspect_links())
            co_await requireLinks(*stub, options, token, false);
        Message message;
        auto ex = boost::asio::make_strand(co_await cobalt::this_coro::executor);
        auto op = agrpc::make_reactor<agrpc::ClientReadReactor<Message>>(ex);
        op->context().AddMetadata("authorization", "Bearer " + token);
        op->start(method, stub->async(), request);
        std::stop_callback cancel(options.stop_, [&] { op->context().TryCancel(); });
        std::exception_ptr failure;
        try
        {
            std::vector<files::FileInfo> batch;
            for (;;)
            {
                message.Clear();
                op->initiate_read(message);
                if (!co_await op->wait_for_read(cobalt::use_op))
                    break;
                if (message.files_size() > static_cast<int>(files::max_files) ||
                    message.ByteSizeLong() > files::max_bytes)
                    throw std::runtime_error("Invalid gRPC listing batch");
                batch.clear();
                for (const auto& file : message.files())
                {
                    batch.push_back(decode(file));
                    files::validateLinks(batch.back(), request.inspect_links());
                }
                co_await receive(message, batch);
            }
        }
        catch (...)
        {
            failure = std::current_exception();
            op->context().TryCancel();
        }
        const auto status = co_await op->wait_for_finish(cobalt::use_op);
        if (failure)
            std::rethrow_exception(failure);
        checkStatus(status);
    }

    auto listFiles(const client::ClientOptions& options, const std::string& token,
                   const std::string& path, const client::FileConsumer& consume, bool inspect)
        -> cobalt::task<void>
    {
        pb::ListFilesRequest request;
        request.set_inspect_links(inspect);
        request.set_path(path);
        auto receive = [&](const auto&, const std::vector<files::FileInfo>& batch)
        {
            if (batch.empty())
                throw std::runtime_error("Empty gRPC listing batch");
            return consume(batch);
        };
        co_await readStream<pb::ListFilesResponse>(options, token, request, &Stub::async::ListFiles,
                                                   receive);
    }

    auto searchFiles(const client::ClientOptions& options, const std::string& token,
                     const files::SearchOptions& query, const client::FileConsumer& consume,
                     const client::SearchObserver& observe) -> cobalt::task<files::SearchProgress>
    {
        pb::SearchFilesRequest request;
        request.set_inspect_links(query.inspect_links_);
        request.set_path(query.path_);
        request.set_name(query.name_);
        request.set_recursive(query.recursive_);
        request.set_case_sensitive(query.case_sensitive_);
        request.set_limit(query.limit_);
        request.set_max_depth(query.max_depth_);
        switch (query.type_)
        {
        case files::SearchType::all:
            request.set_type(pb::FILE_SEARCH_ALL);
            break;
        case files::SearchType::file:
            request.set_type(pb::FILE_SEARCH_FILE);
            break;
        case files::SearchType::directory:
            request.set_type(pb::FILE_SEARCH_DIRECTORY);
            break;
        case files::SearchType::symlink:
            request.set_type(pb::FILE_SEARCH_SYMLINK);
            break;
        case files::SearchType::hardlinked:
            request.set_type(pb::FILE_SEARCH_HARDLINKED);
            break;
        }
        files::SearchProgress progress;
        auto receive = [&](const pb::SearchFilesResponse& message,
                           const std::vector<files::FileInfo>& batch) -> cobalt::task<void>
        {
            files::SearchProgress next{message.scanned(), message.matched(), message.skipped(), {}};
            if (message.has_summary())
            {
                using Summary = pb::FileSearchSummary;
                switch (message.summary().reason())
                {
                case Summary::COMPLETED:
                    next.end_ = files::SearchEnd::completed;
                    break;
                case Summary::RESULT_LIMIT:
                    next.end_ = files::SearchEnd::result_limit;
                    break;
                case Summary::SCAN_LIMIT:
                    next.end_ = files::SearchEnd::scan_limit;
                    break;
                case Summary::DEPTH_LIMIT:
                    next.end_ = files::SearchEnd::depth_limit;
                    break;
                default:
                    throw std::runtime_error("Unknown search reason");
                }
                if (message.summary().truncated() != (next.end_ != files::SearchEnd::completed))
                    throw std::runtime_error("Invalid search summary");
            }
            files::checkProgress(next, progress, progress.matched_ + batch.size(), query.limit_);
            progress = next;
            if (!batch.empty())
                co_await consume(batch);
            if (observe && !progress.end_)
                observe(progress);
        };
        co_await readStream<pb::SearchFilesResponse>(options, token, request,
                                                     &Stub::async::SearchFiles, receive);
        if (!progress.end_)
            throw std::runtime_error("Incomplete search");
        co_return progress;
    }

    auto fileInfo(const client::ClientOptions& options, const std::string& token,
                  const std::string& path, const files::QueryOptions& query)
        -> cobalt::task<files::FileDetails>
    {
        auto stub = makeStub(options);
        if (query.inspect_links_)
            co_await requireLinks(*stub, options, token, query.same_file_as_.has_value());
        pb::GetFileInfoRequest request;
        request.set_inspect_links(query.inspect_links_);
        if (query.same_file_as_)
            request.set_same_file_as(*query.same_file_as_);
        request.set_path(path);
        pb::GetFileInfoResponse response;
        auto ex = boost::asio::make_strand(co_await cobalt::this_coro::executor);
        auto op = agrpc::make_reactor<agrpc::ClientUnaryReactor>(ex);
        op->context().AddMetadata("authorization", "Bearer " + token);
        op->context().set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(60));
        op->start(&Stub::async::GetFileInfo, stub->async(), request, response);
        std::stop_callback cancel(options.stop_, [&] { op->context().TryCancel(); });
        checkStatus(co_await op->wait_for_finish(cobalt::use_op));
        if (!response.has_file())
            throw std::runtime_error("Missing gRPC file information");
        files::FileDetails details{decode(response.file()), response.is_regular_file()};
        files::validateLinks(details.file_, query.inspect_links_, details.is_regular_file_);
        if (response.has_same_file() != query.same_file_as_.has_value() ||
            (response.has_same_file() && !details.is_regular_file_))
            throw std::runtime_error("Invalid file comparison");
        if (response.has_same_file())
            details.same_file_ = response.same_file();
        co_return details;
    }
} // namespace netdisk::service::grpc
