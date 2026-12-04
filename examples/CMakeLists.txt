add_executable(yymw_pub pub_shm.cpp)
target_link_libraries(yymw_pub PRIVATE yymw::yymw)

add_executable(yymw_sub sub_shm.cpp)
target_link_libraries(yymw_sub PRIVATE yymw::yymw)

add_executable(yymw_custom_plugin custom_shm_plugin.cpp)
target_link_libraries(yymw_custom_plugin PRIVATE yymw::yymw)

# 自定义传输后端注入（进程内回环，演示 IBackendManager 适配层写法）
add_executable(yymw_custom_backend custom_backend.cpp)
target_link_libraries(yymw_custom_backend PRIVATE yymw::yymw)

add_executable(yymw_video_pub video_pub.cpp)
target_link_libraries(yymw_video_pub PRIVATE yymw::yymw)

add_executable(yymw_video_sub video_sub.cpp)
target_link_libraries(yymw_video_sub PRIVATE yymw::yymw)

add_executable(yymw_rpc_server rpc_server.cpp)
target_link_libraries(yymw_rpc_server PRIVATE yymw::yymw)

add_executable(yymw_rpc_client rpc_client.cpp)
target_link_libraries(yymw_rpc_client PRIVATE yymw::yymw)

# 大帧分块传输（雷达点云等：一帧切多包，接收端重组）
add_executable(yymw_chunk_pub chunked_pub.cpp)
target_link_libraries(yymw_chunk_pub PRIVATE yymw::yymw)

add_executable(yymw_chunk_sub chunked_sub.cpp)
target_link_libraries(yymw_chunk_sub PRIVATE yymw::yymw)

# 大文件完整性传输测试（整文件一帧，接收端落盘 + FNV-1a 64 校验）
add_executable(yymw_file_pub file_pub.cpp)
target_link_libraries(yymw_file_pub PRIVATE yymw::yymw)

add_executable(yymw_file_sub file_sub.cpp)
target_link_libraries(yymw_file_sub PRIVATE yymw::yymw)

# zenoh 组播发现验证（peer 模式，无 connect/listen，只靠 topic + 组播 scouting）
add_executable(yymw_mcast_discovery mcast_discovery.cpp)
target_link_libraries(yymw_mcast_discovery PRIVATE yymw::yymw)

# 端到端传输演示（后端无感：nng=编译期单选 core；zenoh 构建时同样可跑）。
# 验证上层 API 不改即可跑大帧 + RPC + 发现/掉线，后端由 YYMW_TRANSPORT 决定。
if(YYMW_TRANSPORT STREQUAL "nng" OR YYMW_WITH_NNG)
    add_executable(yymw_nng_demo nng_demo.cpp)
    target_link_libraries(yymw_nng_demo PRIVATE yymw::yymw)
endif()
