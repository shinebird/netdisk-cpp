#include "netdisk-cpp/controller/http/FileController.hpp"
#include "netdisk-cpp/controller/http/security/VerifyUserToken.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/generic/transfer/BatchDownloadService.hpp"
#include "netdisk-cpp/service/http/FileService.hpp"
#include "netdisk-cpp/utils/string/StringUtils.hpp"

#include <optional>
#include <utility>

#include <boost/json.hpp>

namespace netdisk::controller::http
{
    namespace
    {
        namespace wire = boost::beast::http;
        namespace json = boost::json;
        namespace tx = service::transfer;
        namespace work = core::work;
        using Status = wire::status;
        using Reply = std::pair<Status, std::string>;
        auto describe(const tx::BatchInfo& batch) -> json::object
        {
            return {
                {       "batchId",                    batch.id_},
                {          "path",                  batch.path_},
                {     "fileCount",                 batch.files_},
                {"directoryCount",           batch.directories_},
                {   "expiresAtMs",               batch.expires_},
                {    "totalBytes", std::to_string(batch.bytes_)}
            };
        }

        auto control(tx::BatchDownloadService& service, std::int64_t owner, std::string_view target,
                     const std::string& token, const std::string& body,
                     boost::asio::random_access_file& file, std::stop_token stop) -> Reply
        {
            using enum wire::status;
            boost::system::error_code ec;
            const auto jsonBody = json::parse(body, ec);
            const auto* object = jsonBody.if_object();
            if (ec || !object)
                return {bad_request, "{}"};
            if (target == "/service/file/batchDownload/list" && object->empty())
            {
                json::array batches;
                for (const auto& entry : service.list(owner))
                    batches.emplace_back(describe(entry));
                return {
                    ok, json::serialize(json::object{{"batches", std::move(batches)}}
                     )
                };
            }
            if (object->size() != 1)
                return {bad_request, "{}"};
            if (target == "/service/file/batchDownload/revoke")
            {
                auto* id = object->if_contains("batchId");
                if (!id || !id->is_string() || id->as_string().size() != 32 ||
                    id->as_string().find_first_not_of("0123456789abcdef") != json::string::npos)
                    return {bad_request, "{}"};
                return {service.revoke(owner, id->as_string()) ? ok : not_found, "{}"};
            }
            auto* path = object->if_contains("path");
            if (target != "/service/file/batchDownload/create" || !path || !path->is_string())
                return {bad_request, "{}"};
            auto check = [&]
            {
                if (stop.stop_requested())
                    throw work::WorkException(work::WorkError::stopping);
            };
            auto batch = service.create(owner, token, path->as_string(), file, check);
            auto response = describe(batch.info_);
            json::array items;
            items.reserve(batch.items_.size());
            for (const auto& item : batch.items_)
                items.emplace_back(json::object{
                    {"name", item.name_},
                    { "key",  item.key_}
                });
            response["items"] = std::move(items);
            return {ok, json::serialize(response)};
        }

