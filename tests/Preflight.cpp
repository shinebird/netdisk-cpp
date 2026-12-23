#include "netdisk-cpp/repository/generic/Repository.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveResume.hpp"
#include "netdisk-cpp/service/generic/transfer/PreflightSession.hpp"
#include "netdisk-cpp/service/http/ArchivePreflight.hpp"

#ifdef NETDISK_ENABLE_GRPC
    #include "netdisk-cpp/service/grpc/ArchivePreflight.hpp"
#endif

#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <string>

#include <boost/json.hpp>

namespace tx = netdisk::service::transfer;
namespace http = netdisk::service::http;
namespace
{
    using enum tx::IssueOrigin;
    void check(bool ok)
    {
        if (!ok)
            throw std::runtime_error("Unexpected preflight result");
    }
    void rejected(auto fn)
    {
        try
        {
            fn();
        }
        catch (const std::exception&)
        {
            return;
        }
        throw std::runtime_error("Accepted invalid report");
    }

    void checkArchiveStore(const netdisk::repository::ArchiveResumeStore& store)
    {
        namespace repo = netdisk::repository;
        repo::ArchiveResumeRecord row;
        row.key_ = {9, "1234567890abcdef1234567890abcdef", "receiver"};
        row.state_ = "RECEIVING";
        row.reserved_ = 1024;
        row.manifest_ = std::string(32, '\0');
        repo::ArchiveCheckpoint f{"docs/data", "tmp", "id", std::string(32, '\0'), "dir", 377};
        (*store)->save(row, std::span(&f, 1), true);
        check((*store)->find(row.key_)->manifest_ == row.manifest_);
        check(!(*store)->find({8, row.key_.id_, row.key_.role_}));
        check((*store)->members(row.key_).front().digest_ == f.digest_);
        auto stale = row;
        tx::recoverLocal(store, row.key_);
        rejected([&] { (*store)->save(stale, {}, false); });
        row = (*store)->find(row.key_).value();
        check(row.state_ == "PAUSED");
        row.state_ = "PUBLISHING";
        (*store)->save(row, {}, false);
        tx::recoverLocal(store, row.key_);
        row = (*store)->find(row.key_).value();
        check(row.state_ == "IN_DOUBT");
        (*store)->erase(row);
        check((*store)->members(row.key_).empty());
        for (int i = 0; i < 8; ++i)
        {
            row.key_.id_ = std::to_string(i);
            row.revision_ = 0;
            row.state_ = "PAUSED";
            (*store)->save(row, {}, true);
        }
        row.key_.id_ = "over";
        row.revision_ = 0;
        rejected([&] { (*store)->save(row, {}, false); });
        row.key_.owner_ = 10;
        row.reserved_ = (64LL << 30) + 1;
        rejected([&] { (*store)->save(row, {}, false); });
        check((*store)->list().size() == 8);
    }
    void stores()
    {
        namespace repo = netdisk::repository;
        checkArchiveStore(repo::memoryArchiveStore());
        auto dir = std::filesystem::temp_directory_path() / repo::newTaskInstance();
        check(std::filesystem::create_directory(dir));
        checkArchiveStore(repo::openArchiveStore(dir));
        check((*repo::openArchiveStore(dir))->list().size() == 8);
        std::filesystem::remove(dir / "downloads.db");
        std::filesystem::remove(dir);
    }
    void roundTrip(const tx::PreflightReport& report)
    {
        const auto obj = http::encodeReport(report);
        const auto serialized = boost::json::serialize(obj);
        check(serialized.size() <= tx::manifest_bytes);
        check(http::encodeReport(http::decodeReport(boost::json::parse(serialized).as_object())) ==
              obj);
#ifdef NETDISK_ENABLE_GRPC
        netdisk::transfer::v1::ArchivePreflightReport message;
        netdisk::service::grpc::encodeReport(report, message);
        check(message.ByteSizeLong() <= tx::manifest_bytes);
        check(http::encodeReport(netdisk::service::grpc::decodeReport(message)) == obj);
        message.set_omitted_issues(report.omittedIssues() + 1);
        rejected([&] { netdisk::service::grpc::decodeReport(message); });
#endif
    }

