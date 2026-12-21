#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <stop_token>
#include <string>

namespace netdisk::client
{
    enum class Protocol
    {
        http,
        grpc
    };
    enum class ResumeMode
    {
        automatic,
        required,
        off
    };
    enum class Action
    {
        upload,
        resume,
        status,
        abort
    };
    struct Progress
    {
            std::string phase_, task_, name_;
            std::uint64_t sent_{}, confirmed_{}, size_{};
            bool unknown_size_{};
    };
    struct ClientOptions
    {
            std::string server_, username_;
            std::uint16_t grpc_port_{};
            Protocol protocol_ = Protocol::http;
            ResumeMode mode_ = ResumeMode::automatic;
            std::filesystem::path state_dir_;
            std::stop_token stop_;
            std::function<void(const Progress&)> progress_;
    };
    struct Request
    {
            Action action_ = Action::upload;
            std::filesystem::path source_;
            std::string directory_, task_, upload_id_;
            bool confirmed_{};
    };
    struct Result
    {
            std::string state_, task_, upload_id_, directory_, name_, sha256_;
            std::uint64_t offset_{}, size_{};
            std::int64_t committed_at_{};
    };
} // namespace netdisk::client
