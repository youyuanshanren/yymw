# yymw 优化项目列表

> 生成日期：2026-12-04  
> 适用分支：`backend-selfbuilt`（自研 core 后端，零第三方传输依赖）  
> 文档性质：优化路线图 / 待办清单，下列能力尚未在代码中完整实现。

## 0. 目标与现状

目标是把当前“需要显式配置端点、按节点发现后全量建连”的模型，演进为：

1. 局域网内**不配置对端 IP**，应用只声明发布/订阅 key 即可自动建连；
2. 同时保留**配置化固定节点参数**的能力，适配车机/产线等固定拓扑；
3. 跨系统大数据只发**一份 TCP**，由接收系统的系统级转发节点通过**共享内存**分发给多个本地订阅者；
4. 转发者由**首个启动程序**担任，崩溃后其余节点自动接管；
5. 提供一个类似 zenoh router 的独立进程，作为每个系统的默认中心节点，承担转发、目录维护、监控和配置下发。

当前代码与该目标的差距：

- 发现依赖 `enable_discovery()` 显式启动，beacon 只携带节点身份/端点/元数据，不携带 topic：`src/backend/core/discovery_manager.h`
- `DiscoveryManager` 发现后按 beacon 源地址 `tcp->connect(ip, port)` 建连，topic 只在连接建立后才通过 `SUB` 传播：`src/backend/core/core_backend.cpp`
- `TopicRegistry` 只有本地订阅表和远端订阅表，没有“本机发布表”：`src/backend/core/topic_registry.h`
- `MSG_PUB_ADVERTISE` 仅有枚举，没有编解码和发送逻辑：`src/backend/core/frame_codec.h`
- `route_publish_shm()` 只在同机且双方具备 `kCapShm` 时走 SHM，跨系统仍按每个匹配的远端 peer 逐条 TCP 发送：`src/backend/core/core_backend.cpp`
- `ShmGlobalRegistry` 已实现节点槽和心跳回收，但仅限同机，且槽位没有 topic 字段：`src/backend/core/shm_global_registry.cpp`
- 配置解析支持 `net/discovery/registry/acl` 等段落，但没有“节点表 / 角色 / 网关优先级”等静态配置：`include/yymw/config.h`、`src/mw/config_loader.cpp`
- 没有独立 router 进程，也没有系统级 gateway/relay 角色。

---

## 1. 项目总览

| 编号 | 项目 | 优先级 | 依赖 | 状态 | 主要收益 |
|---|---|---|---|---|---|
| OPT-01 | 零配置局域网自动建连（Topic 驱动） | P0 | 无 | 待启动 | 不配 IP，只写 pub/sub key 即可组网 |
| OPT-02 | 配置化固定节点参数 | P0 | 与 OPT-01 可并行 | 待启动 | 固定拓扑可确定性部署，支持角色/优先级 |
| OPT-03 | 跨系统单 TCP 入口 + 系统内 SHM 转发 | P1 | OPT-01、OPT-02 | 待启动 | 视频流跨系统只发一份，本地 SHM 扇出 |
| OPT-04 | 转发者自动选举与故障切换 | P1 | OPT-03 | 待启动 | 首个启动者成为转发者，崩溃后自动接管 |
| OPT-05 | 类 zenoh router 的中心节点进程 | P2 | OPT-03、OPT-04 | 待启动 | 每系统一个默认中心节点，统一维护/转发/观测 |

需求映射：

| 用户诉求 | 对应项目 |
|---|---|
| 1. 无 IP 设置，局域网内只用发布订阅默认建立连接 | OPT-01 |
| 2. 允许用配置方式定死各节点参数 | OPT-02 |
| 3. 跨系统大数据只发一份 TCP，系统内 SHM 转发 | OPT-03 |
| 4. 首个启动程序为转发服务器，崩溃后自动切换 | OPT-04 |
| 5. 类似 zenoh router 的中心节点进程 | OPT-05 |

---

## 2. 项目详情

### OPT-01 零配置局域网自动建连（Topic 驱动）

**目标**

应用在局域网内只需要：

```cpp
mw.initialize(cfg);          // cfg 只配本机监听，不配对端 IP
mw.enable_discovery();
mw.create_publisher("camera/front");
mw.create_subscriber("camera/#", cb);
```

即可与拥有匹配 key 的节点自动建连；无关节点保持不连接。

**关键设计**

