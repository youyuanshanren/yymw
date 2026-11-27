# ======================================================================
# zenoh-pico 源码构建（可选，替代预编译集成树）
#
# 由 YYMW_ZENOH_PICO_FROM_SOURCE 触发，仅在 YYMW_BACKEND=zenohpico 时生效：
#   - 从 git 子模块 3rdpart/zenoh-pico-src 现编 zenoh-pico（纯 C，交叉友好）；
#   - 用仓库自带的 zenoh-cpp C++ 头（3rdpart/zenoh-cpp/include）拼出下游
#     既有目标名 zenoh-cpp::zenohpico，src/CMakeLists.txt 无需改动；
#   - zenoh-c（Rust 后端）不参与源码模式，仍走预编译树。
#
# 平台 profile 与补丁（见 docs/05-zenoh-backend-build.md）：
#   - Linux           ：ZP_PLATFORM=linux，无需补丁
#   - Android         ：ZP_PLATFORM=linux（bionic 复用 unix 系统层），
#                       需打 android-support.patch（bionic 无 pthread_cancel）
#   - QNX             ：ZP_PLATFORM=qnx（上游无此 profile），
#                       需 qnx-support.patch + overlay/cmake/platforms/qnx.cmake
#
# 补丁施加在 build 树内的源码副本上，子模块工作区始终保持干净，
# 因而 QNX / Android 两种交叉可在同一份子模块上交替构建、互不污染。
# ======================================================================

set(_PICO_SUBMODULE "${CMAKE_CURRENT_SOURCE_DIR}/3rdpart/zenoh-pico-src")

if(NOT EXISTS "${_PICO_SUBMODULE}/CMakeLists.txt")
    message(FATAL_ERROR
        "[yymw] YYMW_ZENOH_PICO_FROM_SOURCE=ON，但子模块源码不存在：${_PICO_SUBMODULE}\n"
        "       先拉取子模块：git submodule update --init 3rdpart/zenoh-pico-src")
endif()

set(_PICO_PATCHES "${CMAKE_CURRENT_SOURCE_DIR}/3rdpart/zenoh-pico-src-patches")

# ---- 判定平台 profile 与所需补丁 ----
if(CMAKE_SYSTEM_NAME STREQUAL "QNX")
    set(_ZP_PLATFORM qnx)
elseif(ANDROID OR CMAKE_SYSTEM_NAME STREQUAL "Android")
    set(_ZP_PLATFORM linux)   # 走 linux profile，但需要 bionic 补丁
    set(_PICO_IS_ANDROID TRUE)
else()
    set(_ZP_PLATFORM linux)   # 本机 Linux，无需补丁
endif()

# ---- 把 pico 源码拷进 build 树（子模块本体不动） ----
set(_PICO_WORK "${CMAKE_BINARY_DIR}/_zenoh-pico-src")
foreach(_entry CMakeLists.txt version.txt PackageConfig.cmake.in zenohpico.pc.in include src cmake)
    file(COPY "${_PICO_SUBMODULE}/${_entry}" DESTINATION "${_PICO_WORK}")
endforeach()

# ---- 按需给源码副本打补丁（幂等：命中已打标记则跳过） ----
# 用标准 patch 而非 git apply：副本位于外层仓库的 build 树内，
# git apply 会把非本仓库跟踪的文件判为 Skipped 而不生效。
find_program(YYMW_PATCH_EXECUTABLE NAMES patch gpatch REQUIRED)

if(_PICO_IS_ANDROID)
    file(READ "${_PICO_WORK}/src/system/unix/system.c" _pico_system_c)
    if(NOT _pico_system_c MATCHES "__ANDROID__")
        message(STATUS "[yymw] zenoh-pico : applying Android support patch (bionic pthread_cancel)")
        execute_process(
            COMMAND "${YYMW_PATCH_EXECUTABLE}" -p1 --forward -i "${_PICO_PATCHES}/android-support.patch"
            WORKING_DIRECTORY "${_PICO_WORK}" RESULT_VARIABLE _patch_rc)
        if(NOT _patch_rc EQUAL 0)
            message(FATAL_ERROR "[yymw] 应用 Android 补丁失败：${_PICO_PATCHES}/android-support.patch")
        endif()
    endif()
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "QNX")
    file(READ "${_PICO_WORK}/include/zenoh-pico/system/common/platform.h" _pico_platform_h)
    if(NOT _pico_platform_h MATCHES "ZENOH_QNX")
        message(STATUS "[yymw] zenoh-pico : applying QNX support patch")
        execute_process(
            COMMAND "${YYMW_PATCH_EXECUTABLE}" -p1 --forward -i "${_PICO_PATCHES}/qnx-support.patch"
            WORKING_DIRECTORY "${_PICO_WORK}" RESULT_VARIABLE _patch_rc)
        if(NOT _patch_rc EQUAL 0)
            message(FATAL_ERROR "[yymw] 应用 QNX 补丁失败：${_PICO_PATCHES}/qnx-support.patch")
        endif()
        # 新增的 qnx.cmake profile 作为 overlay 复制进去
        file(COPY "${_PICO_PATCHES}/overlay/cmake/platforms/qnx.cmake"
             DESTINATION "${_PICO_WORK}/cmake/platforms")
    endif()
endif()

# ---- zenoh-pico 构建配置 ----
set(ZP_PLATFORM "${_ZP_PLATFORM}" CACHE STRING "" FORCE)
if(ZENOH_CPP_PREFER_STATIC)
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
else()
    set(BUILD_SHARED_LIBS ON CACHE BOOL "" FORCE)
endif()
set(BUILD_EXAMPLES    OFF CACHE BOOL "" FORCE)
set(BUILD_TESTING     OFF CACHE BOOL "" FORCE)
set(BUILD_TOOLS       OFF CACHE BOOL "" FORCE)
set(BUILD_INTEGRATION OFF CACHE BOOL "" FORCE)
set(PACKAGING         OFF CACHE BOOL "" FORCE)
set(ASAN              OFF CACHE BOOL "" FORCE)
# libyymw 默认是 SHARED：静态链入的 pico .a 必须是 PIC 目标，否则
# 链接 libyymw.so 时报 relocation R_X86_64_PC32 against symbol。PREFER_STATIC
# 关闭时 pico 自身就是 SHARED（已 PIC），这里统一打开不影响。
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

message(STATUS "[yymw] zenoh-pico : building from source (submodule 3rdpart/zenoh-pico-src, ZP_PLATFORM=${_ZP_PLATFORM})")

add_subdirectory("${_PICO_WORK}" "${CMAKE_BINARY_DIR}/zenoh-pico-build")

if(NOT TARGET zenohpico::lib)
    message(FATAL_ERROR "[yymw] zenoh-pico 源码构建后未产生 zenohpico::lib 目标")
endif()

# ---- 包装成下游既有的目标名 zenoh-cpp::zenohpico ----
# C++ 封装头仍用预编译集成树里的 include/zenoh/*.hxx（header-only）。
if(NOT TARGET zenoh-cpp_zenohpico)
    add_library(zenoh-cpp_zenohpico INTERFACE)
    target_compile_definitions(zenoh-cpp_zenohpico INTERFACE ZENOHCXX_ZENOHPICO)
    target_include_directories(zenoh-cpp_zenohpico INTERFACE "${ZENOH_CPP_ROOT}/include")
    target_link_libraries(zenoh-cpp_zenohpico INTERFACE zenohpico::lib)
    add_library(zenoh-cpp::zenohpico ALIAS zenoh-cpp_zenohpico)
endif()
set(ZENOH_CPP_ACTIVE_BACKEND "zenohpico")
