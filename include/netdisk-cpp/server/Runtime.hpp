#pragma once

#include <exception>
#include <functional>
#include <thread>
#include <vector>

#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>

namespace netdisk::server
{
    class Runtime
    {
        public:
            explicit Runtime(std::function<void(std::exception_ptr)> on_error);
            ~Runtime();
            auto context() -> boost::asio::io_context& { return context_; }
            void start(unsigned count);
            void join();

        private:
            void run();
            boost::asio::io_context context_;
            boost::asio::executor_work_guard<boost::asio::io_context::executor_type> work_;
            std::function<void(std::exception_ptr)> on_error_;
            std::vector<std::jthread> threads_;
    };
} // namespace netdisk::server
