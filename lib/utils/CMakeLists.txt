include(Frontend.cmake)
set(web_stamp "${CMAKE_BINARY_DIR}/netdisk-cpp/embed_data/frontend.sha256")
add_custom_target(NetdiskFrontend
    COMMAND "${CMAKE_COMMAND}" "-Dstamp=${web_stamp}" -P "${CMAKE_CURRENT_SOURCE_DIR}/Frontend.cmake"
    BYPRODUCTS "${web_stamp}"
    COMMENT "Checking embedded web resources"
    VERBATIM)

file(GLOB_RECURSE embed_inputs CONFIGURE_DEPENDS LIST_DIRECTORIES false "${CMAKE_SOURCE_DIR}/data/*")
# Vite can replace hashed assets in this build. Depend on the checked snapshot, not old names.
list(FILTER embed_inputs EXCLUDE REGEX "/data/user/desk-assets/")
foreach(page IN LISTS netdisk_web_pages)
    list(REMOVE_ITEM embed_inputs "${CMAKE_SOURCE_DIR}/data/user/${page}.html")
endforeach()
add_custom_command(
    OUTPUT "${CMAKE_BINARY_DIR}/netdisk-cpp/embed_data/EmbedData.cpp" "${CMAKE_BINARY_DIR}/netdisk-cpp/embed_data/EmbedData.hpp"
    COMMAND $<TARGET_FILE:gen-embed> "--base-path" "${CMAKE_SOURCE_DIR}/data" "-o" "${CMAKE_BINARY_DIR}/netdisk-cpp/embed_data/EmbedData.cpp"
    DEPENDS gen-embed NetdiskFrontend "${web_stamp}" ${embed_inputs}
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    COMMENT "Generating cpp embed file")
add_library(NetdiskEmbedData STATIC "${CMAKE_BINARY_DIR}/netdisk-cpp/embed_data/EmbedData.cpp")
add_library(Netdisk::EmbedData ALIAS NetdiskEmbedData)
add_custom_target(NetdiskEmbedDataSources DEPENDS "${CMAKE_BINARY_DIR}/netdisk-cpp/embed_data/EmbedData.cpp" "${CMAKE_BINARY_DIR}/netdisk-cpp/embed_data/EmbedData.hpp"
)

add_custom_command(OUTPUT "${CMAKE_BINARY_DIR}/netdisk-cpp/mime_types/MimeTypes.cpp" "${CMAKE_BINARY_DIR}/netdisk-cpp/mime_types/MimeTypes.hpp"
    COMMAND $<TARGET_FILE:gen-mime-types> "${CMAKE_SOURCE_DIR}/lib/utils/MimeTypes.csv" "-o" "${CMAKE_BINARY_DIR}/netdisk-cpp/mime_types/MimeTypes.cpp"
    DEPENDS gen-mime-types "${CMAKE_SOURCE_DIR}/lib/utils/MimeTypes.csv"
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    COMMENT "Generating cpp mime-types file")
add_library(NetdiskMimeTypes STATIC "${CMAKE_BINARY_DIR}/netdisk-cpp/mime_types/MimeTypes.cpp")
add_library(Netdisk::MimeTypes ALIAS NetdiskMimeTypes)
target_include_directories(NetdiskMimeTypes PRIVATE "${CMAKE_BINARY_DIR}/mime_types")
add_custom_target(NetdiskMimeTypesSources DEPENDS "${CMAKE_BINARY_DIR}/netdisk-cpp/mime_types/MimeTypes.cpp" "${CMAKE_BINARY_DIR}/netdisk-cpp/mime_types/MimeTypes.hpp"
)

find_package(Boost CONFIG REQUIRED COMPONENTS stacktrace_from_exception charconv)
find_package(OpenSSL COMPONENTS Crypto SSL REQUIRED)
find_package(spdlog REQUIRED)
find_package(jwt-cpp REQUIRED)
find_package(eve REQUIRED)
find_package(TBB REQUIRED)
find_package(LibArchive REQUIRED)
# find_package(fmt REQUIRED)

# find_package(LLVM REQUIRED)
list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")

string(REGEX REPLACE "/include.*$" "" Boost_ROOT ${Boost_INCLUDE_DIRS})
set(Boost_LIBRARY_DIR "${Boost_ROOT}/lib" CACHE PATH "${Boost_ROOT}/lib")

