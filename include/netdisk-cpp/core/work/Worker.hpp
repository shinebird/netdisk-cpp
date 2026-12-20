#pragma once

#include "netdisk-cpp/core/work/WorkManager.hpp"

#include <exception>
#include <expected>
#include <type_traits>
#include <utility>

#include <boost/asio/post.hpp>
#include <boost/cobalt/op.hpp>
#include <boost/scope/scope_exit.hpp>

#include <proxy/proxy.h>

namespace netdisk::core::work
{
    namespace detail
    {
        template <class Result>
        struct WorkerCall
            : pro::facade_builder::add_convention<pro::operator_dispatch<"()">, Result()>::build
        {
        };

        struct Worker
        {
                template <class Result>
                static auto invoke(const WorkPermit& permit, pro::proxy<WorkerCall<Result>> work)
                    -> boost::cobalt::task<Result>
                {
                    auto call = [job = std::move(work)]() mutable noexcept
                        -> std::expected<Result, std::exception_ptr>
                    {
                        try
                        {
                            if constexpr (std::is_void_v<Result>)
                            {
                                (*job)();
                                return {};
                            }
                            else
                                return (*job)();
                        }
                        catch (...)
                        {
                            return std::unexpected(std::current_exception());
                        }
                    };
                    // The function overload of post delivers its result on the token's associated
                    // executor. Never abandon a running call that may borrow its caller's frame.
                    permit.beginCall();
                    boost::scope::scope_exit release([&] { permit.endCall(); });
                    auto result = co_await boost::asio::post(std::move(call), permit.executor(),
                                                             boost::cobalt::use_op);
                    if (!result)
                    {
                        permit.fail();
                        std::rethrow_exception(result.error());
                    }
                    if constexpr (!std::is_void_v<Result>)
                        co_return std::move(*result);
                }

                template <class Result>
                static auto submit(WorkManager& manager, WorkKind kind,
                                   pro::proxy<WorkerCall<Result>> job, std::stop_token stop,
                                   WorkPolicy policy) -> boost::cobalt::task<Result>
                {
                    auto permit = co_await manager.acquire(kind, stop, policy);
                    co_return co_await invoke<Result>(permit, std::move(job));
                }
        };
    } // namespace detail

    template <class Function> auto run(const WorkPermit& permit, Function work)
    {
        using Result = std::invoke_result_t<Function&>;
        return detail::Worker::invoke<Result>(
            permit, pro::make_proxy<detail::WorkerCall<Result>>(std::move(work)));
    }

    template <class Function>
    auto run(WorkManager& manager, WorkKind kind, Function work, std::stop_token stop = {},
             WorkPolicy policy = WorkPolicy::requires_worker)
    {
        using Result = std::invoke_result_t<Function&>;
        return detail::Worker::submit<Result>(
            manager, kind, pro::make_proxy<detail::WorkerCall<Result>>(std::move(work)), stop,
            policy);
    }
} // namespace netdisk::core::work
