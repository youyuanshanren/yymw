# yymw 当前已具备功能清单

> 文档生成日期：2026-12-17（进程内类型化总线落地更新）
> 依据：`libyymw/` 源码实现 + `catch_test/` 测试验证  
> 详细设计：见 `DESIGN.md`、`INPROC_TYPED_DESIGN.md`

---

## 0. 传输层

| 功能 | 实现类 | 状态 | 说明 |
|---|---|---|---|
| TCP 可靠网格传输 | `TcpTransport` | ✅ | 单事件循环 + Poller（epoll/poll）+ TimerHeap 定时器小顶堆；写侧两级缓冲 + LoopOp 跨线程串行化 |
| UDP 单播 | `DatagramTransport` (Mode=Udp) | ✅ | 与组播/广播共享一套实现，不可靠通道 |
| UDP 组播 | `DatagramTransport` (Mode=Multicast) | ✅ | 收发显式 `IP_MULTICAST_IF` 绑网卡；组播不可用时自动退化为单播 socket |
| UDP 广播 | `DatagramTransport` (Mode=Broadcast) | ✅ | 定向广播地址（`192.168.x.255`） |
| AF_UNIX 同机通道 | `IpcTransport` | ✅ | SOCK_DGRAM 数据报；`SO_PEERCRED` 校验 uid；Android 支持 `@` 前缀抽象命名空间套接字 |
| WebSocket 传输 | — | ❌ | 预留扩展点（`kCapWs`、`TransportKind::Ws`），未实现 |

---

## 1. 帧协议（FrameCodec）

| MsgType | 值 | 状态 | 说明 |
|---|---|---|---|
| MSG_HELLO | 1 | ✅ | 握手：交换 node_id、能力位、端点、主题版本 |
| MSG_WELCOME | 2 | ✅ | 握手响应 |
| MSG_SUB | 3 | ✅ | 订阅（pattern + qos） |
| MSG_UNSUB | 4 | ✅ | 取消订阅 |
| MSG_DATA | 5 | ✅ | 数据帧 |
| MSG_RPC_REQ | 6 | ✅ | RPC 请求 |
| MSG_RPC_REP | 7 | ✅ | RPC 响应 |
| MSG_PING / MSG_PONG | 8 / 9 | ✅ | 心跳（配合 TCP keepalive） |
| MSG_BYE | 10 | ✅ | **优雅退出**：进程主动退出时发 MSG_BYE，对端标记 reason="bye" 优雅清理，不计异常掉线 |
| MSG_DENY | 11 | ✅ | ACL 拒绝 |
| MSG_PUB_ADVERTISE | 12 | ✅ | 发布通告 |
| MSG_SVC_ADVERTISE | 13 | ✅ | **RPC 服务名通告**：本机 RPC 服务启动时向对端通告，用于 hasService() 可用性检查 |
| MSG_SHM_DATA | 14 | ✅ | **同机零拷贝**：携带共享内存 Descriptor 而非完整载荷 |

帧格式：24 字节帧头（显式小端序列化，禁止 memcpy 结构体上线）+ topic bytes + payload bytes + crc32 校验。

---

## 2. 发布订阅

| 功能 | 实现类 | 状态 | 说明 |
|---|---|---|---|
| 主题层级模型（`/` 分隔） | `TopicMatcher` | ✅ | zenoh 风格 |
| 通配符订阅 `*` | `TopicMatcher` | ✅ | 恰好一层 |
| 通配符订阅 `**` / `#` | `TopicMatcher` | ✅ | 任意多层（含零层），`a/**/b` 匹配 `a/b` |
| 同进程直接投递 | `Router` | ✅ | 直接入回调队列 |
| 同机零拷贝扇出 | `Router` + `ShmPlane` | ✅ | 同机订阅者共享同一 SHM slot，引用计数管理 |
| 同机 IPC/TCP 回退 | `Router` | ✅ | 消息小于 `shm.threshold` 或 SHM 不可用时回退 |
| 远端 TCP 可靠投递 | `Router` + `TcpTransport` | ✅ | |
| 远端 UDP 不可靠投递 | `Router` + `DatagramTransport` | ✅ | |
| 去重（防止网络路径重复） | `DedupWindow` | ✅ | `(source_node, msg_id)` 环形位图窗口去重 |
| 多发语义 | `Router` | ✅ | 同一条消息：本机 SHM 写一次 + 每个远端各发一次 |
| 进程内类型化发布/订阅 | `LocalBus` / `TypedPublisher` | ✅ | `std::shared_ptr<const T>` 零拷贝扇出、通配符、每订阅 strand FIFO、有界队列与溢出策略、异常隔离、帧池；详见 §15 |
| 按订阅者组合分发 | `TypedPublisher` + `ByteInterest` | ✅ | `ShmFanout`（同系统 SHM 对端 + 本进程共享同一片 SHM 视图）/ `LocalShared` / `RemoteOnly`；字节侧只编码一次并复用分块 |

