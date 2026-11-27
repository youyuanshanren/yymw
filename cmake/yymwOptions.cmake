# ======================================================================
# 构建选项与平台默认值
# ======================================================================

option(YYMW_BUILD_SHARED "Build shared library" ON)
option(YYMW_BUILD_EXAMPLES "Build examples" OFF)
option(YYMW_BUILD_TESTS "Build unit tests" OFF)
# 只构建共享内存层（不依赖 zenoh），用于 QNX 等平台的编译性检查
option(YYMW_SHM_ONLY "Build only the shm layer (no zenoh backend)" OFF)

# 可选的 ZMQ 示例后端（需 libzmq；找不到时自动回退 zenoh）
option(YYMW_ENABLE_ZMQ "Build optional ZMQ backend example (requires libzmq)" OFF)

set(YYMW_BACKEND "" CACHE STRING "zenoh backend: zenohc | zenohpico")

# ---- 平台默认 ----
if(NOT YYMW_BACKEND)
    if(ANDROID OR CMAKE_SYSTEM_NAME STREQUAL "QNX")
        set(YYMW_BACKEND zenohpico)
    else()
        set(YYMW_BACKEND zenohc)
    endif()
endif()

# ---- SHM 能力开关 ----
option(YYMW_SHM_NATIVE "Enable zenoh-c native SHM (Linux only)" OFF)
option(YYMW_SHM_POSIX "Enable POSIX shm provider/attacher" ON)
option(YYMW_SHM_ASHMEM "Enable Android ashmem/memfd provider" OFF)
option(YYMW_SHM_QNX "Enable QNX typed-memory provider" OFF)
option(YYMW_SHM_FD_CHANNEL "Enable AF_UNIX + SCM_RIGHTS fd channel" OFF)
option(YYMW_SHM_CUSTOM "Enable third-party provider registry" ON)

if(YYMW_BACKEND STREQUAL "zenohc")
    set(YYMW_SHM_NATIVE ON CACHE BOOL "" FORCE)
endif()

if(ANDROID)
    set(YYMW_SHM_ASHMEM ON CACHE BOOL "" FORCE)
    set(YYMW_SHM_FD_CHANNEL ON CACHE BOOL "" FORCE)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "QNX")
    set(YYMW_SHM_QNX ON CACHE BOOL "" FORCE)
    # QNX 7.1 SDP 是 GCC 8.3，不支持 C++20；代码仅依赖 C++17。
    # 必须用 gnu++17（EXTENSIONS ON）：严格 c++17（__STRICT_ANSI__）下
    # QNX 头文件不暴露 __EXT_QNX 扩展（MAP_PHYS 等）与 POSIX 声明。
    set(CMAKE_CXX_STANDARD 17)
    set(CMAKE_CXX_EXTENSIONS ON)
    # QNX 7.1 + GNU libstdc++ 已知冲突：yvals.h 定义 _C2=1，破坏
    # stl_map.h 的模板参数 _C2。用前缀头先展开 yvals.h 再取消该宏。
    add_compile_options("-include" "${CMAKE_CURRENT_SOURCE_DIR}/cmake/qnx_gpp_fix.h")
endif()

# ---- 全局编译定义 ----
if(YYMW_SHM_POSIX)
    add_compile_definitions(YYMW_HAS_POSIX_SHM=1)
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
