# yymw 未来规划 — 待实现功能清单

> 文档生成日期：2026-12-11（2026-12-17 补充进程内类型化总线已落地）
> 来源：`DESIGN_OPTIMIZATION_DETAIL.md`（已实现部分已拆分至 `IMPLEMENTED_FEATURES.md`）  
> 详细设计：见 `DESIGN.md` 各章节 + 本文件中各 OPT 项

---

## 总体思路

当前 yymw 已完成：**零配置按 key 自动建连**（同机注册表扫描 + 跨机 beacon v2 无 状态主题匹配）、**单事件循环 TCP**、**SHM 同机零拷贝**、**MSG_BYE 优雅退出**、**中心路由节点 yymw-router（固定 relay 单入口扇出 + 内存历史回看，DESIGN §18）**，以及 **进程内类型化消息总线 Phase 1 + Phase 2 核心**（`LocalBus` / `TypedPublisher` / `ShmFanout` / `FramePool`，见 `INPROC_TYPED_DESIGN.md` §14、`IMPLEMENTED_FEATURES.md` §15；`publishErased`、`DeliveryPlan` 缓存、`Frame<T>`、§13 auth key 仍待后续）。

待实现的核心增量可以概括为三个独立概念：

1. **DirectoryService（已内含于 DiscoveryManager）**：回答"谁在局域网内、发布了什么、订阅了什么"—— **已实现（beacon v2 + 无状态匹配）**
2. **RelayService**：回答"跨系统大数据如何只进一份 TCP，由接收系统内 relay SHM  扇出"—— **已实现（固定 relay，随 OPT-05 交付，见 DESIGN §18.3）**
3. **ElectionService**：回答"每个 OS/域（system_id）内由哪个节点承担 relay 角色"

`yymw-router` 把 RelayService（固定形态）打包为可选常驻进程；ElectionService 不再内嵌（定稿取消选举，见 DESIGN §18.2）。

> **2026-12-11 定稿调整**（详见 DESIGN.md §18）：OPT-05 先行落地，采用**固定 relay、不做选举**形态：部署专用 router 后 relay 归属由配置与 `kCapRouter` 能力位确定，OPT-04 降级为“无专用 router 部署形态时的补充项”，不再阻塞 OPT-03/05。OPT-03 的聚合 SUB + SHM 扇出核心路径随 OPT-05 一并实现；同时新增 **HistoryStore（内存环形回看 + RPC 查询）**能力（对标 zenoh storage 插件“Subscriber + Queryable 组合”的内建化，仅内存不落盘）。

---

## OPT-02：配置化固定节点参数

> **2026-12-11 状态**：✅ 部分实现 —— `NodeRoleConfig / RelayConfig / RouterConfig / HistoryConfig` 与 JSON 加载器已交付（router 形态所需）；`DirectoryConfig / StaticNodeConfig` 与 `auto / static / hybrid` 三模式延后，随量产固定拓扑需求实施。

> 现状：`Config` 已有 `DiscoveryConfig`/`NodeConfig`/`ShmConfig` 等基本配置，但缺少 Directory/Relay/Router 相关的新 section。

### 要做的

#### 新增配置结构

```cpp
struct DirectoryConfig {
    bool enabled = true;
    std::uint32_t inline_topic_limit = 1400;  // beacon 内联总字节上限
    bool beacon_v1_compat = true;             // 同时发 v1 beacon
    std::string hmac_key;                     // 空 = 信任 LAN；非空 = beacon HMAC 验签
};

struct NodeRoleConfig {
    std::string system_id;        // 空 = host_id；聚合多机器为一个逻辑系统
    bool gateway_candidate = true;
    int gateway_priority = 50;    // relay 选举优先级
    bool router = false;          // router 角色（默认 false）
};

struct RelayConfig {
    bool enabled = true;
    std::string fanout = "shm";     // shm | copy
    bool direct_fallback = true;    // relay 不可达时订阅者直连兜底
    std::uint32_t failover_grace_ms = 3000;
    std::string backpressure = "drop_oldest";  // block | drop_oldest | drop_newest
    std::uint32_t max_queue_depth = 128;
};

struct StaticNodeConfig {
    std::string name;
    std::string uuid;
    std::string endpoint;         // "tcp/192.168.42.1:7447"
    std::string system_id;
    std::vector<std::string> roles;  // relay | router | directory
    int gateway_priority = 50;
};

struct RouterConfig {
    bool enabled = false;
    int priority = 100;
    bool advertise = true;
    bool control_services = true;
    std::uint16_t control_port = 0;  // 0 = 复用 transport listen
};
```