add_library(NetdiskUtils STATIC ssl/SSL.cpp ssl/ClientTLS.cpp ssl/DirectTlsLease.cpp ssl/HelloRecord.cpp url/MatchesImpl.cpp url/RouterImpl.cpp log/Logger.cpp
    exception/SignalHandler.cpp
    log/ExceptionReporter.cpp
    log/RelativePathFormatter.cpp
    jwt/JWT.cpp
    filesystem/ListRoots.cpp
    filesystem/FileQuery.cpp
    filesystem/FileIdentity.cpp
    filesystem/FileLinks.cpp
    filesystem/TemporaryUpload.cpp
    url/HTTPParamEncodings.cpp
    string/StringUtils.cpp
    compression/ArchiveLinks.cpp
    compression/ArchiveStream.cpp
    compression/CompressUtil.cpp
    compression/StagedExtraction.cpp
    delta/DeltaPlan.cpp
    compression/CompressConfig.cpp)
add_library(Netdisk::Utils ALIAS NetdiskUtils)
target_include_directories(NetdiskUtils PUBLIC ${Boost_INCLUDE_DIRS})
target_include_directories(NetdiskUtils PUBLIC ${CMAKE_SOURCE_DIR}/include)
target_link_directories(NetdiskUtils PUBLIC ${Boost_LIBRARY_DIR})
# Boost.JSON's MSVC auto-link does not pull in Boost.Charconv.
target_link_libraries(NetdiskUtils PUBLIC Boost::stacktrace_from_exception PRIVATE Boost::charconv)
target_link_libraries(NetdiskUtils PUBLIC OpenSSL::SSL OpenSSL::Crypto)
target_link_libraries(NetdiskUtils PUBLIC spdlog::spdlog)
target_link_libraries(NetdiskUtils PUBLIC Netdisk::Core::Work Netdisk::EmbedData)
target_link_libraries(NetdiskUtils PUBLIC Netdisk::MimeTypes)
target_link_libraries(NetdiskUtils PUBLIC jwt-cpp::jwt-cpp)
target_link_libraries(NetdiskUtils PUBLIC eve::eve)
target_link_libraries(NetdiskUtils PUBLIC TBB::tbb)
target_link_libraries(NetdiskUtils PUBLIC LibArchive::LibArchive)
# FindLibArchive can select a Windows static archive without propagating its private dependencies.
if(WIN32 AND LibArchive_LIBRARY MATCHES "_static[.]lib$")
    target_compile_definitions(NetdiskUtils PRIVATE LIBARCHIVE_STATIC)
    get_filename_component(archive_lib_dir "${LibArchive_LIBRARY}" DIRECTORY)
    set(archive_pc "${archive_lib_dir}/pkgconfig/libarchive.pc")
    if(EXISTS "${archive_pc}")
        file(STRINGS "${archive_pc}" archive_private REGEX "^Libs[.]private:")
        string(REGEX MATCHALL "-l[^ ]+" archive_dependencies "${archive_private}")
        foreach(dependency IN LISTS archive_dependencies)
            string(SUBSTRING "${dependency}" 2 -1 name)
            find_library(archive_dep_${name} NAMES "${name}" "lib${name}" HINTS "${archive_lib_dir}" REQUIRED)
            target_link_libraries(NetdiskUtils PRIVATE "${archive_dep_${name}}")
        endforeach()
        if(archive_dep_xml2s)
            get_filename_component(xml_lib_dir "${archive_dep_xml2s}" DIRECTORY)
            set(xml_pc "${xml_lib_dir}/pkgconfig/libxml-2.0.pc")
            if(EXISTS "${xml_pc}")
                file(STRINGS "${xml_pc}" xml_icu REGEX "^Libs.*-licuuc")
                if(xml_icu)
                    find_library(archive_icu_uc NAMES sicuuc icuuc REQUIRED)
                    find_library(archive_icu_data NAMES sicudt icudt icudata REQUIRED)
                    target_link_libraries(NetdiskUtils PRIVATE "${archive_icu_uc}" "${archive_icu_data}")
                endif()
            endif()
        endif()
    endif()
endif()
# target_link_libraries(NetdiskUtils PUBLIC fmt::fmt)
target_compile_definitions(NetdiskUtils PUBLIC SPDLOG_USE_STD_FORMAT)
target_compile_definitions(NetdiskUtils PUBLIC SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_DEBUG)
target_compile_definitions(NetdiskUtils PRIVATE NETDISK_BASE_DIR="${CMAKE_SOURCE_DIR}")

if(MSVC)
    find_package(Boost CONFIG REQUIRED COMPONENTS stacktrace_windbg_cached)
    target_compile_definitions(NetdiskUtils PUBLIC BOOST_STACKTRACE_USE_WINDBG_CACHED)
    target_link_libraries(NetdiskUtils PUBLIC Boost::stacktrace_windbg_cached dbgeng)
else()
    find_package(Boost CONFIG REQUIRED COMPONENTS stacktrace_basic)
    target_link_libraries(NetdiskUtils PUBLIC Boost::stacktrace_basic)
endif()
