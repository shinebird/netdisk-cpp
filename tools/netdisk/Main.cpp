#include "Commands.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadSource.hpp"
#include "netdisk-cpp/utils/string/StringUtils.hpp"

#include <filesystem>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

namespace
{
    void printUsage()
    {
        std::cout
            << "Usage: netdisk [serve] --http-port PORT --database-path PATH [options]\n"
               "       netdisk status --server HTTPS_ORIGIN --username ADMIN [--watch] [--json]\n"
               "       netdisk verify --mode MODE --source PATH (--destination PATH | "
               "--sha256 HEX)\n"
               "       netdisk ls [--path PATH] [options]\n"
               "       netdisk find --path PATH --name TEXT [options]\n"
               "       netdisk stat --path PATH [options]\n"
               "       netdisk upload [resume|status|abort|list] [options]\n"
               "       netdisk download [resume|status|abort|list] [options]\n"
               "       netdisk task upload|extract|list|status|watch|stop [options]\n"
               "Run netdisk COMMAND --help for details.\n";
    }
} // namespace
#ifdef _WIN32
int wmain(int argc, wchar_t** argv)
#else
int main(int argc, char** argv)
#endif
{
    try
    {
        namespace fs = std::filesystem;
        using netdisk::service::transfer::pathText;
        const fs::path executable = argc ? fs::path(argv[0]) : fs::path("netdisk");
        std::vector<std::string> args;
        for (int i = 1; i < argc; ++i)
            args.push_back(pathText(fs::path(argv[i])));

        // Dispatch before constructing the server or a transfer client.
        if (netdisk::utils::string::iequalsAscii(pathText(executable.stem()), "netdisk-upload"))
            return netdisk::tools::runUpload(std::move(args), true);
        if (args.empty() || args.front() == "--help" || args.front() == "-h")
        {
            printUsage();
            return args.empty() ? 1 : 0;
        }
        if (args.front() == "ls" || args.front() == "stat" || args.front() == "find")
            return netdisk::tools::runFileCommand(std::move(args));
        if (args.front() == "status")
        {
            args.erase(args.begin());
            return netdisk::tools::runStatus(std::move(args));
        }
        if (args.front() == "verify")
        {
            args.erase(args.begin());
            try
            {
                return netdisk::tools::runVerify(std::move(args));
            }
            catch (const std::exception& e)
            {
                std::cerr << "netdisk verify: " << e.what() << '\n';
                return 3;
            }
        }
        if (args.front() == "task")
        {
            args.erase(args.begin());
            return netdisk::tools::runTaskCommand(std::move(args));
        }
        if (args.front() == "upload")
        {
            args.erase(args.begin());
            return netdisk::tools::runUpload(std::move(args), false);
        }
        if (args.front() == "download")
        {
            args.erase(args.begin());
            return netdisk::tools::runDownload(std::move(args));
        }
        auto program = pathText(executable.filename());
        if (args.front() == "serve")
        {
            args.erase(args.begin());
            program += " serve";
        }
        else if (!args.front().starts_with("-") && !args.front().starts_with("/"))
        {
            std::cerr << "Unknown command\n";
            printUsage();
            return 1;
        }
        return netdisk::tools::runServer(program, args);
    }
    catch (const std::exception& e)
    {
        std::cerr << "netdisk: " << e.what() << '\n';
        return 1;
    }
}