#### Config 新增 section

```cpp
struct Config {
    // ... 现有字段
    DirectoryConfig directory;
    NodeRoleConfig node_role;
    RelayConfig relay;
    RouterConfig router;
    std::vector<StaticNodeConfig> static_nodes;
};
```

#### JSON 加载器新增

`config_loader.cpp` 新增 `apply_directory/apply_node_role/apply_relay/apply_router/apply_static_nodes`：严格校验、未知字段 warning、默认全部可选（向后兼容）。

#### 三种运行模式

| mode | 发现/建连 | 适用 |
|---|---|---|
| auto | 只走 beacon v2 + 按 key 匹配建连 | 研发、动态座舱、局域网 demo |
| static | 只走 `static_nodes` 与显式 `connect_endpoint` | 量产固定拓扑、CI |
| hybrid | static 提供稳定锚点，directory 负责 topic 自动扩展 | 车机主节点固定 + 外设动态接入 |

### 依赖

无其他 OPT 依赖，可独立实现。

---

## OPT-03：跨系统单 TCP 入口 + 系统内 SHM 转发（RelayService）

> **2026-12-11 状态**：✅ 核心路径已实现（DESIGN §18.3）。未引入独立 `RelayService` 类：以 `CoreBackend` hook 实现（`subSuppressedFor` 单入口收敛、`propagateSubUpstream` 聚合订阅上转（差集 + origin 排除防路由链回声）、`onIngestData` 扇出、`forgetRouter` 退化直连）+ `Router::setIngestHook`；扇出大帧走 SHM 描述符、小帧/跨机走拷贝。验收：`test_router_relay_e2e`。
> 同日扩展：**路由链静态互联**（`router.peers` + `discovery.scope=local`，DESIGN §18.7/§9.5）——跨设备全走路由形态，SUB 沿链传播、数据经 `(src,seq)` 透传去重回流；验收：`test_router_chain_e2e`。

> 现状：`Router::route_publish()` 对每个远端 peer 各发一份 `MSG_DATA`。若系统 B 有 N 个订阅者，系统 A 的视频流要复制 N 份 TCP。

### 核心思路

不新增大数据封装格式，复用现有 `MSG_DATA` / `MSG_SHM_DATA`：

1. **系统 B 的 relay R** 启动后，对"本地订阅者感兴趣但 publisher 在远端系统"的 topic，主动向远端 publisher 建立连接并发送聚合 SUB。
2. **Publisher 只看到 R 这一个远端订阅者**，因此 `route_publish()` 只发一份 TCP 给 R。
3. **R 收到 MSG_DATA 后**：对本系统订阅者匹配 topic → `ShmPlane` 写一次 SHM → 向每个本地订阅者发 `MSG_SHM_DATA` 描述符。
4. **本地订阅者 attach 同一段 SHM**，跨进程零拷贝扇出。
5. 系统内无 relay 时，订阅者按 OPT-01 直连 publisher（`direct_fallback=true`）。

### RelayService 类设计

