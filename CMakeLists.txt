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

option(NETDISK_ENABLE_HTTP3 "Build HTTP/3 (QUIC) transfer support via ngtcp2, OpenSSL and nghttp3" OFF)
set(NETDISK_NGHTTP3_ROOT "" CACHE PATH "Path to nghttp3 install prefix")
set(NETDISK_NGTCP2_ROOT "" CACHE PATH "Path to ngtcp2 install prefix")
if(NETDISK_ENABLE_HTTP3)
    if(NETDISK_NGHTTP3_ROOT)
        find_package(nghttp3 CONFIG REQUIRED
            HINTS "${NETDISK_NGHTTP3_ROOT}/lib/cmake/nghttp3" NO_DEFAULT_PATH)
    else()
        find_package(nghttp3 CONFIG REQUIRED)
    endif()
    if(NETDISK_NGTCP2_ROOT)
        find_package(ngtcp2 CONFIG REQUIRED
            HINTS "${NETDISK_NGTCP2_ROOT}/lib/cmake/ngtcp2" NO_DEFAULT_PATH)
    else()
        find_package(ngtcp2 CONFIG REQUIRED)
    endif()
    if(TARGET nghttp3::nghttp3_static)
        set(NETDISK_NGHTTP3_TARGET nghttp3::nghttp3_static)
    elseif(TARGET nghttp3::nghttp3)
        set(NETDISK_NGHTTP3_TARGET nghttp3::nghttp3)
    else()
        message(FATAL_ERROR "nghttp3 package does not expose expected CMake targets")
    endif()
    if(TARGET ngtcp2::ngtcp2_static AND TARGET ngtcp2::ngtcp2_crypto_ossl_static)
        set(NETDISK_NGTCP2_TARGETS ngtcp2::ngtcp2_crypto_ossl_static ngtcp2::ngtcp2_static)
    elseif(TARGET ngtcp2::ngtcp2 AND TARGET ngtcp2::ngtcp2_crypto_ossl)
        set(NETDISK_NGTCP2_TARGETS ngtcp2::ngtcp2_crypto_ossl ngtcp2::ngtcp2)
    else()
        message(FATAL_ERROR "ngtcp2 package does not expose expected OpenSSL crypto targets")
    endif()
    find_package(Boost CONFIG REQUIRED COMPONENTS cobalt url)
    add_subdirectory(lib/core/http3)
    add_subdirectory(lib/service/http3)
    add_subdirectory(lib/controller/http3)

    add_executable(netdisk-http3-test EXCLUDE_FROM_ALL tests/Http3.cpp tests/Http3Lifecycle.cpp)
    target_link_libraries(netdisk-http3-test PRIVATE Netdisk::Core::HTTP3 Netdisk::Controller::HTTP3
        Netdisk::Service::Generic Netdisk::Service::HTTP Netdisk::Repository::SQLite Netdisk::Utils)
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
add_executable(netdisk-chunked-decoder-test EXCLUDE_FROM_ALL tests/ChunkedDecoder.cpp)
target_link_libraries(netdisk-chunked-decoder-test PRIVATE Netdisk::Core::HTTP)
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
