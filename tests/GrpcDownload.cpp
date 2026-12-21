#include "GrpcDownload.hpp"

#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

#include <boost/json.hpp>

#include <grpcpp/grpcpp.h>

namespace download_tests
{
    namespace
    {
        namespace v1 = netdisk::transfer::v1;
        namespace fs = std::filesystem;
        namespace work = netdisk::core::work;
        using namespace std::chrono_literals;
        using Stub = v1::Transfer::Stub;
        using Request = v1::DownloadFileRequest;
        using enum grpc::StatusCode;
        constexpr auto timeout = 20s;

        void require(bool ok, const char* message)
        {
            if (!ok)
                throw std::runtime_error(message);
        }

        auto requestFor(const fs::path& path) -> Request
        {
            const auto name = fs::absolute(path).generic_u8string();
            Request request;
            request.set_path(std::string(name.begin(), name.end()));
            return request;
        }

        struct Stream
        {
                grpc::ClientContext context_;
                std::unique_ptr<grpc::ClientReader<v1::DownloadFileResponse>> reader_;
                v1::DownloadFileResponse message_;
                v1::DownloadHeader header_;
                std::uint64_t received_{};

                Stream(Stub& stub, const Request& request,
                       const std::string& header = "Bearer test", bool duplicate = false,
                       std::chrono::milliseconds duration = timeout)
                {
                    if (!header.empty())
                        context_.AddMetadata("authorization", header);
                    if (duplicate)
                        context_.AddMetadata("authorization", header);
                    context_.set_deadline(std::chrono::system_clock::now() + duration);
                    reader_ = stub.DownloadFile(&context_, request);
                }

                void finish(grpc::StatusCode expected)
                {
                    const auto status = reader_->Finish();
                    if (status.error_code() != expected)
                        throw std::runtime_error("Download status " +
                                                 std::to_string(status.error_code()) +
                                                 ", expected " + std::to_string(expected));
                    if (status.ok())
                        require(received_ == header_.length(), "Incomplete download");
                }

                void reject(grpc::StatusCode expected)
                {
                    require(!reader_->Read(&message_), "Unexpected data before rejection");
                    finish(expected);
                }

                void begin()
                {
                    require(reader_->Read(&message_) && message_.has_header(),
                            "Missing download header");
                    header_ = message_.header();
                    require(!header_.version().empty() && header_.offset() <= header_.file_size() &&
                                header_.length() <= header_.file_size() - header_.offset(),
                            "Bad download header");
                }

                auto next() -> bool
                {
                    if (!reader_->Read(&message_))
                        return false;
                    const auto& chunk = message_.chunk();
                    require(message_.has_chunk() &&
                                chunk.offset() == header_.offset() + received_ &&
                                !chunk.data().empty() && chunk.data().size() <= 256U * 1024U &&
                                chunk.data().size() <= header_.length() - received_,
                            "Invalid download chunk");
                    received_ += chunk.data().size();
                    return true;
                }

                void cancel()
                {
                    context_.TryCancel();
                    while (next())
                    {
                    }
                    finish(CANCELLED);
                }
        };

        void waitIdle(work::WorkManager& workers)
        {
            const auto deadline = std::chrono::steady_clock::now() + 4s;
            for (;;)
            {
                const auto stats = workers.statistics();
                if (!stats.transfers_ && !stats.outstanding())
                    return;
                require(std::chrono::steady_clock::now() < deadline,
                        "Download resources not reclaimed");
                std::this_thread::sleep_for(2ms);
            }
        }