---

## 3. QoS

| 策略 | 实现类 | 状态 | 说明 |
|---|---|---|---|
| Reliability（Reliable / BestEffort） | `QosScheduler` + `Router` | ✅ | |
| History（KeepLast / KeepAll） | `PeerSendQueue` | ✅ | |
| Depth（每 Peer 队列深度） | `PeerSendQueue` | ✅ | 默认 64 |
| Deadline（帧存活期限） | `TimerHeap` | ✅ | 超时淘汰 |
| Priority（0–9） | `QosScheduler` | ✅ | 10 级子队列 + 同级 FIFO |
| Lifespan | `PeerSendQueue` | ✅ | 帧入队时记录过期时间 |

配置优先级：全局默认 → topic 级（JSON）→ 单次发布覆盖。

---

## 4. 大帧拆组包

| 功能 | 实现类 | 状态 | 说明 |
|---|---|---|---|
| 不可靠通道大帧拆分 | `DatagramSplitter` (chunker.h) | ✅ | 单块 ≤MTU-头部（默认 1400B），避免 IP 分片 |
| 接收端重组 | `DatagramReassembler` | ✅ | `(src_node, frame_id)` 位图记录已到块 |
| 重组超时淘汰 | `DatagramReassembler` | ✅ | 配置 `chunked.reassemble_timeout_ms`（默认 3s） |
| 重组内存上限 | `DatagramReassembler` | ✅ | `chunked.max_reassembly_bytes` 防对端撑爆内存 |
| Reliable 通道不分块 | TCP | ✅ | 流式写大帧 + 长度前缀 |

---

## 5. 自动发现与组网

### 5.1 同机路径（零配置自动建连）

| 功能 | 实现类 | 状态 | 说明 |
|---|---|---|---|
| 全局注册表段 | `ShmGlobalRegistry` | ✅ | POSIX: `shm_open/mmap`；Windows: `CreateFileMappingA` 命名映射，按名跨进程 attach 无需 fd 传递；定长节点槽数组 + 心跳扫描 + 进程存活检测 |
| 注册表槽 v2 内联 pub/sub 主题 | `ShmGlobalRegistry` | ✅ | 主题变更即时 bump `topics_version`，无需版本号协商 |
| 零配置同机自动建连 | `CoreBackend::autoconnectScan()` | ✅ | 默认开启（`registry.auto_connect=true`）；周期扫描注册表存活节点主题集合 → TopicMatcher 匹配 → 自动建连；uuid 小者发起防互拨 |
| 同机节点心跳与异常清理 | `ShmGlobalRegistry` | ✅ | 心跳超时（默认 3s）+ pid 存活探测 → 标记 Dead → 回收槽位 |
| 同机节点遍历 | `global_registry.h` LocalNodeInfo API | ✅ | 外部查询当前本机活跃节点（含 `caps` 能力位，业务节点据此识别本机 router） |

### 5.2 跨机路径（beacon v2 无状态匹配）

