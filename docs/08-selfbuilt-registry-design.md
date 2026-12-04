# 08 详细设计：本机注册表 + 自研 SHM + 稳定网络后端

> 状态：**设计稿（部分已实现）**。早期可行性分析稿已删除（见 git）；本文是实现依据。
> 现状对齐：稳定网络后端已落地为 **nng 后端**（`src/backend/nng/`，`YYMW_TRANSPORT=nng` 编译期单选），
> 发现/掉线（beacon + lease）与崩溃回收（holder-PID 探活）已在 yymw 内实现；配置格式见
> [`09-standard-config.md`](09-standard-config.md)。本文的「本机注册表 + 混合投递」为后续 SHM 面规划。
> 目标：在不改 `Middleware/Publisher/Subscriber` 对外 API、不删除 zenoh 后端的前提下，补齐本机无中心发现、崩溃安全的引用计数、跨机传输、ACL/QoS、混合投递。

---

## 0. 术语与范围

| 术语 | 含义 |
| --- | --- |
| 系统（system） | 一个 OS 实例 / IPC 命名空间。Linux 主机、Android 实例、QNX 节点、Windows 会话各算一个系统；同 SoC 的 Android+Linux **不算**同一个系统 |
| 节点（node） | 一个 `yymw::Middleware` 实例，通常对应一个进程；`Config.uuid` 为其身份 |
| 注册表（Registry） | 全系统唯一的一段固定布局共享内存，存放节点表、声明表、SHM 持有表 |
| 声明（Declaration） | 节点对外公布的 PUB/SUB/RPC_SERVER/RPC_CLIENT 意图 |
| 本地 / 远端 | 订阅者与发布者在同一个系统 / 不同系统；判定依据为注册表的 `scope` 字段，不是 IP |
| 远端 | 始终走网络，收到字节拷贝；**描述符不上网络**（与 `docs/02` §6 的旧双发模型不同） |

新模块以 `HybridBackend` 命名，实现 `IBackendManager`（`include/yymw/backend.h:33-65`），通过 `Middleware(std::unique_ptr<IBackendManager>)` 或 `MiddlewareFactory::get_or_create(name, backend)` 注入。

---

## 1. 总体架构与进程模型

```
                        ┌──────────── 系统 A ────────────┐
 进程 P1 ─┐              │  Registry(SHM)                  │
 进程 P2 ─┼─ attach ────▶│  NodeSlot[] / DeclSlot[]        │◀── attach ─ 进程 P3
 进程 P4 ─┘              │  HoldSlot[]  + 本地 mailbox     │
                         └───┬───────────────────────┬────┘
                             │ 本地 SUB 集合           │ 远端 SUB 集合
                             ▼                       ▼
                   DeliverPlanner ──SHM 描述符──▶ 本地订阅者
                             │
                             └──网络帧──▶ NetBackend ──TCP(3 通道)──▶ 系统 B
                                                                      │
                                                            系统 B 的 NetBackend
                                                                      │
                                                            本地 DeliverPlanner
                                                                      │
                                                              系统 B 订阅者
```

两种部署形态：

- **每进程自带 NetBackend（推荐起步）**：连接数 `O(本机进程数 × 对端进程数)`；局域网节点数为个位数到十几时足够，故障隔离好。
- **每系统一个 net agent（可选优化）**：本机所有 yymw 进程通过注册表/inproc 把远端帧交给 agent，由 agent 做每对端单连接与统一 ACL/QoS；连接数降为 `O(系统数²)`，但 agent 是多进程单点。设计为可插拔，不在 P0～P2 实现。

---

## 2. 注册表布局

### 2.1 段创建与定位

