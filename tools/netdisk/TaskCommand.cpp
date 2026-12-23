#include "ArchiveLinkOptions.hpp"
#include "Commands.hpp"
#include "Preflight.hpp"
#include "TransferCommand.hpp"
#include "netdisk-cpp/client/TransferTaskClient.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferLimits.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/http/TaskMessage.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>
#include <utility>

#include <boost/cobalt.hpp>
#include <boost/json.hpp>
#include <boost/program_options.hpp>

namespace
{
    namespace client = netdisk::client;
    namespace tx = netdisk::service::transfer;
    namespace cobalt = boost::cobalt;
    namespace json = boost::json;
    using netdisk::service::http::taskMessage;

    void output(const client::TaskSnapshot& task)
    {
        if (!(std::cout << json::serialize(taskMessage(task)) << std::endl))
            throw std::runtime_error("Cannot write task snapshot");
    }

    auto watch(client::TransferTaskClient& api, client::TaskSnapshot item, client::WatchMode mode)
        -> cobalt::task<int>
    {
        using Clock = std::chrono::steady_clock;
        auto last = Clock::now();
        std::uint64_t previous{};
        auto report = [&](const client::TaskSnapshot& update, bool reset)
        {
            const auto now = Clock::now();
            const auto seconds = std::chrono::duration<double>(now - last).count();
            auto message = taskMessage(update);
            message["bytesPerSecond"] =
                !reset && seconds > 0 ? (update.transferred_ - previous) / seconds : 0.;
            std::cerr << json::serialize(message) << '\n';
            last = now;
            previous = update.transferred_;
        };
        const auto id = item.id_;
        client::TaskSnapshot result;
        try
        {
            result = co_await api.watch(std::move(item), report, mode);
        }
        catch (...)
        {
            std::cerr << "Observation interrupted. The task may still be running. "
                         "Check with netdisk task status --task "
                      << id << " and the original server options.\n";
            throw;
        }
        output(result);
        if (result.progress_incomplete_)
            std::cerr << "Progress is incomplete. Check the destination before retrying.\n";
        if (result.state_ == tx::TaskState::uncertain)
        {
            std::cerr << "Check destination before retrying this transfer.\n";
            co_return 2;
        }
        co_return result.state_ == tx::TaskState::succeeded ? 0 : 1;
    }

    struct Command
    {
            std::string action_, id_, password_;
            std::string name_, instance_, search_;
            std::uint32_t name_version_{};
            client::ExtractionOptions extraction_;
            client::PeerArchiveOptions peer_;
            std::string expected_;
            bool preflight_{}, wait_{}, watch_list_{};
            std::string visibility_{"all"}, operation_, state_;
            std::vector<std::string> ids_;
            tx::TaskManagementAction management_{};
            bool all_{}, dry_{}, yes_{};
            client::WatchMode watch_mode_{client::WatchMode::automatic};
    };

