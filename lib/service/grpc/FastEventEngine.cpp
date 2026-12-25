#include "netdisk-cpp/service/grpc/FastEventEngine.hpp"

#ifdef _WIN32

    #include <algorithm>
    #include <atomic>
    #include <chrono>
    #include <cstddef>
    #include <cstdint>
    #include <cstdlib>
    #include <cstring>
    #include <limits>
    #include <memory>
    #include <mutex>
    #include <optional>
    #include <string>
    #include <thread>
    #include <unordered_map>
    #include <utility>
    #include <vector>

    #include <absl/container/inlined_vector.h>
    #include <absl/functional/any_invocable.h>
    #include <absl/status/status.h>
    #include <absl/status/statusor.h>
    #include <absl/strings/string_view.h>

    #include <grpc/event_engine/memory_allocator.h>
    #include <grpc/event_engine/slice.h>
    #include <grpc/event_engine/slice_buffer.h>

    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    // clang-format off
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #include <mswsock.h>
    #include <windows.h>
    // clang-format on

namespace netdisk::service::grpc
{
    namespace
    {
        namespace ee = grpc_event_engine::experimental;
        using ee::EndpointConfig;
        using ee::EventEngine;
        using ee::MemoryAllocator;
        using ee::MemoryAllocatorFactory;
        using ee::Slice;
        using ee::SliceBuffer;

        constexpr std::size_t max_tls_record_bytes = 16UZ * 1024 + 261;
        constexpr std::size_t max_wsabuf_batch = 1024;
        constexpr auto default_connect_timeout = std::chrono::seconds(30);

        thread_local bool t_is_iocp_worker = false;

        auto wsaStatus(DWORD err, const char* what) -> absl::Status
        {
            if (err == 0)
                return absl::OkStatus();
            if (err == ERROR_OPERATION_ABORTED || err == WSAECONNRESET || err == WSAECONNABORTED ||
                err == WSAESHUTDOWN || err == WSAENOTSOCK || err == ERROR_CONNECTION_ABORTED ||
                err == ERROR_NETNAME_DELETED)
                return absl::UnavailableError(what);
            if (err == ERROR_SEM_TIMEOUT || err == WSAETIMEDOUT)
                return absl::DeadlineExceededError(what);
            if (err == WSAECONNREFUSED || err == ERROR_CONNECTION_REFUSED)
                return absl::UnavailableError(std::string(what) + ": connection refused");
            return absl::InternalError(std::string(what) + " err=" + std::to_string(err));
        }

