#include "netdisk-cpp/service/generic/transfer/UploadJournal.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferLimits.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadSource.hpp"

#include <array>
#include <cstdio>
#include <fstream>
#include <set>
#include <stdexcept>
#include <utility>

#include <boost/json.hpp>
#include <boost/scope/scope_exit.hpp>
#include <boost/uuid/random_generator.hpp>

#ifdef _WIN32
    #include <io.h>
    #include <windows.h>
#else
    #include <fcntl.h>
    #include <unistd.h>
#endif

namespace netdisk::service::transfer
{
    namespace fs = std::filesystem;
    namespace json = boost::json;
    namespace
    {
        auto validKey(std::string_view key) -> bool
        {
            return key.size() == 32 &&
                   key.find_first_not_of("0123456789abcdef") == std::string_view::npos;
        }
        // Never overwrite the preceding phase when publishing a new one.
        auto snapshots(const fs::path& original) -> std::array<fs::path, 3>
        {
            auto active = original;
            auto ready = original;
            return {original, active.replace_extension(".active.json"),
                    ready.replace_extension(".ready.json")};
        }
        void syncDirectory(const fs::path& root)
        {
#ifndef _WIN32
            const int fd = ::open(root.c_str(), O_RDONLY | O_DIRECTORY);
            if (fd < 0)
                throw std::runtime_error("Cannot open task directory");
            auto rc = ::fsync(fd);
            ::close(fd);
            if (rc)
                throw std::runtime_error("Cannot sync task directory");
#else
            (void)root;
#endif
        }
    } // namespace
    auto newTaskId() -> std::string
    {
        const auto id = boost::uuids::random_generator()();
        return hex({reinterpret_cast<const char*>(id.data()), id.size()});
    }
    UploadJournal::UploadJournal(fs::path root) : root_(std::move(root)) {}
    auto UploadJournal::path(const std::string& key) const -> fs::path
    {
        if (!root_.is_absolute() || !validKey(key))
            throw std::invalid_argument("Invalid local task ID or state directory");
        return root_ / (key + ".json");
    }
    auto UploadJournal::load(const std::string& key) const -> LocalUpload
    {
        const auto paths = snapshots(path(key));
        // A damaged newer record must not silently roll back to an earlier phase.
        const auto& file = fs::exists(fs::symlink_status(paths[2]))   ? paths[2]
                           : fs::exists(fs::symlink_status(paths[1])) ? paths[1]
                                                                      : paths[0];
        if (!fs::is_regular_file(fs::symlink_status(file)) || fs::file_size(file) > 512 * 1024)
            throw std::runtime_error("Missing or invalid local task");
        std::ifstream in(file, std::ios::binary);
        std::string text(std::istreambuf_iterator<char>(in), {});
        auto data = json::parse(text);
        auto field = [&](const char* name) { return std::string(data.at(name).as_string()); };
        const auto mode = field("protocol");
        if (data.at("version") != 1 || field("requestId") != key ||
            (mode != "http" && mode != "grpc" && mode != "http3" && mode != "http3-auto"))
            throw std::runtime_error("Invalid task metadata");
        LocalUpload t;
        t.task_ = key;
        if (data.try_at("limitBytesPerSecond"))
        {
            t.limit_ = data.at("limitBytesPerSecond").to_number<std::uint64_t>();
            if (t.limit_ > max_rate)
                throw std::runtime_error("Invalid saved rate");
        }
        t.server_ = field("server");
        t.username_ = field("username");
        t.confirmed_ = data.at("confirmed").as_bool();
        if (data.try_at("delta"))
            t.delta_ = data.at("delta").as_bool();
        t.protocol_ = mode == "grpc"         ? client::Protocol::grpc
                      : mode == "http3"      ? client::Protocol::http3
                      : mode == "http3-auto" ? client::Protocol::http3_auto
                                             : client::Protocol::http;
        t.grpc_port_ = data.at("grpcPort").to_number<std::uint16_t>();
        t.directory_ = field("directory");
        t.name_ = field("fileName");
        t.source_ = field("source");
        t.identity_ = field("identity");
        t.size_ = data.at("fileSize").to_number<std::uint64_t>();
        if (auto id = field("uploadId"); !id.empty())
            t.id_ = binary(id, 16);
        if (auto digest = field("sha256"); !digest.empty())
            t.digest_ = binary(digest, 32);
        if (field("digestMode") != "STREAMING" || (!t.digest_.empty() && t.id_.empty()) ||
            (file == paths[2] && t.digest_.empty()) ||
            (file == paths[1] && (t.id_.empty() || !t.digest_.empty())))
            throw std::runtime_error("Inconsistent upload task phase");
        return t;
    }
    auto UploadJournal::list() const -> std::vector<LocalUpload>
    {
        std::vector<LocalUpload> records;
        if (!fs::exists(root_))
            return records;
        std::set<std::string> keys;
        for (const auto& entry : fs::directory_iterator(root_))
        {
            auto name = pathText(entry.path().filename());
            const auto key = name.substr(0, 32);
            if (!validKey(key))
                continue;
            const auto suffix = std::string_view(name).substr(32);
            if (suffix == ".json" || suffix == ".active.json" || suffix == ".ready.json")
                keys.insert(key);
        }
        for (const auto& key : keys)
            records.push_back(load(key));
        return records;
    }
    void UploadJournal::save(const LocalUpload& t) const
    {
        const auto paths = snapshots(path(t.task_));
        const auto& dest = !t.digest_.empty() ? paths[2] : !t.id_.empty() ? paths[1] : paths[0];
        auto text = json::serialize(json::object{
            {"limitBytesPerSecond",                                                                       t.limit_},
            {            "version",                                                                              1},
            {          "requestId",                                                                        t.task_},
            {           "uploadId",                                                                     hex(t.id_)},
            {             "server",                                                                      t.server_},
            {           "username",                                                                    t.username_},
            {           "protocol", t.protocol_ == client::Protocol::grpc         ? "grpc"
 : t.protocol_ == client::Protocol::http3      ? "http3"
 : t.protocol_ == client::Protocol::http3_auto ? "http3-auto"
 : "http"                                                                      },
            {           "grpcPort",                                                                   t.grpc_port_},
            {          "directory",                                                                   t.directory_},
            {           "fileName",                                                                        t.name_},
            {             "source",                                                                      t.source_},
            {           "fileSize",                                                                        t.size_},
            {           "identity",                                                                    t.identity_},
            {              "delta",                                                                       t.delta_},
            {          "confirmed",                                                                   t.confirmed_},
            {             "sha256",                                                                 hex(t.digest_)},
            {         "digestMode",                                                                    "STREAMING"}
        });
        if (text.size() > 512 * 1024)
            throw std::runtime_error("Task metadata too large");
        if (fs::create_directories(root_))
        {
#ifndef _WIN32
            fs::permissions(root_, fs::perms::owner_all);
#endif
        }
        const auto tmp = root_ / (newTaskId() + ".tmp");
#ifdef _WIN32
        auto* f = _wfopen(tmp.c_str(), L"wbx");
#else
        auto* f = std::fopen(tmp.c_str(), "wbx");
#endif
        if (!f)
            throw std::runtime_error("Cannot create local task file");
        boost::scope::scope_exit cleanup(
            [&]
            {
                if (f)
                    std::fclose(f);
                std::error_code ignored;
                fs::remove(tmp, ignored);
            });
        if (std::fwrite(text.data(), 1, text.size(), f) != text.size() || std::fflush(f))
            throw std::runtime_error("Cannot save task");
#ifdef _WIN32
        const auto rc = _commit(_fileno(f));
#else
        const auto rc = ::fsync(fileno(f));
#endif
        if (std::fclose(std::exchange(f, nullptr)) || rc)
            throw std::runtime_error("Cannot flush task");
#ifdef _WIN32
        if (!MoveFileExW(tmp.c_str(), dest.c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            throw std::runtime_error("Cannot publish task");
#else
        fs::rename(tmp, dest);
        syncDirectory(root_);
#endif
    }
    void UploadJournal::erase(const std::string& key) const
    {
        // Keep the most advanced snapshot until older copies are gone.
        for (const auto& file : snapshots(path(key)))
            if (fs::remove(file))
                syncDirectory(root_);
    }
} // namespace netdisk::service::transfer
