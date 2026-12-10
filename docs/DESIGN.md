# yymw-new 自研跨平台通信中间件 — 详细设计文档

版本：v1.0（设计基线）
定位：替代 yymw 中 zenoh / nng 后端的自研网络层；公开头文件与 `yymw` 基本一致，仅做扩展；零第三方依赖（仅 OS socket / shm / 线程原语）。

---

## 1. 设计目标与非目标

### 1.1 目标

| 编号 | 目标 | 对应设计章节 |
|---|---|---|
| G1 | 公开 API 与 yymw 头文件基本兼容（Middleware / Publisher / Subscriber / RpcClient / RpcServer / Message / ShmBuffer / Config），允许扩展 | §3、§4 |
| G2 | 跨平台：Linux、Android、QNX、Windows（同一套核心代码 + 平台适配层） | §10 |
| G3 | 自研传统 socket 连接：TCP server/client、UDP 单播、UDP 广播、UDP 组播、WebSocket（可选）、IPC/Unix domain socket | §6 |
| G4 | 发布订阅 + RPC 为一等公民 | §5、§8 |
| G5 | 同系统大数据走共享内存；支持引用计数、支持共享内存池 | §7 |
| G6 | zenoh 风格通配符订阅（`*`、`**`、`#`） | §5.3 |
| G7 | 自动发现、自动组网（本机注册表 + 网络 beacon + 静态 peer） | §9 |
| G8 | 全局 JSON 配置文件，集中管理所有节点行为 | §11 |
| G9 | 同一 topic 同时多发：本机订阅者走 SHM，远端订阅者走 TCP/UDP/组播，发布者无感知 | §5.4 |
| G10 | 按 topic/QoS 选择可靠性：UDP 广播不可靠、TCP 可靠、组播、优先级、deadline | §5.5 |
| G11 | 大文件自动拆包 / 组包，对业务透明 | §5.6 |
| G12 | 全系统唯一共享内存"全局注册表"：节点信息、订阅/发布主题登记、快速握手、快速重连、异常清理 | §9.2 |
| G13 | 白名单 / 黑名单（节点、IP、topic 三个维度） | §12 |

### 1.2 非目标（明确不做，避免过度设计）

- 不做跨互联网 NAT 穿透、不做 TLS/加密（预留 `ITransport` 扩展点，后续叠加 DTLS/TLS 层）。
- 不承诺 exactly-once；可靠通道提供 **at-least-once + 接收端 msg_id 去重**，效果为"不重不漏"（在连接未重建的前提下）。
- 不做 broker 中心化的持久化存储；可靠语义是"连接内可靠"，不是"磁盘持久"。
- 不做 DDS 完整的 22 种 QoS；只实现 Reliability / History / Depth / Deadline / Priority / Lifespan 六项（见 §5.5）。

---

## 2. 总体架构

```
┌──────────────────────────── 应用层 ───────────────────────────┐
│  Publisher   Subscriber   RpcClient   RpcServer   Middleware  │  ← 与 yymw 头文件兼容
└──────────────────────────────┬───────────────────────────────┘
┌──────────────────────────────┴──── 核心层（平台无关） ─────────┐
│  NodeContext（节点本体、uuid、host_id、生命周期）               │
│  TopicRegistry（主题/通配符匹配、订阅表、发布表）               │
│  Router（按订阅者选路、多发、去重、QoS 调度）                   │
│  Chunker / Reassembler（大帧拆组包）                            │
│  RpcDispatcher（请求路由、超时、并发）                          │
│  DiscoveryManager（发现编排、租约、节点表）                     │
│  AclEngine（白/黑名单）                                       │
│  ConfigLoader（JSON 配置、热更新）                              │
└──────────────┬───────────────────────────────┬────────────────┘
┌──────────────┴─── 本机面 ──────────┐  ┌───────┴──── 网络面 ────┐
│ ShmGlobalRegistry（全局注册表段）   │  │ TransportManager        │
│ ShmPool（数据段池 + 引用计数）      │  │  ├ TcpTransport         │
│ ShmRing（按发布者的数据环）         │  │  ├ UdpTransport         │
│ FdChannel（SCM_RIGHTS 传 fd）       │  │  ├ MulticastTransport   │
│ EventNotifier（futex/eventfd/...）  │  │  ├ BroadcastTransport   │
└────────────────────────────────────┘  │  └ WsTransport(可选)     │
                                        └─────────────────────────┘
┌──────────────────────── 平台适配层（PAL） ──────────────────────┐
│ pal_socket / pal_shm / pal_event / pal_time / pal_thread /      │
│ pal_netif（网卡枚举、多网卡选择）/ pal_process（pid 存活探测）   │
└─────────────────────────────────────────────────────────────────┘
```

关键分层约束：

1. **核心层不出现任何 `#include <sys/socket.h>`**，只能通过 PAL 与 `ITransport` 接口。
2. **Router 只面对"逻辑订阅者"**，由 TransportManager 决定实际通道；同机/异机差异对 Publisher 完全透明。
3. **所有回调统一派发到回调线程池**，传输线程不直接调用业务代码（规避 yymw-new 实测中"回调里调用 disable_discovery 死锁"这一类问题）。

---

## 3. 公开头文件清单（与 yymw 对齐 + 扩展）

保持 `libyymw/include/yymw/*.h` 路径与类名不变，使存量代码只需重新链接即可迁移；新增能力通过**新增字段 / 新增重载 / 新增头文件**提供，不破坏旧签名。

### 3.1 保持不变的公开头文件

| 头文件 | 类 | 说明 |
|---|---|---|
| `yymw/export.h` | `YYMW_API` 宏 | 导出符号，跨平台 dll/so |
| `yymw/platform.h` | 平台宏 | `YYMW_LINUX / YYMW_ANDROID / YYMW_QNX / YYMW_WINDOWS` |
| `yymw/types.h` | `Reliability`、`ShmMode`、`ShmAllocMode` | 扩展 `TransportKind`、`HistoryKind`、`Priority` |
| `yymw/config.h` | `Config`、`ShmConfig`、`DiscoveryConfig`、`ChunkedConfig` | 扩展 `QosConfig`、`AclConfig`、`NetConfig`、`RegistryConfig`，见 §11 |
| `yymw/message.h` | `Message` | 扩展 `topic()`、`source_node()`、`transport()`、`seq()` |
| `yymw/shm_buffer.h` | `ShmBuffer` | 语义不变：move-only、借出/归还、堆兜底 |
| `yymw/publisher.h` | `Publisher` | 扩展 `publish(..., const QosOverride&)`、`flush(timeout_ms)` |
| `yymw/subscriber.h` | `Subscriber` | 扩展 `QosConfig` 参数重载、`set_history_depth()` |
| `yymw/rpc_client.h` | `RpcClient` | 扩展 `call()` 返回 `RpcResult`（含错误码）的重载 |
| `yymw/rpc_server.h` | `RpcServer` | 不变 |
| `yymw/backend.h` | `IBackendManager` 等后端接口 | **保留但降级为"传输插件接口"**；默认后端即自研实现，zenoh/nng 不再内置 |
| `yymw/middleware.h` | `Middleware`、`MiddlewareFactory` | 扩展 `flush()`、`stats()`、`local_nodes()` |
| `yymw/config_loader.h` | JSON 加载 | 改为内置迷你 JSON 解析器（零依赖），见 §11 |
| `yymw/chunked.h`、`chunk_reassembler.h` | 分块协议 | 协议头保留，实现替换为自研帧格式 |

