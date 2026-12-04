# yymw 优化功能详细设计

> 生成日期：2026-12-04  
> 依据文档：`docs/OPTIMIZATION_BACKLOG.md`  
> 适用分支：`backend-selfbuilt`（自研 core 后端）  
> 文档性质：详细设计，供实现与评审使用；本文描述的能力尚未完成编码。  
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
  └─ Middleware (include/yymw/middleware.h)
        │
        ▼
CoreBackend (src/backend/core/core_backend.cpp)
  ├─ NodeContext                    节点身份：uuid / host_id(system_id) / caps
  ├─ DirectoryService               新增：LAN 节点/主题目录、匹配建连、gossip 复制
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
- 发布/订阅集合过大时 beacon 只带 digest，连接后走 `DIR_SYNC` 拉全量。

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

新增 `DirectoryService`（`src/backend/core/directory_service.{h,cpp}`）：

| 子组件 | 职责 |
|---|---|
| `LocalTopicSet` | 本节点 pub/sub 集合、版本号、digest、prefix_digest |
| `DirectoryTable` | `node_id -> NodeRecord` + `system_id -> RelayClaim` |
| `GossipEngine` | beacon 摘要、周期 digest、anti-entropy sync |
| `MatchPlanner` | 本地订阅/发布 ↔ 远端记录匹配，生成 ConnectPlan |
| `ConnectPlanner` | 连接去重、兴趣计数、自动剪枝 |
| `AclGuard` | `allow_peer/allow_topic` 前置过滤 |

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

### 3.4 目录消息

新增 `MsgType`（不复用当前仅占枚举位的 `MSG_PUB_ADVERTISE`，避免语义混淆）：

```cpp
MSG_DIR_UPDATE     = 20,  // UDP 组播/单播：NodeRecord 摘要或内联全量
MSG_DIR_DIGEST     = 21,  // UDP：{node_id, incarnation, topics_version, topic_digest, relay_epoch}
MSG_DIR_SYNC_REQ   = 22,  // UDP 单播回应给来源：请求全量同步
MSG_DIR_SYNC_RESP  = 23,  // TCP/UDP：全量 NodeRecord + RelayClaim（大，优先 TCP）
MSG_DIR_LEAVE      = 24,  // UDP：墓碑，lease 后删除
```

`DIR_SYNC_RESP` 默认走 TCP：节点先按 digest 建立临时兴趣连接，同步完成后 `ConnectPlanner` 根据真实匹配结果决定保留或关闭。

### 3.5 匹配建连算法

新增 `TopicRegistry` 本机发布表：

```cpp
void add_local_pub(const std::string& topic);
void remove_local_pub(const std::string& topic);
std::vector<std::string> all_local_pub();
```

`DirectoryService::replan()` 伪代码：

```cpp
void DirectoryService::replan() {
    plans_.clear();

    // 1) 本地订阅 S：找远端发布 P
    for (auto& sub : registry_.all_local()) {
        for (auto& [node_id, rec] : table_) {
            if (node_id == self_id_) continue;
            for (auto& p : rec.pub_topics) {
                if (!acl_.allow_topic(p) || !acl_.allow_peer(rec.name, rec.ctrl_ip)) continue;
                if (!TopicMatcher(sub.pattern).match(p)) continue;
                add_plan(rec, Interest::kLocalSubMatchesRemotePub);
                break;
            }
        }
    }

    // 2) 本地发布 P：找远端订阅 S（为兼容“订阅者驱动”与后续 relay 聚合）
    for (auto& p : registry_.all_local_pub()) {
        for (auto& [node_id, rec] : table_) {
            if (node_id == self_id_) continue;
            for (auto& s : rec.sub_patterns) {
                if (!acl_.allow_topic(p) || !acl_.allow_peer(rec.name, rec.ctrl_ip)) continue;
                if (!TopicMatcher(s).match(p)) continue;
                add_plan(rec, Interest::kLocalPubMatchesRemoteSub);
                break;
            }
        }
    }

    // 3) relay 特例：若本节点是某系统 relay，主动连接远端 publisher 发送聚合订阅
    relay_service_->plan_aggregated_subscriptions(plans_);

    // 4) 静态配置节点直接加入 plans（OPT-02）
    static_topology_->add_static_plans(plans_);

    apply_plans(plans_);
}
```