        struct Archive
        {
                grpc::ClientContext context_;
                std::unique_ptr<grpc::ClientReader<v1::DownloadArchiveResponse>> reader_;
                v1::DownloadArchiveResponse message_;
                Archive(Stub& stub, const v1::DownloadArchiveRequest& request,
                        const std::string& token = "Bearer test")
                {
                    if (!token.empty())
                        context_.AddMetadata("authorization", token);
                    context_.set_deadline(std::chrono::system_clock::now() + timeout);
                    reader_ = stub.DownloadArchive(&context_, request);
                }
                void start()
                {
                    require(reader_->Read(&message_) && message_.has_header() &&
                                message_.header().method() == "tar",
                            "Missing tar archive header");
                    require(reader_->Read(&message_) && message_.has_chunk() &&
                                message_.chunk().offset() == 0 &&
                                !message_.chunk().data().empty() &&
                                message_.chunk().data().size() <= 256 * 1024,
                            "Invalid first archive block");
                }
                void reject(grpc::StatusCode expected)
                {
                    require(!reader_->Read(&message_) && reader_->Finish().error_code() == expected,
                            "Unexpected archive rejection");
                }
                void interrupted()
                {
                    while (reader_->Read(&message_))
                    {
                    }
                    const auto status = reader_->Finish();
                    require(status.error_code() == CANCELLED || status.error_code() == UNAVAILABLE,
                            "Expected interrupted archive");
                }
        };

        auto tarRequest() -> v1::DownloadArchiveRequest
        {
            v1::DownloadArchiveRequest r;
            r.set_method("tar");
            r.add_paths(requestFor("download.bin").path());
            return r;
        }

        void checkArchives(Stub& stub, work::WorkManager& workers)
        {
            auto r = tarRequest();
            Archive(stub, r, "").reject(UNAUTHENTICATED);
            Archive(stub, r, "Bearer unknown-role").reject(PERMISSION_DENIED);
            r.add_paths(requestFor("absent").path());
            Archive(stub, r).reject(NOT_FOUND);
            r.clear_paths();
            Archive(stub, r).reject(INVALID_ARGUMENT);
            r.add_paths("relative");
            Archive(stub, r).reject(INVALID_ARGUMENT);
            r = tarRequest();
            r.set_level(1000);
            Archive(stub, r).reject(INVALID_ARGUMENT);
            r = tarRequest();
            r.add_paths(requestFor("files/download.bin").path());
            std::ofstream("files/download.bin") << "conflict";
            Archive(stub, r).reject(ALREADY_EXISTS);
            fs::remove("files/download.bin");
            r = tarRequest();
            std::deque<Archive> active;
            for (int i = 0; i < 4; ++i)
                active.emplace_back(stub, r).start();
            for (int i = 0; i < 8; ++i)
                active.emplace_back(stub, r);
            const auto deadline = std::chrono::steady_clock::now() + 4s;
            for (;;)
            {
                const auto stats = workers.statistics().archive_;
                if (stats.running_ == 4 && stats.queued_ + stats.waiting_ == 8)
                    break;
                require(std::chrono::steady_clock::now() < deadline,
                        "Archive pool did not saturate");
                std::this_thread::sleep_for(5ms);
            }
            Archive(stub, r).reject(RESOURCE_EXHAUSTED);
            for (auto& a : active)
                a.context_.TryCancel();
            for (auto& a : active)
                a.interrupted();
            waitIdle(workers);
            Archive retry(stub, r);
            retry.start();
            std::uint64_t offset = retry.message_.chunk().data().size();
            while (retry.reader_->Read(&retry.message_))
            {
                const auto& chunk = retry.message_.chunk();
                require(chunk.offset() == offset && !chunk.data().empty() &&
                            chunk.data().size() <= 256 * 1024,
                        "Discontinuous archive");
                offset += chunk.data().size();
            }
            require(retry.reader_->Finish().ok() && offset > fs::file_size("download.bin"),
                    "Archive retry failed");
            waitIdle(workers);
            std::cout << "PASS archive permissions, strict selection, 4 active + 8 waiting, "
                         "cancellation and retry\n";
        }

