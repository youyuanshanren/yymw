# =============================================================================
# yymwConfig.cmake — find_package(yymw) 支持（预编译包，自研 core 后端）
#
# 用法（消费方，任选其一）：
#   list(APPEND CMAKE_PREFIX_PATH ${CMAKE_SOURCE_DIR}/3rd/yymw/cmake)
#   find_package(yymw REQUIRED)
#   target_link_libraries(<tgt> PRIVATE yymw::yymw)
#
# 提供目标：
#   yymw::yymw        —— 按 YYMW_USE_SHARED 指向下面两者之一（默认静态）
#   yymw::yymw_static —— libyymw.a（自研 core 后端已完整编入，自包含）
#   yymw::yymw_shared —— libyymw.so
#
# 注意：本包零第三方传输依赖，不随包携带第三方运行库，消费方只需要 yymw::yymw。
#
# 选项：
#   YYMW_USE_SHARED   ON=动态链接 libyymw.so，OFF=静态链接 libyymw.a（默认 OFF）
#
# 输出变量：
#   YYMW_FOUND / YYMW_VERSION / YYMW_INCLUDE_DIR / YYMW_LIBRARY(=yymw::yymw)
#   YYMW_RUNTIME_LIBS —— 选择动态链接时需要随可执行文件部署的 .so 列表
#
# 平台目录（lib/<dir>）由工具链自动选择：
#   Android(NDK arm64) → android-arm64；QNX → qnx-aarch64；Linux x86_64 → linux-x64
#
# 注意：imported 库目标是 GLOBAL 的，但 ALIAS（yymw::yymw）只有目录作用域；
# 同一工程多处 find_package 时下面的逻辑对“目标已存在”的情形只做补建 ALIAS。
# =============================================================================

# 本文件位于 3rd/yymw/cmake/yymw/
get_filename_component(_YYMW_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)

set(YYMW_VERSION "1.0.0")
set(YYMW_INCLUDE_DIR "${_YYMW_ROOT}/include")

option(YYMW_USE_SHARED "Link yymw as a shared library (default: static)" OFF)

if(NOT TARGET yymw::yymw_static AND NOT TARGET yymw::yymw_shared)
    # ---- 平台目录判定 ----
    if(ANDROID)
        set(_YYMW_PLATFORM "android-arm64")
    elseif(CMAKE_SYSTEM_NAME STREQUAL "QNX")
        set(_YYMW_PLATFORM "qnx-aarch64")
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SIZEOF_VOID_P EQUAL 8
           AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$" AND NOT CMAKE_CROSSCOMPILING)
        set(_YYMW_PLATFORM "linux-x64")
    else()
        if(NOT yymw_FIND_QUIETLY)
            message(FATAL_ERROR
                "yymw: 无匹配的预编译平台目录（当前 ${CMAKE_SYSTEM_NAME}/${CMAKE_SYSTEM_PROCESSOR}）。\n"
                "已提供：linux-x64 / android-arm64 / qnx-aarch64。")
        endif()
        set(YYMW_FOUND FALSE)
        return()
    endif()

    set(_YYMW_LIBDIR "${_YYMW_ROOT}/lib/${_YYMW_PLATFORM}")
    if(NOT EXISTS "${_YYMW_LIBDIR}/libyymw.a" AND NOT EXISTS "${_YYMW_LIBDIR}/libyymw.so")
        if(NOT yymw_FIND_QUIETLY)
            message(FATAL_ERROR "yymw: ${_YYMW_LIBDIR} 下没有 libyymw.a / libyymw.so")
        endif()
        set(YYMW_FOUND FALSE)
        return()
    endif()

    # ---- 系统库依赖（自研后端无第三方库，仅平台系统库）----
    include(FindPackageHandleStandardArgs)
    find_package(Threads)

    # ---- 静态库目标 ----
    if(EXISTS "${_YYMW_LIBDIR}/libyymw.a")
        add_library(yymw::yymw_static STATIC IMPORTED GLOBAL)
        set_target_properties(yymw::yymw_static PROPERTIES
            IMPORTED_LOCATION "${_YYMW_LIBDIR}/libyymw.a"
            INTERFACE_INCLUDE_DIRECTORIES "${YYMW_INCLUDE_DIR}"
            INTERFACE_COMPILE_DEFINITIONS "YYMW_STATIC_LIB")
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT ANDROID)
            target_link_libraries(yymw::yymw_static INTERFACE rt pthread m dl Threads::Threads)
        elseif(CMAKE_SYSTEM_NAME STREQUAL "QNX")
            target_link_libraries(yymw::yymw_static INTERFACE socket pthread Threads::Threads)
        else()
            target_link_libraries(yymw::yymw_static INTERFACE Threads::Threads)
        endif()
    endif()

    # ---- 动态库目标 ----
    if(EXISTS "${_YYMW_LIBDIR}/libyymw.so")
        add_library(yymw::yymw_shared SHARED IMPORTED GLOBAL)
        set_target_properties(yymw::yymw_shared PROPERTIES
            IMPORTED_LOCATION "${_YYMW_LIBDIR}/libyymw.so"
            IMPORTED_SONAME "libyymw.so"
            INTERFACE_INCLUDE_DIRECTORIES "${YYMW_INCLUDE_DIR}")
        if(CMAKE_SYSTEM_NAME STREQUAL "QNX")
            target_link_libraries(yymw::yymw_shared INTERFACE socket Threads::Threads)
        endif()
    endif()
