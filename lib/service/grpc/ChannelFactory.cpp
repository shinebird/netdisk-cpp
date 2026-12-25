#include "netdisk-cpp/service/grpc/ChannelFactory.hpp"
#include "netdisk-cpp/service/generic/network/tcp/OutboundOptions.hpp"
#include "netdisk-cpp/service/grpc/FastEventEngine.hpp"
#include "netdisk-cpp/utils/ssl/HelloRecord.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <boost/asio/ip/address.hpp>
#include <boost/url.hpp>

#include <grpc/event_engine/event_engine.h>
#include <grpc/event_engine/slice.h>
#include <grpc/event_engine/slice_buffer.h>
#include <grpcpp/create_channel.h>
#include <grpcpp/security/credentials.h>

namespace netdisk::service::grpc
{
    namespace
    {
        namespace ee = grpc_event_engine::experimental;
        namespace network = generic::network::tcp;
        using ee::EndpointConfig;
        using ee::EventEngine;
        using ee::MemoryAllocator;
        using ee::Slice;
        using ee::SliceBuffer;

        // Snapshot of the EndpointConfig entries consulted by gRPC's Windows EventEngine::Connect
        // so proxy connections can safely retry after async DNS resolution completes.
        class SavedEndpointConfig final : public EndpointConfig
        {
                void* allocator_factory_{};
                void* resource_quota_{};

            public:
                SavedEndpointConfig() = default;
                explicit SavedEndpointConfig(const EndpointConfig& src)
                    : allocator_factory_(
                          src.GetVoidPointer(GRPC_ARG_EVENT_ENGINE_USE_MEMORY_ALLOCATOR_FACTORY)),
                      resource_quota_(src.GetVoidPointer(GRPC_ARG_RESOURCE_QUOTA))
                {
                }
                auto GetInt(absl::string_view) const -> std::optional<int> override
                {
                    return std::nullopt;
                }
                auto GetString(absl::string_view) const -> std::optional<absl::string_view> override
                {
                    return std::nullopt;
                }
                auto GetVoidPointer(absl::string_view key) const -> void* override
                {
                    if (key == GRPC_ARG_EVENT_ENGINE_USE_MEMORY_ALLOCATOR_FACTORY)
                        return allocator_factory_;
                    if (key == GRPC_ARG_RESOURCE_QUOTA)
                        return resource_quota_;
                    return nullptr;
                }
        };

        constexpr std::size_t max_proxy_header_bytes = 4096;
        constexpr auto max_handshake_timeout = std::chrono::seconds(30);

        void appendSocksString(std::vector<std::uint8_t>& out, const std::string& value)
        {
            if (value.empty() || value.size() > 255)
                throw network::ProxyError("Invalid SOCKS5 string length");
            out.push_back(static_cast<std::uint8_t>(value.size()));
            out.insert(out.end(), value.begin(), value.end());
        }

        auto buildSocksConnect(const std::string& host, const std::string& port)
            -> std::vector<std::uint8_t>
        {
            std::uint16_t number{};
            const auto [end, ec] = std::from_chars(port.data(), port.data() + port.size(), number);
            if (ec != std::errc{} || end != port.data() + port.size() || !number)
                throw network::ProxyError("Invalid SOCKS5 target port");
            std::vector<std::uint8_t> cmd{5, 1, 0};
            boost::system::error_code address_error;
            const auto address = boost::asio::ip::make_address(host, address_error);
            if (address_error)
            {
                cmd.push_back(3);
                appendSocksString(cmd, host);
            }
            else if (address.is_v4())
            {
                cmd.push_back(1);
                const auto bytes = address.to_v4().to_bytes();
                cmd.insert(cmd.end(), bytes.begin(), bytes.end());
            }
            else
            {
                cmd.push_back(4);
                const auto bytes = address.to_v6().to_bytes();
                cmd.insert(cmd.end(), bytes.begin(), bytes.end());
            }
            cmd.push_back(static_cast<std::uint8_t>(number >> 8));
            cmd.push_back(static_cast<std::uint8_t>(number));
            return cmd;
        }