    void estimates()
    {
        tx::PreflightReport r;
        auto& e = r.delta_.emplace();
        auto& s = e.storage_;
        s.stage(10, 8, true);
        s.stage(6, 5, true);
        s.stage(12, 0, false);
        check(s.minimum_free_bytes_ == 15 && s.conservative_free_bytes_ == 28 &&
              s.largest_staging_bytes_ == 12);
        s.available_bytes_ = 14;
        e.logical_bytes_ = 30;
        e.reused_files_ = 1;
        e.reused_file_bytes_ = 2;
        e.patched_files_ = 1;
        e.reused_block_bytes_ = 9;
        e.literal_bytes_ = 1;
        e.full_transfer_files_ = 2;
        e.full_transfer_bytes_ = 18;
        e.block_ = true;
        tx::finishEstimate(r);
        check(e.estimated_saving_bytes_ == 11 && e.estimated_payload_bytes_ == 19 &&
              r.warnings_ == 2);
        roundTrip(r);
        ++e.logical_bytes_;
        rejected([&] { e.validate(); });
        tx::StorageEstimate held;
        held.stage(1, 100, false);
        held.stage(9, 0, false);
        check(held.minimum_free_bytes_ == 10);
        rejected([&] { held.stage(UINT64_MAX, 0, false); });
    }

