#pragma once

#include "netdisk-cpp/service/generic/files/FileQuery.hpp"
#include "netdisk-cpp/service/generic/files/FileSearch.hpp"

#include <semaphore>
#include <string>
#include <string_view>

#include <boost/cobalt/task.hpp>

namespace netdisk::core::http
{
    class Config;
    class Connection;
} // namespace netdisk::core::http

namespace netdisk::service::http
{
    auto fileJson(const files::FileInfo& file) -> std::string;
    auto fileJson(const files::FileDetails& details) -> std::string;
    auto searchFiles(files::SearchOptions options, core::http::Connection& connection,
                     core::http::Config& config) -> boost::cobalt::task<void>;
    auto queryFiles(std::string_view path, core::http::Connection& connection,
                    core::http::Config& config, std::counting_semaphore<32>* listings,
                    const files::QueryOptions& options) -> boost::cobalt::task<void>;
} // namespace netdisk::service::http
