# yymw 优化功能详细设计

> 生成日期：2026-12-04  
> 依据文档：`docs/OPTIMIZATION_BACKLOG.md`  
> 适用分支：`backend-selfbuilt`（自研 core 后端）  
> 文档性质：详细设计，供实现与评审使用。  
> **实现状态（2026-12-04）**：同机零配置 topic 自动建连已落地——实现为注册表槽 v2
>（pub/sub 主题内联）+ CoreBackend 周期扫描建连（原 §3.7 同机加速视图已实现并从本文
> 删除，见 `docs/DESIGN.md` §9.2 与 `tests/test_pubsub_registry_e2e.cpp`）；静态连接
> 持久重连（drop_peer 退避重拨）已落地。**跨机 M1 已落地（2026-12-04）**：beacon v2
>（主题内联 + 周期重发）、无状态 MatchPlanner（按 key 建连 + uuid 小者发起 + 匹配回发）、
> MSG_BYE 优雅退出、RPC 服务名纳入通告——见 `tests/test_topic_directory_e2e.cpp`（三节点
> 零 IP：A pub / B sub 自动建连、C 无关不建连、A 退出后 B 感知掉线、A2 重启自动重建）。
> 剩余未编码：relay 聚合 / 选举 / router（M3~M5）。  
> 关联文档：`docs/DESIGN.md`（总体设计）、`docs/OPTIMIZATION_BACKLOG.md`（项目清单）

---

## 0. 设计原则

1. **默认零配置**：局域网内应用只声明 pub/sub key，不配置对端 IP；中心节点、转发节点均由协议自动发现与选举。
2. **配置可覆盖**：固定拓扑、车机量产、测试环境可以通过配置锁定 uuid、端点、角色、优先级、ACL。
3. **连接是节点级，key 决定连接对象**：不会为每个 topic 建一条 TCP；key 只决定“和谁建连、给谁发聚合订阅”。
4. **逻辑全局表，物理多副本**：不引入中心数据库；目录信息在每个节点保存最终一致副本。
5. **大数据优先 SHM**：同机、同系统内优先共享内存描述符扇出；跨系统尽量单 TCP 入口，由接收系统 relay 完成本地 SHM 转发。
6. **故障自动收敛**：relay 首个启动者优先，崩溃后确定性选举接管；网络分区合并后以 epoch 裁决，避免长期脑裂。
7. **兼容迁移**：beacon/frame 协议显式版本化；旧节点不失联，新能力需要新节点共同启用。

---

## 1. 总体架构

```text
应用层
  ├─ Publisher / Subscriber / RpcClient / RpcServer
  └─ Middleware (libyymw/include/yymw/middleware.h)
        │
        ▼
CoreBackend (libyymw/src/backend/core/core_backend.cpp)
  ├─ NodeContext                    节点身份：uuid / host_id(system_id) / caps
  ├─ DirectoryService               新增（精简版）：beacon 主题通告 + 按 key 匹配建连，无网络目录副本
  ├─ RelayService                   新增：跨系统聚合订阅、系统内 SHM 扇出
  ├─ ElectionService                新增：每系统 relay 选举/租约/epoch
  ├─ TopicRegistry                  扩展：本机发布表 + 每对端出站订阅视图
  ├─ Router                         扩展：relay 数据面扇出 hook
  ├─ DiscoveryManager               扩展：v2 beacon 携带目录摘要
  ├─ TcpTransport / DatagramTransport
  ├─ ShmPlane / ShmGlobalRegistry
  ├─ AclEngine / CallbackExecutor / RpcDispatcher
  └─ frame_codec                    扩展：DIR_*、RELAY_* 控制帧
```

数据面不变式：

- 跨系统大数据仍走 `MSG_DATA`，`payload = src_uuid16 | user bytes`，端到端用 `(src_uuid, seq)` 去重。
- relay 收到 `MSG_DATA` 后，对本系统订阅者复用 `MSG_SHM_DATA` 描述符扇出；不修改原始数据格式。
- 控制面新增目录/选举/relay 声明消息，均显式小端序列化，禁止裸结构体上线。

---

## 2. 统一数据模型

> **方案简化（2026-12-04 第二轮评估，§3.0）**：不维护持久网络目录副本。NodeRecord/
> 主题集合仅内存态，数据源即 beacon 本身（自包含 + 周期重发）；本节的 LWW/digest/
> 容量裁决仅 RelayClaim 选举（OPT-04）沿用。

### 2.1 节点身份与系统身份

现有 `NodeContext` 已提供：

- `uuid_hex`：节点唯一 ID。
- `host_id`：默认取 `YYMW_HOST_ID` → boot_id → machine-id；同机多进程 SHM 域。
- `name/caps/pid/tcp_port/udp_port`。

新增概念：

| 概念 | 来源 | 说明 |
|---|---|---|
| `system_id` | `node_role.system_id`，缺省 = `host_id` | 代表一个 OS/域；relay 按 `system_id` 选举 |
| `incarnation` | 进程启动时生成的单调代次 | 节点重启后旧目录记录失效 |
| `kCapRelay/kCapDirectory/kCapRouter/kCapTopicV2` | `caps` 新位 | 声明节点能力，老节点忽略未知位 |

能力位建议：

```cpp
constexpr std::uint32_t kCapRelay     = 1u << 3;  // 可承担系统 relay
constexpr std::uint32_t kCapDirectory = 1u << 4;  // 运行 LAN 目录服务
constexpr std::uint32_t kCapRouter    = 1u << 5;  // router 进程
constexpr std::uint32_t kCapTopicV2   = 1u << 6;  // 支持 v2 beacon/topic 目录
```

### 2.2 TopicDirectory 表

每个节点维护一份逻辑全局表：

```cpp
struct NodeRecord {
    std::string node_id;          // uuid hex
    std::uint64_t incarnation;    // 进程启动代次
    std::string name;
    std::string system_id;        // 默认 host_id
    std::string ctrl_ip;          // 从 beacon 源地址学习
    std::uint16_t ctrl_port = 0;  // TCP 控面端口
    std::uint16_t udp_port = 0;
    std::uint32_t caps = 0;
    std::vector<std::string> pub_topics;   // 本节点发布的具体 topic
    std::vector<std::string> sub_patterns; // 本节点订阅 pattern，可含 * / ** / #
    std::uint32_t topics_version = 0;      // topic 集合版本
    std::uint64_t topic_digest = 0;        // 排序后 topic 字符串 FNV-1a64
    std::uint64_t prefix_digest = 0;       // 前两级 segment 的 FNV-1a64，用于通配粗筛
    std::uint64_t last_seen_ms = 0;
    std::uint64_t lease_deadline_ms = 0;
    bool leaving = false;
};
```

