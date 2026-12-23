#pragma once
#include "netdisk-cpp/service/generic/integrity/Integrity.hpp"

#include <atomic>
#include <deque>
#include <map>

namespace netdisk::service::integrity
{
    struct File : Entry
    {
            std::string version_;
            Digest digest_;
            bool selected_{}, seen_{};
            unsigned bound_{}, cached_{};
    };
    // Stable addresses allow non-owning indexes without duplicating paths or file identities.
    class Tree
    {
            inline static std::atomic_size_t reserved_{};
            std::size_t budget_{};
            std::map<std::string_view, unsigned> groups_;

        public:
            std::filesystem::path root_;
            std::deque<File> files_;
            std::map<std::string_view, File*> by_name_;
            std::string error_;
            bool source_;
            explicit Tree(bool source) : source_(source) {}
            Tree(const Tree&) = delete;
            ~Tree();
            auto insert(Entry entry, std::string version = {}) -> bool;
            auto find(std::string_view path) const -> File*;
            void select(std::string_view bits);
            auto bits() const -> std::string;
            void report(Context&) const;
    };
    auto scan(Context&, Tree&, const std::string& root) -> cobalt::task<void>;
    auto recheck(Context&, Tree&) -> cobalt::task<void>;
    auto hash(Context&, Tree&, unsigned&, Batch*) -> cobalt::task<void>;
} // namespace netdisk::service::integrity