- 引入逻辑上全局的 `TopicDirectory` 表，每个节点持有一份最终一致副本，通过 UDP 组播 beacon + gossip 复制，不设中心服务器。
- 表记录：`node_id、incarnation、name、host_id、ctrl_ip、ctrl_port、udp_port、caps、pub_topics[]、sub_topics[]、topics_version、topic_digest、lease_deadline`。
- beacon 捎带 `incarnation/topics_version/topic_digest`，全量 topic 通过 `DIR_UPDATE / DIR_SYNC` 按需同步。
- 新增 `TopicRegistry` 本机发布表；`create_publisher/销毁 publisher` 时更新 pub topic 集合。
- 新增 `match_and_connect()`：
  - 本地 `sub pattern S` 与远端 `pub topic P` 匹配 → 连到 P 所属节点；
  - 本地 `pub topic P` 与远端 `sub pattern S` 匹配 → 连到 S 所属节点。
- 连接前做 `acl.allow_peer()` 和 `acl.allow_topic()` 校验；`TcpTransport::connect()` 增加 per-node `connecting` 状态 + CAS 去重。
- 同机 `ShmGlobalRegistry` 槽位扩展 topic 摘要和 `topics_version`，作为本机加速视图，不替代 LAN 目录表。

**涉及模块**

`include/yymw/config.h`、`src/mw/config_loader.cpp`、`src/backend/core/discovery_manager.{h,cpp}`、`src/backend/core/directory_service.{h,cpp}`（新增）、`src/backend/core/frame_codec.{h,cpp}`、`src/backend/core/topic_registry.{h,cpp}`、`src/backend/core/core_backend.cpp`、`src/backend/core/tcp_transport.cpp`、`src/backend/core/shm_global_registry.{h,cpp}`、`src/CMakeLists.txt`。

**验收标准**

- 三节点 A(`pub camera/front`)、B(`sub camera/#`)、C(`pub weather/#`)：A↔B 自动建连，C 与 A/B 不建连。
- 全程不配置对端 IP；对端地址由 beacon 源 IP 学习。
- 迟加入、topic 动态增删、节点退出租约淘汰、ACL deny 四类场景通过。
- Android/RNDIS 实机验证；若组播不可达，允许 `unicast_peers` 兜底但“默认为零配置”。

**风险**

组播可达性仍依赖链路（这是网络前提，不是目录表能解决的）；表规模需设 `max_nodes/max_topics_per_node`；目录更新需 HMAC 或 ACL 防伪造。

---

### OPT-02 配置化固定节点参数

**目标**

在不破坏零配置默认模式的前提下，允许通过 JSON/YAML 风格配置把节点参数定死：

- 节点身份：`node.name`、`node.uuid`、`node.host_id`
- 网络：`net.interfaces`、`net.tcp_listen`、`discovery.unicast_peers`
- 角色：`role.gateway_candidate`、`role.gateway_priority`、`role.system_id`
- 发现：`discovery.enabled/mcast_group/mcast_port/beacon_ms/lease_ms`
- ACL：`acl.allow_peers/allow_topics/deny_*`
- 转发：`relay.enabled`、`relay.max_local_fanout`、`relay.shm_segment`

**关键设计**

- 配置优先级：内置默认 < 全局配置 < 环境变量 < 应用传入 `Config`；仅非默认值覆盖。
- 扩展 `Config` 增加 `DirectoryConfig`、`NodeRoleConfig`、`GatewayConfig`；`config_loader.cpp` 增加严格校验、未知字段告警、非法值报错路径。
- 支持三种模式：
  - `auto`：零配置，靠目录自动组网；
  - `static`：所有端点显式配置，不依赖组播；
  - `hybrid`：静态端点 + 目录自动发现并存。
- 支持安全字段热更新（ACL、日志级别、beacon 周期），结构性字段（端口、uuid、角色）变更要求重启。

**涉及模块**

`include/yymw/config.h`、`src/mw/config_loader.cpp`、`examples/config_demo.cpp`、新增配置校验测试。

**验收标准**

- 一个 JSON 配置即可启动固定拓扑的 pub/sub，且无需组播。
- `auto/static/hybrid` 三种模式行为符合预期。
- 非法字段、拼写错误、越界值均有明确报错，不静默生效。
- 配置项与 OPT-01/03/04/05 的新增字段全部覆盖。

**风险**

配置项膨胀导致维护成本上升；需保持“零配置是默认、配置是可选覆盖”的语义，不能反过来。

---

### OPT-03 跨系统单 TCP 入口 + 系统内 SHM 转发

**目标**

A 系统发布视频流，B 系统有多个订阅者时，A 只向 B 系统的一个转发节点发送一份 TCP 数据；该节点通过共享内存分发给 B 系统内其他订阅者。每个系统默认有一个节点充当转发服务器。

**当前问题**

`Router` 目前按 `peers_matching(topic)` 得到所有匹配的远端节点，逐个 `send_to_node()`；N 个跨系统订阅者就意味着 N 份 TCP 拷贝。大帧视频场景下带宽和 CPU 成本随订阅者数量线性增长。