        void checkRanges(Stub& stub)
        {
            auto empty = requestFor("files/zero");
            Stream zero(stub, empty);
            zero.begin();
            require(!zero.header_.file_size() && !zero.next(), "Nonempty zero-length response");
            zero.finish(OK);
            empty.mutable_range()->set_first(0);
            Stream(stub, empty).reject(OUT_OF_RANGE);
            empty.set_suffix_length(1);
            Stream(stub, empty).reject(OUT_OF_RANGE);

            auto request = requestFor("download.bin");
            request.mutable_range()->set_first(std::numeric_limits<std::uint64_t>::max());
            Stream(stub, request).reject(OUT_OF_RANGE);
            request.mutable_range()->set_last(0);
            Stream(stub, request).reject(INVALID_ARGUMENT);
            request.set_suffix_length(0);
            Stream(stub, request).reject(INVALID_ARGUMENT);
            request.clear_selection();
            request.set_if_version("");
            Stream(stub, request).reject(FAILED_PRECONDITION);
            Stream(stub, requestFor("absent")).reject(NOT_FOUND);
            Stream(stub, requestFor("files")).reject(FAILED_PRECONDITION);
            request.Clear();
            for (const auto* path : {"", "relative", "root"})
            {
                request.set_path(path);
                Stream(stub, request).reject(INVALID_ARGUMENT);
            }
            request.set_path(requestFor("download.bin").path() + '\0' + "bad");
            Stream(stub, request).reject(INVALID_ARGUMENT);
        }

        void checkLimits(Stub& stub, work::WorkManager& workers)
        {
            const auto request = requestFor("download.bin");
            std::deque<Stream> streams;
            for (int i = 0; i < 32; ++i)
                streams.emplace_back(stub, request).begin();
            const auto stats = workers.statistics();
            require(stats.transfers_ == 32 && !stats.outstanding(),
                    "Slow download retained a worker");
            require(workers.trySetMode(work::WorkMode::dedicated) == work::ModeChangeResult::busy,
                    "Work mode changed during downloads");
            Stream(stub, request).reject(RESOURCE_EXHAUSTED);
            for (auto& stream : streams)
                stream.cancel();
            waitIdle(workers);
        }

        auto resume(Stub& stub, const std::string& header, work::WorkManager* workers)
            -> std::string
        {
            auto request = requestFor("download.bin");
            Stream first(stub, request, header);
            first.begin();
            require(first.next(), "Expected first chunk");
            std::string data = first.message_.chunk().data();
            first.cancel();
            if (workers)
                waitIdle(*workers);

            // Only the first chunk was retained. Discard any messages buffered before cancellation.
            request.mutable_range()->set_first(data.size());
            request.set_if_version(first.header_.version());
            Stream retry(stub, request, header);
            retry.begin();
            require(retry.header_.offset() == data.size() &&
                        retry.header_.version() == request.if_version() &&
                        retry.header_.file_size() == first.header_.file_size(),
                    "Incorrect resume boundary");
            while (retry.next())
                data.append(retry.message_.chunk().data());
            retry.finish(OK);
            std::ifstream input("download.bin", std::ios::binary);
            const std::string reference{std::istreambuf_iterator<char>(input),
                                        std::istreambuf_iterator<char>()};
            require(data == reference, "Resumed bytes differ from source");
            return data;
        }

        void checkChanges(Stub& stub, work::WorkManager& workers)
        {
            const auto request = requestFor("changing.bin");
            const auto size = fs::file_size("download.bin");
            for (const bool truncate : {false, true})
            {
                fs::copy_file("download.bin", "changing.bin", fs::copy_options::overwrite_existing);
                Stream stream(stub, request);
                stream.begin();
                require(stream.next(), "Missing data before file change");
                fs::resize_file("changing.bin", truncate ? 0 : size + 1);
                while (stream.next())
                {
                }
                stream.finish(truncate ? DATA_LOSS : ABORTED);
                waitIdle(workers);

                auto retry = request;
                retry.set_if_version(stream.header_.version());
                retry.mutable_range()->set_first(1);
                Stream(stub, retry).reject(FAILED_PRECONDITION);
            }

            // A same-size replacement can have an identical modification time.
            fs::copy_file("download.bin", "changing.bin", fs::copy_options::overwrite_existing);
            Stream old(stub, request);
            old.begin();
            old.cancel();
            waitIdle(workers);
            fs::rename("changing.bin", "previous.bin");
            fs::copy_file("previous.bin", "changing.bin");
            fs::last_write_time("changing.bin", fs::last_write_time("previous.bin"));
            auto fresh = request;
            fresh.set_if_version(old.header_.version());
            Stream(stub, fresh).reject(FAILED_PRECONDITION);
        }
    } // namespace

