#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/generic/integrity/IntegrityScan.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"

#include <ranges>

#include <openssl/rand.h>

namespace netdisk::service::integrity
{
    void require(bool valid)
    {
        if (!valid)
            throw std::invalid_argument("Invalid integrity verification");
    }
    void check(std::stop_token stop)
    {
        if (stop.stop_requested())
            throw work::WorkException(work::WorkError::cancelled);
    }
    void Request::validate() const
    {
        auto path = [](const std::string& s)
        { return !s.empty() && s.size() <= 32768 && !s.contains('\0'); };
        require(path(source_) && limit_ <= max_issues);
        require(expected_.empty() ? path(destination_)
                                  : destination_.empty() && expected_.size() == 32);
    }
    auto token() -> std::string
    {
        std::string bytes(16, '\0');
        if (RAND_bytes(reinterpret_cast<unsigned char*>(bytes.data()), 16) != 1)
            throw std::runtime_error("Cannot create verification");
        return transfer::hex(bytes);
    }
    auto Progress::terminal() const -> bool
    {
        return state_ == "COMPLETED" || state_ == "CANCELLED" || state_ == "FAILED";
    }
    auto Report::result() const -> std::string_view
    {
        return errors_ ? "INCOMPLETE" : differences_ ? "DIFFERENT" : "MATCH";
    }
    void Report::issue(std::string_view code, std::string_view path, std::string_view severity)
    {
        if (severity == "error")
            ++errors_;
        else if (severity == "warning")
            ++warnings_;
        else
            ++differences_;
        sample_bytes_ += 128 + 6 * path.size();
        if (issues_.size() >= limit_ || sample_bytes_ > 768 * 1024)
        {
            truncated_ = true;
            return;
        }
        issues_.push_back({std::string(code), std::string(path), std::string(severity)});
    }
    void Context::update(std::string_view phase) const
    {
        check(stop_);
        if (notify_)
            notify_(phase, report_);
    }
    namespace
    {
        auto side(bool source, std::string_view error) -> std::string
        {
            if (error == "CHANGED" || error == "UNREADABLE")
                return std::string(source ? "SOURCE_" : "DESTINATION_") + std::string(error);
            return std::string(error);
        }
        auto linkError(const Tree& tree, const File& link) -> std::string_view
        {
            auto* next = &link;
            // Resolve only against the manifest. No directory traversal through aliases.
            for (unsigned hop = 0; hop < 64; ++hop)
            {
                std::string_view target = next->target_;
                if (target.empty() || target.starts_with('/') ||
                    target.find_first_of("\\:") != target.npos || target.contains('\0'))
                    return "UNSUPPORTED_ENTRY";
                auto path = next->name_.substr(0, next->name_.rfind('/') + 1);
                if (!path.empty())
                    path.pop_back();
                for (auto part : target | std::views::split('/'))
                {
                    std::string_view name(part.begin(), part.end());
                    if (name == ".")
                        continue;
                    if (name == "..")
                    {
                        if (path.empty())
                            return "UNSUPPORTED_ENTRY";
                        auto pos = path.rfind('/');
                        path.resize(pos == path.npos ? 0 : pos);
                        continue;
                    }
                    if (name.empty())
                        return "BROKEN_LINK";
                    if (!path.empty())
                        path += '/';
                    path += name;
                    auto* item = tree.find(path);
                    if (!item)
                        return "BROKEN_LINK";
                    if (name.end() != target.end() && item->kind_ != Kind::directory)
                        return "UNSUPPORTED_ENTRY";
                }
                next = tree.find(path);
                if (!next)
                    return "BROKEN_LINK";
                if (next == &link)
                    return "LINK_CYCLE";
                if (next->kind_ != Kind::symbolic_link)
                    return next->kind_ == Kind::regular ? "" : "UNSUPPORTED_ENTRY";
            }
            return "LINK_CYCLE";
        }
        void mark(Tree& tree, File& file, const File& other, const Request& q, Report& r)
        {
            auto& bound = tree.files_[file.group_ - 1].bound_;
            if (!bound)
                bound = other.group_;
            else if (bound != other.group_)
            {
                ++r.link_mismatches_;
                r.issue(tree.source_ ? "HARDLINK_SPLIT" : "HARDLINK_MERGED", file.name_,
                        q.content_only_ ? "warning" : "difference");
            }
        }
        void plan(Context& c, const Request& q, Tree& a, Tree& b)
        {
            auto& r = c.report_;
            a.report(c);
            if (!q.expected_.empty())
            {
                if (a.files_.empty() || a.files_.front().kind_ != Kind::regular)
                {
                    if (!r.errors_)
                        r.issue("EXPECTED_FILE", {}, "error");
                    return;
                }
                a.files_.front().selected_ = true;
                ++r.candidate_files_;
                return;
            }
            b.report(c);
            for (auto& f : a.files_)
            {
                check(c.stop_);
                auto* g = b.find(f.name_);
                if (!g)
                {
                    if (b.error_.empty() || b.error_ == "ABSENT")
                    {
                        if (f.kind_ == Kind::regular)
                            ++r.missing_files_;
                        r.issue("MISSING", f.name_);
                    }
                }
                else if (f.kind_ != g->kind_)
                {
                    ++r.type_mismatches_;
                    r.issue("TYPE_MISMATCH", f.name_);
                }
                else if (f.kind_ == Kind::symbolic_link && f.target_ != g->target_)
                {
                    ++r.link_mismatches_;
                    r.issue("SYMLINK_TARGET_MISMATCH", f.name_);
                }
                else if (f.kind_ == Kind::regular)
                {
                    mark(a, f, *g, q, r);
                    mark(b, *g, f, q, r);
                    if (f.size_ != g->size_)
                    {
                        ++r.size_mismatches_;
                        r.issue("SIZE_MISMATCH", f.name_);
                    }
                    else
                    {
                        f.selected_ = g->selected_ = true;
                        ++r.candidate_files_;
                    }
                }
            }
            if (a.error_.empty())
                for (auto& g : b.files_)
                    if (!a.find(g.name_))
                    {
                        check(c.stop_);
                        if (g.kind_ == Kind::regular)
                            ++r.extra_files_;
                        r.issue("EXTRA", g.name_, q.ignore_extra_ ? "warning" : "difference");
                    }
        }
        void compare(Context& c, const Request& q, Tree& a, Tree& b, Tree& second, unsigned first,
                     unsigned end)
        {
            auto& r = c.report_;
            for (auto i = first; i < end; ++i)
                if (second.files_[i].selected_)
                {
                    auto& f = *a.find(second.files_[i].name_);
                    check(c.stop_);
                    auto* g = q.expected_.empty() ? b.find(f.name_) : nullptr;
                    if (!f.digest_.error_.empty())
                        r.issue(side(true, f.digest_.error_), f.name_, "error");
                    if (g && !g->digest_.error_.empty())
                        r.issue(side(false, g->digest_.error_), f.name_, "error");
                    if (f.digest_.hash_.empty() || (g && g->digest_.hash_.empty()))
                        continue;
                    ++r.compared_files_;
                    if (!g)
                        r.actual_ = f.digest_.hash_;
                    if (f.digest_.hash_ == (g ? g->digest_.hash_ : q.expected_))
                        ++r.matched_files_;
                    else
                    {
                        ++r.content_mismatches_;
                        r.issue("CONTENT_MISMATCH", f.name_);
                    }
                }
        }
        struct Receiver
        {
                Context& context_;
                Tree& tree_;
                Selection selection_;
                unsigned sequence_{}, next_{}, received_{};
                bool last_{};
                void accept(const Batch& b, bool digest)
                {
                    auto& t = tree_;
                    auto& c = context_;
                    require(!last_ && b.sequence_ == sequence_++ && b.id_.size() == 32 &&
                            b.token_.size() == 32);
                    if (selection_.id_.empty())
                    {
                        selection_.id_ = b.id_;
                        selection_.token_ = b.token_;
                    }
                    require(selection_.id_ == b.id_ && selection_.token_ == b.token_);
                    require((digest ? b.entries_.empty() : b.digests_.empty()) &&
                            b.entries_.size() + b.digests_.size() <= batch_count);
                    require(b.last_ || (!b.count_ && b.error_.empty() &&
                                        (!b.entries_.empty() || !b.digests_.empty())));
                    for (auto& e : b.entries_)
                    {
                        if (!t.insert(e))
                            throw std::length_error(t.error_);
                        ++received_;
                    }
                    for (auto& d : b.digests_)
                    {
                        while (next_ < t.files_.size() && !t.files_[next_].selected_)
                            ++next_;
                        require(next_ < t.files_.size() && d.index_ == next_);
                        auto& file = t.files_[next_++];
                        auto& cached = t.files_[file.group_ - 1].cached_;
                        require(d.read_ <= file.size_);
                        if (d.error_.empty())
                        {
                            require(d.hash_.size() == 32);
                            if (cached)
                                require(!d.read_ && d.hash_ == t.files_[cached - 1].digest_.hash_);
                            else
                            {
                                require(d.read_ == file.size_);
                                cached = file.index_ + 1;
                            }
                        }
                        else
                            require(d.hash_.empty() &&
                                    (d.error_ == "UNREADABLE" || d.error_ == "CHANGED"));
                        file.digest_ = d;
                        (t.source_ ? c.report_.source_hashed_bytes_
                                   : c.report_.destination_hashed_bytes_) += d.read_;
                        ++received_;
                    }
                    if (b.last_)
                    {
                        require(b.count_ == received_ &&
                                (!digest || b.count_ == c.report_.candidate_files_));
                        require(b.error_.empty() || b.error_ == "ABSENT" ||
                                b.error_ == "UNREADABLE" || b.error_ == "CHANGED" ||
                                b.error_ == "DIRECTORY_CHANGED" || b.error_ == "MEMORY_LIMIT" ||
                                b.error_ == "ENTRY_LIMIT" || b.error_ == "DEPTH_LIMIT");
                        if (!digest)
                        {
                            require((b.error_ != "ABSENT" || !received_) &&
                                    (received_ || !b.error_.empty()));
                            t.error_ = b.error_;
                        }
                        else if (b.error_ != t.error_)
                        {
                            require(b.error_ == "CHANGED" || b.error_ == "DIRECTORY_CHANGED");
                            c.report_.issue(side(t.source_, b.error_), {}, "error");
                        }
                        last_ = true;
                    }
                    (t.source_ ? c.report_.source_entries_ : c.report_.destination_entries_) =
                        t.files_.size();
                }
                auto receive(const Batch& b, bool digest) -> cobalt::task<void>
                {
                    auto step = [&] { accept(b, digest); };
                    co_await work::run(context_.workers_, work::WorkKind::file, step,
                                       context_.stop_);
                    context_.update(digest ? "HASHING" : "SCANNING");
                }
        };
    } // namespace
    void Tree::report(Context& c) const
    {
        auto& r = c.report_;
        if (!error_.empty() && (source_ || error_ != "ABSENT"))
            r.issue(side(source_, error_ == "ABSENT" ? "UNREADABLE" : error_), {}, "error");
        for (auto& f : files_)
        {
            check(c.stop_);
            if (f.kind_ == Kind::regular)
                ++(source_ ? r.source_files_ : r.destination_files_);
            else if (f.kind_ == Kind::directory)
                ++(source_ ? r.source_directories_ : r.destination_directories_);
            else if (f.kind_ == Kind::symbolic_link)
            {
                if (auto error = linkError(*this, f); !error.empty())
                    r.issue(error, f.name_, "error");
            }
            else
                r.issue("UNSUPPORTED_ENTRY", f.name_, "error");
        }
    }
    auto verify(Context& c, const Request& q, Peer* peer, bool reverse) -> cobalt::task<void>
    {
        q.validate();
        require(!peer || q.expected_.empty());
        c.report_.limit_ = q.limit_;
        Tree a(true), b(false);
        auto& local = reverse ? b : a;
        auto& remote = reverse ? a : b;
        c.update("SCANNING");
        co_await scan(c, local, reverse ? q.destination_ : q.source_);
        Receiver receiver{c, remote};
        if (peer)
        {
            Sink receive = [&](const Batch& batch) { return receiver.receive(batch, false); };
            try
            {
                co_await peer->scan_(reverse ? q.source_ : q.destination_, receive);
            }
            catch (const std::length_error&)
            {
                if (remote.error_ != "MEMORY_LIMIT" && remote.error_ != "ENTRY_LIMIT")
                    throw;
                c.report_.issue(remote.error_, {}, "error");
                co_return;
            }
            require(receiver.last_);
        }
        else if (q.expected_.empty())
            co_await scan(c, b, q.destination_);
        c.update("SELECTING");
        auto prepare = [&]
        {
            plan(c, q, a, b);
            if (peer)
                receiver.selection_.bits_ = remote.bits();
        };
        co_await work::run(c.workers_, work::WorkKind::file, prepare, c.stop_);
        c.update("HASHING");
        if (peer)
        {
            receiver.last_ = false;
            receiver.sequence_ = receiver.received_ = 0;
            Sink receive = [&](const Batch& batch) { return receiver.receive(batch, true); };
            co_await peer->digests_(receiver.selection_, receive);
            require(receiver.last_);
        }
        // Compare as soon as both sides of each batch are available.
        if (!peer && q.expected_.empty())
        {
            unsigned next{};
            while (next < a.files_.size())
                co_await hash(c, a, next, nullptr);
        }
        auto& second = peer || !q.expected_.empty() ? local : b;
        unsigned next{};
        while (next < second.files_.size())
        {
            auto begin = next;
            co_await hash(c, second, next, nullptr);
            auto finish = [&] { compare(c, q, a, b, second, begin, next); };
            co_await work::run(c.workers_, work::WorkKind::file, finish, c.stop_);
            c.update("COMPARING");
        }
        require(c.report_.errors_ || c.report_.compared_files_ == c.report_.candidate_files_);
        c.update("RECHECKING");
        for (auto* tree : {&a, &b})
            if (!tree->root_.empty())
            {
                auto before = tree->error_;
                co_await recheck(c, *tree);
                if (tree->error_ != before)
                    c.report_.issue(side(tree->source_, tree->error_), {}, "error");
            }
        c.update("RECHECKING");
    }
} // namespace netdisk::service::integrity