派生索引（只加速，不额外存权威数据）：

```cpp
// system_id -> 当前 relay claim
struct RelayClaim {
    std::string system_id;
    std::string node_id;
    std::uint64_t epoch = 0;        // 单调递增，故障切换 +1
    int priority = 0;               // 配置 priority，首个启动者默认最高
    std::uint64_t start_ts = 0;     // 进程启动时间戳，用于“先启动者优先”
    std::uint64_t lease_deadline = 0;
    std::uint32_t caps = 0;
};

// 查询用索引：pattern/topic -> node_id 集合；匹配时必须回到 NodeRecord 用 TopicMatcher 精确判断
```

容量与淘汰：

- `directory.max_nodes` 默认 256；`directory.max_topics_per_node` 默认 256。
- 超过容量按 `last_seen_ms` LRU 淘汰普通节点记录；`RelayClaim` 单独小表，不参与 LRU。
- 发布/订阅集合过大时 beacon 只带 digest 粗筛，连接后靠既有 SUB 重放自组织（无表同步，§3.0.1）。

### 2.3 版本与冲突裁决

节点记录 LWW：

```text
new > old  iff
  (new.incarnation, new.topics_version, new.node_id)
    > (old.incarnation, old.topics_version, old.node_id)   // 字典序
```

Relay claim 裁决：

```text
winner = max by (epoch 降序, priority 降序, start_ts 升序, node_id 升序)
```

- 同一 `system_id` 任意时刻只允许一个活跃 relay。
- 网络分区恢复后 epoch 高者胜；同 epoch 不可能由两个合法候选产生（epoch 由观察旧 claim 过期后 +1 生成）。

---

## 3. OPT-01：零配置局域网自动建连

### 3.0 全局节点表同步思路评估（2026-12-04 第一轮评审；副本同步部分已被 §3.0.1 第二轮评估简化，机制性结论仍有效）

**思路**：维护一份全局节点数据——除了本地设备的节点，也在握手之后把网络节点的数据
同步过来；两个设备上各自保有一份"与当前设备有关联的节点和主题信息"副本；任何节点
启动时先读取全局节点信息、更新自己的信息，再利用组播 + 已维护的全局节点表快速恢复
连接。

**结论：可行**，与本章 DirectoryService 设计同构，四个要点映射如下：

| 思路要点 | 对应设计 | 评估 |
|---|---|---|
| 一份全局节点数据（本地 + 网络节点） | DirectoryTable 每设备副本（§2.2；逻辑全局表、物理多副本，§0.4） | 可行。跨设备没有共享内存载体，副本只能经网络同步获得，最终一致即可 |
| 握手后同步网络节点数据 | ~~DIR_SYNC 副本同步~~ → 第二轮简化：beacon 自包含 + 周期重发替代副本同步 | 可行。无状态匹配，无需合并裁决 |
| 节点启动先读全局表、更新自己 | 同机路径已实现（注册表槽 v2 扫描）；跨机 = 无状态匹配 beacon 通告 | 可行。注意关键点 c（旧记录防呆） |
| 组播 + 全局表快速恢复连接 | beacon v2 内联主题（§3.3）→ MatchPlanner replan（§3.5）→ 定向单播建连 | 可行。比"发现即建连"精准（无关节点不建连），比纯等租约快 |

**必须补充进设计的四个关键点**：

a. **副本一致性边界**：跨设备无共享内存，"全局表"的权威形态就是各设备本地副本的
   收敛结果；不追求强一致，分区合并后按 LWW 收敛，网络分区期间各自可用（最终一致）。
b. **重启后旧端点失效问题（快速恢复的核心矛盾）**：默认临时端口下，对端副本里"我"
   的旧记录端口已失效，**对端拿旧地址回连不可行**。快速恢复依赖两条互补路径：
   - 端口漂移（默认）：重启节点组播 beacon（内联主题）→ 各对端副本 replan → 即刻
     定向建连。时延 ≈ 1 个 beacon 周期 + 握手（约 1~2s），与重启间隔长短无关；
   - 端口稳定（配置固定 `tcp_listen`）：副本旧记录端点持续有效 → 对端收到上线
     beacon 后可直接按记录端点回连，省一次主题同步往返，恢复更快。
   实现上两者共用 replan：副本记录命中即 connect，`TcpTransport` 拨号在途 CAS 兜底。
c. **incarnation 防呆**：节点启动读取副本时，若存在"自己"的旧记录（旧 incarnation /
   旧 uuid / 旧端口）必须丢弃并以本进程身份重新登记；对端合并记录同样 incarnation
   高者为新，防止拿崩溃前的陈旧端口反复拨号。
d. **容量与安全**：副本受 `max_nodes` / `max_topics_per_node` 约束（LRU 淘汰）；
   量产环境目录消息配 `directory.hmac_key` 防伪造记录诱发错误建连。

**与已实现同机方案的关系**：兴趣匹配（TopicMatcher）、ACL 过滤、防互拨裁决（uuid
字典序小者发起）、拨号在途 CAS 已在同机路径（注册表槽 v2 + CoreBackend 周期扫描）中
落地并验证；跨机实现仅替换数据源（注册表槽 → beacon 通告），匹配与建连骨架直接复用。

### 3.0.1 第二轮评估（2026-12-04，采纳）：去掉网络路由表维护的简化方案

**提案**：节点启动时除对全局共享路由表（同机注册表）读写外，还向全网组播发布自己的
握手信息（身份 + 主题），并持续订阅该握手频道；已存活节点收到发布信息即做主题关联、
按 key 建连——**不再维护跨设备网络路由表**（目录副本 / gossip 同步 / DIR_* 消息 /
LWW 裁决全部砍掉）。

**结论：采纳**，作为 OPT-01 跨机部分的实现方案。评估要点：

