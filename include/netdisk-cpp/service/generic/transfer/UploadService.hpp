#pragma once
#include "netdisk-cpp/service/generic/transfer/DeltaPreflight.hpp"

#include "netdisk-cpp/repository/generic/UploadRepository.hpp"

#include <functional>
#include <memory>
#include <semaphore>
#include <stdexcept>
#include <stop_token>
#include <string_view>

namespace netdisk::service::transfer
{
    using repository::UploadPage;
    using repository::UploadRecord;
    inline constexpr unsigned chunk_bytes = 256 * 1024;
    inline constexpr unsigned stream_chunk_bytes = 1024 * 1024;
    inline constexpr unsigned checkpoint_bytes = 8 * 1024 * 1024;
    inline constexpr unsigned session_seconds = 24 * 60 * 60;
    inline constexpr unsigned receipt_seconds = 7 * session_seconds;

    enum class Issue : std::uint8_t
    {
        invalid,
        missing,
        conflict,
        busy,
        exists,
        digest,
        expired,
        limit,
        denied,
        uncertain
    };
    struct UploadError : std::runtime_error
    {
            Issue issue_;
            UploadError(Issue issue, const char* message)
                : std::runtime_error(message), issue_(issue)
            {
            }
    };
    auto hex(std::string_view raw) -> std::string;
    auto binary(std::string_view text, std::size_t bytes) -> std::string;
    struct Begin
    {
            std::string request_, directory_, name_, expected_;
            std::uint64_t size_{};
            bool confirmed_{};
            bool delta_{};
    };
    struct SignaturePage
    {
            std::uint64_t size_{};
            std::string bytes_;
    };
    struct Sessions;
    class UploadWriter
    {
            struct State;
            std::unique_ptr<State> state_;
            friend class UploadService;
            explicit UploadWriter(std::unique_ptr<State> state);

        public:
            ~UploadWriter();
            void append(std::uint64_t offset, std::string_view bytes,
                        const std::function<void()>& check, std::size_t max_chunk = chunk_bytes);
            void copy(std::uint64_t output, std::uint64_t basis, std::uint64_t length,
                      const std::function<void()>& check);
            void checkpoint(std::uint64_t offset, std::uint64_t length, std::string_view digest,
                            bool prefix_digest = false);
            auto finish() const -> UploadRecord;
    };

    // Blocking calls run on the file workers. No database transaction spans a network await.
    class UploadService
    {
            std::unique_ptr<Sessions> sessions_;

        public:
            UploadService(repository::UploadStore store, bool readback, bool cross);
            ~UploadService();
            const bool cross_;
            std::counting_semaphore<32> writers_{32};
            auto inspect(std::int64_t owner, const FileProbe&, std::stop_token) -> FileProbeReply;
            auto begin(std::int64_t owner, const Begin& request) -> UploadRecord;
            auto get(std::int64_t owner, const std::string& id) -> UploadRecord;
            auto list(std::int64_t owner, const std::string& state, const std::string& after,
                      unsigned limit) -> UploadPage;
            auto signatures(std::int64_t owner, const std::string& id, unsigned first,
                            std::stop_token stop) -> SignaturePage;
            auto open(std::int64_t owner, const std::string& id, std::uint64_t offset,
                      bool delta = false, std::string_view digest = {}, bool fallback = false,
                      bool prefix_digest = false) -> std::unique_ptr<UploadWriter>;
            auto commit(std::int64_t owner, const std::string& id, const std::string& digest,
                        const std::function<void()>& check) -> UploadRecord;
            auto abort(std::int64_t owner, const std::string& id) -> UploadRecord;
            void cleanup();
    };
} // namespace netdisk::service::transfer