```cpp
class RelayService {
    std::vector<AggregatedSub> agg_subs_;           // 本系统聚合订阅
    OutboundSubView outbound_;                      // 每 publisher 出站视图
    bool active_ = false;                           // 本节点是否是当前 system relay
    // ...

public:
    void on_claim_change(const RelayClaim& claim);  // 激活/去激活
    void on_local_sub_added(const std::string& pattern);
    void on_local_sub_removed(const std::string& pattern);
    void on_remote_publisher_up(const NodeRecord& rec);
    void on_remote_publisher_down(const std::string& node_id);
    void on_data(const std::string& from_node, const Frame& f);  // Router hook
};

struct AggregatedSub {
    std::string pattern;
    std::uint32_t refcount = 0;  // 本系统订阅者计数
};
```

### 聚合订阅算法

```cpp
// 订阅者新增时：
void RelayService::on_local_sub_added(pattern) {
    auto& e = agg_subs_[pattern];
    if (++e.refcount > 1) return;  // 已聚合，仅计数
    for (auto& rec : directory_.remote_publishers()) {
        if (matches_any_pub(rec, pattern)) send_sub_to(rec, pattern);
    }
}
```

### Router 数据面 hook

```cpp
void Router::on_data(from_node, f, transport_tag) {
    // ... 现有 dedup + deliver_local ...

    // 新增：本节点是 relay 时，对本系统其他订阅者做 SHM 描述符扇出
    if (relay_service_ && relay_service_->active()) {
        relay_service_->fanout_to_system_subscribers(f.topic, body, src_uuid, f.seq);
    }
}

void RelayService::fanout_to_system_subscribers(topic, body, src_uuid, seq) {
    auto peers = reg.peers_matching(topic);           // 本系统订阅者
    auto buf   = shm_plane_->borrow(body.size());     // 写 SHM 一次
    // 逐 peer 发 MSG_SHM_DATA 描述符
    for (auto& peer : peers) send_shm_desc(peer, buf.descriptor());
    // SHM 分配失败：按 relay.fanout 或 QoS 逐 peer 拷贝发送
}
```

### 订阅者连 relay 的策略

```
if (target_publisher 在同系统) {
    直连 publisher;        // 同系统仍直连，走现有 SHM 路径
} else {
    auto claim = election_.active_relay(target.system_id);
    if (claim && relay.enabled()) {
        连到 claim 对应节点;  // 订阅者连目标系统 relay
    } else if (relay.direct_fallback) {
        直连 publisher;      // relay 不可用：直连兜底
    }
}
```

### 背压与可靠性

- 每 peer 有界队列复用 QosScheduler / PeerSendQueue；每 topic 可配置 depth。
- 队列满：`block / drop_oldest / drop_newest` 按 QoS。
- 端到端去重：`(src_uuid, seq)` 在 relay 扇出时保持不变；迁移期间 relay + 直连并行路径由 `DedupWindow` 吸收重复。

### 新增指标

```cpp
// NodeStats
std::uint32_t relay_fanout_sent;
std::uint32_t relay_fanout_dropped;
std::uint32_t relay_shm_alloc_fail;
std::uint32_t relay_direct_fallback;
std::uint32_t relay_epoch;
```

### 依赖

- ~~依赖 OPT-04 ElectionService（`active_relay()` 查询）~~ → **已定稿：不依赖选举**，relay 激活条件为 `node_role.router=true && relay.enabled`，订阅者通过 beacon `kCapRouter` 定位 relay
- 依赖已实现的 ShmPlane / MSG_SHM_DATA / Router / TopicRegistry

### 验收

- 拓扑：A 系统 publisher `video/raw`；B 系统 3 个 subscriber。抓包 A→B 只有一条 TCP；B 内 3 个进程均收到逐字节一致数据。
- relay 中途启动 → 新数据收敛到单 TCP；relay 中途退出 → 自动切 direct fallback 或等待新 relay。
- 订阅者动态增删 → 聚合 SUB/UNSUB 只发送差集。

---

## OPT-04：转发者自动选举与故障切换（ElectionService）

