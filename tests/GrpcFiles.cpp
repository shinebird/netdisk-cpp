#include "GrpcFiles.hpp"
#include "GrpcDownload.hpp"
#include "GrpcUpload.hpp"

#include <chrono>
#include <deque>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <thread>

#include <boost/asio/post.hpp>
#include <boost/cobalt/spawn.hpp>
#include <boost/json.hpp>

#include <grpcpp/grpcpp.h>

namespace file_tests
{
    namespace
    {
        namespace v1 = netdisk::transfer::v1;
        namespace work = netdisk::core::work;
        namespace fs = std::filesystem;
        using namespace std::chrono_literals;
        using Stub = v1::Transfer::Stub;
        using enum grpc::StatusCode;
        constexpr auto timeout = 10s;

        void require(bool ok, const char* reason)
        {
            if (!ok)
                throw std::runtime_error(reason);
        }

        void check(const grpc::Status& status, grpc::StatusCode expected)
        {
            if (status.error_code() != expected)
                throw std::runtime_error("File RPC returned " +
                                         std::to_string(status.error_code()) + ", expected " +
                                         std::to_string(expected));
        }

        auto utf8(const fs::path& path) -> std::string
        {
            const auto text = path.generic_u8string();
            return {text.begin(), text.end()};
        }

        auto deepPath() -> std::string
        {
            std::ifstream input("deep.txt", std::ios::binary);
            require(input.good(), "Missing test fixture");
            return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
        }

        void setup(grpc::ClientContext& context, const std::string& header, bool duplicate,
                   std::chrono::milliseconds duration)
        {
            context.set_deadline(std::chrono::system_clock::now() + duration);
            if (!header.empty())
                context.AddMetadata("authorization", header);
            if (duplicate)
                context.AddMetadata("authorization", header);
        }

        auto info(Stub& stub, const std::string& header, const std::string& path,
                  grpc::StatusCode expected = OK, bool duplicate = false,
                  std::chrono::milliseconds duration = timeout) -> v1::GetFileInfoResponse
        {
            grpc::ClientContext context;
            setup(context, header, duplicate, duration);
            v1::GetFileInfoRequest request;
            request.set_path(path);
            v1::GetFileInfoResponse reply;
            check(stub.GetFileInfo(&context, request, &reply), expected);
            require(reply.has_file() == (expected == OK), "Unexpected GetFileInfo payload");
            return reply;
        }

        struct Stream
        {
                grpc::ClientContext context_;
                std::unique_ptr<grpc::ClientReader<v1::ListFilesResponse>> reader_;
                v1::ListFilesResponse batch_;

                Stream(Stub& stub, const std::string& header, const std::string& path,
                       bool duplicate = false)
                {
                    setup(context_, header, duplicate, timeout);
                    v1::ListFilesRequest request;
                    request.set_path(path);
                    reader_ = stub.ListFiles(&context_, request);
                }

                auto read() -> bool
                {
                    if (!reader_->Read(&batch_))
                        return false;
                    require(batch_.files_size() > 0 && batch_.files_size() <= 128 &&
                                batch_.ByteSizeLong() <= 256U * 1024U,
                            "Invalid batch bounds");
                    return true;
                }

                void cancel()
                {
                    context_.TryCancel();
                    while (read())
                    {
                    }
                    check(reader_->Finish(), CANCELLED);
                }
        };

        void waitFor(work::WorkManager& workers, unsigned count)
        {
            const auto end = std::chrono::steady_clock::now() + 3s;
            // Removing a cancelled waiter precedes resuming its RPC and releasing the transfer.
            for (;;)
            {
                const auto stats = workers.statistics();
                if (stats.outstanding() == count && !stats.transfers_)
                    return;
                if (std::chrono::steady_clock::now() >= end)
                    throw std::runtime_error("Unexpected worker occupancy " +
                                             std::to_string(stats.outstanding()) + ", transfers " +
                                             std::to_string(stats.transfers_));
                std::this_thread::sleep_for(2ms);
            }
        }

