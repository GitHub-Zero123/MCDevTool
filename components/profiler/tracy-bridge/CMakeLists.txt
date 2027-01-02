cmake_minimum_required(VERSION 3.24)

project(mcdev-tracy-bridge VERSION 0.1.0 LANGUAGES C CXX)

if(NOT APPLE AND NOT (WIN32 AND CMAKE_SIZEOF_VOID_P EQUAL 8))
    message(FATAL_ERROR "mcdev-tracy-bridge supports Windows x64 and macOS only")
endif()

include(FetchContent)
include(GNUInstallDirs)

option(MCDEV_TRACY_BUILD_TESTS "Build the bridge API tests" ${PROJECT_IS_TOP_LEVEL})

if(NOT MCDEV_DEPS_DOWNLOAD_CACHE)
    if(DEFINED ENV{MCDEV_DEPS_DOWNLOAD_CACHE} AND NOT "$ENV{MCDEV_DEPS_DOWNLOAD_CACHE}" STREQUAL "")
        set(_mcdev_default_download_cache "$ENV{MCDEV_DEPS_DOWNLOAD_CACHE}")
    else()
        set(_mcdev_default_download_cache "${CMAKE_SOURCE_DIR}/.cache/mcdev-deps/downloads")
    endif()
    set(
        MCDEV_DEPS_DOWNLOAD_CACHE
        "${_mcdev_default_download_cache}"
        CACHE PATH
        "Shared cache for immutable third-party source archives"
        FORCE
    )
endif()
file(MAKE_DIRECTORY "${MCDEV_DEPS_DOWNLOAD_CACHE}")
set(FETCHCONTENT_UPDATES_DISCONNECTED ON)

if(MSVC)
    # The bridge and every static dependency linked into it must use one CRT mode.
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

set(_mcdev_capstone_revision 5cca00533dadfe53181f1de3525f859769f69b65)

# The server protocol must match the Tracy client inside the game exactly, so there is one server per protocol:
# 69 is Tracy 0.11.1 in the 3.10 engine, 83 is Tracy 0.15 in the 3.11 engine.
set(_mcdev_tracy_protocols 69 83)
function(_mcdev_declare_tracy protocol revision hash)
    FetchContent_Declare(
        tracy_${protocol}
        URL https://github.com/wolfpld/tracy/archive/${revision}.tar.gz
        URL_HASH SHA256=${hash}
        DOWNLOAD_DIR "${MCDEV_DEPS_DOWNLOAD_CACHE}"
        DOWNLOAD_NAME "tracy-${revision}.tar.gz"
        DOWNLOAD_EXTRACT_TIMESTAMP FALSE
        SOURCE_SUBDIR mcdev-no-upstream-build
    )
endfunction()
_mcdev_declare_tracy(69 5d542dc09f3d9378d005092a4ad446bd405f819a
    ab47dbd7c7f1364015f0fb2e5afe767bb86997783bbfdd6cb6d366b47f0a94ac
)
_mcdev_declare_tracy(83 460c346d4ffae20469ce628e102ba13aace947e7
    ebe6a96106196a3e1fe7ebb0454ed80fb9bdf25d8745ee5d351d81a07c757323
)

