#include "netdisk-cpp/client/TransferTaskClient.hpp"
#include "ClientValidation.hpp"
#include "PreflightControl.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferLimits.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/http/TaskClient.hpp"
#include "netdisk-cpp/service/http/UploadClient.hpp"
#include "netdisk-cpp/service/websocket/Client.hpp"
#include "netdisk-cpp/service/websocket/TaskListObserver.hpp"
#include "netdisk-cpp/service/websocket/TaskObserver.hpp"
#include "netdisk-cpp/utils/compression/CompressUtil.hpp"
#ifdef NETDISK_ENABLE_GRPC
    #include "netdisk-cpp/service/grpc/TaskClient.hpp"
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <map>
#include <set>
#include <stop_token>
#include <utility>

#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/cobalt/op.hpp>
#include <boost/cobalt/this_coro.hpp>
#include <boost/scope/scope_exit.hpp>

#include <openssl/rand.h>

namespace netdisk::client
{
    namespace tx = service::transfer;
    namespace ws = service::websocket;
    namespace asio = boost::asio;
    namespace cobalt = boost::cobalt;
    using tx::TaskAction;

    namespace
    {
        auto active(tx::TaskState state) -> bool
        {
            using enum tx::TaskState;
            return state == queued || state == running || state == stopping;
        }

