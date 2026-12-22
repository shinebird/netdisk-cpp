add_library(NetdiskRepositoryMemory STATIC ArchiveReceiptRepository.cpp)
add_library(Netdisk::Repository::Memory ALIAS NetdiskRepositoryMemory)
target_link_libraries(NetdiskRepositoryMemory PUBLIC Netdisk::Repository::Generic)
