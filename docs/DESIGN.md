# yymw 跨平台通信中间件 — 设计与实现文档

版本：v2.0（与当前代码同步）
定位：自研 core 后端的跨进程/跨系统发布订阅 + RPC 中间件，支持 Linux / Android / QNX / Windows；公开头文件稳定，零第三方运行时依赖（仅 OS socket / shm / 线程原语）。

---

## 1. 设计目标与非目标

### 1.1 目标

| 编号 | 目标 | 状态 | 对应设计章节 |
|---|---|---|---|
| G1 | 公开 API 稳定，`Middleware / Publisher / Subscriber / RpcClient / RpcServer / Message / ShmBuffer / Config` 对外接口不变 | ✅ 已达成 | §3、§4 |
| G2 | 跨平台：Linux、Android、QNX、Windows（同一套核心代码 + 平台适配层） | ✅ 代码全平台编译通过 | §10 |
| G3 | 自研传输层：TCP、UDP 单播/组播/广播（DatagramTransport 统一实现）、IPC/Unix domain socket | ✅ 已实现（WebSocket 未实现） | §6 |
| G4 | 发布订阅 + RPC 为一等公民 | ✅ 已达成 | §5、§8 |
| G5 | 同系统大数据走共享内存；支持引用计数、支持共享内存池 | ✅ 已达成 | §7 |
| G6 | zenoh 风格通配符订阅（`*`、`**`、`#`） | ✅ 已达成 | §5.2 |
| G7 | 自动发现、自动组网（全局注册表 + UDP beacon 无状态匹配建连） | ✅ 已达成 | §9 |
| G8 | 全局 JSON 配置文件，集中管理所有节点行为 | ✅ 已达成 | §11 |
| G9 | 同一 topic 同时多发：同机订阅者走 SHM，远端订阅者走 TCP/UDP/组播，发布者无感知 | ✅ 已达成 | §5.4 |
| G10 | 按 topic/QoS 选择可靠性：UDP 不可靠、TCP/IPC 可靠、优先级、deadline | ✅ 已达成 | §5.5 |
| G11 | 大帧自动拆包 / 组包，对业务透明 | ✅ 已达成 | §5.6 |
| G12 | 全系统唯一共享内存全局注册表：节点信息、订阅/发布主题登记、快速握手、异常清理 | ✅ 已达成 | §9.2 |
| G13 | 白名单 / 黑名单（节点名、IP、topic 三个维度） | ✅ 已达成 | §12 |
| G14 | 进程内类型化 pub/sub：`std::shared_ptr<const T>` 零拷贝扇出，同系统大数据 SHM 单份共享，按订阅者组合分发 | ✅ 已达成（Phase 1 + Phase 2 核心） | §5.7、`INPROC_TYPED_DESIGN.md` |

### 1.2 非目标（明确不做，避免过度设计）

- 不做跨互联网 NAT 穿透、不做 TLS/加密（预留扩展点）。
- 不承诺 exactly-once；可靠通道提供 **at-least-once + 接收端 msg_id 去重**，效果为"不重不漏"（在连接未重建的前提下）。
- 不做磁盘持久化存储；可靠语义是“连接内可靠”，不是“磁盘持久”。router 进程提供**内存时效性回看缓存**（HistoryStore，见 §18）：进程存活期间可查询，重启/掉电即失，不落盘。
- 不做 DDS 完整的 22 种 QoS；只实现 Reliability / History / Depth / Deadline / Priority / Lifespan 六项（见 §5.5）。

---

## 2. 总体架构

```
┌──────────────────────────── 应用层 ───────────────────────────┐
│  Publisher   Subscriber   RpcClient   RpcServer   Middleware  │  ← 稳定公开 API
└──────────────────────────────┬───────────────────────────────┘
┌──────────────────────────────┴──── Core 后端（平台无关） ──────┐
│  NodeContext（节点本体、uuid、host_id、生命周期）                │
│  TopicRegistry + TopicMatcher（主题/通配符匹配、订阅表、发布表） │
│  Router（按订阅者选路、多发、去重、QoS 调度）                    │
│  RelayService（router 固定 relay：聚合 SUB + SHM 扇出，§18）    │
│  HistoryStore（router 内存环形回看缓存 + 查询，§18）             │
│  Chunker / DatagramReassembler（大帧拆组包）                     │
│  RpcDispatcher（请求路由、超时、并发）                           │
│  DiscoveryManager（beacon v2、租约、无状态匹配建连）             │
│  AclEngine（白/黑名单）                                         │
│  ConfigLoader（JSON 配置、合并校验）                             │
│  ShmGlobalRegistry（全系统唯一注册表段）                         │
│  ShmPlane（同机零拷贝数据面）                                    │
│  CallbackExecutor（回调线程池、每 subscriber 保序）              │
│  TimerHeap（定时器小顶堆：keepalive、拨号退避、超时淘汰）        │
└──────────────┬───────────────────────────────┬────────────────┘
┌──────────────┴─── 传输层 ──────────┐  ┌───────┴──── 共享内存层 ────┐
│ TcpTransport   (单事件循环 + 定时器) │  │ yyshm::PooledProvider     │
│ DatagramTransport (UDP/组播/广播)   │  │ yyshm::Attacher           │
│ IpcTransport   (AF_UNIX 数据报)     │  │ yyshm::Descriptor/Segment  │
└─────────────────────────────────────┘  └──────────────────────────┘
┌──────────────────────── 平台适配层（PAL） ──────────────────────┐
│ pal_socket / pal_poller(epoll/poll) / pal_shm / pal_time /     │
│ pal_netif / pal_process / pal_fd_pass                           │
└─────────────────────────────────────────────────────────────────┘
```

关键分层约束：

1. **核心层不出现任何 `#include <sys/socket.h>`**，只能通过 PAL 与 `ITransport` 接口。
2. **Router 只面对"逻辑订阅者"**，由 CoreBackend 决定实际通道；同机/异机差异对 Publisher 完全透明。
3. **所有回调统一派发到回调线程池**，传输线程不直接调用业务代码。

---

## 3. 公开头文件清单

### 3.1 `yymw/` 核心 API

| 头文件 | 类/内容 | 说明 |
|---|---|---|
| `export.h` | `YYMW_API` 宏 | 导出符号，跨平台 dll/so |
| `platform.h` | 平台宏 | `YYMW_LINUX / YYMW_ANDROID / YYMW_QNX / YYMW_WINDOWS` |
| `types.h` | `Reliability`、`TransportKind`、`HistoryKind`、`ShmMode` 等 | 枚举与类型定义 |
| `config.h` | `Config`、`ShmConfig`、`DiscoveryConfig`、`ChunkedConfig`、`QosConfig`、`AclConfig`、`NetConfig`、`RegistryConfig`、`InprocConfig` | 集中配置结构 |
| `message.h` | `Message` | 统一消息视图（拷贝/SHM 零拷贝） |
| `shm_buffer.h` | `ShmBuffer`、`shmBufferView()` | 可写缓冲借出/归还；从 SHM `Message` 构造只读零拷贝视图 |
| `publisher.h` | `Publisher` | 发布者入口 |
| `subscriber.h` | `Subscriber` | 订阅者入口 |
| `typed_bus.h` | `LocalBus`、`TypedSubscription<T>`、`SourceMask`、`LocalBusStats` | 进程内类型化消息总线（共享指针扇出、通配符、strand、有界队列、帧池） |
| `typed_publisher.h` | `TypedPublisher<T, Codec>`、`NoCodec<T>`、`TrivialCodec<T>`、`DeliveryMode` | 类型化发布与按订阅者组合分发（LocalShared / RemoteOnly / ShmFanout） |
| `frame_pool.h` | `FramePool<T>`、`PoolCore` | 按类型对象复用池（`acquire/emplace`） |
| `rpc_client.h` | `RpcClient` | RPC 客户端 |
| `rpc_server.h` | `RpcServer` | RPC 服务端 |
| `rpc_result.h` | `RpcResult`、`RpcStatus` | RPC 返回值（带结构化错误码） |
| `backend.h` | `IBackendManager`、`IPublisherBackend`、`ISubscriberBackend`、`IRpcClientBackend`、`IRpcServerBackend`、`PeerInfo`、`ByteInterest` | 后端扩展接口；默认实现为自研 CoreBackend；`byteInterest/createRemoteSubscriber/shareShm` 为带默认实现的可选扩展 |
| `middleware.h` | `Middleware` | 节点生命周期、pub/sub/RPC/类型化 pub/sub 创建入口、发现启停 |
| `config_loader.h` | JSON 加载 | 内置 JSON 解析与合并 |
| `endpoint.h` | `Endpoint` | 端点解析：`tcp/ip:port`、`udp/...`、`mcast/group:port@if=eth0`、`shm/domain`、`ipc//tmp/xx.sock` |
| `qos.h` | `QosConfig` | reliability、history、depth、deadline_ms、priority、lifespan_ms |
| `acl.h` | `AclConfig` | allow/deny 节点名、CIDR、topic 通配 |
| `stats.h` | `NodeStats` / `TopicStats` | 各传输收发计数、丢帧、重组超时、shm 引用异常 |
| `global_registry.h` | `LocalNodeInfo` | 本机全局节点表遍历 API |
| `error_code.h` | `ErrorCode`、`TransportStatus` | 结构化错误码 |
| `network_information.h` | 网卡枚举工具 | 平台无关的网卡信息查询 |
| `chunked.h` / `chunk_reassembler.h` | 分块协议 | UDP 不可靠通道大帧拆组包 |

### 3.2 `yyshm/` 共享内存子库

| 头文件 | 类 | 说明 |
|---|---|---|
| `yyshm/protocol.h` | `Protocol`、`ShmCapability` | 协议枚举：Posix / Memfd / Ashmem / QnxPosix / Win32 / Custom |
| `yyshm/descriptor.h` | `Descriptor` | 段描述符：protocol、段名、offset、length、slot_id |
| `yyshm/segment.h` | `Segment`、`SegmentPtr` | RAII 段引用，最后一个引用释放时归还 |
| `yyshm/provider.h` | `Provider` | 分配器接口（创建/分配/释放） |
| `yyshm/attacher.h` | `Attacher` | 按 Descriptor attach 到本进程地址空间 |
| `yyshm/registry.h` | `Registry` | 进程级 Provider/Attacher 注册表 |
| `yyshm/pool.h` | `Pool` | 共享内存池：常驻大段 + slot 复用 + 引用计数 |
| `yyshm/refcount.h` | `RefCount` | 进程间引用计数原语（基于 `std::atomic` 置于共享内存） |
| `yyshm/allocator.h` | `Allocator` | 池内 slot 分配策略 |
| `yyshm/fd_channel.h` | `FdChannel` | Unix domain socket + SCM_RIGHTS 传 fd |
| `yyshm/event_notifier.h` | `EventNotifier` | 跨进程唤醒（futex / eventfd / 条件变量） |
| `yyshm/envelope.h` | `Envelope` | 段内数据头（magic、版本、长度、校验） |
| `yyshm/cache_ops.h` | Cache 同步 | 非缓存一致性平台的 clean/invalidate 封装 |

---

## 4. 公开 API 设计要点

### 4.1 Middleware

