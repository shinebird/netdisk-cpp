add_library(NetdiskCoreGRPC STATIC Server.cpp)
add_library(Netdisk::Core::GRPC ALIAS NetdiskCoreGRPC)
target_link_libraries(NetdiskCoreGRPC PUBLIC Netdisk::Controller::GRPC PRIVATE Netdisk::Service::GRPC)