| 功能 | 实现类 | 状态 | 说明 |
|---|---|---|---|
| beacon v2（主题自包含） | `DiscoveryManager` | ✅ | magic `"YMD"` version=2；自包含 pub_topics + sub_patterns + topic_digest 粗筛；内联字节超限时 topics_inline=0 退化 |
| 组播 beacon | `DiscoveryManager` | ✅ | `discovery.mcast_group` 组播组；收发显式 `IP_MULTICAST_IF` 绑网卡 |
| 单播 beacon 直发 | `DiscoveryManager` | ✅ | `discovery.unicast_peers` 静态 peer 兜底（组播不可用时，如 USB RNDIS） |
| 发现作用域 | `discovery.scope`（`all`/`local`） | ✅ | `local` = 不启动网络 beacon，同机走注册表、跨设备只经路由链（DESIGN §9.5）；非法值告警回退 `all` |
| 无状态主题匹配自动建连 | `CoreBackend` | ✅ | 每收一拍 beacon 即 TopicMatcher 匹配 → 未连接则建连；拨号在途 CAS 去重 |
| 注册表 router 直连 | `CoreBackend::autoconnectScan()` | ✅ | 注册表槽 caps 带 `kCapRouter` 且本机有订阅 → 免 uuid 裁决直拨（scope=local 下业务节点找 router 的唯一通道） |
| 注册表 router 可见性 | `CoreBackend::onPeerUp()` | ✅ | HELLO caps+system_id 复核登记可见集（beacon 之外的第二路径，覆盖 scope=local 与静态 connect） |
| 匹配回发通告快路径 | `CoreBackend` | ✅ | 对新节点/主题版本变化的通告，单播回发自身（版本号去重防风暴） |
| **MSG_BYE 优雅退出** | `CoreBackend` / `TcpTransport` | ✅ | 进程主动退出时向已连接对端发 MSG_BYE；对端标记 reason="bye" 优雅清理，不计异常掉线指标 |
| 租约超时判静默掉线 | `DiscoveryManager` | ✅ | 每节点维护租约表（仅用于判死，不承载目录语义） |
| TCP FIN/RST 立即判死 | `TcpTransport` | ✅ | 收到 FIN/RST → drop_peer → 上报 on_dead（reason="disconnect"） |
| kill -9 崩溃恢复自动重连 | `TcpTransport` + beacon | ✅ | 崩溃后 TCP FIN 立即判死；新进程首拍 beacon 自动重建 |
| heartbeat/keepalive | `TcpTransport` + `TimerHeap` | ✅ | SO_KEEPALIVE + MSG_PING/PONG 配合定时器判死 |

### 5.3 防互拨与重复建连

| 功能 | 实现 | 状态 | 说明 |
|---|---|---|---|
| uuid 字典序小者优先发起 | CoreBackend 建连决策 | ✅ | 同机和跨机路径共用，防双向同时 connect |
| 拨号在途 CAS 去重 | `TcpTransport` | ✅ | 同一目标只做一次 TCP connect；重复 connect 返回相同 future/直接忽略 |
| HELLO 身份去重 | `TcpTransport` | ✅ | 握手后登记 node_id，避免重复 |

---

## 6. 共享内存子系统

| 功能 | 实现类 | 状态 | 说明 |
|---|---|---|---|
| POSIX 共享内存 Provider | `PosixProvider` (linux/posix_shm.cpp) | ✅ | `shm_open + ftruncate + mmap` |
| memfd Provider | `DmabufProvider` (linux/dmabuf_shm.cpp) | ✅ | `memfd_create` syscall |
| Android ashmem Provider | `AshmemProvider` (android/ashmem_shm.cpp) | ✅ | memfd_create syscall 直调（无 /dev/ashmem 节点依赖） |
| QNX 共享内存 Provider | `QnxProvider` (qnx/qnx_shm.cpp) | ✅ | `shm_open` + typed_mem |
| Windows 命名映射 Provider | `WinProvider` (windows/win_shm.cpp) | ✅ | 命名文件映射 + DuplicateHandle |
| 池化分配器 | `PooledProvider` | ✅ | 固定 slot 大小 + 空闲栈 O(1) 分配 |
| 进程间引用计数 | `yyshm::RefCount` | ✅ | `std::atomic<uint32_t>` 置于共享内存，attach +1 / Release -1 |
| 描述符跨进程传递 | `yyshm::FdChannel` (posix/fd_channel.cpp) | ✅ | Unix domain socket + SCM_RIGHTS；Windows 用 DuplicateHandle |
| Descriptor 显式序列化 | `ShmPlane::serializeDesc/deserializeDesc` | ✅ | 显式小端，禁止裸结构体上线 |
| POSIX 抽象套接字命名 | `IpcTransport` | ✅ | Android 支持 `@` 前缀 |
| 同机数据面启用/回退 | `ShmPlane::init()` | ✅ | 不支持 POSIX SHM 的平台 init() 返回 false，上层自动退回拷贝路径 |
| SHM 只读零拷贝视图 | `shmBufferView(Message, offset, length)` | ✅ | 返回持有 `SegmentPtr` 引用的只读 `ShmBuffer`；类型化 `ShmFanout` 下本地订阅者共享同一片 SHM payload |