- `initialize(const Config&)` / `initialize(const std::string& json_file)`：与旧接口一致。
- 初始化顺序（**严格有序**，避免大量竞态）：
  1. 加载配置、确定 uuid / host_id；
  2. 打开/创建全局注册表段，登记本节点（§9.2）；
  3. 初始化 ShmPlane（若启用）；
  4. 启动传输层（TCP 监听端口、UDP/IPC 绑定就绪）；
  5. 启动 DiscoveryManager（开始发 beacon）；
  6. 扫描全局注册表，与已在运行的本机节点逐一握手；
  7. 标记 `initialized = true`，此后 create_publisher/subscriber 才可用。
- 新增 `flush(timeout_ms)`：排空所有可靠发送队列。
- 新增 `stats()` / `localNodes()`：诊断与本机节点枚举。
- `shutdown()` 顺序：停发布 → flush → 注销注册表项 → 停止发现 → 关闭传输 → 释放 shm。**析构不抛异常，所有线程 join 完成才返回**。

### 4.2 Publisher

- `publish(const void*, size)` / `publish(string)`：与旧接口一致。
- `borrow(size)` → `ShmBuffer`：达到 `shm.threshold` 且池可用时返回池内 slot，否则堆缓冲兜底。
- `publish(ShmBuffer&&)`：零拷贝发布。
- **发布即多发**：`publish` 内部调用 Router，由 Router 决定本机 SHM 写一次 + 每个远端通道各发一次（§5.4）。
- 线程安全：`publish` 可从多线程并发调用；内部按 publisher 串行化序号分配。

### 4.3 Subscriber

- 回调签名不变（`MessageHandler`）。
- 支持通配符 topic（`*`、`**`、`#`），见 §5.2。
- 回调在**回调线程池**执行，同一 subscriber 的回调**保序串行**（每 subscriber 一个逻辑队列），不同 subscriber 之间并行。
- 零拷贝持有：回调内 `Message` 可拷贝带走，底层 shm slot 的引用计数随 Message 生命周期（§7.4）。

### 4.4 RpcClient / RpcServer

- `call(request, timeout_ms)`：同步；`call_async`：异步。
- 新增 `callResult()` / `callAsyncResult()`：返回 `RpcResult { status, payload, error }`，区分超时/无服务/对端异常/传输错误。
- RPC 控制面固定走可靠通道（TCP/IPC）。
- 同一 service 多 server：`hasService()` 检查服务目录中是否有可用提供者。
- 支持大请求/大响应：走 §5.6 的拆组包路径。

### 4.5 Message

- 保留 `data/size/is_shm/sender/descriptor/segment/msg_id/valid`。
- 扩展：`topic()`（实际主题名，通配符订阅时尤为重要）、`transport()`（实际到达通道，诊断用）。
- 语义：**Message 是值语义的句柄**，拷贝共享底层缓冲；shm 消息底层段/slot 在最后一个引用释放时归还（引用计数见 §7.4）。

### 4.6 进程内类型化 API（INPROC_TYPED_DESIGN）

- `Middleware::localBus()` 返回本 Middleware 的 `LocalBus`（懒创建，受 `Config.inproc.enabled` 控制）。
- `Middleware::createTypedPublisher<T, Codec>(topic, codec)` / `createLocalPublisher<T>(topic)`：返回 `TypedPublisher`；后者不触达后端。
- `Middleware::subscribe<T>(pattern, handler[, sources, codec])`：返回 RAII `TypedSubscription<T>`；支持 `SourceMask::Local/Remote/All`。
- `Middleware::acquire<T>(args...)` / `emplace<T>(topic, args...)`：经 LocalBus 帧池取可写对象或就地发布。
- `TypedPublisher` 回调载荷统一为 `std::shared_ptr<const T>`；SHM 主表示下 `T` 持有 `ShmBuffer` 视图，详见 §5.7 与 `docs/INPROC_TYPED_DESIGN.md`。

---

## 5. 发布订阅核心

### 5.1 主题模型

- 主题为 `/` 分隔的层级字符串（zenoh 风格）：`vehicle/camera/front/yuv`。
- 主题规范：非空、不允许连续 `/`、段内不允许空白；`*`/`**`/`#` 只允许出现在订阅表达式中。
- 发布必须精确主题；订阅可为精确或通配表达式。

### 5.2 TopicRegistry + TopicMatcher（主题登记与匹配）

职责：

- 本机订阅表：`sub_id → {pattern, qos, callback, owner_node}`。
- 远端订阅表（按发布者视角）：`node_id → {patterns[], qos, transports[]}`，由 TCP HELLO/SUB 帧维护。
- 本机发布表：`topic → Publisher`。
- 匹配算法：订阅表达式预编译为段序列，匹配时逐段比较；`**`/`#` 用回溯匹配任意深度。主题数量级为百~千，逐订阅线性匹配足够。

通配符语义（与 zenoh 对齐）：

| 表达式 | 含义 | 示例 |
|---|---|---|
| `*` | 恰好匹配一层 | `a/*/c` 匹配 `a/b/c`，不匹配 `a/b/x/c` |
| `**` | 匹配任意多层（含零层） | `a/**` 匹配 `a`、`a/b`、`a/b/c` |
| `#` | `**` 的别名 | `a/#` 等价 `a/**` |
| `a/**/b` | 中段多级匹配 | 匹配 `a/b`、`a/x/b`、`a/x/y/b` |

**实现要点**：`*` 不匹配空段；`**` 可以匹配零层（`a/**/b` 必须能匹配 `a/b`）。

### 5.3 订阅传播

- 订阅关系是**订阅者驱动**：订阅方通过 TCP 控制通道向已连接节点发送 `SUB{pattern, qos}`；`UNSUB` 撤销。
- 本机节点之间通过全局注册表直接交换订阅信息（§9.2），无需经过网络协议。
- 迟加入节点：发现 → 握手 → 交换订阅 → 数据面建连，全过程对应用透明。

### 5.4 Router：按订阅者选路与多发

`Publisher::publish` → `Router::route(msg)` 流程：

1. 用 topic 在本机订阅表 + 远端订阅表中找出**全部匹配订阅者**。
2. 按订阅者逐个做投递决策：

| 订阅者位置 | 订阅者能力/配置 | 投递策略 |
|---|---|---|
| 同进程 | — | 直接入回调队列（仍统一走队列，保证保序与线程约束） |
| 同机（host_id 相同）且声明 SHM 能力且消息 ≥ threshold | 共享内存域可达 | 写 ShmPlane 一次，**所有同机读者共享同一 slot**（引用计数 = 读者数） |
| 同机但不支持 SHM / 消息小于 threshold | — | IPC（AF_UNIX 数据报）或 TCP 回环 |
| 远端，QoS = Reliable | tcp 可用 | TCP 可靠通道 |
| 远端，QoS = BestEffort | udp 可用 | UDP 单播/组播/广播 |

3. **多发语义**：同一条消息，本机 SHM 写一次 + 每个远端单播连接各发一次 + 每个组播组发一次。发布者无需感知。
4. **SHM 独占原则**：同机订阅者已走 SHM 的，不再对其重复发网络副本。
5. 去重：接收端按 `(source_node, msg_id)` 在去重窗口内去重（环形位图实现）。

### 5.5 QoS 模型

| 策略 | 取值 | 语义 |
|---|---|---|
| Reliability | Reliable / BestEffort | Reliable=TCP/IPC 有序通道；BestEffort=UDP/组播/广播，允许丢 |
| History | KeepLast / KeepAll | 队列满时行为：KeepLast 丢最旧；KeepAll 阻塞发布或返回失败 |
| Depth | N（默认 64） | 每订阅者发送队列深度 |
| Deadline | ms | 帧入队超过 deadline 未发出则丢弃并计数 |
| Lifespan | ms | 帧存活期，过期不再投递 |
| Priority | 0–9 | 发送调度优先级，严格优先级 + 同级 FIFO |

- QoS 可在三处配置：全局默认 → topic 级（JSON 配置）→ 单次发布覆盖。后者覆盖前者。
- 队列实现：每 Peer 一个发送队列（`PeerSendQueue`）+ 一个写线程；优先级用 10 级子队列。

### 5.6 Chunker / DatagramReassembler（大帧拆组包）

- 触发条件：不可靠通道（UDP/组播/广播/IPC）帧长 > `chunked.threshold`。
- 分块头（数据报内嵌头部）：`src_uuid(u16)、frame_id(u32)、chunk_index(u16)、chunk_count(u16)、total_len(u32)`。
- **单块数据报 ≤ MTU - 头部（默认 1400B）**，避免 IP 分片。
- 重组：按 `(source_node, frame_id)` 聚合，位图记录已到块；收齐 → 校验 → 一次性回调。
- **必须有的防御**：重组超时淘汰半帧；每订阅者重组内存上限；`chunk_count` 上限校验。
- Reliable 通道（TCP）不分块：流式写大帧 + 长度前缀即可。

### 5.7 进程内类型化消息总线（inproc）

> 完整设计与取舍见 `docs/INPROC_TYPED_DESIGN.md`（§14 为当前落地记录）。

- **层次位置**：`LocalBus` / `TypedPublisher` 位于 mw 层，独立于传输后端；默认每个 `Middleware` 懒创建一份 `LocalBus`，本地类型 API 不要求网络初始化成功；`inproc.enabled=false` 时返回空句柄/nullptr。
- **本地类型订阅**：载荷为 `std::shared_ptr<const T>`，按 topic + yymw 通配符路由，同一对象引用计数零拷贝扇出给本进程多个线程订阅者；每订阅独立 strand（串行 FIFO）、有界队列（`drop_oldest`/`drop_newest`）、回调异常隔离；所有 API 线程安全、可重入。
- **分发计划**：发布时查询本地类型订阅数与后端 `ByteInterest`（本机 byte / 同机 SHM 对端 / 同机拷贝对端 / 跨 host / router 下游），选择：
  - `ShmFanout`：同系统存在 `kCapShm` 且已声明订阅的对端 + Codec `kShmCapable` + `borrow` 实际返回 SHM 时，payload 只写入一片 SHM；本进程类型订阅者收到指向同一片 SHM 的只读 `shared_ptr<const T>`（`shmBufferView` 零拷贝视图，引用计数挂 `SegmentPtr`）；远端走 SHM 描述符/UDS/TCP 回退；
  - `LocalShared`：不需要 SHM 时默认共享智能指针；存在字节/远端兴趣时经 `Codec::encode` 只编码一次后复用 `Publisher`（保留自动分块）发送；
  - `RemoteOnly`：无本类型订阅者时直接从输入编码一次发送，不构造本地共享对象。
- **Codec 约定**：字节接口 `encode(const T&, std::vector<uint8_t>&)`、可选 `decode(const Message&, T&)`；SHM 能力声明 `static constexpr bool kShmCapable = true` 并提供 `shmSize(const T&)`、`encodeShm(const T&, void*, size_t)`；`TrivialCodec<T>` 仅限 trivially copyable。
- **远端类型订阅**：`SourceMask::Remote/All` 在后端注册 remote-only 代理（跳过本机发布回环），复用 `Subscriber` 分块重组 + `Codec::decode` 后汇入同一订阅 strand，避免本机双投。
- **ACL**：`LocalBus` 路径不接 ACL 引擎，进程内免检；既有字节路径与远端类型订阅代理仍按 `Config.acl` 校验。
- **帧池**：`FramePool<T>`（简化 `shared_ptr<T>` 形态）支持 `acquire/emplace/poolStats`；`Frame<T>`/`FrameBox` 零分配句柄为后续项。
- **测试**：`catch_test/test_inproc_bus.cpp` 覆盖本地类型扇出/通配符/FIFO/溢出/重入/异常/帧池、typed+byte 共存单次编码、跨 TCP 远端类型订阅、同机 SHM Fanout 本地视图共享。