        void overload(Stub& stub, work::WorkManager& workers, boost::asio::any_io_executor executor,
                      const std::string& path)
        {
            // Hold the only compact-mode permit. Two admission slots plus eight waiters.
            std::promise<void> ready;
            std::optional<work::WorkPermit> held;
            auto reserve = [&]() -> boost::cobalt::task<void>
            { held.emplace(co_await workers.acquire(work::WorkKind::file)); };
            boost::asio::post(executor,
                              [&]
                              {
                                  boost::cobalt::spawn(executor, reserve(),
                                                       [&](std::exception_ptr error)
                                                       {
                                                           if (error)
                                                               ready.set_exception(error);
                                                           else
                                                               ready.set_value();
                                                       });
                              });
            ready.get_future().get();
            const auto before = workers.statistics().general_.cancelled_;
            info(stub, "Bearer test", path, DEADLINE_EXCEEDED, false, 200ms);
            waitFor(workers, 1);
            require(workers.statistics().general_.cancelled_ > before,
                    "Deadline did not remove waiter");
            const auto previous = workers.statistics().general_;
            download_tests::reject(stub, "Bearer test", DEADLINE_EXCEEDED);
            waitFor(workers, 1);
            const auto current = workers.statistics().general_;
            require(current.submitted_ == previous.submitted_ + 1, "Download was not queued");
            require(current.cancelled_ == previous.cancelled_ + 1, "Download waiter not cancelled");
            upload_tests::reject(stub, "Bearer test", DEADLINE_EXCEEDED);
            waitFor(workers, 1);
            const auto after_upload = workers.statistics().general_;
            require(after_upload.submitted_ == current.submitted_ + 1, "Upload was not queued");
            require(after_upload.cancelled_ == current.cancelled_ + 1,
                    "Upload waiter not cancelled");
            std::deque<Stream> blocked;
            for (int i = 0; i < 9; ++i)
                blocked.emplace_back(stub, "Bearer test", path);
            waitFor(workers, 10);
            reject(stub, "Bearer test", RESOURCE_EXHAUSTED, path);
            download_tests::reject(stub, "Bearer test", RESOURCE_EXHAUSTED);
            upload_tests::reject(stub, "Bearer test", RESOURCE_EXHAUSTED);
            for (auto& stream : blocked)
                stream.cancel();
            waitFor(workers, 1);
            held.reset();
            waitFor(workers, 0);
            info(stub, "Bearer test", path);
        }

        void checkCursorLimit(Stub& stub, work::WorkManager& workers)
        {
            const auto deep = deepPath();
            std::deque<Stream> readers;
            for (int i = 0; i < 32; ++i)
            {
                auto& reader = readers.emplace_back(stub, "Bearer test", deep);
                require(reader.read(), "Could not reserve a listing cursor");
            }
            waitFor(workers, 0);
            Stream excess(stub, "Bearer test", deep);
            require(!excess.read(), "Exceeded listing cursor limit");
            check(excess.reader_->Finish(), RESOURCE_EXHAUSTED);
            info(stub, "Bearer test", deep);
            for (auto& reader : readers)
                reader.cancel();
            waitFor(workers, 0);
        }

        void checkDeep(Stub& stub, work::WorkManager& workers)
        {
            const auto deep = deepPath();
            const auto initial = workers.statistics().general_.dispatched_;
            Stream listing(stub, "Bearer test", deep);
            if (!listing.read())
            {
                check(listing.reader_->Finish(), OK);
                throw std::runtime_error("No long path entries");
            }
            const auto first = listing.batch_.files_size();
            require(first < 128 && listing.batch_.ByteSizeLong() > 250U * 1024U,
                    "Expected byte-limited first batch");
            std::this_thread::sleep_for(100ms);
            waitFor(workers, 0);
            require(workers.statistics().general_.dispatched_ - initial < 10,
                    "Slow reader did not apply backpressure");
            info(stub, "Bearer test", deep);
            std::set<std::string> names;
            do
            {
                for (const auto& item : listing.batch_.files())
                    require(names.insert(item.file_name()).second,
                            "Duplicate file after batch rollover");
            }
            while (listing.read());
            check(listing.reader_->Finish(), OK);
            require(names.size() == 1200, "Missing file after batch rollover");
            Stream cancelled(stub, "Bearer test", deep);
            require(cancelled.read(), "Missing batch before cancellation");
            cancelled.cancel();
            waitFor(workers, 0);
        }
    } // namespace

