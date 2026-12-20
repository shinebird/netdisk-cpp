add_library(NetdiskControllerGRPC STATIC Controller.cpp)
add_library(Netdisk::Controller::GRPC ALIAS NetdiskControllerGRPC)
target_include_directories(NetdiskControllerGRPC PUBLIC "${CMAKE_SOURCE_DIR}/include")
target_link_libraries(NetdiskControllerGRPC PUBLIC Netdisk::TransferProto Netdisk::Core::Work Boost::cobalt
    PRIVATE Netdisk::Service::Generic Netdisk::Service::GRPC asio-grpc::asio-grpc)