---

## 6. 传输层

### 6.1 ITransport 接口

| 方法 | 语义 |
|---|---|
| `sendToNode(node_id, bytes)` | 向已登记对端发送一帧（帧 = FrameCodec 编解码） |
| `shutdown()` | 关闭传输并释放全部连接资源 |
| `kind()` | TransportKind 枚举值 |
| `isReliable()` | 供 Router 选路 |

### 6.2 各传输实现

#### TcpTransport（可靠通道）

- **单事件循环线程模型**：accept、非阻塞收发、心跳判死、拨号退避重试全部收敛于一个 Poller 循环线程，线程数 O(1) 不随节点数增长。
- PAL poller 统一抽象：Linux/Android 用 epoll、QNX 用 poll；Windows WSAPoll 适配层已就绪。
- 定时器由 `TimerHeap` 小顶堆驱动（keepalive/拨号重试/连接超时）。
- 写侧两级缓冲：外部线程追加 pend 区 → CAS 排队 flush → 循环线程无锁非阻塞写 socket。
- 跨线程关闭/拨号请求经 `LoopOp` 队列交由循环线程执行，规避回调重入死锁。
- `TCP_NODELAY` 默认开；accept 后立即进入帧读状态。
- **静态连接目标持久重连**：断线（FIN/RST 经 `MSG_BYE` 或 TCP FIN 检测）自动带退避重拨（200ms→2s 封顶）。
- **MSG_BYE 优雅退出**：收到对端 `MSG_BYE` 标记 graceful close，reason="bye" 上报，不计异常掉线指标。
- 心跳：TCP keepalive（`SO_KEEPALIVE` + 应用层 `MSG_PING/PONG` 配合 `TimerHeap`）。

#### DatagramTransport（不可靠通道统一实现）

- 模式枚举：`Udp`（单播）/ `Multicast`（组播）/ `Broadcast`（广播），同一套代码基。
- 每个 datagram 一帧（或一个分块），内部走 `DatagramSplitter` 切 ≤MTU，接收端 `DatagramReassembler` 重组。
- 接收缓冲 `SO_RCVBUF` 可调（默认 4MB）。
- **组播收发都必须显式绑定网卡**（`IP_MULTICAST_IF` + bind 到接口地址）。
- 身份取数据报头内嵌 src uuid，无需 HELLO 即可识别。
- 单播需上层显式登记对端地址（`addPeer`）；组播/广播由 `setSendTarget` 设置目标。

#### IpcTransport（同机可靠通道）

- AF_UNIX 数据报（SOCK_DGRAM），同机进程间低开销通道。
- 帧经 `DatagramSplitter` 切 ≤MTU 后发送，接收端 `DatagramReassembler` 重组。
- 对端以 socket 路径寻址，由上层登记（`addPeer`）。
- Android 支持 `@` 前缀抽象命名空间套接字。
- `SO_PEERCRED` 校验 uid，同机安全边界。
- **Windows 等价实现**：无 AF_UNIX，pal 层以 UDP 回环实现 `ipcBind/ipcBindAuto/ipcSendto/ipcRecvfrom` 四原语，端点编码为 `"127.0.0.1:<port>"`（`ipcBindAuto` 绑临时端口后 getsockname 回填）；无连接、消息边界、来源地址语义与 AF_UNIX SOCK_DGRAM 一一对应，本层与分块重组零改动。HELLO 通告端点为 `"ipc/127.0.0.1:<port>"`，同机判定仍按 host_id。

**未实现**：WebSocket（WsTransport）—— 预留扩展点，后续按需实现。

### 6.3 帧编解码（FrameCodec）

帧头 24 字节（显式小端序列化，禁止 memcpy 结构体上线）：

```
magic u16 | version u8 | type u8 | flags u8 | reserved u8
topic_len u16 | corr_id u32 | seq u32 | payload_len u32 | crc32 u32
topic bytes | payload bytes
```

帧类型：

| MsgType | 值 | 说明 |
|---|---|---|
| MSG_HELLO | 1 | 握手：交换 node_id、能力位、端点、主题版本 |
| MSG_WELCOME | 2 | 握手响应 |
| MSG_SUB | 3 | 订阅（pattern + qos） |
| MSG_UNSUB | 4 | 取消订阅 |
| MSG_DATA | 5 | 数据帧（TCP 直接载荷；UDP 经 DatagramSplitter） |
| MSG_RPC_REQ | 6 | RPC 请求 |
| MSG_RPC_REP | 7 | RPC 响应 |
| MSG_PING / MSG_PONG | 8 / 9 | 心跳 |
| MSG_BYE | 10 | 优雅退出（对端主动断开，不计异常掉线） |
| MSG_DENY | 11 | ACL 拒绝 |
| MSG_PUB_ADVERTISE | 12 | 发布通告（同机注册表路径） |
| MSG_SVC_ADVERTISE | 13 | RPC 服务名通告 |
| MSG_SHM_DATA | 14 | 同机零拷贝：携带共享内存描述符而非完整载荷 |

能力位（HELLO 通告）：

| 常量 | 值 | 说明 |
|---|---|---|
| kCapShm | 1 | 支持 SHM 零拷贝数据面 |
| kCapWs | 2 | 支持 WebSocket（预留） |
| kCapMcast | 4 | 支持组播 |
| kCapIpc | 8 | 支持 AF_UNIX 同机通道 |
| kCapRouter | 16 | 中心路由节点（yymw-router，§18） |
| kCapRelay | 32 | 具备 relay 扇出能力 |
| kCapDirectory | 64 | 具备目录/可观测能力 |

---

## 7. 共享内存子系统

### 7.1 两类段，职责分离

| 段 | 数量 | 内容 | 生命周期 |
|---|---|---|---|
| **全局注册表段**（`ShmGlobalRegistry`） | 全系统唯一 1 片 | 节点表、能力、订阅/发布主题摘要 | 第一个节点创建，段常驻不随单个进程退出删除；槽位随进程退出/崩溃回收（§9.2） |
| **数据池段**（`yyshm::Pool` / `PooledProvider`） | 可按域共享 | slot 数组 + 每 slot 引用计数 | ShmPlane 管理；随节点存活期 |

两类段分离是关键：**注册表段小而稳定，数据段大而高频**。

### 7.2 ShmPlane（同机零拷贝数据面）

核心组件：
- `PooledProvider`（POSIX 共享内存池段）：固定 slot 大小 + 空闲栈 O(1) 分配。
- `Attacher`：按描述符 attach 到本进程地址空间。
- 发布者把载荷直写入 slot，控制帧只搬运描述符（`MSG_SHM_DATA`），订阅端按描述符 attach 得到 `SegmentPtr`。

命名：一律 `yymw` 前缀，段名格式 `yymw_<desc_protocol>_<owner_pid>_<序号>`。

启用条件：仅在支持 POSIX 共享内存的平台（Linux）启用；其余平台 `ShmPlane::init()` 返回 false，上层自动退回拷贝/TCP 路径。

### 7.3 引用计数

- 计数放在**共享内存内的 `atomic<uint32_t>`** 上，进程间共享。
- 读者 attach 时 +1，`SegmentPtr` 最后引用释放时 -1。
- **写者不得复用 refcount > 0 的 slot**。
- 读者异常死亡导致计数泄漏的兜底：
  1. `ShmGlobalRegistry` 心跳超时 + pid 存活探测 + 超时强收；
  2. 纯 RAII 无法覆盖进程崩溃，所以"心跳 + pid 探测 + 超时强收"是必备三件套。

### 7.4 FdChannel（传 fd）

- Unix domain socket + `SCM_RIGHTS` 传段 fd。
- `SO_PEERCRED` 校验 uid；跨 uid 场景需 `shm.allow_any_peer_uid = true` 显式放开。
- Windows：命名文件映射 + `DuplicateHandle`（`win_shm.cpp` 已实现）。

---

## 8. RPC 设计

- 线协议复用数据面帧格式：`MSG_RPC_REQ{call_id, service, payload}` / `MSG_RPC_REP{call_id, status, payload}`。
- `RpcDispatcher`：`call_id → {pending promise/callback, deadline}` 表；定时器扫描超时。
- 路由：请求按 service 名查对端通告的 `SVC_ADVERTISE`；**应答按"建立请求时的连接 + 对端 node_id"原路返回**。
- 并发：支持多 call 同时在飞；server 端 handler 在独立线程池执行。
- 错误码：`RpcStatus::Ok / Timeout / NoService / PeerError / TransportError / Cancelled`。
- 取消：客户端 shutdown 时对在飞请求取消；`callResult()` 携带真实错误码。

---

## 9. 自动发现与自动组网

### 9.1 三条互补的发现通道

| 通道 | 范围 | 用途 |
|---|---|---|
| **全局注册表**（§9.2） | 同机 | 启动即得全量本机节点表，直接握手 |
| **UDP beacon v2** | 同子网 | 跨机发现，周期通告 + 租约淘汰 + 主题自包含 |
| **静态 peer / 单播 beacon 直发** | 任意可达 | 组播不可用的链路（USB RNDIS 等） |

### 9.2 ShmGlobalRegistry（全系统唯一注册表段）

**布局**（固定头部 + 定长节点槽数组 + 主题摘要区）：

| 区域 | 内容 |
|---|---|
| 头部 | magic、版本、段大小、节点槽数、心跳扫描周期、创建者 pid |
| 节点槽 ×N（默认 256） | `node_id(16B uuid)、pid、host_id、state(Init/Alive/Dead)、last_heartbeat(ms)、capability、data 端点、pub topic set、sub pattern set` |
| 主题摘要区 | 每节点的发布/订阅主题字符串（含通配符），TLS 编码 |

**运行规则**：

1. **创建/打开与损坏自愈**：第一个进程 `O_CREAT|O_EXCL` 创建并按"布局字段先写、magic 最后 release 发布"初始化头部；已存在段经**五重校验**（magic / version / `slot_size` / `slot_count≤4096` / 文件长度）+ `flock(LOCK_EX)` 持锁复检后挂接；任何损坏均在**同一 inode 原地修复**（只增不缩、msync/fsync 落盘），打开失败由 CoreBackend 指数退避重试。完整缺陷根因与协议见 §9.6。
2. **登记**：节点启动 → 占一个槽（CAS Free→Init）→ 填信息 → Alive → 起心跳线程（默认 1s）。
3. **遍历**：任何节点启动后直接扫表即得全部存活节点及其主题，**无需任何网络往返即可完成本机握手**。
4. **主题变更**：发布/订阅创建与销毁时更新槽内主题集合并 bump `topics_version`。
5. **零配置同机自动建连（已实现）**：`registry.auto_connect`（默认开）时，CoreBackend 周期扫描注册表存活节点的主题集合，与本机 pub/sub 兴趣匹配（TopicMatcher）且未连接 → 自动直连 `127.0.0.1:ctrl_port`（uuid 字典序小者优先发起，防互拨）。
6. **正常退出**：置 Leaving → 注销主题 → 清槽（Free）；不删除共享段（避免幸存进程与新进程映射分裂到不同 inode），残留槽位由异常清理机制回收复用。
7. **异常终止清理**：每节点周期扫描全表：`now - last_heartbeat > dead_ms` 且 `pid` 不存活 → 标记 Dead → 回收槽位。
8. **运行期自检与重登记（已实现，§9.6）**：心跳 `tick()` 每周期复检头部与自身槽位——头部损坏时只重写 32B 头部、保留全部槽位；自身槽非 Alive 时重新 `claimSlot` 并回调 CoreBackend 重放全部 pub/sub/RPC 主题；修复/重认领/重开计数进入 `NodeStats`。

