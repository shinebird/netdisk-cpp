#pragma once

#include "netdisk-cpp/service/generic/transfer/ArchiveIncremental.hpp"
#include "netdisk-cpp/utils/compression/StagedExtraction.hpp"

namespace netdisk::service::transfer
{
    auto resumeControl(const repository::ArchiveResumeStore&, std::int64_t, std::string_view,
                       const IncrementalFrame&) -> IncrementalFrame;
    void recoverLocal(const repository::ArchiveResumeStore&, const repository::ResumeKey&);
    auto resumeExpiry() -> std::int64_t;
    void validateResumeId(std::string_view);
    class ResumeSession
    {
            using Stage = utils::compression::StagedExtraction;
            repository::ArchiveResumeStore store_;
            repository::ArchiveResumeRecord record_;
            repository::Checkpoints fresh_, good_, bad_;
            std::map<std::string, std::size_t, std::less<>> index_;
            utils::Sha256 versions_;
            std::uint64_t buffered_{}, matched_{};
            std::chrono::steady_clock::time_point last_{};
            bool existing_{}, loaded_{}, active_{};
            void flush(Stage&);

        public:
            std::string receipt_;
            std::stop_source pause_;
            auto key() const -> const repository::ResumeKey& { return record_.key_; }
            void inDoubt() noexcept;
            ResumeSession(repository::ArchiveResumeStore, std::int64_t, const IncrementalFrame&,
                          bool);
            void probe(const Manifest&, std::string_view, std::stop_token);
            void candidates(const Manifest&, Indexes&) const;
            void decide(Manifest&, const Digests&);
            void seal(std::uint64_t);
            void begin(Stage&);
            void completed(Stage&);
            void pause(Stage&) noexcept;
            auto publishing(Stage&, std::stop_token) -> bool;
            void commit();
    };
} // namespace netdisk::service::transfer
