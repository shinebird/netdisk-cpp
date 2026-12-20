#include "netdisk-cpp/utils/filesystem/TemporaryUpload.hpp"

#include <algorithm>
#include <bit>
#include <string_view>
#include <system_error>

#include <boost/uuid/random_generator.hpp>
#include <boost/uuid/uuid_io.hpp>

#ifdef _WIN32
    #include <windows.h>
#endif

namespace netdisk::utils::filesystem
{
    namespace asio = boost::asio;
    namespace fs = std::filesystem;

    auto validUploadFileName(const fs::path& name) -> bool
    {
        if (name.empty() || name != name.filename() || name == "." || name == "..")
        {
            return false;
        }
#ifdef _WIN32
        const auto& text = name.native();
        if (text.find_first_of(L"<>:\"|?*") != std::wstring::npos || text.back() == L'.' ||
            text.back() == L' ' ||
            std::ranges::any_of(text, [](wchar_t letter) { return letter < L' '; }))
        {
            return false;
        }
        // The Windows device-name rules also apply before an extension.
        auto stem = text.substr(0, text.find(L'.'));
        while (stem.ends_with(L' '))
        {
            stem.pop_back();
        }
        for (auto& letter : stem)
        {
            if (letter >= L'a' && letter <= L'z')
            {
                letter -= L'a' - L'A';
            }
        }
        if (stem == L"CON" || stem == L"NUL" || stem == L"AUX" || stem == L"PRN" ||
            stem == L"CONIN$" || stem == L"CONOUT$")
        {
            return false;
        }
        if (stem.size() == 4 && (stem.starts_with(L"COM") || stem.starts_with(L"LPT")) &&
            std::wstring_view(L"0123456789\u00b9\u00b2\u00b3").contains(stem.back()))
        {
            return false;
        }
#endif
        return true;
    }

    TemporaryUpload::TemporaryUpload(const fs::path& directory,
                                     const asio::any_io_executor& executor)
        : file_(executor)
    {
        fs::create_directories(directory);
        boost::system::error_code error;
        for (;;)
        {
            path_ = directory /
                    (boost::uuids::to_string(boost::uuids::random_generator()()) + ".upload");
            const auto utf8 = path_.u8string();
            static_cast<void>(file_.open(std::bit_cast<const char*>(utf8.c_str()),
                                         asio::file_base::write_only | asio::file_base::create |
                                             asio::file_base::exclusive,
                                         error));
            if (error != boost::system::errc::file_exists)
            {
                break;
            }
        }
        if (error)
        {
            throw boost::system::system_error(error);
        }
    }

    TemporaryUpload::~TemporaryUpload()
    {
        if (!path_.empty())
        {
            boost::system::error_code close_error;
            if (file_.is_open())
            {
                static_cast<void>(file_.close(close_error));
            }
            std::error_code remove_error;
            fs::remove(path_, remove_error);
        }
    }

    auto TemporaryUpload::publish(const fs::path& target, bool confirmed) -> bool
    {
        if (file_.is_open())
            file_.close();
        std::error_code error;
#ifdef _WIN32
        if (MoveFileExW(path_.c_str(), target.c_str(), confirmed ? MOVEFILE_REPLACE_EXISTING : 0) ==
            FALSE)
        {
            error = {static_cast<int>(GetLastError()), std::system_category()};
        }
#else
        if (confirmed)
        {
            fs::rename(path_, target, error);
        }
        else
        {
            fs::create_hard_link(path_, target, error);
        }
#endif
        if (error)
        {
            if (!confirmed && error == std::errc::file_exists && fs::is_regular_file(target))
            {
                return false;
            }
            throw fs::filesystem_error("Publish upload", path_, target, error);
        }
#ifdef _WIN32
        path_.clear();
#else
        if (confirmed)
        {
            path_.clear();
        }
#endif
        return true;
    }
} // namespace netdisk::utils::filesystem
