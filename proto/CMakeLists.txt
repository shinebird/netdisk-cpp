set(transfer netdisk/transfer/v1/transfer)
set(proto "${CMAKE_CURRENT_SOURCE_DIR}/${transfer}.proto")
set(gen "${CMAKE_CURRENT_BINARY_DIR}")
set(outputs "${gen}/${transfer}.pb.cc" "${gen}/${transfer}.pb.h"
            "${gen}/${transfer}.grpc.pb.cc" "${gen}/${transfer}.grpc.pb.h")
add_custom_command(OUTPUT ${outputs}
    COMMAND protobuf::protoc "--proto_path=${CMAKE_CURRENT_SOURCE_DIR}" "--cpp_out=${gen}"
            "--grpc_out=${gen}" "--plugin=protoc-gen-grpc=$<TARGET_FILE:gRPC::grpc_cpp_plugin>" "${proto}"
    DEPENDS "${proto}" protobuf::protoc gRPC::grpc_cpp_plugin VERBATIM)

add_library(NetdiskTransferProto STATIC ${outputs})
add_library(Netdisk::TransferProto ALIAS NetdiskTransferProto)
target_include_directories(NetdiskTransferProto PUBLIC "${gen}")
target_link_libraries(NetdiskTransferProto PUBLIC gRPC::grpc++ protobuf::libprotobuf)

# RE2 can bring in static ICU::uc without its data library on Windows.
if(WIN32 AND TARGET ICU::uc)
    find_package(ICU REQUIRED COMPONENTS data)
    target_link_libraries(NetdiskTransferProto PRIVATE ICU::data)
endif()