| 平台 | 定位方式 | 备注 |
| --- | --- | --- |
| Linux | `/dev/shm/yymw_reg_<uid>`，`shm_open(O_CREAT\|O_EXCL, 0600)` | 与现有 `PosixProvider` 一致；reaper 兜底 |
| QNX | `/dev/shmem/yymw_reg_<uid>` | 名字 attach；pid 复用需 `boot_id + start_ticks` 判定 |
| Android | 同 uid：`memfd` + 部署期约定的 locator 文件/abstract socket 换 fd；跨 uid：由 system uid 服务提供 fd（`SCM_RIGHTS`） | bionic 无可靠 `shm_open`（README §1）；SELinux 规则需随部署给出 |
| Windows | `CreateFileMapping("Local\\yymw_reg_<uid>")`；服务跨会话用 `Global\\` + `SeCreateGlobalPrivilege` | 无 fd 通道，按名字 attach |

首个进程 `O_CREAT|O_EXCL` 成功后初始化头部并把 `init_state` 从 `INITIALIZING` 置 `READY`（release 语义）；竞争失败的进程 attach 后自旋等 `READY`（超时 1 s 报 `kRegistryInitTimeout`）。检测到残段（owner 已死且 magic/version 不匹配）时由竞争胜者 unlink 重建。

### 2.2 内存布局（固定容量，无扩容）

```
offset 0        RegistryHeader            256 B
offset 256      NodeSlot[128]             128 × 1024 B  = 128 KiB
offset 128 KiB  DeclSlot[4096]            4096 × 128 B  = 512 KiB
offset 640 KiB  HoldSlot[2048]            2048 × 64 B   = 128 KiB
                ─────────────────────────────────────────────────
                                                        约 768 KiB
```

`RegistryHeader`（对齐 64 B）：

| 字段 | 类型 | 用途 |
| --- | --- | --- |
| `magic/version/header_size` | u32/u16/u16 | `YRG1`，前向兼容 |
| `init_state` | atomic<u32> | `INITIALIZING / READY / INVALID` |
| `table_epoch` | atomic<u64> | 节点增删时递增，读者据此重新扫描 |
| `owner_pid/owner_uid/boot_id[16]/owner_start_ticks` | u64/u64/bytes/u64 | 残段判定，禁止只看 pid |
| `heartbeat_ms / lease_ms / reaper_scan_ms` | u32 ×3 | 默认 200 / 2000 / 500 |
| `node_count / decl_capacity / hold_capacity` | u32 ×3 | 与编译期布局校验 |
| `next_decl / next_hold` | atomic<u64> | 声明/持有记录的无锁 bump 分配 |
| `header_crc32` | u32 | 仅覆盖静态头部，防误 attach |
| `reserved` | bytes | 64 B 对齐 |

`NodeSlot`（1024 B）：

| 字段 | 用途 |
| --- | --- |
| `state` atomic<u32> | `FREE / CLAIMING / ACTIVE / LEAVING / DEAD` |
| `seq` atomic<u64> | seqlock：更新前置奇数、完成后置偶数 |
| `node_id[16]` / `pid` / `uid` / `boot_id[16]` / `start_ticks` | 身份与 pid 复用判定 |
| `heartbeat_boottime` / `lease_deadline` | lease 检测（Android 用 `CLOCK_BOOTTIME`） |
| `caps` / `shm_protocols` / `max_segment` / `alignment` | 能力协商（对应 `docs/01` §5 的能力通告） |
| `fd_locator[96]` | fd 通道地址（抽象 socket 名可含 `\0`，用长度字段） |
| `net_endpoints[4][96]` / `net_endpoint_count` | 该节点的数据监听端点（含端口） |
| `decl_head` atomic<u32> / `decl_epoch` atomic<u64> | 声明链最新头与版本 |
| `mailbox[96]` | 本地事件通知地址（AF_UNIX 数据报） |
| `token_hash[32]` | 本地凭据哈希（不存明文） |

`DeclSlot`（128 B）：`state(ACTIVE/OBSOLETE)`、`type(PUB/SUB/RPC_SERVER/RPC_CLIENT)`、`node_index`、`decl_seq`、`prev_index`、`topic_hash(u64)`、`topic_name[64]`、`qos_class`、`reliability`、`scope(LOCAL/REMOTE)`、`flags(retained/durable)`、`expire_boottime`、`reserved`。

