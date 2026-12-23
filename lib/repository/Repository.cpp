#include "netdisk-cpp/repository/generic/Repository.hpp"
#include "netdisk-cpp/repository/generic/DownloadRepository.hpp"
#include "netdisk-cpp/repository/memory/ArchiveReceiptRepository.hpp"
#include "netdisk-cpp/repository/memory/ArchiveResumeRepository.hpp"
#include "netdisk-cpp/repository/memory/TransferTaskRepository.hpp"
#include "netdisk-cpp/repository/sqlite/ArchiveReceiptRepository.hpp"
#include "netdisk-cpp/repository/sqlite/ArchiveResumeRepository.hpp"
#include "netdisk-cpp/repository/sqlite/DownloadRepository.hpp"
#include "netdisk-cpp/repository/sqlite/TransferTaskRepository.hpp"
#include "netdisk-cpp/repository/sqlite/UploadRepository.hpp"
#include "netdisk-cpp/repository/sqlite/UserRepository.hpp"
#include "netdisk-cpp/utils/filesystem/UploadPath.hpp"

#include <memory>

namespace netdisk::repository
{
    auto memoryArchiveStore() -> ArchiveResumeStore
    {
        return std::make_shared<pro::proxy<ArchiveResumeRepository>>(
            pro::make_proxy<ArchiveResumeRepository, memory::ArchiveResumeRepository>());
    }
    auto openArchiveStore(const std::filesystem::path& directory) -> ArchiveResumeStore
    {
        if (directory.empty())
            throw std::invalid_argument("Missing archive state directory");
        std::filesystem::create_directories(directory);
        return std::make_shared<pro::proxy<ArchiveResumeRepository>>(
            pro::make_proxy<ArchiveResumeRepository, sqlite::ArchiveResumeRepository>(
                directory / "downloads.db"));
    }
    auto openUserStore(std::string_view path) -> UserStore
    {
        return pro::make_proxy<UserRepository, sqlite::UserRepository>(path);
    }

    auto openTransferStores(const UserStore& users, TransferStoreOptions options) -> TransferStores
    {
        TransferStores result;
        std::shared_ptr<sqlite::UploadDatabase> database;
        if (options.resume_archives_ || options.resumable_ || options.persistent_receipts_ ||
            options.persistent_tasks_)
            database = std::make_shared<sqlite::UploadDatabase>(
                utils::filesystem::uploadDatabasePath(), users->identity());
        if (options.resume_archives_)
            result.archive_resume_ = std::make_shared<pro::proxy<ArchiveResumeRepository>>(
                pro::make_proxy<ArchiveResumeRepository, sqlite::ArchiveResumeRepository>(
                    database));
        if (options.resumable_)
            result.uploads_ = pro::make_proxy<UploadRepository, sqlite::UploadRepository>(database);
        if (options.persistent_receipts_)
            result.receipts_ =
                pro::make_proxy<ArchiveReceiptRepository, sqlite::ArchiveReceiptRepository>(
                    database);
        else
            result.receipts_ =
                pro::make_proxy<ArchiveReceiptRepository, memory::ArchiveReceiptRepository>();
        if (options.persistent_tasks_)
            result.tasks_ =
                pro::make_proxy<TransferTaskRepository, sqlite::TransferTaskRepository>(database);
        else
            result.tasks_ =
                pro::make_proxy<TransferTaskRepository, memory::TransferTaskRepository>();
        return result;
    }

    auto openDownloadStore(const std::filesystem::path& directory, OpenMode mode) -> DownloadStore
    {
        if (mode == OpenMode::existing && !sqlite::DownloadRepository::exists(directory))
            return {};
        return pro::make_proxy<DownloadRepository, sqlite::DownloadRepository>(directory, mode);
    }
} // namespace netdisk::repository