        auto parseHttpConnectStatus(std::string_view header) -> absl::Status
        {
            const auto line_end = header.find("\r\n");
            const auto line =
                line_end == std::string_view::npos ? header : header.substr(0, line_end);
            const auto sp1 = line.find(' ');
            if (!line.starts_with("HTTP/1.") || sp1 == std::string_view::npos)
                return absl::UnavailableError("PROXY_PROTOCOL_ERROR");
            const auto code_start = line.find_first_not_of(' ', sp1);
            if (code_start == std::string_view::npos)
                return absl::UnavailableError("PROXY_PROTOCOL_ERROR");
            int code{};
            const auto [end, ec] =
                std::from_chars(line.data() + code_start, line.data() + line.size(), code);
            if (ec != std::errc{} || end == line.data() + code_start || code < 100 || code > 599)
                return absl::UnavailableError("PROXY_PROTOCOL_ERROR");
            if (code / 100 != 2)
                return absl::UnavailableError(code == 407 ? "PROXY_AUTH_FAILED" : "PROXY_REJECTED");
            return absl::OkStatus();
        }

        // Segments only the initial TLS ClientHello write. Once exhausted, reads and writes pass
        // directly to the underlying EventEngine::Endpoint with no loopback hop or extra copies.
        class HelloEndpoint final : public EventEngine::Endpoint
        {
                std::shared_ptr<EventEngine> engine_;
                std::unique_ptr<EventEngine::Endpoint> inner_;
                std::unique_ptr<utils::ssl::HelloRecords> hello_;

            public:
                HelloEndpoint(std::shared_ptr<EventEngine> engine,
                              std::unique_ptr<EventEngine::Endpoint> inner, std::size_t limit)
                    : engine_(std::move(engine)), inner_(std::move(inner)),
                      hello_(std::make_unique<utils::ssl::HelloRecords>(limit))
                {
                }

                auto Read(absl::AnyInvocable<void(absl::Status)> on_read, SliceBuffer* buffer,
                          ReadArgs args) -> bool override
                {
                    return inner_->Read(std::move(on_read), buffer, std::move(args));
                }

                auto Write(absl::AnyInvocable<void(absl::Status)> on_writable, SliceBuffer* data,
                           WriteArgs args) -> bool override
                {
                    if (!hello_)
                        return inner_->Write(std::move(on_writable), data, std::move(args));
                    const auto length = data->Length();
                    if (!length)
                        return true;
                    std::vector<std::uint8_t> raw(length);
                    data->MoveFirstNBytesIntoBuffer(length, raw.data());
                    std::vector<std::uint8_t> wire;
                    try
                    {
                        wire = hello_->feed(raw);
                    }
                    catch (const std::exception& ex)
                    {
                        hello_.reset();
                        engine_->Run(
                            [cb = std::move(on_writable), msg = std::string(ex.what())]() mutable
                            { cb(absl::InternalError(msg)); });
                        return false;
                    }
                    if (!hello_->active())
                        hello_.reset();
                    if (wire.empty())
                        return true;
                    auto wired = std::make_shared<SliceBuffer>();
                    wired->Append(Slice::FromCopiedBuffer(wire));
                    auto* buf = wired.get();
                    return inner_->Write([wired = std::move(wired),
                                          cb = std::move(on_writable)](absl::Status status) mutable
                                         { cb(std::move(status)); },
                                         buf, std::move(args));
                }

                auto GetPeerAddress() const -> const EventEngine::ResolvedAddress& override
                {
                    return inner_->GetPeerAddress();
                }

                auto GetLocalAddress() const -> const EventEngine::ResolvedAddress& override
                {
                    return inner_->GetLocalAddress();
                }

                auto GetTelemetryInfo() const -> std::shared_ptr<TelemetryInfo> override
                {
                    return inner_->GetTelemetryInfo();
                }

                auto QueryExtension(absl::string_view id) -> void* override
                {
                    return inner_->QueryExtension(id);
                }
        };

        class ProxyDNSResolver final : public EventEngine::DNSResolver
        {
                std::unique_ptr<EventEngine::DNSResolver> inner_;
                std::string host_;
                std::string port_;

            public:
                ProxyDNSResolver(std::unique_ptr<EventEngine::DNSResolver> inner, std::string host,
                                 std::string port)
                    : inner_(std::move(inner)), host_(std::move(host)), port_(std::move(port))
                {
                }

