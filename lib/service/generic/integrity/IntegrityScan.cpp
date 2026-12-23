#include "netdisk-cpp/service/generic/integrity/IntegrityScan.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/utils/compression/ContentDigest.hpp"
#include "netdisk-cpp/utils/filesystem/UploadPath.hpp"

#include <algorithm>
#include <ranges>

#include <boost/locale/utf.hpp>

namespace netdisk::service::integrity
{
    namespace fs = std::filesystem;
    namespace files = utils::filesystem;
    namespace content = utils::compression;
    namespace
    {
        auto native(std::string_view name) -> fs::path
        {
            return std::u8string(name.begin(), name.end());
        }
        auto pathOf(const Tree& tree, const File& file) -> fs::path
        {
            if (file.name_.empty())
                return tree.root_;
            return tree.root_ / native(file.name_);
        }
        auto valid(std::string_view name) -> bool
        {
            if (name.size() > 4096 || name.find_first_of("\\:") != name.npos)
                return false;
            using namespace boost::locale::utf;
            auto i = name.begin();
            while (i != name.end())
            {
                auto c = utf_traits<char>::decode(i, name.end());
                if (!is_valid_codepoint(c) || c < 32 || c == 127)
                    return false;
            }
            if (name.empty())
                return true;
            for (auto part : name | std::views::split('/'))
            {
                std::string_view s(part.begin(), part.end());
                if (s.empty() || s == "." || s == ".." || files::protectedEntryName(native(s)))
                    return false;
            }
            return true;
        }
        auto has(std::string_view bits, unsigned i) -> bool
        {
            return (static_cast<unsigned char>(bits[i / 8]) & (1u << (i % 8))) != 0;
        }
        class Walker
        {
                Tree& tree_;
                bool again_;
                struct Frame
                {
                        std::string prefix_;
                        files::LinkDirectory dir_;
                        Frame(const fs::path& p, const std::string& name)
                            : prefix_(name.empty() ? "" : name + "/"), dir_(p)
                        {
                        }
                };
                std::deque<Frame> stack_;
                bool started_{};
                unsigned count_{};
                void visit(const fs::path& path, const std::string& name)
                {
                    if (stack_.size() > 64)
                    {
                        tree_.error_ = "DEPTH_LIMIT";
                        return;
                    }
                    auto info = files::inspectEntry(path, true);
                    Entry e{count_,
                            name,
                            info.links_.kind_,
                            info.size_.value_or(0),
                            0,
                            info.links_.target_.value_or("")};
                    auto version = e.kind_ == Kind::regular ? content::contentVersion(path, e.size_)
                                                            : std::to_string(info.modified_ms_);
                    if (again_)
                    {
                        auto* old = tree_.find(name);
                        if (!old || old->seen_ || old->kind_ != e.kind_ ||
                            old->target_ != e.target_ || old->version_ != version)
                        {
                            tree_.error_ = !old || e.kind_ == Kind::directory ? "DIRECTORY_CHANGED"
                                                                              : "CHANGED";
                            return;
                        }
                        old->seen_ = true;
                    }
                    else if (!tree_.insert(std::move(e), std::move(version)))
                        return;
                    ++count_;
                    if (info.links_.kind_ == Kind::directory)
                        stack_.emplace_back(path, name);
                }