    void reject(Stub& stub, const std::string& header, grpc::StatusCode expected,
                const std::string& path, bool duplicate)
    {
        info(stub, header, path, expected, duplicate);
        Stream stream(stub, header, path, duplicate);
        require(!stream.read(), "Unexpected file data on failure");
        check(stream.reader_->Finish(), expected);
    }

    void exercise(Stub& stub, work::WorkManager& workers, boost::asio::any_io_executor executor)
    {
        const auto path = utf8(fs::absolute("files"));
        const std::string header = "Bearer test";
        const auto before = workers.statistics().general_.submitted_;
        reject(stub, "", UNAUTHENTICATED);
        reject(stub, header, UNAUTHENTICATED, path, true);
        reject(stub, "Bearer unknown-role", PERMISSION_DENIED);
        require(workers.statistics().general_.submitted_ == before,
                "Worker used before authorization");
        reject(stub, header, INVALID_ARGUMENT, "");
        reject(stub, header, INVALID_ARGUMENT, "relative/file");
        reject(stub, header, INVALID_ARGUMENT, path + '\0' + "tail");
        reject(stub, header, NOT_FOUND, path + "/missing");
        info(stub, header, "root", INVALID_ARGUMENT);

        Stream roots(stub, header, "root");
        require(roots.read(), "Empty root listing");
        while (roots.read())
        {
        }
        check(roots.reader_->Finish(), OK);
#ifdef _WIN32
        const auto drive = utf8(fs::current_path().root_name());
        require(info(stub, header, drive).file().is_directory(), "Drive root is not a directory");
#endif
        Stream empty(stub, header, path + "/empty");
        require(!empty.read(), "Empty directory returned data");
        check(empty.reader_->Finish(), OK);
        Stream single(stub, header, path + "/zero");
        require(single.read() && single.batch_.files_size() == 1 &&
                    single.batch_.files(0).has_file_size() &&
                    single.batch_.files(0).file_size() == 0,
                "Zero-byte file");
        require(!single.read(), "Duplicate single file");
        check(single.reader_->Finish(), OK);
        checkCursorLimit(stub, workers);
        checkDeep(stub, workers);
        overload(stub, workers, executor, path);
        waitFor(workers, 0);
    }

    void compare(Stub& stub, const std::string& header)
    {
        std::ifstream input("files.json", std::ios::binary);
        const std::string data{std::istreambuf_iterator<char>(input),
                               std::istreambuf_iterator<char>()};
        auto expected = boost::json::parse(data);
        auto& entries = expected.as_object();
        Stream stream(stub, header, utf8(fs::absolute("files")));
        int batches{};
        while (stream.read())
        {
            ++batches;
            for (const auto& item : stream.batch_.files())
            {
                const auto& path = item.absolute_path();
                const auto& http = entries.at(path).as_object();
                require(http.at("fileName").as_string() == item.file_name() &&
                            http.at("isDirectory").as_bool() == item.is_directory() &&
                            http.at("lastModified").to_number<std::int64_t>() ==
                                item.last_modified_ms() &&
                            http.at("fileSizeAvailable").as_bool() == item.has_file_size() &&
                            http.at("fileSize").to_number<std::uint64_t>() == item.file_size(),
                        "HTTPS and gRPC file metadata differ");
                if (http.contains("regular"))
                {
                    const auto result = info(stub, header, path);
                    require(result.file().SerializeAsString() == item.SerializeAsString() &&
                                result.is_regular_file() == http.at("regular").as_bool(),
                            "File details differ from listing or checkFileExists");
                }
                entries.erase(path);
            }
        }
        check(stream.reader_->Finish(), OK);
        require(entries.empty() && batches == 3, "Incomplete listing or unexpected batch count");
    }

    void stall(Stub& stub, const std::string& header)
    {
        Stream stream(stub, header, deepPath());
        require(stream.read(), "No data before shutdown");
        std::cout << "reading" << std::endl;
        std::string command;
        require((std::cin >> command) && command == "resume", "Expected resume");
        while (stream.read())
        {
        }
        const auto status = stream.reader_->Finish();
        require(status.error_code() == CANCELLED || status.error_code() == UNAVAILABLE,
                "Server shutdown did not interrupt active stream");
    }
} // namespace file_tests
