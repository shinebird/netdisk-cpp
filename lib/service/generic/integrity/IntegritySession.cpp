#include "netdisk-cpp/service/generic/integrity/IntegritySession.hpp"
#include "netdisk-cpp/service/generic/transfer/PreflightSession.hpp"

#include <algorithm>

namespace netdisk::service::integrity
{
    using namespace std::chrono_literals;
    void Session::finish(std::string_view state, std::string_view result)
    {
        info_.state_ = state;
        info_.result_ = result;
        ++info_.sequence_;
        pending_.reset();
        permit_.reset();
        expires_ = Clock::now() + 30s;
    }
    auto Session::status(bool extend) -> Progress
    {
        std::lock_guard lock(mutex_);
        if (extend && pending_)
            expires_ = std::min(renew_until_, Clock::now() + 120s);
        return info_;
    }
    void Session::cancel()
    {
        {
            std::lock_guard lock(mutex_);
            if (info_.terminal())
                return;
            if (info_.state_ == "RESERVED" || pending_)
                finish("CANCELLED", {});
            else
            {
                info_.state_ = "CANCELLING";
                ++info_.sequence_;
            }
        }
        stop_.request_stop();
    }
    void Registry::purge()
    {
        auto now = Clock::now();
        std::erase_if(sessions_,
                      [&](auto& item)
                      {
                          auto& s = *item.second;
                          std::lock_guard guard(s.mutex_);
                          if (s.expires_ > now)
                              return false;
                          if (s.pending_)
                              s.finish("CANCELLED", {});
                          else if (s.info_.state_ == "RESERVED" || s.info_.terminal())
                              return true;
                          return false;
                      });
    }
    void Registry::cleanup()
    {
        std::lock_guard guard(mutex_);
        purge();
    }
    void Registry::drain()
    {
        std::lock_guard guard(mutex_);
        draining_ = true;
        for (auto& [_, session] : sessions_)
            session->cancel();
    }
    auto Registry::open(std::int64_t owner) -> Progress
    {
        auto s = std::make_shared<Session>();
        s->info_.id_ = token();
        std::lock_guard guard(mutex_);
        purge();
        unsigned mine{}, total{};
        for (auto& [key, current] : sessions_)
            if (current->status().state_ == "RESERVED")
            {
                ++total;
                if (key.first == owner)
                    ++mine;
            }
        if (draining_ || mine >= 2 || total >= 64 || sessions_.size() >= 4096 ||
            !sessions_.emplace(std::make_pair(owner, s->info_.id_), s).second)
            throw work::WorkException(work::WorkError::busy);
        return s->info_;
    }
    auto Registry::find(std::int64_t owner, const std::string& id) -> std::shared_ptr<Session>
    {
        require(id.size() == 32 && id.find_first_not_of("0123456789abcdef") == id.npos);
        std::lock_guard guard(mutex_);
        purge();
        auto pos = sessions_.find({owner, id});
        if (pos == sessions_.end())
            throw transfer::SessionError(true);
        return pos->second;
    }
    Run::Run(Registry& registry, transfer::PreflightBudget& budget, work::WorkManager& workers,
             std::int64_t owner, const std::string& id, std::stop_token parent,
             const Selection* selection)
        : session_(registry.find(owner, id)), digest_(selection != nullptr),
          context_{workers, session_->stop_.get_token(),
                   [this](std::string_view phase, const Counts& counts)
                   {
                       std::lock_guard guard(session_->mutex_);
                       auto& info = session_->info_;
                       static_cast<Counts&>(info) = counts;
                       info.phase_ = phase;
                       ++info.sequence_;
                   }}
    {
        auto& s = *session_;
        {
            std::lock_guard guard(s.mutex_);
            if (selection)
            {
                if (!s.pending_ || s.manifest_ != selection->token_ || selection->id_ != id)
                    throw transfer::SessionError(false);
                tree_ = std::move(s.pending_);
                static_cast<Counts&>(context_.report_) = s.info_;
            }
            else
            {
                if (s.info_.state_ != "RESERVED")
                    throw transfer::SessionError(false);
                s.permit_.emplace(budget, owner);
                s.info_.state_ = "RUNNING";
            }
            ++s.info_.sequence_;
        }
        try
        {
            cancel_.emplace(parent, [session = session_] { session->cancel(); });
            if (selection)
                tree_->select(selection->bits_);
        }
        catch (...)
        {
            std::lock_guard guard(s.mutex_);
            s.finish("FAILED", {});
            throw;
        }
    }
    Run::~Run()
    {
        if (finished_)
            return;
        std::lock_guard guard(session_->mutex_);
        session_->finish(context_.stop_.stop_requested() ? "CANCELLED" : "FAILED", {});
    }
    auto Run::start(const std::string& root) -> cobalt::task<void>
    {
        if (digest_)
        {
            for (auto& f : tree_->files_)
                if (f.selected_)
                    ++context_.report_.candidate_files_;
            context_.update("HASHING");
            co_return;
        }
        require(!root.empty() && root.size() <= 32768 && !root.contains('\0'));
        session_->manifest_ = token();
        tree_ = std::make_unique<Tree>(true);
        co_await scan(context_, *tree_, root);
    }
    auto Run::next() -> cobalt::task<Batch>
    {
        check(context_.stop_);
        Batch b{session_->info_.id_, session_->manifest_, sequence_++};
        if (digest_)
        {
            co_await hash(context_, *tree_, next_, &b);
            if (next_ == tree_->files_.size())
                co_await recheck(context_, *tree_);
        }
        else
        {
            std::size_t bytes = 512;
            while (next_ < tree_->files_.size() && b.entries_.size() < batch_count)
            {
                auto& file = tree_->files_[next_];
                bytes += 256 + 6 * (file.name_.size() + file.target_.size());
                if (bytes > batch_bytes)
                    break;
                b.entries_.push_back(file);
                ++next_;
            }
        }
        if (next_ == tree_->files_.size())
        {
            b.count_ = digest_ ? context_.report_.compared_files_ : next_;
            b.error_ = tree_->error_;
            b.last_ = true;
        }
        co_return b;
    }
    void Run::complete(bool stream)
    {
        std::lock_guard guard(session_->mutex_);
        auto& s = *session_;
        check(context_.stop_);
        if (s.info_.state_ != "RUNNING")
            throw transfer::SessionError(false);
        static_cast<Counts&>(s.info_) = context_.report_;
        if (stream && !digest_)
        {
            s.pending_ = std::move(tree_);
            s.expires_ = Clock::now() + 120s;
            s.renew_until_ = Clock::now() + 10min;
            s.info_.phase_ = "SELECTING";
            ++s.info_.sequence_;
        }
        else
            s.finish("COMPLETED", stream ? std::string_view{} : context_.report_.result());
        finished_ = true;
    }
} // namespace netdisk::service::integrity