### 3.2 `yyshm/` 共享内存子库（保留并扩展）

| 头文件 | 类 | 说明 |
|---|---|---|
| `yyshm/protocol.h` | `Protocol`、`ShmCapability` | 扩展协议枚举：`Posix / Memfd / Ashmem / QnxPosix / Win32 / Custom` |
| `yyshm/descriptor.h` | `Descriptor` | 段描述符：protocol、段名、offset、length、slot_id、refcount 句柄 |
| `yyshm/segment.h` | `Segment`、`SegmentPtr` | RAII 段引用，最后一个引用释放时归还/回收 |
| `yyshm/provider.h` | `Provider` | 分配器接口（创建/分配/释放） |
| `yyshm/attacher.h` | `Attacher` | 按 Descriptor attach 到本进程地址空间 |
| `yyshm/registry.h` | `Registry` | 进程级 Provider/Attacher 注册表（不变） |
| `yyshm/pool.h` | `Pool` | **共享内存池**：常驻大段 + slot 复用 + 引用计数，见 §7.3 |
| `yyshm/refcount.h` | `RefCount`（进程间引用计数原语） | 基于 `std::atomic<uint32_t>` 置于共享内存，进程共享 |
| `yyshm/allocator.h` | `Allocator` | 池内 slot 分配策略（首次适配/最佳适配，固定 slot 大小时退化为空闲栈） |
| `yyshm/fd_channel.h` | `FdChannel` | Unix domain socket + SCM_RIGHTS 传 fd（Windows 用句柄复制，见 §10） |
| `yyshm/event_notifier.h` | `EventNotifier` | 跨进程唤醒：Linux futex / eventfd，Android futex，QNX 同步原语，Windows 事件 |
| `yyshm/envelope.h` | `Envelope` | 段内数据头（magic、版本、长度、校验、msg_id） |
| `yyshm/cache_ops.h` | Cache 同步 | 非缓存一致性平台（部分 ARM SoC）的 clean/invalidate 封装 |

### 3.3 新增公开头文件

| 头文件 | 内容 |
|---|---|
| `yymw/qos.h` | `QosConfig`：reliability、history、depth、deadline_ms、priority、lifespan_ms |
| `yymw/acl.h` | `AclConfig`：allow/deny 节点名、CIDR、topic 通配 |
| `yymw/endpoint.h` | `Endpoint` 解析：`tcp/192.168.42.1:7447`、`udp/...`、`mcast/239.255.0.1:7400@if=eth0`、`shm/domain0`、`ipc//tmp/xx.sock` |
| `yymw/stats.h` | `NodeStats` / `TopicStats`：各传输收发计数、丢帧、重组超时、shm 引用异常 |
| `yymw/global_registry.h` | 只读遍历本机全局节点表的 API（`LocalNodeInfo`），见 §9.2 |

---

## 4. 公开 API 设计要点

### 4.1 Middleware

- `initialize(const Config&)` / `initialize(const std::string& json_file)`：与 yymw 一致。
- 初始化顺序（**严格有序**，是避免大量竞态的关键）：
  1. 加载配置、确定 uuid / host_id；
  2. 打开/创建全局注册表段，登记本节点（§9.2）；
  3. 创建 ShmPool（若启用）；
  4. 启动 TransportManager（监听端口就绪）；
  5. 启动 DiscoveryManager（开始发 beacon）；
  6. 扫描全局注册表，与已在运行的本机节点逐一握手；
  7. 标记 `initialized = true`，此后 create_publisher/subscriber 才可用。
- 新增 `flush(timeout_ms)`：排空所有可靠发送队列（解决"进程退出丢尾帧"，见 §13.2）。
- 新增 `stats()` / `local_nodes()`：诊断与本机节点枚举。
- `shutdown()` 顺序：停止发布 → flush → 注销注册表项 → 停止发现 → 关闭传输 → 释放 shm。**析构不抛异常，所有线程 join 完成才返回**（§13.1）。

### 4.2 Publisher

- `publish(const void*, size)` / `publish(string)`：与 yymw 一致。
- `borrow(size)` → `ShmBuffer`：达到 `shm.threshold` 且池可用时返回池内 slot，否则堆缓冲兜底。
- `publish(ShmBuffer&&)`：零拷贝发布。
- 新增 `flush(timeout_ms)`：本 publisher 的可靠队列排空。
- **发布即多发**：`publish` 内部调用 Router，由 Router 决定本机 SHM 写一次 + 每个远端通道各发一次（§5.4）。
- 线程安全：`publish` 可从多线程并发调用；内部按 publisher 串行化序号分配（`msg_id` 单调递增由 atomic 保证）。

### 4.3 Subscriber

- 回调签名不变（`MessageHandler` / `LegacyHandler`）。
- 支持通配符 topic（`*`、`**`、`#`），见 §5.3。
- 新增可选 `QosConfig`：可靠性期望、history depth、deadline。
- 回调在**回调线程池**执行，同一 subscriber 的回调**保序串行**（每 subscriber 一个逻辑队列），不同 subscriber 之间并行。
- 零拷贝持有：回调内 `Message` 可拷贝带走，底层 shm slot 的引用计数随 Message 生命周期（§7.4）。

### 4.4 RpcClient / RpcServer

- `call(request, timeout_ms)`：同步；`call_async`：异步。
- 新增 `RpcResult { code, payload, error }` 重载：区分"超时 / 无服务 / 对端异常 / 传输错误"，不再用空字符串含糊表达。
- RPC 控制面固定走可靠通道（TCP/IPC），不走 UDP/组播。
- 同一 service 多 server：客户端按"最近最少未完成请求"负载均衡；server 掉线自动摘除。
- 支持大请求/大响应：走 §5.6 的拆组包路径；同机可走 SHM 传描述符。

### 4.5 Message

- 保留 `data/size/is_shm/sender/descriptor/segment/msg_id/valid`。
- 扩展：`topic()`（实际主题名，通配符订阅时尤为重要）、`source_node()`、`transport()`（实际到达通道，诊断用）、`seq()`（发布者序号）。
- 语义：**Message 是值语义的句柄**，拷贝共享底层缓冲；shm 消息底层段/slot 在最后一个引用释放时归还（引用计数见 §7.4）。

