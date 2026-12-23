find_package(Boost REQUIRED)
find_package(msft_proxy4 REQUIRED)

# find_package(LLVM REQUIRED)
list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")

string(REGEX REPLACE "/include.*$" "" Boost_ROOT ${Boost_INCLUDE_DIRS})
set(Boost_LIBRARY_DIR "${Boost_ROOT}/lib" CACHE PATH "${Boost_ROOT}/lib")

add_library(NetdiskControllerHTTP STATIC ${generated_sources} Controller.cpp UserServiceController.cpp
    StaticFileController.cpp
    ArchiveDownloadController.cpp
    IntegrityController.cpp
    FileDownloadController.cpp
    BatchDownloadController.cpp
    TransferTaskController.cpp
    security/AuthorizationManager.cpp
    security/LoginController.cpp
    security/AuthorizationRules.cpp
    PreviewController.cpp FileController.cpp FileQuery.cpp UploadController.cpp ArchiveUploadController.cpp ResumableUpload.cpp DownloadAndExtractController.cpp SockJSController.cpp
    security/VerifyUserToken.cpp)
add_library(Netdisk::Controller::HTTP ALIAS NetdiskControllerHTTP)
target_include_directories(NetdiskControllerHTTP PUBLIC ${Boost_INCLUDE_DIRS})
target_include_directories(NetdiskControllerHTTP PUBLIC ${CMAKE_SOURCE_DIR}/include)
target_include_directories(NetdiskControllerHTTP PUBLIC ${CMAKE_BINARY_DIR})
target_link_directories(NetdiskControllerHTTP PUBLIC ${Boost_LIBRARY_DIR})
target_link_libraries(NetdiskControllerHTTP PUBLIC msft_proxy4::proxy)
target_link_libraries(NetdiskControllerHTTP PUBLIC Netdisk::Utils)
target_link_libraries(NetdiskControllerHTTP PUBLIC Netdisk::Core::HTTP)
target_link_libraries(NetdiskControllerHTTP PUBLIC Netdisk::Controller::Generic)
target_link_libraries(NetdiskControllerHTTP PUBLIC Netdisk::Data)
target_link_libraries(NetdiskControllerHTTP PRIVATE Netdisk::Service::Generic Netdisk::Service::HTTP)
