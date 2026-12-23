#pragma once

#include "netdisk-cpp/service/generic/transfer/ArchivePreflight.hpp"
#include "netdisk-cpp/utils/compression/ArchiveConflict.hpp"

#include "netdisk-cpp/client/ClientOptions.hpp"
#include "netdisk-cpp/service/generic/transfer/TaskListUpdate.hpp"
#include "netdisk-cpp/service/generic/transfer/TaskManagement.hpp"
#include "netdisk-cpp/service/generic/transfer/TaskNaming.hpp"
#include "netdisk-cpp/utils/compression/ArchiveLinks.hpp"

#include <functional>
#include <memory>
#include <stdexcept>

#include <boost/cobalt/task.hpp>

namespace netdisk::client
{
    using TaskListUpdate = service::transfer::TaskListUpdate;
    using TaskListConsumer = std::function<void(const TaskListUpdate&)>;
    using TaskSnapshot = service::transfer::TaskSnapshot;
    enum class WatchMode
    {
        automatic,
        wss,
        poll
    };

    // Reset the rate baseline on the first snapshot and after a connection interruption.
    using TaskConsumer = std::function<void(const TaskSnapshot&, bool reset)>;

    struct TaskProxy
    {
            std::string type_, host_, username_, password_;
            std::uint16_t port_{};
            std::optional<unsigned> hello_bytes_;
    };
    struct ExtractionOptions
    {
            std::string source_, directory_;
            TaskProxy proxy_;
            std::string display_name_;
            std::optional<std::uint64_t> limit_;
    };
    struct PeerArchiveOptions
    {
            std::string peer_, username_, password_, directory_;
            std::vector<std::string> sources_;
            std::string method_{"zip"}, codec_;
            std::optional<int> level_;
            service::transfer::PeerProtocol peer_protocol_{service::transfer::PeerProtocol::https};
            std::uint16_t peer_grpc_port_{};
            utils::compression::ArchiveConflictPolicy conflict_{};
            TaskProxy proxy_;
            bool verified_https_{};
            bool java_compatible_{};
            std::string display_name_;
            std::optional<std::uint64_t> limit_;
            std::optional<std::string> base_path_;
            utils::compression::ArchiveLinks links_{};
            bool incremental_{}, delta_{};
            bool resume_{};
            std::string previous_task_;
    };
    using BatchUploadOptions = PeerArchiveOptions;
    struct UnconfirmedTask : std::runtime_error
    {
            using runtime_error::runtime_error;
    };

    // One signed-in control session. Remote paths are interpreted by the executing server.
    class TransferTaskClient
    {
            struct Impl;
            std::unique_ptr<Impl> impl_;
            auto startPeer(PeerArchiveOptions request, bool pull, std::string expected)
                -> boost::cobalt::task<TaskSnapshot>;

        public:
            explicit TransferTaskClient(ClientOptions options);
            ~TransferTaskClient();
            TransferTaskClient(const TransferTaskClient&) = delete;
            auto operator=(const TransferTaskClient&) -> TransferTaskClient& = delete;

            auto login(std::string password) -> boost::cobalt::task<void>;
            auto inspectExtraction(ExtractionOptions request)
                -> boost::cobalt::task<service::transfer::PreflightReport>;
            auto inspectArchive(PeerArchiveOptions request, bool pull, std::string expected = {})
                -> boost::cobalt::task<service::transfer::PreflightReport>;
            auto startExtraction(ExtractionOptions request) -> boost::cobalt::task<TaskSnapshot>;
            auto startPull(PeerArchiveOptions request, std::string expected = {})
                -> boost::cobalt::task<TaskSnapshot>;
            auto verify(std::string id, PeerArchiveOptions peer)
                -> boost::cobalt::task<TaskSnapshot>;
            auto startUpload(BatchUploadOptions request) -> boost::cobalt::task<TaskSnapshot>;
            auto list() -> boost::cobalt::task<std::vector<TaskSnapshot>>;
            auto setRate(service::transfer::TaskRateRequest request)
                -> boost::cobalt::task<TaskSnapshot>;
            auto rename(service::transfer::RenameTaskRequest request)
                -> boost::cobalt::task<TaskSnapshot>;
            auto managementLimit() const -> std::size_t;
            auto manage(service::transfer::TaskManagementRequest request)
                -> boost::cobalt::task<service::transfer::TaskManagementResults>;
            auto watchList(TaskListConsumer consume, WatchMode mode = WatchMode::automatic)
                -> boost::cobalt::task<void>;
            auto status(std::string id) -> boost::cobalt::task<TaskSnapshot>;
            auto watch(TaskSnapshot initial, TaskConsumer consume,
                       WatchMode mode = WatchMode::automatic) -> boost::cobalt::task<TaskSnapshot>;
            auto stop(std::string id) -> boost::cobalt::task<TaskSnapshot>;
    };
} // namespace netdisk::client