                void LookupHostname(LookupHostnameCallback on_resolve, absl::string_view,
                                    absl::string_view) override
                {
                    // Always resolve the configured proxy instead of the target host so gRPC never
                    // leaks DNS queries or bypasses the proxy.
                    inner_->LookupHostname(std::move(on_resolve), host_, port_);
                }

                void LookupSRV(LookupSRVCallback on_resolve, absl::string_view) override
                {
                    on_resolve(std::vector<SRVRecord>{});
                }

                void LookupTXT(LookupTXTCallback on_resolve, absl::string_view) override
                {
                    on_resolve(std::vector<std::string>{});
                }
        };

        class RoutingEventEngine final : public EventEngine
        {
                struct Attempt : std::enable_shared_from_this<Attempt>
                {
                        std::mutex mu_;
                        bool done_{};
                        bool cancelled_{};
                        std::shared_ptr<EventEngine> engine_;
                        std::weak_ptr<EventEngine> owner_;
                        intptr_t id_{};
                        ConnectionHandle inner_handle_{ConnectionHandle::kInvalid};
                        TaskHandle timer_{TaskHandle::kInvalid};
                        std::unique_ptr<DNSResolver> resolver_;
                        std::unique_ptr<Endpoint> endpoint_;
                        OnConnectCallback on_connect_;
                        MemoryAllocator allocator_;
                        Duration timeout_{};
                        network::OutboundOptions options_;
                        std::string host_;
                        std::string port_;
                        std::string target_;
                        std::vector<ResolvedAddress> addresses_;
                        std::size_t next_address_{};
                        SavedEndpointConfig config_;
                        SliceBuffer read_buf_;
                        SliceBuffer write_buf_;
                        std::string rx_;
                        std::uint8_t socks_method_{};

                        Attempt(std::shared_ptr<EventEngine> engine,
                                std::weak_ptr<EventEngine> owner, intptr_t id,
                                OnConnectCallback on_connect, MemoryAllocator allocator,
                                Duration timeout, network::OutboundOptions options,
                                std::string host, std::string port, std::string target)
                            : engine_(std::move(engine)), owner_(std::move(owner)), id_(id),
                              on_connect_(std::move(on_connect)), allocator_(std::move(allocator)),
                              timeout_(timeout), options_(std::move(options)),
                              host_(std::move(host)), port_(std::move(port)),
                              target_(std::move(target))
                        {
                        }

                        auto isStopped() -> bool
                        {
                            std::lock_guard lock(mu_);
                            return done_ || cancelled_;
                        }

                        void detach()
                        {
                            auto locked = owner_.lock();
                            if (!locked)
                                return;
                            auto* self = static_cast<RoutingEventEngine*>(locked.get());
                            std::lock_guard lock(self->mu_);
                            self->pending_.erase(id_);
                            owner_.reset();
                        }

                        void complete(absl::StatusOr<std::unique_ptr<Endpoint>> result,
                                      bool async_dispatch = false)
                        {
                            OnConnectCallback cb;
                            std::unique_ptr<Endpoint> ep_to_drop;
                            TaskHandle timer = TaskHandle::kInvalid;
                            {
                                std::lock_guard lock(mu_);
                                if (done_ || cancelled_)
                                    return;
                                done_ = true;
                                timer = std::exchange(timer_, TaskHandle::kInvalid);
                                inner_handle_ = ConnectionHandle::kInvalid;
                                resolver_.reset();
                                ep_to_drop = std::move(endpoint_);
                                cb = std::move(on_connect_);
                            }
                            if (timer != TaskHandle::kInvalid)
                                engine_->Cancel(timer);
                            ep_to_drop.reset();
                            detach();
                            if (!cb)
                                return;
                            if (async_dispatch)
                            {
                                engine_->Run(
                                    [cb = std::move(cb), result = std::move(result)]() mutable
                                    { cb(std::move(result)); });
                            }
                            else
                            {
                                cb(std::move(result));
                            }
                        }

                        void fail(absl::Status status, bool async_dispatch = false)
                        {
                            complete(std::move(status), async_dispatch);
                        }