        void checkReceipt(const TaskSnapshot& item)
        {
            if ((!item.proxy_type_.empty() &&
                 (!item.hello_bytes_ ||
                  (item.proxy_type_ != "http" && item.proxy_type_ != "socks5"))) ||
                (item.hello_bytes_ && *item.hello_bytes_ &&
                 (*item.hello_bytes_ < 64 || *item.hello_bytes_ > 16384)))
                throw std::runtime_error("Invalid network summary");
            if ((!item.display_name_.empty() && !item.name_version_) ||
                (item.name_version_ && item.instance_id_.empty()) ||
                tx::normalizedTaskName(item.display_name_) != item.display_name_)
                throw std::runtime_error("Invalid task name fields");
            if ((!item.instance_id_.empty() && !tx::validTaskId(item.instance_id_)) ||
                (item.hidden_ && (item.instance_id_.empty() || active(item.state_) ||
                                  item.state_ == tx::TaskState::uncertain)))
                throw std::runtime_error("Invalid task management fields");
            const bool verified =
                item.peer_protocol_ == tx::PeerProtocol::grpc || item.verified_https_;
            const bool success = item.state_ == tx::TaskState::succeeded;
            const bool pull = item.pull_protocol_.has_value();
            if (item.compared_ &&
                (!pull || !active(item.state_) || !comparesExisting(item.conflict_) ||
                 *item.compared_ > (1ULL << 40)))
                throw std::runtime_error("Unexpected comparison progress");
            if (item.skipping_ &&
                (!pull || !active(item.state_) || !skipsExisting(item.conflict_) ||
                 item.skipping_->files_ > 1000000 || item.skipping_->bytes_ > (1ULL << 40)))
                throw std::runtime_error("Unexpected archive skip progress");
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
                 skipsExisting(item.conflict_) != r->skipped_.has_value() ||
                 (r->skipped_ && r->skipped_->policy_ != item.conflict_) ||
                 r->files_ != item.files_ || (!pull && item.received_ != r->files_)))
                throw std::runtime_error("Inconsistent task receipt");
        }

        // A partial history record can omit bytes already observed on the live connection.
        // Return true if the previous rate sample can no longer be used.
        auto checkUpdate(const TaskSnapshot& item, const TaskSnapshot& next) -> bool
        {
            using enum tx::TaskState;
            const bool reset = (next.restored_ || next.error_ == "HISTORY_UNAVAILABLE") &&
                               next.progress_incomplete_ &&
                               (next.state_ == stopped || next.state_ == uncertain);
            if (next.id_ != item.id_ || next.kind_ != item.kind_ ||
                next.created_ != item.created_ || next.peer_protocol_ != item.peer_protocol_ ||
                next.pull_protocol_ != item.pull_protocol_ ||
                next.verified_https_ != item.verified_https_ || next.conflict_ != item.conflict_ ||
                (!reset && next.transferred_ < item.transferred_) ||
                (next.state_ == queued && item.state_ != queued) ||
                (item.state_ == stopping && active(next.state_) && next.state_ != stopping) ||
                (next.restored_ && active(next.state_)))
                throw std::runtime_error("Inconsistent task update");
            checkReceipt(next);
            return reset;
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
            auto list() -> cobalt::task<tx::TaskList>;
            auto preparePeer(PeerArchiveOptions request, bool pull, std::string expected,
                             bool inspect) -> cobalt::task<tx::TaskRequest>;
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

    auto TransferTaskClient::setRate(tx::TaskRateRequest request) -> cobalt::task<TaskSnapshot>
    {
        auto& x = *impl_;
        x.begin();
        boost::scope::scope_exit release([&] { x.busy_ = false; });
        if (!x.features_.rate_limit_)
            throw std::runtime_error("Server does not support rate control");
        const auto& ref = request.task_;

        if (!tx::validTaskId(ref.id_) || !tx::validTaskId(ref.instance_id_) ||
            request.rate_ > tx::max_rate)
            throw std::invalid_argument("Invalid task rate change request");

        try
        {
            auto item = co_await x.channel_->setRate(request);
            checkReceipt(item);
            if (item.id_ != ref.id_ || item.instance_id_ != ref.instance_id_ ||
                item.limit_ != request.rate_ || item.limit_version_ < request.expected_version_ ||
                item.limit_version_ - request.expected_version_ > 1)
                throw std::runtime_error("Invalid rate change response");
            co_return item;
        }
        catch (const tx::TaskRefused&)
        {
            throw;
        }
        catch (const std::exception&)
        {
            throw UnconfirmedTask("Rate change unconfirmed. Check task status before retrying.");
        }
    }
    auto TransferTaskClient::rename(tx::RenameTaskRequest request) -> cobalt::task<TaskSnapshot>
    {
        auto& x = *impl_;
        x.begin();
        boost::scope::scope_exit release([&] { x.busy_ = false; });
        if (!x.features_.naming_)
            throw std::runtime_error("Server does not support task naming");
        const auto& ref = request.task_;
        auto name = tx::normalizedTaskName(request.display_name_);
        if (!tx::validTaskId(ref.id_) || !tx::validTaskId(ref.instance_id_) || !name)
            throw std::invalid_argument("Invalid task rename request");
        request.display_name_ = std::move(*name);
        try
        {
            auto item = co_await x.channel_->rename(request);
            checkReceipt(item);
            if (item.id_ != ref.id_ || item.instance_id_ != ref.instance_id_ ||
                item.display_name_ != request.display_name_ ||
                item.name_version_ < request.expected_version_ ||
                item.name_version_ - request.expected_version_ > 1)
                throw std::runtime_error("Invalid rename response");
            co_return item;
        }
        catch (const tx::TaskRefused&)
        {
            throw;
        }
        catch (const std::exception&)
        {
            throw UnconfirmedTask("Rename result unconfirmed. Check task status before retrying.");
        }
    }

    auto TransferTaskClient::managementLimit() const -> std::size_t
    {
        return std::min(tx::task_management_limit, impl_->features_.management_limit_);
    }

    auto TransferTaskClient::manage(tx::TaskManagementRequest request)
        -> cobalt::task<tx::TaskManagementResults>
    {
        auto& x = *impl_;
        x.begin();
        boost::scope::scope_exit release([&] { x.busy_ = false; });
        if (!tx::validManagement(request) || request.tasks_.size() > managementLimit())
            throw std::invalid_argument("Invalid or unsupported task management request");
        try
        {
            auto results = co_await x.channel_->manage(request);
            if (results.size() != request.tasks_.size())
                throw std::runtime_error("Incomplete management results");
            using enum tx::TaskManagementResult;
            using A = tx::TaskManagementAction;
            for (std::size_t i = 0; i < results.size(); ++i)
            {
                auto code = results[i].result_;
                if (results[i].task_ != request.tasks_[i] || code < stop_requested || code > busy ||
                    (code <= already_finished && request.action_ != A::stop) ||
                    ((code == hidden || code == already_hidden) && request.action_ != A::hide) ||
                    ((code == restored || code == already_visible) && request.action_ != A::show))
                    throw std::runtime_error("Invalid management response");
            }
            co_return results;
        }
        catch (const tx::TaskRefused&)
        {
            throw;
        }
        catch (const std::exception&)
        {
            throw UnconfirmedTask("Batch result unconfirmed. Check task list before retrying.");
        }
    }

    auto TransferTaskClient::list() -> cobalt::task<tx::TaskList>
    {
        auto& x = *impl_;
        x.begin();
        boost::scope::scope_exit release([&] { x.busy_ = false; });
        co_return co_await x.list();
    }

    auto TransferTaskClient::Impl::list() -> cobalt::task<tx::TaskList>
    {
        tx::TaskRequest request;
        auto items = co_await channel_->call(TaskAction::list, request);
        std::set<std::string_view> seen;
        for (const auto& item : items)
        {
            if (!tx::validTaskId(item.id_) || item.created_ <= 0 || !seen.emplace(item.id_).second)
                throw std::runtime_error("Invalid task list");
            checkReceipt(item);
        }
        co_return items;
    }

    auto TransferTaskClient::watchList(TaskListConsumer consume, WatchMode mode)
        -> cobalt::task<void>
    {
        auto& x = *impl_;
        x.begin();
        boost::scope::scope_exit release([&] { x.busy_ = false; });
        if (mode != WatchMode::poll)
        {
            bool supported = x.features_.task_list_websocket_;
            if (x.options_.protocol_ == Protocol::grpc)
            {
                auto http = service::http::taskChannel(x.options_, x.token_);
                auto features = co_await http->features();
                supported = features.task_list_websocket_;
            }
            if (!supported)
            {
                if (mode == WatchMode::wss)
                    throw std::runtime_error("Server does not support task list subscriptions");
                mode = WatchMode::poll;
            }
        }

        const auto stop = x.options_.stop_;
        auto ex = co_await cobalt::this_coro::executor;
        auto timer = std::make_shared<asio::steady_timer>(ex);
        std::stop_callback cancel(stop,
                                  [timer, ex] { asio::post(ex, [timer] { timer->cancel(); }); });
        auto pause = [&](unsigned seconds) -> cobalt::task<void>
        {
            if (stop.stop_requested())
                throw std::runtime_error("Task observation cancelled");
            timer->expires_after(std::chrono::seconds(seconds));
            co_await timer->async_wait(cobalt::use_op);
        };
        auto query = [&]() -> cobalt::task<tx::TaskList>
        {
            for (unsigned i = 0;; ++i)
            {
                try
                {
                    co_return co_await x.list();
                }
                catch (const tx::TaskUnavailable&)
                {
                    if (i >= 3)
                        throw;
                }
                catch (const boost::system::system_error& e)
                {
                    if (i >= 3 || !ws::interrupted(e.code()))
                        throw;
                }
                co_await pause(1U << i);
            }
        };

        unsigned retries{};
        std::unique_ptr<ws::TaskListObserver> observer;
        std::map<std::string, TaskSnapshot> known;
        std::optional<tx::TaskList> previous;
        while (!stop.stop_requested())
        {
            if (mode == WatchMode::poll)
            {
                auto current = co_await query();
                if (!previous || *previous != current)
                    consume(tx::taskChanges(previous ? &*previous : nullptr, current));
                previous = std::move(current);
                co_await pause(1);
                continue;
            }
            const bool connecting = !observer;
            std::optional<TaskListUpdate> update;
            try
            {
                if (connecting)
                {
                    observer = std::make_unique<ws::TaskListObserver>(ex, x.options_);
                    co_await observer->subscribe(x.token_);
                }
                update = co_await observer->next();
            }
            catch (const ws::TaskSequenceGap&)
            {
                // Discard the old baseline and recover from a complete list.
            }
            catch (const ws::UpgradeUnavailable&)
            {
                if (mode == WatchMode::wss)
                    throw;
                mode = WatchMode::poll;
            }
            catch (const boost::system::system_error& e)
            {
                if (stop.stop_requested() || !ws::interrupted(e.code()))
                    throw;
            }
            if (update)
            {
                if (update->snapshot_)
                    known.clear();
                for (const auto& item : update->upsert_)
                {
                    auto old = known.find(item.id_);
                    if (old != known.end() && old->second.created_ == item.created_ &&
                        old->second.instance_id_ == item.instance_id_)
                        checkUpdate(old->second, item);
                    else
                        checkReceipt(item);
                    known[item.id_] = item;
                }
                for (const auto& id : update->removed_)
                    known.erase(id);
                consume(*update);
                if (!connecting)
                    retries = 0;
                continue;
            }
            observer.reset();
            known.clear();
            // Only retry read-only operations. A fresh snapshot supersedes the previous stream.
            if (mode == WatchMode::poll)
                continue;
            if (retries >= 3)
            {
                if (mode == WatchMode::wss)
                    throw std::runtime_error("Cannot restore WSS task list observation");
                mode = WatchMode::poll;
                continue;
            }
            auto current = co_await query();
            consume(tx::taskChanges(nullptr, current));
            co_await pause(1U << retries);
            ++retries;
        }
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

    auto TransferTaskClient::watch(TaskSnapshot item, TaskConsumer consume, WatchMode mode)
        -> cobalt::task<TaskSnapshot>
    {
        auto& x = *impl_;
        x.begin();
        boost::scope::scope_exit release([&] { x.busy_ = false; });
        if (!tx::validTaskId(item.id_) || item.created_ <= 0)
            throw std::invalid_argument("Invalid task reference");
        checkReceipt(item);
        const auto stop = x.options_.stop_;
        auto ex = co_await cobalt::this_coro::executor;
        auto timer = std::make_shared<asio::steady_timer>(ex);
        std::stop_callback cancel(stop,
                                  [timer, ex] { asio::post(ex, [timer] { timer->cancel(); }); });
        tx::TaskRequest request;
        request.id_ = item.id_;
        std::unique_ptr<ws::TaskObserver> observer;
        auto pause = [&](unsigned seconds) -> cobalt::task<void>
        {
            if (stop.stop_requested())
                throw std::runtime_error("Task observation cancelled");
            timer->expires_after(std::chrono::seconds(seconds));
            co_await timer->async_wait(cobalt::use_op);
        };
        // A dropped WSS connection may also leave the idle HTTPS control connection stale.
        // Only retry status reads. A rejected login or malformed response is final.
        auto recheck = [&]() -> cobalt::task<TaskSnapshot>
        {
            for (unsigned i = 0;; ++i)
            {
                if (stop.stop_requested())
                    throw std::runtime_error("Task observation cancelled");
                try
                {
                    co_return co_await x.single(TaskAction::status, request);
                }
                catch (const tx::TaskUnavailable&)
                {
                    if (i >= 3)
                        throw;
                }
                catch (const boost::system::system_error& e)
                {
                    if (i >= 3 || !ws::interrupted(e.code()))
                        throw;
                }
                co_await pause(1U << i);
            }
        };
        auto accept = [&](TaskSnapshot next, bool baseline)
        {
            const bool reset = checkUpdate(item, next);
            item = std::move(next);
            consume(item, reset || baseline);
        };

        consume(item, true);
        unsigned retries{};
        while (active(item.state_))
        {
            if (mode == WatchMode::poll)
            {
                co_await pause(1);
                accept(co_await x.single(TaskAction::status, request), false);
                continue;
            }
            if (stop.stop_requested())
                throw std::runtime_error("Task observation cancelled");
            const bool connecting = !observer;
            if (connecting)
                observer = std::make_unique<ws::TaskObserver>(ex, x.options_);
            std::optional<TaskSnapshot> next;
            try
            {
                if (connecting)
                    co_await observer->subscribe(x.token_, item);
                next = co_await observer->next();
            }
            catch (const ws::UpgradeUnavailable&)
            {
                if (mode != WatchMode::automatic)
                    throw;
                mode = WatchMode::poll;
            }
            catch (const boost::system::system_error& e)
            {
                if (stop.stop_requested() || !ws::interrupted(e.code()))
                    throw;
            }
            if (next)
            {
                accept(std::move(*next), connecting && retries != 0);
                // A peer sending one snapshot and immediately disconnecting is still unstable.
                if (!connecting)
                    retries = 0;
                continue;
            }

            observer.reset();
            accept(co_await recheck(), true);
            if (!active(item.state_) || mode == WatchMode::poll)
                continue;
            if (retries < 3)
            {
                co_await pause(1U << retries);
                ++retries;
            }
            else if (mode == WatchMode::automatic)
                mode = WatchMode::poll;
            else
                throw std::runtime_error("Cannot restore WSS task observation");
        }
        if (observer)
        {
            // A complete, validated terminal snapshot is independent of the close handshake.
            try
            {
                co_await observer->close();
            }
            catch (const boost::system::system_error&)
            {
            }
        }
        co_return item;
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
            in.hello_bytes_ = proxy.hello_bytes_;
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
        auto name = tx::normalizedTaskName(request.display_name_);
        if (!name)
            throw std::invalid_argument("Invalid task name");
        if (request.limit_ && !features_.rate_limit_)
            throw std::runtime_error("Executor lacks task rate control");
        if (!name->empty() && !features_.naming_)
            throw std::runtime_error("Server does not support task naming");
        request.display_name_ = std::move(*name);
        request.id_ = identifier();
        auto matches = [&](const TaskSnapshot& item)
        {
            return (!request.limit_ || item.limit_ == *request.limit_) &&
                   item.kind_ == request.kind_ &&
                   item.verified_https_ == request.verified_https_port_.has_value() &&
                   item.pull_protocol_.has_value() == request.pull_port_.has_value() &&
                   item.pull_protocol_.value_or(item.peer_protocol_.value_or(
                       tx::PeerProtocol::https)) == request.peer_protocol_ &&
                   (!item.pull_protocol_ || !item.receipt_ ||
                    (item.digest_verified_ == !request.expected_.empty() &&
                     (!item.digest_verified_ || item.receipt_->digest_ == request.expected_))) &&
                   item.conflict_ == request.conflict_;
        };
        if (options_.progress_)
            options_.progress_(Progress{.phase_ = "submitting", .task_ = request.id_});
        try
        {
            auto item = co_await single(TaskAction::start, request);
            if (matches(item) && item.state_ == tx::TaskState::queued &&
                item.display_name_ == request.display_name_)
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
                if (matches(item) &&
                    (item.display_name_ == request.display_name_ || item.name_version_ > 1))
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
        in.display_name_ = std::move(request.display_name_);
        in.limit_ = request.limit_;
        setProxy(in, std::move(request.proxy_));
        if (in.hello_bytes_ && !x.features_.outbound_)
            throw std::runtime_error("Executor lacks outbound options");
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
        if (!item.proxy_type_.empty() && peer.proxy_.type_.empty())
            throw std::invalid_argument("Specify the proxy for receipt verification");
        if (!peer.proxy_.hello_bytes_)
            peer.proxy_.hello_bytes_ = item.hello_bytes_;
        setProxy(in, std::move(peer.proxy_));
        if (in.hello_bytes_ || !in.proxy_type_.empty())
        {
            if (!x.features_.outbound_)
                throw std::runtime_error("Executor lacks outbound options");
            in.token_ =
                co_await service::http::loginTaskPeer(x.options_, x.token_, in, peer.password_);
        }
        else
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

    auto TransferTaskClient::inspectExtraction(ExtractionOptions request)
        -> cobalt::task<tx::PreflightReport>
    {
        auto& x = *impl_;
        x.begin();
        boost::scope::scope_exit release([&] { x.busy_ = false; });
        tx::TaskRequest in;
        in.source_ = std::move(request.source_);
        in.destination_ = std::move(request.directory_);
        co_return co_await controlledPreflight(
            x.options_, x.token_, in.kind_ == tx::TaskKind::batch_upload ? "upload" : "extract",
            [&](const std::string& id) { return x.channel_->preflight(in, id); });
    }
    auto TransferTaskClient::inspectArchive(PeerArchiveOptions request, bool pull,
                                            std::string expected)
        -> cobalt::task<tx::PreflightReport>
    {
        auto& x = *impl_;
        x.begin();
        boost::scope::scope_exit release([&] { x.busy_ = false; });
        auto in = co_await x.preparePeer(std::move(request), pull, std::move(expected), true);
        in.compare_content_ = x.options_.compare_content_;
        if (in.compare_content_ &&
            (!comparesExisting(in.conflict_) || in.java_compatible_ ||
             (!pull && in.peer_protocol_ != tx::PeerProtocol::grpc && !in.verified_https_port_)))
            throw std::invalid_argument("Content comparison requires verified peer");
        auto report = co_await controlledPreflight(
            x.options_, x.token_, in.kind_ == tx::TaskKind::batch_upload ? "upload" : "extract",
            [&](const std::string& id) { return x.channel_->preflight(in, id); });
        if (in.incremental_)
        {
            if (!report.errors_ && !report.incomplete_ &&
                (!report.delta_ || report.delta_->block_ != in.delta_))
                throw std::runtime_error("Preflight not acknowledged");
            co_return report;
        }
        if (in.compare_content_ && !report.content_ && report.incomplete_)
            co_return report;
        if (report.content_.has_value() != in.compare_content_ || !report.batch_token_.empty())
            throw std::runtime_error("Unconfirmed content comparison");
        if (report.comparison_.has_value() != comparesExisting(in.conflict_) ||
            (report.comparison_ && report.comparison_->policy_ != in.conflict_))
            throw std::runtime_error("Unconfirmed conflict policy");
        if (report.estimated_skipped_.has_value() !=
            (in.conflict_ == utils::compression::ArchiveConflictPolicy::skip))
            throw std::runtime_error("Archive conflict policy not acknowledged");
        co_return report;
    }
    auto TransferTaskClient::startPeer(PeerArchiveOptions request, bool pull, std::string expected)
        -> cobalt::task<TaskSnapshot>
    {
        auto& x = *impl_;
        x.begin();
        boost::scope::scope_exit release([&] { x.busy_ = false; });
        auto in = co_await x.preparePeer(std::move(request), pull, std::move(expected), false);
        co_return co_await x.start(in);
    }
    auto TransferTaskClient::Impl::preparePeer(PeerArchiveOptions request, bool pull,
                                               std::string expected, bool inspect)
        -> cobalt::task<tx::TaskRequest>
    {
        if (pull && (!features_.pull_ || !features_.extract_))
            throw std::runtime_error("Server does not support background archive pull");
        if (!pull && !features_.upload_)
            throw std::runtime_error("Server does not support background upload");
        if (request.sources_.empty() || request.directory_.empty() || request.username_.empty() ||
            request.username_.find_first_of("\r\n") != std::string::npos)
            throw std::invalid_argument("Missing remote paths or invalid peer account");
        ClientOptions peer;
        peer.server_ = std::move(request.peer_);
        validateOptions(peer);
        tx::TaskRequest in;
        in.kind_ = pull ? tx::TaskKind::download_and_extract : tx::TaskKind::batch_upload;
        in.incremental_ = request.incremental_;
        in.resume_ = request.resume_;
        in.previous_task_ = request.previous_task_;
        in.delta_ = request.delta_;
        if (in.incremental_ && (!comparesExisting(request.conflict_) || request.java_compatible_ ||
                                (!pull && !request.verified_https_ &&
                                 request.peer_protocol_ != tx::PeerProtocol::grpc)))
            throw std::invalid_argument("Invalid incremental mode");
        in.paths_ = std::move(request.sources_);
        in.base_path_ = std::move(request.base_path_);
        in.links_ = request.links_;
        in.destination_ = std::move(request.directory_);
        in.display_name_ = std::move(request.display_name_);
        in.limit_ = request.limit_;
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
                request.peer_grpc_port_)
                throw std::invalid_argument("Verified HTTPS upload requires an HTTPS target");
            if (!features_.verified_https_upload_)
                throw std::runtime_error("Server does not support verified HTTPS upload");
            const auto url = boost::urls::parse_uri(peer.server_).value();
            in.host_ = url.encoded_host();
            in.verified_https_port_ = url.has_port() ? url.port_number() : 443;
            in.conflict_ = request.conflict_;
        }
        else if (pull)
        {
            if ((!expected.empty() && expected.size() != 32))
                throw std::invalid_argument("Invalid archive pull options");
            if (request.peer_protocol_ == tx::PeerProtocol::grpc && !features_.grpc_pull_)
                throw std::runtime_error("Server does not support background gRPC pull");
            if ((request.peer_protocol_ == tx::PeerProtocol::grpc) !=
                (request.peer_grpc_port_ != 0))
                throw std::invalid_argument("Check peer protocol and port");
            const auto url = boost::urls::parse_uri(peer.server_).value();
            in.peer_protocol_ = request.peer_protocol_;
            in.host_ = url.encoded_host();
            in.pull_port_ = request.peer_grpc_port_ ? request.peer_grpc_port_
                                                    : (url.has_port() ? url.port_number() : 443);
            in.conflict_ = request.conflict_;
            in.expected_ = std::move(expected);
        }
        else if (request.peer_protocol_ == tx::PeerProtocol::grpc)
        {
            if (!features_.grpc_upload_)
                throw std::runtime_error("Server does not support background gRPC upload");
            if (!request.peer_grpc_port_)
                throw std::invalid_argument("Expected gRPC peer with a port");
            in.peer_protocol_ = request.peer_protocol_;
            in.peer_grpc_port_ = request.peer_grpc_port_;
            in.conflict_ = request.conflict_;
        }
        else if (request.peer_grpc_port_ ||
                 request.conflict_ != utils::compression::ArchiveConflictPolicy::error)
            throw std::invalid_argument("Invalid HTTPS peer options");
        const auto* profile = utils::compression::findProfile(request.method_, request.codec_);
        if (!profile)
            throw std::invalid_argument("Unknown archive format");
        in.method_ = profile->method_;
        in.codec_ = profile->codec_;
        if (in.java_compatible_ && !tx::isJavaArchive(in.method_, in.codec_))
            throw std::invalid_argument("Unsupported Java archive format");
        in.level_ = request.level_.value_or(profile->default_level_);
        if (!std::ranges::any_of(features_.profiles_,
                                 [&](const auto& p)
                                 {
                                     return p.method_ == in.method_ && p.codec_ == in.codec_ &&
                                            in.level_ >= p.min_ && in.level_ <= p.max_;
                                 }))
            throw std::invalid_argument("Archive format or level unsupported by executing server");
        if ((in.conflict_ == utils::compression::ArchiveConflictPolicy::skip_identical &&
             !features_.skip_identical_) ||
            (in.conflict_ == utils::compression::ArchiveConflictPolicy::overwrite_if_different &&
             !features_.overwrite_if_different_))
            throw std::invalid_argument("Unsupported comparison policy");
        if (skipsExisting(in.conflict_) && !(pull ? features_.skip_pull_ : features_.skip_push_))
            throw std::invalid_argument("Peer task does not support skipping existing files");
        if (in.links_ != utils::compression::ArchiveLinks::off &&
            !(pull ? features_.linked_pull_ : features_.linked_push_))
            throw std::runtime_error("Executing server does not support linked archive tasks");
        if (in.base_path_ && !features_.archive_tree_)
            throw std::runtime_error("Executing server does not support relative archive tasks");
        if (!in.validArchiveTree())
            throw std::invalid_argument("Invalid archive selection or unsupported transfer mode");
        const bool routed = in.hello_bytes_ || !in.proxy_type_.empty();
        const bool checked =
            pull || request.verified_https_ || in.peer_protocol_ == tx::PeerProtocol::grpc;
        if ((in.hello_bytes_ || (routed && checked)) && !features_.outbound_)
            throw std::runtime_error("Executor lacks outbound options");
        if (inspect && (in.java_compatible_ || (routed && !checked)))
            in.token_.clear();
        else if (routed && (features_.outbound_ || in.proxy_type_ == "socks5"))
        {
            auto host = in.host_;
            in.host_ = boost::urls::parse_uri(peer.server_).value().encoded_authority();
            in.token_ =
                co_await service::http::loginTaskPeer(options_, token_, in, request.password_);
            in.host_ = std::move(host);
        }
        else if (pull || request.verified_https_)
        {
            peer.username_ = in.username_;
            peer.trust_ = options_.trust_;
            peer.stop_ = options_.stop_;
            in.token_ = co_await service::http::login(peer, request.password_);
        }
        else
            in.token_ =
                co_await service::http::loginTaskPeer(options_, token_, in, request.password_);
        request.password_.clear();
        if (!pull && in.peer_protocol_ == tx::PeerProtocol::grpc)
            in.host_ = boost::urls::parse_uri(peer.server_).value().encoded_host();
        co_return in;
    }
} // namespace netdisk::client
