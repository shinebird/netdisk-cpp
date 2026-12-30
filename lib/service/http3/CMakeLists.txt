find_package(Boost REQUIRED)
find_package(msft_proxy4 REQUIRED)

add_library(NetdiskServiceHTTP3 STATIC Session.cpp Download.cpp DownloadClient.cpp ArchiveClient.cpp UploadClient.cpp ArchiveUploadClient.cpp)
add_library(Netdisk::Service::HTTP3 ALIAS NetdiskServiceHTTP3)
target_include_directories(NetdiskServiceHTTP3 PUBLIC "${CMAKE_SOURCE_DIR}/include" ${Boost_INCLUDE_DIRS})
target_link_libraries(NetdiskServiceHTTP3 PUBLIC msft_proxy4::proxy Netdisk::Utils Netdisk::Core::HTTP3
    Netdisk::Service::Generic Netdisk::Service::HTTP)
target_compile_definitions(NetdiskServiceHTTP3 PUBLIC NETDISK_ENABLE_HTTP3)
