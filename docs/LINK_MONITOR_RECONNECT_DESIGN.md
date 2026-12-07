# yymw 网络链路监控与自动重连设计

> 状态：设计稿（待评审）
> 日期：2026-12-07
> 关联：`DESIGN.md`（总体设计）、`DESIGN_OPTIMIZATION_DETAIL.md`（零配置建连）
> 参考：`yynet/libyynet/include/yynet/network_information.h`（Qt6 QNetworkInformation 风格的可达性监控）

---

## 1. 问题定义

典型场景：两个程序（分属两台设备）经 yymw 建立 pub/sub 通信，运行正常；中途**网线被拔/松动**：

1. **通信静默中断**：拔线不产生 TCP FIN/RST，本端 send 会先写入内核发送缓冲"假成功"，之后只能等内核 TCP 重传超时（可达 **分钟级**）才报错。应用层在此期间既收不到数据，也得不到任何错误提示。
2. **恢复后不一定自动恢复**：网线插回后，若节点用的是静态 `connect_endpoint`，现有持久重连可自动重拨；但 discovery/registry 建连的连接依赖"重新发现"触发，且重拨期间退避空转，没有"链路恢复"事件去加速。

**目标**：

- **G1 明确报错**：网线拔掉后，应用层在 **秒级** 内收到结构化错误（错误码 + 原因），而非静默阻塞。
- **G2 自动恢复**：网线插回后，**重触发一次启动握手**（registry 扫描 + discovery beacon 通告，即启动时的自动建连流程），复用现有零配置建连与订阅重放，pub/sub 网络（订阅、RPC）无需应用干预自动恢复；恢复过程秒级。
- **G3 不破坏现有语义**：与 BYE/leave/lease_timeout 等既有掉线原因体系、零配置自动建连、订阅重放机制兼容。

**前提与简化**：yymw 已实现"不设 IP、只按 topic 自动建连"（DESIGN_OPTIMIZATION_DETAIL §3.0/§3.0.1：registry 主题表扫描 + discovery beacon 主题匹配，双端自动裁决发起方）。因此**恢复编排不需要逐对端的持久重拨逻辑**——链路恢复后把"启动握手"重新触发一遍，两端的匹配/建连/订阅重放机制会自然重建全部连接，设计与实现都收敛为两件事：**快速判死报错**（M1/M2）+ **链路恢复事件重放启动握手**（M3）。

**非目标**：

- 不保证断线期间的消息不丢（BestEffort 语义不变；Reliable 路径恢复后继续可靠传输，但不补发断线期间的帧——与现有 TCP 语义一致）。
- 不做跨网关的互联网探测类功能（那是 NetworkInformation 的应用层用法，不是中间件内部依赖）。

---

## 2. 参考实现：yynet `NetworkInformation`

`yynet` 新增的 `NetworkInformation`（`libyynet/src/network_information.cpp`，15.6KB）参照 Qt6 `QNetworkInformation::Reachability` 实现，要点：

| 要素 | 实现 |
|---|---|
| 可达性等级 | `Unknown / Disconnected / Local / Site / Online` 五级（对齐 Qt） |
| 探测链 | 枚举网卡（`IfaceInfo`：netlink 快路径 + `getifaddrs` 兜底，取 `IFF_UP/IFF_RUNNING`）→ 有无地址 → 默认路由（`NetUtil::defaultRoute`）→ 外网 TCP 探测（`connect` 探测目标） |
| 状态快照 | `NetworkStatus{reachability, linkUp, hasAddress, hasDefaultRoute, internetReachable, iface, address, gateway, probeTarget, detail}` |
| 运行模型 | 内部工作线程周期探测（默认 1000ms，最小 100ms）；**仅状态变化时回调**；无全局单例，调用者自持实例 |
| 回调 | `setReachabilityCallback(Reachability, const NetworkStatus&)` |

**判定语义**：

- `Disconnected`：网口未插 / 链路未 running / 无可用地址 —— **网线问题即落在此级**
- `Local`：有地址但无默认路由（仅链路本地可达）
- `Site`：有默认路由但外网探测失败（有 IP 但无外网）
- `Online`：外网探测成功

