find_package(Boost CONFIG REQUIRED COMPONENTS cobalt json)
add_library(NetdiskServiceGeneric STATIC transfer/UploadService.cpp transfer/UploadEncoding.cpp
    transfer/UploadSource.cpp transfer/UploadJournal.cpp transfer/UploadTask.cpp)
add_library(Netdisk::Service::Generic ALIAS NetdiskServiceGeneric)
target_include_directories(NetdiskServiceGeneric PUBLIC "${CMAKE_SOURCE_DIR}/include")
target_link_libraries(NetdiskServiceGeneric PUBLIC Netdisk::Core::Work Boost::cobalt
    PRIVATE Netdisk::Repoistory::SQLite Netdisk::Utils Boost::json)
