#include "netdisk-cpp/service/http/FileQuery.hpp"
#include "netdisk-cpp/core/http/Config.hpp"
#include "netdisk-cpp/core/http/Connection.hpp"
#include "netdisk-cpp/core/http/StreamSource.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"

#include <optional>
#include <stdexcept>
#include <system_error>
#include <utility>

#include <boost/beast/http/status.hpp>
#include <boost/json.hpp>
#include <boost/scope/scope_exit.hpp>

namespace netdisk::service::http
{
    namespace work = core::work;
    namespace json = boost::json;
    namespace cobalt = boost::cobalt;

    namespace
    {
        using Status = boost::beast::http::status;

        auto fields(const files::FileInfo& file) -> json::object
        {
            json::object result{
                {      "fileName",                        file.file_name_},
                {  "absolutePath",                    file.absolute_path_},
                {   "isDirectory",                     file.is_directory_},
                {      "fileSize",                                nullptr},
                {"lastModifiedMs", std::to_string(file.last_modified_ms_)}
            };
            if (file.file_size_)
                result["fileSize"] = std::to_string(*file.file_size_);
            if (file.link_info_)
            {
                const auto& links = *file.link_info_;
                json::object info{
                    {"kind", utils::filesystem::entryKindName(links.kind_)}
                };
                if (links.hard_link_count_)
                    info["hardLinkCount"] = std::to_string(*links.hard_link_count_);
                if (links.target_)
                    info["target"] = *links.target_;
                result["linkInfo"] = std::move(info);
            }
            return result;
        }

        auto failure(std::error_code code) -> Status
        {
            if (code == std::errc::no_such_file_or_directory || code == std::errc::not_a_directory)
                return Status::not_found;
            if (code == std::errc::permission_denied || code == std::errc::operation_not_permitted)
                return Status::forbidden;
            if (code == std::errc::invalid_argument || code == std::errc::filename_too_long ||
                code == std::errc::illegal_byte_sequence)
                return Status::bad_request;
            if (code == std::errc::operation_not_supported)
                return Status::precondition_failed;
            return Status::internal_server_error;
        }

        struct Listing
        {
                std::optional<files::FileListing> cursor_;
                std::string pending_;
                std::uint64_t count_{};

                auto next(std::stop_token stop) -> std::string
                {
                    std::string block;
                    for (std::size_t i = 0; i != files::max_files; ++i)
                    {
                        if (pending_.empty())
                        {
                            auto file = cursor_->next(stop);
                            if (!file)
                                break;
                            pending_ = fileJson(*file);
                            pending_ += '\n';
                            if (pending_.size() > files::max_bytes)
                                throw std::length_error("File entry exceeds the response limit");
                        }
                        if (pending_.size() > files::max_bytes - block.size())
                            break;
                        block += pending_;
                        pending_.clear();
                        ++count_;
                    }
                    if (stop.stop_requested())
                        throw work::WorkException(work::WorkError::cancelled);
                    return block;
                }

                auto done() const -> bool { return pending_.empty() && cursor_->done(); }
        };
    } // namespace

    auto fileJson(const files::FileInfo& file) -> std::string
    {
        return json::serialize(fields(file));
    }

    auto fileJson(const files::FileDetails& details) -> std::string
    {
        auto object = fields(details.file_);
        object["isRegularFile"] = details.is_regular_file_;
        if (details.same_file_)
            object["sameFile"] = *details.same_file_;
        return json::serialize(object);
    }

    namespace
    {
        auto searchBlock(const files::SearchBatch& batch) -> std::string
        {
            std::string block;
            for (const auto& file : batch.files_)
            {
                block += json::serialize(json::object{
                    {"type",       "file"},
                    {"file", fields(file)}
                });
                block += '\n';
            }
            if (batch.notify_)
            {
                const auto& p = batch.progress_;
                json::object note{
                    {   "type", p.end_ ? "end" : "progress"},
                    {"scanned",  std::to_string(p.scanned_)},
                    {"matched",  std::to_string(p.matched_)},
                    {"skipped",  std::to_string(p.skipped_)}
                };
                if (p.end_)
                {
                    note["reason"] = files::searchReason(*p.end_);
                    note["truncated"] = *p.end_ != files::SearchEnd::completed;
                }
                block += json::serialize(note);
                block += '\n';
            }
            if (block.size() > files::max_bytes)
                throw std::length_error("Search batch too large");
            return block;
        }
    } // namespace

