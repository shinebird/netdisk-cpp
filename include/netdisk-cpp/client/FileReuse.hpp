#pragma once

namespace netdisk::client
{
    // A policy for consecutive files on one authenticated strand.
    struct FileReuse
    {
            bool ordinary_{}, resumable_{};
            bool parallel_{};
            constexpr auto enabled() const -> bool { return ordinary_ || resumable_; }
    };
} // namespace netdisk::client