`HoldSlot`（64 B）：`state`、`node_index`、`segment_lo/hi`、`generation`、`chunk_index`、`hold_kind(SEGMENT/SLOT)`、`crc`。每次本地 attach 成功登记一条；节点 lease 过期后由 reaper 代为 release。

### 2.3 读写协议（无进程共享锁）

1. **注册**：CAS `FREE→CLAIMING`，写满字段，最后 `store(state=ACTIVE, release)`；同时 `table_epoch++`。
2. **声明更新**：`next_decl.fetch_add(n)` 拿到连续记录 → 写 `prev_index/topic/...` → `store(decl_head)` 并 `decl_epoch++`。期间 `seq` 为奇数。
3. **声明读取**：快照 `(seq, decl_head, decl_epoch)`，沿 `prev` 链读到 `decl_epoch` 变化或链尾；若 `seq` 为奇数或与快照不符则重试（最多 3 次，之后回退重新扫 `table_epoch`）。
4. **撤销/退出**：`state=LEAVING` → 广播 mailbox → 宽限 `2 × heartbeat_ms` → 标记其声明 OBSOLETE、释放其 HoldSlot → `state=FREE`、`table_epoch++`。
5. **事件**：声明/节点变化写完后向所有 ACTIVE 节点的 `mailbox` 发一个 16 B 数据报 `{table_epoch, node_index, decl_epoch}`；`poll_ms=100` 的定时扫描作为兜底（避免丢事件导致状态停滞）。不用进程共享 mutex/futex（bionic/QNX 差异）。
6. **reaper**：每 500 ms 扫描 ACTIVE 节点：`heartbeat_boottime` 超时且 `pid/boot_id/start_ticks` 校验失败、连续 3 轮 refcount 不变 → CAS `ACTIVE→DEAD`，执行 §2.4 清理。多个节点同时 reap 是安全的（CAS 胜者唯一）。

### 2.4 崩溃清理（顺带修复 `docs/02` §8.2 的遗留问题）

```
node lease 过期
  ├─ 遍历 HoldSlot[node_index] → yyshm::release(desc, generation)
  │     └─ refcount==0 → 最后持有者 unlink/munmap（沿用现有 ShmHeader 逻辑）
  ├─ 标记该节点所有 DeclSlot 为 OBSOLETE
  ├─ 若该节点是某 SHM 段的 owner_pid → 标记段 DEAD 并尝试回收
  └─ table_epoch++，通知其余节点重扫订阅表
```

`HoldSlot` 满时有界退化：置 `HoldSlot.overflow` 标志并计数，回退到现有 `docs/02` §8.2 的 orphan reaper 行为；不静默丢失。

---

## 3. 共享内存数据面（复用现有 `yyshm`）

不改 `include/yyshm/*` 的对外语义，直接使用：

- `ShmHeader`（`refcount.h:20-63`）：lock-free `atomic<u64>` + generation + state；
- `PooledProvider/PooledAttacher`（`pool_shm.cpp`）：slot CAS、generation 防 ABA、reaper；
- `Descriptor` / `Envelope`（`descriptor.h:35-61`、`envelope.h`）：定长、trivially copyable；
- `FdChannel`（`fd_channel.h`）：`SCM_RIGHTS` + `SO_PEERCRED`，新增 token 校验（§6）。

**与旧 External 模式的关键差异**：描述符**只在本系统内传递**，不再经网络发给远端订阅者。这同时解决了 `docs/07` 的 C5（段 key 经网络泄露）问题。

### 3.1 一次发布的本地路径

```
pub.publish(data, size)
  → ACL 检查（topic, 本节点身份）
  → planner.snapshot(topic)           // 从注册表声明表拿订阅者集合
  → local 非空 && size >= threshold:
        buf = provider.allocate(size) // borrow 路径共用
        写数据 → 构造 Descriptor（含 msg_id = node_id + seq）
        对每个本地 SUB：
            retain(segment/slot) 一次 → 登记 HoldSlot
            投递 descriptor 到其 mailbox
  → remote 非空：见 §5
  → 任何 attach 失败：本地回退 InlineCopy；远端仍走网络
```

