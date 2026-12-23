#include "netdisk-cpp/service/generic/transfer/PreflightSession.hpp"
#include "netdisk-cpp/core/work/WorkManager.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/cobalt.hpp>

#include <openssl/rand.h>

namespace netdisk::service::transfer
{
    namespace work = core::work;
    auto PreflightProgress::terminal() const -> bool
    {
        return state_ == "CANCELLED" || state_ == "COMPLETED" || state_ == "FAILED";
    }
    auto PreflightSession::snapshot() const -> PreflightProgress
    {
        std::lock_guard guard(mutex_);
        auto snapshot = data_;
        // Peer snapshots are cumulative. Count each byte exactly once when the batch arrives.
        snapshot.source_hashed_bytes_ = std::max(snapshot.source_hashed_bytes_, live_source_);
        snapshot.destination_hashed_bytes_ =
            std::max(snapshot.destination_hashed_bytes_, live_destination_);
        return snapshot;
    }
    void PreflightSession::update(std::string_view phase, const PreflightReport* r)
    {
        auto& d = data_;
        ++d.sequence_;
        d.phase_ = phase;
        if (!r)
            return;
        d.enumerated_ = std::max(d.enumerated_, r->scanned_);
        d.scanned_ = r->scanned_;
        d.files_ = r->files_;
        d.directories_ = r->directories_;
        d.hard_ = r->hard_;
        d.symbolic_ = r->symbolic_;
        d.logical_ = r->logical_;
        d.payload_ = r->payload_;
        d.errors_ = r->errors_;
        d.warnings_ = r->warnings_;
    }
    void PreflightSession::combineIssues()
    {
        auto sum = [](std::uint64_t a, std::uint64_t b)
        {
            if (a > std::numeric_limits<std::uint64_t>::max() - b)
                throw std::overflow_error("Preflight count overflow");
            return a + b;
        };
        data_.errors_ = sum(source_errors_, destination_errors_);
        data_.warnings_ = sum(source_warnings_, destination_warnings_);
    }
    void PreflightSession::planning(bool resolving, std::size_t count)
    {
        {
            std::lock_guard guard(mutex_);
            if (data_.terminal())
                return;
            data_.enumerated_ = count;
            update(resolving ? "resolving_links" : "indexing_links");
        }
        if (sink_)
            sink_(snapshot());
    }
    void PreflightSession::scan(const PreflightReport& report)
    {
        {
            std::lock_guard guard(mutex_);
            if (data_.terminal())
                return;
            update("enumerating", &report);
            source_errors_ = report.errors_;
            source_warnings_ = report.warnings_;
            combineIssues();
        }
        if (sink_)
            sink_(snapshot());
    }
    void PreflightSession::checking(std::size_t count, const PreflightReport& destination)
    {
        {
            std::lock_guard guard(mutex_);
            if (data_.terminal())
                return;
            data_.checked_ += count;
            // The destination has already merged and deduplicated every completed batch.
            destination_errors_ = destination.errors_;
            destination_warnings_ = destination.warnings_;
            combineIssues();
            update("checking_destination");
        }
        if (sink_)
            sink_(snapshot());
    }
    void PreflightSession::remote(const PreflightProgress& p)
    {
        {
            std::lock_guard guard(mutex_);
            if (data_.terminal())
                return;
            auto& d = data_;
            if (sink_)
            {
                // A native receiver follows the source session. A server keeps its own ID.
                d.id_ = p.id_;
                d.kind_ = p.kind_;
            }
            if (p.source_hashed_bytes_ <= d.candidate_bytes_)
                live_source_ = std::max(live_source_, p.source_hashed_bytes_);
            d.enumerated_ = p.enumerated_;
            d.scanned_ = p.scanned_;
            d.files_ = p.files_;
            d.directories_ = p.directories_;
            d.hard_ = p.hard_;
            d.symbolic_ = p.symbolic_;
            d.logical_ = p.logical_;
            d.payload_ = p.payload_;
            source_errors_ = p.errors_;
            source_warnings_ = p.warnings_;
            combineIssues();
            update(p.phase_);
        }
        if (sink_)
            sink_(snapshot());
    }
    void PreflightSession::destinationProgress(std::uint64_t base, std::uint64_t bytes)
    {
        {
            std::lock_guard guard(mutex_);
            if (data_.terminal() || base > data_.candidate_bytes_ ||
                bytes > data_.candidate_bytes_ - base ||
                base + bytes <= std::max(data_.destination_hashed_bytes_, live_destination_))
                return;
            live_destination_ = base + bytes;
            update("hashing_destination");
        }
        if (sink_)
            sink_(snapshot());
    }
    void PreflightSession::unconfirmed()
    {
        {
            std::lock_guard guard(mutex_);
            if (data_.terminal())
                return;
            data_.remote_unconfirmed_ = true;
            ++data_.sequence_;
        }
        if (sink_)
            sink_(snapshot());
    }

