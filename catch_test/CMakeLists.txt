# Catch2 单测 + 本机 e2e。链接自研后端库 yymw::yymw。
# 内部头（topic_matcher/frame_codec/common 等）经 -Ilibyymw/src/backend/core 暴露；
# 公共头经 -Ilibyymw/include 暴露（yymw/*.h）。
set(CATCH_INCLUDE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/catch)
add_library(Catch INTERFACE)
target_include_directories(Catch INTERFACE ${CATCH_INCLUDE_DIR})

set(YYMW_TEST_LIST
    test_error_code
    test_topic_matcher
    test_frame_codec
    test_endpoint
    test_json_merge
    test_pubsub_tcp_e2e
    test_acl
    test_chunker
    test_qos
    test_config_ext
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
    test_acl_runtime
    test_topic_stats
    test_pubsub_fanout
    test_rpc_e2e
    test_network_information
    test_keepalive_e2e)

foreach(test_name ${YYMW_TEST_LIST})
    add_executable(${test_name} ${test_name}.cpp)
    target_include_directories(${test_name} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../libyymw/include
        ${CMAKE_CURRENT_SOURCE_DIR}/../libyymw/src
        ${CMAKE_CURRENT_SOURCE_DIR}/../libyymw/src/backend/core)
    target_link_libraries(${test_name} PRIVATE yymw::yymw Catch)
    add_test(NAME ${test_name} COMMAND ${test_name} -s -r compact)
    # e2e 涉及建连与线程调度，给足超时
    set_tests_properties(${test_name} PROPERTIES TIMEOUT 60)
    # 返回 77 = 平台功能缺失而跳过（如 Android 上 ShmPlane/ShmGlobalRegistry 桩）
    set_tests_properties(${test_name} PROPERTIES SKIP_RETURN_CODE 77)
    # Catch2 在 Android 上会调用 __android_log_write，需要链接 -llog
    if(ANDROID)
        target_link_libraries(${test_name} PRIVATE log)
    endif()
endforeach()
