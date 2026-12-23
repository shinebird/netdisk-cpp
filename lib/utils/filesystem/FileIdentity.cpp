#include "FileIdentity.hpp"

#ifdef _WIN32
    #include <windows.h>
#else
    #include <format>
#endif

namespace netdisk::utils::filesystem
{
#ifdef _WIN32
    auto fileIdentity(void* handle) -> std::optional<std::string>
    {
        FILE_ID_INFO id{};
        if (!GetFileInformationByHandleEx(handle, FileIdInfo, &id, sizeof(id)))
            return {};
        auto key = std::to_string(id.VolumeSerialNumber) + ":";
        key.append(reinterpret_cast<const char*>(id.FileId.Identifier),
                   sizeof(id.FileId.Identifier));
        return key;
    }
#else
    auto fileIdentity(const struct stat& info) -> std::string
    {
        return std::format("{}:{}", info.st_dev, info.st_ino);
    }
#endif
} // namespace netdisk::utils::filesystem