> **2026-12-11 定位调整**：本项降级为“无专用 router 部署形态时的补充项”。部署 router 后 relay 归属配置确定（见 OPT-05 / DESIGN §18.2），router 挂掉期间订阅者按 `direct_fallback` 回退现有直连路径。以下设计保留待后续需要时实施。

### 选举规则

候选节点：`node_role.gateway_candidate=true` 且有 relay 能力。

每个 `system_id` 的活跃 relay 由确定性规则算出：

```
winner = argmax (epoch, priority 降序, -start_ts, -node_id)
```

- **首个启动者胜出**：`start_ts` 最小天然成为 relay（满足"第一个启动的节点默认属于转发服务器"）。
- **量产/router 场景**：用 `gateway_priority` 覆盖（router 进程默认 100，普通节点默认 50）。

### claim 生命周期

```
candidate start
  → claim{epoch=last_observed_epoch+1, priority, start_ts}
  → 其它节点 merge claim → winner == self ? activate RelayService : standby
  → lease heartbeat（beacon 周期内带 claim）
  → 正常退出：DIR_LEAVE tombstone 随 MSG_BYE 一起发
  → 崩溃：lease timeout → 其他候选观察到旧 claim 过期 → 生成 epoch+1 claim → 重新选主
```

### 实现要点

- `epoch` 必须单调：新 claim 只能基于"已观察到旧 claim 过期"后生成，不能凭空用本地时间。
- `failover_grace_ms`（默认 3s）内不重复切换，防止候选者抖动。
- relay 失去 active 状态时：停止接受新聚合订阅 → 对上游 publisher 发 MSG_BYE(reason=relay_superseded) → 已连接 subscriber 收到关闭后切 direct fallback。
- beacon v2 当前未携带 claim 信息，需在 beacon payload 新增 `relay_epoch / relay_claim_node / relay_claim_priority` 字段。

### 切换期间数据一致性

- publisher 的 topic seq 不重置；relay 切换不产生新 origin。
- 迁移窗口内可能出现 publisher 同时收到"旧 relay 断开 + 新 relay 聚合 SUB"；订阅者直连兜底也可能短暂并行；依赖 `(src_uuid, seq)` 去重吸收重复。
- relay 不承诺断连缓存；丢帧语义与现有"连接内可靠"一致。

### 防脑裂

- 同一 `system_id` 只允许一个活跃 relay；subscriber/publisher 只采用当前 winner。
- 网络分区期间两边各自选出 relay → 合并后高 epoch 胜出；低 epoch relay 收到 superseded 通知后降级。
- 量产环境必须配 `directory.hmac_key` 防 beacon 伪造。

### RelayClaim / NodeRecord 数据结构

```cpp
struct NodeRecord {
    std::string node_id;
    std::uint64_t incarnation;
    std::string system_id;        // 默认 host_id
    std::uint32_t caps;
    // ... 其他字段
};

struct RelayClaim {
    std::string system_id;
    std::string node_id;
    std::uint64_t epoch = 0;          // 单调递增
    int priority = 50;
    std::uint64_t start_ts = 0;
    std::uint64_t lease_deadline_ms = 0;
};

// winner = max by (epoch 降序, priority 降序, start_ts 升序, node_id 升序)
```

### 依赖

- 依赖已实现的 DiscoveryManager / beacon v2（需扩展 payload 带 claim）
- 与 OPT-03 RelayService 配合（on_claim_change 回调驱动 activate/deactivate）

### 验收

- 依次启动候选 A、B：A 为 relay；kill -9 A 后 B 在 2~3 个 lease 周期内接管，数据恢复。
- relay 切换期间无长期双活；`duplicate_dropped` 在可解释范围内。
- 网络分区恢复后仅一个 relay 生效。
- 订阅者迁移：旧 relay down → direct fallback → 新 relay up → 收敛回 relay 单 TCP。

---

## OPT-05：类 zenoh router 的中心节点进程（yymw-router）

