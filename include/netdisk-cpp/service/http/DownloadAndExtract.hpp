#pragma once

#include "netdisk-cpp/core/http/Config.hpp"

#include <atomic>
#include <filesystem>
#include <memory>
#include <stop_token>

#include <boost/cobalt/task.hpp>
#include <boost/lockfree/spsc_value.hpp>

namespace netdisk::service::http
{
    struct ExtractedFile
    {
            std::string name_;
            std::int64_t size_;
            std::uint64_t id_;
            std::atomic_uint64_t written_{};
    };

    struct ExtractionSession
    {
            std::atomic_bool running_{};
            std::stop_source stop_;
            // The decode worker publishes. Only the session registry strand reads.
            boost::lockfree::spsc_value<std::shared_ptr<ExtractedFile>,
                                        boost::lockfree::allow_multiple_reads<true>>
                file_;
            std::atomic_uint64_t total_{};
    };

    auto extractionSession(std::int64_t id, bool create)
        -> boost::cobalt::task<std::shared_ptr<ExtractionSession>>;
    struct ExtractionSnapshot
    {
            std::shared_ptr<ExtractedFile> file_;
            std::uint64_t total_{};
    };
    auto extractionSnapshot(std::int64_t id) -> boost::cobalt::task<ExtractionSnapshot>;

    struct ExtractionRequest
    {
            std::string source_;
            std::filesystem::path destination_;
            std::string proxy_;
            std::string port_;
    };
    auto downloadAndExtract(const ExtractionRequest&, core::http::Config&,
                            std::shared_ptr<ExtractionSession>) -> boost::cobalt::task<void>;
} // namespace netdisk::service::http
