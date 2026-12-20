add_library(NetdiskServiceGeneric STATIC transfer/UploadService.cpp)
add_library(Netdisk::Service::Generic ALIAS NetdiskServiceGeneric)
target_include_directories(NetdiskServiceGeneric PUBLIC "${CMAKE_SOURCE_DIR}/include")
target_link_libraries(NetdiskServiceGeneric PRIVATE Netdisk::Repoistory::SQLite Netdisk::Utils)
