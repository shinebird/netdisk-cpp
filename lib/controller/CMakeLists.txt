add_subdirectory(generic)
add_subdirectory(http)
add_subdirectory(websocket)

add_library(NetdiskController INTERFACE)
add_library(Netdisk::Controller ALIAS NetdiskController)
target_link_libraries(NetdiskController INTERFACE Netdisk::Controller::Generic)
target_link_libraries(NetdiskController INTERFACE Netdisk::Controller::HTTP Netdisk::Controller::WebSocket)