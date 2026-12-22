#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace netdisk::service::transfer
{
    struct ArchiveReceipt
    {
            std::uint64_t archive_size_{}, extracted_size_{}, files_{}, directories_{};
            std::string digest_;
            auto operator==(const ArchiveReceipt&) const -> bool = default;
    };
    enum class ReceiptState : std::uint8_t
    {
        receiving,
        publishing,
        committed,
        partial,
        failed,
        in_doubt
    };
    auto receiptName(ReceiptState state) -> std::string_view;
    auto receiptError(ReceiptState state) -> std::string_view;
    struct ArchiveStatus
    {
            std::string id_;
            ReceiptState state_{};
            std::optional<ArchiveReceipt> receipt_;
            std::uint64_t published_{};
            std::int64_t created_{}, finished_{};
    };
    inline constexpr unsigned archive_retention_seconds = 24 * 60 * 60;
} // namespace netdisk::service::transfer
