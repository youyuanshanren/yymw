# ======================================================================
# yymw-new 构建：公开层(mw) + 共享内存层(shm) + 平台适配层(pal) + 自研后端(core)
# 零第三方依赖：不链接 zenoh / nng；仅 Threads +（Linux）rt。
# ======================================================================

set(YYMW_SHM_SOURCES
    shm/common/descriptor.cpp
    shm/common/registry.cpp
    shm/common/allocator.cpp
    shm/common/pool_shm.cpp
    shm/qnx/qnx_shm.cpp)

set(YYMW_SOURCES
    mw/middleware.cpp
    mw/error_code.cpp
    mw/config_loader.cpp
    mw/endpoint.cpp
    mw/publisher.cpp
    mw/subscriber.cpp
    mw/message.cpp
    mw/shm_buffer.cpp
    mw/rpc_server.cpp
    mw/rpc_client.cpp)

# ---- 平台适配层（Linux 全实现；QNX/Android 源码内编译开关隔离）----
list(APPEND YYMW_SOURCES
    pal/pal_time.cpp
    pal/pal_socket.cpp)

# ---- 自研后端 core（DESIGN 取代 zenoh/nng）----
list(APPEND YYMW_SOURCES
    backend/core/common.cpp
    backend/core/frame_codec.cpp
    backend/core/topic_matcher.cpp
    backend/core/callback_executor.cpp
    backend/core/node_context.cpp
    backend/core/topic_registry.cpp
    backend/core/router.cpp
    backend/core/acl_engine.cpp
    backend/core/chunker.cpp
    backend/core/peer_send_queue.cpp
    backend/core/qos_scheduler.cpp
    backend/core/shm_plane.cpp
    backend/core/discovery_manager.cpp
    backend/core/shm_global_registry.cpp
    backend/core/rpc_dispatcher.cpp
    backend/core/transport/tcp_transport.cpp
    backend/core/transport/datagram_transport.cpp
    backend/core/transport/ipc_transport.cpp
    backend/core/core_backend.cpp)

# ---- SHM 平台实现 ----
if(ANDROID)
    list(APPEND YYMW_SHM_SOURCES shm/android/ashmem_shm.cpp shm/posix/fd_channel.cpp)
elseif(WIN32)
    list(APPEND YYMW_SHM_SOURCES shm/windows/win_shm.cpp)
elseif(QNX)
    list(APPEND YYMW_SHM_SOURCES shm/posix/fd_channel.cpp)
else()
    list(APPEND YYMW_SHM_SOURCES shm/linux/posix_shm.cpp shm/posix/fd_channel.cpp)
endif()

if(NOT QNX AND NOT WIN32)
    list(APPEND YYMW_SHM_SOURCES shm/linux/dmabuf_shm.cpp)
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
        ${CMAKE_CURRENT_SOURCE_DIR}/shm
        ${CMAKE_CURRENT_SOURCE_DIR}/backend/core)

target_compile_definitions(yymw PRIVATE YYMW_BUILDING_LIBRARY)

if(NOT YYMW_BUILD_SHARED)
    target_compile_definitions(yymw PUBLIC YYMW_STATIC_LIB)
endif()

set_target_properties(yymw PROPERTIES
    CXX_VISIBILITY_PRESET default
    VISIBILITY_INLINES_HIDDEN OFF)

# ---- 依赖：仅线程库 +（Linux）rt ----
if(UNIX AND NOT APPLE)
    find_package(Threads REQUIRED)
    target_link_libraries(yymw PRIVATE Threads::Threads)
    if(NOT ANDROID AND NOT QNX)
        target_link_libraries(yymw PRIVATE rt)
    endif()
endif()

if(QNX)
    target_link_libraries(yymw PRIVATE socket)
endif()

# ---- 安装 ----
include(GNUInstallDirs)
install(TARGETS yymw EXPORT yymwTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY ../include/yymw ../include/yyshm
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    FILES_MATCHING PATTERN "*.h")
