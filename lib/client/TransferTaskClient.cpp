#include "netdisk-cpp/client/TransferTaskClient.hpp"
#include "ClientValidation.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/http/TaskClient.hpp"
#include "netdisk-cpp/service/http/UploadClient.hpp"
#include "netdisk-cpp/utils/compression/CompressUtil.hpp"
#ifdef NETDISK_ENABLE_GRPC
    #include "netdisk-cpp/service/grpc/TaskClient.hpp"
#endif

#include <algorithm>
#include <array>
#include <set>
#include <utility>

#include <boost/scope/scope_exit.hpp>

#include <openssl/rand.h>

namespace netdisk::client
{
    namespace tx = service::transfer;
    namespace cobalt = boost::cobalt;
    using tx::TaskAction;

    namespace
    {
        void checkReceipt(const TaskSnapshot& item)
        {
            const bool verified =
                item.peer_protocol_ == tx::PeerProtocol::grpc || item.verified_https_;
            const bool success = item.state_ == tx::TaskState::succeeded;
            const bool pull = item.pull_protocol_.has_value();
            if ((!item.receipt_id_.empty() && (!verified || item.receipt_id_.size() != 16)) ||
                (item.recovered_ &&
                 (item.receipt_id_.empty() || (!success && item.state_ != tx::TaskState::failed))))
                throw std::runtime_error("Invalid task verification");
            if ((pull && (item.kind_ != tx::TaskKind::download_and_extract || item.received_ ||
                          (item.digest_verified_ && !success))) ||
                (item.peer_protocol_ && item.kind_ != tx::TaskKind::batch_upload) ||
                ((verified || pull) && success) != item.receipt_.has_value() ||
                (item.published_ &&
                 ((!verified && !pull) || item.state_ != tx::TaskState::failed ||
                  item.error_ != (pull ? "PARTIAL_EXTRACTION" : "PARTIAL_PUBLICATION") ||
                  *item.published_ > item.files_)))
                throw std::runtime_error("Invalid task receipt");
            if (const auto& r = item.receipt_;
                r &&
                (r->digest_.size() != 32 || !r->archive_size_ ||
                 r->archive_size_ != item.transferred_ || r->extracted_size_ != item.processed_ ||
                 r->files_ != item.files_ || (!pull && item.received_ != r->files_)))
                throw std::runtime_error("Inconsistent task receipt");
        }
    } // namespace

    struct TransferTaskClient::Impl
    {
            ClientOptions options_;
            std::string token_;
            tx::TaskChannel channel_;
            tx::TaskCapabilities features_;
            bool busy_{};

            void begin(bool login = false)
            {
                if (options_.stop_.stop_requested())
                    throw std::runtime_error("Task command cancelled");
                if (!login && !channel_)
                    throw std::logic_error("Login required");
                if (std::exchange(busy_, true))
                    throw std::logic_error("Task client busy");
            }
            auto single(TaskAction action, const tx::TaskRequest& request)
                -> cobalt::task<TaskSnapshot>
            {
                if (!tx::validTaskId(request.id_))
                    throw std::invalid_argument("Invalid task ID");
                auto items = co_await channel_->call(action, request);
                if (items.size() != 1 || items.front().id_ != request.id_ ||
                    items.front().created_ <= 0)
                    throw std::runtime_error("Invalid task response");
                checkReceipt(items.front());
                co_return std::move(items.front());
            }
            auto start(tx::TaskRequest& request) -> cobalt::task<TaskSnapshot>;
    };

    TransferTaskClient::TransferTaskClient(ClientOptions options) : impl_(std::make_unique<Impl>())
    {
        validateOptions(options);
        impl_->options_ = std::move(options);
    }
    TransferTaskClient::~TransferTaskClient() = default;

    auto TransferTaskClient::login(std::string password) -> cobalt::task<void>
    {
        auto& x = *impl_;
        x.begin(true);
        boost::scope::scope_exit release([&] { x.busy_ = false; });
        x.channel_ = nullptr;
        x.token_.clear();
        x.token_ = co_await service::http::login(x.options_, password);
        password.clear();
        tx::TaskChannel channel;
#ifdef NETDISK_ENABLE_GRPC
        if (x.options_.protocol_ == Protocol::grpc)
            channel = service::grpc::taskChannel(x.options_, x.token_);
        else
#endif
            channel = service::http::taskChannel(x.options_, x.token_);
        x.features_ = co_await channel->features();
        x.channel_ = std::move(channel);
    }

