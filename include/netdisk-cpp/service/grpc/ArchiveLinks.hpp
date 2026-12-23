#pragma once

#include "netdisk-cpp/utils/compression/ArchiveLinks.hpp"
#include "netdisk/transfer/v1/transfer.pb.h"

#include <algorithm>
#include <optional>
#include <stdexcept>

namespace netdisk::service::grpc::linkwire
{
    namespace pb = ::netdisk::transfer::v1;
    using Mode = utils::compression::ArchiveLinks;
    inline auto stats(const pb::UploadArchiveResponse& value)
        -> std::optional<utils::compression::ArchiveLinkStats>
    {
        if (!value.has_links())
            return {};
        const auto& l = value.links();
        utils::compression::ArchiveLinkStats out{l.symbolic(), l.hard(), l.copied_symbolic(),
                                                 l.copied_hard(), l.copied_bytes()};
        if (!out.valid())
            throw std::runtime_error("Invalid archive link receipt");
        return out;
    }
    inline auto supports(const pb::ArchiveLinkCapabilities& caps, bool restore,
                         std::string_view method = {}, bool copy = false) -> bool
    {
        return caps.version() == 1 && (restore ? caps.extract_archive() : caps.create_archive()) &&
               caps.symbolic_links() && caps.hard_links() && (!copy || caps.copy_fallback()) &&
               (method.empty() || std::ranges::contains(caps.methods(), method));
    }
    inline void encode(Mode mode, pb::ArchiveLinkOptions& out)
    {
        out.set_preserve(true);
        out.set_fallback(mode == Mode::copy ? pb::ARCHIVE_LINK_FALLBACK_COPY
                                            : pb::ARCHIVE_LINK_FALLBACK_ERROR);
    }
    inline auto decode(const pb::ArchiveLinkOptions& in) -> Mode
    {
        if (!in.preserve())
            return Mode::off;
        if (in.fallback() == pb::ARCHIVE_LINK_FALLBACK_ERROR)
            return Mode::strict;
        if (in.fallback() == pb::ARCHIVE_LINK_FALLBACK_COPY)
            return Mode::copy;
        return Mode::off;
    }
    inline void writeSelection(const auto& in, auto& request)
    {
        const auto write = [&](auto& selection)
        {
            if (in.base_path_)
                selection.mutable_tree()->set_base_path(*in.base_path_);
            auto* paths = in.base_path_ ? selection.mutable_tree()->mutable_paths()
                                        : selection.mutable_paths();
            for (const auto& path : in.paths_)
                *paths->Add() = path;
        };
        if (in.links_ == Mode::off)
            return write(request);
        auto& linked = *request.mutable_linked();
        encode(in.links_, *linked.mutable_options());
        write(linked);
    }
    inline auto readSelection(auto& in, const auto& request, int limit) -> bool
    {
        const auto read = [&](const auto& selection)
        {
            if (selection.has_tree())
            {
                if (selection.paths_size() || selection.tree().paths_size() > limit)
                    return false;
                in.base_path_ = selection.tree().base_path();
            }
            const auto& paths = selection.has_tree() ? selection.tree().paths() : selection.paths();
            in.paths_.assign(paths.begin(), paths.end());
            return true;
        };
        if (!request.has_linked())
            return read(request);
        if (request.has_tree() || request.paths_size())
            return false;
        in.links_ = decode(request.linked().options());
        return in.links_ != Mode::off && read(request.linked());
    }
} // namespace netdisk::service::grpc::linkwire
