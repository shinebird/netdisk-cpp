#pragma once

#include <string>
#include <vector>

namespace netdisk::tools
{
    auto runServer(const std::string& program, const std::vector<std::string>& args) -> int;
    auto runStatus(std::vector<std::string> args) -> int;
    auto runVerify(std::vector<std::string> args) -> int;
    auto runFileCommand(std::vector<std::string> args) -> int;
    auto runTaskCommand(std::vector<std::string> args) -> int;
    auto runDownload(std::vector<std::string> args) -> int;
    auto runUpload(std::vector<std::string> args, bool legacy) -> int;
} // namespace netdisk::tools
