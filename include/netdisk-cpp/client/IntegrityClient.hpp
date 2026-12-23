#pragma once
#include "netdisk-cpp/client/ClientOptions.hpp"
#include "netdisk-cpp/service/generic/integrity/IntegritySession.hpp"

namespace netdisk::client
{
    auto verifyIntegrity(service::integrity::Context&, const service::integrity::Request&,
                         const ClientOptions&, std::string password, bool run, bool reverse,
                         const ClientOptions* peer, std::string peer_password, bool hello_set)
        -> boost::cobalt::task<void>;
    auto verifyPeer(service::integrity::Context&, const service::integrity::Request&,
                    service::integrity::Partner, std::int64_t owner,
                    const utils::ssl::TrustStore& trust, bool verify_tls, unsigned hello)
        -> boost::cobalt::task<void>;
} // namespace netdisk::client
