#include "netdisk-cpp/controller/http/FileController.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveDownload.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferLimits.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/http/ArchiveConflict.hpp"
#include "netdisk-cpp/service/http/ArchivePreflight.hpp"
#include "netdisk-cpp/service/http/TaskMessage.hpp"

#include <stdexcept>
#include <utility>

#include <boost/json.hpp>

namespace netdisk::controller::http::response
{
    namespace
    {
        namespace json = boost::json;
        namespace tx = service::transfer;
        namespace wire = boost::beast::http;
        auto parseManagement(const json::object& obj) -> std::optional<tx::TaskManagementRequest>
        {
            const auto* action = obj.if_contains("action");
            const auto* items = obj.if_contains("tasks");
            if (obj.size() != 2 || !action || !items || !items->is_array() ||
                items->as_array().size() > tx::task_management_limit)
                return {};
            tx::TaskManagementRequest request;
            using enum tx::TaskManagementAction;
            for (auto candidate : {stop, hide, show})
                if (action->is_string() && action->as_string() == tx::actionName(candidate))
                    request.action_ = candidate;
            for (const auto& item : items->as_array())
            {
                if (!item.is_object() || item.as_object().size() != 2)
                    return {};
                auto* id = item.as_object().if_contains("taskId");
                auto* instance = item.as_object().if_contains("instanceId");
                if (!id || !instance || !id->is_string() || !instance->is_string())
                    return {};
                request.tasks_.push_back(
                    {std::string(id->as_string()), std::string(instance->as_string())});
            }
            return request;
        }

        void readSelection(const json::object& obj, tx::TaskRequest& in)
        {
            using Mode = utils::compression::ArchiveLinks;
            if (obj.contains("preserveLinks") || obj.contains("linkFallback"))
            {
                if (obj.at("preserveLinks") != true)
                    throw std::invalid_argument("Invalid link mode");
                in.links_ = Mode::strict;
                if (auto* flag = obj.if_contains("linkFallback"))
                {
                    if (*flag == "copy")
                        in.links_ = Mode::copy;
                    else if (*flag != "error")
                        throw std::invalid_argument("Invalid link fallback");
                }
            }
            const auto* source = &obj;
            if (const auto* tree = obj.if_contains("tree"))
            {
                source = &tree->as_object();
                if (obj.contains("paths") || source->size() != 2)
                    throw std::invalid_argument("Invalid archive selection");
                in.base_path_.emplace(source->at("basePath").as_string());
            }
            const auto& paths = source->at("paths").as_array();
            if (in.base_path_ && paths.size() > tx::archive_tree_selections)
                throw std::invalid_argument("Too many archive sources");
            for (const auto& item : paths)
                in.paths_.emplace_back(item.as_string());
        }