---

## 5. 发布订阅核心

### 5.1 主题模型

- 主题为 `/` 分隔的层级字符串（zenoh 风格）：`vehicle/camera/front/yuv`。
- 主题规范：非空、不允许连续 `/`、段内不允许空白；`*`/`**`/`#` 只允许出现在订阅表达式中。
- 发布必须精确主题；订阅可为精确或通配表达式。

### 5.2 TopicRegistry（主题登记与匹配）

职责：

- 本机订阅表：`sub_id → {pattern, qos, callback, owner_node}`。
- 远端订阅表（按发布者视角）：`node_id → {patterns[], qos, caps, transports[]}`，由发现与 SUB 通告维护。
- 本机发布表：`topic → Publisher`。
- 匹配算法：订阅表达式预编译为段序列，匹配时逐段比较；`**`/`#` 用回溯或动态规划匹配任意深度。主题数量级为百~千，逐订阅线性匹配足够；如达到万级，引入"首段哈希分桶"作为索引优化（预留，不首版实现）。

通配符语义（与 zenoh 对齐）：

| 表达式 | 含义 | 示例 |
|---|---|---|
| `*` | 恰好匹配一层 | `a/*/c` 匹配 `a/b/c`，不匹配 `a/b/x/c` |
| `**` | 匹配任意多层（含零层） | `a/**` 匹配 `a`、`a/b`、`a/b/c` |
| `#` | `**` 的别名（MQTT/ROS 习惯） | `a/#` 等价 `a/**` |
| `a/**/b` | 中段多级匹配 | 匹配 `a/b`、`a/x/b`、`a/x/y/b` |

**实现要点**：`*` 不匹配空段；`**` 可以匹配零层（`a/**/b` 必须能匹配 `a/b`，这是最常见的实现错误之一）。

### 5.3 订阅传播

- 订阅关系是**订阅者驱动**：订阅方通过控制通道向各节点发送 `SUB{patterns, qos, caps}`；节点发现新节点后立即重放全部本地订阅（解决"订阅先于建连"竞态，见 §13.3）。
- 发布方收到 SUB 后登记到远端订阅表；`UNSUB` 撤销。
- 本机节点之间通过全局注册表直接交换订阅信息（§9.2），无需经过网络协议。
- 迟加入节点：发现 → 握手 → 交换订阅 → 数据面建连，全过程对应用透明。

### 5.4 Router：按订阅者选路与多发

`Publisher::publish` → `Router::route(msg)` 流程：

1. 用 topic 在本机订阅表 + 远端订阅表中找出**全部匹配订阅者**。
2. 按订阅者逐个做投递决策（`DeliveryPlan`）：

| 订阅者位置 | 订阅者能力/配置 | 投递策略 |
|---|---|---|
| 同进程 | — | 直接入回调队列（仍统一走队列，保证保序与线程约束） |
| 同机（host_id 相同）且声明 SHM 能力且消息 ≥ threshold | 共享内存域可达 | 写 ShmRing 一次，**所有同机读者共享同一 slot**（引用计数 = 读者数） |
| 同机但不支持 SHM / 消息小于 threshold | — | IPC（Unix domain socket，`net.ipc_mode` 默认开启，`"tcp"` 可切回回环 TCP），可靠 |
| 远端，QoS = Reliable | tcp/ws 可用 | TCP（默认）或 WebSocket，按 priority 入可靠队列 |
| 远端，QoS = BestEffort | udp 可用 | UDP 单播；若多个远端订阅者同属一个组播组 → **组播只发一次** |
| 远端，QoS = BestEffort 且 topic 配置 broadcast | — | UDP 广播 |
| 任何通道都不可用 | — | 按 QoS：Reliable 缓存等重连；BestEffort 丢弃并计数 |

3. **多发语义**：同一条消息，本机 SHM 写一次 + 每个远端单播连接各发一次 + 每个组播组发一次。发布者无需感知。
4. **SHM 独占原则**：同机订阅者已走 SHM 的，不再对其重复发网络副本（避免双投递）；`fallback_copy = true` 时才对"无 SHM 能力"的订阅者补发字节副本。
5. 去重：接收端按 `(source_node, msg_id)` 在去重窗口内去重（窗口默认 1024，环形位图实现）。

### 5.5 QoS 模型

| 策略 | 取值 | 语义 |
|---|---|---|
| Reliability | Reliable / BestEffort | Reliable=TCP/WS/IPC 有序通道 + 重传由 TCP 保证；BestEffort=UDP/组播/广播，允许丢 |
| History | KeepLast / KeepAll | 队列满时行为：KeepLast 丢最旧；KeepAll 阻塞发布或返回失败（可配 `block_on_full`） |
| Depth | N（默认 64） | 每订阅者发送队列深度 |
| Deadline | ms | 帧入队超过 deadline 未发出则丢弃并计数 |
| Lifespan | ms | 帧存活期，过期不再投递 |
| Priority | 0–9 | 发送调度优先级，严格优先级 + 同级 FIFO（防止低优先级饿死可后加老化机制） |

- QoS 可在三处配置：全局默认 → topic 级（JSON 配置）→ 单次发布覆盖（`QosOverride`）。后者覆盖前者。
- **订阅者也可声明 QoS 期望**：发布者在选路时取"发布 QoS 与订阅 QoS 的交集"（如订阅者声明 BestEffort，即使发布者默认 Reliable，也可对该订阅者走 UDP）。
- 队列实现：每 Peer 一个发送队列 + 一个写线程；优先级用 10 级子队列；丢帧策略只影响 BestEffort，Reliable 队列满时阻塞/失败二选一。

### 5.6 Chunker / Reassembler（大帧拆组包）

- 触发条件：帧长 > `chunked.threshold`（UDP 路径默认 1400 有效载荷；TCP 路径默认可关，避免无谓开销）。
- 分块头（48B）：`magic、version、frame_id(u64)、chunk_index(u16)、chunk_count(u16)、payload_len(u32)、total_len(u64)、crc32`。
- **单块 UDP 数据报 ≤ MTU - 头部（默认 1400B）**，避免 IP 分片（IP 分片在丢包时整帧报废，是组播大帧丢包的主要根因）。
- 重组：按 `(source_node, frame_id)` 聚合，位图记录已到块；收齐 → 校验 → 一次性回调。
- **必须有的防御**：重组超时（默认 3s）淘汰半帧；每订阅者重组内存上限（防对端异常撑爆内存）；`chunk_count` 上限校验（防恶意/损坏头部分配巨大数组）。
- Reliable 通道（TCP）允许选择不分块：流式写大帧 + 长度前缀即可；UDP/组播路径必须分块。