    auto TransferTaskClient::list() -> cobalt::task<tx::TaskList>
    {
        auto& x = *impl_;
        x.begin();
        boost::scope::scope_exit release([&] { x.busy_ = false; });
        tx::TaskRequest request;
        auto items = co_await x.channel_->call(TaskAction::list, request);
        std::set<std::string_view> seen;
        for (const auto& item : items)
        {
            if (!tx::validTaskId(item.id_) || item.created_ <= 0 || !seen.emplace(item.id_).second)
                throw std::runtime_error("Invalid task list");
            checkReceipt(item);
        }
        co_return items;
    }

    auto TransferTaskClient::status(std::string id) -> cobalt::task<TaskSnapshot>
    {
        auto& x = *impl_;
        x.begin();
        boost::scope::scope_exit release([&] { x.busy_ = false; });
        tx::TaskRequest request;
        request.id_ = std::move(id);
        co_return co_await x.single(TaskAction::status, request);
    }

    auto TransferTaskClient::stop(std::string id) -> cobalt::task<TaskSnapshot>
    {
        auto& x = *impl_;
        x.begin();
        boost::scope::scope_exit release([&] { x.busy_ = false; });
        tx::TaskRequest request;
        request.id_ = std::move(id);
        co_return co_await x.single(TaskAction::stop, request);
    }

    namespace
    {
        auto identifier() -> std::string
        {
            std::array<unsigned char, 16> data{};
            if (RAND_bytes(data.data(), data.size()) != 1)
                throw std::runtime_error("Task ID generation failed");
            return tx::hex({reinterpret_cast<const char*>(data.data()), data.size()});
        }

        void setProxy(tx::TaskRequest& in, TaskProxy proxy)
        {
            const bool credentials = !proxy.username_.empty() || !proxy.password_.empty();
            if (proxy.type_.empty() && proxy.host_.empty() && !proxy.port_ && !credentials)
                return;
            if ((proxy.type_ != "http" && proxy.type_ != "socks5") || proxy.host_.empty() ||
                !proxy.port_ ||
                (credentials &&
                 (proxy.type_ != "socks5" || proxy.username_.empty() || proxy.password_.empty() ||
                  proxy.username_.size() > 255 || proxy.password_.size() > 255)))
                throw std::invalid_argument("Invalid task proxy");
            in.proxy_type_ = std::move(proxy.type_);
            in.proxy_host_ = std::move(proxy.host_);
            in.proxy_port_ = proxy.port_;
            in.proxy_username_ = std::move(proxy.username_);
            in.proxy_password_ = std::move(proxy.password_);
        }
    } // namespace

    auto TransferTaskClient::Impl::start(tx::TaskRequest& request) -> cobalt::task<TaskSnapshot>
    {
        request.id_ = identifier();
        auto matches = [&](const TaskSnapshot& item)
        {
            return item.kind_ == request.kind_ &&
                   item.verified_https_ == request.verified_https_port_.has_value() &&
                   item.pull_protocol_.has_value() == request.pull_port_.has_value() &&
                   item.pull_protocol_.value_or(item.peer_protocol_.value_or(
                       tx::PeerProtocol::https)) == request.peer_protocol_ &&
                   (!item.pull_protocol_ || !item.receipt_ ||
                    (item.digest_verified_ == !request.expected_.empty() &&
                     (!item.digest_verified_ || item.receipt_->digest_ == request.expected_))) &&
                   item.confirmed_ == request.confirmed_;
        };
        if (options_.progress_)
            options_.progress_(Progress{.phase_ = "submitting", .task_ = request.id_});
        try
        {
            auto item = co_await single(TaskAction::start, request);
            if (matches(item) && item.state_ == tx::TaskState::queued)
                co_return item;
        }
        catch (const tx::TaskRefused&)
        {
            throw;
        }
        catch (const std::exception&)
        {
            // The server may have accepted the command already. Never replay it.
        }
        if (!options_.stop_.stop_requested())
        {
            try
            {
                tx::TaskRequest ref;
                ref.id_ = request.id_;
                auto item = co_await single(TaskAction::status, ref);
                if (matches(item))
                    co_return item;
            }
            catch (const std::exception&)
            {
                // Missing or expired history is not proof that the transfer never ran.
            }
        }
        throw UnconfirmedTask("Cannot confirm acceptance. Check task " + request.id_ +
                              " and destination before retrying");
    }

