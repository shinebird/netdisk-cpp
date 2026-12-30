#include "netdisk-cpp/service/http3/ArchiveClient.hpp"
#include "DownloadSession.hpp"
#include "netdisk-cpp/core/http3/ClientSession.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/http/ArchivePreflight.hpp"

#include <cstddef>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <boost/cobalt.hpp>
#include <boost/json.hpp>
#include <boost/url.hpp>

namespace netdisk::service::http3
{
    namespace
    {
        namespace tx = service::transfer;
        namespace cobalt = boost::cobalt;

        auto encodeArchiveRequest(const tx::ArchiveTransfer& x) -> std::string
        {
            if (x.input_.plan_)
                return boost::json::serialize(boost::json::object{
                    {"incremental", service::http::encodeTicket(x.input_.plan_->key_)}
                });
            boost::json::array paths;
            for (const auto& path : x.request_.paths_)
                paths.emplace_back(path);
            boost::json::object body{
                {"method", x.plan_.profile_->method_},
                { "codec",  x.plan_.profile_->codec_},
                { "level",            x.plan_.level_}
            };
            if (x.request_.base_path_)
                body["tree"] = boost::json::object{
                    {"basePath", *x.request_.base_path_},
                    {   "paths",       std::move(paths)}
                };
            else
                body["paths"] = std::move(paths);
            if (x.plan_.links_)
                body["preserveLinks"] = true;
            return boost::json::serialize(body);
        }

        void validateArchiveHeaders(const core::http3::ResponseHeaders& response,
                                    tx::ArchiveTransfer& x)
        {
            if (response.status_code_ != 200U)
                throw std::runtime_error("Archive download failed with HTTP/3 status " +
                                         std::to_string(response.status_code_));
            if (x.input_.plan_ ? (response.headerCount("netdisk-archive-plan-sha256") != 1UZ ||
                                  response.header("netdisk-archive-plan-sha256") !=
                                      tx::hex(x.input_.plan_->key_.digest_))
                               : response.headerCount("netdisk-archive-plan-sha256") != 0UZ)
                throw std::runtime_error("Unexpected incremental plan");
            if (x.plan_.links_ ? (response.headerCount("netdisk-archive-links") != 1UZ ||
                                  response.header("netdisk-archive-links") != "1")
                               : response.headerCount("netdisk-archive-links") != 0UZ)
                throw std::runtime_error("Unexpected archive link mode");
            if (x.request_.base_path_ ? (response.headerCount("netdisk-archive-layout") != 1UZ ||
                                         response.header("netdisk-archive-layout") != "relative")
                                      : response.headerCount("netdisk-archive-layout") != 0UZ)
                throw std::runtime_error("Unexpected archive layout");
            if (response.headerCount("content-length") != 0UZ ||
                response.headerCount("content-encoding") != 0UZ ||
                response.headerCount("content-range") != 0UZ ||
                response.headerCount("netdisk-archive-method") != 1UZ ||
                response.headerCount("netdisk-archive-codec") != 1UZ ||
                response.headerCount("netdisk-archive-level") != 1UZ ||
                response.header("netdisk-archive-level") != std::to_string(x.plan_.level_))
                throw std::runtime_error("Invalid HTTP/3 archive response");
            x.accept(response.header("netdisk-archive-method"),
                     response.header("netdisk-archive-codec"), x.plan_.level_);
        }

        struct ArchivePeer
        {
                const std::string& token_;
                std::shared_ptr<DownloadSession>& session_;
                std::uint16_t port_;
                Attempt& attempt_;

                auto receive(tx::ArchiveTransfer& x) -> cobalt::task<void>
                {
                    const auto origin = boost::urls::parse_uri(x.options_.server_).value();
                    std::string body = encodeArchiveRequest(x);
                    if (body.size() > tx::archive_request_bytes)
                        throw std::invalid_argument("Archive request too large");
                    std::vector<std::pair<std::string, std::string>> headers;
                    headers.emplace_back("content-type", "application/json");
                    headers.emplace_back("username", x.options_.username_);
                    headers.emplace_back("token", token_);
                    auto conn = co_await session_->ensureConnected(x.options_, port_);
                    auto stream = conn->openStream("POST", origin.encoded_authority(),
                                                   "/service/file/download/archive", headers,
                                                   std::move(body));
                    const auto response = co_await stream->asyncReadHeaders(x.stop());
                    attempt_.response_started_ = true;
                    validateArchiveHeaders(response, x);
                    std::vector<char> block(tx::chunk_bytes);
                    while (true)
                    {
                        const std::size_t got = co_await stream->asyncReadData(
                            std::span(reinterpret_cast<std::byte*>(block.data()), block.size()),
                            x.stop());
                        if (got == 0UZ)
                            break;
                        co_await x.write(x.received(), std::string_view(block.data(), got));
                    }
                    stream->close();
                }
        };
    } // namespace

    auto extractArchive(tx::ArchiveTransfer& x, const std::string& token,
                        std::shared_ptr<DownloadSession>& session, std::uint16_t port,
                        Attempt& attempt) -> cobalt::task<client::ExtractionResult>
    {
        if (!session)
            session = std::make_shared<DownloadSession>();
        ArchivePeer peer{token, session, port, attempt};
        co_return co_await tx::runExtraction(pro::make_proxy_view<tx::ArchiveTransport>(peer), x);
    }

    auto downloadArchive(tx::ArchiveTransfer& x, const std::string& token,
                         std::shared_ptr<DownloadSession>& session, std::uint16_t port,
                         Attempt& attempt) -> cobalt::task<client::DownloadResult>
    {
        if (!session)
            session = std::make_shared<DownloadSession>();
        ArchivePeer peer{token, session, port, attempt};
        co_return co_await tx::runArchive(pro::make_proxy_view<tx::ArchiveTransport>(peer), x);
    }
} // namespace netdisk::service::http3