    auto matches(const Command& cmd, const client::TaskSnapshot& task) -> bool
    {
        if (cmd.visibility_ != "all" && task.hidden_ != (cmd.visibility_ == "hidden"))
            return false;
        const auto fold = [](char ch)
        { return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch + ('a' - 'A')) : ch; };
        const auto contains = [&](std::string_view value)
        {
            return std::ranges::contains_subrange(value, cmd.search_, std::ranges::equal_to{}, fold,
                                                  fold);
        };
        return cmd.search_.empty() || contains(task.display_name_) || contains(task.id_);
    }

    // Rebuild the filtered order even when only the visibility of an existing row changed.
    class ListOutput
    {
            const Command& cmd_;
            std::uint64_t sequence_{};
            std::map<std::string, client::TaskSnapshot> rows_;
            std::vector<std::string> order_;
            tx::TaskView previous_;

            void emit(const client::TaskListUpdate& update)
            {
                if (update.snapshot_)
                    sequence_ = 0;
                auto message = netdisk::service::http::taskListMessage(update, ++sequence_);
                if (!(std::cout << json::serialize(message) << std::endl))
                    throw std::runtime_error("Cannot write task list update");
            }

        public:
            explicit ListOutput(const Command& cmd) : cmd_(cmd) {}
            void operator()(const client::TaskListUpdate& update)
            {
                if (cmd_.visibility_ == "all" && cmd_.search_.empty())
                    return emit(update);
                if (update.snapshot_)
                {
                    rows_.clear();
                    order_.clear();
                }
                for (const auto& item : update.upsert_)
                {
                    rows_.insert_or_assign(item.id_, item);
                    if (update.snapshot_)
                        order_.push_back(item.id_);
                }
                for (const auto& id : update.removed_)
                    rows_.erase(id);
                if (update.order_)
                    order_ = *update.order_;
                tx::TaskView view;
                for (const auto& id : order_)
                    if (const auto& row = rows_.at(id); matches(cmd_, row))
                        view.push_back(row);
                if (update.snapshot_ || view != previous_)
                    emit(tx::taskChanges(update.snapshot_ ? nullptr : &previous_, view));
                previous_ = std::move(view);
            }
    };

    auto target(const Command& cmd, const client::TaskSnapshot& item) -> bool
    {
        using enum tx::TaskState;
        if (!cmd.state_.empty() && cmd.state_ != tx::stateName(item.state_))
            return false;
        switch (cmd.management_)
        {
        case tx::TaskManagementAction::stop:
            return item.state_ == queued || item.state_ == running;
        case tx::TaskManagementAction::hide:
            return !item.hidden_ &&
                   (item.state_ == succeeded ||
                    (!cmd.state_.empty() && (item.state_ == failed || item.state_ == stopped)));
        case tx::TaskManagementAction::show:
            return item.hidden_;
        }
        return false;
    }

    void reportResult(const tx::TaskReference& ref, std::string_view result)
    {
        json::object row{
            {"taskId", ref.id_},
            {"result",  result}
        };
        if (!ref.instance_id_.empty())
            row["instanceId"] = ref.instance_id_;
        if (!(std::cout << json::serialize(row) << std::endl))
            throw std::runtime_error("Cannot write management result");
    }

    auto manage(client::TransferTaskClient& api, const Command& cmd) -> cobalt::task<int>
    {
        const auto limit = api.managementLimit();
        if (!limit)
            throw std::runtime_error("Server does not support task management");
        const auto rows = co_await api.list();
        std::vector<tx::TaskReference> refs;
        for (const auto& item : rows)
        {
            if (!tx::validTaskId(item.instance_id_))
                throw std::runtime_error("Missing task instance ID");
            if (cmd.all_ && target(cmd, item))
                refs.push_back({item.id_, item.instance_id_});
        }
        for (const auto& id : cmd.ids_)
        {
            const auto it = std::ranges::find(rows, id, &client::TaskSnapshot::id_);
            refs.push_back({id, it == rows.end() ? std::string{} : it->instance_id_});
        }
        int code = 0;
        for (std::size_t start = 0; start < refs.size(); start += limit)
        {
            const auto end = std::min(start + limit, refs.size());
            tx::TaskManagementRequest request;
            request.action_ = cmd.management_;
            for (auto i = start; i < end; ++i)
                if (!refs[i].instance_id_.empty())
                    request.tasks_.push_back(refs[i]);
            if (refs.size() > limit)
                std::cerr << "Batch " << (1 + start / limit) << " of "
                          << (refs.size() + limit - 1) / limit << '\n';
            tx::TaskManagementResults reply;
            if (!cmd.dry_ && !request.tasks_.empty())
                reply = co_await api.manage(std::move(request));
            std::size_t next{};
            for (auto i = start; i < end; ++i)
            {
                if (refs[i].instance_id_.empty())
                {
                    reportResult(refs[i], "NOT_FOUND");
                    code = 3;
                }
                else if (cmd.dry_)
                    reportResult(refs[i], "DRY_RUN");
                else
                {
                    auto result = reply.at(next++).result_;
                    reportResult(refs[i], tx::managementName(result));
                    if (result >= tx::TaskManagementResult::not_found)
                        code = 3;
                }
            }
        }
        co_return code;
    }

    auto run(const client::ClientOptions& options, Command& cmd, int& code) -> cobalt::task<void>
    {
        client::TransferTaskClient api(options);
        co_await api.login(std::move(cmd.password_));
        if (cmd.preflight_)
        {
            tx::PreflightReport report;
            if (cmd.action_ == "upload" || !cmd.peer_.peer_.empty())
                report = co_await api.inspectArchive(std::move(cmd.peer_), cmd.action_ == "extract",
                                                     std::move(cmd.expected_));
            else
                report = co_await api.inspectExtraction(std::move(cmd.extraction_));
            code = netdisk::tools::outputPreflight(report);
            co_return;
        }
        if (cmd.action_ == "manage")
        {
            code = co_await manage(api, cmd);
            co_return;
        }
        if (cmd.action_ == "list")
        {
            if (cmd.visibility_ != "all" && !api.managementLimit())
                throw std::runtime_error("Server does not support task visibility");
            if (cmd.watch_list_)
            {
                ListOutput report(cmd);
                co_return co_await api.watchList(std::ref(report), cmd.watch_mode_);
            }
            const auto tasks = co_await api.list();
            for (const auto& task : tasks)
                if (matches(cmd, task))
                    output(task);
            co_return;
        }
        client::TaskSnapshot item;
        if (cmd.action_ == "limit")
        {
            const auto current = co_await api.status(cmd.id_);
            tx::TaskRateRequest request{
                {cmd.id_, current.instance_id_},
                *cmd.peer_.limit_, current.limit_version_
            };
            item = co_await api.setRate(std::move(request));
        }
        else if (cmd.action_ == "rename")
        {
            if (cmd.instance_.empty())
            {
                const auto current = co_await api.status(cmd.id_);
                cmd.instance_ = current.instance_id_;
                cmd.name_version_ = current.name_version_;
            }
            tx::RenameTaskRequest request{
                {cmd.id_, cmd.instance_},
                cmd.name_, cmd.name_version_
            };
            item = co_await api.rename(std::move(request));
        }
        else if (cmd.action_ == "verify")
        {
            item = co_await api.verify(cmd.id_, std::move(cmd.peer_));
            code = item.state_ == tx::TaskState::succeeded   ? 0
                   : item.state_ == tx::TaskState::uncertain ? 2
                                                             : 1;
        }
        else if (cmd.action_ == "upload")
            item = co_await api.startUpload(std::move(cmd.peer_));
        else if (cmd.action_ == "extract" && !cmd.peer_.peer_.empty())
            item = co_await api.startPull(std::move(cmd.peer_), std::move(cmd.expected_));
        else if (cmd.action_ == "extract")
            item = co_await api.startExtraction(std::move(cmd.extraction_));
        else if (cmd.action_ == "stop")
            item = co_await api.stop(cmd.id_);
        else
            item = co_await api.status(cmd.id_);
        if (cmd.wait_ || cmd.action_ == "watch")
            code = co_await watch(api, std::move(item), cmd.watch_mode_);
        else
            output(item);
    }
} // namespace

