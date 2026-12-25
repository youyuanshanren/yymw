# =============================================================================
# demo — 每个公开类 / 功能面一个自校验 demo（DESIGN §14.1 类清单）。
# 全部打印 PASS/FAIL 并以 0/非 0 退出，可脚本化验证。
# 跨机配对 demo：comm_demo / big_frame_demo（两台主机各跑一端）。
# =============================================================================
set(YYMW_DEMO_LIST
    hello_pubsub        # Middleware / Publisher / Subscriber / Message / stats
    net_pubsub_demo     # 跨节点 TCP 发布订阅 + NodeStats 计数
    qos_demo            # QoSConfig 全局默认 + topic 级规则 + 丢帧审计
    shm_demo            # ShmBuffer 零拷贝（Android 堆兜底路径）
    rpc_demo            # RpcServer / RpcClient / RpcResult 错误码
    config_demo         # Config / load_config_file / Endpoint 全 scheme
    chunked_demo        # 大帧自动拆包 / 组包 + 双端统计
    acl_demo            # AclEngine 白黑名单语义（运行时挂接待接入）
    discovery_demo      # DiscoveryManager beacon 自动发现 + 掉线检测
    registry_demo       # ShmGlobalRegistry / local_nodes（Android 桩 → SKIP）
    yyshm_pool_demo     # yyshm Provider/Pool/RefCount/崩溃强收
    big_frame_demo      # 跨机 4MB 大帧配对 demo（pub|sub）
    fanout_demo         # 视频帧多发：同机 SHM + 局域网网络（pub|local|remote）
    comm_demo           # 跨机综合验证（pub/sub + RPC 双向）
    reconnect_demo      # 零配置跨机按 key 自动建连 + 掉线重启重连验证
    router_video_demo   # yymw-router 中心节点：单入口扇出 + 迟加入历史回放（DESIGN §18）
    bridge_demo         # 跨子网桥接：Linux router 桥接 Android 与 Windows（pub/sub）
    network_demo        # 链路监控 + 对端上下线事件 + last_error 查询（LINK_MONITOR）
    inproc_typed_demo   # 同进程 LocalBus typed sub + 跨进程 Remote typed sub（INPROC_TYPED_DESIGN）
    scope_demo)  # 发布范围 PubScope：All/LocalAndHost/LocalOnly/RemoteOnly + fail fast

if(WIN32)
    # 依赖 fork() / SIGKILL 构造崩溃强收场景，Windows 暂不参与构建
    list(REMOVE_ITEM YYMW_DEMO_LIST yyshm_pool_demo)
endif()

foreach(demo ${YYMW_DEMO_LIST})
    add_executable(${demo} ${demo}.cpp)
    target_link_libraries(${demo} PRIVATE yymw::yymw)
    target_include_directories(${demo} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../libyymw/include
        ${CMAKE_CURRENT_SOURCE_DIR}/../libyymw/src
        ${CMAKE_CURRENT_SOURCE_DIR}/../libyymw/src/backend/core)
endforeach()