对 yymw 的启示：**`linkUp`（链路级）是中间件最需要的信息**，`Site/Online`（外网探测）对设备间直连场景无意义甚至误导（两台设备直连、无网关时是 `Local`，但通信完全正常）。因此 yymw 版应**以链路级为主、外网探测为可选**。

---

## 3. 现状勘察与差距（yymw 代码事实）

### 3.1 已有资产（可直接复用）

| 资产 | 位置 | 说明 |
|---|---|---|
| 持久重连 | `libyymw/src/backend/core/transport/tcp_transport.cpp:162-174,185-237,477-484` | 静态 `connect_endpoint` / 定向订阅标记 persistent，断线自动重拨，退避 200ms→2s 封顶、无上限 |
| 订阅重放 | `libyymw/src/backend/core/core_backend.cpp:634-651`（`replay_subs_to`）、`722-726` | 重连后 HELLO 握手完成即重放 SUB/SVC，pub/sub 自动恢复的机制已完备 |
| discovery 自动建连 | `core_backend.cpp:415-504`（`on_discovery_announce`） | beacon 主题匹配 → 自动拨号（发起方裁决 uuid 小者） |
| registry 自动建连 | `core_backend.cpp:325-410,506-523`（`autoconnect_scan`/`autoconn_loop`） | 周期 = `registry.heartbeat_ms` 扫描主题表建连 |
| 掉线原因体系 | reason 字符串：`"bye"` / `"disconnect"`（core_backend.cpp:802）、`"leave"` / `"lease_timeout"`（discovery_manager.cpp:554/457） | `enable_discovery` 的 on_alive/on_dead 已暴露给应用 |
| 心跳帧类型 | `frame_codec.h:45-46` `MSG_PING=8 / MSG_PONG=9` | **已定义、未使用** |
| 错误码 | `error_code.h:80,84` `TransportDisconnected=3003`、`TransportNoRoute=3007` | **已定义、无调用点产生** |
| 心跳配置 | `config.h:203,206` `net.keepalive_ms=1000`、`net.peer_timeout_ms=5000` | **已解析、零消费点** |

### 3.2 缺口（本设计要补齐的）

1. **无快速判死手段**：全工程无 `SO_KEEPALIVE`、无应用层心跳。拔线后 reader 线程 `recv` 不报错，只能等 TCP 重传超时（分钟级）或 discovery 租约（默认 2s，但仅 discovery 启用时生效，且 beacon 间隔 500ms 与心跳语义不同）。
2. **send 失败无上报**：`TcpTransport::send_to_node`（tcp_transport.cpp:256-280）失败仅返回 false，无日志、无错误码、无回调。
3. **PeerDown 无错误码**：`PeerDown = function<void(node_id)>`（tcp_transport.h:43-51）不带原因；`on_peer_down` 触发 on_dead 时的 reason 只有 `bye/disconnect/leave/lease_timeout`，无法区分"网线问题"与"程序崩溃"。
4. **Middleware 无错误出口**：除 `enable_discovery` 外没有任何对端/错误回调；`Publisher::publish` 只返回 bool。
5. **恢复靠碰运气**：discovery/registry 建连的目标断线后依赖 beacon 重发（500ms 一拍）或注册表扫描（heartbeat_ms 周期）重新发现才重拨；无"链路恢复"事件加速。persistent 重拨在链路 down 期间还会持续空转（浪费 CPU + 内核连接尝试）。

---

## 4. 总体设计

分五层，自底向上：

