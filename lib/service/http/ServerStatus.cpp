#include "netdisk-cpp/service/http/ServerStatus.hpp"

#include <charconv>

namespace netdisk::service::http::status_wire
{
    namespace
    {
        namespace work = core::work;
        void require(bool condition)
        {
            if (!condition)
                throw std::invalid_argument("Invalid server status");
        }
        auto nanos(std::uint64_t n) -> std::chrono::nanoseconds
        {
            require(n <= static_cast<std::uint64_t>(std::chrono::nanoseconds::max().count()));
            return std::chrono::nanoseconds(n);
        }
        auto number(const json::value& v) -> std::uint64_t
        {
            const auto& s = v.as_string();
            std::uint64_t n{};
            auto [last, ec] = std::from_chars(s.data(), s.data() + s.size(), n);
            require(ec == std::errc{} && last == s.data() + s.size());
            return n;
        }
        auto small(const json::value& v) -> unsigned
        {
            require(v.is_int64() || v.is_uint64());
            return v.to_number<unsigned>();
        }
        auto encode(const work::PoolStatistics& r) -> json::object
        {
            json::object o;
            o["threads"] = r.threads_;
            o["target"] = r.target_;
            o["running"] = r.running_;
            o["queued"] = r.queued_;
            o["waiting"] = r.waiting_;
            o["peakRunning"] = r.peak_running_;
            o["peakQueued"] = r.peak_queued_;
            o["peakWaiting"] = r.peak_waiting_;
            o["dispatched"] = std::to_string(r.dispatched_);
            o["submitted"] = std::to_string(r.submitted_);
            o["completed"] = std::to_string(r.completed_);
            o["cancelled"] = std::to_string(r.cancelled_);
            o["failed"] = std::to_string(r.failed_);
            o["rejected"] = std::to_string(r.rejected_);
            o["totalWaitNs"] = std::to_string(r.total_wait_.count());
            o["averageWaitNs"] = std::to_string(r.averageWait().count());
            o["maxWaitNs"] = std::to_string(r.max_wait_.count());
            return o;
        }
        auto decodePoolStatus(const json::object& o) -> work::PoolStatistics
        {
            work::PoolStatistics r;
            r.threads_ = small(o.at("threads"));
            r.target_ = small(o.at("target"));
            r.running_ = small(o.at("running"));
            r.queued_ = small(o.at("queued"));
            r.waiting_ = small(o.at("waiting"));
            r.peak_running_ = small(o.at("peakRunning"));
            r.peak_queued_ = small(o.at("peakQueued"));
            r.peak_waiting_ = small(o.at("peakWaiting"));
            r.dispatched_ = number(o.at("dispatched"));
            r.submitted_ = number(o.at("submitted"));
            r.completed_ = number(o.at("completed"));
            r.cancelled_ = number(o.at("cancelled"));
            r.failed_ = number(o.at("failed"));
            r.rejected_ = number(o.at("rejected"));
            r.total_wait_ = nanos(number(o.at("totalWaitNs")));
            require(r.averageWait() == nanos(number(o.at("averageWaitNs"))));
            r.max_wait_ = nanos(number(o.at("maxWaitNs")));
            return r;
        }
        auto encode(const work::WorkStatistics& r) -> json::object
        {
            json::object o;
            o["mode"] = work::modeName(r.mode_);
            if (r.cpu_busy_)
                o["cpuBusy"] = *r.cpu_busy_;
            else
                o["cpuBusy"] = nullptr;
            o["cooldownSeconds"] = r.cooldown_seconds_;
            o["modeChanges"] = std::to_string(r.mode_changes_);
            o["targetChanges"] = std::to_string(r.target_changes_);
            o["sharedTasks"] = std::to_string(r.shared_tasks_);
            o["transfers"] = r.transfers_;
            o["reason"] = r.last_adjustment_;
            o["provisionFailures"] = std::to_string(r.provision_failures_);
            o["general"] = encode(r.general_);
            o["archive"] = encode(r.archive_);
            o["upload"] = encode(r.upload_);
            o["extraction"] = encode(r.extraction_);
            o["login"] = encode(r.login_);
            return o;
        }
        auto decodeWorkStatus(const json::object& o) -> work::WorkStatistics
        {
            work::WorkStatistics r;
            r.mode_ = work::parseWorkMode(std::string_view(o.at("mode").as_string()));
            if (!o.at("cpuBusy").is_null())
                r.cpu_busy_ = small(o.at("cpuBusy"));
            r.cooldown_seconds_ = small(o.at("cooldownSeconds"));
            r.mode_changes_ = number(o.at("modeChanges"));
            r.target_changes_ = number(o.at("targetChanges"));
            r.shared_tasks_ = number(o.at("sharedTasks"));
            r.transfers_ = small(o.at("transfers"));
            r.last_adjustment_ = runtime::reason(std::string_view(o.at("reason").as_string()));
            r.provision_failures_ = number(o.at("provisionFailures"));
            r.general_ = decodePoolStatus(o.at("general").as_object());
            r.archive_ = decodePoolStatus(o.at("archive").as_object());
            r.upload_ = decodePoolStatus(o.at("upload").as_object());
            r.extraction_ = decodePoolStatus(o.at("extraction").as_object());
            r.login_ = decodePoolStatus(o.at("login").as_object());
            return r;
        }
        auto encode(const transfer::AdmissionStatistics& r) -> json::object
        {
            json::object o;
            o["sending"] = r.sending_;
            o["receiving"] = r.receiving_;
            o["maxSending"] = r.limits_.sending_;
            o["maxReceiving"] = r.limits_.receiving_;
            o["maxUserTransfers"] = r.limits_.per_user_;
            o["maxSendRate"] = std::to_string(r.limits_.send_);
            o["maxReceiveRate"] = std::to_string(r.limits_.receive_);
            o["maxUserSendRate"] = std::to_string(r.limits_.user_send_);
            o["maxUserReceiveRate"] = std::to_string(r.limits_.user_receive_);
            o["rejectedSend"] = std::to_string(r.rejected_send_);
            o["rejectedReceive"] = std::to_string(r.rejected_receive_);
            o["rejectedUser"] = std::to_string(r.rejected_user_);
            return o;
        }
        auto decodeTransferStatus(const json::object& o) -> transfer::AdmissionStatistics
        {
            transfer::AdmissionStatistics r;
            r.sending_ = small(o.at("sending"));
            r.receiving_ = small(o.at("receiving"));
            r.limits_.sending_ = small(o.at("maxSending"));
            r.limits_.receiving_ = small(o.at("maxReceiving"));
            r.limits_.per_user_ = small(o.at("maxUserTransfers"));
            r.limits_.send_ = number(o.at("maxSendRate"));
            r.limits_.receive_ = number(o.at("maxReceiveRate"));
            r.limits_.user_send_ = number(o.at("maxUserSendRate"));
            r.limits_.user_receive_ = number(o.at("maxUserReceiveRate"));
            r.rejected_send_ = number(o.at("rejectedSend"));
            r.rejected_receive_ = number(o.at("rejectedReceive"));
            r.rejected_user_ = number(o.at("rejectedUser"));
            return r;
        }
    } // namespace
    auto encode(const runtime::ServerStatus& r) -> json::object
    {
        json::object o;
        o["version"] = 1;
        o["instance"] = r.instance_;
        o["sequence"] = std::to_string(r.sequence_);
        o["uptimeMs"] = std::to_string(r.uptime_ms_);
        o["work"] = encode(r.work_);
        o["transfer"] = encode(r.transfer_);
        return o;
    }
    auto decode(const json::object& o) -> runtime::ServerStatus
    {
        runtime::ServerStatus r;
        require(o.at("version") == 1);
        r.instance_ = std::string_view(o.at("instance").as_string());
        r.sequence_ = number(o.at("sequence"));
        r.uptime_ms_ = number(o.at("uptimeMs"));
        r.work_ = decodeWorkStatus(o.at("work").as_object());
        r.transfer_ = decodeTransferStatus(o.at("transfer").as_object());
        runtime::validate(r);
        return r;
    }
} // namespace netdisk::service::http::status_wire
