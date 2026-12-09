
cmake_minimum_required(VERSION 3.13)

project("netdisk-cpp" LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_C_STANDARD 23)

set(NETDISK_REPOSITORY_DATABASE "SQLITE")
add_subdirectory(lib)
add_subdirectory(tools)

add_executable(netdisk-archive-test EXCLUDE_FROM_ALL tests/Archive.cpp)
target_link_libraries(netdisk-archive-test PRIVATE Netdisk::Utils)
add_executable(netdisk-download-test EXCLUDE_FROM_ALL tests/Download.cpp)
target_link_libraries(netdisk-download-test PRIVATE Netdisk::Core::HTTP Netdisk::Utils)
add_executable(netdisk-http-error-test EXCLUDE_FROM_ALL tests/HttpErrors.cpp)
target_compile_definitions(netdisk-http-error-test PRIVATE NETDISK_REPOSITORY_DATABASE_${NETDISK_REPOSITORY_DATABASE})
target_link_libraries(netdisk-http-error-test PRIVATE Netdisk::Core::HTTP)
add_executable(netdisk-http-workers-test EXCLUDE_FROM_ALL tests/HttpWorkers.cpp)
target_compile_definitions(netdisk-http-workers-test PRIVATE NETDISK_REPOSITORY_DATABASE_${NETDISK_REPOSITORY_DATABASE})
target_link_libraries(netdisk-http-workers-test PRIVATE Netdisk::Controller::HTTP Netdisk::Service::HTTP Netdisk::Repository)
add_executable(netdisk-client-tls-test EXCLUDE_FROM_ALL tests/ClientTLS.cpp)
target_compile_definitions(netdisk-client-tls-test PRIVATE NETDISK_REPOSITORY_DATABASE_${NETDISK_REPOSITORY_DATABASE})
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
