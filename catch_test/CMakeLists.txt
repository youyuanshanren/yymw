# Catch2 单测 + 本机 e2e。链接自研后端库 yymw::yymw。
# 内部头（topic_matcher/frame_codec/common 等）经 -Ilibyymw/src/backend/core 暴露；
# 公共头经 -Ilibyymw/include 暴露（yymw/*.h）。
#
# 编译性能约定（改动本文件前请先读）：
#   1) Catch2 v2 实现体只在 catch_main.cpp 中展开 —— 它是全工程唯一 #define
#      CATCH_CONFIG_MAIN 的 TU。其余测试源文件只包含声明头（catch.hpp 第 8804 行
#      起的实现块不参与编译）。此前每个测试文件各自 #define CATCH_CONFIG_MAIN，
#      同一份 60 万字节实现被重复编译 26 遍，单 TU 6.0s vs 2.3s 的差距即来源于此。
#   2) catch.hpp 由 CatchPch 预编译一次，各测试目标 REUSE_FROM 复用同一份 .gch
#      （约 90MB）。若改成每个目标各自 target_precompile_headers，会各生成一份
#      约 2GB 的磁盘占用。
#   3) 任何 CATCH_CONFIG_* 宏都必须在 CatchMain / CatchPch / 各测试目标三处保持一致。
#      GCC 会比对宏集合，不一致时 PCH 直接失效并静默回退全量解析（等于白做预编译）。
set(CATCH_INCLUDE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/catch)
set(CATCH_HEADER ${CATCH_INCLUDE_DIR}/catch.hpp)

# ---- Catch2 实现体：全工程只编译一次 ----
add_library(CatchMain STATIC catch_main.cpp)
target_include_directories(CatchMain PUBLIC ${CATCH_INCLUDE_DIR})

# ---- 预编译头载体：仅为生成唯一一份 catch.hpp 的 PCH，不链接进测试 ----
add_library(CatchPch STATIC catch_pch.cpp)
target_include_directories(CatchPch PUBLIC ${CATCH_INCLUDE_DIR})
target_precompile_headers(CatchPch PRIVATE ${CATCH_HEADER})
# PCH 的编译选项必须与使用方逐一相同，否则 GCC 报 -Winvalid-pch 并静默丢弃 PCH：
# 可执行目标拿到的是 -fPIE，而 CMake 给静态库的 POSITION_INDEPENDENT_CODE 是 -fPIC，
# 二者不兼容，因此这里显式对齐为 -fPIE（不要改回 POSITION_INDEPENDENT_CODE）。
if(CMAKE_CXX_COMPILE_OPTIONS_PIE)
    set_target_properties(CatchPch PROPERTIES POSITION_INDEPENDENT_CODE OFF)
    target_compile_options(CatchPch PRIVATE ${CMAKE_CXX_COMPILE_OPTIONS_PIE})
endif()

set(YYMW_TEST_LIST
    test_error_code
    test_log
    test_version
    test_topic_matcher
    test_frame_codec
    test_timer_heap
    test_endpoint
    test_environment
    test_router_config
    test_json_merge
    test_pubsub_tcp_e2e
    test_acl
    test_chunker
    test_qos
    test_config_ext
    test_inproc_bus
    test_pubsub_datagram_e2e
    test_pubsub_be_e2e
    test_pubsub_ipc_e2e
    test_pubsub_reconnect_e2e
    test_pubsub_registry_e2e
    test_pubsub_shm_e2e
    test_topic_directory_e2e
    test_crash_reap
    test_discovery_e2e
    test_discovery_mw_e2e
    test_registry_crash
    test_registry_corruption
    test_registry_retry_e2e
    test_registry_fallback_e2e
    test_acl_runtime
    test_topic_stats
    test_pubsub_fanout
    test_rpc_e2e
    test_network_information
    test_keepalive_e2e
    test_history_store
    test_router_relay_e2e
    test_router_history_e2e
    test_router_chain_e2e
    test_typed_mixed_e2e
    test_pubsub_scope)

if(WIN32)
    # 这三个 e2e 依赖 fork() / waitpid() / SIGKILL 构造崩溃场景，
    # Windows 无对应语义（需改用 CreateProcess），暂不参与 Windows 构建
    list(REMOVE_ITEM YYMW_TEST_LIST
        test_crash_reap
        test_keepalive_e2e
        test_registry_crash
        test_registry_corruption
        test_registry_retry_e2e)
endif()

foreach(test_name ${YYMW_TEST_LIST})
    add_executable(${test_name} ${test_name}.cpp)
    target_include_directories(${test_name} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../libyymw/include
        ${CMAKE_CURRENT_SOURCE_DIR}/../libyymw/src
        ${CMAKE_CURRENT_SOURCE_DIR}/../libyymw/src/backend/core)
    # 复用 CatchPch 生成的同一份 catch.hpp 预编译头
    target_precompile_headers(${test_name} REUSE_FROM CatchPch)
    target_link_libraries(${test_name} PRIVATE yymw::yymw CatchMain)
    # router 配置解析测试：直接编译 apps/yymw-router/router_config.cpp，
    # yypack/nlohmann 仅对这些测试目标可见，不进入 libyymw
    if(test_name STREQUAL "test_config_ext" OR test_name STREQUAL "test_json_merge" OR test_name STREQUAL "test_router_config")
        target_sources(${test_name} PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/../apps/yymw-router/router_config.cpp)
        target_include_directories(${test_name} PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/../apps/yymw-router
            ${CMAKE_CURRENT_SOURCE_DIR}/../apps/yymw-router/third_party/yypack/include)
    endif()
    add_test(NAME ${test_name} COMMAND ${test_name} -s -r compact)
    # e2e 涉及建连与线程调度，给足超时
    set_tests_properties(${test_name} PROPERTIES TIMEOUT 60)
    # 返回 77 = 平台功能缺失而跳过（如 Android 上 ShmPlane/ShmGlobalRegistry 桩 ）
    set_tests_properties(${test_name} PROPERTIES SKIP_RETURN_CODE 77)
    # router e2e 同时拉起 3~4 个后端事件循环，对 CPU 争抢敏感：标记串行，
    # 避免 -j 并行下因调度延迟使 wait_until 超时（单独/串行均稳定通过）。
    if(test_name STREQUAL "test_router_relay_e2e" OR test_name STREQUAL "test_router_history_e2e" OR test_name STREQUAL "test_router_chain_e2e" OR test_name STREQUAL "test_registry_fallback_e2e")
        set_tests_properties(${test_name} PROPERTIES RUN_SERIAL TRUE)
    endif()
    # Catch2 在 Android 上会调用 __android_log_write，需要链接 -llog
    if(ANDROID)
        target_link_libraries(${test_name} PRIVATE log)
    endif()
endforeach()
