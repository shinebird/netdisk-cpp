#include "GrpcDownload.hpp"
#include "GrpcFiles.hpp"
#include "GrpcUpload.hpp"
#include "netdisk-cpp/controller/grpc/Controller.hpp"
#include "netdisk-cpp/utils/compression/CompressUtil.hpp"

#include <chrono>
#include <exception>
#include <fstream>
#include <future>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <thread>

#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/cobalt.hpp>

#include <grpc/impl/channel_arg_names.h>
#include <grpcpp/grpcpp.h>

namespace
{
    namespace transfer = netdisk::transfer::v1;
    using namespace std::chrono_literals;
    constexpr auto timeout = 5s;

    auto readPem(const char* path) -> std::string
    {
        std::ifstream input(path, std::ios::binary);
        if (!input)
        {
            throw std::runtime_error("Cannot open test PEM file");
        }
        return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    }

    namespace security = netdisk::controller::security;
    class TestAuthentication final : public security::Authentication
    {
        public:
            auto authenticate(const std::string& token, std::optional<std::string_view>)
                -> std::optional<security::Principal> override
            {
                using Auth = netdisk::data::User::Auth;
                if (token == "test")
                {
                    return security::Principal{1, "test", Auth::normal};
                }
                if (token == "unknown-role")
                {
                    return security::Principal{2, "other", static_cast<Auth>(2)};
                }
                return {};
            }
    };

    void checkCapabilities(transfer::Transfer::Stub& stub, const std::string& header,
                           grpc::StatusCode expected = grpc::StatusCode::OK, bool duplicate = false)
    {
        grpc::ClientContext context;
        if (!header.empty())
        {
            context.AddMetadata("authorization", header);
        }
        if (duplicate)
        {
            context.AddMetadata("authorization", header);
        }
        context.set_deadline(std::chrono::system_clock::now() + timeout);
        transfer::GetCapabilitiesResponse response;
        const auto status = stub.GetCapabilities(&context, {}, &response);
        if (status.error_code() != expected)
        {
            throw std::runtime_error("Unexpected gRPC status " +
                                     std::to_string(status.error_code()) + ", expected " +
                                     std::to_string(expected));
        }
        if (!status.ok())
        {
            if (response.download_size() != 0)
            {
                throw std::runtime_error("Unexpected response on failure");
            }
            return;
        }
        const auto profiles = netdisk::utils::compression::archiveProfiles();
        const auto& tree = response.archive_tree();
        if (tree.version() != 1 || tree.max_selections() != 10000 ||
            tree.max_request_bytes() != 1048576)
            throw std::runtime_error("Unexpected archive tree capabilities");
        const auto& preflight = response.archive_preflight();
        if (preflight.issue_summary_version() != 1 || !preflight.issue_context() ||
            preflight.max_issue_groups() != 64 || preflight.max_issues() != 100)
            throw std::runtime_error("Unexpected archive preflight issue capabilities");
        const auto& search = response.file_search();
        if (search.version() != 1 || search.max_results() != 10000 || search.max_depth() != 64 ||
            search.max_scanned() != 1000000)
            throw std::runtime_error("Unexpected file search limits");
        if (response.version() != 1 || !response.list_files() || !response.get_file_info() ||
            !response.download_file() || !response.download_archive() ||
            !response.upload_archive() || !response.upload_file() || profiles.empty() ||
            response.download_size() != static_cast<int>(profiles.size()))
        {
            throw std::runtime_error("Unexpected version or number of profiles");
        }
        int index = 0;
        for (const auto& profile : profiles)
        {
            const auto& item = response.download(index++);
            if (item.method() != profile.method_ || item.codec() != profile.codec_ ||
                item.min_level() != profile.min_level_ || item.max_level() != profile.max_level_ ||
                item.default_level() != profile.default_level_)
            {
                throw std::runtime_error("Archive profile mismatch at " +
                                         std::to_string(index - 1));
            }
        }
    }

    auto makeClient(const std::string& cert, int port)
    {
        grpc::SslCredentialsOptions trust;
        trust.pem_root_certs = cert;
        grpc::ChannelArguments options;
        options.SetInt(GRPC_ARG_ENABLE_HTTP_PROXY, 0);
        options.SetInt(GRPC_ARG_HTTP2_BDP_PROBE, 0);
        auto channel = grpc::CreateCustomChannel("127.0.0.1:" + std::to_string(port),
                                                 grpc::SslCredentials(trust), options);
        return transfer::Transfer::NewStub(channel);
    }

    void checkLogin(transfer::Transfer::Stub& stub, const std::string& token)
    {
        const auto bearer = "Bearer " + token;
        checkCapabilities(stub, "", grpc::UNAUTHENTICATED);
        checkCapabilities(stub, "Basic " + token, grpc::UNAUTHENTICATED);
        checkCapabilities(stub, bearer, grpc::UNAUTHENTICATED, true);
        checkCapabilities(stub, bearer + "x", grpc::UNAUTHENTICATED);
        auto parallel = std::async(std::launch::async, [&] { checkCapabilities(stub, bearer); });
        checkCapabilities(stub, bearer);
        parallel.get();
    }