                        auto cancel() -> bool
                        {
                            ConnectionHandle inner_handle = ConnectionHandle::kInvalid;
                            TaskHandle timer = TaskHandle::kInvalid;
                            std::unique_ptr<Endpoint> ep_to_drop;
                            std::unique_ptr<DNSResolver> resolver_to_drop;
                            OnConnectCallback cb_to_drop;
                            {
                                std::lock_guard lock(mu_);
                                if (done_ || cancelled_)
                                    return false;
                                cancelled_ = true;
                                inner_handle =
                                    std::exchange(inner_handle_, ConnectionHandle::kInvalid);
                                timer = std::exchange(timer_, TaskHandle::kInvalid);
                                ep_to_drop = std::move(endpoint_);
                                resolver_to_drop = std::move(resolver_);
                                cb_to_drop = std::move(on_connect_);
                            }
                            if (timer != TaskHandle::kInvalid)
                                engine_->Cancel(timer);
                            if (inner_handle != ConnectionHandle::kInvalid)
                                engine_->CancelConnect(inner_handle);
                            resolver_to_drop.reset();
                            ep_to_drop.reset();
                            cb_to_drop = nullptr;
                            return true;
                        }

                        void startTimeout()
                        {
                            const auto limit =
                                timeout_ > Duration::zero() && timeout_ < max_handshake_timeout
                                    ? timeout_
                                    : max_handshake_timeout;
                            auto self = shared_from_this();
                            const auto handle =
                                engine_->RunAfter(limit,
                                                  [self]
                                                  {
                                                      self->fail(absl::DeadlineExceededError(
                                                          "PROXY_CONNECT_TIMEOUT"));
                                                  });
                            bool expired = false;
                            {
                                std::lock_guard lock(mu_);
                                if (done_ || cancelled_)
                                    expired = true;
                                else
                                    timer_ = handle;
                            }
                            if (expired && handle != TaskHandle::kInvalid)
                                engine_->Cancel(handle);
                        }

                        void start(const ResolvedAddress& addr, const EndpointConfig& args)
                        {
                            startTimeout();
                            if (options_.type_ == network::ProxyType::direct)
                            {
                                connectOne(addr, args);
                                return;
                            }
                            config_ = SavedEndpointConfig(args);
                            auto resolver = engine_->GetDNSResolver({});
                            if (!resolver.ok())
                            {
                                fail(resolver.status(), true);
                                return;
                            }
                            auto* ptr = resolver->get();
                            {
                                std::lock_guard lock(mu_);
                                if (done_ || cancelled_)
                                    return;
                                resolver_ = std::move(*resolver);
                            }
                            auto self = shared_from_this();
                            ptr->LookupHostname(
                                [self](absl::StatusOr<std::vector<ResolvedAddress>> result)
                                {
                                    if (self->isStopped())
                                        return;
                                    if (!result.ok() || result->empty())
                                    {
                                        self->fail(result.ok()
                                                       ? absl::UnavailableError("PROXY_DNS_FAILED")
                                                       : result.status());
                                        return;
                                    }
                                    {
                                        std::lock_guard lock(self->mu_);
                                        if (self->done_ || self->cancelled_)
                                            return;
                                        self->resolver_.reset();
                                        self->addresses_ = std::move(*result);
                                        self->next_address_ = 0;
                                    }
                                    self->connectNextProxy();
                                },
                                options_.host_, options_.port_);
                        }

                        void connectNextProxy()
                        {
                            ResolvedAddress addr;
                            {
                                std::lock_guard lock(mu_);
                                if (done_ || cancelled_)
                                    return;
                                if (next_address_ >= addresses_.size())
                                    return;
                                addr = addresses_[next_address_++];
                            }
                            connectOne(addr, config_);
                        }

