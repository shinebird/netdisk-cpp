add_library(NetdiskServiceGRPC STATIC ServerStatus.cpp ServerStatusClient.cpp Integrity.cpp IntegrityClient.cpp ChannelFactory.cpp FastEventEngine.cpp ArchivePreflight.cpp PreflightClient.cpp FileClient.cpp TaskClient.cpp UploadClient.cpp DownloadClient.cpp ArchiveClient.cpp Capabilities.cpp FileService.cpp Download.cpp Upload.cpp)
add_library(Netdisk::Service::GRPC ALIAS NetdiskServiceGRPC)
target_include_directories(NetdiskServiceGRPC PUBLIC "${CMAKE_SOURCE_DIR}/include")
target_link_libraries(NetdiskServiceGRPC PUBLIC Netdisk::TransferProto Boost::cobalt
    PRIVATE asio-grpc::asio-grpc Netdisk::Service::Generic Netdisk::Utils Netdisk::Data)
if(WIN32)
    target_link_libraries(NetdiskServiceGRPC PRIVATE ws2_32)
endif()