    auto searchFiles(files::SearchOptions options, core::http::Connection& connection,
                     core::http::Config& config) -> cobalt::task<void>
    {
        files::SearchPermit permit(*config.searches_, connection.user_id_);
        auto& workers = config.workers();
        const auto stop = workers.stopToken();
        std::optional<files::FileSearch> cursor;
        bool ended = false;
        auto read = [&]
        {
            if (!cursor)
                cursor.emplace(std::move(options));
            auto batch = cursor->next(stop);
            ended = batch.progress_.end_.has_value();
            return searchBlock(batch);
        };
        std::string first;
        auto status = Status::ok;
        try
        {
            first = co_await work::run(workers, work::WorkKind::file, read, stop);
        }
        catch (const std::invalid_argument&)
        {
            status = Status::bad_request;
        }
        catch (const std::length_error&)
        {
            status = Status::payload_too_large;
        }
        catch (const std::system_error& error)
        {
            status = failure(error.code());
        }
        if (status != Status::ok)
            co_return co_await connection.errorReply(status, "File search failed", config);
        auto next = [&]() -> cobalt::task<std::optional<std::string>>
        {
            if (!first.empty())
                co_return std::exchange(first, std::string{});
            while (!ended)
            {
                auto block = co_await work::run(workers, work::WorkKind::file, read, stop);
                if (!block.empty())
                    co_return block;
            }
            co_return std::nullopt;
        };
        co_await connection.streamReply(status, core::http::fromChunks<std::string>(next),
                                        std::nullopt, "application/x-ndjson", config);
    }

    auto queryFiles(std::string_view path, core::http::Connection& connection,
                    core::http::Config& config, std::counting_semaphore<32>* listings,
                    const files::QueryOptions& options) -> cobalt::task<void>
    {
        if (listings && !listings->try_acquire())
            throw work::WorkException(work::WorkError::busy);
        boost::scope::scope_exit release(
            [&]
            {
                if (listings)
                    listings->release();
            });
        auto& workers = config.workers();
        const auto stop = workers.stopToken();
        Listing listing;
        // Open and read before sending 200. Errors after this point abort the response.
        auto prepare = [&]
        {
            if (!listings)
                return fileJson(files::getFileInfo(path, options));
            listing.cursor_.emplace(path, options.inspect_links_);
            return listing.next(stop);
        };
        std::string first;
        auto status = Status::ok;
        try
        {
            first = co_await work::run(workers, work::WorkKind::file, prepare, stop);
        }
        catch (const std::invalid_argument&)
        {
            status = Status::bad_request;
        }
        catch (const std::length_error&)
        {
            status = Status::payload_too_large;
        }
        catch (const std::system_error& error)
        {
            status = failure(error.code());
        }
        if (status != Status::ok)
            co_return co_await connection.errorReply(status, "File query failed", config);
        if (!listings)
            co_return co_await connection.staticBodyReply(status, first, first.size(),
                                                          "application/json", config);

        bool ended = false;
        auto next = [&]() -> cobalt::task<std::optional<std::string>>
        {
            if (ended)
                co_return std::nullopt;
            if (stop.stop_requested())
                throw work::WorkException(work::WorkError::cancelled);
            if (!first.empty())
                co_return std::exchange(first, std::string{});
            if (!listing.done())
            {
                auto read = [&] { return listing.next(stop); };
                auto batch = co_await work::run(workers, work::WorkKind::file, read, stop);
                if (!batch.empty())
                    co_return batch;
            }
            ended = true;
            co_return json::serialize(json::object{
                {  "end",                           true},
                {"count", std::to_string(listing.count_)}
            }) +
                "\n";
        };
        co_await connection.streamReply(status, core::http::fromChunks<std::string>(next),
                                        std::nullopt, "application/x-ndjson", config);
    }
} // namespace netdisk::service::http