`apply_plans()` 规则：

- 同一 `node_id` 只做一次 TCP connect；`TcpTransport::connect()` 增加 `connecting_` per-node CAS，避免并发重复。
- 每个 peer 维护 `InterestRefCount`：

```cpp
enum InterestBits : std::uint32_t {
    kInterestStaticConfig   = 1u << 0,
    kInterestLegacyV1       = 1u << 1,
    kInterestLocalSubPub    = 1u << 2,   // 本节点 sub 匹配对端 pub
    kInterestLocalPubSub    = 1u << 3,   // 本节点 pub 匹配对端 sub
    kInterestRelayAggregate = 1u << 4,   // relay 聚合订阅链路
    kInterestAppExplicit    = 1u << 5,   // create_subscriber(connect_endpoint) 等
    kInterestRpcService     = 1u << 6,
};
```

- 连接建立后 `on_peer_up()` 继续复用现有 `replay_subs_to()` / `replay_svcs_to()`。
- 当 `InterestBits` 清零且连接由目录创建时，发送 `MSG_BYE` 优雅关闭；实现 `MSG_BYE` 控制帧处理，避免把正常剪枝当异常断开。

### 3.6 关键流程

```text
Sub端 B                              Pub端 A
  | create_subscriber("camera/#")       |
  | local sub_patterns += pattern       |
  | topics_version++                  |
  | DIR_UPDATE / v2 beacon            |
  |                                   | topics_version++ (pub "camera/front")
  | DirectoryTable 合并 A/B 记录      |
  | MatchPlanner: B.sub ↔ A.pub 命中  |
  | tcp->connect(A.ctrl_ip,A.ctrl_port)|
  |              TCP HELLO            |
  |              replay SUB           |
  |                                   | reg.add_remote(B, SUB)
  |                                   | route_publish("camera/front") -> B
```

### 3.7 同机加速视图

`ShmGlobalRegistry` 槽位增加：

```text
u32 topics_version
u16 pub_count / sub_count
char pub_digest[8] / sub_digest[8]   // 先存 digest，避免放大槽位
```

注意：当前 `RegSlot` 是定长布局，直接加字段会 bump registry version，旧进程会拒绝共享段并退化；实现时通过 `kRegVersion=2` + generation 重建策略迁移。该视图只用于同机快速发现，不是 LAN 目录的权威来源。

### 3.8 OPT-01 验收

- 三节点 A pub / B sub wildcard / C 无关：仅 A↔B 建连。
- 不配任何对端 IP；多网卡只配置 `net.interfaces` 本机网卡。
- 迟加入、topic 增删、节点退出发 leave、租约超时、ACL deny 全部通过。
- digest 误连场景：digest 命中但全量不匹配时，临时连接能被自动剪枝。
- Android/RNDIS 实机：组播可达时零配置；组播不可达时 `unicast_peers` 静态兜底。

---

## 4. OPT-02：配置化固定节点参数

### 4.1 配置模型

`include/yymw/config.h` 新增：

