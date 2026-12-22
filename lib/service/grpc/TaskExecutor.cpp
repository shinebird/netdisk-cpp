#include "netdisk-cpp/service/grpc/TaskExecutor.hpp"
#include "netdisk-cpp/service/grpc/UploadClient.hpp"
#include "netdisk-cpp/utils/compression/CompressUtil.hpp"

#include <algorithm>
#include <filesystem>
#include <stdexcept>
#include <utility>

#include <boost/url.hpp>

namespace netdisk::service::grpc
{
    namespace
    {
        auto clean(std::string_view value) -> bool
        {
            return !value.empty() && !value.contains('\0') &&
                   value.find_first_of("\r\n") == value.npos;
        }
        auto absolutePath(const std::string& value) -> std::filesystem::path
        {
            std::filesystem::path path(std::u8string(value.begin(), value.end()));
            if (!clean(value) || !path.is_absolute())
                throw std::invalid_argument("Expected an absolute path");
            return path;
        }
    } // namespace

    auto prepareGrpcUpload(transfer::TaskRequest request, const utils::ssl::TrustStore& trust)
        -> transfer::TransferTaskService::Operation
    {
        const auto host = boost::urls::parse_authority(request.host_);
        const auto* profile = utils::compression::findProfile(request.method_, request.codec_);
        if (!host || host->has_port() || host->has_userinfo() || host->host().empty() ||
            request.host_.contains('%') || !request.peer_grpc_port_ ||
            request.peer_grpc_port_ > 65535 || !clean(request.username_) ||
            request.token_.empty() ||
            !std::ranges::all_of(request.token_,
                                 [](unsigned char c) { return c > 32 && c < 127; }) ||
            !profile || request.level_ < profile->min_level_ ||
            request.level_ > profile->max_level_ || request.paths_.empty())
            throw std::invalid_argument("Invalid gRPC upload");
        client::ArchiveUploadRequest input;
        for (const auto& source : request.paths_)
            input.sources_.push_back(absolutePath(source));
        absolutePath(request.destination_);
        input.directory_ = std::move(request.destination_);
        input.method_ = profile->method_;
        input.codec_ = profile->codec_;
        input.level_ = request.level_;
        input.confirmed_ = request.confirmed_;
        client::ClientOptions options;
        options.server_ = "https://" + request.host_;
        options.grpc_port_ = static_cast<std::uint16_t>(request.peer_grpc_port_);
        options.protocol_ = client::Protocol::grpc;
        options.mode_ = client::ResumeMode::off;
        options.trust_ = trust;
        return [options = std::move(options), input = std::move(input),
                token = std::move(request.token_)](std::shared_ptr<transfer::TaskSession> session,
                                                   core::work::WorkPermit& permit) mutable
        {
            options.stop_ = session->stop_.get_token();
            return sendTaskArchive(options, input, token, permit, std::move(session));
        };
    }
} // namespace netdisk::service::grpc
