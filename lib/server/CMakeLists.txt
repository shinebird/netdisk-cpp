add_library(NetdiskServer STATIC Server.cpp Runtime.cpp)
add_library(Netdisk::Server ALIAS NetdiskServer)
target_include_directories(NetdiskServer PUBLIC "${CMAKE_SOURCE_DIR}/include")
target_link_libraries(NetdiskServer PUBLIC Netdisk::Utils Netdisk::Repository
    PRIVATE Netdisk::Client Netdisk::Core Netdisk::Controller Netdisk::Service)
if(NETDISK_ENABLE_GRPC)
    target_compile_definitions(NetdiskServer PRIVATE NETDISK_ENABLE_GRPC)
    target_link_libraries(NetdiskServer PRIVATE Netdisk::Core::GRPC Netdisk::Service::GRPC)
endif()
