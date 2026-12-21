#include "GrpcUpload.hpp"

#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <future>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

#include <grpcpp/grpcpp.h>

namespace upload_tests
{
    namespace
    {
        namespace fs = std::filesystem;
        namespace v1 = netdisk::transfer::v1;
        namespace work = netdisk::core::work;
        using Stub = v1::Transfer::Stub;
        using Request = v1::UploadFileRequest;
        using namespace std::chrono_literals;
        using enum grpc::StatusCode;
        constexpr auto timeout = 20s;
        const fs::path directory = fs::absolute("incoming");

        void require(bool ok, const char* reason)
        {
            if (!ok)
                throw std::runtime_error(reason);
        }

        auto head(const std::string& name, std::uint64_t bytes, bool confirmed = false) -> Request
        {
            Request request;
            auto* header = request.mutable_header();
            const auto text = directory.generic_u8string();
            header->set_directory(std::string(text.begin(), text.end()));
            header->set_file_name(name);
            header->set_file_size(bytes);
            header->set_confirmed(confirmed);
            return request;
        }

        auto chunk(std::uint64_t offset, const std::string& data) -> Request
        {
            Request message;
            message.mutable_chunk()->set_offset(offset);
            message.mutable_chunk()->set_data(data);
            return message;
        }

        auto commit() -> Request
        {
            Request message;
            message.mutable_commit();
            return message;
        }

        struct Stream
        {
                grpc::ClientContext context_;
                v1::UploadFileResponse response_;
                std::unique_ptr<grpc::ClientWriter<Request>> writer_;

                explicit Stream(Stub& stub, const std::string& auth = "Bearer test",
                                std::chrono::milliseconds duration = timeout)
                {
                    if (!auth.empty())
                        context_.AddMetadata("authorization", auth);
                    context_.set_deadline(std::chrono::system_clock::now() + duration);
                    writer_ = stub.UploadFile(&context_, &response_);
                }

                void write(const Request& message)
                {
                    require(writer_->Write(message), "Upload stream closed unexpectedly");
                }

                auto finish() -> grpc::StatusCode
                {
                    writer_->WritesDone();
                    return writer_->Finish().error_code();
                }

                void expect(grpc::StatusCode expected, std::uint64_t bytes = 0)
                {
                    const auto code = finish();
                    if (code != expected)
                        throw std::runtime_error("Upload status " + std::to_string(code) +
                                                 ", expected " + std::to_string(expected));
                    require(response_.bytes_written() == bytes, "Incorrect upload receipt");
                }
        };

        auto read(const fs::path& file) -> std::string
        {
            std::ifstream input(file, std::ios::binary);
            require(input.good(), "Missing upload test file");
            return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
        }

        auto staged() -> std::size_t
        {
            std::size_t count{};
            if (fs::exists(directory))
                for (const auto& entry : fs::directory_iterator(directory))
                    if (entry.path().extension() == ".upload")
                        ++count;
            return count;
        }

        void waitFor(work::WorkManager& workers, std::size_t count)
        {
            const auto deadline = std::chrono::steady_clock::now() + 4s;
            for (;;)
            {
                const auto stats = workers.statistics();
                if (stats.transfers_ == count && !stats.outstanding() && staged() == count)
                    return;
                require(std::chrono::steady_clock::now() < deadline,
                        "Upload resources not settled");
                std::this_thread::sleep_for(2ms);
            }
        }

        void invalid(Stub& stub, std::initializer_list<Request> messages,
                     grpc::StatusCode expected = INVALID_ARGUMENT)
        {
            Stream stream(stub);
            for (const auto& message : messages)
                if (!stream.writer_->Write(message))
                    break;
            stream.expect(expected);
        }