1. **可行性核心：beacon 本身就是数据源，接收侧无状态化**。只要握手通告自包含
   （身份 + 当前完整主题集合）且周期重发，接收方不需要记住任何历史——每收一拍就
   "匹配 → 未连则连"。重复通告/重复建连由既有机制兜底（拨号在途 CAS + HELLO 身份
   去重）。目录副本承载的信息在连接建立后本来就是冗余的：SUB 重放会让对端知道我要
   什么，发布匹配关系在连接内自维护。
2. **对提案的一处必要修正：握手发布不能只在启动时发一次**。组播是 UDP（丢包），
   且对端可能晚于我启动——一次性通告会被永久错过。必须周期重发（复用现有 beacon
   通道与周期，首拍立即发 + 主题变更即时补发）；订阅侧持续在线 ✓。
3. **保留的最小"表"**：DiscoveryManager 既有租约表仅用于判死（掉电/半开连接场景
   TCP 无 FIN，需要 beacon 租约兜底）与去重，**不承载目录语义**。"没有网络路由表
   维护"砍的是目录副本/gossip/DIR_*/LWW，而不是判死租约。
4. **主题超限退化**：beacon 内联字节超限（inline_topic_limit）时只带 digest 粗筛；
   连上后靠既有 SUB 重放自组织订阅关系，**不实现 DIR_SYNC 拉全量**（表同步已砍）。
5. **对端匹配后回发自身通告（可选快路径，2026-12-04 第三轮提案）**：节点收到一条
   *新* 的对端通告且主题匹配时，立即回发一条自己的通告（单播即可），让对端跳过
   "等下一拍 beacon"的延迟。约束：只对"新节点 / 主题版本变化"的通告回发，且每个
   对端每次变更只回发一次（版本号去重），防止 A→B→A 通告风暴；周期 beacon 仍是
   正确性兜底，回发只是加速。
6. **正常退出报文纳入 M1（第三轮提案）**：复用已定义但未实现的 `MSG_BYE`——进程
   主动退出时向已连接对端发一条优雅关闭帧，对端据此清理节点状态且**不计异常掉线**
   指标；崩溃/掉电无 BYE，仍靠 FIN/RST 或租约判死。与同机路径天然一致：注册表槽
   在正常 `close()` 时本就立即注销，BYE 是网络侧的对等语义。
7. **本地 / 网络节点的统一边界**：**匹配与连接语义统一**（同一 TopicMatcher 逻辑、
   同一 ACL 前置过滤、同一 "uuid 小者发起" 防互拨裁决、同一 HELLO/SUB/UNSUB/BYE
   控制帧）；**承载通道不同**（同机 = 共享内存注册表槽扫描 + loopback/UDS，跨机 =
   UDP beacon 通告 + TCP）。共享内存跨不了设备，因此无法也不必在物理层统一；
   应用侧只感知"按 key 建连/断连"这套相同语义。
8. **剪枝推迟**：无目录记录则无法判断"这条连接当初为何建立"，InterestRefCount
   自动剪枝推迟到 relay 聚合订阅（M3+）需要时再做。
9. **代价**：跨机拓扑不可见（`local_nodes` 仅同机）；beacon 伪造只能靠 ACL/HMAC 挡。
   相对收益（删掉副本同步整套机制，实现面缩小一半以上）完全值得。

### 3.1 目标

应用侧最小代码：

```cpp
yymw::Config cfg = yymw::Config::create_default();
cfg.net.tcp_listen = "0.0.0.0:0";     // 只配本端，不配对端
// cfg.net.interfaces = {"192.168.42.129"}; // 多网卡/RNDIS 建议指定本机网卡
mw.initialize(cfg);
mw.enable_discovery();
mw.create_subscriber("camera/#", cb);
mw.create_publisher("camera/front");
```

效果：A(`camera/front`) 与 B(`camera/#`) 自动建连；无关节点 C 不建连。

### 3.2 组件设计

新增 `DirectoryService`（`libyymw/src/backend/core/directory_service.{h,cpp}`）：

| 子组件 | 职责 |
|---|---|
| `LocalTopicSet` | 本节点 pub/sub 集合、版本号、digest、prefix_digest（写入 beacon 与同机注册表槽） |
| `BeaconAnnouncer` | beacon v2 编排：周期发 + 首拍立即发 + 主题变更即时补发（复用 DiscoveryManager 通道） |
| `MatchPlanner` | 收到 beacon → 本地 sub/pub × 通告主题匹配 → 建连决策（**无状态**，不建目录副本） |
| `ConnectPlanner` | 防互拨（uuid 小者发起）、拨号在途去重（TcpTransport CAS 已实现） |
| `AclGuard` | `allow_peer/allow_topic` 前置过滤 |
| 判死/去重 | 复用 DiscoveryManager 既有租约表（不承载目录语义，§3.0.1 要点 3） |

线程模型：

- `DiscoveryManager` recv 线程收到 beacon 后仅做解码与轻量校验，投递到 `DirectoryService` 工作线程；不在 recv 线程做匹配/建连大计算。
- `DirectoryService` 单 worker 线程拥有表与索引；需要建连时调用 `TcpTransport::connect()`（当前实现是非阻塞异步重试，见 `tcp_transport.cpp`）。
- 业务回调仍走 `CallbackExecutor` lane，禁止在 TCP reader 线程直接执行业务逻辑。

### 3.3 beacon v2 设计

保持 magic `"YMD"`，version=2：

```text
u8[3]  magic = "YMD"
u8     version = 2
u8     leave
str    node_id            // uuid hex
str    name
str    system_id          // 默认 host_id
u16    ctrl_port
u16    udp_port
u32    caps               // 含 kCapTopicV2 / kCapRelay / kCapDirectory / kCapRouter
u64    incarnation
u32    topics_version
u64    topic_digest
u64    prefix_digest
u8     topics_inline_flag // 1 = 本 beacon 内含 topic 列表
str[]  pub_topics         // inline 时存在；受 inline_topic_limit 限制
str[]   sub_patterns
str    metadata
```

兼容策略：

- v2 节点默认 `beacon_v1_compat=true`：同时周期发 v1 beacon，保证旧节点仍能按旧逻辑发现身份/端点；v2 beacon 用于目录。
- 全网升级后可设 `beacon_v1_compat=false`，只发 v2。
- v1 节点收到 version=2 直接忽略；v2 节点收到 v1 只登记 legacy 节点，不参与 topic 自动建连。

digest 定义：