auto netdisk::tools::runTaskCommand(std::vector<std::string> args) -> int
{
    namespace po = boost::program_options;
    if (args.empty() || args.front() == "--help" || args.front() == "-h")
    {
        std::cout << "Usage: netdisk task "
                     "upload|extract|list|status|watch|stop|verify|manage|rename|limit [options]\n"
                     "Use netdisk task COMMAND --help for details. Paths belong to the servers.\n"
                     "Ctrl+C exits the local command only. Use stop to cancel a remote task.\n";
        return args.empty() ? 1 : 0;
    }
    Command cmd;
    cmd.action_ = args.front();
    args.erase(args.begin());
    const bool upload = cmd.action_ == "upload";
    const bool create = upload || cmd.action_ == "extract";
    const bool rename = cmd.action_ == "rename";
    const bool limit = cmd.action_ == "limit";
    const bool reference = limit || rename || cmd.action_ == "verify" || cmd.action_ == "watch" ||
                           cmd.action_ == "status" || cmd.action_ == "stop";
    if (!create && !reference && cmd.action_ != "list" && cmd.action_ != "manage")
        throw std::invalid_argument("Unknown task command");
    client::ClientOptions options;
    auto& peer = cmd.peer_;
    auto& proxy = (upload || cmd.action_ == "verify") ? peer.proxy_ : cmd.extraction_.proxy_;
    std::string protocol = "http", mode = "auto";
    std::string peer_protocol = "http";
    unsigned port{}, proxy_port{}, peer_port{};
    int level{};
    po::options_description desc("netdisk task " + cmd.action_ + " [options]");
    desc.add_options()("help,h", "Show usage")("server", po::value(&options.server_),
                                               "Executing server HTTPS origin")(
        "username", po::value(&options.username_), "Executing server account")(
        "password-stdin", "Read passwords in order: server, peer, authenticated SOCKS5 proxy")(
        "tls-ca-file", po::value<std::string>(), "Trusted PEM certificates for HTTPS and gRPC")(
        "protocol", po::value(&protocol), "Control protocol: http (default) or grpc")(
        "grpc-port", po::value(&port), "gRPC TLS port on --server")(
        "work-mode", po::value(&mode), "auto, compact, dedicated or shared");
    if (create || limit)
        desc.add_options()("limit-rate", po::value<std::string>(), "Task rate (0 clears)");
    if (create || rename)
        desc.add_options()("name", po::value(&cmd.name_),
                           "Display name for the task (up to 64 Unicode code points)");
    if (rename)
        desc.add_options()("clear", "Clear the display name")(
            "instance", po::value(&cmd.instance_),
            "Expected instance ID (requires --name-version)")(
            "name-version", po::value<std::string>(),
            "Expected name version (requires --instance)");
    if (cmd.action_ == "manage")
        desc.add_options()("action", po::value(&cmd.operation_), "stop, hide or show")(
            "task", po::value(&cmd.ids_)->composing(), "Task ID, repeatable")(
            "all", po::bool_switch(&cmd.all_),
            "Select eligible tasks from one snapshot. Hide defaults to successful tasks")(
            "state", po::value(&cmd.state_), "Limit --all to one state, e.g. RUNNING or FAILED")(
            "dry-run", po::bool_switch(&cmd.dry_), "Print targets without changing tasks")(
            "yes", po::bool_switch(&cmd.yes_), "Confirm --action stop --all");
    if (cmd.action_ == "list")
        desc.add_options()("search", po::value(&cmd.search_),
                           "Match name or task ID, ignoring ASCII case")(
            "visibility", po::value(&cmd.visibility_), "visible, hidden or all (default)")(
            "watch", po::bool_switch(&cmd.watch_list_),
            "Stream task list changes as JSON Lines until interrupted");
    if (create || cmd.action_ == "watch" || cmd.action_ == "list")
        desc.add_options()(
            "watch-mode", po::value<std::string>(),
            "Progress with watch, list --watch or --wait: auto (default), wss or poll");
    if (reference)
        desc.add_options()("task", po::value(&cmd.id_), "32 lowercase hex digits");
    if (create || cmd.action_ == "verify")
        desc.add_options()("tls-hello-record-bytes", po::value<unsigned>(),
                           "Data connection ClientHello record limit")(
            "proxy-type", po::value(&proxy.type_), "http or socks5 on the server data path")(
            "proxy-host", po::value(&proxy.host_),
            "Proxy host")("proxy-port", po::value(&proxy_port),
                          "Proxy port")("proxy-username", po::value(&proxy.username_),
                                        "SOCKS5 username (also read proxy password)");
    if (cmd.action_ == "verify")
        desc.add_options()("peer", po::value(&peer.peer_),
                           "Original receiving server HTTPS origin")(
            "peer-username", po::value(&peer.username_), "Original peer account");
    if (create)
    {
        desc.add_options()("resume-mode", po::value<std::string>(),
                           "required for whole-member archive checkpoints")(
            "previous-task", po::value(&peer.previous_task_),
            "Continue a paused archive task with fresh credentials")(
            "delta", "Reuse unchanged blocks in overwrite-if-different incremental archives")(
            "incremental", "Omit identical files during verified tar transfers")(
            "compare-content", "Preflight only: hash same-size regular files on both sides")(
            "preflight", "Inspect an archive without starting a task")(
            "directory", po::value(upload ? &peer.directory_ : &cmd.extraction_.directory_),
            "Destination directory on receiving server")(
            "wait", "Wait for completion. Interrupting detaches without stopping the task");
        desc.add_options()(
            "source", po::value(&peer.sources_)->composing(),
            upload ? "File or directory on --server (repeatable)"
                   : "Local archive, HTTP(S) URL or path on --peer (repeatable with --peer)")(
            "preserve-links", "Preserve file links in tar archives (default zstd)")(
            "link-fallback", po::value<std::string>(),
            "If link creation is unsupported: error (default) or copy")(
            "relative-to", po::value<std::string>(),
            "Keep paths below this directory on the source server")("peer", po::value(&peer.peer_),
                                                                    "Peer server HTTPS origin")(
            "peer-username", po::value(&peer.username_),
            "Peer account")("peer-protocol", po::value(&peer_protocol),
                            "Server-to-server data protocol: http (HTTPS, default) or grpc")(
            "peer-grpc-port", po::value(&peer_port), "Peer gRPC TLS port (direct only)")(
            "on-conflict", po::value<std::string>(),
            "Archive extraction conflicts: error (default), overwrite, skip, skip-identical or "
            "overwrite-if-different")(
            "confirmed", "Allow replacement on verified HTTPS or gRPC upload or peer extraction")(
            "method", po::value(&peer.method_), "Archive method (default zip)")(
            "codec", po::value(&peer.codec_), "Archive codec")("level", po::value(&level),
                                                               "Compression level");
        if (upload)
            desc.add_options()("https-mode", po::value<std::string>(),
                               "HTTPS upload: verified (direct, with receipt), legacy (default) or "
                               "java (original Java server). Legacy and Java may overwrite");
        else
            desc.add_options()("sha256", po::value<std::string>(),
                               "Expected SHA-256 of the archive from --peer")(
                "source-stdin", "Read one source line after passwords, e.g. a private URL");
    }
    netdisk::tools::addNetworkOptions(desc, true);
    po::variables_map vm;
    try
    {
        po::store(po::command_line_parser(args)
                      .options(desc)
                      .style(po::command_line_style::default_style &
                             ~po::command_line_style::allow_guessing)
                      .run(),
                  vm);
        po::notify(vm);
    }
    catch (const po::error&)
    {
        throw std::invalid_argument("Invalid task options. See netdisk task " + cmd.action_ +
                                    " --help");
    }
    if (vm.count("help"))
    {
        std::cout << desc << '\n';
        return 0;
    }
    if (limit && !vm.count("limit-rate"))
        throw std::invalid_argument("Specify --limit-rate");
    if (vm.count("limit-rate"))
    {
        const auto rate = tx::parseRate(vm.at("limit-rate").as<std::string>());
        peer.limit_ = rate;
        cmd.extraction_.limit_ = rate;
    }
    if (rename)
    {
        if (vm.count("name") == vm.count("clear") ||
            vm.count("instance") != vm.count("name-version"))
            throw std::invalid_argument(
                "Specify --name or --clear, and supply --instance and --name-version together");
        if (vm.count("instance"))
        {
            const auto& value = vm.at("name-version").as<std::string>();
            const auto end = value.data() + value.size();
            const auto parsed = std::from_chars(value.data(), end, cmd.name_version_);
            if (parsed.ec != std::errc{} || parsed.ptr != end || !tx::validTaskId(cmd.instance_))
                throw std::invalid_argument("Invalid task instance or name version");
        }
    }
    if (vm.count("name"))
    {
        auto name = tx::normalizedTaskName(cmd.name_);
        if (!name || name->empty())
            throw std::invalid_argument(
                "Expected a nonempty single-line task name of at most 64 code points");
        cmd.name_ = std::move(*name);
        if (create)
        {
            if (upload || vm.count("peer"))
                peer.display_name_ = cmd.name_;
            else
                cmd.extraction_.display_name_ = cmd.name_;
        }
    }
    if (cmd.visibility_ != "all" && cmd.visibility_ != "visible" && cmd.visibility_ != "hidden")
        throw std::invalid_argument("Expected --visibility visible, hidden or all");
    if (cmd.action_ == "manage")
    {
        using A = tx::TaskManagementAction;
        for (auto action : {A::stop, A::hide, A::show})
            if (cmd.operation_ == tx::actionName(action))
                cmd.management_ = action;
        if (cmd.management_ == A{} || cmd.all_ != cmd.ids_.empty() ||
            (!cmd.all_ && vm.count("state")))
            throw std::invalid_argument(
                "Specify an action and either --task or --all [--state STATE]");
        if (cmd.all_ && cmd.management_ == A::stop && !cmd.dry_ && !cmd.yes_)
            throw std::invalid_argument("Stopping all matching tasks requires --yes");
        std::set<std::string_view> seen;
        for (const auto& id : cmd.ids_)
            if (!tx::validTaskId(id) || !seen.insert(id).second)
                throw std::invalid_argument("Invalid or duplicate task ID");
        if (vm.count("state"))
        {
            using enum tx::TaskState;
            bool valid = false;
            for (auto state : {queued, running, stopping, succeeded, failed, stopped, uncertain})
                if (cmd.state_ == tx::stateName(state))
                    valid = true;
            if (!valid)
                throw std::invalid_argument("Unknown task state");
        }
    }
    cmd.preflight_ = vm.count("preflight") != 0;
    if (cmd.preflight_ && vm.count("wait"))
        throw std::invalid_argument("--preflight cannot wait for a task");
    if (vm.count("watch-mode"))
    {
        if (cmd.action_ == "list" && !cmd.watch_list_)
            throw std::invalid_argument("--watch-mode requires list --watch");
        if (create && !vm.count("wait"))
            throw std::invalid_argument("--watch-mode requires watch or --wait");
        const auto& value = vm.at("watch-mode").as<std::string>();
        if (value == "poll")
            cmd.watch_mode_ = client::WatchMode::poll;
        else if (value == "wss")
            cmd.watch_mode_ = client::WatchMode::wss;
        else if (value != "auto")
            throw std::invalid_argument("Expected --watch-mode auto, wss or poll");
    }
    if (options.server_.empty() || options.username_.empty())
        throw std::invalid_argument("Specify --server and --username");
    if (protocol == "grpc" && port && port <= 65535)
    {
        options.protocol_ = client::Protocol::grpc;
        options.grpc_port_ = static_cast<std::uint16_t>(port);
    }
    else if (protocol != "http" || vm.count("grpc-port"))
        throw std::invalid_argument("Check --protocol and --grpc-port");
    if (cmd.action_ == "verify" && (peer.peer_.empty() || peer.username_.empty()))
        throw std::invalid_argument("Specify --peer and --peer-username");
    if (vm.count("proxy-type") || vm.count("proxy-host") || vm.count("proxy-port") ||
        vm.count("proxy-username"))
    {
        if (proxy.host_.empty() || !proxy_port || proxy_port > 65535 ||
            (proxy.type_ != "http" && proxy.type_ != "socks5") ||
            (vm.count("proxy-username") && (proxy.type_ != "socks5" || proxy.username_.empty())))
            throw std::invalid_argument("Check proxy options");
        proxy.port_ = static_cast<std::uint16_t>(proxy_port);
    }
    if (vm.count("tls-hello-record-bytes"))
        proxy.hello_bytes_ = vm.at("tls-hello-record-bytes").as<unsigned>();
    if (reference && !tx::validTaskId(cmd.id_))
        throw std::invalid_argument("Specify a valid --task");
    if (create)
    {
        if (!vm.count("directory") ||
            (upload ? peer.directory_ : cmd.extraction_.directory_).empty())
            throw std::invalid_argument("Specify --directory");
        if (vm.count("source") + vm.count("source-stdin") != 1)
            throw std::invalid_argument("Specify one source option");
        const bool pull = !upload && vm.count("peer");
        if ((upload || pull) && (peer.peer_.empty() || peer.username_.empty()))
            throw std::invalid_argument("Specify --peer and --peer-username");
        if (pull)
        {
            if (vm.count("source-stdin"))
                throw std::invalid_argument("Archive pull requires --source");
            peer.directory_ = std::move(cmd.extraction_.directory_);
            if (vm.count("sha256"))
                cmd.expected_ = tx::binary(vm.at("sha256").as<std::string>(), 32);
        }
        else if (!upload)
        {
            if (vm.count("peer-username") || vm.count("peer-protocol") ||
                vm.count("peer-grpc-port") || vm.count("method") || vm.count("codec") ||
                vm.count("level") || vm.count("confirmed") || vm.count("on-conflict") ||
                vm.count("sha256") || peer.sources_.size() > 1)
                throw std::invalid_argument("Multiple paths and archive options require --peer");
            if (!peer.sources_.empty())
                cmd.extraction_.source_ = std::move(peer.sources_.front());
        }
        if (vm.count("level"))
            peer.level_ = level;
        if (vm.count("https-mode"))
        {
            const auto& https = vm.at("https-mode").as<std::string>();
            if (peer_protocol != "http" ||
                (https != "verified" && https != "legacy" && https != "java"))
                throw std::invalid_argument(
                    "Expected --https-mode verified, legacy or java with HTTPS");
            peer.verified_https_ = https == "verified";
            peer.java_compatible_ = https == "java";
        }
        if (peer.verified_https_)
        {
            if (vm.count("peer-grpc-port"))
                throw std::invalid_argument("Verified HTTPS upload requires an HTTPS target");
        }
        else if (peer_protocol == "grpc" && peer_port && peer_port <= 65535)
        {
            peer.peer_protocol_ = tx::PeerProtocol::grpc;
            peer.peer_grpc_port_ = static_cast<std::uint16_t>(peer_port);
        }
        else if (peer_protocol != "http" || vm.count("peer-grpc-port") ||
                 (!pull && vm.count("confirmed")))
            throw std::invalid_argument(
                "Check --peer-protocol, --peer-grpc-port, --confirmed and proxy options");
        peer.links_ =
            archiveLinks(vm, peer.method_,
                         pull || (upload && (peer.verified_https_ || peer_protocol == "grpc")));
        peer.conflict_ = archiveConflictPolicy(
            vm, pull || (upload && (peer.verified_https_ || peer_protocol == "grpc")), peer.links_);
        peer.delta_ = vm.count("delta") != 0;
        if (peer.delta_ &&
            peer.conflict_ !=
                netdisk::utils::compression::ArchiveConflictPolicy::overwrite_if_different)
            throw std::invalid_argument("--delta requires --on-conflict overwrite-if-different");
        peer.incremental_ = vm.count("incremental") != 0 || vm.count("delta") != 0;
        if (vm.count("resume-mode") || vm.count("previous-task"))
        {
            if ((vm.count("resume-mode") && vm.at("resume-mode").as<std::string>() != "required") ||
                (vm.count("previous-task") && !tx::validTaskId(peer.previous_task_)))
                throw std::invalid_argument("Invalid archive resume options");
            peer.resume_ = peer.incremental_ = true;
            if (peer.method_.empty())
                peer.method_ = "zstd";
        }

        if (peer.incremental_ &&
            (vm.count("compare-content") || vm.count("sha256") ||

             (!pull && (!upload || (!peer.verified_https_ && peer_protocol != "grpc"))) ||
             !comparesExisting(peer.conflict_) ||
             !netdisk::utils::compression::supportsIncremental(peer.method_)))
            throw std::invalid_argument("--incremental requires verified tar transfer with "
                                        "skip-identical or overwrite-if-different");

        if (vm.count("relative-to"))
        {
            const auto& base = vm.at("relative-to").as<std::string>();
            if (base.empty() ||
                (!pull && (!upload || (!peer.verified_https_ && peer_protocol != "grpc"))))
                throw std::invalid_argument("--relative-to requires verified HTTPS or gRPC upload, "
                                            "or extraction from --peer");
            peer.base_path_ = base;
        }
        cmd.wait_ = vm.count("wait") != 0;
    }
    options.progress_ = [](const client::Progress& p)
    {
        std::cerr << json::serialize(json::object{
                         { "phase", p.phase_},
                         {"taskId",  p.task_}
        })
                  << std::endl;
    };
    netdisk::tools::readNetworkOptions(options, vm, true);
    if (vm.count("tls-ca-file"))
        options.trust_ = netdisk::utils::ssl::TrustStore(vm.at("tls-ca-file").as<std::string>());
    options.compare_content_ = vm.count("compare-content") != 0;
    if (options.compare_content_ && (!vm.count("preflight") || !comparesExisting(peer.conflict_) ||
                                     (!upload && !vm.count("peer"))))
        throw std::invalid_argument("--compare-content requires --preflight with skip-identical or "
                                    "overwrite-if-different and verified archive extraction");
    netdisk::tools::PreflightDisplay preflight_display;
    if (vm.count("preflight"))
        options.preflight_progress_ = std::ref(preflight_display);
    TransferRuntime runtime(options, mode);

    const bool pipe = vm.count("password-stdin") != 0;
    if (!pipe)
        std::cerr << "Executing server ";
    cmd.password_ = password(pipe);
    if (upload || !peer.peer_.empty())
    {
        if (!pipe)
            std::cerr << (upload || cmd.action_ == "verify" ? "Receiving server "
                                                            : "Source server ");
        peer.password_ = password(pipe);
    }
    if (!proxy.username_.empty())
    {
        if (!pipe)
            std::cerr << "SOCKS5 ";
        proxy.password_ = password(pipe);
    }
    if (cmd.action_ == "extract" && vm.count("peer"))
        peer.proxy_ = std::move(proxy);
    netdisk::tools::readProxyPassword(options, pipe);
    if (vm.count("source-stdin"))
    {
        if (!pipe)
            std::cerr << "Archive source ";
        cmd.extraction_.source_ = password(pipe);
    }
    int code = 0;
    try
    {
        const int rc = runtime.run(run(options, cmd, code));
        return rc ? rc : code;
    }
    catch (const client::UnconfirmedTask& error)
    {
        std::cerr << error.what() << '\n';
        return 2;
    }
}