```text
┌───────────────────────────────────────────────────────────────┐
│ L5 恢复编排   link-up 事件 → 重触发启动握手                    │
│              （registry 扫描 + beacon 通告 → 复用现有自动建连）│
├───────────────────────────────────────────────────────────────┤
│ L4 错误上报   PeerDown(reason, ErrorCode) → Middleware 回调；  │
│              publish 失败可查询 last_error                     │
├───────────────────────────────────────────────────────────────┤
│ L3 快速判死   TCP keepalive 选项 + 应用层心跳(MSG_PING/PONG)   │
│              + send 错误映射；秒级检测                          │
├───────────────────────────────────────────────────────────────┤
│ L2 链路监控   NetworkInformation（yymw 版，对齐 yynet API）    │
│              内部线程周期探测，变化才回调                       │
├───────────────────────────────────────────────────────────────┤
│ L1 PAL 原语   getifaddrs 枚举(IFF_UP/RUNNING) + 默认路由查询   │
│              （可选：netlink RTNETLINK 事件监听）              │
└───────────────────────────────────────────────────────────────┘
```

### 4.1 L1 — PAL 网络状态原语

`libyymw/src/pal/pal_socket.h/.cpp` 新增（Linux/QNX/Android 用 `getifaddrs`，Windows 用 `GetAdaptersAddresses`，接口统一）：

```cpp
namespace yymw::pal {
struct IfaceState {
    std::string name;        // "eth0"
    std::string ipv4;        // 首个 IPv4 地址（空 = 无地址）
    bool up;                 // IFF_UP
    bool running;            // IFF_RUNNING（网线插着且链路协商成功）
    bool loopback;
};
// 枚举非回环网卡状态；失败返回 false
bool list_iface_states(std::vector<IfaceState>& out);
// 查询默认路由（/proc/net/route 或 getifaddrs 网关）；out 为空 = 无默认路由
bool default_route(std::string& iface, std::string& gateway);
}
```

> `IFF_RUNNING` 是链路级的"网线插着"信号；`IFF_UP` 只是接口被管理员启用。二者都真才算 linkUp（与 yynet/Qt 语义一致）。

**可选增强（M3）**：Linux 上用 `socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE)` 订阅 `RTMGRP_LINK` 事件，链路变化从"周期轮询间隔"降到"事件即时"；接口保持轮询语义不变，netlink 只是加速器，不可用（QNX/Android）时自动退回轮询。

### 4.2 L2 — `NetworkInformation`（yymw 版）

新文件 `libyymw/include/yymw/network_information.h` + `libyymw/src/mw/network_information.cpp`，**API 对齐 yynet**（降低两个库之间的心智成本），差异点：

- `ProbeMode`：`None | Internet`（默认 `None`）。设备间直连场景不做外网探测（见 §2 结论）；需要外网语义的应用显式开启并配置探测目标。
- 可达性等级复用五级枚举，但内部判定在 `ProbeMode::None` 下最高只到 `Local`（有地址即视为可用）。

```cpp
namespace yymw {

enum class Reachability : std::uint8_t { Unknown, Disconnected, Local, Site, Online };
const char* reachability_name(Reachability r) noexcept;

struct NetworkStatus {
    Reachability reachability{Reachability::Unknown};
    bool link_up{false};            // 任一非回环网卡 up && running
    bool has_address{false};
    bool has_default_route{false};
    bool internet_reachable{false}; // ProbeMode::Internet 时有效
    std::string iface;              // 首个活动网卡
    std::string address;
    std::string gateway;
    std::string detail;             // 人读原因："链路未插/无地址/…"
};

class NetworkInformation {
public:
    using Callback = std::function<void(Reachability, const NetworkStatus&)>;
    bool start(int interval_ms = 1000);   // 内部线程周期探测，立即探一次
    void stop();
    bool is_running() const;
    NetworkStatus update();               // 立即探一次，变化触发回调
    Reachability reachability() const;
    NetworkStatus status() const;
    bool is_link_up() const;              // 便捷：链路级 up
    void set_callback(Callback cb);       // 工作线程触发，仅变化时
    void set_probe_mode(ProbeMode mode);
    void set_probe_targets(std::vector<std::string> host_port);
    void set_probe_timeout_ms(int ms);
    void set_interval_ms(int ms);
};
}  // namespace yymw
```

**独立类、非单例**（与 yynet/Qt 一致）：应用可自持实例做自己的网络面板；CoreBackend 内部也持有一个实例（见 §4.5），二者互不干扰。