**关键设计**

- 引入系统级角色 `kCapRelay` / `SystemGateway`。目录表记录每个 `system_id/host_id` 的当前转发节点。
- 跨系统发布路径改为：
  1. 发布方按目标系统聚合，每个目标系统只选一个 relay，建立一条 TCP；
  2. TCP 帧携带代理头 `{origin_node_id, topic, seq, target_system}`；
  3. relay 解包后，在本机调用 `route_publish_shm()` 写入 SHM 环/描述符，由本地订阅者零拷贝读取；
  4. relay 自己不是业务订阅者，只是数据面中转，避免重复投递。
- 复用现有能力：大帧拆组包、去重 `(src, seq)`、`TopicMatcher`、ACL、`route_publish_shm()`。
- 增加 relay 流控：每主题有界队列、背压水位、丢帧计数；超过水位时上报 `TopicStats.dropped`。
- 可选多 relay：一个系统可配置多个 relay 做主题分片，但默认单 relay，降低复杂度。

**涉及模块**

`src/backend/core/router.{h,cpp}`、`src/backend/core/core_backend.cpp`、`src/backend/core/frame_codec.{h,cpp}`、`src/backend/core/topic_registry.{h,cpp}`、`src/shm`、`src/backend/core/shm_global_registry.{h,cpp}`、新增 `examples/relay_fanout_demo.cpp`。

**验收标准**

- A 系统 1 个 publisher，B 系统 3 个 subscriber：抓包确认 A→B 只有一条 TCP 连接；3 个订阅者收到逐字节一致的帧。
- 大帧（如 1MB/4MB）场景通过，SHM 路径为 `via=shm`，跨系统路径为 `via=tcp`。
- relay 不可用时可 fallback 到直连多播/多 TCP，不丢数据语义。
- 吞吐和 CPU 相比“每订阅者一条 TCP”有可量化下降。

**风险**

relay 成为单点瓶颈；需要背压和监控。重复投递、seq 语义、跨系统去重需要严格定义，避免 SHM 与 TCP 双投递。

---

### OPT-04 转发者自动选举与故障切换

**目标**

每个系统默认由第一个启动的程序担任转发服务器；该程序崩溃后，其他具备候选资格的节点自动接管，上游发布者无感或短时感知后恢复。

**关键设计**

- 候选资格：配置 `role.gateway_candidate=true` 或具备 `kCapRelay` 的程序。
- 选举规则（确定性、避免脑裂）：按 `(gateway_priority 降序, 启动时序 incarnation 升序, uuid 升序)` 选唯一 relay。首个启动者默认优先级最高，符合“第一个启动的程序成为转发者”的直觉。
- relay 通过 beacon/directory 广播 `relay_epoch + relay_node_id`；上游只向 epoch 最大的 relay 发送。
- 故障检测：relay 租约超时或 TCP 断开触发重新选举；设置 `failover_grace_ms` 避免频繁抖动。
- 接管流程：新 relay 上线后向已发现的远端 publisher 重放本地聚合订阅；publisher 切换 TCP 目标；用 `(origin_node, seq)` 去重避免切换窗口重复帧。
- 状态同步：目录表广播 relay 持有的 topic 列表、SHM segment 名、当前 epoch；不需要迁移大块业务数据。

**涉及模块**

`src/backend/core/directory_service.{h,cpp}`（新增）、`src/backend/core/discovery_manager.{h,cpp}`、`src/backend/core/core_backend.cpp`、`src/backend/core/tcp_transport.cpp`、新增 `tests/test_relay_failover.cpp`、`examples/gateway_failover_demo.cpp`。

**验收标准**

- 依次启动 relay 候选 A、B；确认 A 为 relay。
- `kill -9 A` 后，B 在约定时限（如 2~3 个 lease 周期）内成为 relay，发布数据恢复。
- 切换期间无长期断流、无重复帧累积；统计 `reassemble_timeouts/duplicate_dropped` 在阈值内。
- 网络分区恢复后不出现两个活跃 relay 同时被上游采用。

**风险**

选举延迟与租约周期强相关；分区可能脑裂，必须靠 epoch + ACL 约束；移动端进程被杀时 SHM segment 清理要可靠。

---

### OPT-05 类 zenoh router 的中心节点进程

**目标**

实现一个独立进程 `yymw-router`，作为每个系统的默认中心节点：

- 维护全局节点/主题目录（OPT-01 的表落在这里作为完整副本）；
- 承担系统级 relay（OPT-03）；
- 参与 relay 选举（OPT-04）；
- 提供配置下发、ACL 策略、统计监控、链路诊断等维护能力。

**关键设计**