```text
topic_digest  = FNV1A64( join("\n", sort(pub_topics + sub_patterns)) )
prefix_digest = FNV1A64( join("\n", sort(unique(first_two_segments(pub_topics))) ) )
```

`prefix_digest` 用于 `camera/#` 这类通配先粗筛，减少误连。

### 3.4 目录消息（已删除）

> 2026-12-04 第二轮评估（§3.0.1）采纳无网络路由表方案：**不引入 DIR_* 消息与目录
> 副本同步**。主题集合随 beacon v2 周期通告（自包含 + 重发），接收侧无状态匹配；
> 主题超限退化为 digest 粗筛 + 连接后 SUB 重放自组织，不实现 DIR_SYNC 拉全量。

### 3.5 匹配建连算法

> 本机发布表已随同机路径实现（`TopicRegistry::add_local_pub / remove_local_pub /
> all_local_pubs`，publisher 引用计数）；跨机 replan 直接复用。

`DirectoryService::on_beacon()` 伪代码（beacon 驱动、无状态，替代原 replan 全表扫描）：

```cpp
void DirectoryService::on_beacon(const BeaconV2& b) {   // 每收一拍通告即评估
    if (b.uuid_hex == self_id_ || !acl_.allow_peer(b.name, b.ctrl_ip)) return;

    // 1) 本地订阅 S × 通告 pub_topics；本地发布 P × 通告 sub_patterns
    //    （与同机路径同一套 TopicMatcher 匹配 + ACL 前置过滤）
    if (!matched_any_interest(b)) return;

    // 2) 建连决策（uuid 小者优先发起，防互拨；对端无监听端口时由有端口方兜底）
    //    重复通告/重复建连：拨号在途 CAS + HELLO 身份去重兜底，无需记录历史
    plan_connect(b.ctrl_ip, b.ctrl_port);

    // 3) relay 特例（M3+）：本节点是某系统 relay 时，对远端 publisher 发聚合订阅
    relay_service_->plan_aggregated_subscriptions(b);

    // 4) 匹配回发快路径（§3.0.1 要点 5）：对"新节点/主题版本变化"的通告，
    //    单播回发自身通告一次（版本号去重，防通告风暴；周期 beacon 仍是兜底）
    announce_self_to(b.ctrl_ip, b.ctrl_port);

    // 5) 静态配置节点不走 beacon（OPT-02：static_nodes / connect_endpoint 直连）
}
```

建连规则：

- 同一目标只做一次 TCP connect；`TcpTransport::connect()` 的拨号在途 CAS 已实现（同机路径落地），避免并发重复。
- 连接建立后 `on_peer_up()` 继续复用现有 `replay_subs_to()` / `replay_svcs_to()`；
  订阅关系此后由 SUB/UNSUB 帧自维护，不依赖任何目录记录。
- 兴趣剪枝（InterestRefCount + MSG_BYE）推迟到 relay 聚合订阅（M3+）需要时再做
  （§3.0.1 要点 5）。

### 3.6 关键流程

```text
Sub端 B                              Pub端 A
  | create_subscriber("camera/#")       |
  | local sub_patterns += pattern       |
  | topics_version++                    |
  | v2 beacon（内联 sub_patterns）      | topics_version++ (pub "camera/front")
  |                                     | v2 beacon（内联 pub_topics）
  | 收到 A 通告：B.sub ↔ A.pub 命中     |
  | tcp->connect(A.ctrl_ip,A.ctrl_port) |
  |              TCP HELLO              |
  |              replay SUB             |
  |                                     | reg.add_remote(B, SUB)
  |                                     | route_publish("camera/front") -> B
  （反向同理：A 收到 B 通告命中 → A 主动连 B；uuid 小者发起防互拨）
  （重启恢复：A2 全新 incarnation 首拍 beacon → B 无状态匹配 → 重建连接，无表可查）
  （正常退出：A 发 MSG_BYE → B 优雅清理、不计异常掉线；崩溃则 FIN/租约兜底）
```

### 3.7 OPT-01 验收

- 三节点 A pub / B sub wildcard / C 无关：仅 A↔B 建连。
- 不配任何对端 IP；多网卡只配置 `net.interfaces` 本机网卡。
- 迟加入、topic 增删、节点退出发 `MSG_BYE`（对端优雅清理）、崩溃租约超时、ACL deny 全部通过。
- digest 粗筛场景：digest 命中但全量不匹配 → 不建连；粗筛漏配 → 下一拍通告命中后建连（digest 只影响时延，不影响正确性）。
- Android/RNDIS 实机：组播可达时零配置；组播不可达时 `unicast_peers` 静态兜底。

---

## 4. OPT-02：配置化固定节点参数

### 4.1 配置模型

`libyymw/include/yymw/config.h` 新增：

```cpp
struct DirectoryConfig {
    bool enabled = true;
    std::string mode = "auto";       // auto | static | hybrid
    std::uint32_t max_nodes = 256;
    std::uint32_t max_topics_per_node = 256;
    std::uint32_t inline_topic_limit = 1400; // beacon 内联 topic 总字节上限
    bool beacon_v1_compat = true;
    std::uint32_t lease_ms = 3000;
    std::string hmac_key;            // 空 = 信任 LAN，不验签
};

struct NodeRoleConfig {
    std::string system_id;           // 空 = host_id
    bool gateway_candidate = true;
    int gateway_priority = 50;       // router/首个启动策略见 ElectionService
    bool router = false;
};

struct RelayConfig {
    bool enabled = true;
    std::string fanout = "shm";      // shm | copy
    std::uint32_t max_fanout_peers = 256;
    bool direct_fallback = true;
    std::uint32_t failover_grace_ms = 3000;
    std::uint32_t max_queue_depth = 128;
    std::string backpressure = "drop_oldest"; // block | drop_oldest | drop_newest
};

struct StaticNodeConfig {
    std::string name;
    std::string uuid;
    std::string endpoint;            // "tcp/192.168.42.1:7447"
    std::string system_id;
    std::vector<std::string> roles;  // relay | router | directory
    int gateway_priority = 50;
};

struct RouterConfig {
    bool enabled = false;
    int priority = 100;              // router 进程默认最高
    bool advertise = true;
    bool control_services = true;
    std::uint16_t control_port = 0;  // 0 = 复用 transport listen
};

struct Config {
    // ... existing fields
    DirectoryConfig directory;
    NodeRoleConfig node_role;
    RelayConfig relay;
    RouterConfig router;
    std::vector<StaticNodeConfig> static_nodes;
};
```

