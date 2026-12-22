#include "netdisk-cpp/service/generic/transfer/DownloadJournal.hpp"
#include "netdisk-cpp/client/DownloadClient.hpp"
#include "netdisk-cpp/service/generic/transfer/DownloadSink.hpp"

#include <stdexcept>
#include <system_error>

#ifdef _WIN32
    #include <windows.h>
#else
    #include <fcntl.h>
    #include <sys/file.h>
    #include <unistd.h>
#endif

namespace netdisk::service::transfer
{
    struct DownloadJournal::Impl
    {
            repository::DownloadStore store_;
            std::string task_;
            std::filesystem::path lock_;
#ifdef _WIN32
            HANDLE handle_;
#else
            int fd_;
#endif
            Impl(const std::filesystem::path& directory, const std::string& task)
                : store_(repository::openDownloadStore(directory, repository::OpenMode::create)),
                  task_(task)
            {
                if (task.size() != 32 ||
                    task.find_first_not_of("0123456789abcdef") != std::string::npos)
                    throw std::invalid_argument("Invalid download task ID");
                lock_ = directory / (task + ".lock");
#ifdef _WIN32
                handle_ = CreateFileW(
                    lock_.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                    FILE_FLAG_DELETE_ON_CLOSE | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
                if (handle_ == INVALID_HANDLE_VALUE)
                    throw std::system_error(static_cast<int>(GetLastError()),
                                            std::system_category(),
                                            "Download task busy or unavailable");
#else
                fd_ = ::open(lock_.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
                if (fd_ < 0)
                    throw std::system_error(errno, std::generic_category());
                if (flock(fd_, LOCK_EX | LOCK_NB) != 0)
                {
                    const int code = errno;
                    ::close(fd_);
                    throw std::system_error(code, std::generic_category(), "Download task busy");
                }
#endif
            }
            ~Impl()
            {
#ifdef _WIN32
                CloseHandle(handle_);
#else
                ::close(fd_);
#endif
            }
    };

    DownloadJournal::DownloadJournal(const std::filesystem::path& directory,
                                     const std::string& task)
        : impl_(std::make_unique<Impl>(directory, task))
    {
    }
    DownloadJournal::~DownloadJournal() = default;
    auto DownloadJournal::load() -> repository::DownloadRecord
    {
        return impl_->store_->load(impl_->task_);
    }
    void DownloadJournal::insert(const repository::DownloadRecord& record)
    {
        impl_->store_->insert(record);
    }
    void DownloadJournal::save(const repository::DownloadRecord& record)
    {
        impl_->store_->save(record);
    }
    void DownloadJournal::erase()
    {
        impl_->store_->erase(impl_->task_);
#ifndef _WIN32
        // A deleted ID is never reused.
        ::unlink(impl_->lock_.c_str());
#endif
    }
} // namespace netdisk::service::transfer

namespace netdisk::client
{
    auto downloads(const std::filesystem::path& directory) -> std::vector<DownloadResult>
    {
        auto store = repository::openDownloadStore(directory, repository::OpenMode::existing);
        if (!store)
            return {};
        return store->list();
    }
    auto downloadStatus(const std::filesystem::path& directory, const std::string& task)
        -> DownloadResult
    {
        auto store = repository::openDownloadStore(directory, repository::OpenMode::existing);
        if (!store)
            throw std::runtime_error("Unknown download task");
        return store->load(task);
    }
    void abortDownload(const std::filesystem::path& directory, const std::string& task)
    {
        service::transfer::DownloadSink::abort(directory, task);
    }
} // namespace netdisk::client
