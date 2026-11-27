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
else()
    # 注意：Android NDK 工具链把 CMAKE_FIND_ROOT_PATH_MODE_PACKAGE 设为 ONLY，
    # find_package 只搜 sysroot。仓库内的配置目录必须同时加进 CMAKE_FIND_ROOT_PATH，
    # 并显式给出 <pkg>_DIR，交叉编译时才能发现。
    list(APPEND CMAKE_PREFIX_PATH "${ZENOH_CPP_ROOT}/cmake/zenoh-cpp")
    list(APPEND CMAKE_FIND_ROOT_PATH "${ZENOH_CPP_ROOT}/cmake")
    set(zenoh-cpp_DIR "${ZENOH_CPP_ROOT}/cmake/zenoh-cpp")
    find_package(zenoh-cpp REQUIRED)
endif()

message(STATUS "[yymw] backend   : ${YYMW_BACKEND}")
message(STATUS "[yymw] shm native : ${YYMW_SHM_NATIVE}")
message(STATUS "[yymw] shm posix  : ${YYMW_SHM_POSIX}")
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
