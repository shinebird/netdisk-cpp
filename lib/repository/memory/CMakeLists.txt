add_library(NetdiskRepositoryMemory STATIC
    ArchiveResumeRepository.cpp ArchiveReceiptRepository.cpp TransferTaskRepository.cpp)
add_library(Netdisk::Repository::Memory ALIAS NetdiskRepositoryMemory)
target_link_libraries(NetdiskRepositoryMemory PUBLIC Netdisk::Repository::Generic)