### 4.3 L3 — 传输层快速判死（三条互补路径）

拔线后没有 FIN，必须主动检测。三条路径覆盖不同时序与平台能力：

**路径 A：TCP keepalive socket 选项（内核级，零应用流量）**

`TcpTransport` 建立/接受连接后设置（`pal_socket.h` 新增 `set_tcp_keepalive(fd, idle_s, intvl_s, cnt_s)`；QNX/Android 支持度好，Windows 用 `SIO_KEEPALIVE_VALS`）：

```text
idle   = net.keepalive_ms / 1000          // 空闲多久后开始探测（默认 1s）
intvl  = net.keepalive_ms / 1000          // 探测间隔
cnt    = max(1, net.peer_timeout_ms / net.keepalive_ms)   // 几次失败判死（默认 5）
```

效果：拔线后 **约 `idle + intvl*cnt`（默认 ~6s）** 内 recv 返回 `ETIMEDOUT` → reader 线程立即 `drop_peer`。比内核默认（2h+）和纯重传超时（分钟级）快两个数量级，且断线时 send 会立刻以 `ETIMEDOUT` 失败（不再"假成功"）。

**路径 B：应用层心跳帧（应用可见的活性，也覆盖 IPC/UDP 面）**

复用已定义未使用的 `MSG_PING/MSG_PONG`（frame_codec.h:45-46）：

- TcpTransport 每 `net.keepalive_ms` 发一帧 `MSG_PING`（空载荷，帧头 32B）；对端回 `MSG_PONG`。**心跳收发在 reader/send 线程内完成，不上抛 Router，不打扰数据面**。
- 连续 `net.peer_timeout_ms` 未收到对端**任何帧**（心跳或数据都算活性）→ 判死 → `drop_peer(node, "keepalive_timeout")`。
- `keepalive_ms=0` 关闭心跳（默认开启，默认值与现有配置一致：1s 发、5s 判死）。
- 仅对 TCP 跨机连接启用；SHM/IPC 同机路径不受网线影响，不启用心跳。

**路径 C：send/recv 错误码映射（即时路径）**

`pal::send_all` 失败时带出 errno，映射为错误码随 drop 上报：

| errno | 错误码 | 语义 |
|---|---|---|
| `ECONNRESET` / `EPIPE` | `TransportDisconnected` | 对端关闭/连接重置 |
| `ENETUNREACH` / `EHOSTUNREACH` | `TransportNoRoute` | 网络不可达（路由/网线） |
| `ETIMEDOUT` | `TransportDisconnected` | keepalive/重传超时判死 |
| `ECONNREFUSED` | `TransportConnectFailed` | 重拨路径已有语义 |

### 4.4 L4 — 错误上报链路

**新增错误码**（`error_code.h` Transport 段 3009/3010 空闲，安全追加）：

```cpp
TransportLinkDown       = 3009,  // "本机网络链路断开（网线/网卡）"
TransportHeartbeatTimeout = 3010, // "对端心跳超时"
```

**PeerDown 回调带原因**（传输层）：

```cpp
// tcp_transport.h（原 PeerDown 不带原因）
using PeerDown = std::function<void(const std::string& node_id,
                                    const std::string& reason,    // 见下表
                                    ErrorCode code)>;
```

reason 全集（扩展现有体系，全部经 `on_peer_down` → `on_dead` 透传）：

| reason | 触发 | ErrorCode | 含义 |
|---|---|---|---|
| `bye` | 对端发 MSG_BYE | `TransportDisconnected` | 对端优雅退出（已有） |
| `disconnect` | recv 返回 0 / RST | `TransportDisconnected` | 连接断开（已有） |
| `link_down` | 链路监控发现承载网卡 down | `TransportLinkDown` | **网线问题（新增，G1 核心输出）** |
| `keepalive_timeout` | 心跳/keepalive 超时 | `TransportHeartbeatTimeout` | 对端无响应（新增） |
| `leave` / `lease_timeout` | discovery 层 | `DiscoveryPeerNotFound`/`DiscoveryLeaseExpired` | 发现已有的语义不变 |

