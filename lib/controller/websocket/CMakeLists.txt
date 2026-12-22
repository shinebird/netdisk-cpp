add_library(NetdiskControllerWebSocket STATIC Controller.cpp BatchUploadController.cpp DownloadAndExtract.cpp TransferTasks.cpp)
add_library(Netdisk::Controller::WebSocket ALIAS NetdiskControllerWebSocket)
target_link_libraries(NetdiskControllerWebSocket PUBLIC Netdisk::Core::HTTP Netdisk::Service::HTTP)