                        void connectOne(const ResolvedAddress& addr, const EndpointConfig& args)
                        {
                            // EndpointConfig is passed directly to the inner engine, so it never
                            // re-enters RoutingEventEngine.
                            auto self = shared_from_this();
                            const auto limit =
                                timeout_ > Duration::zero() && timeout_ < max_handshake_timeout
                                    ? timeout_
                                    : max_handshake_timeout;
                            const auto handle = engine_->Connect(
                                [self](absl::StatusOr<std::unique_ptr<Endpoint>> ep)
                                {
                                    {
                                        std::lock_guard lock(self->mu_);
                                        self->inner_handle_ = ConnectionHandle::kInvalid;
                                        if (self->done_ || self->cancelled_)
                                            return;
                                    }
                                    if (!ep.ok())
                                    {
                                        bool more = false;
                                        {
                                            std::lock_guard lock(self->mu_);
                                            more = self->options_.type_ !=
                                                       network::ProxyType::direct &&
                                                   self->next_address_ < self->addresses_.size();
                                        }
                                        if (more)
                                            self->connectNextProxy();
                                        else
                                            self->fail(ep.status());
                                        return;
                                    }
                                    self->onConnected(std::move(*ep));
                                },
                                addr, args, std::exchange(allocator_, MemoryAllocator{}), limit);
                            bool stop = false;
                            {
                                std::lock_guard lock(mu_);
                                if (done_ || cancelled_)
                                    stop = true;
                                else
                                    inner_handle_ = handle;
                            }
                            if (stop && handle != ConnectionHandle::kInvalid)
                                engine_->CancelConnect(handle);
                        }

                        void onConnected(std::unique_ptr<Endpoint> ep)
                        {
                            if (options_.type_ == network::ProxyType::direct)
                            {
                                finishWithEndpoint(std::move(ep));
                                return;
                            }
                            {
                                std::lock_guard lock(mu_);
                                if (done_ || cancelled_)
                                    return;
                                endpoint_ = std::move(ep);
                                rx_.clear();
                            }
                            if (options_.type_ == network::ProxyType::http)
                                startHttpConnect();
                            else
                                startSocks5();
                        }

                        void finishWithEndpoint(std::unique_ptr<Endpoint> ep)
                        {
                            if (options_.tls_hello_record_bytes_)
                                ep = std::make_unique<HelloEndpoint>(
                                    engine_, std::move(ep), options_.tls_hello_record_bytes_);
                            complete(std::move(ep));
                        }

                        void takeEndpointAndFinish()
                        {
                            std::unique_ptr<Endpoint> ep;
                            {
                                std::lock_guard lock(mu_);
                                if (done_ || cancelled_)
                                    return;
                                ep = std::move(endpoint_);
                            }
                            if (!ep)
                            {
                                fail(absl::InternalError("PROXY_CLOSED"));
                                return;
                            }
                            finishWithEndpoint(std::move(ep));
                        }

                        void writeBytes(std::span<const std::uint8_t> bytes,
                                        absl::AnyInvocable<void()> next)
                        {
                            Endpoint* ep = nullptr;
                            {
                                std::lock_guard lock(mu_);
                                if (done_ || cancelled_ || !endpoint_)
                                    return;
                                ep = endpoint_.get();
                                write_buf_.Clear();
                                write_buf_.Append(
                                    Slice::FromCopiedBuffer(bytes.data(), bytes.size()));
                            }
                            auto self = shared_from_this();
                            while (true)
                            {
                                Endpoint::WriteArgs wargs;
                                auto cb_holder =
                                    std::make_shared<absl::AnyInvocable<void()>>(std::move(next));
                                bool sync = ep->Write(
                                    [self, cb_holder](absl::Status status) mutable
                                    {
                                        if (self->isStopped())
                                            return;
                                        if (!status.ok())
                                        {
                                            self->fail(std::move(status));
                                            return;
                                        }
                                        (*cb_holder)();
                                    },
                                    &write_buf_, std::move(wargs));
                                if (!sync)
                                    return;
                                // Sync write succeeded; invoke continuation right away.
                                // All handshake steps are short and bounded.
                                (*cb_holder)();
                                return;
                            }
                        }

                        void readUntil(std::size_t target_len, absl::AnyInvocable<void()> next)
                        {
                            auto self = shared_from_this();
                            auto cb_holder =
                                std::make_shared<absl::AnyInvocable<void()>>(std::move(next));
                            while (true)
                            {
                                Endpoint* ep = nullptr;
                                {
                                    std::lock_guard lock(mu_);
                                    if (done_ || cancelled_ || !endpoint_)
                                        return;
                                    if (rx_.size() >= target_len)
                                        break;
                                    ep = endpoint_.get();
                                    read_buf_.Clear();
                                }
                                Endpoint::ReadArgs rargs;
                                rargs.set_read_hint_bytes(
                                    static_cast<std::int64_t>(target_len - rx_.size()));
                                bool sync = ep->Read(
                                    [self, target_len, cb_holder](absl::Status status) mutable
                                    {
                                        if (self->isStopped())
                                            return;
                                        if (!status.ok())
                                        {
                                            self->fail(std::move(status));
                                            return;
                                        }
                                        self->drainRead();
                                        self->readUntil(target_len, std::move(*cb_holder));
                                    },
                                    &read_buf_, std::move(rargs));
                                if (!sync)
                                    return;
                                drainRead();
                            }
                            (*cb_holder)();
                        }

