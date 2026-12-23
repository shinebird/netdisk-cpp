#pragma once

#include "netdisk-cpp/core/work/WorkManager.hpp"
#include "netdisk-cpp/utils/filesystem/FileLinks.hpp"

#include <functional>
#include <stop_token>
#include <vector>

#include <boost/cobalt/task.hpp>

namespace netdisk::service::integrity
{
    namespace work = core::work;
    namespace cobalt = boost::cobalt;
    using Kind = utils::filesystem::EntryKind;
    using Count = std::uint64_t;
    inline constexpr unsigned max_entries = 1000000, max_issues = 1000;
    inline constexpr unsigned batch_count = 256, batch_bytes = 256 * 1024;
    void require(bool valid);
    void check(std::stop_token stop);
    auto token() -> std::string;
    struct Request
    {
            std::string source_, destination_, expected_;
            bool ignore_extra_{}, content_only_{};
            unsigned limit_{100};
            void validate() const;
    };
    struct Issue
    {
            std::string code_, path_, severity_;
    };
    struct Counts
    {
            Count source_entries_{}, destination_entries_{}, candidate_files_{}, compared_files_{},
                source_hashed_bytes_{}, destination_hashed_bytes_{}, differences_{}, errors_{};
    };
    struct Progress : Counts
    {
            std::string id_, state_{"RESERVED"}, phase_{"SCANNING"}, result_;
            Count sequence_{1};
            auto terminal() const -> bool;
    };
    struct Report : Counts
    {
            Count source_files_{}, destination_files_{}, source_directories_{},
                destination_directories_{}, matched_files_{}, missing_files_{}, extra_files_{},
                size_mismatches_{}, type_mismatches_{}, content_mismatches_{}, link_mismatches_{},
                warnings_{};
            std::string actual_;
            std::vector<Issue> issues_;
            bool truncated_{};
            unsigned limit_{100};
            std::size_t sample_bytes_{};
            void issue(std::string_view code, std::string_view path = {},
                       std::string_view severity = "difference");
            auto result() const -> std::string_view;
    };
    struct Entry
    {
            std::uint32_t index_{};
            std::string name_;
            Kind kind_{};
            Count size_{};
            std::uint32_t group_{};
            std::string target_;
    };
    struct Digest
    {
            std::uint32_t index_{};
            std::string hash_, error_;
            Count read_{};
    };
    struct Batch
    {
            std::string id_, token_;
            unsigned sequence_{};
            std::vector<Entry> entries_;
            std::vector<Digest> digests_;
            bool last_{};
            Count count_{};
            std::string error_;
    };
    struct Selection
    {
            std::string id_, token_, bits_;
    };
    using Sink = std::function<cobalt::task<void>(const Batch&)>;
    using Notify = std::function<void(std::string_view, const Counts&)>;
    struct Peer
    {
            std::function<cobalt::task<void>(const std::string&, const Sink&)> scan_;
            std::function<cobalt::task<void>(const Selection&, const Sink&)> digests_;
    };
    struct Context
    {
            work::WorkManager& workers_;
            std::stop_token stop_;
            Notify notify_;
            Report report_;
            void update(std::string_view phase) const;
    };
    auto verify(Context&, const Request&, Peer* peer = nullptr, bool reverse = false)
        -> cobalt::task<void>;
} // namespace netdisk::service::integrity
