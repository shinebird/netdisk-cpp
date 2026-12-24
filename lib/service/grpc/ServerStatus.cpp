#include "netdisk-cpp/service/grpc/ServerStatus.hpp"

namespace netdisk::service::grpc::status_wire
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
        void encode(const work::PoolStatistics& r, pb::PoolStatus& o)
        {
            o.set_threads(r.threads_);
            o.set_target(r.target_);
            o.set_running(r.running_);
            o.set_queued(r.queued_);
            o.set_waiting(r.waiting_);
            o.set_peak_running(r.peak_running_);
            o.set_peak_queued(r.peak_queued_);
            o.set_peak_waiting(r.peak_waiting_);
            o.set_dispatched(r.dispatched_);
            o.set_submitted(r.submitted_);
            o.set_completed(r.completed_);
            o.set_cancelled(r.cancelled_);
            o.set_failed(r.failed_);
            o.set_rejected(r.rejected_);
            o.set_total_wait_ns(r.total_wait_.count());
            o.set_average_wait_ns(r.averageWait().count());
            o.set_max_wait_ns(r.max_wait_.count());
        }
        auto decode(const pb::PoolStatus& o) -> work::PoolStatistics
        {
            work::PoolStatistics r;
            r.threads_ = o.threads();
            r.target_ = o.target();
            r.running_ = o.running();
            r.queued_ = o.queued();
            r.waiting_ = o.waiting();
            r.peak_running_ = o.peak_running();
            r.peak_queued_ = o.peak_queued();
            r.peak_waiting_ = o.peak_waiting();
            r.dispatched_ = o.dispatched();
            r.submitted_ = o.submitted();
            r.completed_ = o.completed();
            r.cancelled_ = o.cancelled();
            r.failed_ = o.failed();
            r.rejected_ = o.rejected();
            r.total_wait_ = nanos(o.total_wait_ns());
            require(r.averageWait() == nanos(o.average_wait_ns()));
            r.max_wait_ = nanos(o.max_wait_ns());
            return r;
        }
        void encode(const work::WorkStatistics& r, pb::WorkStatus& o)
        {
            o.set_mode(std::string(work::modeName(r.mode_)));
            if (r.cpu_busy_)
                o.set_cpu_busy(*r.cpu_busy_);
            o.set_cooldown_seconds(r.cooldown_seconds_);
            o.set_mode_changes(r.mode_changes_);
            o.set_target_changes(r.target_changes_);
            o.set_shared_tasks(r.shared_tasks_);
            o.set_transfers(r.transfers_);
            o.set_reason(std::string(r.last_adjustment_));
            o.set_provision_failures(r.provision_failures_);
            encode(r.general_, *o.mutable_general());
            encode(r.archive_, *o.mutable_archive());
            encode(r.upload_, *o.mutable_upload());
            encode(r.extraction_, *o.mutable_extraction());
            encode(r.login_, *o.mutable_login());
        }
        auto decode(const pb::WorkStatus& o) -> work::WorkStatistics
        {
            work::WorkStatistics r;
            r.mode_ = work::parseWorkMode(o.mode());
            if (o.has_cpu_busy())
                r.cpu_busy_ = o.cpu_busy();
            r.cooldown_seconds_ = o.cooldown_seconds();
            r.mode_changes_ = o.mode_changes();
            r.target_changes_ = o.target_changes();
            r.shared_tasks_ = o.shared_tasks();
            r.transfers_ = o.transfers();
            r.last_adjustment_ = runtime::reason(o.reason());
            r.provision_failures_ = o.provision_failures();
            require(o.has_general());
            r.general_ = decode(o.general());
            require(o.has_archive());
            r.archive_ = decode(o.archive());
            require(o.has_upload());
            r.upload_ = decode(o.upload());
            require(o.has_extraction());
            r.extraction_ = decode(o.extraction());
            require(o.has_login());
            r.login_ = decode(o.login());
            return r;
        }
        void encode(const transfer::AdmissionStatistics& r, pb::TransferStatus& o)
        {
            o.set_sending(r.sending_);
            o.set_receiving(r.receiving_);
            o.set_max_sending(r.limits_.sending_);
            o.set_max_receiving(r.limits_.receiving_);
            o.set_max_user_transfers(r.limits_.per_user_);
            o.set_max_send_rate(r.limits_.send_);
            o.set_max_receive_rate(r.limits_.receive_);
            o.set_max_user_send_rate(r.limits_.user_send_);
            o.set_max_user_receive_rate(r.limits_.user_receive_);
            o.set_rejected_send(r.rejected_send_);
            o.set_rejected_receive(r.rejected_receive_);
            o.set_rejected_user(r.rejected_user_);
        }
        auto decode(const pb::TransferStatus& o) -> transfer::AdmissionStatistics
        {
            transfer::AdmissionStatistics r;
            r.sending_ = o.sending();
            r.receiving_ = o.receiving();
            r.limits_.sending_ = o.max_sending();
            r.limits_.receiving_ = o.max_receiving();
            r.limits_.per_user_ = o.max_user_transfers();
            r.limits_.send_ = o.max_send_rate();
            r.limits_.receive_ = o.max_receive_rate();
            r.limits_.user_send_ = o.max_user_send_rate();
            r.limits_.user_receive_ = o.max_user_receive_rate();
            r.rejected_send_ = o.rejected_send();
            r.rejected_receive_ = o.rejected_receive();
            r.rejected_user_ = o.rejected_user();
            return r;
        }
    } // namespace
    void encode(const runtime::ServerStatus& r, pb::GetServerStatusResponse& o)
    {
        o.set_version(1);
        o.set_instance(std::string(r.instance_));
        o.set_sequence(r.sequence_);
        o.set_uptime_ms(r.uptime_ms_);
        encode(r.work_, *o.mutable_work());
        encode(r.transfer_, *o.mutable_transfer());
    }
    auto decode(const pb::GetServerStatusResponse& o) -> runtime::ServerStatus
    {
        runtime::ServerStatus r;
        require(o.version() == 1);
        r.instance_ = o.instance();
        r.sequence_ = o.sequence();
        r.uptime_ms_ = o.uptime_ms();
        require(o.has_work());
        r.work_ = decode(o.work());
        require(o.has_transfer());
        r.transfer_ = decode(o.transfer());
        runtime::validate(r);
        return r;
    }
} // namespace netdisk::service::grpc::status_wire
