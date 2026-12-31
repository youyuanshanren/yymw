cmake_minimum_required(VERSION 3.20)

project(
    yymw
    VERSION 1.3.0
    LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/output/bin")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/output/lib")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/output/lib")

# ======================================================================
# yymw-new：自研通信中间件。后端为自研 core 网络层，零第三方依赖
# （仓库内不含 3rdpart/）。仅 Threads + Linux rt。
# ======================================================================
option(YYMW_BUILD_SHARED "Build shared library" OFF)
option(YYMW_BUILD_TESTS "Build Catch2 unit tests" OFF)
option(YYMW_BUILD_DEMO "Build demo programs" OFF)
option(YYMW_BUILD_DOC "Build Doxygen documentation (requires Doxygen installed)" OFF)
option(YYMW_BUILD_DOC_PDF "Also generate PDF documentation (requires LaTeX)" OFF)

# ---- 传输后端（编译期单选；自研后端为默认且唯一实现）----
# core : 自研网络层（DESIGN §4）
set(YYMW_TRANSPORT "core" CACHE STRING "compiled-in transport backend: core")
set_property(CACHE YYMW_TRANSPORT PROPERTY STRINGS core)
if(NOT YYMW_TRANSPORT STREQUAL "core")
    message(FATAL_ERROR "[yymw] YYMW_TRANSPORT must be 'core', got: ${YYMW_TRANSPORT}")
endif()

# ---- 平台 ----
if(WIN32)
    set(YYMW_PLATFORM_DESC "windows")
elseif(ANDROID)
    set(YYMW_PLATFORM_DESC "android")
elseif(CMAKE_SYSTEM_NAME STREQUAL "QNX")
    set(YYMW_PLATFORM_DESC "qnx")
else()
    set(YYMW_PLATFORM_DESC "${CMAKE_SYSTEM_NAME}")
endif()
message(STATUS "[yymw] platform : ${YYMW_PLATFORM_DESC} / ${CMAKE_SYSTEM_PROCESSOR}")
message(STATUS "[yymw] transport: ${YYMW_TRANSPORT} (self-research, zero 3rd-party)")

# ---- SHM 能力开关（沿用 yymw 语义；M3 起 core 后端接入数据面）----
option(YYMW_SHM_POSIX "Enable POSIX shm provider/attacher" ON)
option(YYMW_SHM_ASHMEM "Enable Android ashmem/memfd provider" OFF)
option(YYMW_SHM_QNX "Enable QNX typed-memory provider" OFF)
option(YYMW_SHM_WIN32 "Enable Win32 named-mapping provider" OFF)
option(YYMW_SHM_FD_CHANNEL "Enable AF_UNIX + SCM_RIGHTS fd channel" OFF)
option(YYMW_SHM_CUSTOM "Enable third-party provider registry" ON)

if(ANDROID)
    set(YYMW_SHM_ASHMEM ON)
    set(YYMW_SHM_FD_CHANNEL ON)
endif()
if(WIN32)
    set(YYMW_SHM_WIN32 ON)
    set(YYMW_SHM_POSIX OFF)
    set(YYMW_SHM_FD_CHANNEL OFF)
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "QNX")
    set(YYMW_SHM_QNX ON)
    # QNX 7.1 SDP 是 GCC 8.3，不支持 C++20；代码仅依赖 C++17。
    set(CMAKE_CXX_STANDARD 17)
    set(CMAKE_CXX_EXTENSIONS ON)
    add_compile_options("-include" "${CMAKE_CURRENT_SOURCE_DIR}/libyymw/platform/qnx/qnx_gpp_fix.h")
endif()

if(YYMW_SHM_POSIX)
    add_compile_definitions(YYMW_HAS_POSIX_SHM=1)
endif()
if(YYMW_SHM_WIN32)
    add_compile_definitions(YYMW_HAS_WIN32_SHM=1)
endif()
if(YYMW_SHM_ASHMEM)
    add_compile_definitions(YYMW_HAS_ASHMEM_SHM=1)
endif()
if(YYMW_SHM_FD_CHANNEL)
    add_compile_definitions(YYMW_HAS_FD_CHANNEL=1)
endif()
if(YYMW_SHM_CUSTOM)
    add_compile_definitions(YYMW_HAS_CUSTOM_SHM=1)
endif()
if(YYMW_SHM_QNX)
    add_compile_definitions(YYMW_HAS_QNX_TYPED_SHM=1)
endif()

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/YyBuildEnv.cmake")
yy_print_build_env(
    PREFIX "[yymw]"
    VARS   YYMW_BUILD_SHARED YYMW_BUILD_TESTS YYMW_BUILD_DEMO YYMW_TRANSPORT)

# ---- 编译器选项 ----
if(MSVC)
    add_compile_options(/utf-8 /permissive- /Zc:__cplusplus /Zc:preprocessor /W3)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
elseif(MINGW)
    add_compile_options(-fno-strict-aliasing)
endif()

add_subdirectory(libyymw)

if(YYMW_BUILD_DOC)
    include("${CMAKE_CURRENT_SOURCE_DIR}/docs/doxygen/generate_docs.cmake")
endif()

if(YYMW_BUILD_TESTS)
    enable_testing()
    add_subdirectory(catch_test)
endif()

if(YYMW_BUILD_DEMO)
    add_subdirectory(demo)
endif()

# yymw-router 中心节点进程（DESIGN §18 / ROADMAP OPT-05）
option(YYMW_BUILD_ROUTER "Build yymw-router central node process" ON)
if(YYMW_BUILD_ROUTER)
    add_subdirectory(apps/yymw-router)
endif()
