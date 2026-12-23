#include "netdisk-cpp/service/generic/transfer/PreflightSession.hpp"
#include "netdisk-cpp/core/work/WorkManager.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>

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
        return data_;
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
    void PreflightSession::cancel()
    {
        {
            std::lock_guard guard(mutex_);
            if (data_.terminal() || data_.state_ == "CANCELLING")
                return;
            if (data_.state_ == "RESERVED")
            {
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
                              return true;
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
                               std::stop_token parent)
        : session_(id.empty() ? std::make_shared<PreflightSession>() : registry.find(owner, id))
    {
        auto& s = *session_;
        {
            std::lock_guard guard(s.mutex_);
            if (s.data_.state_ != "RESERVED" || (!id.empty() && s.data_.kind_ != kind) ||
                s.expires_ <= PreflightSession::Clock::now())
                throw SessionError(false);
            if (kind == "destination")
                s.permit_.emplace(budget);
            else
                s.permit_.emplace(budget, owner);
            s.expires_ = PreflightSession::Clock::time_point::max();
            s.data_.state_ = "RUNNING";
            ++s.data_.sequence_;
        }
        cancel_.emplace(parent, [&s] { s.cancel(); });
    }
    PreflightRun::~PreflightRun() { session_->finish("FAILED"); }
    void PreflightRun::complete(const PreflightReport& report)
    {
        if (!session_->finish("COMPLETED", &report))
            throw work::WorkException(work::WorkError::cancelled);
    }
} // namespace netdisk::service::transfer