---

## 6. 传输层

### 6.1 接口

`ITransport`（每类传输一个实现，实例由 TransportManager 管理）：

| 方法 | 语义 |
|---|---|
| `listen(endpoint)` / `connect(endpoint)` | 传统 server/client 模型 |
| `send(peer, frame, qos)` | 发送一帧（帧 = 类型头 + 载荷） |
| `on_frame` 回调 | 收到完整帧（传输层内部完成拼包/组帧） |
| `close(peer)` / `shutdown()` | 生命周期 |
| `kind()` | tcp / udp / mcast / bcast / ws / ipc |
| `is_reliable()` | 供 Router 选路 |

辅助组件：`FrameCodec`（长度前缀 + 类型 + 校验的线格式）、`ReconnectSupervisor`（指数退避重连，上限 5s，带抖动防雪崩）、`Keepalive`（应用层心跳 + 读超时判活）。

### 6.2 各传输要点

- **TcpTransport**：长度前缀帧；非阻塞 socket + poll/epoll；写侧"先写内存队列、内核可写时再 flush"；`TCP_NODELAY` 默认开；accept 后立即进入帧读状态。静态连接目标（`connect_endpoint` / 定向订阅）为**持久重连目标**：断线（FIN/RST 经 `drop_peer`）自动带退避重拨（200ms→2s 封顶，不设上限直至 shutdown），重连后握手自动重放订阅与 RPC 服务；ACL 拒绝关闭（`close_node`）不重拨；发现层建连的目标不重拨（由重新发现触发）。
- **UdpTransport**：单播；每个 datagram 一帧（或一个分块）；`sendto` 失败仅计数不阻塞；接收缓冲 `SO_RCVBUF` 可调（默认 4MB，组播/高速场景关键）。
- **MulticastTransport**：`IP_ADD_MEMBERSHIP` 加入组；**发送/接收都必须显式绑定网卡**（`IP_MULTICAST_IF` + bind 到接口地址），多网卡机器上否则走默认路由网卡导致"本机通、跨机不通"（§13.4）。
- **BroadcastTransport**：`SO_BROADCAST` + 定向广播地址（如 `192.168.42.255`），比 `255.255.255.255` 在双网卡下更可控。
- **WsTransport**：RFC6455 最小实现（SHA1/base64 握手、二进制帧）；面向本中间件节点互联，不承诺浏览器兼容。**读路径必须先消费本地累积缓冲再 recv**（实测教训，§13.5）。
- **IpcTransport**：Unix domain socket（Linux/Android/QNX），同机可靠数据通道；Windows 用命名管道。`net.ipc_mode="uds"`（默认）时启用：HELLO 通告端点 + `kCapIpc` 能力，同机对端数据帧（DATA/SHM 描述符）优先走 UDS，发送失败回退 TCP；收发缓冲由 `net.ipc_rcvbuf_bytes / ipc_sndbuf_bytes` 配置（默认 4MB，0=系统默认）；支持 `'@'` 前缀抽象命名空间套接字（Android 跨 uid 场景）。

### 6.3 线程模型

- TCP 传输：**单事件循环**（pal_poller 统一抽象：Linux/Android 用 epoll，QNX 用 poll，Windows 用 WSAPoll）——accept、非阻塞收发（写侧两级缓冲：外部线程 pend 区追加 + CAS 排队 → 循环线程无锁写出）、心跳判死、拨号退避重试全部收敛于一个循环线程，线程数 O(1) 不随节点数增长；定时器由小顶堆统一驱动（keepalive/拨号重试/连接超时），空堆兜底 tick ≤200ms；跨线程关闭/拨号请求经 LoopOp 队列交循环线程执行（防回调重入死锁）。
- 发现：1 beacon 线程 + 1 租约扫描（可并入定时器线程）。
- 回调：回调线程池（默认 2 线程），每 subscriber 保序串行。
- **线程对象一律 `detach` + `shared_ptr` 自持有或集中 join**，禁止"线程函数里销毁持有自身的 thread 对象"（§13.1）。

---

## 7. 共享内存子系统

### 7.1 两类段，职责分离

| 段 | 数量 | 内容 | 生命周期 |
|---|---|---|---|
| **全局注册表段**（`ShmGlobalRegistry`） | 全系统唯一 1 片 | 节点表、能力、订阅/发布主题摘要 | 第一个节点创建，最后一个节点退出回收；异常由清理机制兜底（§9.2） |
| **数据段池**（`ShmPool`） | 每发布者 1 片（或按域共享，可配） | slot 数组 + 每 slot 引用计数 | 发布者存活期；读者 attach |

两类段分离是关键：**注册表段小而稳定，数据段大而高频**，合一会让注册表被数据流量拖累，且异常清理粒度太粗。

### 7.2 数据组织：按发布者的环形流（ShmRing）

- 每个发布者一条 ring：`N` 个 slot（默认 64），slot = 定长头部 + payload 区（slot 步长 = `slot_size`，**不是 `sizeof(header)`**，实测教训 §13.6）。
- slot 头：`state(Free/Writing/Ready/Reading)、seq(u64)、payload_len、refcount(atomic)、write_timestamp`。
- 写者：`Alloc` 找 refcount==0 且最旧的 slot → `Writing` → 写 payload → **先设置 refcount = 当前读者数，再 release 语义置 Ready**（顺序反了会被读者看到 refcount=0 的"可立即回收"状态）。
- 读者：各自游标 `next_seq`，从 `latest_seq + 1` 起步（**不回放历史**，避免新读者被旧数据洪泛）；读到 Ready slot → 本地按订阅 pattern 过滤 → 命中才构造 Message 并持引用。
- **ring 是按发布者的字节流，不是按主题**：读者必须消费每个 slot 推进游标，主题过滤在读者本地做（否则多订阅实例各自消费同一 ring 会跨主题串扰 + 引用计数失衡，实测教训 §13.6）。
- 唤醒：写者置 Ready 后 `futex_wake`（EventNotifier 封装）；读者无数据时 futex 等待，超时兜底轮询（防 futex 在个别内核/平台上的边角问题）。

### 7.3 ShmPool（共享内存池）

- 常驻大段，启动时创建并 `ftruncate` 到配置大小；fd 通过 FdChannel 只传一次，读者 attach 后复用。
- 分配：固定 slot 大小时用空闲栈（O(1)，无碎片）；可变 slot 时用首次适配 + 空闲链表（首版建议固定 slot，简单可靠）。
- 池满行为：`pool_wait_ms` 内等待空 slot；超时按 QoS 丢帧或回退堆拷贝发布（`fallback_copy`）。
- 分级池（可选）：按大小区间分多个池（如 64KB / 1MB / 8MB），减少大 slot 浪费。
- `retire_grace_ms`：slot 归还后不立即复用，给尚未 attach 的读者留窗口。