JSON 示例：

```jsonc
{
  "schema_version": 1,
  "node": { "name": "camera-front", "host_id": "" },
  "net": { "tcp_listen": "0.0.0.0:0", "interfaces": ["192.168.42.129"] },
  "directory": { "enabled": true, "mode": "hybrid", "hmac_key": "" },
  "node_role": { "system_id": "", "gateway_candidate": true, "gateway_priority": 80 },
  "relay": { "enabled": true, "fanout": "shm", "direct_fallback": true },
  "static_nodes": [
    { "name": "headunit-router", "endpoint": "tcp/192.168.42.1:7447", "roles": ["router","relay"], "gateway_priority": 100 }
  ],
  "acl": { "allow_topics": ["camera/#"], "allow_nodes": ["camera-*", "headunit-*"] }
}
```

### 4.2 加载与校验

`libyymw/src/mw/config_loader.cpp` 新增 `apply_directory/apply_node_role/apply_relay/apply_router/apply_static_nodes`：

- 严格校验：类型不符报错并带 JSON 路径；未知字段第一阶段记录 warning。
- `schema_version` 仍为 1；新增 section 全部可选，老配置文件无感兼容。
- 优先级：内置默认 < 配置文件 < 环境变量 < 应用传入 `Config`。
- 结构性字段（`uuid/tcp_listen/system_id/roles`）变更要求重启；ACL、日志级别、beacon 周期、queue depth 允许热更新。

### 4.3 三种模式

| 模式 | 发现/建连 | 适用 |
|---|---|---|
| `auto` | 只走 v2 beacon + 按 key 匹配建连（无目录副本） | 研发、动态座舱、局域网 demo |
| `static` | 只走 `static_nodes` 与显式 `connect_endpoint` | 量产固定拓扑、CI 单测 |
| `hybrid` | static 提供稳定锚点，directory 负责 topic 自动扩展 | 车机主节点固定 + 外设动态接入 |

### 4.4 验收

- 固定拓扑下关闭组播也能 pub/sub。
- `gateway_priority` 可改变 relay 选举结果；`system_id` 可聚合多台机器为一个逻辑系统（跨机器 SHM 不适用，relay 仍按系统工作）。
- 非法配置报错路径可读；未知字段 warning 不静默。

---

## 5. OPT-03：跨系统单 TCP 入口 + 系统内 SHM 转发

### 5.1 现状问题

当前 `Router::route_publish()` 对 `TopicRegistry::peers_matching(topic)` 返回的每个远端 peer 各发一份 `MSG_DATA`。若系统 B 有 N 个订阅者，则系统 A 的视频流要复制 N 份 TCP。

### 5.2 核心思路：relay 聚合订阅

不新增大数据封装格式，复用现有 `MSG_DATA` / `MSG_SHM_DATA`：

1. 系统 B 的 relay R 启动后，对“本地订阅者感兴趣、但 publisher 在远端系统”的 topic，主动向远端 publisher 建立连接并发送聚合 `SUB`。
2. publisher 只看到 R 这一个远端订阅者，因此 `route_publish()` 只发一份 TCP 给 R。
3. R 收到 `MSG_DATA` 后，对本系统订阅者匹配 topic，借用 `ShmPlane` 写一次 SHM，再向每个本地订阅者发送 `MSG_SHM_DATA` 描述符。
4. 本地订阅者 attach 同一段 SHM，实现跨进程零拷贝扇出。

系统内无 relay 或 relay 未就绪时，订阅者按 OPT-01 直连 publisher（`direct_fallback=true`）。

### 5.3 RelayService 状态

```cpp
struct AggregatedSub {
    std::string pattern;             // 本地订阅者 pattern
    std::uint32_t refcount = 0;      // 本系统订阅者计数
};

struct OutboundSubView {
    // publisher node_id -> 已发送给它的聚合 pattern 集合
    std::unordered_map<std::string, std::unordered_set<std::string>> sent;
};

class RelayService {
    std::vector<AggregatedSub> agg_subs_;      // 本系统聚合订阅
    OutboundSubView outbound_;                 // 每 publisher 出站视图
    bool active_ = false;                      // 本节点是否是当前 system relay
public:
    void on_claim_change(const RelayClaim& claim); // 激活/去激活
    void on_local_sub_added(const std::string& pattern);
    void on_local_sub_removed(const std::string& pattern);
    void on_remote_publisher_up(const NodeRecord& rec);
    void on_remote_publisher_down(const std::string& node_id);
    void on_data(const std::string& from_node, const Frame& f); // Router hook
};
```

### 5.4 聚合订阅算法

```cpp
void RelayService::on_local_sub_added(pattern) {
    auto& e = agg_subs_[pattern];
    if (++e.refcount > 1) return;             // 已聚合，仅需计数
    for (auto& rec : directory_.remote_publishers()) {   // 远端系统 pub 节点
        if (matches_any_pub(rec, pattern)) send_sub_to(rec, pattern);
    }
}

void RelayService::on_local_sub_removed(pattern) {
    if (--agg_subs_[pattern].refcount > 0) return;
    for (auto& [pub_node, sent] : outbound_.sent) {
        if (sent.erase(pattern)) send_unsub_to(pub_node, pattern);
    }
    agg_subs_.erase(pattern);
}

void RelayService::on_remote_publisher_up(rec) {
    for (auto& [pattern, e] : agg_subs_) {
        if (e.refcount > 0 && matches_any_pub(rec, pattern)) send_sub_to(rec, pattern);
    }
}
```

匹配规则：

- publisher 的 `pub_topics` 必须是具体 topic；订阅 pattern 支持现有 `TopicMatcher` 通配。
- 若应用确实用通配作为“发布名”，目录中按字符串原样登记，但推荐发布侧使用具体 topic；匹配对通配-通配交集只按字符串相等处理，不做集合语义展开。

### 5.5 数据面 hook

`Router::on_data()` 当前流程：取 `payload.src` → `(src,seq)` 去重 → `match_local()` 投递。新增 relay 分支：