订阅端收到描述符后 `Attacher.attach()` → 校验 magic/version/generation/length → 回调 `Message` → 析构 `release()` → 清理对应 HoldSlot。异步消费时由 `Message` 持有引用，语义与现有 `docs/02` §5 一致。

---

## 4. 网络帧协议

### 4.1 传输通道

每个对端 **3 条 TCP 连接**（对应 `INetTransport` 的 3 个逻辑通道，默认基于 NNG）：

| 通道 | 承载 | 可靠性 | 策略 |
| --- | --- | --- | --- |
| control | HELLO / DECL_SYNC / ACK / RPC / 心跳 | reliable | 最高优先级，小帧，有限重传 |
| realtime | 视频帧、状态快照 | best-effort | `deadline_ms` 过期即丢，不重传 |
| bulk | 大文件、非实时数据 | reliable | 分片 + ACK 窗口 + 令牌桶限速 |

分连接是**严格优先级的前提**：单条 TCP 上的队头阻塞会让 control 被 bulk 卡住。

### 4.2 帧头（固定 80 B，网络字节序）

| 偏移 | 字段 | 说明 |
| --- | --- | --- |
| 0 | `magic[4]` / `version` / `type` / `flags` | `YYMW1`；type 见下表 |
| 8 | `src_node[16]` | 发布节点 UUID |
| 24 | `msg_seq` u64 | 每节点单调递增 |
| 32 | `topic_hash` u64 | FNV-1a 64；名字只在 DECL 中传 |
| 40 | `qos_class` u8 / `reliability` u8 / `reserved[2]` | QoS 标记 |
| 44 | `chunk_index` u32 / `chunk_count` u32 | 分片；非分片为 0/1 |
| 52 | `total_size` u64 / `payload_len` u32 | 原始长度 / 本片长度 |
| 64 | `crc32` u32 | 覆盖 payload；可选关闭 |
| 68 | `reserved[12]` | 对齐与前向兼容 |

帧类型：`HELLO / HELLO_ACK / DECL_SYNC / DECL_RETRACT / HEARTBEAT / BYE / ACL_DENY / INLINE / FRAG / FRAG_ACK / FRAG_ABORT / RPC_REQ / RPC_REPLY / RETAINED_SNAPSHOT`。

### 4.3 连接状态机

```
DISCONNECTED ─ listen(被动) / connect(主动) ─▶ CONNECTING
     ▲                                            │ TCP established
     │                                            ▼
     └──── DRAINING ◀── BYE / lease 超时 ◀── ESTABLISHED
                          ▲                       ▲
                          └──── backoff 重连 ─────┘
                                    │
                         HANDSHAKE → SYNCING（HELLO/HELLO_ACK/DECL_SYNC）
```

- 主动方退避：0.5 s → 1 s → 2 s → 4 s → 8 s（上限），收到 beacon 或端点变更立即重试；
- `HELLO` 携带 `node_id/version/caps/token 的 HMAC/监听端点列表/表 epoch`；
- `SYNCING` 阶段双方互发**全量声明**，之后增量 `DECL_SYNC/DECL_RETRACT`；
- `HEARTBEAT` 1 s，连续 5 s 无心跳关闭连接并回调上层"节点失联"；
- 建链后才允许发数据帧，**彻底避开 pico 式"先于链路创建的 subscriber 收不到声明"问题**。

### 4.4 迟到订阅者与 retained

- 每个 PUB 节点在内存中维护 `retained[topic_hash] = 最新一条 INLINE/完整帧`，生命周期受 `QoS.retained` 与容量上限控制；
- `DECL_SYNC` 发现新 SUB 后，若该 topic 开启 retained，主动发 `RETAINED_SNAPSHOT`；
- 默认 **不补发历史帧**，文档中明确声明为有限语义。