### 9.3 Beacon v2（跨机零配置自动建连）

**设计原则：无网络路由表维护，beacon 自包含 + 周期重发，接收侧无状态匹配建连。**

beacon v2 帧格式（显式小端，magic `"YMD"`，version=2）：

```
u8[3]  magic = "YMD"
u8     version = 2
u8     flags（bit0=leave, bit1=topics_inline）
str    node_id（uuid hex）
str    name
str    host_id
u16    ctrl_port
u16    udp_port
u32    caps
u32    topics_version
u64    topic_digest（排序后 topic 字符串 FNV-1a64，粗筛用）
[topics_inline] u16 pub_count + str[] pub_topics
                u16 sub_count + str[] sub_patterns
str    metadata
str    system_id（可选尾部字段：缺省取 host_id；旧版本解码到 metadata 即停、忽略尾部剩余，天然向后兼容）
```

内联字节超限时 `topics_inline=0`（只带 digest 粗筛），连上后靠 SUB 重放自组织。`caps` 位可携带 `kCapRouter`，业务节点据此零配置定位 router（§18）。

**匹配建连流程**（每收一拍即评估，无状态）：

```
收到对端 beacon
  → ACL allow_peer 前置过滤
  → 本地 sub × 通告 pub / 本地 pub × 通告 sub_patterns（TopicMatcher）
  → 有匹配 && 未连接 → planConnect（uuid 小者发起，防互拨；拨号在途 CAS 去重）
  → 新节点/主题版本变化时，单播回发自身通告（加速对端发现）
```

核心特性：
- **MSG_BYE 优雅退出**：进程主动退出时向已连接对端发 `MSG_BYE`，对端据此优雅清理且**不计异常掉线**指标。崩溃/掉电无 BYE，仍靠 FIN/RST 或租约判死。
- **租约判定**：每节点维护租约表（仅用于判死，不承载目录语义）：`now - last_seen > lease_ms` 标记离线。
- **多网卡**：beacon 在每块配置的网卡上各发一份（`net.interfaces`）；接收按 `(node_id, iface)` 记录多端点。
- **UDP 接收缓冲**：`SO_RCVBUF` 默认 4MB，避免高速组播丢包。

### 9.4 正常退出与崩溃恢复

- **正常退出**：
  - 同机：注册表槽立即清理（state → Free）
  - 跨机：发 `MSG_BYE`，对端优雅清理
- **崩溃/掉电**：
  - 同机：心跳超时（默认 3s）+ pid 存活探测 → 标记 Dead → 回收槽位
  - 跨机：TCP FIN/RST 立即判死；UDP beacon 租约超时判静默掉线
- **重启恢复**：新进程全新 uuid + 新端口 → 首拍 beacon → 对端无状态匹配 → 自动重建连接
- **注册表文件损坏**（清零/截断/坏头部字段/并发创建中间态）：打开期五重校验 + flock 串行 + 同 inode 原地修复，打开失败退避重试；运行期 `tick()` 自检重认领并重放主题，无需重启设备/进程（见 §9.6）

### 9.5 发现作用域（discovery.scope）

`discovery.scope` 控制节点参与发现网络的范围：

| 值 | 行为 |
|---|---|
| `all`（默认） | beacon 全网通告（组播 + 静态单播 peer），现有行为不变 |
| `local` | **不启动网络 beacon**（`enableDiscovery` 仅保留上/下线回调）；同机建连走注册表 auto_connect（§9.2）；业务节点经注册表槽 caps 识别本机 router（`kCapRouter`，免发起方裁决直拨，§18.2）；**跨设备数据一律经 router 链（§18.7）** |

约束与语义：

- `scope=local` 依赖 `registry.enabled=true`（同机发现的唯一通道，缺失时启动告警）；
- 部署形态为**一机一路由**：router 与业务节点同机部署，业务节点不再拥有任何跨设备直连路径（`relay.direct_fallback` 的跨设备退化自然失效，可用性完全由 router 链承载）；
- 跨设备节点判死只能依赖 TCP FIN/RST、应用层心跳（`net.peer_timeout_ms`）与链路监控，无 beacon 租约兜底；
- 收益：业务节点零跨设备配置（多网卡/RNDIS 组播选路问题整体消失），且跨设备攻击面收敛为仅 router 进程暴露的端口。

### 9.6 注册表损坏自愈（缺陷修复记录，2026-12-25）

> 对应 `docs/fix_plan.md` 五方统稿的共识部分；未采纳/待拍板项（业务仓部署、`static_peers`、inode 换段重映射、UDS 发现 broker 等）仍保留在该计划文件中。

#### 9.6.1 缺陷现象

Android 16 现场（`discovery.scope=local`，同机发现只有注册表一条通道）：持久段 `/data/local/tmp/yymw_registry` 出现全零/异常尺寸样本（现场损坏文件 1130496B = 276×4096，与当前布局 `32 + 256×4312 = 1103904` 不自洽）后，`xms_camera`/`xms_algo` 同机自动建连**永久静默失效**，algo 收不到首帧；不重启设备或服务无法恢复。

#### 9.6.2 根因链（修复前代码）

1. **自愈依赖 `unlink`，且返回值不检查**：旧打开逻辑只校验 `magic/version`，失败即 `unlink` 后重建。业务进程为 `system` uid，而 `/data/local/tmp` 权限 `0771 shell:shell`，system 对目录无写权限 → `unlink` 得 `EACCES` 且被忽略；第二次尝试打开仍 `EEXIST`，最终 `open()` 失败、注册表终局不可用。
2. **小文件走不到修复分支**：长度 < 32B（`headerArea()`）的段直接 `registry segment too small` 返回，0 字节文件与截断文件均无法自愈。
3. **寻址无完整校验，可 SIGBUS/SIGSEGV**：不校验 `slot_size`、`slot_count` 上界以及 `st_size >= headerArea + slot_count×sizeof(RegSlot)`；头部合法但文件截断或 `slot_count` 被写坏时，`listAlive()`/`tick()` 按脏 `slot_count` 循环寻址，访问 mmap 越界页触发 SIGBUS。
4. **发布协议有并发窗口**：创建时先写 magic 再写 version/slot_count/slot_size，且无 release 屏障/`msync`；并发启动的他进程可能读到"magic 合法、version=0"或全零中间态而误判损坏并 `unlink`，造成幸存进程映射旧 inode、新进程落在新 inode 的**注册表分裂**（互不可见且无报错）。
5. **打开失败一次性放弃、运行期损坏无感知**：CoreBackend 首次 `open()` 失败即 `I.registry.reset()`，无重试无看门狗；段在运行期被清零时 `active()` 仍恒为 true，已打开节点不会重新登记主题。
6. **并发访问无锁**：`I.registry`（`unique_ptr`）被初始化线程、`autoconnLoop`、业务 pub/sub 线程无锁并发解引用，运行期替换存在 UAF 风险。
7. **日志默认级别吞掉 Error**：未设置 `YYMW_LOG` 时日志子系统旧实现默认初始化为 `None`，连打开失败 Error 都不输出，现场无任何线索。

#### 9.6.3 修复设计（已实现）