```cpp
void Router::on_data(from_node, f, transport_tag) {
    std::string src_uuid; std::string body;
    split_data_payload(f.payload, src_uuid, body);
    if (dedup_.seen(src_uuid, f.seq)) { note_dedup(f.topic); return; }
    deliver_local(f.topic, body, src_uuid, f.seq);

    // 新增：本节点是 relay 时，对本系统其他订阅者做 SHM 描述符扇出
    relay_service_->fanout_to_system_subscribers(f.topic, body, src_uuid, f.seq);
}
```

`RelayService::fanout_to_system_subscribers()`：

1. `reg.peers_matching(topic)` 得到本系统订阅者 peer 集合（这些订阅者已连到 relay 并 replay 过 `SUB`）。
2. `ShmPlane::borrow(body.size())` 分配 SHM buffer，拷贝一次 body。
3. `CoreBackend::route_publish_shm(topic, buffer)`：对同系统 peer 发送 `MSG_SHM_DATA` 描述符；必要时复用 `FdChannel` 传 fd（Android/QNX）。
4. 若 SHM 分配失败：按 `relay.fanout=copy` 或 QoS 策略逐 peer 拷贝发送，保证不静默丢。
5. 大消息先经 `ChunkReassembler` 重组为完整 body 再写 SHM；relay 侧重组内存按 topic 有界，超限记 `TopicStats.reassemble_timeouts`。

端到端去重：publisher 的 `(src_uuid, seq)` 在 relay 扇出时保持不变；若迁移期间出现 relay 路径与直连路径并行，订阅者侧 `DedupWindow` 可去重。

### 5.6 订阅者连 relay 的策略

`MatchPlanner` 对远端 publisher `P` 与本地订阅 `S`：

```cpp
if (same_system(P, self)) {
    plan.connect(P);                       // 同系统仍直连，走现有 SHM 路径
} else {
    auto claim = election_.active_relay(P.system_id);
    if (claim && relay_service_.is_reachable(claim) && relay_enabled()) {
        plan.connect(claim->node_id);      // 订阅者连到目标系统 relay
    } else if (relay.direct_fallback) {
        plan.connect(P);                   // relay 不存在/不可达：直连兜底
    }
}
```

publisher 不需要特殊路由代码；它只看到 relay 发来的聚合 `SUB`。

### 5.7 背压与可靠性

- relay fanout 复用 `Router`/`QosScheduler` 的 per-peer 有界队列；每 topic 可配置 depth。
- 队列满：`block / drop_oldest / drop_newest` 按 QoS；Reliable 默认 block，BestEffort 默认 drop_oldest。
- 新增指标：`relay.fanout_sent/fanout_dropped/shm_alloc_fail/fallback_copy/direct_fallback_active`。
- 断连语义保持“连接内可靠 + 去重”；relay 不参与历史缓存，不做持久化。

### 5.8 OPT-03 验收

- 拓扑：A 系统 publisher `video/raw`；B 系统 3 个 subscriber。抓包 A→B 只有一条 TCP；B 内 3 个进程均收到逐字节一致数据，传输标记为 `via=shm`。
- 1MB/4MB 大帧、chunked 帧通过；SHM fd 通道在 Android/QNX 验证。
- relay 中途启动：新数据收敛到单 TCP；relay 中途退出：自动切 direct fallback 或等待新 relay。
- 订阅者动态增删：聚合 `SUB/UNSUB` 只发送差集，publisher 侧 remote sub 集合正确。

---

## 6. OPT-04：转发者自动选举与故障切换

### 6.1 选举规则

候选节点：`node_role.gateway_candidate=true` 且具备 `kCapRelay`。

每个 `system_id` 的活跃 relay 由所有节点用目录中的 claim 集合确定性地算出：

```text
winner = argmax (epoch, priority, -start_ts, -node_id)
```

默认策略：

- 首个启动的程序 `start_ts` 最小，天然胜出，满足“第一个启动的程序默认属于转发服务器”。
- 量产/路由器场景用 `gateway_priority` 覆盖启动顺序：router 进程默认 100，普通节点默认 50。

### 6.2 claim 生命周期

```text
candidate start -> claim{epoch=last_observed_epoch+1, priority, start_ts}
        |
        v
其它节点 merge claim -> winner == self ? activate RelayService : standby
        |
        v
lease heartbeat via beacon
        |
        +-- 正常退出：DIR_LEAVE tombstone
        +-- 崩溃：lease timeout，其他候选观察到旧 epoch 过期
                     -> 生成 epoch+1 claim -> 重新选主
```

实现要点：

- `epoch` 必须单调：新 claim 只能基于“已观察到旧 claim 过期”后生成；不能凭空用本地时间。
- `failover_grace_ms` 内不重复切换，防止 publisher/subscriber 抖动。
- relay 失去 active 状态时：
  - 停止接受新的聚合订阅；
  - 对上游 publisher 发送 `MSG_BYE(reason=relay_superseded)`；
  - 已连接 subscriber 收到关闭后按 `MatchPlanner` 切 direct fallback 或等待新 relay。
- `MSG_BYE` 需要在 `CoreBackend::on_frame()` 实现：标记 graceful close，避免误报异常掉线。

### 6.3 切换期间数据一致性

- publisher 的 topic seq 不重置；relay 切换不产生新 origin。
- 迁移窗口内允许 publisher 同时收到“旧 relay 断开 + 新 relay 聚合 SUB”，订阅者直连兜底也可能短暂并行；依赖 `(src_uuid, seq)` 去重吸收重复。
- relay 不承诺断连缓存；切换窗口的丢帧语义与现有“连接内可靠”一致，指标可查。

### 6.4 防脑裂

- 同一 `system_id` 只允许一个活跃 relay；subscriber/publisher 只采用当前 winner。
- 分区期间若两边各自选出 relay，合并后以高 epoch 为准；低 epoch relay 收到 superseded 通知后降级。
- ACL/HMAC 未启用时，恶意 claim 可干扰选举；量产环境必须配置 `directory.hmac_key`。

### 6.5 OPT-04 验收

- 依次启动候选 A、B：A 为 relay；`kill -9 A` 后 B 在 2~3 个 lease 周期内接管，数据恢复。
- relay 切换期间无长期双活；`duplicate_dropped` 在可解释范围内。
- 网络分区恢复后仅一个 relay 生效。
- 订阅者迁移：旧 relay down → direct fallback → 新 relay up → 收敛回 relay 单 TCP。