### 7.4 引用计数（RefCount）

- 计数放在**共享内存内的 atomic** 上，进程间共享；读者 attach 时 +1，Message 最后引用释放时 -1。
- **写者不得复用 refcount > 0 的 slot**。
- 读者异常死亡导致计数泄漏的兜底：
  1. 每个读者在全局注册表登记心跳；
  2. 写者发现 slot 卡死超时（`slot_stuck_ms`，默认 5s）→ 检查持有者 pid 是否存活（`pal_process::is_alive`）；
  3. 持有者已死 → 强制回收该 slot 并计数（`shm_forced_reclaims` 指标）；
  4. 持有者活着但读慢 → 按 QoS 丢帧或阻塞，**不强制回收**。
- 纯 RAII 无法覆盖进程崩溃，所以"心跳 + pid 存活探测 + 超时强收"是必备三件套，不是可选项。

### 7.5 FdChannel（传 fd）

- Unix domain socket + `SCM_RIGHTS` 传段 fd；`Descriptor` 走普通消息通道先行到达，fd 按需请求/推送。
- peer 校验：`SO_PEERCRED` 校验 uid；跨 uid 场景（root 服务 ↔ apk）需 `allow_any_peer_uid = true` 显式放开。
- Android：无 `shm_open`，用 ashmem 或 `/data/local/tmp`（应用私有目录更佳）下普通文件 + mmap 实现等价语义；memfd 在 API ≥ 26 可用。
- Windows：无 fd 概念，用命名文件映射 + `DuplicateHandle` 跨进程复制句柄，Descriptor 中携带映射名与目标 pid。

---

## 8. RPC 设计

- 线协议：`REQ{call_id, service, payload}` / `REP{call_id, code, payload}`，复用数据面帧格式（type 字段区分）。
- `RpcDispatcher`：`call_id → {pending promise/callback, deadline}` 表；定时器扫描超时。
- 路由：请求按 service 名在节点表查提供者（本机注册表 + 远端 SUB 式通告 `SVC_ADVERTISE`）；**应答必须按"建立请求时的连接 + 对端 node_id"原路返回**，不能只用本地 uuid 查 peer（实测教训 §13.7）。
- 并发：支持多 call 同时在飞；server 端 handler 在线程池执行，避免一个慢 handler 阻塞所有请求。
- 错误码：`OK / TIMEOUT / NO_SERVICE / PEER_ERROR / TRANSPORT_ERROR / CANCELLED`。
- 大载荷：走 §5.6 拆组包；同机可走 SHM 描述符。
- 取消：客户端 shutdown 时对在飞请求发 `CANCEL{call_id}`，server 尽力取消，客户端立即以 CANCELLED 返回。

---

## 9. 自动发现与自动组网

### 9.1 三条互补的发现通道

| 通道 | 范围 | 用途 | 延迟 |
|---|---|---|---|
| **全局注册表**（§9.2） | 同机 | 启动即得全量本机节点表，直接握手 | ≈0 |
| **UDP 组播 beacon** | 同子网 | 跨机发现，周期通告 + 租约淘汰 | ≈1 个 beacon 周期 |
| **静态 peer / 单播 beacon 直发** | 任意可达 | 组播不可用的链路（如部分 USB RNDIS 驱动、跨子网）、固定拓扑 | ≈1 个周期 |

- beacon 载荷：`node_id、host_id、数据面端点列表、能力位（SHM/WS/组播）、metadata、订阅摘要版本号`。
- 租约：`lease_ms ≥ 3 × beacon_ms`；FIN/RST 立即判死（disconnect），租约超时判静默掉线（lease_timeout）。
- 多网卡：beacon 在每块配置的网卡上各发一份；接收按 `(node_id, iface)` 记录多端点，选路优先同子网。
- 双向确认：发现是"各自独立收 beacon"，**先发现对方的一方不得因此停止发 beacon**（短生命周期进程的发现竞态，实测教训 §13.4）。
- 重连加速：节点表持久缓存最近已知端点（内存即可），进程重启后先按缓存直连，再正常走发现。

### 9.2 ShmGlobalRegistry（全系统唯一注册表段）

**布局**（固定头部 + 定长节点槽数组 + 主题摘要区）：

| 区域 | 内容 |
|---|---|
| 头部 | magic、版本、段大小、节点槽数、心跳扫描周期、创建者 pid、段代次（generation，防旧段残留误判） |
| 节点槽 ×N（默认 256） | `node_id(16B uuid)、pid、host_id、state(Init/Alive/Leaving/Dead)、last_heartbeat(ms)、能力位、数据面端点摘要、发布主题数、订阅主题数、主题区偏移/长度` |
| 主题摘要区 | 每节点的发布/订阅主题字符串（含通配符），TLV 编码 |

**运行规则**：

1. **创建/打开**：第一个进程 `O_CREAT|O_EXCL` 创建并初始化头部；其余进程打开并校验 magic/版本/代次。版本不符（v1 段残留 / 布局升级）→ 拆除旧段重建（旧进程持旧映射继续运行并退化到网络发现，不混读）；代次不匹配（上次异常残留）→ 由持锁者重建。
2. **登记**：节点启动 → 占一个槽（CAS state: Free→Init）→ 填信息 → Alive → 起心跳线程（默认 1s 写 `last_heartbeat`）。
3. **遍历**：任何节点启动后直接扫表即得全部存活节点及其主题，**无需任何网络往返即可完成本机握手**；随后两两建数据面（SHM/IPC）。
4. **主题变更**：发布/订阅创建与销毁时更新槽内主题集合并 bump `topics_version`（v2 槽：`pub_blob/sub_blob`，'\0' 分隔的具体 topic / 订阅 pattern；Alive→Init→写→Alive 状态瞬断协议，读者无撕裂读）。
5. **零配置同机自动建连（DESIGN_OPT §3.0）**：启用 `registry.auto_connect`（默认开）时，各节点周期扫描注册表存活节点的主题集合，与本机 pub/sub 兴趣匹配（订阅 pattern × 对端 pub topic、本机 pub topic × 对端 sub pattern）且未连接 → 自动直连 `127.0.0.1:ctrl_port`（uuid 字典序小者优先发起，防互拨）；未配置任何监听端点时自动监听临时端口。**任何节点重启，新槽出现即自动重建连接，无需拓扑配置**——这是与静态 connect_endpoint 重拨完全不同的恢复路径。
6. **正常退出**：置 Leaving → 注销主题 → 清槽（Free）→ 递减头部节点计数；最后一个节点负责 `shm_unlink`。
7. **异常终止清理（必须）**：
   - 每节点周期扫描全表：`now - last_heartbeat > dead_ms`（默认 3×心跳周期）且 `pid` 不存活 → 标记 Dead → 回收槽位、通知本机订阅者该节点掉线；
   - 清理者选举：最小 node_id 的存活节点担任，避免多节点同时清理竞争；
   - pid 复用防护：槽内额外存进程启动时间（Linux `/proc/pid/stat` 的 starttime），心跳超时 + starttime 不符才判定死亡，避免 pid 被新进程复用后误杀。