else()
    # 目标已由其它目录的 find_package 创建：仅回填本次调用需要的变量
    if(TARGET yymw::yymw_shared)
        get_target_property(_YYMW_LIBDIR_DIR yymw::yymw_shared IMPORTED_LOCATION)
        get_filename_component(_YYMW_LIBDIR "${_YYMW_LIBDIR_DIR}" DIRECTORY)
    elseif(TARGET yymw::yymw_static)
        get_target_property(_YYMW_LIBDIR_DIR yymw::yymw_static IMPORTED_LOCATION)
        get_filename_component(_YYMW_LIBDIR "${_YYMW_LIBDIR_DIR}" DIRECTORY)
    endif()
endif()

# ---- 默认目标选择（ALIAS 只有目录作用域，每次 include 都补建）----
if(NOT TARGET yymw::yymw)
    if(YYMW_USE_SHARED)
        if(NOT TARGET yymw::yymw_shared)
            message(FATAL_ERROR "yymw: YYMW_USE_SHARED=ON，但当前平台没有 libyymw.so")
        endif()
        add_library(yymw::yymw ALIAS yymw::yymw_shared)
    else()
        if(NOT TARGET yymw::yymw_static)
            message(FATAL_ERROR "yymw: YYMW_USE_SHARED=OFF，但当前平台没有 libyymw.a")
        endif()
        add_library(yymw::yymw ALIAS yymw::yymw_static)
    endif()
endif()
if(YYMW_USE_SHARED)
    set(YYMW_LIBRARY yymw::yymw_shared)
else()
    set(YYMW_LIBRARY yymw::yymw_static)
endif()

# ---- 运行期需随可执行文件部署的 .so ----
set(YYMW_RUNTIME_LIBS "")
if(YYMW_USE_SHARED)
    get_target_property(_yymw_so yymw::yymw_shared IMPORTED_LOCATION)
    list(APPEND YYMW_RUNTIME_LIBS "${_yymw_so}")
endif()

if(NOT yymw_FIND_QUIETLY)
    message(STATUS "yymw ${YYMW_VERSION}: static/shared 均在 ${_YYMW_LIBDIR}, "
                   "默认 ${YYMW_LIBRARY}, runtime-so: ${YYMW_RUNTIME_LIBS}")
endif()

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(yymw
    REQUIRED_VARS YYMW_INCLUDE_DIR YYMW_LIBRARY
    VERSION_VAR YYMW_VERSION)
