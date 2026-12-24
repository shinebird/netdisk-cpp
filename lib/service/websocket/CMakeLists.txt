find_package(Boost CONFIG REQUIRED COMPONENTS cobalt json url)
add_library(NetdiskServiceWebSocket STATIC Client.cpp)
add_library(Netdisk::Service::WebSocket ALIAS NetdiskServiceWebSocket)
target_include_directories(NetdiskServiceWebSocket PUBLIC "${CMAKE_SOURCE_DIR}/include")
target_link_libraries(NetdiskServiceWebSocket PUBLIC Netdisk::Utils Boost::cobalt Boost::json)

# The observer consumes the HTTP task codec. HTTP receipts use only the wire client above.
add_library(NetdiskServiceTaskObserver STATIC StatusObserver.cpp TaskObserver.cpp TaskListObserver.cpp)
add_library(Netdisk::Service::TaskObserver ALIAS NetdiskServiceTaskObserver)
target_include_directories(NetdiskServiceTaskObserver PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../http")
target_link_libraries(NetdiskServiceTaskObserver PUBLIC Netdisk::Service::WebSocket
    Netdisk::Service::Generic PRIVATE Netdisk::Service::HTTP Boost::url)