**Middleware 应用层出口**（`middleware.h` 新增，与 `enable_discovery` 的 on_alive/on_dead 并存、语义统一）：

```cpp
// 对端事件：上/下线 + 结构化原因（不启用 discovery 也可用）
struct PeerEventInfo {
    std::string node_id;      // 对端 uuid hex
    std::string name;
    std::string reason;       // 上表 reason；上线时为空
    ErrorCode   code;         // TransportLinkDown 等；上线时为 Ok
};
using PeerEventCallback = std::function<void(PeerEventKind /*Up|Down*/,
                                             const PeerEventInfo&)>;
void set_peer_event_callback(PeerEventCallback cb);   // 回调在内部线程触发
```

**发布端可查询错误**（不打断现有 bool 返回语义）：

```cpp
// publisher.h 新增
ErrorCode last_error() const;   // 最近一次 publish 失败的错误码（Ok = 无）
```

实现上：Router 多发时发现所有远端投递失败，记录 `TransportLinkDown/TransportNoRoute` 到发布器（BestEffort 数据报路径同理）。

### 4.5 L5 — 链路感知的恢复编排（重触发启动握手）

CoreBackend 启动内部 `NetworkInformation`（可配置开关）。恢复策略的核心认识：**yymw 的建连本来就是事件驱动 + 周期扫描的零配置机制，恢复时不需要新的逐对端重拨逻辑，只需把"启动握手"重放一遍**。

**① 拔线（link_up: true→false）**：

1. `NetworkInformation` 回调 → CoreBackend 记录 `link_down_` 状态；
2. 对**每个远端 peer**（跨机 TCP）触发 `drop_peer(node, "link_down", TransportLinkDown)` ——不等 keepalive 超时，秒级上报；
3. 通知 TcpTransport 暂停静态目标重拨（`set_dial_paused(true)`）：链路没恢复前重拨必然失败，暂停避免退避空转与内核连接尝试堆积；
4. discovery/registry 层不动：租约到期自然 `lease_timeout`、registry 心跳自然判死回收（现有语义），断线期间不产生任何无效建连尝试。

**② 插回（link_up: false→true）—— 重放启动握手**：

这是恢复的唯一动作，复用启动时的全部既有机制：

1. `set_dial_paused(false)` 并**立即重拨**静态目标（清退避计时器）——静态 `connect_endpoint` 路径的加速；
2. **立即触发一次 `autoconnect_scan()`**（registry 零配置路径，core_backend.cpp:325-410）——扫描本机 pub/sub 主题表，pub/sub 兴趣匹配即自动建连，与节点首次启动时的行为完全一致；
3. **立即重发 beacon 通告**（discovery 零配置路径，core_backend.cpp:415-504）——不等下一周期（默认 500ms），连续发 N 拍 beacon；对端收到后按主题匹配自动建连（发起方裁决 uuid 小者，双端都触发也不会重复连接——已有机制）；
4. TCP 连上后走既有流程：HELLO → `on_peer_up` → `replay_subs_to`/`replay_svcs_to`（core_backend.cpp:634-651,722-726）→ pub/sub、RPC 自动恢复（**机制已存在，零改动**）；
5. RPC 在途调用在断线时已按 `RpcStatus::TransportError` 结算（core_backend.cpp:756-761，已有），应用重试即可。

> 关键点：**两端都会看到 link-up 事件**、都会重放启动握手。由于建连本身有发起方裁决（uuid 小者）与在途去重（`connecting_`），双端同时触发不会产生重复连接——这正是零配置建连在"冷启动同时上线"场景已经解决的问题，链路恢复只是把它再走一遍。

**③ 恢复时序预算**（默认配置下，从插回网线到订阅端收到数据）：

```text
link-up 事件感知        ≤ interval_ms（默认 1000ms；M3 netlink 后 ≤ 100ms）
启动握手重放            ~RTT（局域网 < 5ms）
HELLO + SUB 重放        ~1ms
合计                    典型 ≤ 1.1s（M3 后 ≤ 0.2s）
```