8. **容量与溢出**：槽满 → 新节点退化到纯网络发现，注册表只作加速层，**不是正确性依赖**。

### 9.3 跨系统节点信息同步

- 网络握手（HELLO）交换与注册表槽等价的信息：uuid、host_id、能力、主题表、metadata。
- 之后增量同步：主题变更用 `SUB/UNSUB/PUB_ADVERTISE` 帧，避免全量重发。
- host_id 决定 scope：相同 → local（SHM/IPC 面），不同 → remote（网络面）。host_id 来源优先级：配置 → 环境变量 → boot_id → machine-id。

---

## 10. 跨平台适配层（PAL）

| 模块 | Linux | Android | QNX | Windows |
|---|---|---|---|---|
| pal_socket | BSD socket + 非阻塞收发原语 | 同左 | 同左 | Winsock2 + 非阻塞收发原语（UDP/IPC 未实现） |
| pal_poller | epoll + eventfd 唤醒 | 同左 | poll + 自环 UDP 唤醒 | WSAPoll + 自环 UDP 唤醒 |
| pal_shm | shm_open/memfd | ashmem 或文件+mmap（无 shm_open） | shm_open/typed_mem | 命名文件映射 |
| pal_event | futex/eventfd | futex | 条件变量+原子/脉冲 | 事件 + WaitOnAddress |
| pal_fd_pass | SCM_RIGHTS | SCM_RIGHTS（ashmem fd 可传） | SCM_RIGHTS | DuplicateHandle |
| pal_netif | getifaddrs | getifaddrs | getifaddrs | GetAdaptersAddresses |
| pal_process | kill(pid,0)+starttime | 同左 | 同左 | OpenProcess + 退出码 |
| pal_time | clock_gettime MONOTONIC | 同左 | 同左 | QueryPerformanceCounter |

规则：

- **所有时间用单调时钟**，禁止用墙钟做超时/租约（系统校时会导致租约误判）。
- 核心层只用 PAL 类型；平台差异集中在 `pal/` 目录，单个平台新增实现不影响其他平台编译。
- 字节序：线协议统一小端（或网络序，定一处即可），PAL 提供转换宏；shm 仅限同机，无需转换。
- 结构体线格式一律**显式序列化**，禁止直接 `memcpy` 结构体上线（对齐/位宽差异）。

---

## 11. 全局 JSON 配置

### 11.1 加载与解析

- 内置迷你 JSON 解析器（对象/数组/字符串/数字/布尔/null，支持注释扩展 JSON5 子集），零第三方依赖。
- 加载顺序：内置默认 ← 全局配置文件（如 `/etc/yymw/config.json` 或 `YYMW_CONFIG` 环境变量）← 应用传入 `Config` 字段（非默认值才覆盖）。
- 严格校验：未知字段警告（防拼写错误静默失效）、非法值报错并指出路径。
- 热更新（可选首版后）：监听文件变更，仅允许动态项（ACL、beacon 周期、QoS 默认）生效；结构性配置（端口、段大小）变更要求重启。

### 11.2 配置结构示例

```jsonc
{
  "node": {
    "name": "camera-front",
    "uuid": "",                  // 空=自动生成
    "host_id": "",               // 空=boot_id
    "metadata": "{\"fmt\":\"yuv420\"}"
  },
  "net": {
    "interfaces": ["192.168.42.1"],   // 双网卡必须显式指定；空=全部
    "tcp_listen": "0.0.0.0:7447",
    "enable_udp": true,
    "enable_ws": false,
    "connect_retry_ms": 30000,
    "keepalive_ms": 1000,
    "peer_timeout_ms": 5000,
    "rcvbuf_bytes": 4194304,
    "ipc_mode": "uds",               // 同机数据通道："uds"（默认）| "tcp"/"off" 关闭 UDS 走 TCP 回环
    "ipc_path": "",                  // UDS 绑定路径；空=自动（YYMW_IPC_DIR → Android 抽象套接字 → /tmp）；"@" 前缀=抽象套接字
    "ipc_rcvbuf_bytes": 4194304,     // UDS 接收缓冲 SO_RCVBUF；0=系统默认
    "ipc_sndbuf_bytes": 4194304      // UDS 发送缓冲 SO_SNDBUF；0=系统默认
  },
  "discovery": {
    "enabled": true,
    "mcast_group": "239.255.42.1",
    "mcast_port": 7400,
    "beacon_ms": 1000,
    "lease_ms": 3000,
    "unicast_peers": ["192.168.42.129:7400"],  // 静态 peer / 组播不可用链路
    "broadcast": false
  },
  "registry": {
    "enabled": true,
    "segment_name": "yymw_registry",
    "max_nodes": 256,
    "heartbeat_ms": 1000,
    "dead_ms": 3000
  },
  "shm": {
    "mode": "auto",              // disabled / native / external / auto
    "threshold": 4096,
    "alloc_mode": "pooled",      // oneshot / pooled
    "pool_slot_size": 8388608,
    "pool_slot_count": 64,
    "pool_wait_ms": 1000,
    "pool_retire_grace_ms": 200,
    "slot_stuck_ms": 5000,
    "retire_grace_ms": 3000,
    "fallback_copy": true,
    "allow_any_peer_uid": false
  },
  "chunked": {
    "enabled": true,
    "threshold": 2048,
    "chunk_size": 1400,
    "reassemble_timeout_ms": 3000,
    "max_reassembly_bytes": 134217728
  },
  "qos": {
    "default": { "reliability": "reliable", "history": "keep_last", "depth": 64, "priority": 5 },
    "topics": [
      { "pattern": "vehicle/camera/**", "reliability": "best_effort", "transport": "mcast",
        "mcast_group": "239.255.42.10:7410", "depth": 8 },
      { "pattern": "vehicle/control/#", "reliability": "reliable", "transport": "tcp", "priority": 9 }
    ]
  },
  "acl": {
    "allow_nodes": ["camera-*", "display-*"],
    "deny_nodes": [],
    "allow_cidrs": ["192.168.42.0/24"],
    "deny_cidrs": [],
    "deny_topics": ["secret/**"],
    "allow_topics": []
  },
  "rpc": { "default_timeout_ms": 10000, "max_inflight": 128 }
}
```

---

## 12. ACL：白名单 / 黑名单

