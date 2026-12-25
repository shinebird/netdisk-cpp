#include "netdisk-cpp/service/grpc/Upload.hpp"
#include "netdisk-cpp/service/generic/files/FileQuery.hpp"

#include <limits>
#include <string>
#include <system_error>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/write.hpp>
#include <boost/cobalt/op.hpp>

namespace netdisk::service::grpc
{
    namespace asio = boost::asio;
    namespace cobalt = boost::cobalt;
    namespace fs = std::filesystem;
    namespace v1 = transfer::v1;
    using enum ::grpc::StatusCode;

    auto Upload::open(const v1::UploadHeader& header, const asio::any_io_executor& executor)
        -> ::grpc::Status
    {
        if (!header.has_file_size() ||
            header.file_size() > std::numeric_limits<std::int64_t>::max())
            return {INVALID_ARGUMENT, "Invalid upload size"};
        const auto& text = header.file_name();
        if (text.contains('\0'))
            return {INVALID_ARGUMENT, "Invalid upload name"};
        const fs::path name(std::u8string(text.begin(), text.end()));
        if (!utils::filesystem::validUploadFileName(name))
            return {INVALID_ARGUMENT, "Invalid upload name"};
        const auto directory = files::absolutePath(header.directory());
        target_ = directory / name;
        if (utils::filesystem::reservedUploadPath(target_))
            return {PERMISSION_DENIED, "Reserved file"};
        expected_ = header.file_size();
        confirmed_ = header.confirmed();
        const auto status = fs::symlink_status(target_);
        if (fs::exists(status))
        {
            if (!fs::is_regular_file(status))
                return {FAILED_PRECONDITION, "Expected an ordinary file"};
            if (!confirmed_)
                return {ALREADY_EXISTS, "File already exists"};
        }
        temporary_.emplace(directory, executor);
        return ::grpc::Status::OK;
    }

    auto Upload::accept(const v1::UploadFileRequest& message, std::size_t max_chunk)
        -> cobalt::task<::grpc::Status>
    {
        if (committed_)
            co_return ::grpc::Status(INVALID_ARGUMENT, "Message after commit");
        if (message.has_commit())
        {
            if (received_ != expected_)
                co_return ::grpc::Status(INVALID_ARGUMENT, "Incomplete upload");
            committed_ = true;
            co_return ::grpc::Status::OK;
        }
        if (!message.has_chunk())
            co_return ::grpc::Status(INVALID_ARGUMENT, "Expected upload chunk or commit");

        const auto& chunk = message.chunk();
        const auto& data = chunk.data();
        if (data.size() > max_chunk)
            co_return ::grpc::Status(RESOURCE_EXHAUSTED, "Upload chunk too large");
        if (data.empty() || chunk.offset() != received_ || data.size() > expected_ - received_)
            co_return ::grpc::Status(INVALID_ARGUMENT, "Invalid upload offset or length");

        auto [error, written] = co_await asio::async_write(temporary_->file(), asio::buffer(data),
                                                           asio::as_tuple(cobalt::use_op));
        if (error)
            throw std::system_error(static_cast<std::error_code>(error));
        if (written != data.size())
            co_return ::grpc::Status(DATA_LOSS, "Incomplete file write");
        received_ += written;
        co_return ::grpc::Status::OK;
    }

    auto Upload::close() -> ::grpc::Status
    {
        if (!committed_)
            return {INVALID_ARGUMENT, "Missing upload commit"};
        temporary_->file().close();
        return ::grpc::Status::OK;
    }

    auto Upload::publish(v1::UploadFileResponse& response) -> ::grpc::Status
    {
        if (!temporary_ || !committed_ || temporary_->file().is_open())
            return {FAILED_PRECONDITION, "Upload not ready for publication"};
        // A competing uploader may have published between open and half-close.
        if (!temporary_->publish(target_, confirmed_))
            return {ALREADY_EXISTS, "File already exists"};
        temporary_.reset();
        response.set_bytes_written(received_);
        return ::grpc::Status::OK;
    }
} // namespace netdisk::service::grpc