### 4.5 分片与重组

复用 `include/yymw/chunked_reassembler.h` 的状态机，扩展为**按 `(src_node, peer)` 独立上下文**：

- 阈值：`Config.chunked.threshold` 保留默认 2048（兼容旧配置），但网络后端实际建议 64 KiB；
- 分片大小：TCP 用 64 KiB；若换 UDP 候选实现按 1200 B + PMTU；
- 每片独立 CRC；接收窗口默认 16 片；`FRAG_ACK` 窗口确认；
- 超时（`deadline_ms`，视频默认 100 ms）或 `FRAG_ABORT` → 丢弃整帧并计数；
- 单帧最大字节数硬限制（默认 512 MiB）与总重组内存上限，防止恶意 `total_size` 打爆内存；
- 重组完成后输出完整字节，再进入本地 `DeliverPlanner`（远端帧在本系统内仍可用 SHM 转交本地 SUB）。

### 4.6 RPC

- `RPC_REQ{service_hash, call_id, timeout_ms, payload}` 走 control 通道；
- `RPC_REPLY{call_id, status, payload}`；客户端按 `call_id` 匹配（复用现有 `call_async` 的回调模型）；
- 断链/超时返回明确错误（现有 `call()` 返回 `std::string`，约定错误以 `{"error":...}` 形式返回；后续可加带 status 的重载，不破坏现有签名）；
- 服务端发现 `service_hash` 无本地 handler 时回 `ACL_DENY/NOT_FOUND`，不做转发。

---

## 5. 混合投递决策（核心算法）

```
publish(topic, payload, qos):
    decls = registry.snapshot(topic, type=SUB, epoch_stable=true)
    local  = {d in decls | d.scope == LOCAL && allowed(d) && d.shm_capable}
    remote = {d in decls | d.scope == REMOTE && allowed(d)}

    if local.empty && remote.empty: return false

    if size >= cfg.shm.threshold && !local.empty:
        buf  = shm_provider.allocate(size)      // 一次写
        desc = make_descriptor(buf, msg_id)
        for d in local:
            hold_track(d.node_index, desc)      // 登记 HoldSlot
            mailbox_send(d.node_index, desc)    // 零拷贝投递
        local_mode = SHM
    else:
        local_mode = INLINE

    if !remote.empty:
        // 一次序列化，按 qos_class 选择通道；同 QoS 的多个远端共享一份
        net.send(INLINE/FRAG, payload, msg_id, qos,
                 peers = unique(remote.node_index))
```

不变量：

1. `msg_id = (src_node[16], msg_seq)` 在 SHM 描述符与网络帧中**相同**，复用 `docs/02` §6 的 LRU 去重窗口；
2. 同一 `(src_node, topic)` 的 `msg_seq` 单调递增；本地与远端分别按序投递，不要求跨两种媒介全局同步；
3. 本地 SUB 的 SHM 引用在 descriptor 投递前登记 HoldSlot，避免"已发但未记账"的崩溃窗口；
4. 远端 SUB 永不在本系统重试 SHM attach；跨系统共享内存只能走 `docs/03` 的 Custom Provider（此时把该 SUB 标为 `scope=LOCAL_SHM_CROSSOS`，走 provider 注入路径）。

示例：1 个发布者 + 本地 SUB1 + 远端 SUB2，1 MB 帧 ×100 → 本地 100/100 `shm=yes`，远端 100/100 字节一致，`dup=0`，发布端只做 1 次段写入 + 1 次网络序列化。

---

## 6. ACL 与 QoS 落地

### 6.1 配置模型（新增，不覆盖现有 `Config`）

