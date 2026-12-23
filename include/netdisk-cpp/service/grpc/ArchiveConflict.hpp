#pragma once
#include "netdisk-cpp/utils/compression/ArchiveConflict.hpp"
#include "netdisk/transfer/v1/transfer.pb.h"

#include <optional>
#include <stdexcept>

namespace netdisk::service::grpc::skipwire
{
    namespace pb = ::netdisk::transfer::v1;
    using Stats = utils::compression::ArchiveSkipStats;
    using Policy = utils::compression::ArchiveConflictPolicy;
    inline void setDestination(auto& msg, Policy policy, const std::string& path)
    {
        if (policy == Policy::skip)
            msg.set_skip_existing_destination(path);
        else if (policy == Policy::skip_identical)
            msg.set_skip_identical_destination(path);
        else if (policy == Policy::overwrite_if_different)
            msg.set_overwrite_if_different_destination(path);
        else
            msg.set_destination(path);
    }
    inline auto readDestination(const auto& msg, Policy& policy, std::string& path) -> bool
    {
        if (msg.has_skip_existing_destination() + msg.has_skip_identical_destination() +
                msg.has_overwrite_if_different_destination() + !msg.destination().empty() !=
            1)
            return false;
        if (msg.has_skip_existing_destination())
        {
            policy = Policy::skip;
            path = msg.skip_existing_destination();
        }
        else if (msg.has_skip_identical_destination())
        {
            policy = Policy::skip_identical;
            path = msg.skip_identical_destination();
        }
        else if (msg.has_overwrite_if_different_destination())
        {
            policy = Policy::overwrite_if_different;
            path = msg.overwrite_if_different_destination();
        }
        else
            path = msg.destination();
        return !path.empty();
    }
    inline void setDirectory(auto& msg, Policy policy, const std::string& path)
    {
        if (policy == Policy::skip)
            msg.set_skip_existing_directory(path);
        else if (policy == Policy::skip_identical)
            msg.set_skip_identical_directory(path);
        else if (policy == Policy::overwrite_if_different)
            msg.set_overwrite_if_different_directory(path);
        else
            msg.set_directory(path);
    }
    inline auto readDirectory(const auto& msg, Policy& policy, std::string& path) -> bool
    {
        const int n = msg.has_skip_existing_directory() + msg.has_skip_identical_directory() +
                      msg.has_overwrite_if_different_directory();
        if (!n)
        {
            policy = utils::compression::archiveConflict(msg.confirmed());
            path = msg.directory();
            return true;
        }
        if (n != 1 || !msg.directory().empty() || msg.confirmed())
            return false;
        if (msg.has_skip_existing_directory())
        {
            policy = Policy::skip;
            path = msg.skip_existing_directory();
        }
        if (msg.has_skip_identical_directory())
        {
            policy = Policy::skip_identical;
            path = msg.skip_identical_directory();
        }
        if (msg.has_overwrite_if_different_directory())
        {
            policy = Policy::overwrite_if_different;
            path = msg.overwrite_if_different_directory();
        }
        return !path.empty();
    }
    inline void describe(pb::ArchiveSkipStats& out, const Stats& s)
    {
        out.set_files(s.files_);
        out.set_bytes(s.bytes_);
    }
    inline void describe(pb::UploadArchiveResponse& out, const Stats& stats)
    {
        describe(*out.mutable_skipped(), stats);
        if (!comparesExisting(stats.policy_))
            return;
        out.set_conflict_policy(std::string(comparisonName(stats.policy_)));
        out.mutable_created()->set_files(stats.created_.files_);
        out.mutable_created()->set_bytes(stats.created_.bytes_);
        out.mutable_replaced()->set_files(stats.replaced_.files_);
        out.mutable_replaced()->set_bytes(stats.replaced_.bytes_);
    }
    inline auto stats(const pb::UploadArchiveResponse& in) -> std::optional<Stats>
    {
        if ((in.has_created() || in.has_replaced() || !in.conflict_policy().empty()) &&
            (!in.has_skipped() || !in.has_created() || !in.has_replaced() ||
             in.conflict_policy().empty()))
            throw std::runtime_error("Incomplete comparison receipt");
        if (!in.has_skipped())
            return {};
        Stats result{in.skipped().files(), in.skipped().bytes()};
        if (!in.conflict_policy().empty())
        {
            result.policy_ = utils::compression::comparisonPolicy(in.conflict_policy());
            result.created_ = {in.created().files(), in.created().bytes()};
            result.replaced_ = {in.replaced().files(), in.replaced().bytes()};
        }
        if (in.has_links() || !result.valid(in.file_count(), in.extracted_size()))
            throw std::runtime_error("Invalid skip receipt");
        return result;
    }
} // namespace netdisk::service::grpc::skipwire