---

## 7. OPT-05：类 zenoh router 的中心节点进程

### 7.1 定位

`yymw-router` 不是新的协议栈，而是一个**默认开启全部中心能力的 yymw 节点**：

- `directory.enabled=true`
- `relay.enabled=true`
- `node_role.router=true`
- `node_role.gateway_priority=router.priority`（默认 100）
- `router.advertise=true`，beacon caps 带 `kCapRouter/kCapRelay/kCapDirectory/kCapTopicV2`

业务节点零配置发现 router：router 的 v2 beacon/目录记录天然包含其 `ctrl_ip/ctrl_port`。

### 7.2 进程结构

建议新增 `apps/yymw-router/`：

```text
apps/yymw-router/
  main.cpp                 // 信号处理、Config 加载、启停
  router_control.h/.cpp    // RPC 控制服务实现
  CMakeLists.txt           // add_executable(yymw-router)
```

链接方式与 examples/tests 相同：`target_link_libraries(yymw-router PRIVATE yymw::yymw)`。

CLI：

```bash
yymw-router --config /etc/yymw/router.json
yymw-router --stats --config /etc/yymw/router.json
yymw-router --once --config /etc/yymw/router.json   // 前台单实例调试
```

### 7.3 控制面 RPC

复用现有 `RpcServer/RpcDispatcher`，服务名建议：

| 服务 | 请求 | 响应 |
|---|---|---|
| `yymw.ctrl.ListNodes` | `{}` | `NodeRecord[]` 摘要 |
| `yymw.ctrl.ListTopics` | `{pattern?}` | `topic -> publishers/subscribers/relay` |
| `yymw.ctrl.GetStats` | `{}` | `NodeStats + relay/directory 指标` |
| `yymw.ctrl.SetAcl` | `AclConfig` | `applied/rejected` |
| `yymw.ctrl.SetRelayPriority` | `{system_id, node_id, priority}` | 写目录/本地配置 |
| `yymw.ctrl.TriggerFailover` | `{system_id}` | 触发当前 relay 主动退位 |

安全：控制服务必须经 ACL；未配置 allow 时默认拒绝远程调用。`SetAcl/TriggerFailover` 建议仅允许本机或 allowlist peer。

### 7.4 高可用与降级

- 有 router：优先作为系统 relay（priority 最高）。
- router 崩溃：业务节点按 OPT-04 在普通节点中选举临时 relay；router 重启后凭借 priority/epoch 重新成为 winner。
- 多 router：允许多个系统的 router 互联复制目录；同一 `system_id` 内仍按选举规则唯一 relay，避免多 router 同系统竞争（可通过配置让备用 router priority 较低）。

### 7.5 部署

- Linux：systemd unit，配置文件 `/etc/yymw/router.json`。
- Android：可作为常驻 service 或普通进程；registry/shm 目录沿用 `YYMW_REGISTRY_DIR`，注意 SELinux 与 ashmem fd 权限。
- 打包：`scripts/package.sh` 增加 `yymw-router` target；QNX/Windows 首版可不交付。

### 7.6 OPT-05 验收

- PC/Android 各启动 router，业务节点不配 IP 自动发现并连接。
- `yymw-router --stats` 输出节点数、topic 数、relay claim/epoch、跨系统连接数、SHM fanout 指标。
- video 场景：publisher → 本系统 router 一条 TCP，router → 目标系统 router 一条 TCP，目标系统内 SHM 扇出。
- kill router 后业务自动降级到普通 relay；router 回来后收敛。

---

## 8. 公共工程设计

### 8.1 frame_codec 扩展

- 无新增 `MsgType`（DIR_* 目录消息已随无路由表方案砍除，§3.0.1）；`MSG_BYE` 已定义，M1 实现优雅关闭语义（§3.0.1 要点 6）。
- HELLO 扩展为可选尾字段：`incarnation u64 | topics_version u32`；解码保持“缺省保持空/0”的兼容模式。
- 所有新增 encode/decode 与现有风格一致：显式 `put_u16le/put_u32le/put_u64le/get_*`，禁止裸结构体。

### 8.2 CoreBackend 集成点

- `initialize()`：在 `Router` 创建后、registry 打开前创建 `DirectoryService/ElectionService/RelayService`；static/hybrid 模式先应用静态 plans。
- `enable_discovery()`：匹配建连随 discovery 启动；v2 beacon 由 `LocalTopicSet` 提供内联主题/digest。
- `register_subscriber()/create_publisher()`：更新 local topic set → bump 版本并触发 beacon 即时补发。
- `on_peer_up()`：复用现有 `replay_subs_to/replay_svcs_to`；HELLO 校验 incarnation（过旧对端忽略，防旧进程幽灵记录）。
- `on_frame()`：实现 `MSG_BYE` 优雅关闭（正常退出不记异常掉线指标）；`MSG_DATA` 在 Router hook 中进入 relay fanout（M3+）。
- `on_peer_down()`：既有清理路径不变（§4.1 严格有序）；replan 由下一拍 beacon 驱动，无状态。
- `stats()`：汇总新增指标。
- `shutdown()`：停 Relay → 停 Directory/Discovery → 释放资源，保持现有顺序约束。

### 8.3 TcpTransport 修改

- 增加 per-node `connecting` 状态与 CAS，重复 connect 返回相同 future/直接忽略。
- `close_node()` 保持原语义；`MSG_BYE` 触发 graceful close 时不计异常断开指标。

### 8.4 配置/构建

- `libyymw/src/mw/config_loader.cpp`：新增 section 解析 + 严格校验 + 未知字段 warning。
- `libyymw/CMakeLists.txt`：新增 `backend/core/directory_service.cpp`、`election_service.cpp`、`relay_service.cpp`。
- `apps/yymw-router/CMakeLists.txt`：新增 daemon target。
- `scripts/package.sh`：增加 router 打包。

### 8.5 指标

`NodeStats` 新增建议字段：

```cpp
std::uint32_t directory_nodes;
std::uint32_t directory_topics;
std::uint32_t directory_sync_bytes;
std::uint32_t connects_planned;
std::uint32_t connects_pruned;
std::uint32_t relay_epoch;
std::uint32_t relay_fanout_sent;
std::uint32_t relay_fanout_dropped;
std::uint32_t relay_shm_alloc_fail;
std::uint32_t relay_direct_fallback;
```