```cpp
struct DirectoryConfig {
    bool enabled = true;
    std::string mode = "auto";       // auto | static | hybrid
    std::uint32_t max_nodes = 256;
    std::uint32_t max_topics_per_node = 256;
    std::uint32_t inline_topic_limit = 1400; // beacon 内联 topic 总字节上限
    bool beacon_v1_compat = true;
    std::uint32_t gossip_ms = 1000;
    std::uint32_t sync_ms = 5000;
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

`src/mw/config_loader.cpp` 新增 `apply_directory/apply_node_role/apply_relay/apply_router/apply_static_nodes`：

- 严格校验：类型不符报错并带 JSON 路径；未知字段第一阶段记录 warning。
- `schema_version` 仍为 1；新增 section 全部可选，老配置文件无感兼容。
- 优先级：内置默认 < 配置文件 < 环境变量 < 应用传入 `Config`。
- 结构性字段（`uuid/tcp_listen/system_id/roles`）变更要求重启；ACL、日志级别、beacon 周期、queue depth 允许热更新。

### 4.3 三种模式

| 模式 | 发现/建连 | 适用 |
|---|---|---|
| `auto` | 只走 v2 beacon/gossip/directory | 研发、动态座舱、局域网 demo |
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
lease heartbeat via beacon/DIR_UPDATE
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

- 新消息类型：`20..24`（目录）、`25` 预留 relay 控制（当前数据面不需要，若未来 relay 需要显式重定向/背压令牌再启用）。
- HELLO 扩展为可选尾字段：`incarnation u64 | topics_version u32`；解码保持“缺省保持空/0”的兼容模式。
- 所有新增 encode/decode 与现有风格一致：显式 `put_u16le/put_u32le/put_u64le/get_*`，禁止裸结构体。

### 8.2 CoreBackend 集成点

- `initialize()`：在 `Router` 创建后、registry 打开前创建 `DirectoryService/ElectionService/RelayService`；static/hybrid 模式先应用静态 plans。
- `enable_discovery()`：目录服务随 discovery 启动；v2 beacon 由 `DirectoryService` 提供摘要。
- `register_subscriber()/create_publisher()`：更新 local topic set → `DirectoryService::on_local_topics_changed()`；若本节点是 relay，`RelayService::on_local_sub_added/removed()`。
- `on_peer_up()`：复用现有 `replay_subs_to/replay_svcs_to`；HELLO 校验 `incarnation/topics_version`，过旧对端触发 `DIR_SYNC`。
- `on_frame()`：实现 `MSG_DIR_* / MSG_BYE`；`MSG_DATA` 在 Router hook 中进入 relay fanout。
- `on_peer_down()`：清理 `OutboundSubView`、InterestRefCount，触发 replan。
- `stats()`：汇总新增指标。
- `shutdown()`：停 Relay → 发 DIR_LEAVE → 停 Directory → 停 Discovery → 释放资源，保持现有顺序约束。

### 8.3 TcpTransport 修改

- 增加 per-node `connecting` 状态与 CAS，重复 connect 返回相同 future/直接忽略。
- `close_node()` 保持原语义；`MSG_BYE` 触发 graceful close 时不计异常断开指标。

### 8.4 配置/构建

- `src/mw/config_loader.cpp`：新增 section 解析 + 严格校验 + 未知字段 warning。
- `src/CMakeLists.txt`：新增 `backend/core/directory_service.cpp`、`election_service.cpp`、`relay_service.cpp`。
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

- `tests/test_directory_merge.cpp`：LWW、digest、tombstone、容量淘汰。
- `tests/test_topic_directory_e2e.cpp`：三节点零 IP 自动建连/剪枝。
- `tests/test_relay_aggregation.cpp`：聚合 SUB/UNSUB 差集。
- `tests/test_relay_fanout.cpp`：1 TCP + N SHM 扇出、fd 通道。
- `tests/test_relay_failover.cpp`：首启 relay、kill、接管、防脑裂。
- `examples/zero_config_pubsub_demo.cpp`
- `examples/relay_fanout_demo.cpp`
- `examples/router_demo.cpp`

扩展现有 `discovery_demo`、`fanout_demo`、`config_demo`。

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
| topic 集合过大导致 beacon/表膨胀 | 发现延迟、内存压力 | inline limit + digest + sync；max topics；LRU |
| 通配 digest 误连 | 临时多余连接 | prefix_digest 粗筛；ConnectPlanner 自动剪枝 |
| relay 单点瓶颈 | 视频高码率掉帧 | 队列水位/背压；多 relay 分片留作后续；SHM 减少拷贝 |
| relay 切换窗口重复/丢帧 | 语义复杂 | `(src,seq)` 去重；failover_grace；指标可查，不承诺断连缓存 |
| 目录伪造/恶意 claim | 错误建连/错误 relay | ACL + `directory.hmac_key`；router 控制面 allowlist |
| ShmGlobalRegistry 版本升级 | 旧进程退化 | `kRegVersion=2` + generation 重建；仅作加速层 |
| Windows PAL 未实现 socket | router/directory 不可移植 | 首版不承诺 Windows；代码用 PAL 隔离 |

---

## 10. 分阶段实施建议

| 阶段 | 内容 | 出口标准 |
|---|---|---|
| M1 | OPT-02 配置框架 + OPT-01 DirectoryService/beacon v2/ConnectPlanner | 三节点零 IP topic 自动建连 e2e 通过 |
| M2 | `MSG_BYE`、InterestRefCount、静态/混合模式 | 无关连接自动剪枝；static 模式可跑通 |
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
