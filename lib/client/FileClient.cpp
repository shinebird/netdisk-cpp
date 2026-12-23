#include "netdisk-cpp/client/FileClient.hpp"
#include "ClientValidation.hpp"
#include "netdisk-cpp/service/http/FileClient.hpp"
#include "netdisk-cpp/service/http/UploadClient.hpp"
#ifdef NETDISK_ENABLE_GRPC
    #include "netdisk-cpp/service/grpc/FileClient.hpp"
#endif

#include <stdexcept>
#include <utility>

#include <boost/scope/scope_exit.hpp>

namespace netdisk::client
{
    FileClient::FileClient(ClientOptions options) : options_(std::move(options))
    {
        validateOptions(options_);
    }

    auto FileClient::login(std::string password) -> boost::cobalt::task<void>
    {
        if (std::exchange(busy_, true))
            throw std::logic_error("File client busy");
        boost::scope::scope_exit release([&] { busy_ = false; });
        token_.clear();
        token_ = co_await service::http::login(options_, password);
    }

    void FileClient::beginQuery(const std::string& path)
    {
        if (token_.empty())
            throw std::logic_error("Login required");
        if (path.empty() || path.contains('\0'))
            throw std::invalid_argument("Invalid remote path");
        if (options_.stop_.stop_requested())
            throw std::runtime_error("Query cancelled");
        if (std::exchange(busy_, true))
            throw std::logic_error("File client busy");
    }

    auto FileClient::list(std::string path, FileConsumer consume, bool inspect)
        -> boost::cobalt::task<void>
    {
        if (!consume)
            throw std::invalid_argument("Missing file consumer");
        beginQuery(path);
        boost::scope::scope_exit release([&] { busy_ = false; });
#ifdef NETDISK_ENABLE_GRPC
        if (options_.protocol_ == Protocol::grpc)
            co_return co_await service::grpc::listFiles(options_, token_, path, consume, inspect);
#endif
        co_await service::http::listFiles(options_, token_, path, consume, inspect);
    }

    auto FileClient::search(service::files::SearchOptions query, FileConsumer consume,
                            SearchObserver observe)
        -> boost::cobalt::task<service::files::SearchProgress>
    {
        if (!consume)
            throw std::invalid_argument("Missing file consumer");
        service::files::validateSearch(query);
        beginQuery(query.path_);
        boost::scope::scope_exit release([&] { busy_ = false; });
#ifdef NETDISK_ENABLE_GRPC
        if (options_.protocol_ == Protocol::grpc)
            co_return co_await service::grpc::searchFiles(options_, token_, query, consume,
                                                          observe);
#endif
        co_return co_await service::http::searchFiles(options_, token_, query, consume, observe);
    }

    auto FileClient::stat(std::string path, service::files::QueryOptions query)
        -> boost::cobalt::task<FileDetails>
    {
        if (query.same_file_as_ && (!query.inspect_links_ || query.same_file_as_->empty() ||
                                    query.same_file_as_->contains('\0')))
            throw std::invalid_argument("Invalid comparison path");
        beginQuery(path);
        boost::scope::scope_exit release([&] { busy_ = false; });
#ifdef NETDISK_ENABLE_GRPC
        if (options_.protocol_ == Protocol::grpc)
            co_return co_await service::grpc::fileInfo(options_, token_, path, query);
#endif
        co_return co_await service::http::fileInfo(options_, token_, path, query);
    }
} // namespace netdisk::client