---

## 7. ACL

| 功能 | 实现类 | 状态 | 说明 |
|---|---|---|---|
| 节点名通配符 allow/deny | `AclEngine` | ✅ | glob 通配 |
| IP/CIDR allow/deny | `AclEngine` | ✅ | CIDR 匹配 |
| topic 通配符 allow/deny | `AclEngine` | ✅ | 复用 TopicMatcher |
| deny 优先于 allow | `AclEngine` | ✅ | 判定顺序：deny 匹配 → 拒绝；allow 列表非空时默认拒绝不在名单内者 |
| 发现层 ACL（beacon 来源节点名） | `DiscoveryManager` + `AclEngine` | ✅ | 收到 beacon 先校验 allow_peer |
| 连接层 ACL（accept 后来源 IP） | `CoreBackend` + `AclEngine` | ✅ | 拒绝即关闭 |
| 订阅层 ACL | `CoreBackend` + `AclEngine` | ✅ | SUB pattern 命中 deny_topics → 拒绝 |
| 发布层 ACL | `Router` + `AclEngine` | ✅ | 本机发布前校验 |
| 同机 SHM 路径 ACL 不绕过 | `ShmPlane` 投递前过 ACL | ✅ | |
| 进程内类型化路径免检 | `LocalBus` | ✅ | 进程内不接 ACL 引擎；远端类型订阅代理注册到后端时仍按订阅 ACL 校验 |

---

## 8. RPC

| 功能 | 实现类 | 状态 | 说明 |
|---|---|---|---|
| 同步调用 | `RpcClient` + `RpcDispatcher` | ✅ | `call(request, timeout_ms)` |
| 异步调用 | `RpcClient` | ✅ | `call_async` 回调 |
| 结构化错误码 | `RpcClient::callResult()` | ✅ | `RpcResult { status, payload, error }`：Timeout / NoService / PeerError / TransportError / Cancelled |
| 服务目录可用性检查 | `RpcClient::hasService()` | ✅ | 本地 handler + 对端 MSG_SVC_ADVERTISE 通告 |
| 多 service 多 server | `RpcDispatcher` | ✅ | 按 service 名查提供者 |
| 应答原路返回 | `RpcDispatcher` | ✅ | 按请求到达时的连接 + 对端 node_id，不只用 uuid 查 peer |
| 并发在飞 | `RpcDispatcher` | ✅ | call_id 路由表 |
| 超时清理 | `RpcDispatcher` + `TimerHeap` | ✅ | 定时器扫描 + 上限防止 pending 表泄漏 |
| 取消 | `RpcClient::shutdown()` | ✅ | 在飞请求以 Cancelled 返回 |

---

## 9. 配置（JSON）