**A. 五重校验与有界寻址**（[shm_global_registry.cpp](file:///mnt/hdd_data/05-git/yymw/libyymw/src/backend/core/shm_global_registry.cpp)）

- 布局与版本**不变**：`SegHeader` 32B、`RegSlot` 4312B、默认 256 槽 → 1103904B，`kRegVersion=2` 不 bump，存量文件无需迁移。
- `probeHeader()`（[:261](file:///mnt/hdd_data/05-git/yymw/libyymw/src/backend/core/shm_global_registry.cpp#L261)）：magic 用 `__atomic_load_n(ACQUIRE)` 读，头部先 `memcpy` 到本地 `SegHeader` 副本再判，五重校验为 magic / version / `slot_size == sizeof(RegSlot)` / `0 < slot_count <= 4096` / `file_size >= headerArea() + slot_count×4312`；返回 `kOk/kCreating/kOldVersion/kCorrupt`、`slot_count`、`need_bytes` 与可读 `detail`。
- 所有循环上界经 `boundedSlotCount(slot_count_, map_size_)` 钳制；`node_id/name/host_id` 用 `strnlen` 定长读，`parseBlob()` 增加容量参数并以 `memchr` 找 NUL、循环条件 `p < blob + cap`，损坏 blob 无法读穿映射。

**B. 打开协议、flock 串行与同 inode 原地修复**（`open()` [:657](file:///mnt/hdd_data/05-git/yymw/libyymw/src/backend/core/shm_global_registry.cpp#L657)）

- 路径解析统一收敛到 `resolveSegmentName()`（[:101](file:///mnt/hdd_data/05-git/yymw/libyymw/src/backend/core/shm_global_registry.cpp#L101)），三级优先级：`Options.segment_dir`（编程 API）> 环境变量 `YYMW_REGISTRY_DIR` > Android `/data/local/tmp`；绝对 `segment_name`（`/` 开头）直通；非 Android POSIX 走 `shm_open` 名字（忽略目录参数）。
- 新建用 `open(O_CREAT|O_EXCL)`（Android 额外 `O_CLOEXEC|O_NOFOLLOW`）并 `fchmod(fd, 0666)`（EPERM 忽略）；`we_created` 走快速格式化路径（ftruncate + mmap + memset + `publishHeader` + msync/fsync），不计 repairs、不等待。
- 已存在段：`flock(LOCK_EX)` 取得跨进程排他锁（基于 open file description，进程死亡内核自动释放），随后 `fstat` → 长度不足先扩容 → 仅 mmap 32B 探测并 munmap → **持锁复检**；`magic==0` 的 `kCreating` 仅在未取得锁的退化模式下做 500ms 窗口/20ms 轮询等待（持锁合作创建者不可能处于写头中途）；最多 3 轮。
- `repairSegmentInPlace()`（[:599](file:///mnt/hdd_data/05-git/yymw/libyymw/src/backend/core/shm_global_registry.cpp#L599)）在**同一 fd/inode** 上修复：`new_len = max(st.st_size, want)` **只增不缩**（缩容会使仍持旧长度映射的进程访问 EOF 外 MAP_SHARED 页触发 SIGBUS；偏大尾部不映射、不影响寻址）；mmap 后复检仍坏则 `memset` 后由 `publishHeader()`（[:329](file:///mnt/hdd_data/05-git/yymw/libyymw/src/backend/core/shm_global_registry.cpp#L329)）按"version/slot_count/slot_size/generation/creator_pid 先写 → release 屏障 → 最后原子 `store magic=kRegMagic(RELEASE)`"发布，再 `msync(MS_SYNC)`、Android 额外 `fsync`；修复计 `repairs_` 并打 Warning（path、原因、尺寸变化）。
- **修复路径绝不 `unlink`**：既避免 inode 分裂，也使修复只依赖文件自身 `0666` 写权限，绕开 `/data/local/tmp 0771 shell:shell` 的目录写权限死结。
- 全部失败分支释放锁、关闭 fd，并写结构化 `last_error_`（`path/size/errno(strerror)/step/detail/repair`）。
- 平台兼容：`flock` 仅 Linux/Android 提供；QNX 7.1 的 `sys/file.h` 无 `flock/LOCK_EX`，由 `YYMW_REG_HAVE_FLOCK` 编译期守卫（`regUnlockFd()` 为空操作）退化为无锁校验/修复并打 Info 日志。
- `close()`（[:1029](file:///mnt/hdd_data/05-git/yymw/libyymw/src/backend/core/shm_global_registry.cpp#L1029)）：join 心跳线程 → `mapped_` 原子摘空 → 自身槽置 Leaving/Free → munmap/close；**不 unlink**。

**C. CoreBackend 并发收口与退避重试**（[core_backend.cpp](file:///mnt/hdd_data/05-git/yymw/libyymw/src/backend/core/core_backend.cpp)）

- 新增 `registry_m_`（[:163](file:///mnt/hdd_data/05-git/yymw/libyymw/src/backend/core/core_backend.cpp#L163)）收口所有 `I.registry` 访问：锁内只做判空、`active()`、`listAlive()` 快照拷贝与计数读取，解锁后再做主题匹配与拨号；`open()` 可能阻塞，执行期间不持锁。
- `ensureRegistry()`（[:830](file:///mnt/hdd_data/05-git/yymw/libyymw/src/backend/core/core_backend.cpp#L830)）首次初始化与后台重试共用；成功后必须调用 `syncRegistryTopics()`（[:453](file:///mnt/hdd_data/05-git/yymw/libyymw/src/backend/core/core_backend.cpp#L453)）补登记启动期/故障空窗期积累的全部 pub/sub/RPC 主题，否则匹配集合为空、现象仍是"等不到首帧"；重试成功在锁内 `++registry_reopens_`。
- 复用 `autoconnLoop()` 单线程做"守护 + 扫描"（不新增线程）：周期 `max(heartbeat_ms, 200)ms`；线程启动条件为 `registry.enabled && (auto_connect || retry_initial_ms > 0)`（`auto_connect=false` 时只守护不扫描）；未 active 且 `retry_initial_ms>0` 时按单调时钟做 1×→2×…→封顶 `retry_max_ms` 的指数退避（[:934](file:///mnt/hdd_data/05-git/yymw/libyymw/src/backend/core/core_backend.cpp#L934) 附近），成功后恢复 `autoconnectScan()`。
- shutdown 先在 `registry_m_` 内 `move` 出 `unique_ptr`，**锁外析构**——`close()` 会 join tick 线程，而 tick 的重放回调要取 `registry_m_`，持锁 reset 会自死锁。

**D. 运行期自检与槽位重认领**（`tick()` [:1147](file:///mnt/hdd_data/05-git/yymw/libyymw/src/backend/core/shm_global_registry.cpp#L1147)）

1. 先 `probeHeader(base, map_size_)`：非 kOk 即 `publishHeader(base, n, generation_, self_.pid)` **只重写 32B 头部、保留全部槽位**并 msync，`++repairs_`（日志 [:1171](file:///mnt/hdd_data/05-git/yymw/libyymw/src/backend/core/shm_global_registry.cpp#L1171)）。
2. 自身槽健康**只认 `state == kAlive`**：不能仅凭 generation 变化判丢槽——头部修复会重写 generation 但槽位可能完好，按代际认领将留下 Alive 幽灵槽。槽不 alive 才 `claimSlot()` 重新认领、更新 `my_slot_/generation_`、`++reclaims_`（日志 [:1201](file:///mnt/hdd_data/05-git/yymw/libyymw/src/backend/core/shm_global_registry.cpp#L1201)），并经 `setRetopicsCallback` 注册的回调（[:1206](file:///mnt/hdd_data/05-git/yymw/libyymw/src/backend/core/shm_global_registry.cpp#L1206)）触发 CoreBackend 重放全部主题。
3. 心跳更新与死节点回收的循环上界同样使用 `boundedSlotCount`，`node_id` 等字符串走有界读。
4. `mapped_` 为 `std::atomic<void*>`，`active()` 以 acquire 读取。

**E. 配置、可观测与日志**

- [config.h](file:///mnt/hdd_data/05-git/yymw/libyymw/include/yymw/config.h#L263-L273)：`RegistryConfig` 新增 `segment_dir`、`retry_initial_ms=1000`、`retry_max_ms=30000`（`retry_initial_ms=0` 关闭后台重试）；[config_loader.cpp](file:///mnt/hdd_data/05-git/yymw/libyymw/src/mw/config_loader.cpp) `applyRegistry()` 解析 `registry.segment_dir/retry_initial_ms/retry_max_ms`，CoreBackend 装配 `Options` 时透传。
- [stats.h](file:///mnt/hdd_data/05-git/yymw/libyymw/include/yymw/stats.h#L70-L75)：`NodeStats` 新增 `bool registry_active`、`string registry_path/registry_error`、`uint64 registry_repairs/reclaims/reopens`，由 `CoreBackend::stats()` 在 `registry_m_` 锁内填充；启动日志打印实际 `path/mappedSize/slotCount`，现场可直接核对同机进程路径一致性。
- 日志默认级别修正（[common.h](file:///mnt/hdd_data/05-git/yymw/libyymw/src/backend/core/common.h)）：**未设置 `YYMW_LOG` → `Error`**；显式 `YYMW_LOG=0` 才是 `None`（旧实现把两种情况都映射为 None，导致 Error 也被过滤）。

#### 9.6.4 设计约束与未覆盖范围

- 本次不 bump `kRegVersion`、不改 `SegHeader/RegSlot` 布局；修复坚持同 inode、只增不缩；旧版库回滚后仍可读取修复后的文件，无需数据迁移，仅丢失自愈/重试/可观测能力。
- 同机所有参与注册表的进程必须配置**相同的目录与段名**；默认目录与默认段名保持不变，目录切换必须由部署显式完成。
- 修复路径没有配置开关（`repair_inplace/init_wait_ms` 定为代码常量，未进 JSON）；重试可用 `retry_initial_ms=0` 关闭。
- **未实现**（保留在 `docs/fix_plan.md`）：外部 `rm` 换 inode 后的比对与自动重映射、`healthy()` 看门狗 reopen（P4）；`static_peers` 固定拓扑兜底（D8，待业务拍板）；段名版本化、头部 CRC32、通用 UDS 抽象命名空间发现 broker（P5）；业务仓 `.rc`/JSON 部署改动与 xms 服务重编发布（S0）。

#### 9.6.5 验证记录（2026-12-25）

- **PC Linux x64**：新增 [test_registry_corruption.cpp](file:///mnt/hdd_data/05-git/yymw/catch_test/test_registry_corruption.cpp)（7 用例 76 断言：全零标准尺寸、1130496 大文件、截断小文件、0 字节、坏 version/slot_size/slot_count/长度、8 线程并发冷启动、运行期清零自愈）与 [test_registry_retry_e2e.cpp](file:///mnt/hdd_data/05-git/yymw/catch_test/test_registry_retry_e2e.cpp)（Android 退避重试 e2e，非 Android 为占位用例）；全量 `ctest` **37/37 通过**；`test_registry_crash`（1/9）、`test_pubsub_registry_e2e`（3/147）、`test_config_ext`（4/78）回归通过。
- **Android 16 真机**（adb `27a0dc4f01234567`，**未重启设备、未重启生产 xms 服务**，测试使用独立段名/目录并自清）：`test_registry_corruption` **8 用例 79 断言**（含 Android 专属 `segment_dir`）；`test_registry_retry_e2e` **1 用例 19 断言**——启动时以同名普通文件使段目录持续返回 `errno=20(Not a directory)`，两节点退避重试失败；不重启进程，shell 删除占位文件并 `mkdir` 恢复目录后，两端自动重试成功、补登记主题、建链并收到 ≥5 条消息，`registry_reopens>=1`；`test_pubsub_registry_e2e` 3/147、`test_registry_crash` 1/9 设备通过。运行期 `pwrite` 原地清零抓拍到日志：`运行期检测到头部损坏，已原地重写头部（保留槽位）` 与 `检测到自身槽位丢失，已重新认领 slot=0`。
- **QNX 7.1 aarch64**：`yymw` 库交叉编译通过（flock 编译期退化路径）。
- **测试方法注意**：对已被后台 tick mmap 的文件注入损坏，必须用 `pwrite` **原地写零**（可先写头部少量字节），禁止 `O_TRUNC` 缩容——否则后台线程访问 EOF 之外的 MAP_SHARED 页会触发 SIGBUS（该 SIGBUS 是注入方式问题，不是修复逻辑缺陷）。

---

## 10. 跨平台适配层（PAL）

| 模块 | Linux | Android | QNX | Windows |
|---|---|---|---|---|
| pal_socket | BSD socket + 非阻塞收发原语 | 同左 | 同左 | Winsock2 + 非阻塞收发原语（TCP/UDP/组播/广播）；IPC 四原语以 UDP 回环等价实现（AF_UNIX 无对应机制） |
| pal_poller | epoll + eventfd 唤醒 | epoll + eventfd | poll + 自环 UDP 唤醒 | WSAPoll + 自环 UDP 唤醒 |
| pal_shm | shm_open / memfd | memfd / ashmem fd 直调 | shm_open / typed_mem | 命名文件映射 |
| pal_time | clock_gettime MONOTONIC | 同左 | 同左 | QueryPerformanceCounter |
| pal_netif | getifaddrs + netlink 枚举 | getifaddrs | getifaddrs | GetAdaptersAddresses |
| pal_process | kill(pid,0) + starttime | 同左 | 同左 | OpenProcess + 退出码 |
| pal_fd_pass | SCM_RIGHTS | SCM_RIGHTS | SCM_RIGHTS | DuplicateHandle |

共享内存 Provider/Attacher 平台实现：

| 平台 | Provider | Attacher |
|---|---|---|
| Linux | `PosixProvider` + `DmabufProvider` | `PosixAttacher` |
| Android | `AshmemProvider`（memfd_create syscall 直调） | `AshmemAttacher` |
| QNX | `QnxProvider`（typed_mem） | `QnxAttacher` |
| Windows | `WinProvider`（命名文件映射） | `WinAttacher`（DuplicateHandle） |

规则：

- **所有时间用单调时钟**，禁止用墙钟做超时/租约（系统校时会导致租约误判）。
- 核心层只用 PAL 类型；平台差异集中在各自目录。
- 字节序：线协议统一小端，PAL 提供转换宏；shm 仅限同机，无需转换。
- 结构体线格式一律**显式序列化**，禁止直接 `memcpy` 结构体上线。

---

## 11. 全局 JSON 配置

### 11.1 加载与解析

- 内置 JSON 解析器（对象/数组/字符串/数字/布尔/null），零第三方依赖。
- 加载顺序：内置默认 ← 全局配置文件 ← 应用传入 `Config` 字段（非默认值才覆盖）。
- 严格校验：未知字段 warning、非法值报错并指出路径。

### 11.2 配置结构示例

```json
{
  "node": {
    "name": "camera-front",
    "uuid": "",
    "host_id": "",
    "metadata": ""
  },
  "net": {
    "interfaces": [],
    "tcp_listen": "0.0.0.0:0",
    "enable_udp": true,
    "enable_ipc": true,
    "keepalive_ms": 1000,
    "peer_timeout_ms": 5000,
    "rcvbuf_bytes": 4194304
  },
  "discovery": {
    "enabled": true,
    "scope": "all",
    "mcast_group": "239.255.42.1",
    "mcast_port": 7400,
    "beacon_ms": 1000,
    "lease_ms": 3000,
    "unicast_peers": []
  },
  "registry": {
    "enabled": true,
    "segment_name": "yymw_registry",
    "segment_dir": "",
    "max_nodes": 256,
    "heartbeat_ms": 1000,
    "dead_ms": 3000,
    "auto_connect": true,
    "retry_initial_ms": 1000,
    "retry_max_ms": 30000
  },
  "shm": {
    "mode": "auto",
    "threshold": 4096,
    "pool_slot_size": 8388608,
    "pool_slot_count": 64,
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
      { "pattern": "vehicle/camera/**", "reliability": "best_effort", "depth": 8 }
    ]
  },
  "acl": {
    "allow_nodes": [],
    "deny_nodes": [],
    "allow_cidrs": [],
    "deny_cidrs": [],
    "deny_topics": [],
    "allow_topics": []
  },
  "rpc": { "default_timeout_ms": 10000, "max_inflight": 128 },
  "node_role": {
    "system_id": "",
    "router": false
  },
  "relay": {
    "enabled": true,
    "fanout": "shm",
    "direct_fallback": true,
    "backpressure": "drop_oldest",
    "max_queue_depth": 128
  },
  "router": {
    "enabled": false,
    "priority": 100,
    "advertise": true,
    "control_services": true,
    "peers": []
  },
  "history": {
    "patterns": [],
    "max_bytes_per_topic": 67108864,
    "depth": 64,
    "ttl_ms": 60000
  },
  "inproc": {
    "enabled": true,
    "workers": 1,
    "queue_capacity": 1024,
    "overflow": "drop_oldest",
    "pool_capacity": 0,
    "enable_frame_pool": true
  }
}
```

---

## 12. ACL：白名单 / 黑名单

- 三个维度：**节点名**（通配符）、**IP/CIDR**、**topic**（通配符），各有 allow/deny。
- 判定顺序：**deny 优先于 allow**；allow 列表非空时默认拒绝不在名单内者，为空则默认放行。
- 节点名来源与唯一性：取 `node.name`（`cfg.node_name`）；未配置时自动生成 `"node-" + uuid 前 8 位 hex`（`NodeContext::init`）。节点名经 HELLO/beacon **自报、无认证**，节点名维度校验防误入不防冒充；真正的连接身份是每进程唯一的 `uuid_hex`（未配置即随机生成），`by_node_` 表、去重、注册表均以其为键。节点名撞名无检测——同机多进程显式配置同名时连接管理不受影响（按 UUID 区分），但 ACL 会按名字误放行/误拒绝。因此节点名维度的白名单需**部署前静态规划**（推荐角色前缀 + 通配，如 `camera-*`），机器级隔离优先用 IP/CIDR 维度（来源地址不可伪造）。
- 生效点：
  1. 发现层：beacon 来源节点名不匹配 allow/deny 直接忽略；
  2. 连接层：accept 后按来源 IP 校验，拒绝即关闭；
  3. 订阅层：SUB 的 pattern 命中 deny_topics → 拒绝登记；
  4. 发布层：本机发布前校验 topic 允许发布；
  5. RPC：service 名按 topic 规则校验。
- 同机 SHM 路径同样过 ACL（节点名 + topic 维）。
- 进程内类型化路径（`LocalBus`）不接 ACL 引擎（进程内免检）；远端类型订阅代理注册到后端时仍按既有订阅 ACL 校验。

---

## 13. 常见的坑与对策（设计约束清单）

### 13.1 线程与生命周期

| 坑 | 对策 |
|---|---|
| reader 线程退出时销毁自身持有的 `std::thread`（joinable） | 线程函数持 `shared_ptr` 自持有 + detach，stop 时等待 peers 表清空 |
| 在传输线程回调里调用 `shutdown/disable_discovery` | 回调统一切换到回调线程池；shutdown 只 join 传输线程 |
| 析构顺序导致回调访问已销毁对象 | shutdown 严格有序；回调持弱引用 |
| 进程退出时可靠发送队列未排空 | 提供显式 `flush(timeout_ms)`；`shutdown()` 默认先 flush |

### 13.2 可靠性与背压

| 坑 | 对策 |
|---|---|
| 无界发送队列拖垮发布者内存 | 每 Peer 有界队列 + depth；满时按 QoS 阻塞/丢帧，并计数 |
| 所有订阅者共享一个队列，一个慢连接拖死全部 | 每 Peer 独立队列 |
| 可靠 = 不丢的错觉 | 明确语义为"连接内可靠 + 去重"；断连期间按 QoS 缓存或丢弃并计数 |

### 13.3 订阅与发现竞态

| 坑 | 对策 |
|---|---|
| 订阅先于建连时永远收不到 | subscribe 时向已发现节点主动建连；建连完成后重放全部订阅 |
| 短命节点先发现对方即退出停发 beacon | beacon 周期发送直到进程退出；不做"已发现就停发"优化 |
| 并发 on_node_up 双连 | 按 uuid 做 per-node 连接去重（TcpTransport 拨号在途 CAS） |

### 13.4 多网卡与组播

| 坑 | 对策 |
|---|---|
| 组播走默认路由网卡，本机通、跨机不通 | 收发都显式绑 `IP_MULTICAST_IF` 与接口地址；配置 `net.interfaces` |
| RNDIS 等链路组播不可靠 | 单播 beacon 直发列表兜底（`discovery.unicast_peers`） |
| UDP 接收缓冲太小导致高速组播丢包 | `SO_RCVBUF` 默认 4MB 并暴露配置 |

### 13.5 帧解析

| 坑 | 对策 |
|---|---|
| 半包时丢弃累积缓冲，下一帧错位解析 | 累积缓冲由连接对象持有，跨调用存活 |
| 无长度上限导致畸形长度头撑爆内存 | 帧长上限校验后再分配 |
| 先 recv 不查本地缓冲，吞吐崩 + keepalive 误杀 | 先消费本地缓冲，不足才 recv |

### 13.6 共享内存

| 坑 | 对策 |
|---|---|
| 读者崩溃计数泄漏，池最终卡死 | 心跳 + pid 存活探测 + 超时强收 |
| 释放顺序错（先 unmap 再减计数）导致计数丢失 | 计数操作全部在映射内完成后再 unmap |

### 13.7 RPC

| 坑 | 对策 |
|---|---|
| 应答复用错误 uuid 查 peer，发不出去 | 应答按请求到达时的连接 + 对端 node_id 原路返回 |
| 同步调用在回调线程执行导致死锁 | 运行时检测回调线程内同步 call 直接报错 |

### 13.8 继承自旧 zenoh/nng 集成的教训

- **静默丢包路径**：自研协议禁止任何静默丢帧；所有丢弃都有指标。
- **连接失败后进程内状态污染**：连接失败必须可干净重试，不残留全局状态。
- **自动分片**：UDP 不可靠通道必须超 MTU 自动分块（DatagramSplitter），避免 IP 分片丢整帧。
- **端口 0 随机绑定支持**：监听端口允许 0，实际端口通过 HELLO beacon 通告。

---

## 14. 类清单总表

### 14.1 公开类（`libyymw/include/yymw`、`libyymw/include/yyshm`）

| 类 | 头文件 | 职责 |
|---|---|---|
| `Middleware` | middleware.h | 节点生命周期、pub/sub/RPC/类型化 pub/sub 创建入口、发现启停 |
| `Publisher` / `Subscriber` | publisher.h / subscriber.h | 发布订阅入口 |
| `LocalBus` / `TypedSubscription<T>` / `TypedPublisher<T, Codec>` | typed_bus.h / typed_publisher.h | 进程内类型化总线、订阅句柄与类型化发布者 |
| `FramePool<T>` / `PoolCore` | frame_pool.h | 按类型对象复用池 |
| `NoCodec<T>` / `TrivialCodec<T>` / `SourceMask` / `DeliveryMode` | typed_publisher.h / typed_bus.h | Codec 标记与分发/来源枚举 |
| `RpcClient` / `RpcServer` / `RpcResult` | rpc_client.h / rpc_server.h / rpc_result.h | RPC |
| `Message` | message.h | 统一消息视图（拷贝/SHM 零拷贝） |
| `ShmBuffer` | shm_buffer.h | 可写缓冲借出/归还 |
| `Config` 及子配置 | config.h | 集中配置 |
| `Endpoint` | endpoint.h | 端点解析 |
| `NodeStats` / `TopicStats` | stats.h | 指标 |
| `IBackendManager` 等后端接口 | backend.h | 后端扩展点（默认自研 CoreBackend） |
| `PeerInfo` / `PeerEventInfo` | backend.h | 节点信息 |
| `yyshm::Provider` / `Attacher` / `Registry` / `Segment` / `Descriptor` / `Pool` / `RefCount` / `Allocator` / `FdChannel` / `EventNotifier` / `Envelope` | yyshm/*.h | 共享内存子库 |

### 14.2 内部类（`libyymw/src/backend/core/`）

| 类 | 职责 |
|---|---|
| `CoreBackend` | 后端管理器实现：初始化、传输管理、pub/sub/RPC 创建、发现启停 |
| `NodeContext` | uuid、host_id、配置、全局状态、生命周期编排 |
| `TopicRegistry` | 订阅/发布表（本机 + 远端）、pub topic 引用计数 |
| `TopicMatcher` | 通配符匹配（`*`/`**`/`#`） |
| `Router` | 选路、多发、去重（`DedupWindow`）、QoS 调度 |
| `QosScheduler` / `PeerSendQueue` | 优先级队列、deadline、丢帧策略 |
| `Chunker` / `DatagramReassembler` | 不可靠通道大帧拆包 / 组包与超时淘汰 |
| `RpcDispatcher` | call_id 路由、超时、并发 |
| `DiscoveryManager` | beacon v2 编解码、组播/单播收发、租约判定 |
| `ShmGlobalRegistry` | 全局注册表读写、心跳、同机节点异常清理 |
| `ShmPlane` | 同机零拷贝数据面（Provider/Attacher 管理、描述符序列化） |
| `AclEngine` | 白/黑名单判定 |
| `RelayService` | router 固定 relay：聚合 SUB/UNSUB + MSG_DATA → SHM 描述符扇出（§18） |
| `HistoryStore` | 内存环形回看缓存（depth/字节/TTL 三上限），供 router 查询服务回放（§18） |
| `CallbackExecutor` | 回调线程池、每 subscriber 保序串行 |
| `TimerHeap` | 定时器小顶堆：keepalive、拨号退避、重组超时淘汰 |
| `FrameCodec` | 线格式编解码（显式小端序列化） |

### 14.3 传输层（`libyymw/src/backend/core/transport/`）

| 类 | 职责 |
|---|---|
| `ITransport` | 传输抽象接口 |
| `TcpTransport` | TCP 可靠网格：单事件循环 + Poller + TimerHeap |
| `DatagramTransport` | UDP 统一实现：单播 / 组播 / 广播三种模式 |
| `IpcTransport` | AF_UNIX 同机可靠数据报通道 |

---

## 15. 测试覆盖

| 层 | 测试用例 | 文件 |
|---|---|---|
| 单元 | 通配符匹配（含 `a/**/b` 匹配 `a/b`） | `test_topic_matcher.cpp` |
| | 端点解析 | `test_endpoint.cpp` |
| | JSON 合并与非法值 | `test_json_merge.cpp`、`test_config_ext.cpp` |
| | ACL 判定顺序 | `test_acl.cpp`、`test_acl_runtime.cpp` |
| | 去重窗口 | 含在 `test_pubsub_*_e2e.cpp` |
| | 历史环形缓存三重上限（depth/bytes/TTL）与淘汰计数 | `test_history_store.cpp` |
| | 分块/重组（超时、乱序、重复块） | `test_chunker.cpp` |
| | 定时器小顶堆 | `test_timer_heap.cpp` |
| | 帧编解码 | `test_frame_codec.cpp` |
| | QoS 丢帧与 deadline | `test_qos.cpp` |
| | 错误码 | `test_error_code.cpp` |
| | TopicStats | `test_topic_stats.cpp` |
| | 进程内类型化总线（通配符/类型不匹配/FIFO/重入/溢出/异常/生命周期/帧池）、配置解析、typed+byte 共存、远端类型订阅、SHM Fanout | `test_inproc_bus.cpp` |
| 本机 e2e | SHM 精确送达与计数归零 | `test_pubsub_shm_e2e.cpp` |
| | IPC 同机 pub/sub | `test_pubsub_ipc_e2e.cpp` |
| | TCP pub/sub | `test_pubsub_tcp_e2e.cpp` |
| | UDP 单播 pub/sub | `test_pubsub_datagram_e2e.cpp` |
| | BestEffort 丢帧行为 | `test_pubsub_be_e2e.cpp` |
| | 多发（同机 SHM + 远端 TCP 同 topic） | `test_pubsub_fanout.cpp` |
| | RPC 并发/超时/无服务 | `test_rpc_e2e.cpp` |
| | keepalive 心跳判死 | `test_keepalive_e2e.cpp` |
| | 自发现 / 掉线检测 | `test_discovery_e2e.cpp`、`test_discovery_mw_e2e.cpp` |
| | 零配置同机注册表自动建连 | `test_pubsub_registry_e2e.cpp` |
| | 零配置跨机 beacon 主题匹配自动建连 | `test_topic_directory_e2e.cpp` |
| | kill -9 后自动重连 | `test_pubsub_reconnect_e2e.cpp` |
| | 注册表异常清理 | `test_registry_crash.cpp`、`test_crash_reap.cpp` |
| | 注册表损坏五重校验/同 inode 原地修复/并发冷启动/运行期清零重认领（§9.6） | `test_registry_corruption.cpp` |
| | 注册表打开失败指数退避重试与不重启进程恢复（§9.6，Android 真机） | `test_registry_retry_e2e.cpp` |
| | router 单入口扇出 + direct fallback | `test_router_relay_e2e.cpp`（§18.2/§18.3） |
| | router 历史备份 + 迟加入查询不重不漏 | `test_router_history_e2e.cpp`（§18.4） |
| | 路由链：scope=local + router.peers 四节点全链路 | `test_router_chain_e2e.cpp`（§9.5/§18.7） |
| | discovery.scope / router.peers 配置解析 | `test_config_ext.cpp` |
| 跨机 e2e | PC ↔ Android 零配置自动建连 + kill -9 重启恢复 | 实机验证通过 |

验收门槛：e2e 连续多轮全绿；所有丢帧路径有指标可核对。

---

## 16. 实现状态里程碑

| 阶段 | 内容 | 状态 |
|---|---|---|
| M1 核心骨架 | PAL(Linux) + FrameCodec + TcpTransport + TopicRegistry + TopicMatcher + Router（TCP）+ JSON 配置 + 回调线程池 + 单元测试 | ✅ 完成 |
| M2 数据面完整 | DatagramTransport（UDP/组播/广播）+ IpcTransport + QoS + Chunker/DatagramReassembler + ACL | ✅ 完成 |
| M3 共享内存 | ShmPlane + yyshm Pool/Provider/Attacher + Descriptor 序列化 + 同机 SHM 选路多发 | ✅ 完成 |
| M4 发现与注册表 | ShmGlobalRegistry + 零配置同机自动建连（registry.auto_connect） + beacon v2 + 跨机无状态主题匹配自动建连 + MSG_BYE 优雅退出 | ✅ 完成 |
| M5 RPC | RpcDispatcher + RpcResult 错误码 + 服务目录 hasService() + MSG_SVC_ADVERTISE | ✅ 完成 |
| M5.5 中心路由 | OPT-02 router 相关配置 section + OPT-03 固定 relay 单入口扇出 + HistoryStore 内存回看 + OPT-05 yymw-router 进程（OPT-04 选举不做，§18.2） | ✅ 完成（Linux；relay/history e2e Win10 实测通过；QNX 未实机，router 进程 Windows 不交付） |
| M6 跨平台 | Android（NDK） + QNX（编译通过）+ Windows（mingw x86_64 交叉 + **Win10 实机回归 31/31 全绿**；SHM 数据面/全局注册表已移植 `CreateFileMappingA` 命名映射） | ✅ 完成 |
| M7 硬化 | 压力/故障测试、指标完善、flush/drain 语义审计 | 🔄 进行中 |
| M8 进程内类型化总线 | `InprocConfig` + `LocalBus` / `TypedSubscription` / `TypedPublisher` / `FramePool` / Codec 接口；`ByteInterest` / remote-only / `shareShm` 后端扩展；`ShmFanout` 本地 SHM 视图共享；`test_inproc_bus` | ✅ 完成（Phase 1 + Phase 2 核心；`Frame<T>`、`DeliveryPlan` 缓存、§13 auth key 延后） |

---

## 17. 实现状态记录

| 日期 | 内容 | 验证 |
|---|---|---|
| 2026-12-25 | **全局注册表损坏自愈加固（§9.6，缺陷记录）**：五重校验 + 有界读；`flock(LOCK_EX)` 持锁复检（QNX 编译期退化无锁）；同 inode 原地修复（只增不缩、magic 最后 release 发布、msync/fsync，修复路径不 unlink）；路径三级优先级 `Options.segment_dir`/`registry.segment_dir`/`YYMW_REGISTRY_DIR`；CoreBackend `registry_m_` 收口 + `autoconnLoop` 指数退避重试（`retry_initial_ms/retry_max_ms`，成功补登记全部主题）；`tick()` 头部原地重写（保留槽位）+ 自身槽重认领 + 主题重放回调；`NodeStats` 新增 registry_active/path/error/repairs/reclaims/reopens；修正未设 `YYMW_LOG` 时默认 None 吞 Error 的级别陷阱；新增 `test_registry_corruption`、`test_registry_retry_e2e` | PC ctest 37/37（新用例 7/76 断言）；Android 16 真机 corruption 8 用例/79 断言、retry e2e 1/19 断言及 registry e2e/crash 回归，未重启设备与生产服务；QNX aarch64 库编译通过 |
| 2026-12-17 | **进程内类型化消息总线落地（INPROC_TYPED_DESIGN Phase 1 + Phase 2 核心）**：新增 `typed_bus.h`（`LocalBus`/`TypedSubscription`/`SourceMask`/`LocalBusStats`）、`typed_publisher.h`（`TypedPublisher`/`NoCodec`/`TrivialCodec`/`DeliveryMode`）、`frame_pool.h`；`InprocConfig` 与 JSON `inproc` section；`Middleware` 新增 `localBus/createTypedPublisher/createLocalPublisher/subscribe<T>/acquire/emplace`；后端新增 `ByteInterest/byteInterest/createRemoteSubscriber/shareShm` 与 `LocalSub.remote_only`；`shmBufferView` 支持 SHM 零拷贝视图；`ShmFanout` 下本进程类型订阅者与同机远端共享同一片 SHM | `test_inproc_bus` 9 用例 188 断言全绿；回归 `test_config_ext`、`test_pubsub_tcp_e2e` 通过 |
| 2026-12-11 | **中心路由节点 yymw-router 落地（§18 全量）**：beacon/HELLO 尾字段扩展 system_id + 能力位 kCapRouter/Relay/Directory（向后兼容）；配置新增 node_role/relay/router/history section；CoreBackend 固定 relay：单入口收敛（subSuppressedFor）、聚合订阅上转、onIngestData 扇出（大帧 SHM 描述符/小帧拷贝，修复了小帧误用 SHM slot 的复用竞态）；HistoryStore 内存环形 + QueryHistory/ListBacklog 二进制 RPC；apps/yymw-router 进程 + router_video_demo。修复两处建连竞态：①业务节点对同系统 router 改为无条件拨号（原 uuid 裁决下“纯 subscriber 对端算不出兴趣”会双方都不拨号，e2e 随机死锁）；②router 首见时对已直连的异系统 publisher 补发 UNSUB 撤回（DESIGN §18.2） | ctest 31 项 ×3 轮 -j4 全绿；两个 router e2e 连续 16 轮稳定通过 |
| 2026-12-10 | **TcpTransport 线程模型改造为单事件循环**（线程数 O(n)→O(1)）：PAL 新增统一 Poller（epoll / poll 双后端，WSAPoll 源码级补齐未编译验证）；sendFrame 改非阻塞 + 两级输出缓冲（pend_buf/out_buf + 高水位判死）；connect 改非阻塞 + EPOLLOUT 完成检测；keepalive/拨号退避/判死合并为事件循环 + 定时器小顶堆（`timer_heap.h`）；跨线程关闭/重拨请求经 LoopOp 队列串行化。修复两处缺陷：accept 出的 socket 不继承 `O_NONBLOCK`；`decodeFrame` 的 `consumed` 为覆盖语义，连续消费须逐帧 `erase`。 | PC (Linux x64) ctest 全绿；Android 板端单测全绿；跨机四场景全 PASS（comm_demo / big_frame_demo / fanout_demo / reconnect_demo）。 |
| 2026-12-xx | **MSG_BYE 优雅退出**：进程主动退出时向已连接对端发 MSG_BYE，对端据此标记 reason="bye" 优雅清理，不计异常掉线指标 | TcpTransport 中 MSG_BYE 处理分支；reconnect_demo 正常退出对端优雅感知 |
| 2026-12-xx | **beacon v2 主题内联 + 无状态匹配建连**：DiscoveryManager 发送 v2 beacon（自包含 pub/sub 主题集合 + topic_digest 粗筛）；CoreBackend 每收一拍 beacon 即做 TopicMatcher 匹配 → 未连接则建连（uuid 小者发起防互拨）；匹配回发通告快路径（版本号去重防风暴） | test_topic_directory_e2e 三节点零 IP 自动建连；PC ↔ Android RNDIS 实机闭环验证 |
| 2026-12-xx | **零配置同机自动建连**：ShmGlobalRegistry 槽 v2 内联 pub/sub 主题集合 + CoreBackend.autoconnectScan() 周期扫描匹配建连 | test_pubsub_registry_e2e |
| 2026-12-xx | **MSG_SHM_DATA 同机零拷贝**：ShmPlane 借出 POSIX 池段 slot，控制帧只搬运 Descriptor，订阅端 attach 得到 SegmentPtr 引用计数管理 | test_pubsub_shm_e2e、test_pubsub_fanout |
| 2026-12-xx | **MSG_SVC_ADVERTISE RPC 服务名通告**：本机 RPC 服务启动时向对端通告，对端记录到服务目录；RpcClient::hasService() 查询可用性 | test_rpc_e2e |

---

## 18. 中心路由节点 yymw-router（设计定稿）

> 对应 FEATURES_ROADMAP OPT-05（含 OPT-03 核心路径）。定位对标 zenoh router：常驻基础设施进程，但零插件框架、零第三方依赖。

### 18.1 价值定位

1. **跨系统大数据单入口**：系统 A 的 publisher 向系统 B 的 N 个订阅者发视频帧，现状会产生 N 份 TCP 拷贝；有 router 后 A 只发一份给 router，router 在 B 系统内做一次 SHM 写入 + 描述符扇出。“代表节点收网转发”的业务代码彻底消失。
2. **内建数据回看查询**：迟加入节点可直接向 router 索要历史数据，无需额外存储插件。zenoh 的同类能力（storage-manager 插件 / z_pub_cache）本质是 “Subscriber + Queryable 的组合”放在应用层，router 核心并不缓存；yymw 把这层组合直接内建进 router 进程，用现有 RPC 充当 Queryable，语义等价且更轻。
3. **可观测/可控中心**：目录（谁在建连、发了什么）+ 控制面 RPC（ListNodes/ListTopics/GetStats），`yymw-router --stats` 即取即走。

### 18.2 固定 relay，不做选举（与 OPT-04 的关系）

部署专用 router 后，“谁来当 relay”是配置确定的（beacon caps 带 `kCapRouter` 即唯一真源），无需 epoch/lease/防脑裂：

- router 启动即激活 RelayService（`node_role.router=true && relay.enabled`），对上游 publisher 发聚合 SUB；
- 业务节点订阅策略：目标 publisher 在远端系统且本系统可见 router → 连 router 发 SUB；**对同系统 router 的拨号不受 uuid 发起方裁决约束**（router 对纯 subscriber 的 beacon 可能算不出兴趣，按裁决会双方都不拨号）；router 首次可见时对已直连的异系统 publisher 补发 UNSUB 撤回存量订阅；router 不可见或已挂 → 退回现有直连路径（`relay.direct_fallback=true`，直连能力本就是现状默认路径，无需新机制）；router 重启后凭 beacon 重新收敛；
- ElectionService（OPT-04）降级为“无专用 router 部署形态时的补充项”，不在本章范围。

### 18.3 RelayService（数据面）

- 聚合订阅：`pattern → refcount`（本系统远端订阅者计数），0→1 向上游 publisher 发 MSG_SUB，1→0 发 MSG_UNSUB，只发差集；
- 扇出 hook：`CoreBackend` 收到远端 MSG_DATA 且本节点为 active relay 时，对本系统订阅者 `ShmPlane` 写一次 + 逐 peer 发 MSG_SHM_DATA 描述符；SHM 分配失败按 `relay.fanout` 拷贝兜底；
- **`(src_uuid, seq)` 透传**：relay 扇出不改写来源标识，接收端 DedupWindow 吸收 relay/直连并行期的重复；
- 指标：`relay_fanout_sent / relay_fanout_dropped / relay_shm_alloc_fail / relay_direct_fallback`，所有丢弃路径有计数（禁止静默丢帧）。

### 18.4 HistoryStore（内存环形回看）

镜像备份不是免费的：router 备份某 topic = 该 topic 多走一份到 router 的拷贝。因此：

- **按 pattern 显式开启**（`history.patterns`），默认空 = 不备份；
- **分块消息不入历史**：超过 `chunked.threshold` 的拷贝消息被发布端切成 chunk（重组在订阅端 mw 层），单条碎片无法独立回放；`HistoryStore::put` 拦截携带分块头的帧并计数（`history_chunked_skipped`），视频帧等大帧天然被排除——历史仅备份未分块的整包小消息；
- 三重上限：`depth`（帧数）/ `max_bytes_per_topic` / `ttl_ms`，满则丢最旧并计数（`history_evicted`）；视频帧 4MB×64 帧即 256MB，默认深度必须小；
- 存储结构：`topic → deque<HistoryEntry{ src_uuid, seq, ts_ms, payload }>`，接口抽象为 `IHistoryBackend { put/query/stats }`，后续磁盘后端（对齐 zenoh-backend 思路）替换实现即可，查询线格式不变；
- 查询 RPC（语义映射 zenoh selector `?start=..;stop=..`、`?last=true`）：
  - `yymw.router.QueryHistory { topic, start_ms?, stop_ms?, before_seq?, limit?, last? }` → `entries[{src_uuid, seq, ts, payload}]`；回放条目保留原始 `(src_uuid, seq, ts)`；
  - `yymw.router.ListBacklog { topic? }` → 每 topic 现存 seq/时间范围与字节数；
  - 无重叠合并约定：迟加入者先订阅、记录首条实时帧 seq，再以 `before_seq` 索历史；RPC 应答不进 Router dedup，互不干扰；
  - 响应总字节上限，超限截断 + 标志位；大响应复用 §5.6 拆组包路径。

### 18.5 控制面 RPC 与安全

| 服务 | 说明 |
|---|---|
| `yymw.ctrl.ListNodes` | 目录节点摘要（含 relay/history 状态） |
| `yymw.ctrl.ListTopics` | topic → publishers/subscribers |
| `yymw.ctrl.GetStats` | NodeStats + relay/history 指标 |
| `yymw.ctrl.SetAcl` | 仅本机/allowlist 可调 |

控制服务必须过 ACL，未配 allow 默认拒绝远程。选举类控制（TriggerFailover/SetRelayPriority）随 OPT-04 延后。

### 18.6 进程形态

```
apps/yymw-router/
  main.cpp              // 信号处理、Config 加载、daemon/client 分流、查询模式装配
  CMakeLists.txt        // target_link_libraries(yymw-router PRIVATE yymw::yymw)
```

控制面/历史 RPC 的装配在库内 `CoreBackend::registerRouterServices()`（机制），策略（开启哪些能力）由 router 进程配置装配；不另设 router_control 组件层。

CLI：`yymw-router --config <json>`（daemon）；`--stats --config <json>`（临时节点 RPC 查询后退出）；`--once` 前台调试。部署：Linux systemd unit；Android 常驻进程；QNX/Windows 首版不交付。库内只放机制（relay 扇出 hook / HistoryStore），策略（开启哪些能力）由 router 进程配置装配。

**能力全部由配置文件驱动**（进程身份固定，功能不强制开启，避免默认全量镜像订阅的性能损失）：

| 配置项 | 默认 | 说明 |
|---|---|---|
| `router.advertise` | true | false = 不通告 kCapRouter caps，业务节点视其为普通节点 |
| `router.control_services` | true | false = 不注册 `yymw.ctrl.*` / `yymw.router.*` RPC |
| `relay.enabled` | true | false = 不做聚合订阅与扇出，数据全直连 |
| `history.patterns` | 空 | 空 = 零镜像订阅（零备份开销）；仅显式列出的 pattern 备份 |

配置示例（最小开启：只做扇出，不备份、不开控制面）：

```json
{
  "node": { "name": "yymw-router" },
  "net": { "tcp_listen": "0.0.0.0:7447" },
  "node_role": { "router": true },
  "router": { "enabled": true, "advertise": true,
              "control_services": false,
              "peers": ["192.168.42.1:7447"] },
  "relay": { "enabled": true, "fanout": "shm",
             "direct_fallback": true },
  "history": { "patterns": [], "depth": 64, "ttl_ms": 60000,
               "max_bytes_per_topic": 67108864 }
}
```

跨设备全走路由的最小部署（设备 B 侧，配合 §9.5；设备 A 侧 router 类似，peers 填对端地址）：

```json
{
  "node": { "name": "yymw-router" },
  "net": { "tcp_listen": "0.0.0.0:7447" },
  "node_role": { "router": true, "system_id": "dev-b" },
  "discovery": { "scope": "local" },
  "router": { "enabled": true, "advertise": true,
              "control_services": false,
              "peers": ["192.168.42.1:7447"] },
  "relay": { "enabled": true, "fanout": "shm" },
  "history": { "patterns": [] }
}
```

**无 router 部署形态**：不部署 router 进程（或 `router.advertise=false`）时，业务节点行为与引入 router 前完全一致——`relay.direct_fallback`（默认 true）保证订阅直连 publisher 的原有自动建连路径不受影响；router 可见性是 SUB 抑制/单入口收敛的唯一开关（§18.2），router 不可见即自动退化为全直连 mesh。

### 18.7 路由链（router.peers 静态互联）

跨设备全走路由的部署形态（配合 §9.5 `discovery.scope=local`）：每台设备一个 router，业务节点只认本机，**router 之间经 `router.peers` 静态互联**（持久重连，对端重启自动恢复，不依赖 beacon 发现）：

```
设备 A：PA → RA ──静态互联── RB ← SB 设备 B
```

数据面机制（全部复用 §18.3 固定 relay，无新增转发组件）：

- **SUB 沿链传播**：下游 router 对上游是普通"异系统 peer"——SB 的 SUB 在 RB 聚合后向异系统对端（RA）转发，RA 登记进聚合集后向本系统匹配的 publisher 下发聚合 SUB，数据沿 SUB 树回流；
- **回声防护**：上游传播排除来源对端（`origin`），链上无 SUB 回声；数据面 `(src_uuid, seq)` 透传 + DedupWindow 吸收链/直连并行期重复；
- **差集语义**：聚合集按 pattern 计数（`patternRemoteCount`），SUB 仅在兴趣 0→1 时向上游传播、UNSUB 仅在 N→0 时撤回（修复多订阅者部分退订误撤上游的问题）；
- **publisher 接入**：scope=local 下 publisher 经注册表兴趣匹配（本机 pub × router 槽内聚合订阅集）拨号 router；router 在 publisher 建连时按其注册表 pub 过滤后重放聚合 SUB（仅 scope=local 启用，经典部署路径不变）；
- 同机 publisher ↔ 同机 subscriber 的直连（SHM 零拷贝）不受影响——业务节点 SUB 仅对**异系统**对端收敛，同机直发照旧。

约束：

- `router.peers` 建议链式/星型部署，**避免静态成环**（环上 SUB 双向传播虽由 origin 排除 + 去重兜底不产生风暴，但浪费带宽）；
- 数据经 N 级 router 链逐跳拷贝转发，端到端时延与带宽随链深线性增长，视频等大流量场景链深应尽量短；
- 跨设备可用性 100% 绑定 router 链：任一中间 router 挂掉，其后所有设备的跨设备数据中断（同机不受影响），恢复依赖持久重连自动收敛；
- HistoryStore 只备份流经本 router 的数据，跨链回看查询仅覆盖本段。

---