            public:
                Walker(Tree& t, bool again) : tree_(t), again_(again) {}
                auto step(std::stop_token stop) -> bool
                {
                    for (unsigned j = 0; j < 128; ++j)
                    {
                        check(stop);
                        if (!tree_.error_.empty())
                            return true;
                        try
                        {
                            if (!started_)
                            {
                                started_ = true;
                                if (!tree_.root_.is_absolute())
                                    throw std::invalid_argument("Invalid verification root");
                                visit(tree_.root_, {});
                                continue;
                            }
                            if (stack_.empty())
                            {
                                if (again_ && count_ != tree_.files_.size())
                                    tree_.error_ = "DIRECTORY_CHANGED";
                                return true;
                            }
                            auto& dir = stack_.back();
                            auto path = dir.dir_.next();
                            if (path.empty())
                            {
                                stack_.pop_back();
                                continue;
                            }
                            auto raw = path.filename().u8string();
                            std::string name = dir.prefix_ + std::string(raw.begin(), raw.end());
                            if (!valid(name))
                            {
                                tree_.error_ = "UNREADABLE";
                                return true;
                            }
                            visit(path, name);
                        }
                        catch (const std::system_error& e)
                        {
                            if (!count_ && !again_ && e.code() == std::errc::permission_denied)
                                throw std::invalid_argument("Verification root denied");
                            if (!count_ && !again_ &&
                                e.code() == std::errc::no_such_file_or_directory)
                                tree_.error_ = "ABSENT";
                            else
                                tree_.error_ = again_ ? "CHANGED" : "UNREADABLE";
                        }
                        catch (const std::invalid_argument&)
                        {
                            if (!count_ && !again_)
                                throw;
                            tree_.error_ = again_ ? "CHANGED" : "UNREADABLE";
                        }
                        catch (const content::ContentChanged&)
                        {
                            tree_.error_ = "CHANGED";
                        }
                    }
                    return false;
                }
        };
        auto walk(Context& c, Tree& tree, bool again) -> cobalt::task<void>
        {
            Walker walker(tree, again);
            for (;;)
            {
                auto step = [&] { return walker.step(c.stop_); };
                bool done = co_await work::run(c.workers_, work::WorkKind::file, step, c.stop_);
                (tree.source_ ? c.report_.source_entries_ : c.report_.destination_entries_) =
                    tree.files_.size();
                c.update(again ? "RECHECKING" : "SCANNING");
                if (done)
                    break;
            }
        }
        auto readFile(Context& c, Tree& tree, File& file) -> cobalt::task<void>
        {
            auto& d = file.digest_;
            d.index_ = file.index_;
            auto path = pathOf(tree, file);
            auto& cached = tree.files_[file.group_ - 1].cached_;
            utils::Sha256 sha;
            for (;;)
            {
                auto before = d.read_;
                auto step = [&]
                {
                    try
                    {
                        if (cached)
                        {
                            if (content::contentVersion(path, file.size_) != file.version_)
                                throw content::ContentChanged();
                            d.hash_ = tree.files_[cached - 1].digest_.hash_;
                            return true;
                        }
                        if (!file.size_)
                        {
                            auto input = content::openContent(path, file.version_, 0);
                            if (std::fgetc(input.get()) != EOF || std::ferror(input.get()) ||
                                content::contentVersion(path, 0) != file.version_)
                                throw content::ContentChanged();
                        }
                        else if (!content::digestStep(path, file.version_, file.size_, d.read_, sha,
                                                      c.stop_))
                            return false;
                        d.hash_ = sha.digest();
                        cached = file.index_ + 1;
                    }
                    catch (const content::ContentChanged&)
                    {
                        d.error_ = "CHANGED";
                    }
                    catch (const std::exception&)
                    {
                        d.error_ = "UNREADABLE";
                    }
                    return true;
                };
                bool done = co_await work::run(c.workers_, work::WorkKind::file, step, c.stop_);
                (tree.source_ ? c.report_.source_hashed_bytes_
                              : c.report_.destination_hashed_bytes_) += d.read_ - before;
                c.update("HASHING");
                if (done)
                    break;
            }
        }
    } // namespace
    Tree::~Tree() { reserved_.fetch_sub(budget_); }
    auto Tree::find(std::string_view name) const -> File*
    {
        auto it = by_name_.find(name);
        return it == by_name_.end() ? nullptr : it->second;
    }
    auto Tree::insert(Entry e, std::string version) -> bool
    {
        if (files_.size() >= max_entries)
        {
            error_ = "ENTRY_LIMIT";
            return false;
        }
        require(e.index_ == files_.size() && valid(e.name_) && e.target_.size() <= 4096 &&
                e.name_.empty() == files_.empty());
        if (!e.name_.empty())
        {
            auto i = e.name_.rfind('/');
            auto* parent = find(i == e.name_.npos ? std::string_view{}
                                                  : std::string_view(e.name_).substr(0, i));
            require(parent && parent->kind_ == Kind::directory &&
                    std::ranges::count(e.name_, '/') < 64);
        }
        require((e.kind_ == Kind::regular || (!e.size_ && !e.group_)) &&
                (e.kind_ == Kind::symbolic_link || e.target_.empty()));
        // Include both tree nodes, digest, group index and allocator/deque overhead.
        auto cost =
            sizeof(File) + 384 + e.name_.capacity() + e.target_.capacity() + version.capacity();
        constexpr std::size_t limit = 64 * 1024 * 1024;
        if (budget_ + cost > limit)
        {
            error_ = "MEMORY_LIMIT";
            return false;
        }
        if (reserved_.fetch_add(cost) + cost > 4 * limit)
        {
            reserved_.fetch_sub(cost);
            error_ = "MEMORY_LIMIT";
            return false;
        }
        budget_ += cost;
        auto& file = files_.emplace_back();
        static_cast<Entry&>(file) = std::move(e);
        file.version_ = std::move(version);
        require(by_name_.emplace(file.name_, &file).second);
        if (file.kind_ == Kind::regular)
        {
            // contentVersion includes the no-follow file identity and change stamp.
            if (!file.version_.empty())
                file.group_ = groups_.emplace(file.version_, file.index_ + 1).first->second;
            require(file.group_ && file.group_ <= file.index_ + 1);
            auto& leader = files_[file.group_ - 1];
            require(leader.group_ == file.group_ && leader.size_ == file.size_);
        }
        return true;
    }
    void Tree::select(std::string_view bits)
    {
        require(bits.size() == (files_.size() + 7) / 8);
        for (unsigned i = 0; i < bits.size() * 8; ++i)
            if (has(bits, i))
            {
                require(i < files_.size() && files_[i].kind_ == Kind::regular);
                files_[i].selected_ = true;
            }
    }
    auto Tree::bits() const -> std::string
    {
        std::string result((files_.size() + 7) / 8, '\0');
        for (auto& e : files_)
            if (e.selected_)
                result[e.index_ / 8] |= static_cast<char>(1u << (e.index_ % 8));
        return result;
    }
    auto scan(Context& c, Tree& tree, const std::string& root) -> cobalt::task<void>
    {
        tree.root_ = native(root);
        while (tree.root_.has_relative_path() && tree.root_.filename().empty())
            tree.root_ = tree.root_.parent_path();
        co_await walk(c, tree, false);
    }
    auto recheck(Context& c, Tree& tree) -> cobalt::task<void>
    {
        if (tree.error_ == "ABSENT")
        {
            auto probe = [&]
            {
                try
                {
                    files::inspectEntry(tree.root_);
                }
                catch (const std::system_error& e)
                {
                    if (e.code() == std::errc::no_such_file_or_directory)
                        return;
                }
                catch (...)
                {
                }
                tree.error_ = "DIRECTORY_CHANGED";
            };
            co_await work::run(c.workers_, work::WorkKind::file, probe, c.stop_);
        }
        else if (tree.error_.empty())
            co_await walk(c, tree, true);
    }
    auto hash(Context& c, Tree& tree, unsigned& next, Batch* batch) -> cobalt::task<void>
    {
        unsigned processed{};
        while (next < tree.files_.size())
        {
            auto& file = tree.files_[next++];
            if (!file.selected_)
                continue;
            co_await readFile(c, tree, file);
            if (!batch && ++processed == 128)
                co_return;
            if (batch)
            {
                ++c.report_.compared_files_;
                batch->digests_.push_back(file.digest_);
                if (batch->digests_.size() == batch_count)
                    co_return;
            }
        }
    }
} // namespace netdisk::service::integrity
