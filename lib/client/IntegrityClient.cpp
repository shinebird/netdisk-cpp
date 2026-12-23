#include "netdisk-cpp/client/IntegrityClient.hpp"
#include "ClientValidation.hpp"
#include "netdisk-cpp/service/generic/integrity/IntegrityTransport.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferResourceManager.hpp"
#include "netdisk-cpp/service/http/UploadClient.hpp"

#include <algorithm>

namespace netdisk::service::integrity
{
    auto Endpoint::charge(bool send, std::size_t bytes) const -> cobalt::task<void>
    {
        if (const std::shared_ptr<transfer::TransferResourceManager>& resources =
                workers_.transfers_)
            co_await resources->charge(
                owner_, send ? transfer::Direction::send : transfer::Direction::receive, bytes,
                options_.stop_);
    }
} // namespace netdisk::service::integrity

namespace netdisk::client
{
    namespace ig = service::integrity;
    namespace cobalt = boost::cobalt;
    namespace
    {
        using A = ig::Action;
        struct Verification
        {
                ig::Endpoint remote_;
                ig::Exchange* exchange_ = &service::http::integrityExchange;
                std::string id_;
                bool consumed_{};
                explicit Verification(ig::Endpoint remote) : remote_(remote)
                {
                    validateOptions(remote.options_);
#ifdef NETDISK_ENABLE_GRPC
                    if (remote.options_.protocol_ == Protocol::grpc)
                        exchange_ = &service::grpc::integrityExchange;
#endif
                }
                auto open() -> cobalt::task<void>
                {
                    ig::Call call{A::open};
                    co_await exchange_(remote_, call);
                    id_ = call.progress_.id_;
                    ig::require(id_.size() == 32 &&
                                id_.find_first_not_of("0123456789abcdef") == id_.npos &&
                                call.progress_.state_ == "RESERVED");
                }
                auto scan(const std::string& root, const ig::Sink& sink) -> cobalt::task<void>
                {
                    co_await open();
                    ig::Call call{A::scan, id_};
                    call.root_ = root;
                    call.receive_ = &sink;
                    co_await exchange_(remote_, call);
                }
                auto digests(const ig::Selection& selection, const ig::Sink& sink)
                    -> cobalt::task<void>
                {
                    ig::require(selection.id_ == id_);
                    ig::Call call{A::digests, id_};
                    call.select_ = &selection;
                    call.receive_ = &sink;
                    co_await exchange_(remote_, call);
                    consumed_ = true;
                }
                auto execute(ig::Context& c, const ig::Request& q, bool run, bool reverse,
                             const ig::Partner* partner) -> cobalt::task<void>
                {
                    ig::Call caps{A::capabilities};
                    co_await exchange_(remote_, caps);
                    std::exception_ptr failure;
                    try
                    {
                        if (run)
                        {
                            co_await open();
                            ig::Call call{A::run, id_, &q, partner};
                            co_await exchange_(remote_, call);
                            auto& report = call.report_;
                            ig::require(report.issues_.size() <= q.limit_ &&
                                        (report.errors_ ||
                                         (report.compared_files_ == report.candidate_files_ &&
                                          report.matched_files_ + report.content_mismatches_ ==
                                              report.compared_files_ &&
                                          report.source_entries_)));
                            if (!q.expected_.empty() && !report.errors_)
                                ig::require(report.actual_.size() == 32 &&
                                            report.compared_files_ == 1 &&
                                            (report.actual_ == q.expected_) ==
                                                (report.matched_files_ == 1));
                            c.report_ = std::move(report);
                        }
                        else
                        {
                            ig::Peer peer{[this](const auto& root, const auto& sink)
                                          { return scan(root, sink); },
                                          [this](const auto& selection, const auto& sink)
                                          { return digests(selection, sink); }};
                            co_await ig::verify(c, q, &peer, reverse);
                            if (!consumed_)
                                co_await cancel();
                        }
                        co_return;
                    }
                    catch (...)
                    {
                        failure = std::current_exception();
                    }
                    co_await cancel();
                    std::rethrow_exception(failure);
                }
                auto cancel() -> cobalt::task<void>
                {
                    if (id_.empty())
                        co_return;
                    try
                    {
                        auto options = remote_.options_;
                        options.stop_ = {};
                        ig::Endpoint cleanup{options, remote_.token_, remote_.workers_,
                                             remote_.owner_};
                        ig::Call call{A::cancel, id_};
                        co_await exchange_(cleanup, call);
                    }
                    catch (const std::exception&)
                    {
                    }
                }
        };
    } // namespace
    auto verifyPeer(ig::Context& c, const ig::Request& q, ig::Partner p, std::int64_t owner,
                    const utils::ssl::TrustStore& trust, bool verify_tls, unsigned hello)
        -> cobalt::task<void>
    {
        ig::require(
            verify_tls && p.peer_grpc_port_ <= 65535 && !p.username_.empty() &&
            !p.username_.contains('\0') && p.username_.find_first_of("\r\n") == std::string::npos &&
            !p.token_.empty() &&
            std::ranges::all_of(p.token_, [](unsigned char ch) { return ch > 32 && ch < 127; }));
        ClientOptions options;
        options.server_ = p.host_;
        options.username_ = p.username_;
        options.stop_ = c.stop_;
        options.trust_ = trust;
        if (!p.hello_bytes_)
            p.hello_bytes_ = hello;
        options.outbound_ = p.outbound();
        if (p.peer_grpc_port_)
        {
            options.protocol_ = Protocol::grpc;
            options.grpc_port_ = static_cast<std::uint16_t>(p.peer_grpc_port_);
        }
        Verification verification({options, p.token_, c.workers_, owner});
        try
        {
            co_await verification.execute(c, q, false, false, nullptr);
        }
        catch (const std::exception&)
        {
            ig::check(c.stop_);
            c.report_.issue("PEER_UNAVAILABLE", {}, "error");
        }
    }
    auto verifyIntegrity(ig::Context& c, const ig::Request& q, const ClientOptions& options,
                         std::string password, bool run, bool reverse, const ClientOptions* peer,
                         std::string peer_password, bool hello_set) -> cobalt::task<void>
    {
        q.validate();
        validateOptions(options);
        if (peer)
            validateOptions(*peer);
        auto token = co_await service::http::login(options, password);
        Verification verification({options, token, c.workers_});
        ig::Partner partner;
        if (peer)
        {
            partner.host_ = peer->server_;
            partner.username_ = peer->username_;
            partner.token_ = co_await service::http::login(*peer, peer_password);
            partner.peer_grpc_port_ = peer->grpc_port_;
            auto& out = peer->outbound_;
            using service::generic::network::tcp::ProxyType;
            if (out.type_ != ProxyType::direct)
            {
                partner.proxy_type_ = out.type_ == ProxyType::http ? "http" : "socks5";
                partner.proxy_host_ = out.host_;
                partner.proxy_port_ = static_cast<unsigned>(std::stoul(out.port_));
                partner.proxy_username_ = out.username_;
                partner.proxy_password_ = out.password_;
            }
            if (hello_set)
                partner.hello_bytes_ = static_cast<unsigned>(out.tls_hello_record_bytes_);
        }
        co_await verification.execute(c, q, run, reverse, peer ? &partner : nullptr);
    }
} // namespace netdisk::client