- 三个维度：**节点名**（通配符）、**IP/CIDR**、**topic**（通配符），各有 allow/deny。
- 判定顺序：**deny 优先于 allow**；allow 列表非空时默认拒绝不在名单内者，为空则默认放行。
- 生效点：
  1. 发现层：被 deny 的节点收到 beacon 直接忽略（不登记、不握手）；
  2. 连接层：accept 后按来源 IP 校验，拒绝即关闭；
  3. 订阅层：SUB 的 pattern 命中 deny_topics → 拒绝登记并回错误；
  4. 发布层：本机发布前校验 topic 允许发布；
  5. RPC：service 名按 topic 规则校验。
- 同机 SHM 路径同样过 ACL（节点名 + topic 维），不能因为"同机可信"而绕过。

---

## 13. 常见的坑与对策（设计约束清单）

本章是设计的强制约束来源，每条都对应实测或 zenoh/nng 集成中真实踩过的坑。

### 13.1 线程与生命周期

| 坑 | 现象 | 对策 |
|---|---|---|
| reader 线程退出时销毁自身持有的 `std::thread`（joinable） | `std::terminate` 随机崩溃 | 线程函数持 `shared_ptr` 自持有 + detach，stop 时等待 peers 表清空；或集中 join |
| 在传输线程回调里调用 `shutdown/disable_discovery` | 自 join 死锁 | 回调统一切换到回调线程池；shutdown 只 join 传输线程 |
| 析构顺序导致回调访问已销毁对象 | 偶发 use-after-free | shutdown 严格有序：停数据面 → 停回调池 → 停发现 → 释放资源；回调持弱引用 |
| 进程退出时可靠发送队列未排空 | 尾部丢帧（nng PUSH drain 同款） | 提供显式 `flush(timeout_ms)`；`shutdown()` 默认先 flush |

### 13.2 可靠性与背压

| 坑 | 现象 | 对策 |
|---|---|---|
| 无界发送队列 | 慢订阅者拖垮发布者内存 | 每 Peer 有界队列 + depth；满时按 QoS 阻塞/丢帧，并计数 |
| 所有订阅者共享一个队列 | 一个慢连接拖死全部 | 每 Peer 独立队列与写线程 |
| 可靠 = 不丢的错觉 | 断连期间数据悄悄丢 | 明确语义为"连接内可靠 + 去重"；断连期间按 QoS 缓存或丢弃并计数，指标可查 |
| 大消息突发占满队列 | 高吞吐下尾帧丢失 | flush + 队列水位指标 + 按 topic 配 depth |

### 13.3 订阅与发现竞态

| 坑 | 现象 | 对策 |
|---|---|---|
| 只向已存在连接广播 SUB | 订阅先于建连时永远收不到 | subscribe 时向所有已发现节点主动建连；建连完成后重放全部订阅 |
| 发布早于 SUB 到达 | 测试偶发丢前几条 | 属正常语义（不缓存历史）；测试/应用等待订阅确认；提供 `on_subscription_matched` 事件 |
| 短命节点先发现对方即退出停发 beacon | 对方永远发现不了 | beacon 周期发送直到进程退出；发现逻辑不做"已发现就停发"优化 |
| 并发 on_node_up 双连 | 重复连接、状态错乱 | 按 uuid 做 per-node 连接去重（连接中状态 + CAS） |

### 13.4 多网卡与组播

| 坑 | 现象 | 对策 |
|---|---|---|
| 组播走默认路由网卡 | 本机通、跨机不通 | 收发都显式绑 `IP_MULTICAST_IF` 与接口地址；配置 `net.interfaces` |
| RNDIS 等链路组播不可靠 | 发现时通时不通 | 单播 beacon 直发列表兜底（`unicast_peers`） |
| 广播用 255.255.255.255 | 双网卡下方向随机 | 用定向广播地址 |
| UDP 接收缓冲太小 | 高速组播丢包 | `SO_RCVBUF` 默认 4MB 并暴露配置；指标统计丢包 |

### 13.5 帧解析与 WebSocket

| 坑 | 现象 | 对策 |
|---|---|---|
| 半包时丢弃累积缓冲 | 下一帧错位解析，确定性丢消息且无报错 | 累积缓冲由连接对象持有，跨调用存活 |
| 每次 read 先 recv 不查本地缓冲 | 每帧多次 poll 超时，吞吐崩 + keepalive 误杀 | **先消费本地缓冲，不足才 recv** |
| 读超时即判连接死 | 空闲连接被误杀 | 区分"读超时"与"心跳超时"；心跳独立计时，连接建立即初始化 `last_recv`（为 0 会被首个超时误杀） |
| 无长度上限 | 畸形长度头撑爆内存 | 帧长上限校验后再分配 |

### 13.6 共享内存

| 坑 | 现象 | 对策 |
|---|---|---|
| slot 索引用 `sizeof(header)` 而非实际步长 | 槽头写进上一槽 payload，前几条正常、之后全乱 | 统一 `slot_at(i) = base + i * slot_size`；slot_size 含 payload 区 |
| ring 按主题拆分假设 | 多订阅实例跨主题串扰、引用计数泄漏 | ring 是按发布者的流；读者消费每槽、本地过滤；refcount=读者实例数 |
| 先置 Ready 再设 refcount | 读者看到可立即回收的 slot | 先设 refcount，release 语义置 Ready；读者 acquire 语义读 |
| 读者崩溃计数泄漏 | 池最终卡死 | 心跳 + pid 存活探测 + 超时强收（§7.4） |
| 新读者从 0 开始读 | 旧数据洪泛 | 从 `latest_seq + 1` 起步 |
| 释放顺序错（先 unmap 再减计数） | 计数丢失 | 计数操作全部在映射内完成后再 unmap |

### 13.7 RPC

| 坑 | 现象 | 对策 |
|---|---|---|
| 应答复用错误 uuid 查 peer | 应答发不出去 | 应答按请求到达时的连接 + 对端 node_id 原路返回 |
| 同步调用在回调线程执行 | 死锁 | 文档禁止 + 运行时检测回调线程内同步 call 直接报错 |
| 超时无清理 | pending 表泄漏 | 定时器扫描 + 上限 |

### 13.8 继承自 zenoh / nng 集成的教训

- **zenoh-pico `Z_BATCH_UNICAST_SIZE=2048` 静默丢包**：自研协议必须"超 MTU 自动分块 + 明确错误/计数"，禁止任何静默丢帧路径；所有丢弃都有指标。
- **pico `z_open` 失败后进程内状态污染**：自研连接失败必须可干净重试，连接对象无全局残留状态。
- **nng 无自动分片、PUSH drain 丢尾帧**：见 §5.6、§13.2。
- **nng 无自动发现**：本设计发现层是一等公民（§9）。
- **端口 0 随机绑定支持**：监听端口允许 0，实际端口通过 `stats()`/注册表通告（pico 不支持端口 0 的坑不再存在）。

