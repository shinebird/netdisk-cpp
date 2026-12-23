#pragma once

#include "netdisk-cpp/utils/ssl/HelloRecord.hpp"

#include <memory>
#include <utility>

#include <boost/asio/compose.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/write.hpp>

namespace netdisk::utils::ssl
{
    class ClientSocket : public boost::asio::ip::tcp::socket
    {
            using Socket = boost::asio::ip::tcp::socket;
            std::unique_ptr<HelloRecords> hello_;

        public:
            explicit ClientSocket(Socket socket) : Socket(std::move(socket)) {}
            void setHelloLimit(std::size_t value)
            {
                if (value)
                    hello_ = std::make_unique<HelloRecords>(value);
            }

            template <class Buffers, class Token>
            auto async_write_some(const Buffers& buffers, Token&& token)
            {
                namespace asio = boost::asio;
                const auto size = asio::buffer_size(buffers);
                if (!hello_ || !size)
                    return Socket::async_write_some(buffers, std::forward<Token>(token));
                std::vector<std::uint8_t> bytes(size);
                asio::buffer_copy(asio::buffer(bytes), buffers);
                auto wire = hello_->feed(bytes);
                if (!hello_->active())
                    hello_.reset();
                return asio::async_compose<Token, void(boost::system::error_code, std::size_t)>(
                    [this, size, wire = std::move(wire), started = false](
                        auto& self, boost::system::error_code ec = {}, std::size_t = 0) mutable
                    {
                        if (!std::exchange(started, true))
                        {
                            auto data = asio::buffer(wire);
                            asio::async_write(static_cast<Socket&>(*this), data, std::move(self));
                            return;
                        }
                        self.complete(ec, ec ? 0 : size);
                    },
                    token, *this);
            }
    };
} // namespace netdisk::utils::ssl