| 功能 | 状态 | 说明 |
|---|---|---|
| 内置 JSON 解析器 | ✅ | 对象/数组/字符串/数字/布尔/null，零第三方依赖 |
| 多级覆盖 | ✅ | 内置默认 → 配置文件 → 应用传入 Config |
| 严格校验 | ✅ | 类型不符报错（带路径）、未知字段 warning |
| node 段（name/uuid/host_id） | ✅ | |
| net 段（interfaces/tcp_listen/enable_udp/enable_ipc/keepalive_ms/rcvbuf_bytes） | ✅ | |
| discovery 段（enabled/mcast_group/mcast_port/beacon_ms/lease_ms/unicast_peers/scope） | ✅ | `scope`：`all`（默认）/`local`（发现作用域，DESIGN §9.5） |
| registry 段（enabled/segment_name/max_nodes/heartbeat_ms/dead_ms/auto_connect） | ✅ | |
| shm 段（mode/threshold/pool_slot_size/pool_slot_count/allow_any_peer_uid） | ✅ | |
| chunked 段（enabled/threshold/chunk_size/reassemble_timeout_ms/max_reassembly_bytes） | ✅ | |
| qos 段（default + topics 数组：pattern/reliability/depth/priority 等） | ✅ | |
| acl 段（allow_nodes/deny_nodes/allow_cidrs/deny_cidrs/deny_topics/allow_topics） | ✅ | |
| rpc 段（default_timeout_ms/max_inflight） | ✅ | |
| node_role 段（system_id/router） | ✅ | router 角色唯一真源（DESIGN §18.2）；system_id 缺省取 host_id |
| relay 段（enabled/fanout/direct_fallback/backpressure/max_queue_depth） | ✅ | 固定 relay 数据面（DESIGN §18.3） |
| router 段（enabled/priority/advertise/control_services/peers） | ✅ | 中心节点能力开关 + `peers` 静态互联对端列表（DESIGN §18.5-§18.7） |
| history 段（patterns/max_bytes_per_topic/depth/ttl_ms） | ✅ | 内存环形回看三重上限（DESIGN §18.4） |
| inproc 段（enabled/workers/queue_capacity/overflow/pool_capacity/enable_frame_pool） | ✅ | 进程内类型化总线配置；`overflow` 非法值告警并回退 `drop_oldest`（DESIGN §5.7） |

---

## 10. 平台适配层（PAL）

| 模块 | Linux | Android | QNX | Windows |
|---|---|---|---|---|
| pal_socket（BSD socket + 非阻塞） | ✅ | ✅ | ✅ | ✅ TCP/UDP/组播/广播（Winsock2） |
| pal_socket IPC 原语（ipcBind/ipcSendto/ipcRecvfrom） | ✅ AF_UNIX | ✅ AF_UNIX | ✅ AF_UNIX | ✅ UDP 回环等价实现（`127.0.0.1:<port>` 端点，语义与 AF_UNIX SOCK_DGRAM 一致） |
| pal_poller（epoll/poll/WSAPoll） | ✅ epoll | ✅ epoll | ✅ poll | ✅ WSAPoll |
| pal_shm（Posix/memfd/ashmem/Qnx/Win） | ✅ | ✅ | ✅ | ✅ WinProvider |
| pal_time（MONOTONIC） | ✅ | ✅ | ✅ | ✅ |
| pal_netif（getifaddrs/netlink/GetAdaptersAddresses） | ✅ | ✅ | ✅ | ✅ GetAdaptersAddresses + GetBestInterfaceEx |
| pal_process（kill(pid,0) + starttime） | ✅ | ✅ | ✅ | ✅ OpenProcess + 退出码 |
| pal_fd_pass（SCM_RIGHTS/DuplicateHandle） | ✅ | ✅ | ✅ | ✅ |

跨平台编译状态：
- **Linux x86_64**：完整编译 + 单测全绿 + 跨机实机验证通过
- **Android arm64**：完整编译 + 单测全绿 + 板端实机验证通过
- **QNX aarch64**：编译通过（qnx710 工具链），无可用设备运行时测试
- **Windows x86_64（mingw 交叉）**：编译 0 错 0 警 + Win10 实机回归 **31/31 全绿**。SHM 数据面已移植（CreateFileMappingA 命名映射 + PooledProvider/Attacher），零配置 auto-discovery + SHM fanout 零拷贝全部就绪；网络面（TCP/UDP/组播/发现/IPC/relay/history）同步实测通过

---

## 11. 定时器与事件循环

