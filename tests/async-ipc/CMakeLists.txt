cmake_minimum_required(VERSION 3.21)
project(vaapi_async_ipc_test LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Build Arc for the host so the wrapper can be exercised outside the game. The
# same 1.6.6 release is used by the Geode SDK in the Windows build.
include(FetchContent)

set(ARC_FEATURE_FULL OFF CACHE BOOL "" FORCE)
set(ARC_FEATURE_TIME ON CACHE BOOL "" FORCE)
set(ARC_FEATURE_NET ON CACHE BOOL "" FORCE)
set(ARC_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(ARC_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)

FetchContent_Declare(
    arc
    GIT_REPOSITORY https://github.com/dankmeme01/arc.git
    GIT_TAG v1.6.6
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(arc)

find_package(Threads REQUIRED)

add_executable(async_ipc_test
    main.cpp
    ../../mod/src/ipc.cpp
)

target_compile_definitions(async_ipc_test PRIVATE VAAPI_ASYNC_IPC)
target_include_directories(async_ipc_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/stub
    ${CMAKE_CURRENT_SOURCE_DIR}/../../mod/src
    ${CMAKE_CURRENT_SOURCE_DIR}/../../shared
)
target_link_libraries(async_ipc_test PRIVATE arc Threads::Threads)
