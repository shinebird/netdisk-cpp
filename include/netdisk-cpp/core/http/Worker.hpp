#pragma once

#include <exception>
#include <expected>
#include <type_traits>
#include <utility>

#include <boost/asio/post.hpp>
#include <boost/asio/thread_pool.hpp>
#include <boost/cobalt/op.hpp>
#include <boost/cobalt/task.hpp>

#include <proxy/proxy.h>

namespace netdisk::core::http
{
    namespace detail
    {
        template <class Result>
        struct WorkerCall
            : pro::facade_builder::add_convention<pro::operator_dispatch<"()">, Result()>::build
        {
        };

        template <class Result>
        auto runWorkerCall(boost::asio::thread_pool::executor_type executor,
                           pro::proxy<WorkerCall<Result>> work) -> boost::cobalt::task<Result>
        {
            // Asio lets exceptions escape the worker. Deliver them to the HTTP coroutine instead.
            auto invoke = [call = std::move(work)]() mutable noexcept
                -> std::expected<Result, std::exception_ptr>
            {
                try
                {
                    return (*call)();
                }
                catch (...)
                {
                    return std::unexpected(std::current_exception());
                }
            };
            auto result =
                co_await boost::asio::post(std::move(invoke), executor, boost::cobalt::use_op);
            if (!result)
            {
                std::rethrow_exception(result.error());
            }
            co_return std::move(*result);
        }
    } // namespace detail

    template <class Function>
    auto runOnWorker(boost::asio::thread_pool::executor_type executor, Function work)
    {
        using Result = std::invoke_result_t<Function&>;
        return detail::runWorkerCall<Result>(
            executor, pro::make_proxy<detail::WorkerCall<Result>>(std::move(work)));
    }
} // namespace netdisk::core::http
