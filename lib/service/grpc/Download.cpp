#include "netdisk-cpp/service/grpc/Download.hpp"
#include "netdisk-cpp/service/generic/files/FileQuery.hpp"
#include "netdisk-cpp/service/generic/transfer/DownloadSource.hpp"

#include <algorithm>
#include <filesystem>
#include <system_error>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/cobalt/op.hpp>

namespace netdisk::service::grpc
{
    namespace
    {
        namespace asio = boost::asio;
        namespace cobalt = boost::cobalt;
        namespace v1 = ::netdisk::transfer::v1;
        using enum ::grpc::StatusCode;

    } // namespace

    Download::Download(const boost::asio::any_io_executor& executor) : file_(executor) {}

    auto Download::open(const v1::DownloadFileRequest& request, v1::DownloadHeader& header)
        -> ::grpc::Status
    {
        const auto path = files::absolutePath(request.path());
        const auto& range = request.range();
        if (request.has_range() && range.has_last() && range.last() < range.first())
            return {INVALID_ARGUMENT, "Reversed byte range"};
        if (request.has_suffix_length() && !request.suffix_length())
            return {INVALID_ARGUMENT, "Empty suffix"};
        if (!std::filesystem::is_regular_file(files::checkedStatus(path)))
            return {FAILED_PRECONDITION, "Expected a regular file"};

        const auto name = path.u8string();
        boost::system::error_code error;
        file_.open(reinterpret_cast<const char*>(name.c_str()), asio::file_base::read_only, error);
        if (error)
            throw std::system_error(static_cast<std::error_code>(error));

        const auto initial = transfer::snapshot(file_);
        if (request.has_if_version() && request.if_version() != initial.version_)
            return {FAILED_PRECONDITION, "File version mismatch"};
        version_ = initial.version_;
        std::optional<transfer::FileRange> selected = transfer::FileRange{0, initial.size_};
        if (request.has_range())
            selected = transfer::selectBytes(initial.size_, range.first(),
                                             range.has_last() ? std::optional(range.last())
                                                              : std::nullopt);
        else if (request.has_suffix_length())
            selected = transfer::selectSuffix(initial.size_, request.suffix_length());
        if (!selected)
            return {OUT_OF_RANGE, "Range starts outside file"};
        offset_ = selected->offset_;
        remaining_ = selected->count_;
        header.set_file_size(initial.size_);
        header.set_offset(offset_);
        header.set_length(remaining_);
        header.set_version(version_);
        return ::grpc::Status::OK;
    }

    auto Download::read(v1::DownloadChunk& chunk, std::size_t capacity)
        -> cobalt::task<::grpc::Status>
    {
        const std::uint64_t block_size = capacity;
        auto& data = *chunk.mutable_data();
        data.resize(static_cast<std::size_t>(std::min(remaining_, block_size)));
        auto [error, count] = co_await file_.async_read_some_at(offset_, asio::buffer(data),
                                                                asio::as_tuple(cobalt::use_op));
        if (error == asio::error::operation_aborted)
            co_return ::grpc::Status(CANCELLED, "Read cancelled");
        if (error && error != asio::error::eof)
            throw std::system_error(static_cast<std::error_code>(error));
        if (!count)
            co_return ::grpc::Status(DATA_LOSS, "Unexpected end of file");

        data.resize(count);
        chunk.set_offset(offset_);
        offset_ += count;
        remaining_ -= count;
        co_return ::grpc::Status::OK;
    }

    void Download::cancel() noexcept
    {
        boost::system::error_code ignored;
        file_.cancel(ignored);
    }

    auto Download::verify() -> ::grpc::Status
    {
        if (transfer::snapshot(file_).version_ != version_)
            return {ABORTED, "File changed during download"};
        return ::grpc::Status::OK;
    }
} // namespace netdisk::service::grpc
