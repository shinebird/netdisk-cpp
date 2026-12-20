#include "netdisk-cpp/server/Runtime.hpp"

#include <utility>

#include <boost/cobalt.hpp>
#include <boost/stacktrace/this_thread.hpp>

namespace netdisk::server
{
    Runtime::Runtime(std::function<void(std::exception_ptr)> on_error)
        : work_(context_.get_executor()), on_error_(std::move(on_error))
    {
    }

    Runtime::~Runtime() { join(); }

    void Runtime::start(unsigned count)
    {
        threads_.reserve(count);
        for (unsigned i = 0; i < count; ++i)
        {
            threads_.emplace_back([this] { run(); });
        }
    }

    void Runtime::run()
    {
        boost::stacktrace::this_thread::set_capture_stacktraces_at_throw(true);
        boost::cobalt::this_thread::set_executor(context_.get_executor());
        for (;;)
        {
            try
            {
                context_.run();
                return;
            }
            catch (...)
            {
                // Keep draining even if a handler throws on a single-thread runtime.
                on_error_(std::current_exception());
            }
        }
    }

    void Runtime::join()
    {
        work_.reset();
        threads_.clear();
    }
} // namespace netdisk::server
