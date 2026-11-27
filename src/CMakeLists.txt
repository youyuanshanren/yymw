set(YYMW_SHM_SOURCES
    shm/common/descriptor.cpp
    shm/common/registry.cpp
    shm/common/allocator.cpp
    shm/common/pool_shm.cpp
    shm/posix/fd_channel.cpp
    shm/qnx/qnx_shm.cpp
)

set(YYMW_SOURCES
    backend_base.cpp
    mw/middleware.cpp
    mw/config_loader.cpp
    mw/publisher.cpp
    mw/subscriber.cpp
    mw/message.cpp
    mw/shm_buffer.cpp
    mw/rpc_server.cpp
    mw/rpc_client.cpp
    backend/zenoh/zenoh_backend.cpp
    backend/zenoh/zenoh_shm_strategy.cpp
    backend/zenoh/zenoh_native_shm.cpp
    backend/zenoh/zenoh_publisher.cpp
    backend/zenoh/zenoh_subscriber.cpp
    backend/zenoh/zenoh_rpc_server.cpp
    backend/zenoh/zenoh_rpc_client.cpp
    backend/zmq/zmq_backend.cpp
)

if(ANDROID)
    # bionic/NDK 不暴露 shm_open，Android 只用 ashmem/memfd
    list(APPEND YYMW_SHM_SOURCES shm/android/ashmem_shm.cpp)
elseif(NOT QNX)
    # 通用 POSIX shm（Linux/桌面）；QNX 由 qnx_shm.cpp 提供 QnxPosix/TypedMem
    list(APPEND YYMW_SHM_SOURCES shm/linux/posix_shm.cpp)
endif()

# dmabuf（dma-heap）：Linux 内核机制，Android（Linux 内核）同样可用；
# QNX / Windows 无 dma-heap，源码内部已有编译开关，不参与构建
if(NOT QNX)
    list(APPEND YYMW_SHM_SOURCES shm/linux/dmabuf_shm.cpp)
endif()

# ---- shm-only 构建：QNX 等平台只编译共享内存层，不依赖 zenoh ----
if(YYMW_SHM_ONLY)
    add_library(yymw_shm STATIC ${YYMW_SHM_SOURCES})
    add_library(yymw::yymw_shm ALIAS yymw_shm)

    target_include_directories(yymw_shm
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../include>
            $<INSTALL_INTERFACE:include>
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}
            ${CMAKE_CURRENT_SOURCE_DIR}/shm)

    if(QNX)
        # QNX 的 AF_UNIX socket 位于 libsocket
        target_link_libraries(yymw_shm PRIVATE socket)
    endif()

    include(GNUInstallDirs)
    install(TARGETS yymw_shm ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
    install(DIRECTORY ../include/yyshm
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
        FILES_MATCHING PATTERN "*.h")
    return()
endif()

list(APPEND YYMW_SOURCES ${YYMW_SHM_SOURCES})

if(YYMW_BUILD_SHARED)
    add_library(yymw SHARED ${YYMW_SOURCES})
else()
    add_library(yymw STATIC ${YYMW_SOURCES})
endif()

add_library(yymw::yymw ALIAS yymw)

target_include_directories(yymw
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/mw
        ${CMAKE_CURRENT_SOURCE_DIR}/shm)

target_compile_definitions(yymw PRIVATE YYMW_BUILDING_LIBRARY)

# 骨架阶段：yyshm 公共符号尚未全部标注导出宏，先使用默认可见性，
# 量产时再给 yyshm 接口补 YYMW_API 并切回 hidden。
set_target_properties(yymw PROPERTIES
    CXX_VISIBILITY_PRESET default
    VISIBILITY_INLINES_HIDDEN OFF)

# ---- zenoh 后端 ----
if(YYMW_BACKEND STREQUAL "zenohc")
    if(NOT TARGET zenoh-cpp::zenohc)
        message(FATAL_ERROR "[yymw] zenohc backend requested but zenoh-cpp::zenohc not found")
    endif()
    set(YYMW_ZENOH_TARGET zenoh-cpp::zenohc)
elseif(YYMW_BACKEND STREQUAL "zenohpico")
    if(NOT TARGET zenoh-cpp::zenohpico)
        message(FATAL_ERROR "[yymw] zenohpico backend requested but zenoh-cpp::zenohpico not found")
    endif()
    set(YYMW_ZENOH_TARGET zenoh-cpp::zenohpico)
else()
    message(FATAL_ERROR "[yymw] unsupported YYMW_BACKEND: ${YYMW_BACKEND}")
endif()

target_link_libraries(yymw PRIVATE ${YYMW_ZENOH_TARGET})

# ---- 可选 ZMQ 示例后端 ----
if(YYMW_ENABLE_ZMQ AND TARGET PkgConfig::YYMW_ZMQ)
    target_link_libraries(yymw PRIVATE PkgConfig::YYMW_ZMQ)
endif()

if(UNIX AND NOT APPLE)
    find_package(Threads REQUIRED)
    target_link_libraries(yymw PRIVATE Threads::Threads)
endif()

if(QNX)
    # QNX 的 AF_UNIX socket 位于 libsocket
    target_link_libraries(yymw PRIVATE socket)
    # QNX 用共享版 pico 时，ld 在链接可执行文件阶段仍需要 pico 的符号；
    # PRIVATE 依赖不会传给消费者，这里补一条仅 QNX 的接口依赖（不影响其它平台）。
    target_link_libraries(yymw INTERFACE ${YYMW_ZENOH_TARGET})
endif()

if(ANDROID)
    target_link_libraries(yymw PRIVATE android log)
endif()

# ---- 安装 ----
include(GNUInstallDirs)
install(TARGETS yymw
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY ../include/yymw ../include/yyshm
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    FILES_MATCHING PATTERN "*.h")