即便不触发 M3 的事件加速，现有周期机制也会兜底恢复（beacon 500ms 一拍 / registry 扫描 heartbeat_ms 周期），M3 只是把"百毫秒~秒级的等待"压缩为"事件即时"。

### 4.6 判定优先级与去重

同一 peer 可能同时命中多条判死路径（link_down + 心跳超时 + RST）。`drop_peer` 幂等（已有），reason 取**最先到达**者；链路监控通常最快（轮询间隔内），故 `link_down` 会是拔线场景的主导 reason。`on_dead` 层保留现有去重（leave 与 TCP BYE，core_backend.cpp:2037-2048）。

---

## 5. 配置扩展

`NetConfig`（`config.h`）新增字段，全部有默认值、向后兼容：

```cpp
struct LinkMonitorConfig {
    bool    enabled{true};        // CoreBackend 内部链路监控开关
    int     interval_ms{1000};    // 探测周期（最小 100）
};
// net.keepalive_ms / net.peer_timeout_ms 语义落地（此前已解析未消费）：
//   keepalive_ms     心跳帧间隔 + TCP keepalive idle/intvl（0 = 全部关闭）
//   peer_timeout_ms  心跳判死窗口 + TCP keepalive cnt 推导
```

JSON5 配置示例：

```json5
{
  "net": {
    "keepalive_ms": 1000,
    "peer_timeout_ms": 5000,
    "link_monitor": { "enabled": true, "interval_ms": 1000 }
  }
}
```

---

## 6. 平台差异

| 平台 | 网卡枚举 | 默认路由 | keepalive | netlink 事件 |
|---|---|---|---|---|
| Linux | `getifaddrs` | `/proc/net/route` | `TCP_KEEPIDLE/INTVL/CNT` | 支持（M3） |
| QNX | `getifaddrs` | `getifaddrs` 网关项或 `/etc/net` | 需验证（`TCP_KEEP*` 兼容性），不支持则仅心跳路径 | 不支持 |
| Android | `getifaddrs` | `/proc/net/route`（同 Linux） | 支持 | 支持（内核有 netlink） |
| Windows | `GetAdaptersAddresses`（`IfOperStatusUp`） | 系统路由表 API | `SIO_KEEPALIVE_VALS` | 不支持 |

QNX 上若 `TCP_KEEP*` 不可用，路径 A 自动降级为仅路径 B（应用层心跳），行为不变。

---

## 7. 边界与注意事项

1. **同机路径不受影响**：SHM（§7 零拷贝）与 IPC（UDS）不经过网卡，链路 down 不应触发同机 peer 的 `link_down`。实现上 drop 仅针对"跨机 TCP/UDP 对端"；同机对端由 registry 心跳判死（现有）。
2. **linkUp ≠ 对端可达**：本端网线插着但对端机器关机，链路仍是 up。此类场景由心跳路径（`keepalive_timeout`）负责上报——两条路径互补，reason 可区分"网线问题"（`link_down`）与"对端失联"（`keepalive_timeout`）。
3. **多网卡与 VLAN**：v1 用"任一活动网卡"做全局判定（够覆盖单网线场景）；对端绑定特定网卡的多网卡精细判定留待 v2（需记录每 peer 的出接口，`Endpoint` 已有 `@if=` 解析可复用）。
4. **心跳流量**：默认 1s 一帧 32B ≈ 256bps/连接，可忽略；`keepalive_ms=0` 可整体关闭（关闭后退化为纯 keepalive 选项 + 链路监控）。
5. **回调线程约束**：`NetworkInformation::set_callback` 与 `set_peer_event_callback` 均在内部线程触发（与 yynet 语义一致），文档标注"回调内不要做耗时操作、不要直接调 Middleware 阻塞接口"。
6. **不改变 BestEffort/Reliable 语义**：断线期间 BestEffort 帧照常丢弃计数；恢复后从"当前"继续，不补发。

---