    void content()
    {
        tx::PreflightReport r;
        r.source_ = r.destination_ = true;
        r.files_ = 4;
        r.payload_ = r.logical_ = 18;
        r.comparison_ = tx::ComparisonEstimate{
            netdisk::utils::compression::ArchiveConflictPolicy::overwrite_if_different, 2, 7, 1};
        auto& x = r.content_.emplace();
        x.created_ = {1, 5};
        x.identical_ = {1, 4};
        x.different_ = {2, 9};
        x.source_read_ = x.destination_read_ = 7;
        r.finish(false);
        check(r.estimated_write_ == 14);
        roundTrip(r);
        auto bad = http::encodeReport(r);
        auto& c = bad.at("contentComparison").as_object();
        c["algorithm"] = "unknown";
        rejected([&] { http::decodeReport(bad); });
        c["algorithm"] = "sha256";
        c["destinationRead"] = "6";
        rejected([&] { http::decodeReport(bad); });
        c["destinationRead"] = "7";
        c["different"].as_object()["files"] = "0";
        rejected([&] { http::decodeReport(bad); });
        c["different"].as_object()["files"] = "2";
        bad["estimatedWriteBytes"] = "0";
        rejected([&] { http::decodeReport(bad); });
        tx::PreflightSession s;
        s.content("selecting_candidates", 2, 7);
        s.destinationProgress(0, 5);
        s.destinationProgress(0, 4);
        tx::PreflightProgress remote;
        remote.phase_ = "hashing_source";
        remote.source_hashed_bytes_ = 7;
        s.remote(remote);
        s.remote(remote);
        check(s.snapshot().destination_hashed_bytes_ == 5 &&
              s.snapshot().source_hashed_bytes_ == 7);
        s.content("comparing_content", 0, 0, 7, 7, 2);
        auto final = s.snapshot();
        check(final.destination_hashed_bytes_ == 7 && final.source_hashed_bytes_ == 7 &&
              final.compared_files_ == 2);
    }
    void repeated()
    {
        tx::PreflightReport report;
        for (unsigned i = 0; i < 1000000; ++i)
        {
            report.issue(destination, "DESTINATION_EXISTS", "folder/item", true);
            if (i == 9 || i == 109 || i == 9999 || i == 99999 || i == 999999)
            {
                check(report.issues_.size() == std::min<std::size_t>(tx::issue_limit, i + 1));
                check(report.groups_.size() == 1 && report.groups_.front().count_ == i + 1);
                roundTrip(report);
            }
        }
        using netdisk::utils::filesystem::EntryKind;
        report.issue({"ERROR", "DESTINATION_TYPE_CONFLICT", "parent/child", destination,
                      EntryKind::directory, EntryKind::regular, 0});
        report.issue(source, "SOURCE_DENIED", std::string(257, 'x'));
        report.issue(source, "SOURCE_DENIED", "C:/private/path");
        check(report.status() == "BLOCKED" && report.groups_.size() == 3 &&
              report.groups_[0].retained_ == 97);
        check(report.omittedIssues() == 999903 && report.omitted_paths_ == 2 &&
              report.groups_complete_);
        check(report.issues_[97].conflict_segment_ == 0 && report.issues_.back().entry_.empty());
        roundTrip(report);
        auto obj = http::encodeReport(report);
        obj.at("issueGroups").as_array()[0].as_object()["count"] = "12";
        rejected([&] { http::decodeReport(obj); });
        obj = http::encodeReport(report);
        auto& item = obj.at("issues").as_array()[97].as_object();
        item["conflictSegment"] = 2;
        rejected([&] { http::decodeReport(obj); });
        item["conflictSegment"] = 0;
        item["entry"] = "../outside";
        rejected([&] { http::decodeReport(obj); });
    }
    void batches()
    {
        tx::PreflightReport dest, src;
        src.issue(source, "SKIPPED_ENTRIES", {}, true);
        tx::PreflightSession session;
        session.scan(src);
        for (int n = 0; n < 400; ++n)
        {
            tx::PreflightReport batch;
            batch.issue(destination, "UNSUPPORTED_LINK_RESTORE");
            for (int i = 0; i < 250; ++i)
                batch.issue(destination, "DESTINATION_EXISTS", std::to_string(n * 250 + i));
            dest.merge(batch);
            session.checking(250, dest);
            session.scan(src);
        }
        tx::PreflightProgress snapshot;
        snapshot.warnings_ = 2;
        session.remote(snapshot);
        session.remote(snapshot);
        auto p = session.snapshot();
        check(p.checked_ == 100000 && p.errors_ == 100001 && p.warnings_ == 2);
        src.merge(dest);
        check(src.errors_ == 100001 && src.warnings_ == 1 && src.omittedIssues() == 99902);
        check(src.groups_[1].count_ == 1 && src.groups_[2].count_ == 100000);
        check(src.issues_[2].entry_ == "0");
        roundTrip(src);
    }
    void legacy()
    {
        tx::PreflightReport r;
        for (int n = 0; n < 110; ++n)
            r.issue(destination, "DESTINATION_EXISTS", "old");
        auto obj = http::encodeReport(r);
        for (auto name : {"issueGroups", "issueGroupsComplete", "omittedIssues", "omittedPaths"})
            obj.erase(name);
        auto old = http::decodeReport(obj);
        check(!old.groups_complete_ && old.groups_.front().origin_ == unknown &&
              old.groups_.front().count_ == 100 && old.errors_ == 110);
        roundTrip(old);
        tx::PreflightReport overflow;
        for (int i = 0; i < 70; ++i)
            overflow.issue(source, "TYPE_" + std::to_string(i), "entry");
        check(!overflow.groups_complete_ && overflow.groups_.size() == tx::issue_group_limit &&
              overflow.omittedIssues() == 6);
        roundTrip(overflow);
        tx::PreflightReport crowded;
        for (int i = 0; i < 64; ++i)
            crowded.issue(source, "WARN_" + std::to_string(i), "entry", true);
        tx::PreflightReport blocking;
        blocking.issue(destination, "DESTINATION_TYPE_CONFLICT", "late");
        crowded.merge(blocking);
        check(!crowded.groups_complete_ && crowded.groups_.size() == 64 && crowded.errors_ == 1 &&
              crowded.omittedIssues() == 1 && crowded.issues_.back().entry_ == "late");
        roundTrip(crowded);
    }
} // namespace
int main()
{
    stores();
    estimates();
    content();
    repeated();
    batches();
    legacy();
    std::cout
        << "PASS content totals, bounded report, priority, merge, progress, codecs and legacy\n";
}