> **2026-12-11 状态**：✅ 已实现（DESIGN §18）。`apps/yymw-router`（daemon / `--stats --nodes --topics --backlog` 查询模式，`YYMW_BUILD_ROUTER` 默认 ON）；内建服务 `yymw.ctrl.ListNodes / ListTopics / GetStats` + `yymw.router.ListBacklog / QueryHistory`（紧凑二进制线格式）；`HistoryStore` 内存环形（IHistoryBackend 抽象预留磁盘后端）。验收：`test_router_history_e2e`、`demo/router_video_demo`。

### 定位

`yymw-router` 不是新的协议栈，而是一个**默认开启全部中心能力的 yymw 节点**：

- `directory.enabled = true`
- `relay.enabled = true`
- `node_role.router = true`
- `node_role.gateway_priority = router.priority`（默认 100）
- beacons caps 带 `kCapRouter | kCapRelay | kCapDirectory`

业务节点零配置发现 router：router 的 beacon v2 自然携带其 `ctrl_ip / ctrl_port / system_id`。

### 进程结构

```
apps/yymw-router/
  main.cpp              // 信号处理、Config 加载、启停
  router_control.h/.cpp // RPC 控制服务实现
  CMakeLists.txt        // add_executable(yymw-router)
```

链接：`target_link_libraries(yymw-router PRIVATE yymw::yymw)`

### CLI

```bash
yymw-router --config /etc/yymw/router.json
yymw-router --stats --config /etc/yymw/router.json
yymw-router --once --config /etc/yymw/router.json   # 前台单实例调试
```

### 控制面 RPC

复用现有 `RpcServer / RpcDispatcher`，服务名建议：

| 服务 | 请求 | 响应 |
|---|---|---|
| `yymw.ctrl.ListNodes` | `{}` | `NodeRecord[]` 摘要 |
| `yymw.ctrl.ListTopics` | `{pattern?}` | `topic -> publishers/subscribers/relay` |
| `yymw.ctrl.GetStats` | `{}` | `NodeStats + relay/directory 指标` |
| `yymw.ctrl.SetAcl` | `AclConfig` | `applied / rejected` |
| `yymw.router.QueryHistory` | `{topic, start_ms?, stop_ms?, before_seq?, limit?, last?}` | `entries[{src_uuid, seq, ts, payload}]`（内存环形回看，满则丢最旧并计数） |
| `yymw.router.ListBacklog` | `{topic?}` | 每 topic 现存 seq/时间范围与字节数 |

安全：控制服务必须经 ACL；未配置 allow 时默认拒绝远程调用。`SetAcl` 建议仅允许本机或 allowlist peer。选举类控制（SetRelayPriority/TriggerFailover）随 OPT-04 延后。

### 高可用与降级（固定 relay 形态）

- **有 router**：router 是 `kCapRouter` 唯一真源，启动即激活 relay；业务节点订阅跨系统 topic 时连 router 而非直连远端 publisher。
- **router 崩溃**：订阅者按 `relay.direct_fallback` 回退直连 publisher（现有能力，无新机制）；router 重启后凭 beacon 重新收敛。
- **多 router**：不同 system_id 各起一个；同一 system_id 出现多个时取 uuid 字典序最小者（确定性规则，防脑裂无需选举）；备用 router 应关闭 relay 能力仅保留目录。

### 部署

| 平台 | 方式 |
|---|---|
| Linux | systemd unit，配置文件 `/etc/yymw/router.json` |
| Android | 常驻 service 或普通进程；SELinux 与 ashmem fd 权限 |
| QNX | 首版不交付 |
| Windows | 首版不交付 |

打包：`scripts/package.sh` 新增 `yymw-router` target。

### 依赖

