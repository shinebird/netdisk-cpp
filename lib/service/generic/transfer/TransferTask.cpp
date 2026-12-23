#include "netdisk-cpp/service/generic/transfer/TransferTask.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveDownload.hpp"
#include "netdisk-cpp/utils/compression/CompressUtil.hpp"

#include "netdisk-cpp/utils/ssl/HelloRecord.hpp"
#include <algorithm>
#include <array>

namespace netdisk::service::transfer
{
    auto TaskRequest::outbound() const -> generic::network::tcp::OutboundOptions
    {
        using namespace generic::network::tcp;
        const auto& in = *this;
        auto clean = [](std::string_view s)
        { return !s.empty() && !s.contains('\0') && s.find_first_of("\r\n") == s.npos; };
        auto require = [](bool valid)
        {
            if (!valid)
                throw std::invalid_argument("Invalid outbound route");
        };
        OutboundOptions result;
        result.tls_hello_record_bytes_ = hello_bytes_.value_or(0);
        utils::ssl::validateHelloLimit(result.tls_hello_record_bytes_);
        if (in.proxy_type_.empty())
        {
            require(in.proxy_host_.empty() && !in.proxy_port_ && in.proxy_username_.empty() &&
                    in.proxy_password_.empty());
            return result;
        }
        require(in.proxy_type_ == "http" || in.proxy_type_ == "socks5");
        result.type_ = in.proxy_type_ == "http" ? ProxyType::http : ProxyType::socks5;
        require(clean(in.proxy_host_) && in.proxy_port_ > 0 && in.proxy_port_ <= 65535);
        result.host_ = in.proxy_host_;
        if (result.host_.starts_with('[') && result.host_.ends_with(']'))
            result.host_ = result.host_.substr(1, result.host_.size() - 2);
        require(!result.host_.empty());
        result.port_ = std::to_string(in.proxy_port_);
        if (!in.proxy_username_.empty() || !in.proxy_password_.empty())
        {
            require(result.type_ == ProxyType::socks5 && clean(in.proxy_username_) &&
                    clean(in.proxy_password_) && in.proxy_username_.size() <= 255 &&
                    in.proxy_password_.size() <= 255);
            result.username_ = in.proxy_username_;
            result.password_ = in.proxy_password_;
        }
        return result;
    }

    auto TaskRequest::validArchiveTree() const -> bool
    {
        if (!utils::compression::validConflictPolicy(conflict_, links_))
            return false;
        if (skipsExisting(conflict_) &&
            (java_compatible_ || (!pull_port_ && (kind_ != TaskKind::batch_upload ||
                                                  uploadMode() == UploadMode::legacy_https))))
            return false;
        if (links_ != utils::compression::ArchiveLinks::off &&
            !utils::compression::supportsLinks(method_))
            return false;
        if (!base_path_ && links_ == utils::compression::ArchiveLinks::off)
            return true;
        if (java_compatible_ || (!pull_port_ && (kind_ != TaskKind::batch_upload ||
                                                 uploadMode() == UploadMode::legacy_https)))
            return false;
        // Only the source machine interprets a path in its own filesystem namespace.
        const auto valid = [](std::string_view value)
        {
            return !value.empty() && !value.contains('\0') &&
                   value.find_first_of("\r\n") == value.npos;
        };
        return (!base_path_ || valid(*base_path_)) && !paths_.empty() &&
               paths_.size() <= archive_tree_selections && std::ranges::all_of(paths_, valid);
    }

    void TaskRequest::setPullLevel(std::optional<int> level)
    {
        const auto* profile = utils::compression::findProfile(method_, codec_);
        level_ = level.value_or(profile ? profile->default_level_ : 0);
    }

    auto taskName(TaskKind kind) -> std::string_view
    {
        return kind == TaskKind::batch_upload ? "BATCH_UPLOAD" : "DOWNLOAD_AND_EXTRACT";
    }

    auto stateName(TaskState state) -> std::string_view
    {
        constexpr std::array names{"QUEUED", "RUNNING", "STOPPING", "SUCCEEDED",
                                   "FAILED", "STOPPED", "UNCERTAIN"};
        return names[static_cast<unsigned>(state)];
    }

    auto validTaskId(std::string_view id) -> bool
    {
        return id.size() == 32 && id.find_first_not_of("0123456789abcdef") == id.npos;
    }
} // namespace netdisk::service::transfer