        auto configureFastSocket(SOCKET s) noexcept -> bool
        {
            u_long non_blocking = 1;
            ioctlsocket(s, FIONBIO, &non_blocking);
            int nodelay = 1;
            setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay),
                       sizeof(nodelay));
            const BOOL ok = SetFileCompletionNotificationModes(
                reinterpret_cast<HANDLE>(s),
                FILE_SKIP_COMPLETION_PORT_ON_SUCCESS | FILE_SKIP_SET_EVENT_ON_HANDLE);
            return ok != FALSE;
        }

        struct IocpContext
        {
                HANDLE iocp_{nullptr};
                std::vector<std::thread> threads_;
                std::atomic<bool> stopping_{false};

                struct Op
                {
                        OVERLAPPED ov{};
                        void (*complete)(Op*, DWORD bytes, DWORD err){};
                };

                explicit IocpContext(int num_threads)
                {
                    iocp_ = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0,
                                                   static_cast<DWORD>(num_threads));
                    if (!iocp_)
                        std::abort();
                    threads_.reserve(static_cast<std::size_t>(num_threads));
                    for (int i = 0; i < num_threads; ++i)
                        threads_.emplace_back([this] { run(); });
                }

                ~IocpContext()
                {
                    stopping_.store(true, std::memory_order_release);
                    for (std::size_t i = 0; i < threads_.size(); ++i)
                        PostQueuedCompletionStatus(iocp_, 0, 0, nullptr);
                    for (auto& thread : threads_)
                    {
                        if (thread.joinable())
                            thread.join();
                    }
                    if (iocp_)
                        CloseHandle(iocp_);
                }

                void attach(SOCKET s) const noexcept
                {
                    CreateIoCompletionPort(reinterpret_cast<HANDLE>(s), iocp_, 1, 0);
                }

                void run()
                {
                    t_is_iocp_worker = true;
                    for (;;)
                    {
                        DWORD bytes = 0;
                        ULONG_PTR key = 0;
                        LPOVERLAPPED ov = nullptr;
                        const BOOL ok =
                            GetQueuedCompletionStatus(iocp_, &bytes, &key, &ov, INFINITE);
                        if (!ov)
                        {
                            if (stopping_.load(std::memory_order_acquire))
                                return;
                            continue;
                        }
                        const DWORD err = ok ? 0 : GetLastError();
                        auto* op = reinterpret_cast<Op*>(ov);
                        op->complete(op, bytes, err);
                    }
                }
        };

        auto acquireIocpContext(const std::shared_ptr<EventEngine>& fallback, int num_threads = 2)
            -> std::shared_ptr<IocpContext>
        {
            static std::mutex mu;
            static std::weak_ptr<IocpContext> shared;
            std::lock_guard lock(mu);
            if (auto existing = shared.lock())
                return existing;
            auto deleter = [fallback](IocpContext* ctx)
            {
                // Avoid joining an IOCP worker thread from within its own callback unwind.
                if (t_is_iocp_worker)
                    fallback->Run([ctx] { delete ctx; });
                else
                    delete ctx;
            };
            std::shared_ptr<IocpContext> created(new IocpContext(num_threads), deleter);
            shared = created;
            return created;
        }

        auto loadConnectEx(SOCKET s) noexcept -> LPFN_CONNECTEX
        {
            LPFN_CONNECTEX fn = nullptr;
            GUID guid = WSAID_CONNECTEX;
            DWORD bytes = 0;
            if (WSAIoctl(s, SIO_GET_EXTENSION_FUNCTION_POINTER, &guid, sizeof(guid), &fn,
                         sizeof(fn), &bytes, nullptr, nullptr) != 0)
                return nullptr;
            return fn;
        }

        auto queryLocalAddress(SOCKET s) noexcept -> EventEngine::ResolvedAddress
        {
            sockaddr_storage ss{};
            int len = static_cast<int>(sizeof(ss));
            if (getsockname(s, reinterpret_cast<sockaddr*>(&ss), &len) == 0)
                return EventEngine::ResolvedAddress(reinterpret_cast<const sockaddr*>(&ss), len);
            return {};
        }

        class FastEndpoint final : public EventEngine::Endpoint
        {
                struct State : std::enable_shared_from_this<State>
                {
                        std::shared_ptr<EventEngine> engine_;
                        std::shared_ptr<IocpContext> iocp_;
                        std::size_t min_read_bytes_;
                        std::size_t max_read_bytes_;
                        std::size_t target_read_bytes_;
                        bool skip_completion_on_success_;
                        std::mutex mu_;
                        SOCKET sock_{INVALID_SOCKET};
                        bool closed_{false};
                        bool read_pending_{false};
                        bool write_pending_{false};
                        EventEngine::ResolvedAddress local_;
                        EventEngine::ResolvedAddress peer_;
                        std::optional<ee::MutableSlice> spare_;

                        struct ReadOp : IocpContext::Op
                        {
                                std::shared_ptr<State> keep_;
                                absl::AnyInvocable<void(absl::Status)> cb_;
                                SliceBuffer* target_{};
                                ee::MutableSlice slice_{ee::MutableSlice::CreateUninitialized(0)};
                        };

                        struct WriteOp : IocpContext::Op
                        {
                                std::shared_ptr<State> keep_;
                                absl::AnyInvocable<void(absl::Status)> cb_;
                                std::size_t buf_idx_{};
                                std::size_t offset_{};
                                std::size_t total_{};
                                absl::InlinedVector<WSABUF, 16> bufs_;
                        };

                        ReadOp read_op_;
                        WriteOp write_op_;

                        State(std::shared_ptr<EventEngine> engine,
                              std::shared_ptr<IocpContext> iocp, SOCKET sock,
                              std::size_t min_read_bytes, std::size_t max_read_bytes,
                              bool skip_completion_on_success, EventEngine::ResolvedAddress peer)
                            : engine_(std::move(engine)), iocp_(std::move(iocp)),
                              min_read_bytes_(min_read_bytes), max_read_bytes_(max_read_bytes),
                              target_read_bytes_(min_read_bytes),
                              skip_completion_on_success_(skip_completion_on_success), sock_(sock),
                              local_(queryLocalAddress(sock)), peer_(peer)
                        {
                            read_op_.complete = &State::onReadDone;
                            write_op_.complete = &State::onWriteDone;
                        }

                        void updateReadSize(std::size_t got, std::size_t offered) noexcept
                        {
                            if (got >= offered - offered / 5)
                            {
                                target_read_bytes_ =
                                    std::min(max_read_bytes_, target_read_bytes_ * 2);
                            }
                            else
                            {
                                const auto decayed = static_cast<std::size_t>(
                                    0.99 * static_cast<double>(target_read_bytes_) +
                                    0.01 * static_cast<double>(got));
                                target_read_bytes_ =
                                    std::clamp(decayed, min_read_bytes_, max_read_bytes_);
                            }
                        }

                        void deliverReadSlice(ee::MutableSlice slice, DWORD bytes,
                                              SliceBuffer* target)
                        {
                            const std::size_t offered = slice.size();
                            if (bytes < offered)
                            {
                                grpc_slice raw = slice.TakeCSlice();
                                grpc_slice head = grpc_slice_split_head(&raw, bytes);
                                const auto leftover = GRPC_SLICE_LENGTH(raw);
                                if (leftover >= max_tls_record_bytes)
                                    spare_ = ee::MutableSlice(raw);
                                else
                                    grpc_slice_unref(raw);
                                target->AppendIndexed(Slice(head));
                            }
                            else
                            {
                                target->AppendIndexed(Slice(std::move(slice)));
                            }
                            updateReadSize(bytes, offered);
                        }

                        void close()
                        {
                            std::optional<ee::MutableSlice> spare_to_drop;
                            {
                                std::lock_guard lock(mu_);
                                if (closed_)
                                    return;
                                closed_ = true;
                                spare_to_drop = std::exchange(spare_, std::nullopt);
                                if (sock_ != INVALID_SOCKET)
                                {
                                    const SOCKET s = std::exchange(sock_, INVALID_SOCKET);
                                    CancelIoEx(reinterpret_cast<HANDLE>(s), nullptr);
                                    closesocket(s);
                                }
                            }
                        }

                        void finishRead(ReadOp* op, DWORD bytes, DWORD err)
                        {
                            std::shared_ptr<State> keep;
                            absl::AnyInvocable<void(absl::Status)> cb;
                            SliceBuffer* target = nullptr;
                            ee::MutableSlice slice(ee::MutableSlice::CreateUninitialized(0));
                            {
                                std::lock_guard lock(mu_);
                                read_pending_ = false;
                                keep = std::move(op->keep_);
                                cb = std::move(op->cb_);
                                target = std::exchange(op->target_, nullptr);
                                slice = std::move(op->slice_);
                                if (err == 0 && bytes > 0 && target)
                                {
                                    deliverReadSlice(std::move(slice), bytes, target);
                                }
                            }
                            if (!cb)
                                return;
                            if (err != 0)
                                cb(wsaStatus(err, "WSARecv"));
                            else if (bytes == 0)
                                cb(absl::UnavailableError("End of TCP stream"));
                            else
                                cb(absl::OkStatus());
                        }

                        static void onReadDone(IocpContext::Op* base, DWORD bytes, DWORD err)
                        {
                            auto* op = static_cast<ReadOp*>(base);
                            op->keep_->finishRead(op, bytes, err);
                        }

                        auto startRead(absl::AnyInvocable<void(absl::Status)> on_read,
                                       SliceBuffer* buffer) -> bool
                        {
                            absl::Status immediate_error;
                            std::shared_ptr<State> keep;
                            {
                                std::lock_guard lock(mu_);
                                if (read_pending_)
                                    std::abort();
                                if (closed_ || sock_ == INVALID_SOCKET)
                                {
                                    immediate_error = absl::UnavailableError("Endpoint closed");
                                }
                                else
                                {
                                    buffer->Clear();
                                    ee::MutableSlice slice(
                                        ee::MutableSlice::CreateUninitialized(0));
                                    if (spare_ && spare_->size() >= max_tls_record_bytes)
                                        slice = std::move(*spare_);
                                    else
                                        slice = ee::MutableSlice::CreateUninitialized(
                                            target_read_bytes_);
                                    spare_.reset();

                                    WSABUF wb{static_cast<ULONG>(slice.size()),
                                              reinterpret_cast<char*>(slice.data())};
                                    DWORD got = 0;
                                    DWORD flags = 0;
                                    std::memset(&read_op_.ov, 0, sizeof(OVERLAPPED));
                                    read_op_.target_ = buffer;
                                    read_op_.slice_ = std::move(slice);
                                    read_op_.cb_ = std::move(on_read);
                                    read_op_.keep_ = shared_from_this();
                                    read_pending_ = true;

                                    const int rc =
                                        WSARecv(sock_, &wb, 1, &got, &flags, &read_op_.ov, nullptr);
                                    if (rc == 0)
                                    {
                                        if (!skip_completion_on_success_)
                                            return false;
                                        read_pending_ = false;
                                        keep = std::move(read_op_.keep_);
                                        read_op_.target_ = nullptr;
                                        if (got > 0)
                                        {
                                            read_op_.cb_ = nullptr;
                                            deliverReadSlice(std::move(read_op_.slice_), got,
                                                             buffer);
                                            return true;
                                        }
                                        on_read = std::move(read_op_.cb_);
                                        read_op_.slice_ = ee::MutableSlice::CreateUninitialized(0);
                                        immediate_error =
                                            absl::UnavailableError("End of TCP stream");
                                    }
                                    else
                                    {
                                        const int err = WSAGetLastError();
                                        if (err == WSA_IO_PENDING)
                                            return false;
                                        read_pending_ = false;
                                        keep = std::move(read_op_.keep_);
                                        on_read = std::move(read_op_.cb_);
                                        read_op_.target_ = nullptr;
                                        read_op_.slice_ = ee::MutableSlice::CreateUninitialized(0);
                                        immediate_error = wsaStatus(err, "WSARecv");
                                    }
                                }
                            }
                            engine_->Run([cb = std::move(on_read),
                                          status = std::move(immediate_error)]() mutable
                                         { cb(std::move(status)); });
                            return false;
                        }

                        static void advanceWrite(WriteOp* op, DWORD bytes) noexcept
                        {
                            op->offset_ += bytes;
                            while (bytes > 0 && op->buf_idx_ < op->bufs_.size())
                            {
                                auto& cur = op->bufs_[op->buf_idx_];
                                if (bytes >= cur.len)
                                {
                                    bytes -= cur.len;
                                    ++op->buf_idx_;
                                }
                                else
                                {
                                    cur.buf += bytes;
                                    cur.len -= bytes;
                                    bytes = 0;
                                }
                            }
                        }

                        auto continueWrite(WriteOp* op, bool sync_caller) -> bool
                        {
                            std::shared_ptr<State> keep;
                            absl::AnyInvocable<void(absl::Status)> cb;
                            absl::Status result;
                            bool failed = false;
                            {
                                std::lock_guard lock(mu_);
                                if (closed_ || sock_ == INVALID_SOCKET)
                                {
                                    write_pending_ = false;
                                    keep = std::move(op->keep_);
                                    cb = std::move(op->cb_);
                                    result = absl::UnavailableError("Endpoint closed");
                                    failed = true;
                                }
                                else
                                {
                                    for (;;)
                                    {
                                        if (op->buf_idx_ >= op->bufs_.size() ||
                                            op->offset_ >= op->total_)
                                        {
                                            write_pending_ = false;
                                            keep = std::move(op->keep_);
                                            cb = std::move(op->cb_);
                                            break;
                                        }
                                        const auto count = static_cast<DWORD>(std::min<std::size_t>(
                                            op->bufs_.size() - op->buf_idx_, max_wsabuf_batch));
                                        std::memset(&op->ov, 0, sizeof(OVERLAPPED));
                                        DWORD sent = 0;
                                        const int rc =
                                            WSASend(sock_, op->bufs_.data() + op->buf_idx_, count,
                                                    &sent, 0, &op->ov, nullptr);
                                        if (rc == 0)
                                        {
                                            if (!skip_completion_on_success_)
                                                return false;
                                            advanceWrite(op, sent);
                                            continue;
                                        }
                                        const int err = WSAGetLastError();
                                        if (err == WSA_IO_PENDING)
                                            return false;
                                        write_pending_ = false;
                                        keep = std::move(op->keep_);
                                        cb = std::move(op->cb_);
                                        result = wsaStatus(err, "WSASend");
                                        failed = true;
                                        break;
                                    }
                                }
                            }
                            if (sync_caller)
                            {
                                if (!failed)
                                    return true;
                                engine_->Run(
                                    [cb = std::move(cb), status = std::move(result)]() mutable
                                    { cb(std::move(status)); });
                                return false;
                            }
                            if (cb)
                                cb(std::move(result));
                            return false;
                        }

                        static void onWriteDone(IocpContext::Op* base, DWORD bytes, DWORD err)
                        {
                            auto* op = static_cast<WriteOp*>(base);
                            auto* state = op->keep_.get();
                            if (err != 0)
                            {
                                std::shared_ptr<State> keep;
                                absl::AnyInvocable<void(absl::Status)> cb;
                                {
                                    std::lock_guard lock(state->mu_);
                                    state->write_pending_ = false;
                                    keep = std::move(op->keep_);
                                    cb = std::move(op->cb_);
                                }
                                if (cb)
                                    cb(wsaStatus(err, "WSASend"));
                                return;
                            }
                            {
                                std::lock_guard lock(state->mu_);
                                advanceWrite(op, bytes);
                            }
                            (void)state->continueWrite(op, false);
                        }

                        auto startWrite(absl::AnyInvocable<void(absl::Status)> on_writable,
                                        SliceBuffer* data) -> bool
                        {
                            if (data->Length() == 0)
                            {
                                bool closed = false;
                                {
                                    std::lock_guard lock(mu_);
                                    closed = closed_ || sock_ == INVALID_SOCKET;
                                }
                                if (closed)
                                {
                                    engine_->Run(
                                        [cb = std::move(on_writable)]() mutable
                                        { cb(absl::UnavailableError("Endpoint closed")); });
                                    return false;
                                }
                                return true;
                            }
                            {
                                std::lock_guard lock(mu_);
                                if (write_pending_)
                                    std::abort();
                                write_op_.buf_idx_ = 0;
                                write_op_.offset_ = 0;
                                write_op_.total_ = data->Length();
                                write_op_.bufs_.clear();
                                write_op_.bufs_.reserve(data->Count());
                                constexpr std::size_t max_chunk = std::numeric_limits<ULONG>::max();
                                for (std::size_t i = 0; i < data->Count(); ++i)
                                {
                                    auto& sl = data->MutableSliceAt(i);
                                    auto* ptr =
                                        const_cast<char*>(reinterpret_cast<const char*>(sl.data()));
                                    std::size_t rem = sl.size();
                                    while (rem > 0)
                                    {
                                        const auto chunk = std::min(rem, max_chunk);
                                        write_op_.bufs_.push_back(
                                            WSABUF{static_cast<ULONG>(chunk), ptr});
                                        ptr += chunk;
                                        rem -= chunk;
                                    }
                                }
                                write_op_.cb_ = std::move(on_writable);
                                write_op_.keep_ = shared_from_this();
                                write_pending_ = true;
                            }
                            return continueWrite(&write_op_, true);
                        }
                };

                std::shared_ptr<State> state_;

            public:
                FastEndpoint(std::shared_ptr<EventEngine> engine, std::shared_ptr<IocpContext> iocp,
                             SOCKET sock, std::size_t min_read_bytes, std::size_t max_read_bytes,
                             bool skip_completion_on_success, EventEngine::ResolvedAddress peer)
                    : state_(std::make_shared<State>(std::move(engine), std::move(iocp), sock,
                                                     min_read_bytes, max_read_bytes,
                                                     skip_completion_on_success, peer))
                {
                }

                ~FastEndpoint() override { state_->close(); }

                auto Read(absl::AnyInvocable<void(absl::Status)> on_read, SliceBuffer* buffer,
                          ReadArgs) -> bool override
                {
                    return state_->startRead(std::move(on_read), buffer);
                }

                auto Write(absl::AnyInvocable<void(absl::Status)> on_writable, SliceBuffer* data,
                           WriteArgs) -> bool override
                {
                    return state_->startWrite(std::move(on_writable), data);
                }

                auto GetPeerAddress() const -> const EventEngine::ResolvedAddress& override
                {
                    return state_->peer_;
                }

                auto GetLocalAddress() const -> const EventEngine::ResolvedAddress& override
                {
                    return state_->local_;
                }

                auto GetTelemetryInfo() const -> std::shared_ptr<TelemetryInfo> override
                {
                    return nullptr;
                }

                auto QueryExtension(absl::string_view) -> void* override { return nullptr; }
        };

        class FastListener final : public EventEngine::Listener
        {
                std::shared_ptr<EventEngine> engine_;
                std::shared_ptr<IocpContext> iocp_;
                std::size_t min_read_bytes_;
                std::size_t max_read_bytes_;
                AcceptCallback on_accept_;
                absl::AnyInvocable<void(absl::Status)> on_shutdown_;
                std::unique_ptr<MemoryAllocatorFactory> factory_;
                std::vector<SOCKET> sockets_;
                std::vector<std::thread> threads_;
                std::atomic<bool> stopping_{false};

            public:
                FastListener(std::shared_ptr<EventEngine> engine, std::shared_ptr<IocpContext> iocp,
                             std::size_t min_read_bytes, std::size_t max_read_bytes,
                             AcceptCallback on_accept,
                             absl::AnyInvocable<void(absl::Status)> on_shutdown,
                             std::unique_ptr<MemoryAllocatorFactory> factory)
                    : engine_(std::move(engine)), iocp_(std::move(iocp)),
                      min_read_bytes_(min_read_bytes), max_read_bytes_(max_read_bytes),
                      on_accept_(std::move(on_accept)), on_shutdown_(std::move(on_shutdown)),
                      factory_(std::move(factory))
                {
                }

                ~FastListener() override
                {
                    stopping_.store(true, std::memory_order_release);
                    for (SOCKET s : sockets_)
                        closesocket(s);
                    for (auto& thread : threads_)
                    {
                        if (thread.joinable())
                            thread.join();
                    }
                    if (on_shutdown_)
                        on_shutdown_(absl::OkStatus());
                }

                auto Bind(const EventEngine::ResolvedAddress& addr) -> absl::StatusOr<int> override
                {
                    const int family = addr.address()->sa_family;
                    SOCKET ls = WSASocketW(family, SOCK_STREAM, IPPROTO_TCP, nullptr, 0,
                                           WSA_FLAG_OVERLAPPED);
                    if (ls == INVALID_SOCKET)
                        return wsaStatus(WSAGetLastError(), "WSASocketW");
                    if (family == AF_INET6)
                    {
                        DWORD v6only = 0;
                        setsockopt(ls, IPPROTO_IPV6, IPV6_V6ONLY,
                                   reinterpret_cast<const char*>(&v6only), sizeof(v6only));
                    }
                    if (bind(ls, addr.address(), static_cast<int>(addr.size())) != 0)
                    {
                        const int err = WSAGetLastError();
                        closesocket(ls);
                        return wsaStatus(err, "bind");
                    }
                    sockaddr_storage ss{};
                    int slen = static_cast<int>(sizeof(ss));
                    if (getsockname(ls, reinterpret_cast<sockaddr*>(&ss), &slen) != 0)
                    {
                        const int err = WSAGetLastError();
                        closesocket(ls);
                        return wsaStatus(err, "getsockname");
                    }
                    int port = 0;
                    if (ss.ss_family == AF_INET)
                        port = ntohs(reinterpret_cast<sockaddr_in*>(&ss)->sin_port);
                    else if (ss.ss_family == AF_INET6)
                        port = ntohs(reinterpret_cast<sockaddr_in6*>(&ss)->sin6_port);
                    sockets_.push_back(ls);
                    return port;
                }

                auto Start() -> absl::Status override
                {
                    threads_.reserve(sockets_.size());
                    for (SOCKET ls : sockets_)
                    {
                        if (listen(ls, SOMAXCONN) != 0)
                            return wsaStatus(WSAGetLastError(), "listen");
                        threads_.emplace_back(
                            [this, ls]
                            {
                                for (;;)
                                {
                                    sockaddr_storage ss{};
                                    int slen = static_cast<int>(sizeof(ss));
                                    SOCKET cs = accept(ls, reinterpret_cast<sockaddr*>(&ss), &slen);
                                    if (cs == INVALID_SOCKET)
                                    {
                                        if (stopping_.load(std::memory_order_acquire))
                                            return;
                                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                                        continue;
                                    }
                                    const bool skip = configureFastSocket(cs);
                                    iocp_->attach(cs);
                                    EventEngine::ResolvedAddress peer(
                                        reinterpret_cast<const sockaddr*>(&ss), slen);
                                    auto ep = std::make_unique<FastEndpoint>(
                                        engine_, iocp_, cs, min_read_bytes_, max_read_bytes_, skip,
                                        peer);
                                    on_accept_(std::move(ep),
                                               factory_->CreateMemoryAllocator("netdisk-grpc"));
                                }
                            });
                    }
                    return absl::OkStatus();
                }
        };

        class FastEventEngine final : public EventEngine
        {
                struct ConnectAttempt : std::enable_shared_from_this<ConnectAttempt>
                {
                        struct ConnectOp : IocpContext::Op
                        {
                                std::shared_ptr<ConnectAttempt> keep_;
                        };

                        std::mutex mu_;
                        bool done_{false};
                        bool cancelled_{false};
                        std::shared_ptr<EventEngine> inner_;
                        std::shared_ptr<IocpContext> iocp_;
                        std::weak_ptr<EventEngine> owner_;
                        intptr_t id_{};
                        std::size_t min_read_bytes_;
                        std::size_t max_read_bytes_;
                        ResolvedAddress addr_;
                        SOCKET sock_{INVALID_SOCKET};
                        TaskHandle timer_{TaskHandle::kInvalid};
                        OnConnectCallback on_connect_;
                        ConnectOp op_;

                        ConnectAttempt(std::shared_ptr<EventEngine> inner,
                                       std::shared_ptr<IocpContext> iocp,
                                       std::weak_ptr<EventEngine> owner, intptr_t id,
                                       std::size_t min_read_bytes, std::size_t max_read_bytes,
                                       ResolvedAddress addr, SOCKET sock,
                                       OnConnectCallback on_connect)
                            : inner_(std::move(inner)), iocp_(std::move(iocp)),
                              owner_(std::move(owner)), id_(id), min_read_bytes_(min_read_bytes),
                              max_read_bytes_(max_read_bytes), addr_(addr), sock_(sock),
                              on_connect_(std::move(on_connect))
                        {
                            op_.complete = &ConnectAttempt::onConnectDone;
                        }

                        void detach()
                        {
                            auto locked = owner_.lock();
                            if (!locked)
                                return;
                            auto* self = static_cast<FastEventEngine*>(locked.get());
                            std::lock_guard lock(self->mu_);
                            self->pending_.erase(id_);
                            owner_.reset();
                        }

                        void completeError(absl::Status status, bool async_dispatch)
                        {
                            OnConnectCallback cb;
                            TaskHandle timer = TaskHandle::kInvalid;
                            {
                                std::lock_guard lock(mu_);
                                if (done_ || cancelled_)
                                    return;
                                done_ = true;
                                timer = std::exchange(timer_, TaskHandle::kInvalid);
                                if (sock_ != INVALID_SOCKET)
                                {
                                    const SOCKET s = std::exchange(sock_, INVALID_SOCKET);
                                    CancelIoEx(reinterpret_cast<HANDLE>(s), &op_.ov);
                                    closesocket(s);
                                }
                                cb = std::move(on_connect_);
                            }
                            if (timer != TaskHandle::kInvalid)
                                inner_->Cancel(timer);
                            detach();
                            if (!cb)
                                return;
                            if (async_dispatch)
                            {
                                inner_->Run(
                                    [cb = std::move(cb), status = std::move(status)]() mutable
                                    { cb(std::move(status)); });
                            }
                            else
                            {
                                cb(std::move(status));
                            }
                        }

                        auto cancel() -> bool
                        {
                            TaskHandle timer = TaskHandle::kInvalid;
                            {
                                std::lock_guard lock(mu_);
                                if (done_ || cancelled_)
                                    return false;
                                cancelled_ = true;
                                timer = std::exchange(timer_, TaskHandle::kInvalid);
                                if (sock_ != INVALID_SOCKET)
                                {
                                    const SOCKET s = std::exchange(sock_, INVALID_SOCKET);
                                    CancelIoEx(reinterpret_cast<HANDLE>(s), &op_.ov);
                                    closesocket(s);
                                }
                                on_connect_ = nullptr;
                            }
                            if (timer != TaskHandle::kInvalid)
                                inner_->Cancel(timer);
                            return true;
                        }

                        void startTimeout(Duration timeout)
                        {
                            const auto limit =
                                timeout > Duration::zero() ? timeout : default_connect_timeout;
                            auto self = shared_from_this();
                            const auto handle = inner_->RunAfter(
                                limit,
                                [self]
                                {
                                    self->completeError(
                                        absl::DeadlineExceededError("Connection timed out"), false);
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
                                inner_->Cancel(handle);
                        }

                        void finishConnect(DWORD err)
                        {
                            OnConnectCallback cb;
                            TaskHandle timer = TaskHandle::kInvalid;
                            SOCKET s = INVALID_SOCKET;
                            {
                                std::lock_guard lock(mu_);
                                if (done_ || cancelled_)
                                    return;
                                done_ = true;
                                timer = std::exchange(timer_, TaskHandle::kInvalid);
                                s = std::exchange(sock_, INVALID_SOCKET);
                                cb = std::move(on_connect_);
                            }
                            if (timer != TaskHandle::kInvalid)
                                inner_->Cancel(timer);
                            detach();
                            if (!cb)
                            {
                                if (s != INVALID_SOCKET)
                                    closesocket(s);
                                return;
                            }
                            if (err != 0)
                            {
                                if (s != INVALID_SOCKET)
                                    closesocket(s);
                                cb(wsaStatus(err, "ConnectEx"));
                                return;
                            }
                            if (setsockopt(s, SOL_SOCKET, SO_UPDATE_CONNECT_CONTEXT, nullptr, 0) !=
                                0)
                            {
                                const int opt_err = WSAGetLastError();
                                closesocket(s);
                                cb(wsaStatus(opt_err, "SO_UPDATE_CONNECT_CONTEXT"));
                                return;
                            }
                            const bool skip = configureFastSocket(s);
                            cb(std::make_unique<FastEndpoint>(inner_, iocp_, s, min_read_bytes_,
                                                              max_read_bytes_, skip, addr_));
                        }

                        static void onConnectDone(IocpContext::Op* base, DWORD, DWORD err)
                        {
                            auto* op = static_cast<ConnectOp*>(base);
                            auto keep = std::move(op->keep_);
                            keep->finishConnect(err);
                        }
                };

                std::shared_ptr<EventEngine> inner_;
                std::shared_ptr<IocpContext> iocp_;
                std::size_t min_read_bytes_;
                std::size_t max_read_bytes_;
                std::mutex mu_;
                std::atomic<intptr_t> next_id_{1};
                std::unordered_map<intptr_t, std::shared_ptr<ConnectAttempt>> pending_;

            public:
                FastEventEngine(std::shared_ptr<EventEngine> inner, std::size_t min_read_bytes,
                                std::size_t max_read_bytes)
                    : inner_(std::move(inner)), iocp_(acquireIocpContext(inner_)),
                      min_read_bytes_(min_read_bytes), max_read_bytes_(max_read_bytes)
                {
                }

                auto CreateListener(Listener::AcceptCallback on_accept,
                                    absl::AnyInvocable<void(absl::Status)> on_shutdown,
                                    const EndpointConfig&,
                                    std::unique_ptr<MemoryAllocatorFactory> factory)
                    -> absl::StatusOr<std::unique_ptr<Listener>> override
                {
                    return std::make_unique<FastListener>(
                        inner_, iocp_, min_read_bytes_, max_read_bytes_, std::move(on_accept),
                        std::move(on_shutdown), std::move(factory));
                }

                auto Connect(OnConnectCallback on_connect, const ResolvedAddress& addr,
                             const EndpointConfig&, MemoryAllocator, Duration timeout)
                    -> ConnectionHandle override
                {
                    const int family = addr.address()->sa_family;
                    SOCKET s = WSASocketW(family, SOCK_STREAM, IPPROTO_TCP, nullptr, 0,
                                          WSA_FLAG_OVERLAPPED);
                    if (s == INVALID_SOCKET)
                    {
                        const int err = WSAGetLastError();
                        inner_->Run([cb = std::move(on_connect),
                                     st = wsaStatus(err, "WSASocketW")]() mutable
                                    { cb(std::move(st)); });
                        return ConnectionHandle::kInvalid;
                    }
                    auto connect_ex = loadConnectEx(s);
                    if (!connect_ex)
                    {
                        const int err = WSAGetLastError();
                        closesocket(s);
                        inner_->Run([cb = std::move(on_connect),
                                     st = wsaStatus(err, "WSAIoctl(WSAID_CONNECTEX)")]() mutable
                                    { cb(std::move(st)); });
                        return ConnectionHandle::kInvalid;
                    }
                    sockaddr_storage local{};
                    int local_len = 0;
                    if (family == AF_INET)
                    {
                        auto* sin = reinterpret_cast<sockaddr_in*>(&local);
                        sin->sin_family = AF_INET;
                        local_len = static_cast<int>(sizeof(sockaddr_in));
                    }
                    else if (family == AF_INET6)
                    {
                        auto* sin6 = reinterpret_cast<sockaddr_in6*>(&local);
                        sin6->sin6_family = AF_INET6;
                        local_len = static_cast<int>(sizeof(sockaddr_in6));
                    }
                    else
                    {
                        closesocket(s);
                        inner_->Run(
                            [cb = std::move(on_connect)]() mutable
                            { cb(absl::InvalidArgumentError("Unsupported address family")); });
                        return ConnectionHandle::kInvalid;
                    }
                    if (bind(s, reinterpret_cast<const sockaddr*>(&local), local_len) != 0)
                    {
                        const int err = WSAGetLastError();
                        closesocket(s);
                        inner_->Run([cb = std::move(on_connect),
                                     st = wsaStatus(err, "bind")]() mutable { cb(std::move(st)); });
                        return ConnectionHandle::kInvalid;
                    }
                    iocp_->attach(s);
                    const auto id = next_id_.fetch_add(1, std::memory_order_relaxed);
                    auto attempt = std::make_shared<ConnectAttempt>(
                        inner_, iocp_, weak_from_this(), id, min_read_bytes_, max_read_bytes_, addr,
                        s, std::move(on_connect));
                    {
                        std::lock_guard lock(mu_);
                        pending_.emplace(id, attempt);
                    }
                    attempt->startTimeout(timeout);
                    std::memset(&attempt->op_.ov, 0, sizeof(OVERLAPPED));
                    attempt->op_.keep_ = attempt;
                    // FILE_SKIP_COMPLETION_PORT_ON_SUCCESS is intentionally not set yet, so
                    // even an immediate ConnectEx success delivers a single IOCP completion.
                    const BOOL ok = connect_ex(s, addr.address(), static_cast<int>(addr.size()),
                                               nullptr, 0, nullptr, &attempt->op_.ov);
                    if (!ok)
                    {
                        const int err = WSAGetLastError();
                        if (err != WSA_IO_PENDING)
                        {
                            attempt->op_.keep_.reset();
                            attempt->completeError(wsaStatus(err, "ConnectEx"), true);
                            return ConnectionHandle::kInvalid;
                        }
                    }
                    return ConnectionHandle{id, 0};
                }

                auto CancelConnect(ConnectionHandle handle) -> bool override
                {
                    std::shared_ptr<ConnectAttempt> attempt;
                    {
                        std::lock_guard lock(mu_);
                        auto it = pending_.find(handle.keys[0]);
                        if (it == pending_.end())
                            return false;
                        attempt = std::move(it->second);
                        pending_.erase(it);
                    }
                    return attempt->cancel();
                }

                auto IsWorkerThread() -> bool override { return t_is_iocp_worker; }

                auto GetDNSResolver(const DNSResolver::ResolverOptions& options)
                    -> absl::StatusOr<std::unique_ptr<DNSResolver>> override
                {
                    return inner_->GetDNSResolver(options);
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

    auto makeFastEventEngine(std::shared_ptr<EventEngine> inner, std::size_t initial_read_bytes,
                             std::size_t max_read_bytes) -> std::shared_ptr<EventEngine>
    {
        if (!inner)
            return inner;
        const auto min_bytes = std::max<std::size_t>(initial_read_bytes, 1024);
        const auto max_bytes = std::max(max_read_bytes, min_bytes);
        return std::make_shared<FastEventEngine>(std::move(inner), min_bytes, max_bytes);
    }
} // namespace netdisk::service::grpc

#else

namespace netdisk::service::grpc
{
    auto makeFastEventEngine(std::shared_ptr<grpc_event_engine::experimental::EventEngine> inner,
                             std::size_t, std::size_t)
        -> std::shared_ptr<grpc_event_engine::experimental::EventEngine>
    {
        return inner;
    }
} // namespace netdisk::service::grpc

#endif
