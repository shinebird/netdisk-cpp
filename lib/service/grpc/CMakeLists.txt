add_library(NetdiskServiceGRPC STATIC Capabilities.cpp FileService.cpp Download.cpp Upload.cpp)
add_library(Netdisk::Service::GRPC ALIAS NetdiskServiceGRPC)
target_include_directories(NetdiskServiceGRPC PUBLIC "${CMAKE_SOURCE_DIR}/include")
target_link_libraries(NetdiskServiceGRPC PUBLIC Netdisk::TransferProto Boost::cobalt
    PRIVATE Netdisk::Utils Netdisk::Data)