    auto TransferTaskClient::startExtraction(ExtractionOptions request)
        -> cobalt::task<TaskSnapshot>
    {
        auto& x = *impl_;
        x.begin();
        boost::scope::scope_exit release([&] { x.busy_ = false; });
        if (!x.features_.extract_)
            throw std::runtime_error("Server does not support background extraction");
        if (request.source_.empty() || request.directory_.empty())
            throw std::invalid_argument("Missing source or destination");
        tx::TaskRequest in;
        in.source_ = std::move(request.source_);
        in.destination_ = std::move(request.directory_);
        setProxy(in, std::move(request.proxy_));
        co_return co_await x.start(in);
    }

    auto TransferTaskClient::verify(std::string id, PeerArchiveOptions peer)
        -> cobalt::task<TaskSnapshot>
    {
        auto& x = *impl_;
        x.begin();
        boost::scope::scope_exit release([&] { x.busy_ = false; });
        tx::TaskRequest in;
        in.id_ = std::move(id);
        auto item = co_await x.single(TaskAction::status, in);
        if (item.state_ != tx::TaskState::uncertain || item.receipt_id_.empty() ||
            item.can_verify_ == false)
            throw std::invalid_argument("Expected an uncertain task with a receipt ID");
        in.receipt_id_ = item.receipt_id_;
        ClientOptions options;
        options.server_ = std::move(peer.peer_);
        options.username_ = std::move(peer.username_);
        options.stop_ = x.options_.stop_;
        options.trust_ = x.options_.trust_;
        validateOptions(options);
        in.host_ = boost::urls::parse_uri(options.server_).value().encoded_authority();
        in.username_ = options.username_;
        in.token_ = co_await service::http::login(options, peer.password_);
        peer.password_.clear();
        auto checked = co_await x.single(TaskAction::verify, in);
        if (checked.receipt_id_ != item.receipt_id_ || checked.created_ != item.created_ ||
            checked.peer_protocol_ != item.peer_protocol_ ||
            checked.verified_https_ != item.verified_https_)
            throw std::runtime_error("Unexpected verified task");
        co_return checked;
    }

    auto TransferTaskClient::startUpload(BatchUploadOptions request) -> cobalt::task<TaskSnapshot>
    {
        return startPeer(std::move(request), false, {});
    }

    auto TransferTaskClient::startPull(PeerArchiveOptions request, std::string expected)
        -> cobalt::task<TaskSnapshot>
    {
        return startPeer(std::move(request), true, std::move(expected));
    }

