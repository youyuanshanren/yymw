# ======================================================================
# 构建选项与平台默认值
# ======================================================================

option(YYMW_BUILD_SHARED "Build shared library" ON)
option(YYMW_BUILD_EXAMPLES "Build examples" OFF)
option(YYMW_BUILD_TESTS "Build unit tests" OFF)
# 只构建共享内存层（不依赖 zenoh），用于 QNX 等平台的编译性检查
option(YYMW_SHM_ONLY "Build only the shm layer (no zenoh backend)" OFF)

set(YYMW_BACKEND "" CACHE STRING "zenoh backend: zenohc | zenohpico")

# ---- 传输后端单选（编译期，发布版只编一个后端，应用与配置均不感知）----
# zenoh : 默认，core 用 zenoh 后端（YYMW_BACKEND 进一步选 zenohc/zenohpico）
# nng   : core 直接编入 nng 后端并链 libnng；发布版无 zenoh 路径
# 注意：这里选的是"发布进二进制的那个后端"，不是运行时开关，也不是配置项。
set(YYMW_TRANSPORT "zenoh" CACHE STRING "compiled-in transport backend: zenoh | nng")
set_property(CACHE YYMW_TRANSPORT PROPERTY STRINGS zenoh nng)

# ---- nng 传输后端（附加、可注入；不影响 zenoh 默认后端）----
# ON 时额外编译 yymw_nng 静态库（src/backend/nng），应用可
# Middleware(create_nng_backend(config)) 注入使用。zenoh/mw 代码不改。
option(YYMW_WITH_NNG "Build the injectable nng transport backend (yymw_nng)" OFF)
set(YYMW_NNG_INCLUDE_DIR "" CACHE PATH "nng headers dir (contains nng/nng.h)")
set(YYMW_NNG_LIBRARY "" CACHE FILEPATH "path to libnng (static .a or .so) to link")

# zenoh 静态优先（默认 ON）：把 libzenohc.a / libzenohpico.a 链进 libyymw，
# 部署时无需携带 libzenohc.so / libzenohpico.so。OFF 可退回动态链接。
option(ZENOH_CPP_PREFER_STATIC "Prefer static zenoh libraries" ON)

# zenoh-pico 源码模式（默认 OFF）：ON 时从 git 子模块 3rdpart/zenoh-pico-src
# 现编 zenoh-pico，便于更换工具链时随源码交叉编译；仅对 YYMW_BACKEND=zenohpico
# 生效，zenoh-c（Rust）不受影响仍走预编译树。详见 cmake/zenohPicoFromSource.cmake。
option(YYMW_ZENOH_PICO_FROM_SOURCE "Build zenoh-pico backend from 3rdpart submodule source" OFF)

# ---- 平台默认 ----
if(NOT YYMW_BACKEND)
    if(ANDROID OR CMAKE_SYSTEM_NAME STREQUAL "QNX")
        set(YYMW_BACKEND zenohpico)
    else()
        set(YYMW_BACKEND zenohc)
    endif()
endif()

# ---- YYMW_TRANSPORT 校验：nng 时置编译定义，让 core 走 nng 后端 ----
if(NOT YYMW_TRANSPORT)
    set(YYMW_TRANSPORT zenoh)
endif()
if(NOT YYMW_TRANSPORT STREQUAL "zenoh" AND NOT YYMW_TRANSPORT STREQUAL "nng")
    message(FATAL_ERROR "[yymw] YYMW_TRANSPORT must be 'zenoh' or 'nng', got: ${YYMW_TRANSPORT}")
endif()
if(YYMW_TRANSPORT STREQUAL "nng")
    add_compile_definitions(YYMW_TRANSPORT_NNG=1)
    # nng 编进 core，无需再单独构建注入用的 yymw_nng 目标
    set(YYMW_WITH_NNG OFF CACHE BOOL "" FORCE)
endif()

# ---- SHM 能力开关 ----
option(YYMW_SHM_NATIVE "Enable zenoh-c native SHM (Linux only)" OFF)
option(YYMW_SHM_POSIX "Enable POSIX shm provider/attacher" ON)
option(YYMW_SHM_ASHMEM "Enable Android ashmem/memfd provider" OFF)
option(YYMW_SHM_QNX "Enable QNX typed-memory provider" OFF)
option(YYMW_SHM_WIN32 "Enable Win32 named-mapping provider" OFF)
option(YYMW_SHM_FD_CHANNEL "Enable AF_UNIX + SCM_RIGHTS fd channel" OFF)
option(YYMW_SHM_CUSTOM "Enable third-party provider registry" ON)

if(YYMW_BACKEND STREQUAL "zenohc")
    set(YYMW_SHM_NATIVE ON CACHE BOOL "" FORCE)
endif()

if(ANDROID)
    set(YYMW_SHM_ASHMEM ON CACHE BOOL "" FORCE)
    set(YYMW_SHM_FD_CHANNEL ON CACHE BOOL "" FORCE)
endif()

# ---- Windows：走 Win32 命名映射，POSIX/dmabuf/fd 通道全部关闭 ----
# zenoh-c 的原生 SHM 只在 Linux 可用，Windows 上不注册 ZenohNative。
if(WIN32)
    set(YYMW_SHM_WIN32 ON CACHE BOOL "" FORCE)
    set(YYMW_SHM_POSIX OFF CACHE BOOL "" FORCE)
    set(YYMW_SHM_FD_CHANNEL OFF CACHE BOOL "" FORCE)
    set(YYMW_SHM_NATIVE OFF CACHE BOOL "" FORCE)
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

# ======================================================================
# 编译器选项
#
# MSVC 必加 /utf-8：源文件是无 BOM 的 UTF-8 且含中文注释，MSVC 默认按
# 本地代码页（简体中文系统为 CP936）解码，部分汉字尾字节会吞掉换行，
# 导致枚举/宏定义被并成一行，产生成片的 C2838/C2059 语法错误。
# ======================================================================
if(MSVC)
    add_compile_options(
        /utf-8            # 源字符集 + 执行字符集统一 UTF-8
        /permissive-      # 标准一致性模式
        /Zc:__cplusplus   # __cplusplus 反映真实标准版本
        /Zc:preprocessor  # 标准预处理器，避免传统宏展开的怪行为
        /W3               # 警告级别
    )
    add_compile_definitions(
        _CRT_SECURE_NO_WARNINGS
        NOMINMAX              # 不定义 min/max 宏，避免与 std::min/max 冲突
        WIN32_LEAN_AND_MEAN
        _WIN32_WINNT=0x0A00   # Windows 10 及以上
    )
elseif(MINGW)
    add_compile_options(-fno-strict-aliasing)
endif()

