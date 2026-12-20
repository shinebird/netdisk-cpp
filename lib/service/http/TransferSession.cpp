#include "netdisk-cpp/service/http/TransferSession.hpp"

#include <map>

#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/strand.hpp>
#include <boost/cobalt.hpp>

namespace netdisk::service::http
{
    namespace asio = boost::asio;
    namespace cobalt = boost::cobalt;
    namespace
    {
        class Sessions : public asio::execution_context::service
        {
            public:
                static inline asio::execution_context::id id;
                explicit Sessions(asio::execution_context& owner)
                    : service(owner),
                      strand_(asio::make_strand(static_cast<asio::io_context&>(owner)))
                {
                }
                bool draining_{};
                void shutdown() override { entries_.clear(); }
                asio::strand<asio::io_context::executor_type> strand_;
                std::map<std::tuple<TransferKind, std::int64_t, std::int64_t>,
                         std::weak_ptr<TransferSession>>
                    entries_;
        };
    } // namespace
    void stopTransfers(asio::io_context& context)
    {
        auto& registry = asio::use_service<Sessions>(context);
        asio::post(registry.strand_,
                   [&registry]
                   {
                       registry.draining_ = true;
                       for (auto& entry : registry.entries_)
                           if (auto session = entry.second.lock())
                               session->stop_.request_stop();
                   });
    }

    auto transferSession(TransferKind kind, std::int64_t owner, std::int64_t id, bool create)
        -> cobalt::task<std::shared_ptr<TransferSession>>
    {
        auto executor = co_await cobalt::this_coro::executor;
        auto& registry =
            asio::use_service<Sessions>(asio::query(executor, asio::execution::context));
        auto find = [&registry, kind, owner, id, create]() -> std::shared_ptr<TransferSession>
        {
            if (create && registry.draining_)
                return {};
            auto& entries = registry.entries_;
            auto it = entries.find({kind, owner, id});
            if (it != entries.end())
            {
                if (auto existing = it->second.lock(); existing && (!create || existing->running_))
                    return create ? nullptr : existing;
            }
            if (!create)
                return {};
            std::erase_if(entries, [](const auto& item) { return item.second.expired(); });
            auto session = std::make_shared<TransferSession>();
            session->running_ = true;
            entries[{kind, owner, id}] = session;
            return session;
        };
        co_return co_await asio::post(std::move(find), registry.strand_, cobalt::use_op);
    }
    auto transferSnapshot(TransferKind kind, std::int64_t owner, std::int64_t id)
        -> cobalt::task<TransferSnapshot>
    {
        auto executor = co_await cobalt::this_coro::executor;
        auto& registry =
            asio::use_service<Sessions>(asio::query(executor, asio::execution::context));
        auto sample = [&registry, kind, owner, id]
        {
            TransferSnapshot result;
            if (auto it = registry.entries_.find({kind, owner, id}); it != registry.entries_.end())
            {
                if (auto session = it->second.lock())
                {
                    session->file_.read(result.file_);
                    result.total_ = session->total_.load();
                    result.count_ = session->count_.load();
                    result.received_ = session->received_.load();
                }
            }
            return result;
        };
        co_return co_await asio::post(std::move(sample), registry.strand_, cobalt::use_op);
    }

} // namespace netdisk::service::http
