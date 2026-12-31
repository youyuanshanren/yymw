# ======================================================================
# libyymw 构建：公开层(mw) + 共享内存层(shm) + 平台适配层(pal) + 自研后端(core)
# 零第三方依赖：仅 Threads +（Linux）rt。
# 源码位于 libyymw/src/，公开头位于 libyymw/include/{yymw,yyshm}。
# ======================================================================

set(_YYMW_SRC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/src)

set(YYMW_SHM_SOURCES
    src/shm/common/descriptor.cpp
    src/shm/common/registry.cpp
    src/shm/common/allocator.cpp
    src/shm/common/pool_shm.cpp
    src/shm/qnx/qnx_shm.cpp)

set(YYMW_SOURCES
    src/mw/middleware.cpp
    src/mw/error_code.cpp
    src/mw/environment.cpp
    src/mw/endpoint.cpp
    src/mw/publisher.cpp
    src/mw/subscriber.cpp
    src/mw/message.cpp
    src/mw/shm_buffer.cpp
    src/mw/network_information.cpp
    src/mw/rpc_server.cpp
    src/mw/rpc_client.cpp
    src/mw/typed_bus.cpp
    src/mw/log.cpp)

# ---- 平台适配层（Linux 全实现；QNX/Android/Windows 源码内编译开关隔离）----
# pal_poller 双后端互斥编译：epoll（Linux/Android）与 poll/WSAPoll（其余平台）
list(APPEND YYMW_SOURCES
    src/pal/pal_time.cpp
    src/pal/pal_socket.cpp
    src/pal/pal_poller_epoll.cpp
    src/pal/pal_poller_poll.cpp)

# ---- 自研后端 core（DESIGN §4）----
list(APPEND YYMW_SOURCES
    src/backend/core/common.cpp
    src/backend/core/frame_codec.cpp
    src/backend/core/topic_matcher.cpp
    src/backend/core/callback_executor.cpp
    src/backend/core/node_context.cpp
    src/backend/core/topic_registry.cpp
    src/backend/core/router.cpp
    src/backend/core/acl_engine.cpp
    src/backend/core/chunker.cpp
    src/backend/core/peer_send_queue.cpp
    src/backend/core/qos_scheduler.cpp
    src/backend/core/shm_plane.cpp
    src/backend/core/discovery_manager.cpp
    src/backend/core/shm_global_registry.cpp
    src/backend/core/loopback_directory.cpp
    src/backend/core/rpc_dispatcher.cpp
    src/backend/core/history_store.cpp
    src/backend/core/transport/tcp_transport.cpp
    src/backend/core/transport/datagram_transport.cpp
    src/backend/core/transport/ipc_transport.cpp
    src/backend/core/core_backend.cpp)

# ---- SHM 平台实现 ----
if(ANDROID)
    list(APPEND YYMW_SHM_SOURCES src/shm/android/ashmem_shm.cpp src/shm/posix/fd_channel.cpp)
elseif(WIN32)
    list(APPEND YYMW_SHM_SOURCES src/shm/windows/win_shm.cpp)
elseif(QNX)
    list(APPEND YYMW_SHM_SOURCES src/shm/posix/fd_channel.cpp)
else()
    list(APPEND YYMW_SHM_SOURCES src/shm/linux/posix_shm.cpp src/shm/posix/fd_channel.cpp)
endif()

if(NOT QNX AND NOT WIN32)
    list(APPEND YYMW_SHM_SOURCES src/shm/linux/dmabuf_shm.cpp)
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
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${_YYMW_SRC_DIR}
        ${_YYMW_SRC_DIR}/mw
        ${_YYMW_SRC_DIR}/shm
        ${_YYMW_SRC_DIR}/backend/core)

target_compile_definitions(yymw PRIVATE YYMW_BUILDING_LIBRARY)

if(NOT YYMW_BUILD_SHARED)
    target_compile_definitions(yymw PUBLIC YYMW_STATIC_LIB)
endif()

set_target_properties(yymw PROPERTIES
    CXX_VISIBILITY_PRESET default
    VISIBILITY_INLINES_HIDDEN OFF)

# ---- 版本与构建信息：git 短码 + __DATE__/__TIME__，每次构建刷新 ----
include(${CMAKE_CURRENT_SOURCE_DIR}/../cmake/YyBuildInfo.cmake)
yy_add_build_info(yymw
    SOURCE_DIR  ${CMAKE_CURRENT_SOURCE_DIR}/..
    HEADER      yymw/version.h
    GEN_FILE    yymw_build_info.cpp
    LABEL       yymw
    NAMESPACE   yymw
    VERSION     ${PROJECT_VERSION}
    LOG_HEADER  yymw/log.h
    LOG_MACRO   YYMW_LOG_INFO)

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

if(WIN32)
    # Winsock2：pal_socket/pal_poller 的 Windows 后端依赖；
    # iphlpapi：listIfaceStates（GetAdaptersAddresses）与
    # defaultRoute（GetBestInterfaceEx/GetIfTable/GetIpForwardTable2）依赖
    target_link_libraries(yymw PRIVATE ws2_32 iphlpapi)
endif()

# ---- 安装 ----
include(GNUInstallDirs)
install(TARGETS yymw EXPORT yymwTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY include/yymw include/yyshm
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    FILES_MATCHING PATTERN "*.h")

# ---- find_package(yymw) 支持（与 yynet/yytools 统一的方法）----
# 生成 yymwConfig.cmake / yymwConfigVersion.cmake 并连同
# yymwTargets.cmake（install(EXPORT)）安装到 <prefix>/<libdir>/cmake/yymw/，
# 第三方工程 find_package(yymw CONFIG REQUIRED) 即可拿到 yymw::yymw 导入目标。
include(CMakePackageConfigHelpers)
configure_package_config_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/../cmake/yymwConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/yymwConfig.cmake"
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/yymw)
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/yymwConfigVersion.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion)
install(
    EXPORT yymwTargets
    FILE yymwTargets.cmake
    NAMESPACE yymw::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/yymw)
install(
    FILES "${CMAKE_CURRENT_BINARY_DIR}/yymwConfig.cmake"
          "${CMAKE_CURRENT_BINARY_DIR}/yymwConfigVersion.cmake"
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/yymw)