- 形态：独立可执行程序，链接 core 库，复用 `Middleware/RpcServer/Router/DirectoryService/RelayService`。
- 发现方式：router 启动后通过组播 beacon 宣告自己是 `kCapRouter/kCapRelay`，普通节点零配置自动发现，不需要写 router IP。
- 跨系统：多个系统的 router 之间互相发现并复制目录，形成分布式 router 网格，而非单点中心。
- 控制面：复用现有 RPC 框架提供 `list_nodes/list_topics/get_stats/set_acl/trigger_failover` 等管理接口；另提供 CLI `yymw-router --stats`。
- 高可用：有 router 时优先使用 router 作为 relay；router 崩溃后节点按 OPT-04 自选举接管，不依赖 router 进程存活。
- 部署：Linux 作为 systemd 服务；Android 作为常驻 service 或应用内进程，注意 `YYMW_REGISTRY_DIR` 与 SELinux 权限。

**涉及模块**

新增 `tools/yymw-router/` 或 `apps/router/`、`src/backend/core/directory_service.{h,cpp}`、`src/backend/core/relay_service.{h,cpp}`（从 OPT-03/04 抽取）、`include/yymw/router_control.h`、`src/mw` RPC 接口、`CMakeLists.txt`、`scripts/package.sh`、`examples/router_demo.cpp`。

**验收标准**

- PC 与 Android 各启动一个 router，业务节点零配置发现并连接。
- `yymw-router --stats` 可查看节点数、主题数、relay 状态、跨系统连接数、丢包/背压指标。
- 视频流场景：publisher 只向本系统 router 发一份 TCP，router 完成跨系统转发和系统内 SHM 扇出。
- router 被 kill 后，业务节点自动选出替代 relay，数据流在时限内恢复。

**风险**

router 进程生命周期管理（尤其 Android）；不要把它做成单点故障；控制面鉴权必须启用，避免任意节点修改 ACL/目录。

---

## 3. 依赖关系与建议节奏

```text
OPT-01 零配置自动建连  ─┐
                        ├─> OPT-03 单 TCP + SHM 转发 ─> OPT-04 选举/切换 ─> OPT-05 router 进程
OPT-02 配置化固定参数  ─┘
```

建议节奏：

1. **第一阶段（P0）**：并行推进 OPT-01 与 OPT-02，先让“零配置 pub/sub 自动建连”和“固定拓扑配置”同时可用。
2. **第二阶段（P1）**：在 OPT-01 的目录表和 OPT-02 的角色配置之上实现 OPT-03，把跨系统扇出改成单 TCP + SHM。
3. **第三阶段（P1）**：补 OPT-04 的选举与故障切换，解决转发者单点。
4. **第四阶段（P2）**：把目录服务、转发服务、选举、监控抽取为独立 router 进程（OPT-05）。

---

## 4. 共性约束与横向任务

- **无 IP 的边界**：仍需要本端 TCP 监听端点（可 `0.0.0.0:0`），且组播 beacon 必须在 LAN/RNDIS 上可达；多网卡需 `net.interfaces` 指定，RNDIS 不可靠时用 `unicast_peers` 兜底。
- **语义边界**：key 决定“与谁建连”，连接本身是节点级 TCP；不要给每个 topic 建一条连接。
- **可靠性**：跨系统大数据复用现有拆组包、去重、ACL、TopicStats；SHM 转发只改变本机扇出方式，不改变端到端语义。
- **安全**：目录更新、relay 声明、router 控制接口都要过 ACL；目录/Gossip 消息建议加共享密钥 HMAC 防伪造。
- **可观测性**：新增 `relay_role/relay_epoch/directory_tables/relay_fanout` 等指标，并入 `NodeStats::topics`。
- **测试**：新增 `test_topic_directory_e2e.cpp`、`test_relay_fanout.cpp`、`test_relay_failover.cpp`、`examples/router_demo.cpp`；扩展现有 `discovery_demo`、`fanout_demo`、`config_demo`。
- **文档**：实现过程中同步更新 `docs/DESIGN.md` 的 §9 自动发现、§5 路由、§11 配置章节，避免设计与代码继续漂移。

---

## 5. 验收总表

| 项目 | 一句话验收 |
|---|---|
| OPT-01 | 三节点只写 topic，不配 IP，相关节点自动建连，无关节点不连 |
| OPT-02 | 一份配置可固定 uuid/端点/角色/ACL，三种模式行为可预期 |
| OPT-03 | A→B 视频只一条 TCP，B 内多订阅者走 SHM，帧逐字节一致 |
| OPT-04 | 首个启动者是 relay，kill 后备份自动接管，无长期断流 |
| OPT-05 | `yymw-router` 可被零配置发现，承担目录/转发/监控，crash 后业务不中断 |