        auto readOutbound(const json::object& obj, tx::TaskRequest& in) -> std::size_t
        {
            std::size_t fields = 0;
            const auto* value = obj.if_contains("proxy");
            if (auto* route = obj.if_contains("outbound"))
            {
                ++fields;
                const auto& data = route->as_object();
                if (value || data.empty() ||
                    data.size() != static_cast<std::size_t>(data.contains("proxy")) +
                                       data.contains("tlsHelloRecordBytes"))
                    throw std::invalid_argument("Invalid outbound configuration");
                value = data.if_contains("proxy");
                if (auto* n = data.if_contains("tlsHelloRecordBytes"))
                    in.hello_bytes_ = n->to_number<unsigned>();
            }
            else if (value)
                ++fields;
            if (value)
            {

                const auto& proxy = value->as_object();
                in.proxy_type_ = proxy.at("type").as_string();
                if (in.proxy_type_.empty())
                    throw std::invalid_argument("Missing proxy type");
                in.proxy_host_ = proxy.at("host").as_string();
                in.proxy_port_ = proxy.at("port").to_number<std::uint32_t>();
                if (proxy.size() != 3)
                {
                    if (proxy.size() != 5)
                        throw std::invalid_argument("Invalid proxy");
                    in.proxy_username_ = proxy.at("username").as_string();
                    in.proxy_password_ = proxy.at("password").as_string();
                }
            }
            return fields;
        }
        auto parseTask(const json::object& obj, bool upload, bool inspect = false)
            -> tx::TaskRequest
        {
            tx::TaskRequest in;
            if (!inspect)
                in.id_ = obj.at("taskId").as_string();
            if (obj.contains("compareContent"))
            {
                if (!inspect)
                    throw std::invalid_argument("Content comparison requires preflight");
                in.compare_content_ = obj.at("compareContent").as_bool();
            }

            in.delta_ = obj.contains("deltaDestination");
            if (auto* value = obj.if_contains("resumeDestination"))
            {
                auto& d = value->as_object();
                if (d.size() != 4 || in.delta_ || obj.contains("incrementalDestination") ||
                    in.compare_content_)
                    throw std::invalid_argument("Mixed archive destination");
                in.resume_ = in.incremental_ = true;
                in.delta_ = d.at("delta").as_bool();
                in.previous_task_ = d.at("previousTask").as_string();
                in.conflict_ = utils::compression::comparisonPolicy(d.at("policy").as_string());
                in.destination_ = d.at("directory").as_string();
            }
            else
            {
                if (in.delta_ &&
                    (obj.contains("incrementalDestination") || obj.contains("destination") ||
                     obj.contains("skipExistingDestination") ||
                     obj.contains("skipIdenticalDestination") ||
                     obj.contains("overwriteIfDifferentDestination")))
                    throw std::invalid_argument("Mixed delta destination");
                if (auto* entry =
                        obj.if_contains(in.delta_ ? "deltaDestination" : "incrementalDestination"))
                {
                    auto& d = entry->as_object();
                    if ((inspect && in.compare_content_) || d.size() != 2)
                        throw std::invalid_argument("Invalid incremental destination");
                    in.incremental_ = true;
                    in.conflict_ = utils::compression::comparisonPolicy(d.at("policy").as_string());
                    in.destination_ = d.at("directory").as_string();
                }
                else
                {
                    in.conflict_ = service::http::skipwire::policyOf(obj, true);
                    in.destination_ =
                        obj.at(service::http::skipwire::destination(in.conflict_)).as_string();
                }
            }
            auto confirm = [&](bool value)
            {
                if (!value)
                    return;
                if (skipsExisting(in.conflict_))
                    throw std::invalid_argument("Mixed archive policies");
                in.conflict_ = utils::compression::ArchiveConflictPolicy::overwrite;
            };
            std::size_t fields = 3;
            if (upload)
            {
                in.kind_ = tx::TaskKind::batch_upload;
                const auto* grpc = obj.if_contains("grpcTarget");
                const auto* verified = obj.if_contains("verifiedHttpsTarget");
                if (auto* target = grpc ? grpc : verified)
                {
                    const auto& peer = target->as_object();
                    if ((grpc && verified) || obj.contains("host") || obj.contains("proxy") ||
                        peer.size() != (peer.contains("confirmed") ? 3U : 2U))
                        throw std::invalid_argument("Invalid archive target");
                    in.host_ = peer.at("host").as_string();
                    const auto port = peer.at("port").to_number<std::uint32_t>();
                    if (verified)
                        in.verified_https_port_ = port;
                    else
                    {
                        in.peer_protocol_ = tx::PeerProtocol::grpc;
                        in.peer_grpc_port_ = port;
                    }
                    if (auto* confirmed = peer.if_contains("confirmed"))
                        confirm(confirmed->as_bool());
                }
                else
                    in.host_ = obj.at("host").as_string();
                in.username_ = obj.at("username").as_string();
                in.token_ = obj.at("token").as_string();
                readSelection(obj, in);
                in.method_ = obj.at("method").as_string();
                in.level_ = obj.at("level").to_number<int>();
                fields = 8 + obj.contains("preserveLinks") + obj.contains("linkFallback");
                if (auto* java = obj.if_contains("javaCompatible"))
                {
                    in.java_compatible_ = java->as_bool();
                    ++fields;
                }
                if (auto* codec = obj.if_contains("codec"))
                {
                    in.codec_ = codec->as_string();
                    ++fields;
                }
            }
            else if (auto* archive = obj.if_contains("peerArchive"))
            {
                const auto& peer = archive->as_object();
                const auto& protocol = peer.at("protocol").as_string();
                if (obj.contains("source") || obj.contains("proxy") ||
                    (protocol != "http" && protocol != "grpc") ||
                    peer.size() != 7U + peer.contains("preserveLinks") +
                                       peer.contains("linkFallback") + peer.contains("level") +
                                       peer.contains("codec") + peer.contains("confirmed") +
                                       peer.contains("sha256"))
                    throw std::invalid_argument("Invalid archive source");
                in.peer_protocol_ =
                    protocol == "grpc" ? tx::PeerProtocol::grpc : tx::PeerProtocol::https;
                in.host_ = peer.at("host").as_string();
                in.pull_port_ = peer.at("port").to_number<std::uint32_t>();
                in.username_ = peer.at("username").as_string();
                in.token_ = peer.at("token").as_string();
                readSelection(peer, in);
                in.method_ = peer.at("method").as_string();
                if (auto* codec = peer.if_contains("codec"))
                    in.codec_ = codec->as_string();
                std::optional<int> level;
                if (auto* value = peer.if_contains("level"))
                    level = value->to_number<int>();
                in.setPullLevel(level);
                if (auto* confirmed = peer.if_contains("confirmed"))
                    confirm(confirmed->as_bool());
                if (auto* digest = peer.if_contains("sha256"))
                    in.expected_ = tx::binary(digest->as_string(), 32);
            }
            else
                in.source_ = obj.at("source").as_string();
            fields += readOutbound(obj, in);
            if (auto* name = obj.if_contains("displayName"))
            {
                ++fields;
                in.display_name_ = name->as_string();
            }
            if (obj.size() != fields + obj.contains("compareContent") - (inspect ? 1 : 0))
                throw std::invalid_argument("Unexpected field");
            return in;
        }

