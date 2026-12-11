cmake_minimum_required(VERSION 3.21)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)

project(VAAPIRecorder VERSION 0.1.0 LANGUAGES CXX)

option(VAAPI_PLAYTEST "Build the deterministic in-game playtest harness" OFF)
option(VAAPI_ASYNC_IPC "Use Arc async for IPC workers" OFF)

file(GLOB_RECURSE SOURCES CONFIGURE_DEPENDS src/*.cpp)
# The harness is opt-in. Keep it out of normal release builds even though the
# file lives next to the regular sources.
list(FILTER SOURCES EXCLUDE REGEX "/playtest\\.cpp$")

add_library(${PROJECT_NAME} SHARED ${SOURCES})
target_include_directories(${PROJECT_NAME} PRIVATE
    src
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared
)

if (VAAPI_PLAYTEST)
    target_compile_definitions(${PROJECT_NAME} PRIVATE VAAPI_PLAYTEST)
    target_sources(${PROJECT_NAME} PRIVATE src/playtest.cpp)
    message(STATUS "VAAPI playtest harness: enabled")
else()
    message(STATUS "VAAPI playtest harness: disabled")
endif()

if (VAAPI_ASYNC_IPC)
    # Step 5.1: enable Arc networking. Actual async IPC code lands in 5.2+.
    # NOTE: manual `cmake -DVAAPI_ASYNC_IPC=ON` reconfigure may hit a Geode SDK
    # alias-target compile_definitions issue in this container; the geode-cli
    # `build` flow (used by container/build-mod.sh) works with an existing cache.
    set(ARC_FEATURE_NET ON CACHE BOOL "" FORCE)
    target_compile_definitions(${PROJECT_NAME} PRIVATE VAAPI_ASYNC_IPC)
    message(STATUS "VAAPI async IPC: enabled (ARC_FEATURE_NET)")
else()
    message(STATUS "VAAPI async IPC: disabled (std::jthread)")
endif()

if (WIN32)
    # Prevent windows.h from pulling in the legacy winsock.h before WinSock2.h.
    target_compile_definitions(${PROJECT_NAME} PRIVATE WIN32_LEAN_AND_MEAN)
    target_link_libraries(${PROJECT_NAME} ws2_32)
endif()

if (NOT DEFINED ENV{GEODE_SDK})
    message(FATAL_ERROR "Unable to find Geode SDK! Set GEODE_SDK to the SDK path.")
endif()
add_subdirectory($ENV{GEODE_SDK} ${CMAKE_CURRENT_BINARY_DIR}/geode)

setup_geode_mod(${PROJECT_NAME})
