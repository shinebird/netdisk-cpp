#pragma once

#include "netdisk-cpp/utils/compression/ArchiveLinks.hpp"

#include <stdexcept>
#include <string>

#include <boost/program_options.hpp>

namespace netdisk::tools
{
    inline auto archiveLinks(const boost::program_options::variables_map& vm, std::string& method,
                             bool allowed, bool extract = true) -> utils::compression::ArchiveLinks
    {
        using Mode = utils::compression::ArchiveLinks;
        if (!vm.count("preserve-links") && !vm.count("link-fallback"))
            return Mode::off;
        if (!allowed || !vm.count("preserve-links") || (vm.count("link-fallback") && !extract))
            throw std::invalid_argument("Use --preserve-links with a supported Netdisk archive "
                                        "transfer and --link-fallback only for extraction");
        if (!vm.count("method"))
            method = "zstd";
        if (!utils::compression::supportsLinks(method))
            throw std::invalid_argument("--preserve-links requires tar or a compressed tar method");
        if (!vm.count("link-fallback") || vm.at("link-fallback").as<std::string>() == "error")
            return Mode::strict;
        if (vm.at("link-fallback").as<std::string>() == "copy")
            return Mode::copy;
        throw std::invalid_argument("Expected --link-fallback error or copy");
    }
} // namespace netdisk::tools