        auto failure(tx::TaskError error) -> wire::status
        {
            using enum wire::status;
            switch (error)
            {
            case tx::TaskError::invalid:
                return bad_request;
            case tx::TaskError::missing:
                return not_found;
            case tx::TaskError::conflict:
            case tx::TaskError::duplicate:
                return conflict;
            case tx::TaskError::busy:
                return too_many_requests;
            case tx::TaskError::unavailable:
            case tx::TaskError::draining:
                return service_unavailable;
            }
            return internal_server_error;
        }
    } // namespace
    NETDISK_CONTROLLER_RESPONSE(transferTask)
    {
        using enum wire::status;
        auto status = bad_request;
        json::object result;
        auto* tasks = config.tasks_;
        const auto target = connection.getRequestProxy()->target();
        const auto owner = connection.user_id_;
        const auto& value = std::any_cast<const json::value&>(extra_data);
        if (!tasks)
            status = service_unavailable;
        else if (auto* obj = value.if_object(); obj && !target.contains('?'))
        {
            if (target == "/service/transfer/preflight/upload" ||
                target == "/service/transfer/preflight/extract")
            {
                try
                {
                    auto input = parseTask(*obj, target.ends_with("/upload"), true);
                    co_await tasks->prepareResume(owner, input);
                    if (tasks->inspect_peer_)
                    {
                        auto& header = connection.getRequestProxy();
                        const auto id =
                            service::http::preflightId(header->operator[]("Netdisk-Preflight-Id"),
                                                       header->count("Netdisk-Preflight-Id"));
                        tx::PreflightRun session(tasks->sessions_, tasks->preflight_, owner,
                                                 target.ends_with("/upload") ? "upload" : "extract",
                                                 id, config.workers().stopToken());
                        auto report = co_await tasks->inspect_peer_(
                            std::move(input), session.token(), session.progress());
                        session.complete(report);
                        result = service::http::encodeReport(report);
                        status = ok;
                    }
                    else
                        status = service_unavailable;
                }
                catch (const tx::SessionError& error)
                {
                    status = error.missing_ ? not_found : conflict;
                }
                catch (const core::work::WorkException&)
                {
                    status = service_unavailable;
                }
                catch (const std::exception&)
                {
                    status = bad_request;
                }
            }
            else if (target == "/service/transfer/manage")
            {
                if (auto input = parseManagement(*obj))
                {
                    auto reply = co_await tasks->manage(owner, std::move(*input));
                    if (reply)
                    {
                        auto& items = result["results"].emplace_array();
                        for (const auto& [ref, outcome] : *reply)
                            items.emplace_back(json::object{
                                {    "taskId",                     ref.id_},
                                {"instanceId",            ref.instance_id_},
                                {    "result", tx::managementName(outcome)}
                            });
                        status = ok;
                    }
                    else
                        status = failure(reply.error());
                }
            }
            else if (target == "/service/transfer/list" && obj->empty())
            {
                json::array items;
                for (const auto& item : co_await tasks->list(owner))
                    items.emplace_back(service::http::taskMessage(item));
                result["tasks"] = std::move(items);
                status = ok;
            }
            else
            {
                const bool limited = target.starts_with("/service/transfer/limited/");
                const bool upload = target == "/service/transfer/upload" ||
                                    target == "/service/transfer/limited/upload";
                const bool start = upload || target == "/service/transfer/extract" ||
                                   target == "/service/transfer/limited/extract";
                tx::TaskResult task = std::unexpected(tx::TaskError::invalid);
                if (start)
                {
                    std::optional<tx::TaskRequest> input;
                    try
                    {
                        if (limited)
                        {
                            auto body = *obj;
                            const auto n = body.at("limitBytesPerSecond").as_int64();
                            if (n < 0 || n > tx::max_rate)
                                throw std::invalid_argument("Invalid rate");
                            body.erase("limitBytesPerSecond");
                            input = parseTask(body, upload);
                            input->limit_ = n;
                        }
                        else if (!obj->contains("limitBytesPerSecond"))
                            input = parseTask(*obj, upload);
                    }
                    catch (const std::exception&)
                    {
                    }
                    if (input)
                        task = co_await tasks->start(owner, std::move(*input));
                }
                else if (target == "/service/transfer/limit" && obj->size() == 4)
                {
                    auto id = obj->if_contains("taskId"), instance = obj->if_contains("instanceId"),
                         rate = obj->if_contains("limitBytesPerSecond"),
                         version = obj->if_contains("limitVersion");
                    if (id && id->is_string() && instance && instance->is_string() && rate &&
                        rate->is_int64() && rate->as_int64() >= 0 && version &&
                        version->is_int64() && std::in_range<std::uint32_t>(version->as_int64()))
                    {
                        tx::TaskRateRequest input{
                            {std::string(id->as_string()), std::string(instance->as_string())},
                            static_cast<std::uint64_t>(rate->as_int64()),
                            static_cast<std::uint32_t>(version->as_int64())
                        };
                        task = co_await tasks->setRate(owner, std::move(input));
                    }
                }
                else if (target == "/service/transfer/rename" && obj->size() == 4)
                {
                    auto* id = obj->if_contains("taskId");
                    auto* instance = obj->if_contains("instanceId");
                    auto* name = obj->if_contains("displayName");
                    auto* version = obj->if_contains("expectedNameVersion");
                    if (id && id->is_string() && instance && instance->is_string() && name &&
                        name->is_string() && version && version->is_int64() &&
                        std::in_range<std::uint32_t>(version->as_int64()))
                    {
                        tx::RenameTaskRequest input{
                            {std::string(id->as_string()), std::string(instance->as_string())},
                            std::string(name->as_string()),
                            static_cast<std::uint32_t>(version->as_int64())
                        };
                        task = co_await tasks->rename(owner, std::move(input));
                    }
                }
                else if (target == "/service/transfer/verify" &&
                         obj->size() == 5U + obj->contains("outbound"))
                {
                    std::optional<tx::TaskRequest> input;
                    try
                    {
                        tx::TaskRequest in;
                        in.id_ = obj->at("taskId").as_string();
                        in.receipt_id_ = tx::binary(obj->at("receiptId").as_string(), 16);
                        in.host_ = obj->at("host").as_string();
                        readOutbound(*obj, in);
                        in.username_ = obj->at("username").as_string();
                        in.token_ = obj->at("token").as_string();
                        input = std::move(in);
                    }
                    catch (const std::exception&)
                    {
                    }
                    if (input)
                        task = co_await tasks->verify(owner, std::move(*input),
                                                      config.workers().stopToken());
                }
                else if (auto* id = obj->if_contains("taskId");
                         obj->size() == 1 && id && id->is_string() &&
                         (target == "/service/transfer/status" ||
                          target == "/service/transfer/stop"))
                    task = co_await tasks->status(owner, std::string(id->as_string()),
                                                  target == "/service/transfer/stop");
                if (task)
                {
                    result = service::http::taskMessage(*task);
                    status = start ? accepted : ok;
                }
                else
                    status = failure(task.error());
            }
        }
        const auto body = json::serialize(result);
        wire::fields fields;
        fields.set(wire::field::cache_control, "private, no-store");
        co_await connection.staticBodyReply(status, body, body.size(), "application/json", config,
                                            fields);
    }
} // namespace netdisk::controller::http::response