    void reject(Stub& stub, const std::string& header, grpc::StatusCode expected)
    {
        const auto duration = expected == DEADLINE_EXCEEDED ? 250ms : timeout;
        Stream(stub, requestFor("download.bin"), header, false, duration).reject(expected);
    }

    void exercise(Stub& stub, work::WorkManager& workers)
    {
        const auto before = workers.statistics().general_.submitted_;
        reject(stub, "", UNAUTHENTICATED);
        reject(stub, "Bearer unknown-role", PERMISSION_DENIED);
        Stream(stub, requestFor("download.bin"), "Bearer test", true).reject(UNAUTHENTICATED);
        require(workers.statistics().general_.submitted_ == before,
                "File accessed before authorization");
        checkArchives(stub, workers);
        checkRanges(stub);
        checkLimits(stub, workers);
        resume(stub, "Bearer test", &workers);
        checkChanges(stub, workers);
        waitIdle(workers);
        std::cout << "PASS download limits, ranges, cancellation, resume, truncation, growth and "
                     "replacement\n";
    }

    void compare(Stub& stub, const std::string& header)
    {
        std::ifstream input("downloads.json", std::ios::binary);
        const std::string data{std::istreambuf_iterator<char>(input),
                               std::istreambuf_iterator<char>()};
        const auto cases = boost::json::parse(data);
        int index{};
        for (const auto& value : cases.as_array())
        {
            const auto& item = value.as_object();
            Request request;
            request.set_path(std::string(item.at("path").as_string()));
            request.set_if_version(std::string(item.at("version").as_string()));
            if (item.contains("first"))
                request.mutable_range()->set_first(item.at("first").to_number<std::uint64_t>());
            if (item.contains("last"))
                request.mutable_range()->set_last(item.at("last").to_number<std::uint64_t>());
            if (item.contains("suffix"))
                request.set_suffix_length(item.at("suffix").to_number<std::uint64_t>());
            Stream stream(stub, request, header);
            stream.begin();
            require(stream.header_.file_size() == item.at("size").to_number<std::uint64_t>() &&
                        stream.header_.offset() == item.at("offset").to_number<std::uint64_t>() &&
                        stream.header_.length() == item.at("length").to_number<std::uint64_t>(),
                    "Incorrect download interval");
            std::ofstream output("grpc-" + std::to_string(index++) + ".bin", std::ios::binary);
            while (stream.next())
                output << stream.message_.chunk().data();
            stream.finish(OK);
            output.close();
            require(output.good(), "Could not save test download");
        }
        std::ofstream output("resumed.bin", std::ios::binary);
        output << resume(stub, header, nullptr);
        output.close();
        require(output.good(), "Could not save resumed test download");
    }

    void stallArchive(Stub& stub, const std::string& header)
    {
        Archive archive(stub, tarRequest(), header);
        archive.start();
        std::cout << "reading" << std::endl;
        std::string command;
        require((std::cin >> command) && command == "resume", "Expected resume");
        archive.interrupted();
    }
    void stall(Stub& stub, const std::string& header)
    {
        Stream stream(stub, requestFor("download.bin"), header);
        stream.begin();
        require(stream.next(), "No download data before shutdown");
        std::cout << "reading" << std::endl;
        std::string command;
        require((std::cin >> command) && command == "resume", "Expected resume");
        while (stream.next())
        {
        }
        const auto status = stream.reader_->Finish();
        require(status.error_code() == CANCELLED || status.error_code() == UNAVAILABLE,
                "Shutdown did not interrupt slow download");
    }
} // namespace download_tests
