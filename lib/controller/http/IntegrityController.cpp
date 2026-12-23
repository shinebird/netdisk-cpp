#include "netdisk-cpp/controller/http/FileController.hpp"
#include "netdisk-cpp/core/http/StreamSource.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferResourceManager.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferTaskService.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/http/Integrity.hpp"

#include <boost/asio/post.hpp>

namespace netdisk::controller::http::response
{
    NETDISK_CONTROLLER_RESPONSE(integrityVerification)
    {
        namespace wire = boost::beast::http;
        namespace ig = service::integrity;
        namespace tx = service::transfer;
        namespace codec = service::http::integrity_wire;
        namespace json = boost::json;
        namespace cobalt = boost::cobalt;
        auto* tasks = config.tasks_;
        if (!tasks)
            co_return co_await connection.errorReply(wire::status::service_unavailable,
                                                     "Verification unavailable", config);
        auto& workers = config.workers();
        auto& registry = tasks->integrity_;
        auto owner = connection.user_id_;
        auto target = connection.getRequestProxy()->target();
        auto status = wire::status::bad_request;
        bool streaming = false;
        try
        {
            auto& obj = std::any_cast<const json::value&>(extra_data).as_object();
            bool open = target.ends_with("/open");
            auto id = open ? std::string{} : std::string(obj.at("verificationId").as_string());
            std::string body;
            if (open || target.ends_with("/status") || target.ends_with("/cancel"))
            {
                ig::require(obj.size() == (open ? 0 : 1));
                ig::Progress p;
                if (open)
                    p = registry.open(owner);
                else
                {
                    auto session = registry.find(owner, id);
                    if (target.ends_with("/cancel"))
                        session->cancel();
                    p = session->status(true);
                }
                body = json::serialize(codec::encode(p));
            }
            else
            {
                bool digest = target.ends_with("/digests");
                ig::Selection selection;
                if (digest)
                {
                    ig::require(obj.size() == 3);
                    auto& bits = obj.at("selectedEntries").as_string();
                    ig::require(bits.size() <= 250000);
                    selection = {id, std::string(obj.at("manifestToken").as_string()),
                                 tx::binary(bits, bits.size() / 2)};
                }
                ig::Run run(registry, tasks->preflight_, workers, owner, id, workers.stopToken(),
                            digest ? &selection : nullptr);
                auto stop = run.context_.stop_;
                if (target.ends_with("/run"))
                {
                    ig::Partner partner;
                    auto q = codec::parse(obj, partner);
                    if (partner.host_.empty())
                        co_await ig::verify(run.context_, q);
                    else
                        co_await registry.peer_(run.context_, q, std::move(partner), owner);
                    body = json::serialize(codec::encode(run.context_.report_));
                    run.complete(false);
                }
                else
                {
                    const std::shared_ptr<tx::TransferResourceManager>& resources =
                        workers.transfers_;
                    if (digest && resources)
                        co_await resources->charge(owner, tx::Direction::receive,
                                                   json::serialize(obj).size(), stop);
                    ig::require(digest || obj.size() == 2);
                    std::string root = digest ? "" : std::string(obj.at("root").as_string());
                    co_await run.start(root);
                    auto lifetime = std::make_shared<int>(0);
                    std::stop_callback interrupt(stop,
                                                 [ex = co_await cobalt::this_coro::executor,
                                                  weak = std::weak_ptr(lifetime), &connection]
                                                 {
                                                     boost::asio::post(
                                                         ex,
                                                         [weak, &connection]
                                                         {
                                                             if (weak.lock())
                                                                 connection.interruptStream();
                                                         });
                                                 });
                    bool done = false;
                    auto next = [&]() -> cobalt::task<std::optional<std::string>>
                    {
                        if (done)
                            co_return std::nullopt;
                        auto batch = co_await run.next();
                        auto text = json::serialize(codec::encode(batch)) + "\n";
                        ig::require(text.size() <= ig::batch_bytes);
                        if (resources)
                            co_await resources->charge(owner, tx::Direction::send, text.size(),
                                                       stop);
                        if (batch.last_)
                        {
                            run.complete(true);
                            done = true;
                        }
                        co_return text;
                    };
                    streaming = true;
                    co_return co_await connection.streamReply(
                        wire::status::ok, core::http::fromChunks<std::string>(next), std::nullopt,
                        "application/x-ndjson", config);
                }
            }
            streaming = true;
            co_return co_await connection.staticBodyReply(wire::status::ok, body, body.size(),
                                                          "application/json", config);
        }
        catch (const tx::SessionError& e)
        {
            status = e.missing_ ? wire::status::not_found : wire::status::conflict;
        }
        catch (const core::work::WorkException&)
        {
            if (streaming)
                throw;
            status = wire::status::service_unavailable;
        }
        catch (const std::exception&)
        {
            if (streaming)
                throw;
        }
        co_await connection.errorReply(status, "Invalid integrity verification", config);
    }
} // namespace netdisk::controller::http::response