                        void drainRead()
                        {
                            std::lock_guard lock(mu_);
                            const auto n = read_buf_.Length();
                            if (!n)
                                return;
                            const auto prev = rx_.size();
                            rx_.resize(prev + n);
                            read_buf_.MoveFirstNBytesIntoBuffer(n, rx_.data() + prev);
                        }

                        void startHttpConnect()
                        {
                            const std::string req =
                                "CONNECT " + target_ + " HTTP/1.1\r\nHost: " + target_ + "\r\n\r\n";
                            auto self = shared_from_this();
                            writeBytes(std::span(reinterpret_cast<const std::uint8_t*>(req.data()),
                                                 req.size()),
                                       [self] { self->readHttpHeader(); });
                        }

                        void readHttpHeader()
                        {
                            auto self = shared_from_this();
                            while (true)
                            {
                                Endpoint* ep = nullptr;
                                absl::Status error;
                                bool ready = false;
                                {
                                    std::lock_guard lock(mu_);
                                    if (done_ || cancelled_ || !endpoint_)
                                        return;
                                    const auto pos = rx_.find("\r\n\r\n");
                                    if (pos != std::string::npos)
                                    {
                                        if (pos + 4 > max_proxy_header_bytes ||
                                            rx_.size() != pos + 4)
                                        {
                                            error = absl::UnavailableError("PROXY_PROTOCOL_ERROR");
                                        }
                                        else
                                        {
                                            error = parseHttpConnectStatus(
                                                std::string_view(rx_).substr(0, pos));
                                            ready = error.ok();
                                        }
                                        rx_.clear();
                                    }
                                    else if (rx_.size() >= max_proxy_header_bytes)
                                    {
                                        error = absl::UnavailableError("PROXY_PROTOCOL_ERROR");
                                        rx_.clear();
                                    }
                                    else
                                    {
                                        ep = endpoint_.get();
                                        read_buf_.Clear();
                                    }
                                }
                                if (ready)
                                {
                                    takeEndpointAndFinish();
                                    return;
                                }
                                if (!error.ok())
                                {
                                    fail(std::move(error));
                                    return;
                                }
                                Endpoint::ReadArgs rargs;
                                bool sync = ep->Read(
                                    [self](absl::Status status)
                                    {
                                        if (self->isStopped())
                                            return;
                                        if (!status.ok())
                                        {
                                            self->fail(std::move(status));
                                            return;
                                        }
                                        self->drainRead();
                                        self->readHttpHeader();
                                    },
                                    &read_buf_, std::move(rargs));
                                if (!sync)
                                    return;
                                drainRead();
                            }
                        }

                        void startSocks5()
                        {
                            socks_method_ = options_.username_.empty() ? 0 : 2;
                            const std::array<std::uint8_t, 3> greeting{5, 1, socks_method_};
                            auto self = shared_from_this();
                            writeBytes(
                                greeting, [self]
                                { self->readUntil(2, [self] { self->onSocksGreetingReply(); }); });
                        }

                        void onSocksGreetingReply()
                        {
                            std::uint8_t b0{}, b1{};
                            {
                                std::lock_guard lock(mu_);
                                b0 = static_cast<std::uint8_t>(rx_[0]);
                                b1 = static_cast<std::uint8_t>(rx_[1]);
                                rx_.erase(0, 2);
                            }
                            if (b0 != 5 || b1 != socks_method_)
                            {
                                fail(absl::UnavailableError(
                                    "SOCKS5 authentication method rejected"));
                                return;
                            }
                            if (socks_method_ == 2)
                            {
                                std::vector<std::uint8_t> creds{1};
                                try
                                {
                                    appendSocksString(creds, options_.username_);
                                    appendSocksString(creds, options_.password_);
                                }
                                catch (const std::exception& ex)
                                {
                                    fail(absl::InvalidArgumentError(ex.what()));
                                    return;
                                }
                                auto self = shared_from_this();
                                writeBytes(
                                    creds, [self]
                                    { self->readUntil(2, [self] { self->onSocksAuthReply(); }); });
                                return;
                            }
                            sendSocksConnect();
                        }