| 功能 | 实现类 | 状态 | 说明 |
|---|---|---|---|
| 定时器小顶堆 | `TimerHeap` | ✅ | keepalive、拨号退避、重组超时淘汰统一驱动；到期序正确、同刻 FIFO |
| 单事件循环 | `TcpTransport` + `pal_poller` | ✅ | accept、收发、心跳、拨号退避全部收敛，线程数 O(1) |
| LoopOp 跨线程串行化 | `TcpTransport` | ✅ | 外部线程请求 connect/close 经队列交由循环线程执行 |
| 两级非阻塞写缓冲 | `TcpTransport` | ✅ | pend_buf/out_buf + CAS 排队 flush |

---

## 12. 回调与错误处理

| 功能 | 实现类 | 状态 | 说明 |
|---|---|---|---|
| 回调线程池 | `CallbackExecutor` | ✅ | 默认 2 线程 |
| 每 subscriber 保序串行 | `CallbackExecutor` | ✅ | 每 subscriber 一个逻辑队列，不同 subscriber 并行 |
| 传输线程不直接执行业务回调 | 架构约束 | ✅ | 所有回调统一切换到回调线程池 |
| flush 排空队列 | `Middleware` / `TcpTransport` | ✅ | `flush(timeout_ms)` 等待可靠发送队列排空 |
| shutdown 严格有序 | `Middleware` / `CoreBackend` | ✅ | 停数据面 → flush → 注销注册表 → 停发现 → 关闭传输 → 释放 shm |
| 析构不抛异常 | 架构约束 | ✅ | 所有线程 join 完成才返回 |
| 结构化错误码 | `ErrorCode` (error_code.h) | ✅ | Publish 返回 false 后可查 lastError() 定位网络问题 |
| PeerEventCallback | `IBackendManager::setPeerEventCallback` | ✅ | 不依赖 enableDiscovery；Down 事件携带 reason + ErrorCode |

---

## 13. 指标与诊断

| 功能 | 状态 | 说明 |
|---|---|---|
| Publisher 指标（publishedCount / shmPublishedCount / allocFailures） | ✅ | `IPublisherBackend` 接口 |
| Subscriber 指标（receivedCount / shmReceivedCount / attachFailures / duplicateDropped） | ✅ | `ISubscriberBackend` 接口 |
| TcpTransport 指标（connectedNodes / recvFrames / sentFrames） | ✅ | 内部 getters |
| DatagramTransport 指标（sentFrames / recvFrames / droppedFrames / malformed） | ✅ | 内部 getters |
| ShmPlane 指标（published / received / attachFailures） | ✅ | 内部 getters |
| NodeStats / TopicStats | ✅ | `stats.h` 公开 API |
| relay 扇出指标（relay_fanout_sent / relay_fanout_dropped / relay_shm_alloc_fail / relay_direct_fallback） | ✅ | NodeStats；所有丢弃路径有计数（禁止静默丢帧） |
| history 指标（history_stored / history_evicted / history_evicted_bytes） | ✅ | NodeStats + `HistoryStore::stats()`（query/backlog/rejected） |
| 本机节点枚举 | ✅ | `Middleware::localNodes()` |
| Publisher 最近一次错误码 | ✅ | `IPublisherBackend::lastError()` |

---

## 14. 中心路由节点 yymw-router（DESIGN §18）

