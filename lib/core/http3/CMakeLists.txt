find_package(Boost CONFIG REQUIRED COMPONENTS cobalt url)
find_package(OpenSSL COMPONENTS Crypto SSL REQUIRED)

add_library(NetdiskCoreHTTP3 STATIC Server.cpp ClientSession.cpp Failure.cpp)
add_library(Netdisk::Core::HTTP3 ALIAS NetdiskCoreHTTP3)
target_include_directories(NetdiskCoreHTTP3 PUBLIC "${CMAKE_SOURCE_DIR}/include" ${Boost_INCLUDE_DIRS})
target_link_libraries(NetdiskCoreHTTP3 PUBLIC Boost::cobalt Boost::url OpenSSL::SSL OpenSSL::Crypto
    Netdisk::Core::HTTP Netdisk::Utils ${NETDISK_NGHTTP3_TARGET} ${NETDISK_NGTCP2_TARGETS})
if(WIN32)
    target_link_libraries(NetdiskCoreHTTP3 PUBLIC ws2_32 winmm)
endif()
target_compile_definitions(NetdiskCoreHTTP3 PUBLIC NETDISK_ENABLE_HTTP3)