                        void onSocksAuthReply()
                        {
                            std::uint8_t b0{}, b1{};
                            {
                                std::lock_guard lock(mu_);
                                b0 = static_cast<std::uint8_t>(rx_[0]);
                                b1 = static_cast<std::uint8_t>(rx_[1]);
                                rx_.erase(0, 2);
                            }
                            if (b0 != 1 || b1 != 0)
                            {
                                fail(absl::PermissionDeniedError("SOCKS5 authentication failed"));
                                return;
                            }
                            sendSocksConnect();
                        }

                        void sendSocksConnect()
                        {
                            std::vector<std::uint8_t> cmd;
                            try
                            {
                                cmd = buildSocksConnect(host_, port_);
                            }
                            catch (const std::exception& ex)
                            {
                                fail(absl::InvalidArgumentError(ex.what()));
                                return;
                            }
                            auto self = shared_from_this();
                            writeBytes(
                                cmd, [self]
                                { self->readUntil(4, [self] { self->onSocksConnectHeader(); }); });
                        }

                        void onSocksConnectHeader()
                        {
                            std::array<std::uint8_t, 4> hdr{};
                            {
                                std::lock_guard lock(mu_);
                                for (std::size_t i = 0; i < 4; ++i)
                                    hdr[i] = static_cast<std::uint8_t>(rx_[i]);
                                rx_.erase(0, 4);
                            }
                            if (hdr[0] != 5 || hdr[2] != 0)
                            {
                                fail(absl::UnavailableError("Invalid SOCKS5 response"));
                                return;
                            }
                            if (hdr[1] != 0)
                            {
                                fail(absl::UnavailableError("SOCKS5 CONNECT rejected (code " +
                                                            std::to_string(hdr[1]) + ")"));
                                return;
                            }
                            auto self = shared_from_this();
                            switch (hdr[3])
                            {
                            case 1:
                                readUntil(6, [self] { self->onSocksBoundDone(6); });
                                return;
                            case 4:
                                readUntil(18, [self] { self->onSocksBoundDone(18); });
                                return;
                            case 3:
                                readUntil(1,
                                          [self]
                                          {
                                              std::size_t len{};
                                              {
                                                  std::lock_guard lock(self->mu_);
                                                  len = static_cast<std::uint8_t>(self->rx_[0]);
                                                  self->rx_.erase(0, 1);
                                              }
                                              if (!len)
                                              {
                                                  self->fail(absl::UnavailableError(
                                                      "Empty SOCKS5 bound address"));
                                                  return;
                                              }
                                              self->readUntil(len + 2, [self, len]
                                                              { self->onSocksBoundDone(len + 2); });
                                          });
                                return;
                            default:
                                fail(absl::UnavailableError("Invalid SOCKS5 address type"));
                                return;
                            }
                        }

                        void onSocksBoundDone(std::size_t len)
                        {
                            bool extra = false;
                            {
                                std::lock_guard lock(mu_);
                                rx_.erase(0, len);
                                extra = !rx_.empty();
                            }
                            if (extra)
                            {
                                fail(absl::UnavailableError("Unexpected SOCKS5 trailing data"));
                                return;
                            }
                            takeEndpointAndFinish();
                        }
                };

                std::shared_ptr<EventEngine> inner_;
                network::OutboundOptions options_;
                std::string host_;
                std::string port_;
                std::string target_;
                std::mutex mu_;
                std::atomic<intptr_t> next_id_{1};
                std::unordered_map<intptr_t, std::shared_ptr<Attempt>> pending_;

            public:
                RoutingEventEngine(std::shared_ptr<EventEngine> inner,
                                   network::OutboundOptions options, std::string host,
                                   std::string port, std::string target)
                    : inner_(std::move(inner)), options_(std::move(options)),
                      host_(std::move(host)), port_(std::move(port)), target_(std::move(target))
                {
                }

