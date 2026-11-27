# QNX 平台 profile（基于 posix_compatible，QNX 为 POSIX 兼容系统）
# QNX 7.1 提供 pthread（已合并进 libc，qcc 默认链接），使用 unix 系统层。
set(ZP_PLATFORM_SYSTEM_LAYER qnx)
set(ZP_PLATFORM_COMPILE_DEFINITIONS ZENOH_QNX)

set(ZP_PLATFORM_SOURCE_FILES
    "${PROJECT_SOURCE_DIR}/src/system/unix/system.c"
    "${PROJECT_SOURCE_DIR}/src/system/unix/network.c"
    "${PROJECT_SOURCE_DIR}/src/link/transport/udp/raweth_unix.c"
    "${PROJECT_SOURCE_DIR}/src/link/transport/tcp/tcp_posix.c"
    "${PROJECT_SOURCE_DIR}/src/link/transport/udp/udp_posix.c"
    "${PROJECT_SOURCE_DIR}/src/link/transport/serial/tty_posix.c")

if(ZP_UDP_MULTICAST_ENABLED)
    list(APPEND ZP_PLATFORM_SOURCE_FILES
        "${PROJECT_SOURCE_DIR}/src/link/transport/udp/udp_multicast_posix.c")
endif()

# QNX 的 pthread 位于 libc 中，由 qcc 默认链接，无需 find_package(Threads)
set(CHECK_THREADS OFF)