        void checkMessages(Stub& stub)
        {
            invalid(stub, {});
            invalid(stub, {chunk(0, "x")});
            invalid(stub, {commit()});
            auto first = head("invalid", 1);
            invalid(stub, {first, first});
            invalid(stub, {first, Request{}});
            invalid(stub, {first, commit()});
            invalid(stub, {first, chunk(0, "")});
            invalid(stub, {first, chunk(1, "x")});
            invalid(stub, {first, chunk(0, "xx")});
            invalid(stub, {first, chunk(0, "x")});
            invalid(stub, {first, chunk(0, "x"), commit(), commit()});
            invalid(stub, {first, chunk(0, "x"), commit(), chunk(1, "z")});
            invalid(stub, {head("invalid", 2), chunk(0, "a"), chunk(0, "b")});
            invalid(stub, {head("invalid", 262145), chunk(0, std::string(262145, 'x'))},
                    RESOURCE_EXHAUSTED);
            first.mutable_header()->clear_file_size();
            invalid(stub, {first, commit()});
            invalid(stub, {head("invalid", std::numeric_limits<std::uint64_t>::max())});
            for (const auto* name : {"", ".", "..", "nested/name", "../escape"})
                invalid(stub, {head(name, 0), commit()});
#ifdef _WIN32
            for (const auto* name : {"CON.txt", "a:stream", "a.", "a ", "LPT1", "nested\\name"})
                invalid(stub, {head(name, 0), commit()});
#endif
            invalid(stub, {head(std::string("a\0b", 3), 0), commit()});
            first = head("invalid", 0);
            first.mutable_header()->set_directory("relative");
            invalid(stub, {first, commit()});
            first.mutable_header()->set_directory(std::string("a\0b", 3));
            invalid(stub, {first, commit()});
            require(fs::is_empty(directory), "Invalid stream changed directory");
            fs::create_directory(directory / "folder");
            invalid(stub, {head("folder", 0, true), commit()}, FAILED_PRECONDITION);
        }

        void checkPublication(Stub& stub, work::WorkManager& workers)
        {
            Stream zero(stub);
            zero.write(head("empty", 0));
            zero.write(commit());
            zero.expect(OK);
            require(fs::file_size(directory / "empty") == 0, "Missing empty file");

            Stream a(stub), b(stub);
            for (auto* stream : {&a, &b})
            {
                stream->write(head("race", 1));
                stream->write(chunk(0, stream == &a ? "a" : "b"));
                stream->write(commit());
            }
            waitFor(workers, 2);
            const auto target = directory / "race";
            require(!fs::exists(target), "File published before half-close");
            auto other = std::async(std::launch::async, [&] { return a.finish(); });
            const auto right = b.finish();
            const auto left = other.get();
            require((left == OK && right == ALREADY_EXISTS) ||
                        (right == OK && left == ALREADY_EXISTS),
                    "Concurrent upload collision");
            const auto winner = left == OK ? "a" : "b";
            require(read(target) == winner && a.response_.bytes_written() == (left == OK) &&
                        b.response_.bytes_written() == (right == OK),
                    "Wrong upload won race");
            invalid(stub, {head("race", 0), commit()}, ALREADY_EXISTS);
            invalid(stub, {head("race", 2, true), chunk(0, "x"), commit()});
            require(read(target) == winner, "Invalid overwrite changed target");

            for (bool committed : {false, true})
            {
                Stream cancelled(stub);
                cancelled.write(head("race", 1, true));
                cancelled.write(chunk(0, "z"));
                if (committed)
                    cancelled.write(commit());
                waitFor(workers, 1);
                cancelled.context_.TryCancel();
                cancelled.expect(CANCELLED);
                waitFor(workers, 0);
                require(read(target) == winner, "Cancelled upload replaced target");
            }
            Stream expired(stub, "Bearer test", 800ms);
            expired.write(head("race", 1, true));
            expired.write(chunk(0, "z"));
            expired.write(commit());
            waitFor(workers, 1);
            require(expired.writer_->Finish().error_code() == DEADLINE_EXCEEDED,
                    "Missing upload deadline");
            waitFor(workers, 0);
            require(read(target) == winner, "Expired upload replaced target");
            Stream retry(stub);
            retry.write(head("race", 3, true));
            retry.write(chunk(0, "xy"));
            retry.write(chunk(2, "z"));
            retry.write(commit());
            retry.expect(OK, 3);
            require(read(target) == "xyz", "Confirmed upload did not replace target");
        }

