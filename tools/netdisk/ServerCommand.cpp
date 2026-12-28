#include "CommandLine.hpp"
#include "Commands.hpp"
#include "netdisk-cpp/repository/generic/Repository.hpp"
#include "netdisk-cpp/server/Server.hpp"
#include "netdisk-cpp/utils/log/Logger.hpp"
#include <charconv>

#include <chrono>
#include <cstdint>
#include <format>
#include <iostream>
#include <print>
#include <string>
#include <string_view>
#include <utility>

#include <boost/asio/ip/address.hpp>
#include <boost/program_options.hpp>
#include <boost/scope/scope_exit.hpp>

static void printHelpMessage(std::string_view program_name)
{
    std::println(std::cout,
                 "Personal Netdisk Main Application\nUsage: {} --http-port PORT --database-path "
                 "PATH [options]\n",
                 program_name);
}

auto netdisk::tools::runServer(const std::string& program, const std::vector<std::string>& args)
    -> int
{
    netdisk::server::ServerOptions options;
    boost::program_options::options_description desc{"Options"};
    boost::program_options::positional_options_description positional_desc;
    desc.add_options()("help,h", "Help screen")("http-port", boost::program_options::value<int>(),
                                                "Port to listen (HTTP)")(
        "listen-address", boost::program_options::value<std::string>()->default_value("::"),
        "IPv4 or IPv6 address to listen on (HTTP)")(
        "outbound-tls-hello-record-bytes",
        boost::program_options::value<unsigned>()->default_value(0),
        "Outgoing ClientHello record payload (0 or 64-16384)")(
        "tls-ca-file", boost::program_options::value<std::string>(),
        "Trusted PEM certificates for outgoing HTTPS and gRPC")(
        "tls-verify-peer", boost::program_options::value<bool>()->default_value(true, "true"),
        "Verify the certificate chain and host name for outgoing TLS connections")(
        "grpc-port", boost::program_options::value<int>(),
        "Enable gRPC over TLS on this port")("http3-port", boost::program_options::value<int>(),
                                             "Enable HTTP/3 (QUIC) over UDP on this port")(
        "http3-listen-address", boost::program_options::value<std::string>(),
        "IPv4 or IPv6 address to listen on (HTTP/3, defaults to --listen-address)")(
        "http3-max-packet", boost::program_options::value<std::size_t>()->default_value(1452UZ),
        "HTTP/3 max TX UDP payload size in bytes (1200-16384, default 1452)")(
        "http3-uso", boost::program_options::value<std::string>()->default_value("auto"),
        "HTTP/3 Windows UDP Segmentation Offload mode (auto, on, off)")(
        "resumable-upload", boost::program_options::value<std::string>()->default_value("off"),
        "Persistent ordinary file uploads (off, http, grpc, both)")(
        "allow-archive-links", "Allow restoring verified archive file links")(
        "archive-resume", boost::program_options::value<std::string>()->default_value("off"),
        "Resumable archive sessions (off or sqlite)")(
        "archive-receipts", boost::program_options::value<std::string>()->default_value("memory"),
        "Archive upload receipt storage (memory, sqlite)")(
        "task-history", boost::program_options::value<std::string>()->default_value("memory"),
        "Background transfer history storage (memory, sqlite)")(
        "upload-verification",
        boost::program_options::value<std::string>()->default_value("stream"),
        "Verify uploads by streaming hash or additional readback (stream, readback)")(
        "grpc-listen-address",
        boost::program_options::value<std::string>()->default_value("127.0.0.1"),
        "IPv4 or IPv6 address to listen on (gRPC)")("tls-cert-chain",
                                                    boost::program_options::value<std::string>(),
                                                    "PEM certificate chain for incoming TLS")(
        "tls-private-key", boost::program_options::value<std::string>(),
        "PEM private key for incoming TLS")("shutdown-timeout",
                                            boost::program_options::value<int>()->default_value(30),
                                            "Graceful network shutdown timeout in seconds")(
        "max-send-rate", boost::program_options::value<std::string>()->default_value("0"),
        "max send rate (0 disables this limit)")(
        "max-receive-rate", boost::program_options::value<std::string>()->default_value("0"),
        "max receive rate (0 disables this limit)")(
        "max-user-send-rate", boost::program_options::value<std::string>()->default_value("0"),
        "max user send rate (0 disables this limit)")(
        "max-user-receive-rate", boost::program_options::value<std::string>()->default_value("0"),
        "max user receive rate (0 disables this limit)")(
        "max-sending-transfers", boost::program_options::value<std::string>()->default_value("0"),
        "max sending transfers (0 disables this limit)")(
        "max-receiving-transfers", boost::program_options::value<std::string>()->default_value("0"),
        "max receiving transfers (0 disables this limit)")(
        "max-user-transfers", boost::program_options::value<std::string>()->default_value("0"),
        "max user transfers (0 disables this limit)")(
        "work-mode", boost::program_options::value<std::string>()->default_value("auto"),
        "General task scheduling (auto, dedicated, compact, shared)")(
        "threads,j",
        boost::program_options::value<int>()->default_value(static_cast<int>(options.threads_)),
        "Shared network worker count")(
        "file-logger-level",
        boost::program_options::value<spdlog::level::level_enum>()
            ->default_value(spdlog::level::level_enum::debug, "debug")
            ->notifier([](spdlog::level::level_enum)
                       { netdisk::tools::command_line::checkCustomType("file-logger-level"); }),
        "Log level of file-logger [trace, debug, info, warn, err, critical, off]")(
        "console-logger-level",
        boost::program_options::value<spdlog::level::level_enum>()
            ->default_value(spdlog::level::level_enum::warn, "warn")
            ->notifier([](spdlog::level::level_enum)
                       { netdisk::tools::command_line::checkCustomType("file-logger-level"); }),
        "Log level of console-logger [trace, debug, info, warn, err, critical, off]")(
        "log-file-path",
        boost::program_options::value<std::string>()->default_value("log.txt", "log.txt"),
        "Path to log file")("database-path", boost::program_options::value<std::string>(),
                            "Path to sqlite database");
    boost::program_options::command_line_parser command_line_parser{args};
    command_line_parser.options(desc)
        .style(boost::program_options::command_line_style::default_style |
               boost::program_options::command_line_style::allow_slash_for_short |
               boost::program_options::command_line_style::case_insensitive)
        .positional(positional_desc);
    boost::program_options::variables_map vm;
    bool no_option = false;
    try
    {
        boost::program_options::parsed_options parsed_options = command_line_parser.run();
        no_option = parsed_options.options.empty();
        boost::program_options::store(parsed_options, vm);
        boost::program_options::notify(vm);
    }
    catch (const boost::program_options::error& e)
    {
        std::println(std::cerr, "Invalid command line: {}", e.what());
        return 1;
    }

    if (vm.contains("help") || no_option)
    {
        printHelpMessage(program);
        std::cout << "\n\n" << desc << '\n';
        return no_option ? 1 : 0;
    }

    try
    {
        auto address = [&vm](const char* name)
        {
            boost::system::error_code ec;
            auto result = boost::asio::ip::make_address(vm.at(name).as<std::string>(), ec);
            if (ec)
            {
                throw std::invalid_argument(
                    std::format("Invalid --{}: expected an IPv4 or IPv6 address", name));
            }
            return result;
        };
        options.listen_address_ = address("listen-address");
        options.http3_listen_address_ = vm.contains("http3-listen-address")
                                            ? address("http3-listen-address")
                                            : options.listen_address_;
        options.grpc_listen_address_ = address("grpc-listen-address");
        if (!vm.contains("http-port"))
        {
            throw std::invalid_argument("Missing --http-port");
        }
        auto port = [&vm](const char* name) -> std::uint16_t
        {
            const auto value = vm.at(name).as<int>();
            if (value < 1 || !std::in_range<std::uint16_t>(value))
            {
                throw std::invalid_argument("Invalid listening port");
            }
            return static_cast<std::uint16_t>(value);
        };
        options.http_port_ = port("http-port");
        options.resumable_upload_ = vm["resumable-upload"].as<std::string>();
        options.task_history_ = vm["task-history"].as<std::string>();
        options.allow_archive_links_ = vm.count("allow-archive-links") != 0;
        options.archive_resume_ = vm["archive-resume"].as<std::string>();
        options.archive_receipts_ = vm["archive-receipts"].as<std::string>();
        options.upload_verification_ = vm["upload-verification"].as<std::string>();
        if (vm.contains("grpc-port"))
        {
            options.grpc_port_ = port("grpc-port");
        }
        if (vm.contains("http3-port"))
        {
            options.http3_port_ = port("http3-port");
        }
        options.http3_max_packet_ = vm.at("http3-max-packet").as<std::size_t>();
        options.http3_uso_ = vm.at("http3-uso").as<std::string>();
        if (vm.contains("tls-cert-chain"))
        {
            options.tls_cert_chain_ = vm.at("tls-cert-chain").as<std::string>();
        }
        if (vm.contains("tls-private-key"))
        {
            options.tls_private_key_ = vm.at("tls-private-key").as<std::string>();
        }
        if (vm.contains("tls-ca-file"))
            options.trust_ =
                netdisk::utils::ssl::TrustStore(vm.at("tls-ca-file").as<std::string>());
        options.hello_bytes_ = vm.at("outbound-tls-hello-record-bytes").as<unsigned>();
        options.tls_verify_peer_ = vm.at("tls-verify-peer").as<bool>();
        options.shutdown_timeout_ = std::chrono::seconds(vm.at("shutdown-timeout").as<int>());
        auto threads = vm.at("threads").as<int>();
        if (threads <= 0)
        {
            throw std::invalid_argument("--threads must be positive");
        }
        options.threads_ = static_cast<unsigned>(threads);
        auto count = [](const std::string& text)
        {
            unsigned n{};
            const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), n);
            if (ec != std::errc{} || end != text.data() + text.size())
                throw std::invalid_argument("Invalid transfer count");
            return n;
        };
        options.limits_.send_ =
            netdisk::service::transfer::parseRate(vm.at("max-send-rate").as<std::string>());
        options.limits_.receive_ =
            netdisk::service::transfer::parseRate(vm.at("max-receive-rate").as<std::string>());
        options.limits_.user_send_ =
            netdisk::service::transfer::parseRate(vm.at("max-user-send-rate").as<std::string>());
        options.limits_.user_receive_ =
            netdisk::service::transfer::parseRate(vm.at("max-user-receive-rate").as<std::string>());
        options.limits_.sending_ = count(vm.at("max-sending-transfers").as<std::string>());
        options.limits_.receiving_ = count(vm.at("max-receiving-transfers").as<std::string>());
        options.limits_.per_user_ = count(vm.at("max-user-transfers").as<std::string>());
        options.work_.mode_ =
            netdisk::core::work::parseWorkMode(vm.at("work-mode").as<std::string>());
        options.validate();
        if (!vm.contains("database-path"))
        {
            throw std::invalid_argument("Missing --database-path");
        }
        auto users = netdisk::repository::openUserStore(vm.at("database-path").as<std::string>());
        netdisk::utils::log::Logger logger;
        logger.setConsoleLogLevel(vm.at("console-logger-level").as<spdlog::level::level_enum>());
        logger.setFileLogLevel(vm.at("file-logger-level").as<spdlog::level::level_enum>());
        logger.setLogPath(vm.at("log-file-path").as<std::string>());
        logger.init();
        const boost::scope::scope_exit shutdown([]() -> void { spdlog::shutdown(); });
        netdisk::server::Server server(std::move(options),
                                       {.users_ = users, .logger_ = logger.getLogger()});
        server.run();
    }
    catch (const std::exception& error)
    {
        std::println(std::cerr, "Server stopped: {}", error.what());
        return 1;
    }
    return 0;
}
