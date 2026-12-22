add_subdirectory(generic)
add_subdirectory(memory)

if(NETDISK_REPOSITORY_DATABASE STREQUAL "SQLITE")
    add_subdirectory(sqlite)
else()
    message(FATAL_ERROR "Unsupported repository database: ${NETDISK_REPOSITORY_DATABASE}")
endif()

add_library(NetdiskRepository STATIC Repository.cpp)
add_library(Netdisk::Repository ALIAS NetdiskRepository)
target_link_libraries(NetdiskRepository PUBLIC Netdisk::Repository::Generic
    PRIVATE Netdisk::Repository::Memory Netdisk::Repository::SQLite)
