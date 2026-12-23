#include "netdisk-cpp/service/generic/transfer/TaskNaming.hpp"
#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferLimits.hpp"
#include "netdisk-cpp/service/generic/transfer/TransferTaskService.hpp"

#include <chrono>

#include <boost/asio/post.hpp>
#include <boost/cobalt.hpp>

#include <boost/locale/utf.hpp>

namespace netdisk::service::transfer
{
    auto normalizedTaskName(std::string_view text) -> std::optional<std::string>
    {
        using namespace boost::locale::utf;
        auto current = text.begin();
        auto first = text.end();
        auto last = first;
        std::size_t count = 0;
        std::size_t length = 0;
        while (current != text.end())
        {
            const auto start = current;
            const auto point = utf_traits<char>::decode(current, text.end());
            if (!is_valid_codepoint(point) || point < 0x20 || (point >= 0x7f && point <= 0x9f) ||
                point == 0x2028 || point == 0x2029)
                return {};
            // Trim Unicode space separators, keeping interior spaces intact.
            if (point == 0x20 || point == 0xa0 || point == 0x1680 ||
                (point >= 0x2000 && point <= 0x200a) || point == 0x202f || point == 0x205f ||
                point == 0x3000)
            {
                if (first != text.end())
                    ++count;
                continue;
            }
            if (first == text.end())
                first = start;
            last = current;
            length = ++count;
        }
        if (length > task_name_points || static_cast<std::size_t>(last - first) > task_name_bytes)
            return {};
        return std::string(first, last);
    }

    auto TransferTaskService::setRate(std::int64_t owner, TaskRateRequest request)
        -> boost::cobalt::task<TaskResult>
    {
        namespace asio = boost::asio;
        namespace cobalt = boost::cobalt;
        namespace work = core::work;
        using R = repository::TaskNameResult;

        const auto& ref = request.task_;
        if (request.rate_ > max_rate || !validTaskId(ref.id_) || !validTaskId(ref.instance_id_))
            co_return std::unexpected(TaskError::invalid);
        const auto now = []
        {
            using namespace std::chrono;
            return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
        };
        repository::TaskRateChange change{ref.id_, 0, request.expected_version_, request.rate_};
        auto begin = [&]() -> std::optional<TaskError>
        {
            if (draining_)
                return TaskError::draining;
            if (storage_failed_)
                return TaskError::unavailable;
            auto row = store_->find(owner, ref.id_, now());
            if (!row)
                return TaskError::missing;
            if (row->info_.instance_id_ != ref.instance_id_ ||
                row->info_.limit_version_ != request.expected_version_)
                return TaskError::conflict;
            auto it = entries_.find({owner, ref.id_});
            if (it == entries_.end() || !it->second.session_ || it->second.session_->local_ ||
                it->second.info_.state_ == TaskState::stopping)
                return TaskError::conflict;
            change.sequence_ = row->sequence_;
            return {};
        };
        co_await cobalt::this_coro::reset_cancellation_state(asio::disable_cancellation());
        if (auto error = co_await asio::post(std::move(begin), registry_, cobalt::use_op))
            co_return std::unexpected(*error);

        auto write = [&] { return store_->setRate(owner, std::move(change), now()); };
        R result;
        try
        {
            if (store_->capabilities().inline_access_)
                result = write();
            else
                result = co_await work::run(workers_, work::WorkKind::file, write);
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
        if (result == R::missing)
            co_return std::unexpected(TaskError::missing);
        if (result == R::conflict || result == R::stale)
            co_return std::unexpected(TaskError::conflict);
        auto finish = [&]() -> TaskResult
        {
            if (result == R::changed)
                observer_.changed(owner);
            auto row = store_->find(owner, ref.id_, now());
            if (!row)
                return std::unexpected(TaskError::missing);
            if (row->info_.instance_id_ != ref.instance_id_ ||
                row->info_.limit_version_ !=
                    request.expected_version_ + (result == R::changed ? 1U : 0U))
                return std::unexpected(TaskError::conflict);
            if (auto it = entries_.find({owner, ref.id_});
                it != entries_.end() && it->second.session_)
            {
                auto& rec = it->second;
                rec.info_.limit_ = request.rate_;
                rec.info_.limit_version_ = row->info_.limit_version_;
                rec.session_->policy_->rate_ = request.rate_;
            }
            return snapshot(*row);
        };
        co_return co_await asio::post(std::move(finish), registry_, cobalt::use_op);
    }
    auto TransferTaskService::rename(std::int64_t owner, RenameTaskRequest request)
        -> boost::cobalt::task<TaskResult>
    {
        namespace asio = boost::asio;
        namespace cobalt = boost::cobalt;
        namespace work = core::work;
        using R = repository::TaskNameResult;

        auto name = normalizedTaskName(request.display_name_);
        const auto& ref = request.task_;
        if (!name || !validTaskId(ref.id_) || !validTaskId(ref.instance_id_))
            co_return std::unexpected(TaskError::invalid);
        const auto now = []
        {
            using namespace std::chrono;
            return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
        };
        repository::TaskNameChange change{ref.id_, 0, request.expected_version_, std::move(*name)};
        auto begin = [&]() -> std::optional<TaskError>
        {
            if (draining_)
                return TaskError::draining;
            if (storage_failed_)
                return TaskError::unavailable;
            auto row = store_->find(owner, ref.id_, now());
            if (!row)
                return TaskError::missing;
            if (row->info_.instance_id_ != ref.instance_id_ ||
                row->info_.name_version_ != request.expected_version_)
                return TaskError::conflict;
            change.sequence_ = row->sequence_;
            return {};
        };
        co_await cobalt::this_coro::reset_cancellation_state(asio::disable_cancellation());
        if (auto error = co_await asio::post(std::move(begin), registry_, cobalt::use_op))
            co_return std::unexpected(*error);

        auto write = [&] { return store_->renameTask(owner, std::move(change), now()); };
        R result;
        try
        {
            if (store_->capabilities().inline_access_)
                result = write();
            else
                result = co_await work::run(workers_, work::WorkKind::file, write);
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
        if (result == R::missing)
            co_return std::unexpected(TaskError::missing);
        if (result == R::conflict || result == R::stale)
            co_return std::unexpected(TaskError::conflict);
        auto finish = [&]() -> TaskResult
        {
            if (result == R::changed)
                observer_.changed(owner);
            auto row = store_->find(owner, ref.id_, now());
            if (!row)
                return std::unexpected(TaskError::missing);
            if (row->info_.instance_id_ != ref.instance_id_ ||
                row->info_.name_version_ !=
                    request.expected_version_ + (result == R::changed ? 1U : 0U))
                return std::unexpected(TaskError::conflict);
            return snapshot(*row);
        };
        co_return co_await asio::post(std::move(finish), registry_, cobalt::use_op);
    }
} // namespace netdisk::service::transfer