```cpp
enum class SecurityMode { AllowAll, Whitelist, Blacklist };
enum class QoSClass { Control = 0, Realtime = 1, Bulk = 2 };

struct SecurityConfig {
    SecurityMode mode = SecurityMode::AllowAll;
    std::string  token;                 // 部署期带外分发
    std::vector<Rule> rules;            // {id_pattern, uid, topic_pattern,
                                        //  direction, scope, allow}
};

struct QosPolicy {
    QoSClass    cls = QoSClass::Bulk;
    Reliability reliability = Reliability::BestEffort;
    uint32_t    deadline_ms = 0;        // 0 = 不设时限
    uint64_t    rate_limit_bps = 0;     // 0 = 不限
    bool        retained = false;
    uint32_t    max_retries = 0;
};

struct HybridConfig {
    RegistryConfig registry;            // 名称/容量/心跳/lease/轮询
    NetConfig      net;                 // listen/connect/beacon/iface/transport
    SecurityConfig security;
    QosPolicy      default_qos;
};
```

`HybridConfig` 通过 `HybridBackend` 构造函数传入，避免改动 `Config` 布局；`Config.shm`、`Config.chunked`、`Config.uuid` 继续复用。

### 6.2 强制点（回答"rogue 怎么绕"）

| 层 | 强制点 | 能挡住 | 挡不住 |
| --- | --- | --- | --- |
| L1 本机应用 | `create_publisher/subscriber/rpc` 入口按 rules 校验（`docs/07` M-4） | 误配置的自家程序 | 不用 yymw 的同 uid 程序 |
| L2 注册表 | 节点注册校验 token hash + uid；声明写入校验 topic 权限 | 伪造远端声明 | 直接读 SHM |
| L3 fd 通道 | 在现有 `SO_PEERCRED` 之上加 token 质询 + `(segment,generation)` 级 ACL | 同 uid 猜 key 请求 fd | 已持有 fd 的进程 |
| L4 网络 | HELLO 做 HMAC 身份校验；DECL_SYNC 逐条校验 topic 权限；`ACL_DENY` 显式回包 | 未授权远端节点 | 拿到合法 token 的节点 |
| L5 OS | uid 隔离 + SELinux / Windows DACL | 同 uid rogue | root / 内核攻击者 |

> 与 `docs/07` 结论一致：应用层 ACL 不是 OS 安全边界；重要场景在 L4 上 mTLS。

### 6.3 QoS 与帧调度的对应

- `Control`：reliable + ACK + 最多 3 次重传，独立连接，不受 bulk 排队影响；
- `Realtime`：best-effort + deadline + 队列满时丢最旧帧（视频帧宁可丢整帧不延迟）；
- `Bulk`：reliable + 分片 + 窗口 ACK + 令牌桶，允许长时延；
- `retained` 只影响迟到订阅者快照，不改变正常发送顺序。

---

## 7. 平台落地要点

