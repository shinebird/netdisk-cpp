find_package(Boost REQUIRED)
find_package(msft_proxy4 REQUIRED)

add_library(NetdiskControllerHTTP3 STATIC Controller.cpp UploadController.cpp)
add_library(Netdisk::Controller::HTTP3 ALIAS NetdiskControllerHTTP3)
target_include_directories(NetdiskControllerHTTP3 PUBLIC "${CMAKE_SOURCE_DIR}/include" ${Boost_INCLUDE_DIRS})
target_link_libraries(NetdiskControllerHTTP3 PUBLIC msft_proxy4::proxy Netdisk::Utils
    Netdisk::Core::HTTP3 Netdisk::Controller::HTTP Netdisk::Controller::Generic
    Netdisk::Data PRIVATE Netdisk::Service::Generic Netdisk::Service::HTTP Netdisk::Service::HTTP3)
target_compile_definitions(NetdiskControllerHTTP3 PUBLIC NETDISK_ENABLE_HTTP3)