## 8. 测试方案

### 8.1 catch_test 单元/本机用例

| 用例 | 内容 |
|---|---|
| `test_network_information` | 链路状态枚举（回环排除）、状态快照字段、变化才回调、start/stop 幂等；`--iface` 不可用环境 SKIP（返回 77） |
| `test_link_monitor_e2e` | **需要 root**：`ip link set <iface> down/up` 模拟拔插网线。断言：down 后 ≤ 3s 收到 `PeerEventInfo{reason="link_down", code=TransportLinkDown}`；up 后 ≤ 3s pub/sub 恢复收流 |
| `test_keepalive_e2e` | 无 root 场景：kill -9 对端 → 秒级收到 `keepalive_timeout`（验证心跳判死，不依赖 TCP 重传超时） |
| `test_publish_error` | 对端下线后 publish 返回 false 且 `last_error()==TransportLinkDown/NoRoute` |

### 8.2 真实拔线验证（设备上）

两台设备 A/B 跑 `comm_demo`（跨机 pub/sub + RPC），中途拔/插 B 的网线，观察：

- A 端 logcat/日志：秒级 `[peer] node-B link_down (3009)`；
- B 端：恢复后 ≤ 2s 重新收齐 A 的订阅流，无需重启。

---

## 9. 分期实施

| 阶段 | 内容 | 交付 |
|---|---|---|
| **M1 错误上报 + 心跳** | `MSG_PING/PONG` 心跳落地（keepalive_ms/peer_timeout_ms 消费）；TCP keepalive 选项；错误码 3009/3010；PeerDown 带 reason+code；Middleware `set_peer_event_callback`；Publisher `last_error` | G1 达成：秒级结构化报错 |
| **M2 链路监控类** | PAL `list_iface_states/default_route`；`NetworkInformation`（yymw 版）；demo `network_demo`；CoreBackend 集成 link_down 判死 | G1 增强：拔线即时上报 `link_down` |
| **M3 恢复编排** | link-down 暂停重拨 / link-up **重触发启动握手**（立即 `autoconnect_scan` + beacon 通告连发 N 拍 + 静态目标清退避重拨）；（Linux/Android）netlink 事件监听；多网卡精细判定（v2） | G2 达成：恢复 ≤ 1s |

M1/M2 可并行开发（无依赖）；M3 依赖 M2 的回调挂点。整体不触碰线协议帧格式（心跳复用既有帧类型），对已部署对端**向后兼容**（老对端忽略未知帧？——否：`MSG_PING` 老对端已有处理或忽略，`frame_codec` 解码按 type 分发，未知/未处理类型静默跳过即可）。

---

## 10. 设计决策记录

| 决策 | 备选 | 理由 |
|---|---|---|
| 心跳用应用层帧而非仅 TCP keepalive | 仅内核 keepalive | 应用层心跳对 IPC/UDP 面同样可用、reason 更语义化、且 keepalive_ms 配置已有既定语义 |
| 链路监控独立类 + CoreBackend 内部实例 | 只做内部探测不暴露 | 对齐 yynet API 降低跨库心智成本；应用可自建网络面板；测试可单测 |
| `ProbeMode::None` 默认不探测外网 | 默认 Online 语义 | 设备间直连/无网关场景外网探测必然失败，会误报"网络不可用" |
| link-up 重触发启动握手而非新增逐对端重拨编排 | 为每个断开的 peer 记录目标并逐个重拨 | 零配置建连（registry 扫描 + beacon 匹配 + 发起方裁决 + 在途去重）已解决"如何建、谁建、防重复"；恢复只需重放这套既有流程，实现量最小且覆盖所有建连路径（静态/registry/discovery） |
| link-up 事件驱动而非缩短退避周期 | 退避封顶调小 | 事件驱动精确且不空转；缩短退避在长断线时产生大量无效连接尝试 |
| reason 字符串沿用既有体系追加 | 改用结构化枚举透传 | on_dead 的 reason 已是 string 契约（bye/leave/lease_timeout/disconnect），追加最小侵入 |