    auto TransferTaskClient::startPeer(PeerArchiveOptions request, bool pull, std::string expected)
        -> cobalt::task<TaskSnapshot>
    {
        auto& x = *impl_;
        x.begin();
        boost::scope::scope_exit release([&] { x.busy_ = false; });
        if (pull && (!x.features_.pull_ || !x.features_.extract_))
            throw std::runtime_error("Server does not support background archive pull");
        if (!pull && !x.features_.upload_)
            throw std::runtime_error("Server does not support background upload");
        if (request.sources_.empty() || request.directory_.empty() || request.username_.empty() ||
            request.username_.find_first_of("\r\n") != std::string::npos)
            throw std::invalid_argument("Missing remote paths or invalid peer account");
        ClientOptions peer;
        peer.server_ = std::move(request.peer_);
        validateOptions(peer);
        tx::TaskRequest in;
        in.kind_ = pull ? tx::TaskKind::download_and_extract : tx::TaskKind::batch_upload;
        in.paths_ = std::move(request.sources_);
        in.destination_ = std::move(request.directory_);
        in.host_ = boost::urls::parse_uri(peer.server_).value().encoded_authority();
        in.username_ = std::move(request.username_);
        setProxy(in, std::move(request.proxy_));
        if (request.java_compatible_ &&
            (pull || request.verified_https_ || request.peer_protocol_ != tx::PeerProtocol::https))
            throw std::invalid_argument("Java mode requires HTTPS upload");
        in.java_compatible_ = request.java_compatible_;
        if (request.verified_https_)
        {
            if (pull || request.peer_protocol_ != tx::PeerProtocol::https ||
                request.peer_grpc_port_ || !in.proxy_type_.empty())
                throw std::invalid_argument("Verified HTTPS upload requires a direct HTTPS target");
            if (!x.features_.verified_https_upload_)
                throw std::runtime_error("Server does not support verified HTTPS upload");
            const auto url = boost::urls::parse_uri(peer.server_).value();
            in.host_ = url.encoded_host();
            in.verified_https_port_ = url.has_port() ? url.port_number() : 443;
            in.confirmed_ = request.confirmed_;
        }
        else if (pull)
        {
            if (!in.proxy_type_.empty() || (!expected.empty() && expected.size() != 32))
                throw std::invalid_argument("Invalid archive pull options");
            if (request.peer_protocol_ == tx::PeerProtocol::grpc && !x.features_.grpc_pull_)
                throw std::runtime_error("Server does not support background gRPC pull");
            if ((request.peer_protocol_ == tx::PeerProtocol::grpc) !=
                (request.peer_grpc_port_ != 0))
                throw std::invalid_argument("Check peer protocol and port");
            const auto url = boost::urls::parse_uri(peer.server_).value();
            in.peer_protocol_ = request.peer_protocol_;
            in.host_ = url.encoded_host();
            in.pull_port_ = request.peer_grpc_port_ ? request.peer_grpc_port_
                                                    : (url.has_port() ? url.port_number() : 443);
            in.confirmed_ = request.confirmed_;
            in.expected_ = std::move(expected);
        }
        else if (request.peer_protocol_ == tx::PeerProtocol::grpc)
        {
            if (!x.features_.grpc_upload_)
                throw std::runtime_error("Server does not support background gRPC upload");
            if (!request.peer_grpc_port_ || !in.proxy_type_.empty())
                throw std::invalid_argument("Expected direct gRPC peer with a port");
            in.peer_protocol_ = request.peer_protocol_;
            in.peer_grpc_port_ = request.peer_grpc_port_;
            in.confirmed_ = request.confirmed_;
        }
        else if (request.peer_grpc_port_ || request.confirmed_)
            throw std::invalid_argument("Invalid HTTPS peer options");
        const auto* profile = utils::compression::findProfile(request.method_, request.codec_);
        if (!profile)
            throw std::invalid_argument("Unknown archive format");
        in.method_ = profile->method_;
        in.codec_ = profile->codec_;
        if (in.java_compatible_ && !tx::isJavaArchive(in.method_, in.codec_))
            throw std::invalid_argument("Unsupported Java archive format");
        in.level_ = request.level_.value_or(profile->default_level_);
        if (!std::ranges::any_of(x.features_.profiles_,
                                 [&](const auto& p)
                                 {
                                     return p.method_ == in.method_ && p.codec_ == in.codec_ &&
                                            in.level_ >= p.min_ && in.level_ <= p.max_;
                                 }))
            throw std::invalid_argument("Archive format or level unsupported by executing server");
        if (pull || request.verified_https_)
        {
            peer.username_ = in.username_;
            peer.trust_ = x.options_.trust_;
            peer.stop_ = x.options_.stop_;
            in.token_ = co_await service::http::login(peer, request.password_);
        }
        else
            in.token_ =
                co_await service::http::loginTaskPeer(x.options_, x.token_, in, request.password_);
        request.password_.clear();
        if (!pull && in.peer_protocol_ == tx::PeerProtocol::grpc)
            in.host_ = boost::urls::parse_uri(peer.server_).value().encoded_host();
        co_return co_await x.start(in);
    }
} // namespace netdisk::client