    namespace
    {
        auto batchKey() -> std::string
        {
            std::string b(16, '\0');
            if (RAND_bytes(reinterpret_cast<unsigned char*>(b.data()), 16) != 1)
                throw std::runtime_error("Cannot create batch token");
            return hex(b);
        }
    } // namespace
    void PreflightSession::content(std::string_view phase, std::uint64_t files, std::uint64_t bytes,
                                   std::uint64_t source, std::uint64_t destination,
                                   std::uint64_t compared)
    {
        {
            std::lock_guard guard(mutex_);
            if (data_.terminal())
                return;
            update(phase);
            data_.candidate_files_ += files;
            data_.candidate_bytes_ += bytes;
            data_.source_hashed_bytes_ += source;
            data_.destination_hashed_bytes_ += destination;
            data_.compared_files_ += compared;
        }
        if (sink_)
            sink_(snapshot());
    }
    auto PreflightSession::offer(const Manifest& entries) -> std::string
    {
        std::lock_guard guard(mutex_);
        if (data_.id_.empty() || !offer_.empty())
            throw SessionError(false);
        allowed_.clear();
        for (std::uint32_t i = 0; i < entries.size(); ++i)
            if (entries[i].local_)
                allowed_.push_back(i);
        update("selecting_candidates");
        return offer_ = batchKey();
    }
    void PreflightSession::select(const std::string& token, Indexes indexes)
    {
        std::lock_guard guard(mutex_);
        if (token.empty() || token != offer_ || data_.kind_ != "source" ||
            data_.state_ != "RUNNING" || selected_)
            throw SessionError(false);
        if (indexes.size() > manifest_batch || !std::ranges::is_sorted(indexes) ||
            !std::ranges::includes(allowed_, indexes))
            throw std::invalid_argument("Invalid selection");
        selected_ = std::move(indexes);
        if (wake_)
            wake_();
    }
    auto PreflightSession::selection() -> boost::cobalt::task<Indexes>
    {

        auto ex = co_await boost::cobalt::this_coro::executor;
        auto timer = std::make_shared<boost::asio::steady_timer>(ex, std::chrono::seconds(120));
        auto signal = [ex, weak = std::weak_ptr(timer)]
        {
            boost::asio::post(ex,
                              [weak]
                              {
                                  if (auto t = weak.lock())
                                      t->expires_at(Clock::now());
                              });
        };
        bool wait{};
        {
            std::lock_guard guard(mutex_);
            wait = !selected_;
            if (wait)
                wake_ = signal;
        }
        if (wait)
        {
            std::stop_callback cancel(stop_.get_token(), signal);
            auto [ec] = co_await timer->async_wait(boost::asio::as_tuple(boost::cobalt::use_op));
            if (ec && ec != boost::asio::error::operation_aborted)
                throw boost::system::system_error(ec);
        }
        Indexes result;
        {
            std::lock_guard guard(mutex_);
            wake_ = {};
            if (stop_.stop_requested() || !selected_)
                throw work::WorkException(work::WorkError::cancelled);
            result = std::move(*selected_);
            selected_.reset();
            offer_.clear();
        }
        co_return result;
    }
    void PreflightSession::touch()
    {
        std::lock_guard guard(mutex_);
        if (pending_)
            expires_ = Clock::now() + std::chrono::seconds(120);
    }
    auto PreflightRun::park(std::unique_ptr<ContentProbe> probe) -> PreflightReport
    {
        auto& s = *session_;
        std::lock_guard guard(s.mutex_);
        if (s.data_.state_ != "RUNNING" || s.data_.id_.empty() || s.pending_)
            throw SessionError(false);
        probe->report_.batch_token_ = batchKey();
        auto result = probe->report_;
        s.pending_ = std::move(probe);
        s.expires_ = PreflightSession::Clock::now() + std::chrono::seconds(120);
        parked_ = true;
        return result;
    }
    void PreflightSession::cancel()
    {
        {
            std::lock_guard guard(mutex_);
            if (data_.terminal() || data_.state_ == "CANCELLING")
                return;
            if (data_.state_ == "RESERVED" || pending_)
            {
                pending_.reset();
                permit_.reset();
                data_.state_ = "CANCELLED";
                expires_ = Clock::now() + std::chrono::seconds(30);
            }
            else
                data_.state_ = "CANCELLING";
            ++data_.sequence_;
        }
        // Stop callbacks can synchronously re-enter the transport.
        stop_.request_stop();
    }
    auto PreflightSession::finish(std::string_view state, const PreflightReport* report) -> bool
    {
        std::lock_guard guard(mutex_);
        if (data_.terminal())
            return false;
        permit_.reset();
        const bool cancelled = data_.state_ == "CANCELLING";
        data_.state_ = cancelled ? "CANCELLED" : state;
        update("finalizing", cancelled ? nullptr : report);
        expires_ = Clock::now() + std::chrono::seconds(30);
        return !cancelled;
    }
    void PreflightRegistry::purge()
    {
        const auto now = PreflightSession::Clock::now();
        std::vector<std::pair<PreflightSession::Clock::time_point, std::string>> finished;
        std::erase_if(sessions_,
                      [&](const auto& pair)
                      {
                          auto& s = *pair.second.session_;
                          std::lock_guard guard(s.mutex_);
                          if (s.expires_ <= now)
                          {
                              // A WSS subscriber can still own the expired session.
                              if (s.pending_)
                              {
                                  s.pending_.reset();
                                  s.permit_.reset();
                                  s.data_.state_ = "FAILED";
                                  s.update("finalizing");
                              }
                              return true;
                          }
                          if (s.data_.terminal())
                              finished.emplace_back(s.expires_, pair.first);
                          return false;
                      });
        if (finished.size() > 256)
        {
            std::ranges::sort(finished);
            for (std::size_t i = 0; i < finished.size() - 256; ++i)
                sessions_.erase(finished[i].second);
        }
    }
    auto PreflightRegistry::open(std::int64_t owner, std::string_view kind) -> PreflightProgress
    {
        if (kind != "source" && kind != "destination" && kind != "upload" && kind != "extract")
            throw std::invalid_argument("Unknown preflight kind");
        auto session = std::make_shared<PreflightSession>();
        auto& d = session->data_;
        d.kind_ = kind;
        std::string bytes(16, '\0');
        if (RAND_bytes(reinterpret_cast<unsigned char*>(bytes.data()), 16) != 1)
            throw std::runtime_error("Cannot create preflight");
        d.id_ = hex(bytes);
        std::lock_guard guard(mutex_);
        purge();
        unsigned total{}, mine{};
        for (auto& [_, entry] : sessions_)
        {
            std::lock_guard lock(entry.session_->mutex_);
            if (entry.session_->data_.state_ != "RESERVED")
                continue;
            ++total;
            if (entry.owner_ == owner)
                ++mine;
        }
        if (draining_ || mine >= 2 || total >= 64 ||
            !sessions_.emplace(d.id_, Entry{owner, session}).second)
            throw work::WorkException(work::WorkError::busy);
        return d;
    }
    auto PreflightRegistry::find(std::int64_t owner, const std::string& id)
        -> std::shared_ptr<PreflightSession>
    {
        if (id.size() != 32 || id.find_first_not_of("0123456789abcdef") != std::string::npos)
            throw std::invalid_argument("Invalid preflight ID");
        std::lock_guard guard(mutex_);
        purge();
        auto it = sessions_.find(id);
        if (it == sessions_.end() || it->second.owner_ != owner)
            throw SessionError(true);
        return it->second.session_;
    }
    auto PreflightRegistry::subscribe(std::int64_t owner) -> bool
    {
        std::lock_guard guard(mutex_);
        if (draining_ || watchers_.size() >= 64 || watchers_.count(owner) >= 4)
            return false;
        watchers_.insert(owner);
        return true;
    }
    void PreflightRegistry::unsubscribe(std::int64_t owner)
    {
        std::lock_guard guard(mutex_);
        watchers_.erase(watchers_.find(owner));
    }
    void PreflightRegistry::drain()
    {
        std::vector<std::shared_ptr<PreflightSession>> sessions;
        {
            std::lock_guard guard(mutex_);
            draining_ = true;
            for (auto& [_, entry] : sessions_)
                sessions.push_back(entry.session_);
        }
        for (auto& s : sessions)
            s->cancel();
    }
    PreflightRun::PreflightRun(PreflightRegistry& registry, PreflightBudget& budget,
                               std::int64_t owner, std::string_view kind, const std::string& id,
                               std::stop_token parent, const std::string& resume)
        : session_(id.empty() ? std::make_shared<PreflightSession>() : registry.find(owner, id))
    {
        auto& s = *session_;
        {
            std::lock_guard guard(s.mutex_);
            if (!resume.empty())
            {
                if (!s.pending_ || s.data_.state_ != "RUNNING" || s.data_.kind_ != kind ||
                    s.pending_->report_.batch_token_ != resume ||
                    s.expires_ <= PreflightSession::Clock::now())
                    throw SessionError(false);
                probe_ = std::move(s.pending_);
            }
            else
            {
                if (s.data_.state_ != "RESERVED" || (!id.empty() && s.data_.kind_ != kind) ||
                    s.expires_ <= PreflightSession::Clock::now())
                    throw SessionError(false);
                if (kind == "destination")
                    s.permit_.emplace(budget);
                else
                    s.permit_.emplace(budget, owner);
            }
            s.expires_ = PreflightSession::Clock::time_point::max();
            s.data_.state_ = "RUNNING";
            ++s.data_.sequence_;
        }
        cancel_.emplace(parent, [&s] { s.cancel(); });
    }
    PreflightRun::~PreflightRun()
    {
        if (!parked_)
            session_->finish("FAILED");
    }
    void PreflightRun::complete(const PreflightReport& report)
    {
        if (!session_->finish("COMPLETED", &report))
            throw work::WorkException(work::WorkError::cancelled);
    }
} // namespace netdisk::service::transfer