- ~~依赖 OPT-04 ElectionService~~ → **已定稿：不依赖**，固定 relay + direct_fallback 降级
- OPT-03 核心路径（聚合 SUB + SHM 扇出）随本项一并实现
- 复用已实现的 RpcServer / RpcDispatcher / AclEngine；历史查询新增 HistoryStore（内存环形，IHistoryBackend 抽象预留磁盘后端）

### 验收

- PC / Android 各启动 router，业务节点不配 IP 自动发现并连接。
- `yymw-router --stats` 输出节点数、topic 数、relay claim/epoch、跨系统连接数、SHM fanout 指标。
- video 场景：publisher → 本系统 router 一条 TCP，router → 目标系统 router 一条 TCP，目标系统内 SHM 扇出。
- kill router → 业务自动降级到普通 relay → router 回来后收敛。

---

## 独立功能规划

以下功能不依赖上述 OPT 项，可独立实现：

### WebSocket 传输（WsTransport）

- **定位**：面向本中间件节点互联的 RFC6455 最小实现（SHA1/base64 握手 + 二进制帧），不承诺浏览器兼容。
- **读路径**：先消费本地累积缓冲再 recv（`TcpTransport` 同款教训）。
- **扩展点**：`ITransport` 接口已就绪；`TransportKind::Ws`、`kCapWs` 能力位已定义；`TransportManager` 实例化入口已预留。
- **优先级**：低。当前 TCP 已覆盖所有可靠需求，WebSocket 主要用于跨部署环境的便利互通。

### Beacon v2 HMAC 验签（directory.hmac_key）

- **定位**：量产环境防 beacon 伪造；beacon payload 尾部追加 `hmac_sha256(key, beacon_body)`。
- **风险**：当前 beacon 不验签，恶意节点可伪造通告诱发错误建连 / 干扰 relay 选举。
- **优先级**：中。ACL 已能挡住应用层伪造，但 beacon 层无签名保护时 ACL allow_nodes 也是可伪造的通告来源。

### TopicStats 扩展

当前 `TopicStats` 基础指标已就绪，后续可补充：
- relay fanout 相关（与 OPT-03 配合）
- 分块重组超时 / 丢弃统计细化
- 去重窗口命中原因统计

### 注册表孤儿段回收强化

当前 `ShmGlobalRegistry` 异常清理依赖心跳 + pid 存活探测，已覆盖主要场景。后续可补充：
- 注册表段全目录扫描（进程崩溃后槽位已回收但段自身残留）
- 段命名解析 + unlink（与 `shm::shm_open` 平台接口配合）

### DRAINING 状态实现

设计文档已在 `node_state` 枚举中定义 `Draining` 状态，但当前代码无调用点。语义：节点在关闭前把 `state` 置 Draining → 停止接受新订阅 → 等在飞请求完成 → 正常退出（避免粗暴 shutdown 让 RPC 客户端收到超时而非优雅关闭）。

### 配置热更新

- 当前 JSON 配置加载是一次性的。后续可监听文件变更，仅允许动态项（ACL、beacon 周期、QoS 默认、日志级别）热生效；结构性配置（端口、段大小、uuid）变更要求重启。

### Windows 实机验证

**已完成（2026-12）**：mingw i686 交叉编译 0 错 0 警，Win10 实机回归 25/29 通过。

已落地：
- **网络面全通**：TCP/UDP/组播/广播（Winsock2）、beacon 发现、router relay / history e2e、网卡枚举（GetAdaptersAddresses）与默认路由（GetBestInterfaceEx）。
- **IPC**：Windows 无 AF_UNIX，pal 层以 UDP 回环等价实现（端点 `"127.0.0.1:<port>"`，`ipcBindAuto` 绑临时端口后 getsockname 回填），`IpcTransport` 上层零改动；`test_pubsub_ipc_e2e` / `test_pubsub_datagram_e2e` 实测通过。
- **host_id**：`resolveHostId` 补注册表 `MachineGuid` 兜底（`KEY_WOW64_64KEY` 强制读 64 位视图，否则 32 位进程被 WOW64 重定向到无该值的 WOW6432Node）；此前缺失导致同机多进程 host_id 互异、router 聚合建连全部失效。
- **测试加固**：e2e 用例 `got[]` 访问前加 `REQUIRE(size)` 守卫（mingw + Catch2 Decomposer 双次求值下越界为 0xC0000005 崩溃，Linux 下静默读脏堆）。