        auto failure() -> Status
        {
            using enum wire::status;
            try
            {
                throw;
            }
            catch (const tx::BatchBusy&)
            {
                return too_many_requests;
            }
            catch (const work::WorkException&)
            {
                return service_unavailable;
            }
            catch (const std::length_error&)
            {
                return payload_too_large;
            }
            catch (const std::invalid_argument&)
            {
                return bad_request;
            }
            catch (const std::system_error& e)
            {
                const auto code = e.code();
                if (code == std::errc::no_such_file_or_directory ||
                    code == std::errc::not_a_directory)
                    return not_found;
                if (code == std::errc::permission_denied ||
                    code == std::errc::operation_not_permitted)
                    return forbidden;
                if (code == std::errc::invalid_argument || code == std::errc::filename_too_long ||
                    code == std::errc::illegal_byte_sequence)
                    return bad_request;
                if (code == std::errc::operation_not_supported)
                    return precondition_failed;
            }
            catch (...)
            {
            }
            return internal_server_error;
        }
    } // namespace
    namespace request
    {
        NETDISK_CONTROLLER_REQUEST(batchLinks)
        {
            wire::request_parser<wire::string_body> body(std::move(parser));
            co_await wire::async_read(stream, buffer, body);
            auto& req = body.get();
            const auto origin = req[wire::field::origin];
            if (req.count("username") == 1 && req.count("Token") == 1 && !req["username"].empty() &&
                !req["Token"].empty() && req.count(wire::field::host) == 1 &&
                req.count(wire::field::origin) <= 1 &&
                (!req.count(wire::field::origin) ||
                 utils::string::iequalsAscii(origin,
                                             "https://" + std::string(req[wire::field::host]))) &&
                req.count(wire::field::content_type) == 1 &&
                utils::string::iequalsAscii(req[wire::field::content_type], "application/json") &&
                !req.count(wire::field::range) && !req.target().contains('?'))
                extra_data = std::move(req.body());
            co_return pro::make_proxy<core::http::proxy::Request>(std::move(req));
        }
        NETDISK_CONTROLLER_REQUEST(batchItem)
        {
            wire::request_parser<wire::string_body> body(std::move(parser));
            co_await wire::async_read(stream, buffer, body);
            auto& req = body.get();
            const auto target = req.target();
            const auto query = target.find("?key=");
            if (config.batches_ && target.starts_with(security::batch_item) &&
                query != target.npos && req.count(wire::field::host) == 1 && !req.chunked() &&
                req.count(wire::field::range) <= 1 &&
                (!req.count(wire::field::range) || !req[wire::field::range].empty()) &&
                req.count(wire::field::if_range) <= 1)
            {
                if (auto grant =
                        config.batches_->lookup(target.substr(security::batch_item.size(),
                                                              query - security::batch_item.size()),
                                                target.substr(query + 5)))
                    extra_data = std::move(*grant);
            }
            co_return pro::make_proxy<core::http::proxy::Request>(std::move(req));
        }
    } // namespace request
    namespace response
    {
        NETDISK_CONTROLLER_RESPONSE(batchLinks)
        {
            auto* body = std::any_cast<std::string>(&extra_data);
            Reply result{Status::bad_request, "{}"};
            if (!config.batches_)
                result.first = Status::service_unavailable;
            else if (body)
            {
                auto& request = connection.getRequestProxy();
                const auto target = request->target();
                const std::string token(request->operator[]("Token"));
                const auto owner = connection.user_id_;
                const auto stop = config.workers().drainToken();
                boost::asio::random_access_file file(co_await boost::cobalt::this_coro::executor);
                auto invoke = [&]
                { return control(*config.batches_, owner, target, token, *body, file, stop); };
                try
                {
                    result =
                        co_await work::run(config.workers(), work::WorkKind::file, invoke, stop);
                }
                catch (...)
                {
                    result.first = failure();
                }
            }
            wire::fields fields;
            fields.set(wire::field::cache_control, "private, no-store");
            co_await connection.staticBodyReply(result.first, result.second, result.second.size(),
                                                "application/json", config, fields);
        }
        NETDISK_CONTROLLER_RESPONSE(batchItem)
        {
            const auto* access = std::any_cast<tx::BatchAccess>(&extra_data);
            if (!access || access->owner_ != connection.user_id_)
                co_return co_await connection.errorReply(Status::bad_request, "Invalid batch item",
                                                         config);
            if (access->script_)
                co_return co_await service::http::downloadMapping(
                    *access->script_, access->version_, connection, config);
            service::http::DownloadOptions options;
            options.source_ = access->source_;
            options.alias_ = access->alias_;
            options.versioned_ = true;
            options.if_version_ = access->version_;
            options.batch_ = true;
            co_await service::http::downloadFile(options, connection, config);
        }
    } // namespace response
} // namespace netdisk::controller::http