---

## 14. 类清单总表

### 14.1 公开类（`libyymw/include/yymw`、`libyymw/include/yyshm`）

| 类 | 头文件 | 职责 |
|---|---|---|
| `Middleware` / `MiddlewareFactory` | middleware.h | 节点生命周期、组件工厂、实例管理 |
| `Publisher` / `Subscriber` | publisher.h / subscriber.h | 发布订阅入口 |
| `RpcClient` / `RpcServer` / `RpcResult` | rpc_client.h / rpc_server.h | RPC |
| `Message` | message.h | 统一消息视图（拷贝/SHM 零拷贝） |
| `ShmBuffer` | shm_buffer.h | 可写缓冲借出/归还 |
| `Config` / `ShmConfig` / `DiscoveryConfig` / `ChunkedConfig` / `QosConfig` / `AclConfig` / `NetConfig` / `RegistryConfig` | config.h / qos.h / acl.h | 配置 |
| `Endpoint` | endpoint.h | 端点解析 |
| `NodeStats` / `TopicStats` | stats.h | 指标 |
| `IBackendManager` 等 | backend.h | 传输插件接口（扩展点） |
| `PeerInfo` / `LocalNodeInfo` | backend.h / global_registry.h | 节点信息 |
| `yyshm::Provider` / `Attacher` / `Registry` / `Segment` / `Descriptor` / `Pool` / `RefCount` / `Allocator` / `FdChannel` / `EventNotifier` / `Envelope` | yyshm/*.h | 共享内存子库 |

### 14.2 内部类（`libyymw/src/`）

| 类 | 职责 |
|---|---|
| `NodeContext` | uuid、host_id、配置、全局状态、生命周期编排 |
| `TopicRegistry` | 订阅/发布表、通配符匹配（`TopicMatcher`） |
| `Router` / `DeliveryPlan` | 选路、多发、去重（`DedupWindow`） |
| `QosScheduler` / `PeerSendQueue` | 优先级队列、deadline、丢帧策略 |
| `Chunker` / `Reassembler` | 拆包 / 组包与超时淘汰 |
| `RpcDispatcher` | call_id 路由、超时、负载均衡 |
| `DiscoveryManager` / `NodeTable` / `Beacon` | 发现编排、租约、beacon 编解码 |
| `ShmGlobalRegistry` / `RegistryCleaner` | 全局注册表读写、心跳、异常清理 |
| `ShmRing` / `RingReader` / `RingWriter` | 数据环读写、slot 状态机 |
| `TransportManager` | 传输实例与 Peer 管理、重连（`ReconnectSupervisor`）、keepalive |
| `TcpTransport` / `UdpTransport` / `MulticastTransport` / `BroadcastTransport` / `WsTransport` / `IpcTransport` | `ITransport` 实现 |
| `FrameCodec` | 线格式编解码 |
| `AclEngine` | 白/黑名单判定 |
| `ConfigLoader` / `MiniJson` | JSON 解析与配置合并 |
| `CallbackExecutor` | 回调线程池、每订阅者保序 |
| `pal::*` | §10 各平台适配 |

---

## 15. 测试计划

| 层 | 用例 |
|---|---|
| 单元 | 通配符匹配（含 `a/**/b` 匹配 `a/b`）、Endpoint 解析、JSON 合并与非法值、ACL 判定顺序、去重窗口、分块/重组（含超时、乱序、重复块）、slot 状态机与引用计数、配置覆盖优先级、定时器小顶堆（到期序/同刻 FIFO/回调内重排/清空） |
| 本机 e2e | SHM 精确送达与计数归零、IPC/TCP/UDP/WS/组播/广播、多发（同机 SHM + 远端 TCP 同 topic）、QoS 丢帧与 deadline、RPC 并发/超时/无服务、黑白名单、迟加入、自投递、4MB+ 大帧、kill -9 读者后的强收、kill -9 节点后的注册表清理 |
| 跨机 e2e | 双网卡绑卡发现、静态 peer 兜底、双向吞吐与 RTT、跨机大文件拆组包、断网重连 |
| 压力/故障 | 慢订阅者背压、万帧洪泛、频繁建断连、段写满、注册表槽满退化 |
| 平台 | Linux x64/arm64、Android（NDK）、QNX、Windows 各自 CI |

验收门槛：e2e 连续多轮全绿（ flaky 用例必须修库或修测试，不允许重试掩过）；所有丢帧路径有指标可核对。

---

## 16. 里程碑

1. **M1 核心骨架**：PAL(Linux) + FrameCodec + TcpTransport + TopicRegistry + Router（仅 TCP）+ 最小 JSON 配置 + 单测。
2. **M2 数据面完整**：UDP/组播/广播 + QoS + Chunker/Reassembler + ACL。
3. **M3 共享内存**：ShmPool/ShmRing/RefCount + FdChannel + 同机选路多发。
4. **M4 发现与注册表**：beacon/租约/静态 peer + ShmGlobalRegistry + 异常清理。
5. **M5 RPC**：RpcDispatcher + 错误码 + 大载荷。
6. **M6 跨平台**：Android、QNX、Windows PAL；WS 传输。
7. **M7 硬化**：压力/故障测试、指标完善、flush/drain 语义审计、文档定稿。

---

## 17. 实现状态记录

| 日期 | 内容 | 验证 |
|---|---|---|
| 2026-12-10 | **TcpTransport 线程模型改造为单事件循环**（线程数 O(n)→O(1)）：PAL 新增统一 Poller（epoll / poll 双后端，Windows 为 WSAPoll 源码级补齐未编译验证）；sendFrame 改非阻塞 + 两级输出缓冲（pend_buf/out_buf + 高水位判死）；connect 改非阻塞 + EPOLLOUT 完成检测；keepalive/拨号退避/判死合并为事件循环 + 定时器小顶堆（`timer_heap.h`）；跨线程关闭/重拨请求经 LoopOp 队列串行化。改造中修复两处缺陷：accept 出的 socket 不继承 `O_NONBLOCK`（POSIX accept(2)），事件循环内须显置非阻塞；`decodeFrame` 的 `consumed` 为覆盖语义（本帧大小），连续消费须逐帧 `erase`（§13.3）。新增 `test_timer_heap`。 | PC (Linux x64) ctest 28/28 全绿；Android 板端（NDK r27d / arm64-v8a / android-28）单测 28/28；跨机四场景全 PASS：comm_demo（双向 pub/sub + RPC，rpc_fail=0）、big_frame_demo（4MB×5 帧逐字节一致）、fanout_demo（板内 SHM 3/3 + 跨机 TCP 3/3）、reconnect_demo（kill -9 后自动重拨重建、数据恢复）。 |