未完成（已知缺口）：
- **SHM 数据面 / 全局注册表**：`ShmGlobalRegistry::open` 在 Windows 返回 false，同机零拷贝与同机自动建连不可用（`test_pubsub_shm_e2e` / `test_pubsub_registry_e2e` / `test_pubsub_fanout` 失败）；后续可用文件映射（CreateFileMapping/MapViewOfFile）移植。
- **router_chain**：`test_router_chain_e2e` 失败待查。
- **yymw-router 进程**：首版不交付（Linux/systemd）。

---

## 分阶段实施建议

| 阶段 | 内容 | 出口标准 |
|---|---|---|
| **M1 已完成** | 零配置同机注册表自动建连 + 跨机 beacon v2 主题匹配自动建连 + MSG_BYE 优雅退出 | 三节点零 IP topic 自动建连、PC ↔ Android RNDIS 实机 kill -9 恢复闭环 |
| **M2 已完成** | DatagramTransport + IpcTransport + ACL + QoS + Chunker + 全部单元测试 + Linux/Android 单测全绿 | catch_test ctest 全过 |
| M3 | OPT-02 配置框架 | ⚠️ 部分完成：NodeRoleConfig / RelayConfig / RouterConfig / HistoryConfig 已交付（随 M4）；DirectoryConfig / StaticNodeConfig / 三模式延后 |
| **M4 已完成** | OPT-05 yymw-router daemon（含 OPT-03 固定 relay 核心路径 + HistoryStore） | router 可观测、可控制、可降级；1 TCP → N 扇出 e2e 通过；迟加入节点历史查询不重不漏（ctest 31 项 -j4 全绿） |
| M4.5（延后，按需） | OPT-04 ElectionService | 无专用 router 形态才需要：beacon 带 relay claim；kill relay 自动接管；防脑裂 |
| M7 | HMAC beacon 验签 + WsTransport + DRAINING 状态 | 安全加固 + 传输层扩展 |
| M8 | 性能与实机验收 | 视频流吞吐/CPU、切换时延、RNDIS 组播报告归档 |

---

## 风险与开放问题

| 风险 | 影响 | 对策 |
|---|---|---|
| 组播在 RNDIS/部分车载网络不可靠 | 零配置失败 | `unicast_peers`/静态锚点兜底；`net.interfaces` 强制绑卡；实机清单记录 |
| 多 beacon 节点同时启动时 claim 收敛速度 | 初始几个 beacon 周期内可能有短暂双活 | failover_grace 防抖；epoch 高者裁决；指标可查 |
| relay 单点瓶颈 | 视频高码率掉帧 | 队列水位/背压；多 relay 分片留作后续；SHM 减少拷贝 |
| relay 切换窗口重复/丢帧 | 语义复杂 | `(src,seq)` 去重；failover_grace；不承诺断连缓存 |
| beacon 伪造/恶意节点 | 错误建连/错误 relay 选举 | ACL + `directory.hmac_key` 验签；router 控制面 allowlist |
| beacon 验签引入 SHA256 后 CPU 开销 | 弱 CPU 节点发现吞吐下降 | 纯软件 HMAC-SHA256 约 250ns/字节；beacon 小（<1KB），影响可忽略；保留可关闭选项 |
| ~~Windows SHM 数据面未移植~~ | ~~同机零拷贝/同机自动建连不可用（数据回退 TCP）~~ | ✅ **已完成**：`CreateFileMappingA` 命名映射 + `PooledProvider/Attacher`，Win10 31/31 全通过 |
