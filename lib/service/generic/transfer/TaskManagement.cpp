#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferTaskService.hpp"

#include <array>
#include <chrono>
#include <set>

#include <boost/asio/post.hpp>
#include <boost/cobalt.hpp>

namespace netdisk::service::transfer
{
    namespace asio = boost::asio;
    namespace cobalt = boost::cobalt;
    namespace work = core::work;

    auto managementName(TaskManagementResult result) -> std::string_view
    {
        constexpr std::array names{
            "",          "STOP_REQUESTED", "ALREADY_STOPPING", "ALREADY_FINISHED",
            "HIDDEN",    "ALREADY_HIDDEN", "RESTORED",         "ALREADY_VISIBLE",
            "NOT_FOUND", "STALE_INSTANCE", "INVALID_STATE",    "BUSY"};
        return names.at(static_cast<unsigned>(result));
    }

    auto actionName(TaskManagementAction action) -> std::string_view
    {
        constexpr std::array names{"", "stop", "hide", "show"};
        return names.at(static_cast<unsigned>(action));
    }

    auto validManagement(const TaskManagementRequest& request) -> bool
    {
        using enum TaskManagementAction;
        if ((request.action_ != stop && request.action_ != hide && request.action_ != show) ||
            request.tasks_.empty() || request.tasks_.size() > task_management_limit)
            return false;
        std::set<std::string_view> ids;
        for (const auto& ref : request.tasks_)
            if (!validTaskId(ref.id_) || !validTaskId(ref.instance_id_) ||
                !ids.insert(ref.id_).second)
                return false;
        return true;
    }

    auto TransferTaskService::manage(std::int64_t owner, TaskManagementRequest request)
        -> cobalt::task<std::expected<TaskManagementResults, TaskError>>
    {
        using enum TaskManagementResult;
        if (!validManagement(request))
            co_return std::unexpected(TaskError::invalid);
        const auto now = []
        {
            using namespace std::chrono;
            return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
        };
        const bool stop = request.action_ == TaskManagementAction::stop;
        const bool hide = request.action_ == TaskManagementAction::hide;
        TaskManagementResults results;
        for (auto& ref : request.tasks_)
            results.push_back({std::move(ref), not_found});
        repository::TaskVisibilityChanges changes;
        std::vector<std::size_t> indices;
        bool notify = false;
        auto apply = [&]() -> std::optional<TaskError>
        {
            if (draining_)
                return TaskError::draining;
            if (storage_failed_ && !stop)
                return TaskError::unavailable;
            const auto time = now();
            for (std::size_t i = 0; i < results.size(); ++i)
            {
                auto& [ref, result] = results[i];
                auto row = store_->find(owner, ref.id_, time);
                if (!row)
                    continue;
                const Key key{owner, ref.id_};
                auto it = entries_.find(key);
                if (row->info_.instance_id_ != ref.instance_id_)
                    result = stale_instance;
                else if (checking_.contains(key))
                    result = busy;
                else if (stop)
                {
                    if (row->phase_ == repository::TaskPhase::finished)
                        result = already_finished;
                    else if (it == entries_.end() || !it->second.session_)
                        result = invalid_state;
                    else if (it->second.info_.state_ == TaskState::stopping)
                        result = already_stopping;
                    else
                    {
                        cancel(it->second);
                        result = stop_requested;
                        notify = true;
                    }
                }
                else if (row->phase_ != repository::TaskPhase::finished ||
                         row->info_.state_ == TaskState::uncertain)
                    result = invalid_state;
                else
                {
                    indices.push_back(i);
                    changes.push_back({ref.id_, row->sequence_, row->revision_});
                }
            }
            return {};
        };
        // An accepted batch must finish publishing its results even if the caller disconnects.
        co_await cobalt::this_coro::reset_cancellation_state(asio::disable_cancellation());
        if (auto error = co_await asio::post(std::move(apply), registry_, cobalt::use_op))
            co_return std::unexpected(*error);

        if (!changes.empty())
        {
            auto write = [&] { return store_->setVisibility(owner, changes, hide, now()); };
            repository::TaskVisibilityResults saved;
            try
            {
                if (store_->capabilities().inline_access_)
                    saved = write();
                else
                    saved = co_await work::run(workers_, work::WorkKind::file, write);
            }
            catch (const work::WorkException& e)
            {
                co_return std::unexpected(e.code() == work::WorkError::busy ? TaskError::busy
                                                                            : TaskError::draining);
            }
            catch (const std::exception&)
            {
                co_return std::unexpected(TaskError::unavailable);
            }
            using R = repository::TaskVisibilityResult;
            for (std::size_t i = 0; i < saved.size(); ++i)
            {
                auto& result = results[indices[i]].result_;
                switch (saved[i])
                {
                case R::changed:
                    result = hide ? hidden : restored;
                    notify = true;
                    break;
                case R::unchanged:
                    result = hide ? already_hidden : already_visible;
                    break;
                case R::missing:
                    result = not_found;
                    break;
                case R::stale:
                    result = stale_instance;
                    break;
                case R::busy:
                    result = busy;
                    break;
                case R::invalid:
                    result = invalid_state;
                    break;
                }
            }
        }
        if (notify)
            observer_.changed(owner);
        co_return results;
    }
} // namespace netdisk::service::transfer