set(CAPSTONE_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(CAPSTONE_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(CAPSTONE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(CAPSTONE_BUILD_CSTOOL OFF CACHE BOOL "" FORCE)
set(CAPSTONE_BUILD_DIET OFF CACHE BOOL "" FORCE)
set(CAPSTONE_ARCHITECTURE_DEFAULT OFF CACHE BOOL "" FORCE)
# A capture only carries machine code of the game itself: x64 on Windows, the arm64 Android engine on macOS.
if(APPLE)
    set(CAPSTONE_ARM64_SUPPORT ON CACHE BOOL "" FORCE)
    # Without this Capstone ignores CMAKE_OSX_ARCHITECTURES and always builds for two architectures.
    set(CAPSTONE_BUILD_MACOS_THIN ON CACHE BOOL "" FORCE)
else()
    set(CAPSTONE_X86_SUPPORT ON CACHE BOOL "" FORCE)
endif()
FetchContent_Declare(
    capstone
    URL https://github.com/capstone-engine/capstone/archive/${_mcdev_capstone_revision}.tar.gz
    URL_HASH SHA256=ca0ef4998ec8a682b519a65d75e83e0fff5b0797c6e28942059976379fad5bc4
    DOWNLOAD_DIR "${MCDEV_DEPS_DOWNLOAD_CACHE}"
    DOWNLOAD_NAME "capstone-${_mcdev_capstone_revision}.tar.gz"
    DOWNLOAD_EXTRACT_TIMESTAMP FALSE
)

FetchContent_MakeAvailable(tracy_69 tracy_83 capstone)

include(cmake/TracyServerMinimal.cmake)

add_library(mcdev-tracy-bridge SHARED
    src/api.cpp
    src/capture_session.cpp
)
target_compile_features(mcdev-tracy-bridge PRIVATE cxx_std_20)
target_compile_definitions(mcdev-tracy-bridge PRIVATE
    MCDEV_TRACY_BRIDGE_EXPORTS
    NOMINMAX
    WIN32_LEAN_AND_MEAN
)
target_include_directories(mcdev-tracy-bridge
    PUBLIC include
    PRIVATE src
)
target_link_libraries(mcdev-tracy-bridge PRIVATE mcdev-tracy-capture-69 mcdev-tracy-capture-83)
set_target_properties(mcdev-tracy-bridge PROPERTIES
    OUTPUT_NAME "mcdev-tracy-bridge"
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN YES
    MCDEV_TRACY_LICENSE_FILE "${tracy_69_SOURCE_DIR}/LICENSE"
    MCDEV_CAPSTONE_LICENSE_FILE "${capstone_SOURCE_DIR}/LICENSE.TXT"
    MCDEV_TRACY_CLIENT_DIR_69 "${tracy_69_SOURCE_DIR}/public"
    MCDEV_TRACY_CLIENT_DIR_83 "${tracy_83_SOURCE_DIR}/public"
)

if(MSVC)
    target_compile_options(mcdev-tracy-bridge PRIVATE /W4 /permissive- /EHsc /utf-8)
    target_link_options(mcdev-tracy-bridge PRIVATE $<$<CONFIG:Release>:/OPT:REF> $<$<CONFIG:Release>:/OPT:ICF>)
elseif(APPLE)
    # The static dependencies are built with default visibility. Exporting only the C ABI lets the linker drop
    # everything it does not reach.
    target_link_options(mcdev-tracy-bridge PRIVATE
        "LINKER:-exported_symbol,_mcdev_tracy_*"
        $<$<CONFIG:Release>:LINKER:-dead_strip>
    )
endif()

install(TARGETS mcdev-tracy-bridge
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}" COMPONENT native-profiler
    LIBRARY DESTINATION "${CMAKE_INSTALL_BINDIR}" COMPONENT native-profiler
)
install(
    FILES "${tracy_69_SOURCE_DIR}/LICENSE"
    DESTINATION "${CMAKE_INSTALL_BINDIR}/licenses/native-profiler"
    RENAME LICENSE-Tracy.txt
    COMPONENT native-profiler
)
install(
    FILES "${capstone_SOURCE_DIR}/LICENSE.TXT"
    DESTINATION "${CMAKE_INSTALL_BINDIR}/licenses/native-profiler"
    RENAME LICENSE-Capstone.txt
    COMPONENT native-profiler
)

if(MCDEV_TRACY_BUILD_TESTS)
    if(PROJECT_IS_TOP_LEVEL)
        enable_testing()
    endif()
    add_executable(mcdev-tracy-bridge-tests tests/api_tests.cpp)
    target_compile_features(mcdev-tracy-bridge-tests PRIVATE cxx_std_20)
    target_link_libraries(mcdev-tracy-bridge-tests PRIVATE mcdev-tracy-bridge capstone)
    target_include_directories(mcdev-tracy-bridge-tests PRIVATE "${capstone_SOURCE_DIR}/include/capstone")
    add_test(NAME mcdev-tracy-bridge-api COMMAND mcdev-tracy-bridge-tests)
endif()