| 平台 | 注册表 | 心跳时钟 | fd / 事件 | 特别说明 |
| --- | --- | --- | --- | --- |
| Linux | POSIX shm `/dev/shm` | `CLOCK_BOOTTIME` | name 优先，fd 备选 | Linux 原 `NativeShmStrategy` 可继续由 zenoh 后端使用 |
| Android | memfd + locator/fd | `CLOCK_BOOTTIME`（深睡不误判） | `AF_UNIX + SCM_RIGHTS` | 跨 uid 需 system uid 服务与 SELinux；同 uid 先落地 |
| QNX | `/dev/shmem` | `CLOCK_MONOTONIC`（工具链确认） | name 优先 | 收敛 `docs/02` §8.2 的 orphan reaper 到统一 lease 清理 |
| Windows | `CreateFileMapping` | `GetTickCount64` | 无 fd，按名字 attach | `Global\` 需特权；默认 `Local\` 仅当前会话 |

---

## 8. 故障与处理

| 故障 | 检测 | 处理 |
| --- | --- | --- |
| 注册表 attach 失败 / 残段 | magic/version/CRC + owner 三元组校验 | 重建新 epoch；仍失败则退化为"单进程模式"并告警 |
| 节点崩溃 | lease 超时 + 连续 3 轮 refcount 不变 | CAS 置 DEAD → HoldSlot 代释放 → 声明失效 → 广播事件 |
| 发布端崩溃 | owner_pid 失效 | 段标 DEAD、retained 标 stale；订阅端收到 EOS |
| 订阅端崩溃 | 其 HoldSlot 未释放 | reaper 代 release，refcount 归零后回池 |
| 网络断链 | heartbeat 5 s 超时 | 丢弃 best-effort 队列；reliable 队列有界缓存；重连后 DECL_SYNC |
| 声明并发变更 | `decl_epoch` 不匹配 | 发布前取稳定快照；变更重发；`msg_id` 去重 |
| 分片丢失 | `FRAG_ACK` 缺片 / 超时 | 窗口重传（realtime 直接丢整帧）+ `FRAG_ABORT` |
| 恶意 `total_size` | 超过单帧上限 | 拒绝并关闭连接，计数 |
| 跨机脑裂 | 无全局注册表 | 系统间只保证最终一致，不承诺全局顺序/恰好一次 |

---

## 9. 测试与验收

**单元测试（`ctest`）**：`test_registry_init_race`（多进程同时首启）、`test_lease_expiry`（模拟心跳停滞）、`test_decl_seqlock`（并发声明读写）、`test_hold_reaper`（强杀进程后 refcount 归零）、`test_frame_codec`、`test_reassembler`（丢片/乱序/超时）、`test_acl`、`test_qos_scheduler`。

**多进程集成**：4 进程随机启动顺序 → 互发 pub/sub → `kill -9` 其中一个 → 其余节点在 `lease_ms × 2` 内感知并清理，无 `/dev/shm` 残留、无 fd 泄漏。

**跨机集成**：Linux↔Android 静态端点 → beacon 自动发现 → 晚起 SUB 收到 retained → `tc netem` 注入 1% 丢包测 100 MB 分片重组 → RPC 超时与重连。

**性能基准**：本地 1 发 2 收 100 MB SHM 与 README §8 的 zenoh 基线对比（允许 ±10%）；bulk 满速时 control 通道 RTT ≤ 目标值（建议先定 10 ms @ 局域网）；与旧 zenoh 后端跑同一批 examples 回归。

---

## 10. 文件落点与实施顺序

```
include/yymw/hybrid_config.h          # §6 配置结构
include/yymw/registry_client.h        # 注册表客户端门面
include/yymw/net_transport.h          # INetTransport 抽象
src/registry/
    registry_layout.h                 # §2 定长布局 + static_assert
    registry_client.cpp               # 创建/attach/注册/声明/扫描
    registry_reaper.cpp               # lease 检测 + HoldSlot 清理
    local_mailbox.cpp                 # AF_UNIX 事件通知
src/backend/hybrid/
    hybrid_backend.{h,cpp}            # IBackendManager
    delivery_planner.{h,cpp}          # §5
    net_backend.{h,cpp}               # 连接管理 + DECL 同步
    net_frame.{h,cpp}                 # §4.2 编解码
    net_connection.{h,cpp}            # §4.3 状态机
    qos_scheduler.{h,cpp}             # §4.1/§6.3
    acl.{h,cpp}                       # §6.2
    hybrid_publisher.cpp / hybrid_subscriber.cpp
    hybrid_rpc_server.cpp / hybrid_rpc_client.cpp
    transport/nng_transport.cpp       # 默认 INetTransport 实现
tests/                                 # §9 新增用例
examples/hybrid_pub.cpp / hybrid_sub.cpp
```

CMake：`YYMW_BUILD_HYBRID_BACKEND`（默认 OFF）、`YYMW_TRANSPORT=nng`（编译期单选后端，nng 编进 core）。先做 `YYMW_SHM_ONLY` 风格的 P0 验证，避免一开始被网络库跨平台问题阻塞。

实施顺序：P0 注册表 + 本地零拷贝 → P1 网络帧/RPC → P2 beacon/DECL 同步 → P3 混合投递 → P4 分片/QoS/ACL → P5 平台收口。每阶段必须跑通对应验收项再进入下一阶段。