| 功能 | 实现类 | 状态 | 说明 |
|---|---|---|---|
| 固定 relay 角色声明 | `node_role.router` + beacon/HELLO 能力位 `kCapRouter/kCapRelay/kCapDirectory` | ✅ | 配置确定、不做选举（OPT-04 延后） |
| system_id 跨系统识别 | beacon v2 尾字段 + HELLO 尾字段 | ✅ | 旧版本对端不发即兼容（缺省同 host_id） |
| 单入口收敛 | `CoreBackend::subSuppressedFor()` | ✅ | 业务节点本系统可见 router 时，不向异系统非 router 对端下发 SUB；router 首见时对已直连的异系统 publisher 补发 UNSUB 撤回 |
| 业务节点强制连 router | `CoreBackend::onDiscoveryAnnounce()` / `autoconnectScan()` | ✅ | 同系统 kCapRouter + 有本地订阅 → 无条件拨号（不受 uuid 裁决约束，防双方都不拨号的建连死锁）；beacon 与注册表两条路径 |
| 聚合订阅上转 | `CoreBackend::propagateSubUpstream/UnsubUpstream` | ✅ | pattern 差集转发给异系统上游 publisher（origin 排除防路由链回声，`patternRemoteCount` 判定 0→1 / N→0）；聚合视图同步纳入 beacon sub_patterns |
| relay 扇出 | `CoreBackend::onIngestData()`（`Router::setIngestHook`） | ✅ | `(src_uuid, seq)` 透传，接收端 DedupWindow 去重；大帧走 SHM 描述符、小帧/跨机走拷贝 |
| 路由链静态互联 | `router.peers` + `TcpTransport` 持久拨号 | ✅ | router 间跨设备建连不依赖 beacon（DESIGN §18.7）；scope=local 下数据面 SUB 沿链传播 / 同系统 publisher 聚合 SUB 重放（注册表 pub 匹配过滤）；建议链式/星型，避免成环 |
| direct fallback 退化 | `CoreBackend::forgetRouter()` | ✅ | router 离开可见集（判死/leave）→ 向异系统 publisher 重放 SUB（`relay_direct_fallback` 计数） |
| 历史回看内存环形 | `core::HistoryStore`（`IHistoryBackend` 抽象） | ✅ | depth / max_bytes / ttl 三重上限，满则丢最旧并计数；预留磁盘后端 |
| 历史镜像订阅 | `history.patterns` 预编译 TopicMatcher | ✅ | router 对命中 pattern 的流多收一份（ingest 时写入，不投递业务回调） |
| 控制面 RPC | `CoreBackend::registerRouterServices()` | ✅ | `yymw.ctrl.ListNodes / ListTopics / GetStats`、`yymw.router.ListBacklog / QueryHistory`（紧凑二进制线格式） |
| router 进程 | `apps/yymw-router`（`YYMW_BUILD_ROUTER`，默认 ON） | ✅ | daemon / `--stats --nodes --topics --backlog` 查询模式；Linux/systemd 交付，QNX/Windows 首版不交付 |
| 价值演示 | `demo/router_video_demo.cpp` | ✅ | router / pub / sub / joiner 四角色 |
| 跨子网桥接 | `demo/bridge_demo.cpp` + `bridge/*.json` | ✅ | Linux 单机双网卡当网关：router 角色 + 固定 relay，Android（RNDIS 子网）与 Windows（局域网子网）各经静态 `connect_endpoint` 连入，router 按 `system_id` 差异做跨系统中继；星型拓扑 route 深=1，业务节点零跨设备配置，纯 TCP 无组播依赖。真机双向验证：Android pub→Windows sub 10/10、Windows pub→Android sub 10/10 |
| e2e 测试 | `test_router_relay_e2e` / `test_router_history_e2e` / `test_router_chain_e2e` / `test_history_store` | ✅ | 单入口扇出 + 退化直连；历史备份 + 迟加入查询不重不漏；路由链（scope=local + peers）四节点全链路：SUB 沿链传播 / 数据 (src,seq) 透传去重 / 退订沿链撤回；环形缓存三重上限单测 |

---

## 15. 进程内类型化消息总线（INPROC_TYPED_DESIGN Phase 1 + Phase 2 核心）

