#include "netdisk-cpp/core/grpc/Server.hpp"

#include <format>
#include <stdexcept>
#include <utility>

#include <grpc/impl/channel_arg_names.h>
#include <grpcpp/security/server_credentials.h>

namespace netdisk::core::grpc
{
    Server::Server(boost::asio::any_io_executor executor,
                   controller::security::Authentication& authentication,
                   netdisk::core::work::WorkManager& workers,
                   service::transfer::UploadService* resumable,
                   service::transfer::BatchDownloadService* batches,
                   service::session::SessionService* sessions,
                   service::transfer::TransferTaskService* tasks,
                   std::shared_ptr<service::files::SearchBudget> searches)
        : controller_(std::move(executor), authentication, workers, resumable, batches, sessions,
                      tasks, std::move(searches))
    {
    }

    void Server::start(const boost::asio::ip::address& address, std::uint16_t port,
                       const std::string& chain, const std::string& key)
    {
        ::grpc::SslServerCredentialsOptions tls;
        tls.pem_key_cert_pairs.push_back({.private_key = key, .cert_chain = chain});
        ::grpc::ServerBuilder builder;
        builder.AddChannelArgument(GRPC_ARG_ALLOW_REUSEPORT, 0);
        const auto endpoint = address.is_v6() ? std::format("[{}]:{}", address.to_string(), port)
                                              : std::format("{}:{}", address.to_string(), port);
        int selected = 0;
        builder.AddListeningPort(endpoint, ::grpc::SslServerCredentials(tls), &selected);
        controller::grpc::registerAll(builder, controller_);
        server_ = builder.BuildAndStart();
        if (!server_ || selected != port)
        {
            throw std::runtime_error("Unable to start gRPC TLS listener");
        }
    }

    void Server::shutdown(std::chrono::steady_clock::time_point deadline)
    {
        if (!server_)
        {
            return;
        }
        const auto remaining = deadline - std::chrono::steady_clock::now();
        server_->Shutdown(
            std::chrono::system_clock::now() +
            std::chrono::duration_cast<std::chrono::system_clock::duration>(remaining));
        server_->Wait();
    }
} // namespace netdisk::core::grpc
