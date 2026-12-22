#pragma once

#include <exception>
#include <memory>
#include <string_view>

namespace spdlog
{
    class logger;
}

namespace netdisk::utils::log
{
    // Captures exception frames on the caller and resolves symbols on a single lazy worker.
    class ExceptionReporter
    {
        public:
            ExceptionReporter();
            ~ExceptionReporter();

            void trySubmit(const std::shared_ptr<spdlog::logger>& logger, std::string_view stage,
                           const std::exception_ptr& failure) noexcept;

        private:
            struct State;
            std::unique_ptr<State> state_;
    };
} // namespace netdisk::utils::log
