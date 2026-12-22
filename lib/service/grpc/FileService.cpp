#include "netdisk-cpp/service/grpc/FileService.hpp"

#include <stdexcept>
#include <utility>

#include <google/protobuf/io/coded_stream.h>

namespace netdisk::service::grpc
{
    namespace v1 = ::netdisk::transfer::v1;

    namespace
    {
        auto describe(files::FileInfo file) -> v1::FileInfo
        {
            v1::FileInfo result;
            result.set_file_name(std::move(file.file_name_));
            result.set_absolute_path(std::move(file.absolute_path_));
            result.set_is_directory(file.is_directory_);
            if (file.file_size_)
                result.set_file_size(*file.file_size_);
            result.set_last_modified_ms(file.last_modified_ms_);
            return result;
        }

        auto encodedSize(const v1::FileInfo& file) -> std::size_t
        {
            // Each embedded message has a one-byte field tag and a varint length.
            static_assert(v1::ListFilesResponse::kFilesFieldNumber == 1);
            const auto bytes = file.ByteSizeLong();
            return 1 + google::protobuf::io::CodedOutputStream::VarintSize64(bytes) + bytes;
        }
    } // namespace

    auto searchOptions(const v1::SearchFilesRequest& input) -> files::SearchOptions
    {
        files::SearchOptions options{input.path(), input.name()};
        switch (input.type())
        {
        case v1::FILE_SEARCH_ALL:
            break;
        case v1::FILE_SEARCH_FILE:
            options.type_ = files::SearchType::file;
            break;
        case v1::FILE_SEARCH_DIRECTORY:
            options.type_ = files::SearchType::directory;
            break;
        default:
            throw std::invalid_argument("Invalid search type");
        }
        options.recursive_ = input.recursive();
        options.case_sensitive_ = input.case_sensitive();
        if (input.has_limit())
            options.limit_ = input.limit();
        if (input.has_max_depth())
            options.max_depth_ = input.max_depth();
        return options;
    }

    auto searchResponse(files::SearchBatch batch) -> v1::SearchFilesResponse
    {
        v1::SearchFilesResponse response;
        for (auto& file : batch.files_)
            *response.add_files() = describe(std::move(file));
        const auto& p = batch.progress_;
        response.set_scanned(p.scanned_);
        response.set_matched(p.matched_);
        response.set_skipped(p.skipped_);
        if (p.end_)
        {
            using Summary = v1::FileSearchSummary;
            auto& summary = *response.mutable_summary();
            summary.set_truncated(*p.end_ != files::SearchEnd::completed);
            switch (*p.end_)
            {
            case files::SearchEnd::completed:
                summary.set_reason(Summary::COMPLETED);
                break;
            case files::SearchEnd::result_limit:
                summary.set_reason(Summary::RESULT_LIMIT);
                break;
            case files::SearchEnd::scan_limit:
                summary.set_reason(Summary::SCAN_LIMIT);
                break;
            case files::SearchEnd::depth_limit:
                summary.set_reason(Summary::DEPTH_LIMIT);
                break;
            }
        }
        if (response.ByteSizeLong() > files::max_bytes)
            throw std::length_error("Search batch too large");
        return response;
    }

    auto getFileInfo(std::string_view path) -> transfer::v1::GetFileInfoResponse
    {
        auto info = files::getFileInfo(path);
        v1::GetFileInfoResponse response;
        *response.mutable_file() = describe(std::move(info.file_));
        response.set_is_regular_file(info.is_regular_file_);
        return response;
    }

    FileListing::FileListing(std::string_view path) : cursor_(path) {}

    auto FileListing::done() const noexcept -> bool { return !pending_ && cursor_.done(); }

    auto FileListing::next(std::stop_token stop) -> v1::ListFilesResponse
    {
        v1::ListFilesResponse batch;
        std::size_t bytes{};
        while (!done() && batch.files_size() < static_cast<int>(files::max_files) &&
               !stop.stop_requested())
        {
            if (!pending_)
            {
                auto file = cursor_.next(stop);
                if (!file)
                    break;
                pending_ = describe(std::move(*file));
            }
            const auto size = encodedSize(*pending_);
            if (size > files::max_bytes)
                throw std::length_error("File entry exceeds the response limit");
            if (size > files::max_bytes - bytes)
                break;
            *batch.add_files() = std::move(*pending_);
            pending_.reset();
            bytes += size;
        }
        return batch;
    }
} // namespace netdisk::service::grpc
