cmake_minimum_required(VERSION 3.13)

project("netdisk-cpp" LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_C_STANDARD 23)

set(NETDISK_REPOSITORY_DATABASE "SQLITE")
add_subdirectory(lib)

option(NETDISK_ENABLE_GRPC "Build gRPC transfer support" OFF)
if(NETDISK_ENABLE_GRPC)
    find_package(Protobuf CONFIG REQUIRED)
    find_package(gRPC CONFIG REQUIRED)
    find_package(asio-grpc CONFIG REQUIRED)
    find_package(Boost CONFIG REQUIRED COMPONENTS cobalt)
    add_subdirectory(proto)
    add_subdirectory(lib/service/grpc)
    add_subdirectory(lib/controller/grpc)
    add_subdirectory(lib/core/grpc)

    add_executable(netdisk-grpc-capabilities-test EXCLUDE_FROM_ALL
        tests/GrpcCapabilities.cpp tests/GrpcFiles.cpp tests/GrpcDownload.cpp tests/GrpcUpload.cpp)
    target_link_libraries(netdisk-grpc-capabilities-test PRIVATE Netdisk::Controller::GRPC Netdisk::Utils)
endif()

add_subdirectory(lib/client)
add_subdirectory(lib/server)
add_subdirectory(tools)

add_executable(netdisk-work-test EXCLUDE_FROM_ALL tests/WorkManager.cpp)
target_link_libraries(netdisk-work-test PRIVATE Netdisk::Core::Work Netdisk::Utils)
add_executable(netdisk-server-test EXCLUDE_FROM_ALL tests/Server.cpp)
target_link_libraries(netdisk-server-test PRIVATE Netdisk::Server)
if(MSVC AND NETDISK_ENABLE_GRPC)
    # Use the same long-path support as the production executable.
    target_sources(netdisk-server-test PRIVATE misc/CommonWindows.manifest)
    target_sources(netdisk-grpc-capabilities-test PRIVATE misc/CommonWindows.manifest)
endif()

option(NETDISK_BUILD_GRPC_PROBE "Enable the isolated gRPC integration probe" OFF)
if(NETDISK_BUILD_GRPC_PROBE)
    add_subdirectory(tests/grpc-probe EXCLUDE_FROM_ALL)
endif()

add_executable(netdisk-repository-test EXCLUDE_FROM_ALL tests/ArchiveReceiptRepository.cpp)
target_link_libraries(netdisk-repository-test PRIVATE Netdisk::Repository Netdisk::Repository::Memory Netdisk::Repository::SQLite)

add_executable(netdisk-task-repository-test EXCLUDE_FROM_ALL tests/TransferTaskRepository.cpp)
target_link_libraries(netdisk-task-repository-test PRIVATE Netdisk::Repository::Memory Netdisk::Repository::SQLite)

add_executable(netdisk-file-delta-test EXCLUDE_FROM_ALL tests/FileDelta.cpp)
target_link_libraries(netdisk-file-delta-test PRIVATE Netdisk::Service::Generic Netdisk::Utils)

add_executable(netdisk-limits-test EXCLUDE_FROM_ALL tests/TransferLimits.cpp)
target_link_libraries(netdisk-limits-test PRIVATE Netdisk::Service::Generic)

add_executable(netdisk-delta-test EXCLUDE_FROM_ALL tests/ArchiveDelta.cpp)
target_link_libraries(netdisk-delta-test PRIVATE Netdisk::Utils)

add_executable(netdisk-archive-test EXCLUDE_FROM_ALL tests/Archive.cpp)
target_link_libraries(netdisk-archive-test PRIVATE Netdisk::Utils)
add_executable(netdisk-preflight-test EXCLUDE_FROM_ALL tests/Preflight.cpp)
target_link_libraries(netdisk-preflight-test PRIVATE Netdisk::Service::Generic Netdisk::Service::HTTP)
if(NETDISK_ENABLE_GRPC)
    target_compile_definitions(netdisk-preflight-test PRIVATE NETDISK_ENABLE_GRPC)
    target_link_libraries(netdisk-preflight-test PRIVATE Netdisk::Service::GRPC)
endif()

add_executable(netdisk-download-test EXCLUDE_FROM_ALL tests/Download.cpp)
target_link_libraries(netdisk-download-test PRIVATE Netdisk::Core::HTTP Netdisk::Utils)
add_executable(netdisk-http-error-test EXCLUDE_FROM_ALL tests/HttpErrors.cpp)
target_link_libraries(netdisk-http-error-test PRIVATE Netdisk::Core::HTTP)
add_executable(netdisk-http-workers-test EXCLUDE_FROM_ALL tests/HttpWorkers.cpp)
target_link_libraries(netdisk-http-workers-test PRIVATE Netdisk::Controller::HTTP Netdisk::Service::HTTP Netdisk::Repository)
add_executable(netdisk-client-tls-test EXCLUDE_FROM_ALL tests/ClientTLS.cpp)
target_link_libraries(netdisk-client-tls-test PRIVATE Netdisk::Core::HTTP)
add_executable(netdisk-batch-receipts-test EXCLUDE_FROM_ALL tests/BatchUploadReceipts.cpp)
target_link_libraries(netdisk-batch-receipts-test PRIVATE Netdisk::Service::HTTP)

# find_package(Boost REQUIRED)
# find_package(OpenSSL COMPONENTS Crypto SSL REQUIRED)

# # find_package(LLVM REQUIRED)
# list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")

# string(REGEX REPLACE "/include.*$" "" Boost_ROOT ${Boost_INCLUDE_DIRS})
# set(Boost_LIBRARY_DIR "${Boost_ROOT}/lib" CACHE PATH "${Boost_ROOT}/lib")

# add_executable(router router.cpp impl/matches.cpp detail/impl/router.cpp)
# target_include_directories(router PRIVATE ${Boost_INCLUDE_DIRS})
# target_link_directories(router PRIVATE ${Boost_LIBRARY_DIR})
# target_link_libraries(router PRIVATE OpenSSL::SSL OpenSSL::Crypto)

# install(TARGETS router DESTINATION bin)
# install(FILES $<TARGET_PDB_FILE:router> DESTINATION bin OPTIONAL)
