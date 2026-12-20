find_package(Protobuf CONFIG REQUIRED)
find_package(gRPC CONFIG REQUIRED)
find_package(Boost CONFIG REQUIRED COMPONENTS cobalt)
set(NETDISK_ASIO_GRPC_SOURCE_DIR "" CACHE PATH "Local asio-grpc source checkout")
if(NETDISK_ASIO_GRPC_SOURCE_DIR)
    add_subdirectory("${NETDISK_ASIO_GRPC_SOURCE_DIR}" asio-grpc EXCLUDE_FROM_ALL)
else()
    find_package(asio-grpc CONFIG REQUIRED)
endif()

set(proto "${CMAKE_CURRENT_SOURCE_DIR}/probe.proto")
set(gen "${CMAKE_CURRENT_BINARY_DIR}")
set(outputs "${gen}/probe.pb.cc" "${gen}/probe.pb.h"
            "${gen}/probe.grpc.pb.cc" "${gen}/probe.grpc.pb.h")
add_custom_command(OUTPUT ${outputs}
    COMMAND protobuf::protoc "--proto_path=${CMAKE_CURRENT_SOURCE_DIR}" "--cpp_out=${gen}"
            "--grpc_out=${gen}" "--plugin=protoc-gen-grpc=$<TARGET_FILE:gRPC::grpc_cpp_plugin>" "${proto}"
    DEPENDS "${proto}" protobuf::protoc gRPC::grpc_cpp_plugin VERBATIM)
add_library(netdisk-grpc-probe-proto STATIC ${outputs})
target_include_directories(netdisk-grpc-probe-proto PUBLIC "${gen}")
target_link_libraries(netdisk-grpc-probe-proto PUBLIC asio-grpc::asio-grpc Boost::cobalt
    gRPC::grpc++ protobuf::libprotobuf)

add_executable(netdisk-grpc-probe Probe.cpp)
target_link_libraries(netdisk-grpc-probe PRIVATE netdisk-grpc-probe-proto)

find_package(OpenSSL REQUIRED)
add_executable(netdisk-grpc-benchmark Benchmark.cpp)
target_include_directories(netdisk-grpc-benchmark PRIVATE "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(netdisk-grpc-benchmark PRIVATE netdisk-grpc-probe-proto OpenSSL::SSL OpenSSL::Crypto)
