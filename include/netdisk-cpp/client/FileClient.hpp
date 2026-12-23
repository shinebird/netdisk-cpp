#pragma once

#include "netdisk-cpp/client/ClientOptions.hpp"
#include "netdisk-cpp/service/generic/files/FileQuery.hpp"
#include "netdisk-cpp/service/generic/files/FileSearch.hpp"

#include <functional>
#include <span>
#include <string>

#include <boost/cobalt/task.hpp>

namespace netdisk::client
{
    using FileInfo = service::files::FileInfo;
    using FileDetails = service::files::FileDetails;
    // Entries remain valid until the consumer returns. Only successful completion
    // of list() confirms that the entire listing was received.
    using FileConsumer = std::function<boost::cobalt::task<void>(std::span<const FileInfo>)>;

    using SearchObserver = std::function<void(const service::files::SearchProgress&)>;

    class FileClient
    {
            ClientOptions options_;
            std::string token_;
            bool busy_{};

            void beginQuery(const std::string& path);

        public:
            explicit FileClient(ClientOptions options);
            FileClient(const FileClient&) = delete;
            auto operator=(const FileClient&) -> FileClient& = delete;

            auto login(std::string password) -> boost::cobalt::task<void>;
            auto list(std::string path, FileConsumer consume, bool inspect = false)
                -> boost::cobalt::task<void>;
            auto search(service::files::SearchOptions query, FileConsumer consume,
                        SearchObserver observe = {})
                -> boost::cobalt::task<service::files::SearchProgress>;
            auto stat(std::string path, service::files::QueryOptions query = {})
                -> boost::cobalt::task<FileDetails>;
    };
} // namespace netdisk::client
