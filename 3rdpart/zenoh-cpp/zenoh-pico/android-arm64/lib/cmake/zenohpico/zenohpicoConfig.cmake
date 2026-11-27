# ---------------------------------------------------------------------------
# zenoh-pico (Android arm64) 预编译包配置
#
# 本目录由 zenoh-pico 的 Android NDK 交叉编译产物整理而来：
#   include/                 zenoh-pico 头文件
#   lib/libzenohpico.so      动态库
#   lib/libzenohpico.a       静态库（vendor 分区部署用，默认优先）
#
# 与 linux/qnx 包保持同一套目标名：zenohpico::lib / ::shared / ::static，
# 供 zenoh-cppConfig.cmake 统一发现。
# 默认静态优先（ZENOH_CPP_PREFER_STATIC=ON），部署无需携带 libzenohpico.so。
# ---------------------------------------------------------------------------

include(CMakeFindDependencyMacro)

set(ZENOHPICO_FEATURE_UNSTABLE_API        0)
set(ZENOHPICO_FEATURE_CONNECTIVITY        0)
set(ZENOHPICO_FEATURE_MULTI_THREAD        1)
set(ZENOHPICO_FEATURE_PUBLICATION         1)
set(ZENOHPICO_FEATURE_ADVANCED_PUBLICATION 0)
set(ZENOHPICO_FEATURE_SUBSCRIPTION        1)
set(ZENOHPICO_FEATURE_ADVANCED_SUBSCRIPTION 0)
set(ZENOHPICO_FEATURE_QUERY               1)
set(ZENOHPICO_FEATURE_QUERYABLE           1)
set(ZENOHPICO_FEATURE_RAWETH_TRANSPORT    0)
set(ZENOHPICO_FEATURE_INTEREST            1)
set(ZENOHPICO_FEATURE_LIVELINESS          1)
set(ZENOHPICO_FEATURE_BATCHING            1)

find_dependency(Threads REQUIRED)

# 本文件位于 <pkg>/lib/cmake/zenohpico/
get_filename_component(_ZENOHPICO_PREFIX "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
set(_ZENOHPICO_INCLUDE "${_ZENOHPICO_PREFIX}/include")
set(_ZENOHPICO_SO      "${_ZENOHPICO_PREFIX}/lib/libzenohpico.so")
set(_ZENOHPICO_A       "${_ZENOHPICO_PREFIX}/lib/libzenohpico.a")

set(ZENOHPICO_SHARED_AVAILABLE FALSE)
set(ZENOHPICO_STATIC_AVAILABLE FALSE)

if(EXISTS "${_ZENOHPICO_SO}" AND NOT TARGET zenohpico::zenohpico_shared)
  add_library(zenohpico::zenohpico_shared SHARED IMPORTED)
  set_target_properties(zenohpico::zenohpico_shared PROPERTIES
    INTERFACE_COMPILE_DEFINITIONS "ZENOH_C_STANDARD=11;ZENOH_LINUX;ZENOH_COMPILER_CLANG"
    INTERFACE_INCLUDE_DIRECTORIES "${_ZENOHPICO_INCLUDE}"
    IMPORTED_LOCATION "${_ZENOHPICO_SO}"
    IMPORTED_SONAME "libzenohpico.so")
  target_link_libraries(zenohpico::zenohpico_shared INTERFACE Threads::Threads)
  set(ZENOHPICO_SHARED_AVAILABLE TRUE)
endif()

if(EXISTS "${_ZENOHPICO_A}" AND NOT TARGET zenohpico::zenohpico_static)
  add_library(zenohpico::zenohpico_static STATIC IMPORTED)
  set_target_properties(zenohpico::zenohpico_static PROPERTIES
    INTERFACE_COMPILE_DEFINITIONS "ZENOH_C_STANDARD=11;ZENOH_LINUX;ZENOH_COMPILER_CLANG"
    INTERFACE_INCLUDE_DIRECTORIES "${_ZENOHPICO_INCLUDE}"
    IMPORTED_LOCATION "${_ZENOHPICO_A}")
  target_link_libraries(zenohpico::zenohpico_static INTERFACE Threads::Threads)
  set(ZENOHPICO_STATIC_AVAILABLE TRUE)
endif()

# 静态优先：默认部署不携带 zenoh 运行库；ZENOH_CPP_PREFER_STATIC=OFF 可退回动态
if(NOT DEFINED ZENOH_CPP_PREFER_STATIC)
  set(ZENOH_CPP_PREFER_STATIC ON)
endif()

if(TARGET zenohpico::zenohpico_static)
  add_library(zenohpico::static ALIAS zenohpico::zenohpico_static)
endif()
if(TARGET zenohpico::zenohpico_shared)
  add_library(zenohpico::shared ALIAS zenohpico::zenohpico_shared)
endif()

if(ZENOH_CPP_PREFER_STATIC AND ZENOHPICO_STATIC_AVAILABLE)
  add_library(zenohpico::lib ALIAS zenohpico::zenohpico_static)
elseif(ZENOHPICO_SHARED_AVAILABLE)
  add_library(zenohpico::lib ALIAS zenohpico::zenohpico_shared)
elseif(ZENOHPICO_STATIC_AVAILABLE)
  add_library(zenohpico::lib ALIAS zenohpico::zenohpico_static)
else()
  message(FATAL_ERROR "zenohpico (Android arm64): ${_ZENOHPICO_PREFIX}/lib 下既没有 .so 也没有 .a")
endif()

message(STATUS "zenoh-pico (Android arm64): ${_ZENOHPICO_PREFIX} "
               "(prefer_static=${ZENOH_CPP_PREFER_STATIC})")