`TopicStats` 新增：`relay_fanout_sent/relay_fanout_dropped`。

### 8.6 测试与示例

新增：

- `tests/test_beacon_v2.cpp`：v2 beacon 编解码、inline 超限退化 digest、v1 兼容解析。
- `tests/test_topic_directory_e2e.cpp`：三节点零 IP 自动建连（无关节点 C 不建连）+ 发布端崩溃重启自动重建。
- `examples/reconnect_demo.cpp`：**跨机配对验证**（PC ↔ Android，零 `connect_endpoint`、仅 beacon 主题匹配）；已实机跑通自动建连 + `kill -9` 崩溃重启自动重连，见 §8.7。
- `tests/test_relay_aggregation.cpp`：聚合 SUB/UNSUB 差集。
- `tests/test_relay_fanout.cpp`：1 TCP + N SHM 扇出、fd 通道。
- `tests/test_relay_failover.cpp`：首启 relay、kill、接管、防脑裂。
- `examples/zero_config_pubsub_demo.cpp`
- `examples/relay_fanout_demo.cpp`
- `examples/router_demo.cpp`

扩展现有 `discovery_demo`、`fanout_demo`、`config_demo`。

#### 8.6.1 跨机自动建连 / 崩溃重启重连实测（2026-12-04，PC ↔ Android RNDIS）

环境：PC `192.168.42.1`（enxfa14a1f65ee8）↔ Android `192.168.42.129`（rndis0，adb `27a0dc4f01234567`）；两端各跑 `examples/reconnect_demo.cpp`（同一程序，角色参数不同），**不配置 `connect_endpoint`**，只配本机 beacon 单播口 + 对端 beacon IP:port（规避组播依赖）。

```bash
# PC
reconnect_demo pc dev 47001 192.168.42.129:47002 45
# Android
adb shell /data/local/tmp/reconnect_demo dev pc 47002 192.168.42.1:47001 45
```

时序与结果：

| 时刻 | 操作 | PC 侧观测 |
|---|---|---|
| t=10s | 双端启动、beacon 主题匹配自动建连 | `recv_peer=9, up=1, down=0, peers=1` |
| t=10s | `adb shell pkill -9 -f reconnect_demo`（模拟对端崩溃） | — |
| t=15s | 崩溃后 | `recv_peer=10, up=1, down=1, peers=0`（TCP FIN 立即判死） |
| t=15s | 重启 Android 进程（全新 uuid + 新端口） | — |
| t=23s | 重启后 | `recv_peer=17, up=2, down=1, peers=1`（首拍 beacon 自动重建 + 数据恢复） |
| t=45s | 结束 | PC `SUMMARY recv_peer=34 PASS`；Android `SUMMARY recv_peer=25 PASS` |

结论：**跨系统局域网内，零配置按 key 自动建连、崩溃 kill -9 后自动重连，真机闭环验证通过**。

### 8.7 文档同步

实现时同步更新：

- `docs/DESIGN.md` §4 初始化顺序、§5 路由、§9 自动发现、§11 配置、§13 竞态与多网卡。
- `docs/OPTIMIZATION_BACKLOG.md` 状态列。
- 新增 `docs/OPTIMIZATION_ACCEPTANCE.md` 记录实测数据（吞吐、CPU、切换时延）。

---

## 9. 风险与开放问题

| 风险/问题 | 影响 | 对策 |
|---|---|---|
| 组播在 RNDIS/某些车载网络不可靠 | 零配置失败 | `unicast_peers`/静态锚点兜底；`net.interfaces` 强制绑卡；实机清单记录 |
| beacon v1/v2 混部 | 老节点不参与 topic 自动建连 | v1 compat beacon；灰度升级；文档明确能力矩阵 |
| topic 集合过大导致 beacon 膨胀 | beacon 超 MTU、发现延迟 | inline limit + digest 粗筛 + 连接后 SUB 重放自组织（无表同步） |
| 通配 digest 误连/漏配 | 多余连接 / 建连延迟 | digest 只影响时延不影响正确性；漏配下一拍命中；多余连接由 SUB 语义自然空转 |
| relay 单点瓶颈 | 视频高码率掉帧 | 队列水位/背压；多 relay 分片留作后续；SHM 减少拷贝 |
| relay 切换窗口重复/丢帧 | 语义复杂 | `(src,seq)` 去重；failover_grace；指标可查，不承诺断连缓存 |
| beacon 伪造/恶意节点 | 错误建连/错误 relay | ACL + `directory.hmac_key`（beacon 验签）；router 控制面 allowlist |
| Windows PAL 未实现 socket | router/directory 不可移植 | 首版不承诺 Windows；代码用 PAL 隔离 |

---

## 10. 分阶段实施建议

| 阶段 | 内容 | 出口标准 |
|---|---|---|
| M1 | OPT-02 配置框架 + OPT-01 精简 DirectoryService/beacon v2/MatchPlanner（无网络路由表，§3.0.1）+ MSG_BYE 优雅退出 + 匹配回发通告快路径 | 三节点零 IP topic 自动建连、正常退出优雅断连 e2e 通过 |
| M2 | OPT-02 静态/混合模式收尾 | static 模式可跑通 |
| M3 | OPT-03 RelayService 聚合订阅 + SHM fanout | 1 TCP→N SHM 扇出 e2e 通过 |
| M4 | OPT-04 ElectionService/failover | kill relay 自动接管，Android/PC 双平台通过 |
| M5 | OPT-05 `yymw-router` daemon + 控制 RPC | router 可观测、可控制、可降级 |
| M6 | 性能与实机验收 | 视频流吞吐/CPU、切换时延、RNDIS 组播报告归档 |

---

## 11. 结论

这套设计的核心是把三个概念分开：

1. **DirectoryService**：回答“谁在局域网内、发布了什么、订阅了什么”。
2. **ElectionService**：回答“每个系统当前由哪个节点承担 relay”。
3. **RelayService**：回答“跨系统数据如何只进一份 TCP，并在系统内 SHM 扇出”。

`yymw-router` 则是把这三者以最高优先级打包成的常驻进程。实现上尽量复用现有 `TopicMatcher/Router/TcpTransport/ShmPlane/AclEngine/RpcDispatcher`，新增协议全部显式版本化，保证旧节点不失联、新能力可灰度。
