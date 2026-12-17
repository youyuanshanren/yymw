# yymw 未来规划 — 待实现功能清单

> 文档日期：2026-12-17
> 已实现部分见 `IMPLEMENTED_FEATURES.md`；架构总览见 `DESIGN.md`

---

## 已完成（仅摘记，详见 IMPLEMENTED_FEATURES.md）

- **M1 零配置自动建连**：同机注册表扫描 + 跨机 beacon v2 无状态主题匹配，MSG_BYE 优雅退出
- **M2 Datagram/IPC/ACL/QoS/Chunker**：全部单元测试 Linux/Android/Windows 三平台全绿
- **M3 SHM 跨平台**：POSIX(shm_open/mmap) + Windows(CreateFileMappingA) + Android(ashmem/memfd)
- **M4 OPT-05 yymw-router**：daemon + 固定 relay + HistoryStore 内存回看 + RPC 控制面
- **M5.5 RelayService**：跨系统单 TCP 入口 + 系统内 SHM 扇出；路由链静态互联（`router.peers`）
- **M6 跨平台**：Linux / Android / QNX（编译通过）/ Windows（Win10 实机 31/31）
- **M8 进程内类型化总线 Phase 1 + Phase 2 核心**：`LocalBus` / `TypedPublisher` / `ShmFanout` / `FramePool`
- **RPC 服务目录**：同机注册表 topic 扫描匹配

---

## OPT-02（部分实现）：配置化固定节点参数

> 2026-12-17 状态：**核心已交付**（随 M4 router 形态）；`DirectoryConfig` / `StaticNodeConfig` / 三模式（auto/static/hybrid）延后，随量产固定拓扑需求实施。

### 已交付

- `NodeRoleConfig`（`system_id` / `gateway_candidate` / `gateway_priority` / `router`）
- `RelayConfig`（`enabled` / `fanout` / `direct_fallback` / `failover_grace_ms` / 背压与队列深度）
- `RouterConfig`（`enabled` / `priority` / `control_services` / `control_port`）
- `HistoryConfig`（内存环形 + `IHistoryBackend` 磁盘后端预留）

### 待补齐

- `DirectoryConfig`（`inline_topic_limit` / `beacon_v1_compat` / `hmac_key`）
- `StaticNodeConfig`（静态锚点清单：`endpoint` / `system_id` / `roles` / `gateway_priority`）
- `auto / static / hybrid` 三种运行模式

---

## 独立功能规划

以下功能可独立于 OPT 项实施：

### WebSocket 传输（WsTransport）

- **定位**：面向本中间件节点互联的 RFC6455 最小实现（SHA1/base64 握手 + 二进制帧），不承诺浏览器兼容
- **扩展点**：`ITransport` 接口已就绪；`TransportKind::Ws`、`kCapWs` 能力位已定义
- **优先级**：低（TCP 已覆盖所有可靠需求）

### Beacon v2 HMAC 验签（directory.hmac_key）

- **定位**：量产环境防 beacon 伪造；beacon payload 尾部追加 `hmac_sha256(key, beacon_body)`
- **风险**：ACL 已能挡住应用层伪造，但 beacon 层无签名保护时 ACL allow_nodes 也是可伪造的通告来源
- **优先级**：中

### TopicStats 扩展

当前 `TopicStats` 基础指标已就绪，后续补充：
- relay fanout 相关指标（与 OPT-03 配合，已实现但指标未细分）
- 分块重组超时 / 丢弃统计细化
- 去重窗口命中原因统计

### 注册表孤儿段回收强化

当前 `ShmGlobalRegistry` 异常清理依赖心跳 + pid 存活探测，后续补充：
- 注册表段全目录扫描（进程崩溃后槽位已回收但段自身残留）
- 段命名解析 + unlink（与 `shm::shm_open` 平台接口配合）

### DRAINING 状态实现

`node_state` 枚举已定义 `Draining`，当前代码无调用点。语义：节点关闭前置 Draining → 停止接受新订阅 → 等在飞请求完成 → 正常退出（避免 RPC 客户端超时而非优雅关闭）。

### 配置热更新

当前 JSON 配置一次性加载。后续可监听文件变更：
- 仅允许动态项（ACL、beacon 周期、QoS 默认、日志级别）热生效
- 结构性配置（端口、段大小、uuid）变更要求重启

---

## 分阶段实施建议

| 阶段 | 内容 | 出口标准 |
|---|---|---|
| **M1 已完成** | 零配置同机注册表自动建连 + 跨机 beacon v2 + MSG_BYE | 三节点零 IP topic 自动建连、PC ↔ Android RNDIS kill -9 恢复闭环 |
| **M2 已完成** | Datagram/IPC/ACL/QoS/Chunker + 全单测 Linux/Android/Windows 绿 | catch_test 全过 |
| M3（部分完成） | OPT-02 配置框架 | ⚠️ 核心 section 已交付；DirectoryConfig / StaticNodeConfig / 三模式延后 |
| **M4 已完成** | yymw-router daemon（含固定 relay + HistoryStore） | router 可观测、可控制、可降级；1 TCP → N 扇出 e2e 通过 |
| M4.5（定稿取消） | ~~OPT-04 ElectionService~~ | 固定 relay 形态已选定，无专用 router 时 direct_fallback 兜底，选举不再必要 |
| **M6 已完成** | 跨平台（Linux / Android / QNX 编译 / Windows 实机 31/31） | mingw 交叉 0 错 0 警，Win10 全部 SHM + 网络面实测通过 |
| **M8 已完成** | 进程内类型化总线 Phase 1 + Phase 2 核心 | `test_inproc_bus` 9 用例 188 断言全绿 |
| M7（进行中） | HMAC beacon 验签 + WsTransport + DRAINING + 热更新 | 安全加固 + 传输层扩展 |
| M9（后续） | 性能与实机验收 | 视频流吞吐/CPU、切换时延、跨平台量产清单 |

---

## 风险与开放问题

| 风险 | 影响 | 对策 |
|---|---|---|
| 组播在 RNDIS/部分车载网络不可靠 | 零配置失败 | `unicast_peers`/静态锚点兜底；`net.interfaces` 强制绑卡 |
| 多 beacon 节点同时启动时 claim 收敛速度 | 初始 beacon 周期内可能短暂双活 | failover_grace 防抖；epoch 高者裁决；指标可查 |
| relay 单点瓶颈 | 视频高码率掉帧 | 队列水位/背压；多 relay 分片留作后续；SHM 减少拷贝 |
| relay 切换窗口重复/丢帧 | 语义复杂 | `(src,seq)` 去重；failover_grace；不承诺断连缓存 |
| beacon 伪造/恶意节点 | 错误建连/错误 relay 选举 | ACL + `directory.hmac_key` 验签；router 控制面 allowlist |
| beacon 验签引入 SHA256 后 CPU 开销 | 弱 CPU 节点发现吞吐下降 | beacon 小（<1KB），纯软件 HMAC-SHA256 约 250ns/字节；保留可关闭选项 |
| QNX 实机双进程联调待做 | 代码就绪但未跑通设备 | 目标机可用性后立即执行 |
| Android NDK 版本 / ashmem 权限 | SELinux 或旧 NDK 导致 ashmem/memfd 不可用 | 降级为 TCP 拷贝路径 |