| 功能 | 实现类 | 状态 | 说明 |
|---|---|---|---|
| 本地类型总线 | `LocalBus`（typed_bus.h/.cpp） | ✅ | 按 topic + `* / ** / #` 通配符匹配；每订阅独立 strand 串行 FIFO；有界队列 `drop_oldest`/`drop_newest`；回调异常隔离与计数；`stats()`/`subscriberCount()`/`close()`；回调内可重入发布/订阅/退订 |
| 类型化订阅句柄 | `TypedSubscription<T>` | ✅ | RAII move-only，reset/析构自动退订；句柄可晚于 `LocalBus` 析构 |
| 类型化发布者 | `TypedPublisher<T, Codec>`（typed_publisher.h） | ✅ | `publish(shared_ptr<const T>)` / `publish(const T&)` / `emplace` / `acquire` / 统计；`NoCodec<T>` 本地零编码、`TrivialCodec<T>` 字节/SHM codec |
| 分发模式 | `DeliveryMode` | ✅ | `ShmFanout` / `LocalShared` / `RemoteOnly`；发布时按本地类型订阅数与后端兴趣实时决策 |
| SHM 共享主表示 | `ShmFanout` + `shmBufferView` | ✅ | 同系统存在 `kCapShm` 对端且 Codec `kShmCapable`、`borrow` 实际返回 SHM 时，payload 只写一片 SHM；本进程类型订阅者收到指向同一片 SHM 的零拷贝 `shared_ptr<const T>`（引用计数挂 `SegmentPtr`），远端走 SHM 描述符/UDS/TCP 回退 |
| 帧池 | `FramePool<T>`（frame_pool.h） | ✅ | 按类型复用槽位，`acquire/emplace/poolStats`；池满堆分配回退并计数；`enable_frame_pool=false` 关闭 |
| 远端类型订阅 | `Middleware::subscribe<T, Codec>` + `SourceMask` | ✅ | `Local`/`Remote`/`All`；`Remote/All` 经 remote-only 后端代理（跳过本机发布回环）复用 `Subscriber` 重组后解码，再汇入同一 strand |
| 后端兴趣与视图扩展 | `IBackendManager::byteInterest` / `createRemoteSubscriber` / `shareShm` | ✅ | 默认保守实现兼容自定义后端；`CoreBackend` 按本机非 remote-only 订阅、同机 `kCapShm` 对端、跨 host 与 router 下游统计 |
| 配置 | `Config::inproc` + JSON `inproc` 段 | ✅ | `enabled/workers/queue_capacity/overflow/pool_capacity/enable_frame_pool`，缺省向后兼容 |
| 测试 | `test_inproc_bus` | ✅ | 9 用例 188 断言：配置、LocalBus 基础/通配符/类型不匹配/FIFO/重入/溢出/异常/生命周期/帧池、本地 typed 零编码、typed+byte 共存单次编码、跨 TCP 远端类型订阅、SHM Fanout 本地视图共享 |

> 暂缓项：`publishErased/subscribeErased`、`DeliveryPlan` 缓存与失效通知、`Frame<T>/FrameBox` 零分配句柄、§13 auth key 握手；详见 `docs/INPROC_TYPED_DESIGN.md` §14.3。

---

## 16. 项目结构

```
libyymw/
  include/
    yymw/         # 公开头文件（稳定 API）：含 typed_bus.h / typed_publisher.h / frame_pool.h
    yyshm/        # 共享内存子库公开头文件
  src/
    backend/core/
      transport/  # TcpTransport / DatagramTransport / IpcTransport
      *.h/cpp     # CoreBackend / Router / DiscoveryManager / TopicRegistry
                  # TopicMatcher / RpcDispatcher / QosScheduler / AclEngine
                  # ShmPlane / ShmGlobalRegistry / Chunker / FrameCodec
                  # CallbackExecutor / NodeContext / TimerHeap / PeerSendQueue
                  # DedupWindow / HistoryStore
    mw/           # 公共 API 层实现（Middleware / Publisher / Subscriber / typed_bus 等）
    pal/          # 平台适配层（epoll / poll / WSAPoll / socket / time）
    shm/          # 共享内存 Provider/Attacher 平台实现
      linux/      # PosixProvider / DmabufProvider
      android/    # AshmemProvider
      qnx/        # QnxProvider
      windows/    # WinProvider
      posix/      # FdChannel（SCM_RIGHTS）
      common/     # Pool/Allocator/Registry/Descriptor（平台无关）
```

```
apps/yymw-router/ # 中心路由节点常驻进程（DESIGN §18.6）

bridge/            # 跨子网桥接配置与说明（router_linux.json / node_android.json / node_win.json + README）
demo/bridge_demo.cpp # 跨子网桥接验证（router|pub|sub 三角色，Linux 桥接 Android 与 Windows）

catch_test/test_inproc_bus.cpp # 进程内类型化总线单测/e2e（9 用例）
```
