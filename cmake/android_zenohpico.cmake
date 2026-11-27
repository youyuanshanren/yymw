# ======================================================================
# Android：从预编译 zenoh-pico 安装树创建 zenoh-cpp::zenohpico
#
# 安装树来源：
#   middleware/build/android_src/out_arm64_multicast/install
# 其中已包含 include/、lib/libzenohpico.so、lib/cmake/zenohpico。
# ======================================================================

set(YYMW_ZENOH_PICO_ROOT
    "${CMAKE_CURRENT_SOURCE_DIR}/../middleware/build/android_src/out_arm64_multicast/install"
    CACHE PATH "Android zenoh-pico install root")

if(NOT EXISTS "${YYMW_ZENOH_PICO_ROOT}/lib/libzenohpico.so")
    message(FATAL_ERROR
        "[yymw] Android zenoh-pico not found under ${YYMW_ZENOH_PICO_ROOT}. "
        "Build zenoh-pico for Android first, or set -DYYMW_ZENOH_PICO_ROOT=...")
endif()

list(APPEND CMAKE_PREFIX_PATH "${YYMW_ZENOH_PICO_ROOT}")
set(zenohpico_DIR "${YYMW_ZENOH_PICO_ROOT}/lib/cmake/zenohpico"
    CACHE PATH "zenohpico CMake config dir" FORCE)
find_package(zenohpico REQUIRED CONFIG)

if(NOT TARGET zenoh-cpp::zenohpico)
    add_library(zenoh-cpp_zenohpico INTERFACE IMPORTED)
    set_target_properties(zenoh-cpp_zenohpico PROPERTIES
        INTERFACE_INCLUDE_DIRECTORIES
            "${CMAKE_CURRENT_SOURCE_DIR}/../middleware/3rdpart/zenoh-cpp/include"
        INTERFACE_COMPILE_DEFINITIONS
            "ZENOHCXX_ZENOHPICO"
        INTERFACE_LINK_LIBRARIES
            "zenohpico::lib")
    add_library(zenoh-cpp::zenohpico ALIAS zenoh-cpp_zenohpico)
    message(STATUS "[yymw] Android zenoh-pico: ${YYMW_ZENOH_PICO_ROOT}")
endif()
