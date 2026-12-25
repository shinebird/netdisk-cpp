#include "netdisk-cpp/service/grpc/Capabilities.hpp"
#include "netdisk-cpp/service/generic/files/FileSearch.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchivePreflight.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/utils/compression/CompressUtil.hpp"

namespace netdisk::service::grpc
{
    void getCapabilities(::netdisk::transfer::v1::GetCapabilitiesResponse& response)
    {
        response.Clear();
        response.set_version(1);
        auto& conflicts = *response.mutable_archive_conflicts();
        conflicts.set_version(1);
        conflicts.set_skip_existing(true);
        conflicts.set_skip_identical(true);
        conflicts.set_overwrite_if_different(true);
        response.set_list_files(true);
        auto& file_links = *response.mutable_file_links();
        file_links.set_version(1);
        file_links.set_inspect(true);
        file_links.set_compare(true);
        auto& blocks = *response.mutable_archive_delta();
        blocks.set_version(1);
        blocks.set_incremental_version(2);
        blocks.set_weak_algorithm("rollsum32");
        blocks.set_strong_algorithm("sha256");
        blocks.set_upload(true);
        blocks.set_download(true);
        blocks.set_min_file_bytes(4194304);
        blocks.set_max_blocks(65536);
        auto& delta = *response.mutable_archive_incremental();
        delta.set_version(1);
        delta.set_algorithm("sha256");
        delta.set_upload(true);
        delta.set_download(true);
        delta.set_max_batch_entries(transfer::manifest_batch);
        delta.set_max_batch_bytes(transfer::manifest_bytes);
        for (auto name : utils::compression::link_methods)
            delta.add_methods(std::string(name));
        auto& integrity = *response.mutable_integrity_verification();
        integrity.set_version(1);
        integrity.set_algorithm("sha256");
        integrity.set_file(true);
        integrity.set_directory(true);
        integrity.set_links(true);
        integrity.set_peer(true);
        integrity.set_progress_web_socket(true);
        integrity.set_max_entries(1000000);
        integrity.set_max_issues(1000);
        auto& check = *response.mutable_archive_preflight();
        check.set_version(1);
        check.set_source(true);
        check.set_session_version(1);
        check.set_progress_web_socket(true);
        check.set_cancellation(true);
        check.set_destination(true);
        check.set_max_issues(transfer::issue_limit);
        check.set_issue_summary_version(1);
        check.set_issue_context(true);
        check.set_content_version(1);
        check.set_content_source(true);
        check.set_content_destination(true);
        check.set_content_algorithm("sha256");
        check.set_max_issue_groups(transfer::issue_group_limit);
        check.set_max_batch_entries(256);
        check.set_max_batch_bytes(262144);
        auto& search = *response.mutable_file_search();
        search.set_version(1);
        search.set_max_results(files::max_results);
        search.set_max_depth(files::max_depth);
        search.set_max_scanned(files::max_scanned);
        response.set_get_file_info(true);
        response.set_download_file(true);
        response.set_download_archive(true);
        auto& tree = *response.mutable_archive_tree();
        tree.set_version(transfer::archive_tree_version);
        tree.set_max_selections(transfer::archive_tree_selections);
        tree.set_max_request_bytes(transfer::archive_request_bytes);
        auto& links = *response.mutable_archive_links();
        links.set_version(1);
        links.set_create_archive(true);
        links.set_symbolic_links(true);
        links.set_hard_links(true);
        links.set_max_link_depth(utils::compression::max_link_depth);
        links.set_copy_fallback(true);
        for (auto method : utils::compression::link_methods)
            links.add_methods(method);
        response.set_upload_file(true);
        response.set_upload_chunk_bytes(transfer::stream_chunk_bytes);
        response.set_upload_archive(true);
        for (const auto& profile : utils::compression::archiveProfiles())
        {
            auto* item = response.add_download();
            item->set_method(profile.method_);
            item->set_codec(profile.codec_);
            item->set_min_level(profile.min_level_);
            item->set_max_level(profile.max_level_);
            item->set_default_level(profile.default_level_);
        }
    }
} // namespace netdisk::service::grpc