                auto CreateListener(Listener::AcceptCallback on_accept,
                                    absl::AnyInvocable<void(absl::Status)> on_shutdown,
                                    const EndpointConfig& config,
                                    std::unique_ptr<ee::MemoryAllocatorFactory> factory)
                    -> absl::StatusOr<std::unique_ptr<Listener>> override
                {
                    return inner_->CreateListener(std::move(on_accept), std::move(on_shutdown),
                                                  config, std::move(factory));
                }

                auto Connect(OnConnectCallback on_connect, const ResolvedAddress& addr,
                             const EndpointConfig& args, MemoryAllocator memory_allocator,
                             Duration timeout) -> ConnectionHandle override
                {
                    const auto id = next_id_.fetch_add(1, std::memory_order_relaxed);
                    auto attempt = std::make_shared<Attempt>(
                        inner_, weak_from_this(), id, std::move(on_connect),
                        std::move(memory_allocator), timeout, options_, host_, port_, target_);
                    {
                        std::lock_guard lock(mu_);
                        pending_.emplace(id, attempt);
                    }
                    attempt->start(addr, args);
                    return ConnectionHandle{id, 0};
                }

                auto CancelConnect(ConnectionHandle handle) -> bool override
                {
                    std::shared_ptr<Attempt> attempt;
                    {
                        std::lock_guard lock(mu_);
                        auto it = pending_.find(handle.keys[0]);
                        if (it == pending_.end())
                            return false;
                        attempt = it->second;
                        pending_.erase(it);
                    }
                    return attempt->cancel();
                }

                auto IsWorkerThread() -> bool override { return inner_->IsWorkerThread(); }

                auto GetDNSResolver(const DNSResolver::ResolverOptions& options)
                    -> absl::StatusOr<std::unique_ptr<DNSResolver>> override
                {
                    auto resolver = inner_->GetDNSResolver(options);
                    if (!resolver.ok() || options_.type_ == network::ProxyType::direct)
                        return resolver;
                    return std::make_unique<ProxyDNSResolver>(std::move(*resolver), options_.host_,
                                                              options_.port_);
                }

                void Run(Closure* closure) override { inner_->Run(closure); }
                void Run(absl::AnyInvocable<void()> closure) override
                {
                    inner_->Run(std::move(closure));
                }
                auto RunAfter(Duration when, Closure* closure) -> TaskHandle override
                {
                    return inner_->RunAfter(when, closure);
                }
                auto RunAfter(Duration when, absl::AnyInvocable<void()> closure)
                    -> TaskHandle override
                {
                    return inner_->RunAfter(when, std::move(closure));
                }
                auto Cancel(TaskHandle handle) -> bool override { return inner_->Cancel(handle); }
        };
    } // namespace

    auto createChannel(const client::ClientOptions& options, bool direct)
        -> std::shared_ptr<::grpc::Channel>
    {
        const auto url = boost::urls::parse_uri(options.server_).value();
        const auto port = std::to_string(options.grpc_port_);
        const auto target = std::string(url.encoded_host()) + ":" + port;
        ::grpc::ChannelArguments args;
        auto tls = ::grpc::SslCredentials({options.trust_.pem(), {}, {}});
        auto base = makeFastEventEngine(ee::GetDefaultEventEngine());
        if (options.outbound_.type_ == network::ProxyType::direct &&
            !options.outbound_.tls_hello_record_bytes_)
        {
            if (direct)
                args.SetInt(GRPC_ARG_ENABLE_HTTP_PROXY, 0);
#ifdef _WIN32
            args.SetPointerWithVtable(GRPC_ARG_EVENT_ENGINE, &base,
                                      ee::grpc_event_engine_arg_vtable());
#endif
            return ::grpc::CreateCustomChannel(target, tls, args);
        }
        utils::ssl::validateHelloLimit(options.outbound_.tls_hello_record_bytes_);
        std::shared_ptr<EventEngine> engine = std::make_shared<RoutingEventEngine>(
            std::move(base), options.outbound_, url.host_address(), port, target);
        args.SetInt(GRPC_ARG_ENABLE_HTTP_PROXY, 0);
        args.SetPointerWithVtable(GRPC_ARG_EVENT_ENGINE, &engine,
                                  ee::grpc_event_engine_arg_vtable());
        return ::grpc::CreateCustomChannel(target, tls, args);
    }
} // namespace netdisk::service::grpc
