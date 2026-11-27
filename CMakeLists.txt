cmake_minimum_required(VERSION 3.20)

project(
    yymw
    VERSION 1.0.0
    LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/output/bin")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/output/lib")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/output/lib")

include(cmake/yymwOptions.cmake)

# ======================================================================
# 可选后端：ZMQ 示例
#
# 打开 YYMW_ENABLE_ZMQ 时用 pkg-config 搜索 libzmq：
#   - 找到：编译 zmq 示例后端，运行时用配置 "backend": "zmq" 切换；
#   - 找不到：打印提示并自动收敛到 zenoh，不影响构建。
# ======================================================================
if(YYMW_ENABLE_ZMQ)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(YYMW_ZMQ QUIET IMPORTED_TARGET libzmq)
    endif()
    if(YYMW_ZMQ_FOUND)
        add_compile_definitions(YYMW_HAS_ZMQ=1)
        message(STATUS "[yymw] zmq backend : enabled")
    else()
        message(WARNING
            "[yymw] libzmq not found; ZMQ backend disabled, falling back to zenoh")
        set(YYMW_ENABLE_ZMQ OFF CACHE BOOL "" FORCE)
    endif()
endif()

# ======================================================================
# zenoh-cpp（仓库内置的预编译集成树）
#
#   3rd/yymw/3rdpart/zenoh-cpp/
#     include/zenoh/                 zenoh-cpp 头文件
#     zenoh-c/linux-x64/             zenoh-c（Linux/PC）
#     zenoh-pico/linux-x64/          zenoh-pico（Linux 可选）
#     zenoh-pico/android-arm64/      zenoh-pico（Android arm64）
#     zenoh-pico/qnx-aarch64/        zenoh-pico（QNX aarch64）
#     cmake/zenoh-cpp/               find_package(zenoh-cpp) 配置
#
# 平台目录由 zenoh-cppConfig.cmake 按 CMAKE_SYSTEM_NAME + 架构自动选择。
# ======================================================================
set(ZENOH_CPP_ROOT
    "${CMAKE_CURRENT_SOURCE_DIR}/3rdpart/zenoh-cpp"
    CACHE PATH "Path to zenoh-cpp integration tree (prebuilt, per platform)")

if(YYMW_SHM_ONLY)
    message(STATUS "[yymw] shm-only build: zenoh backend skipped")
elseif(YYMW_ZENOH_PICO_FROM_SOURCE AND YYMW_BACKEND STREQUAL "zenohpico")
    # 换工具链时从子模块源码现编 zenoh-pico；zenoh-c++ 的 C++ 头仍取预编译集成树。
    include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/zenohPicoFromSource.cmake")
else()
    # Windows 预编译树目前不含 win-x64：提前给出可执行的提示，
    # 避免用户直接撞上 zenoh-cppConfig.cmake 的 "no backend found"。
    if(WIN32
       AND NOT EXISTS "${ZENOH_CPP_ROOT}/zenoh-c/win-x64/lib/cmake/zenohc/zenohcConfig.cmake"
       AND NOT EXISTS "${ZENOH_CPP_ROOT}/zenoh-pico/win-x64/lib/cmake/zenohpico/zenohpicoConfig.cmake")
        message(FATAL_ERROR
            "[yymw] Windows 缺少 zenoh 预编译后端（${ZENOH_CPP_ROOT}/zenoh-c|zenoh-pico/win-x64）。\n"
            "       三种解决方式：\n"
            "         1) 仅构建共享内存层：-DYYMW_SHM_ONLY=ON\n"
            "         2) 把 Windows 版 zenoh-c 按 <root>/zenoh-c/win-x64 的目录布局放好\n"
            "         3) 把 ZENOH_CPP_ROOT 指到自备的 zenoh-cpp 集成树：-DZENOH_CPP_ROOT=<path>")
    endif()

    # 注意：Android NDK 工具链把 CMAKE_FIND_ROOT_PATH_MODE_PACKAGE 设为 ONLY，
    # find_package 只搜 sysroot。仓库内的配置目录必须同时加进 CMAKE_FIND_ROOT_PATH，
    # 并显式给出 <pkg>_DIR，交叉编译时才能发现。
    list(APPEND CMAKE_PREFIX_PATH "${ZENOH_CPP_ROOT}/cmake/zenoh-cpp")
    list(APPEND CMAKE_FIND_ROOT_PATH "${ZENOH_CPP_ROOT}/cmake")
    set(zenoh-cpp_DIR "${ZENOH_CPP_ROOT}/cmake/zenoh-cpp")
    find_package(zenoh-cpp REQUIRED)
endif()

if(WIN32)
    set(YYMW_PLATFORM_DESC "windows")
elseif(ANDROID)
    set(YYMW_PLATFORM_DESC "android")
elseif(CMAKE_SYSTEM_NAME STREQUAL "QNX")
    set(YYMW_PLATFORM_DESC "qnx")
else()
    set(YYMW_PLATFORM_DESC "${CMAKE_SYSTEM_NAME}")
endif()

message(STATUS "[yymw] platform  : ${YYMW_PLATFORM_DESC} / ${CMAKE_SYSTEM_PROCESSOR}")
message(STATUS "[yymw] backend   : ${YYMW_BACKEND}")
message(STATUS "[yymw] shm native : ${YYMW_SHM_NATIVE}")
message(STATUS "[yymw] shm posix  : ${YYMW_SHM_POSIX}")
message(STATUS "[yymw] shm win32  : ${YYMW_SHM_WIN32}")
message(STATUS "[yymw] shm ashmem : ${YYMW_SHM_ASHMEM}")
message(STATUS "[yymw] fd channel : ${YYMW_SHM_FD_CHANNEL}")

add_subdirectory(src)

if(YYMW_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()

if(YYMW_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