    void run(const std::string& cert, const std::string& key)
    {
        boost::asio::io_context context;
        boost::cobalt::this_thread::set_executor(context.get_executor());
        TestAuthentication authentication;
        netdisk::core::work::WorkManager workers(
            context.get_executor(),
            {.mode_ = netdisk::core::work::WorkMode::compact, .general_capacity_ = 2});
        workers.start();
        netdisk::controller::grpc::TransferController controller(context.get_executor(),
                                                                 authentication, workers);
        grpc::ServerBuilder builder;
        grpc::SslServerCredentialsOptions tls;
        tls.pem_key_cert_pairs.push_back({.private_key = key, .cert_chain = cert});
        int port = 0;
        builder.AddListeningPort("127.0.0.1:0", grpc::SslServerCredentials(tls), &port);
        netdisk::controller::grpc::registerAll(builder, controller);
        auto server = builder.BuildAndStart();
        if (!server || port == 0)
        {
            throw std::runtime_error("Could not start loopback TLS server");
        }

        auto work = boost::asio::make_work_guard(context);
        std::exception_ptr failure;
        // Keep the blocking reference client and Shutdown off the server's application executor.
        std::jthread client(
            [&]() -> void
            {
                try
                {
                    auto stub = makeClient(cert, port);
                    checkCapabilities(*stub, "Bearer test", grpc::UNAVAILABLE);
                    file_tests::reject(*stub, "Bearer test", grpc::UNAVAILABLE);
                    download_tests::reject(*stub, "Bearer test", grpc::UNAVAILABLE);
                    upload_tests::reject(*stub, "Bearer test", grpc::UNAVAILABLE);
                    controller.setReady(true);
                    checkLogin(*stub, "test");
                    checkCapabilities(*stub, "Bearer unknown-role", grpc::PERMISSION_DENIED);
                    file_tests::exercise(*stub, workers, context.get_executor());
                    download_tests::exercise(*stub, workers);
                    upload_tests::exercise(*stub, workers);
                    controller.setReady(false);
                    checkCapabilities(*stub, "Bearer test", grpc::UNAVAILABLE);
                }
                catch (...)
                {
                    failure = std::current_exception();
                }
                server->Shutdown(std::chrono::system_clock::now() + timeout);
                server->Wait();
                work.reset();
            });
        context.run();
        client.join();
        if (failure)
        {
            std::rethrow_exception(failure);
        }
    }
} // namespace

auto main(int argc, char* argv[]) -> int
{
    try
    {
        // grpc_capabilities.py creates both files in a private working directory.
        if (argc == 2)
        {
            auto stub = makeClient(readPem("grpc-test-cert.pem"), std::stoi(argv[1]));
            std::string action, token;
            while (std::cin >> action >> token)
            {
                if (action == "check")
                {
                    checkLogin(*stub, token);
                }
                else if (action == "reject")
                {
                    checkCapabilities(*stub, "Bearer " + token, grpc::UNAUTHENTICATED);
                    file_tests::reject(*stub, "Bearer " + token, grpc::UNAUTHENTICATED);
                    download_tests::reject(*stub, "Bearer " + token, grpc::UNAUTHENTICATED);
                    upload_tests::reject(*stub, "Bearer " + token, grpc::UNAUTHENTICATED);
                }
                else if (action == "upload")
                {
                    checkLogin(*stub, token);
                    upload_tests::sendFile(*stub, "Bearer " + token);
                }
                else if (action == "stall-upload")
                {
                    checkLogin(*stub, token);
                    upload_tests::stall(*stub, "Bearer " + token);
                }
                else if (action == "download")
                {
                    download_tests::compare(*stub, "Bearer " + token);
                }
                else if (action == "stall-archive")
                {
                    download_tests::stallArchive(*stub, "Bearer " + token);
                }
                else if (action == "stall-download")
                {
                    download_tests::stall(*stub, "Bearer " + token);
                }
                else if (action == "files")
                {
                    file_tests::compare(*stub, "Bearer " + token);
                }
                else if (action == "stall")
                {
                    file_tests::stall(*stub, "Bearer " + token);
                }
                else
                {
                    return 1;
                }
                std::cout << "ok" << std::endl;
            }
            return 0;
        }
        run(readPem("grpc-test-cert.pem"), readPem("grpc-test-key.pem"));
        std::cout << "Verified TLS file queries, backpressure, overload, cancellation, deadlines "
                     "and capabilities, "
                  << netdisk::utils::compression::archiveProfiles().size() << " profiles\n";
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
