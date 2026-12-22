#pragma once

namespace netdisk::repository
{
    struct StoreCapabilities
    {
            bool persistent_{};
            bool inline_access_{};
    };

} // namespace netdisk::repository
