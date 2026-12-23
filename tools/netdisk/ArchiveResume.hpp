#pragma once

#include "TransferCommand.hpp"
#include "netdisk-cpp/service/generic/transfer/DownloadJournal.hpp"

namespace netdisk::tools
{
    class ArchiveResume
    {
            repository::ArchiveResumeRecord row_;
            std::unique_ptr<service::transfer::DownloadJournal> lock_;
            bool upload_{}, preview_{};
            std::string action_;
            bool fresh_{};

        public:
            auto load(client::ClientOptions&, bool, std::string&, std::string&,
                      const boost::program_options::options_description&,
                      boost::program_options::variables_map&) -> bool;
            void configure(client::ClientOptions&, utils::compression::ArchiveConflictPolicy&,
                           std::string&, bool&);
            auto start(client::ClientOptions&, TransferRuntime&,
                       const boost::program_options::variables_map&) -> std::optional<int>;
            auto finish(client::ClientOptions&, int) -> int;
    };
} // namespace netdisk::tools