        void checkArchiveUploads(Stub& stub, work::WorkManager& workers)
        {
            using Message = v1::UploadArchiveRequest;
            struct Archive
            {
                    grpc::ClientContext context_;
                    v1::UploadArchiveResponse response_;
                    std::unique_ptr<grpc::ClientWriter<Message>> writer_;

                    Archive(Stub& stub, const std::string& auth)
                    {
                        if (!auth.empty())
                            context_.AddMetadata("authorization", auth);
                        context_.set_deadline(std::chrono::system_clock::now() + timeout);
                        writer_ = stub.UploadArchive(&context_, &response_);
                        Message request;
                        auto* header = request.mutable_header();
                        const auto text = directory.generic_u8string();
                        header->set_directory(std::string(text.begin(), text.end()));
                        header->set_method("tar");
                        writer_->Write(request);
                    }

                    void expect(grpc::StatusCode code)
                    {
                        writer_->WritesDone();
                        require(writer_->Finish().error_code() == code,
                                "Unexpected archive upload status");
                    }
            };
            Archive(stub, "").expect(UNAUTHENTICATED);
            Archive(stub, "Bearer unknown-role").expect(PERMISSION_DENIED);
            std::deque<Archive> pending;
            for (int i = 0; i < 12; ++i)
                pending.emplace_back(stub, "Bearer test");
            const auto deadline = std::chrono::steady_clock::now() + 5s;
            for (;;)
            {
                const auto stats = workers.statistics().archive_;
                if (stats.running_ == 4 && stats.queued_ + stats.waiting_ == 8)
                    break;
                require(std::chrono::steady_clock::now() < deadline,
                        "Archive readers did not saturate");
                std::this_thread::sleep_for(5ms);
            }
            Archive(stub, "Bearer test").expect(RESOURCE_EXHAUSTED);
            for (auto& reader : pending)
                reader.context_.TryCancel();
            for (auto& reader : pending)
                reader.expect(CANCELLED);
            waitFor(workers, 0);
            Archive(stub, "Bearer test").expect(INVALID_ARGUMENT);
            waitFor(workers, 0);
            std::cout << "PASS archive upload roles, 4 active + 8 waiting, cancellation, cleanup "
                         "and retry\n";
        }

        void checkLimits(Stub& stub, work::WorkManager& workers)
        {
            std::deque<Stream> streams;
            for (std::size_t i = 0; i < 32; ++i)
            {
                streams.emplace_back(stub).write(head("pending", 1));
                waitFor(workers, i + 1);
            }
            require(workers.trySetMode(work::WorkMode::dedicated) == work::ModeChangeResult::busy,
                    "Mode changed during upload");
            reject(stub, "Bearer test", RESOURCE_EXHAUSTED);
            for (auto& stream : streams)
            {
                stream.context_.TryCancel();
                stream.expect(CANCELLED);
            }
            waitFor(workers, 0);
            require(!fs::exists(directory / "pending"), "Partial upload published");
            Stream retry(stub);
            retry.write(head("pending", 1));
            retry.write(chunk(0, "a"));
            retry.write(commit());
            retry.expect(OK, 1);
        }
    } // namespace

    void reject(Stub& stub, const std::string& header, grpc::StatusCode expected)
    {
        Stream stream(stub, header, expected == DEADLINE_EXCEEDED ? 250ms : timeout);
        if (stream.writer_->Write(head("rejected", 0)))
            stream.writer_->Write(commit());
        stream.expect(expected);
    }

    void exercise(Stub& stub, work::WorkManager& workers)
    {
        const auto before = workers.statistics().general_.submitted_;
        reject(stub, "", UNAUTHENTICATED);
        reject(stub, "Bearer unknown-role", PERMISSION_DENIED);
        require(workers.statistics().general_.submitted_ == before && !fs::exists(directory),
                "Upload touched disk before authorization");
        checkMessages(stub);
        checkPublication(stub, workers);
        checkLimits(stub, workers);
        checkArchiveUploads(stub, workers);
        waitFor(workers, 0);
        std::cout << "PASS upload messages, half-close, publication, concurrent conflict, "
                     "cancellation, deadline, retry and 32 slow streams\n";
    }

    void sendFile(Stub& stub, const std::string& header)
    {
        const auto body = read("download.bin");
        const auto name = std::u8string(u8"上传 +%20.bin");
        Stream stream(stub, header);
        stream.write(head(std::string(name.begin(), name.end()), body.size()));
        constexpr std::size_t block = 256U * 1024U;
        for (std::size_t offset = 0; offset < body.size(); offset += block)
            stream.write(chunk(offset, body.substr(offset, block)));
        stream.write(commit());
        stream.expect(OK, body.size());
    }

    void stall(Stub& stub, const std::string& header)
    {
        Stream stream(stub, header);
        stream.write(head("interrupted", 3, true));
        stream.write(chunk(0, "new"));
        stream.write(commit());
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (!staged())
        {
            require(std::chrono::steady_clock::now() < deadline, "No staged upload");
            std::this_thread::sleep_for(2ms);
        }
        std::cout << "writing" << std::endl;
        std::string command;
        require((std::cin >> command) && command == "resume", "Expected resume");
        const auto code = stream.finish();
        require(code == CANCELLED || code == UNAVAILABLE, "Shutdown did not stop upload");
    }
} // namespace upload_tests
