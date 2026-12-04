# 09 yymw 标准配置格式（schema v1）

## 设计原则

1. **后端编译期单选**：`libyymw.so` 构建时通过 `YYMW_TRANSPORT=zenoh|nng` 确定唯一后端，
   发布版只含一个后端。配置文件**不含 `backend` 字段**，应用不感知、不配置、不运行时切换。
2. **配置只描述传输参数**：端点、QoS、共享内存、分块、发现等，全是数据。
3. **分组为标准、扁平为兼容**：推荐 `node{}` / `transport{}` 分组写法；早期把字段放顶层的
   扁平写法仍被接受，且分组优先级更高（同名键分组覆盖顶层）。
4. **版本化**：顶层 `schema_version`（缺省按 1）。超过本库支持上限直接报错并提示升级，
   避免新配置在旧库上被按旧语义静默误读。
5. **未知键忽略**：残留的 `backend` 等历史键不报错、不影响解析。

## 应用侧用法（零代码改动）

```cpp
yymw::Middleware& mw = yymw::MiddlewareFactory::get_or_create("my-app");
mw.initialize("/etc/xms/yymw.json");   // 只给文件路径，不碰后端
// 或程序内构造 Config 后 mw.initialize(cfg);  两者等价，文件版便于部署期改参数
```

换 zenoh↔nng = 换发布的 `libyymw` 构建，**不改 json、不改代码**。

## 标准格式

```json5
{
  "schema_version": 1,

  "node": {                          // 节点身份 / QoS（后端无关）
    "uuid": "xms-meter",             // 空则自动生成
    "reliability": "reliable"        // reliable | best_effort
  },

  "transport": {                     // 连接参数（各后端按需取用，不相关项忽略）
    "connect_endpoint": "tcp/192.168.42.1:7447",   // 去连接对端（client 侧）
    "listen_endpoint":  "tcp/0.0.0.0:7447",        // 本机监听（server 侧）
    "peer_mode": false,              // 仅 zenoh-pico：强制 peer 组网
    "peer_listen_port": 7448,        // zenoh-pico peer 自动补开的端口
    "connect_retry_ms": 30000,       // 仅 zenohc：open 失败重试窗口
    "multicast_interface": "",       // 仅 zenoh：组播 scouting 网卡
    "rpc": {                         // 仅自带 REQ/REP 的后端（如 nng）；zenoh 用 key expr
      "listen_endpoint": "tcp://*:7455",
      "connect_endpoint": "tcp://192.168.42.1:7455"
    }
  },

  "shm": {                           // 共享内存（详见 docs/02）
    "mode": "auto",                  // auto | native | external | disabled
    "threshold": 4096,               // 小于此字节直接拷贝，不分配 shm
    "segment_size": 67108864,        // 64 MiB
    "max_chunk": 33554432,           // 32 MiB
    "alignment": 64,
    "fallback_copy": true,           // External 额外发一份普通副本给非 SHM 订阅者
    "zero_copy_receive": true,
    "allow_native": true,            // 仅 Linux+zenohc 生效
    "protocols": [],                 // 空 = 平台默认（posix / ashmem / qnx-posix）
    "alloc_mode": "oneshot",         // oneshot | pooled
    "pool_slot_size": 8388608,       // pooled：单 slot 字节；0 = 按首帧自动
    "pool_slot_count": 8,            // pooled：slot 数（≤64）
    "pool_wait_ms": 1000,            // pooled：池满等待
    "pool_retire_grace_ms": 200,     // pooled：发布端延迟回收
    "retire_grace_ms": 3000,         // oneshot：段延迟回收
    "dedup_window": 1024,
    "name_prefix": "yymw",
    "fd_channel": "",                // 空 = 自动生成
    "fd_timeout_ms": 1000,
    "allow_any_peer_uid": false,     // 跨 uid attach 需显式打开
    "device": ""                     // Custom Provider 设备节点
  },

  "chunked": {                       // 大消息自动分块（拷贝模式）
    "enabled": true,
    "threshold": 2048,               // 超过则分块；nng 单条可达 1GiB，一般无需
    "chunk_size": 1400
  },

  "discovery": {                     // 节点发现 / 掉线（仅自带发现的后端，如 nng；zenoh 忽略）
    "listen_endpoint": "tcp/0.0.0.0:7460",   // 本节点信标监听
    "peers": ["tcp/192.168.42.129:7460"],     // 静态对等信标端点（车机拓扑固定）
    "beacon_ms": 1000,
    "lease_ms": 3000,                // 租约：超时未收到信标判掉线，建议 ≥3×beacon_ms
    "host_id": "",                   // 共享内存域 ID；空 = 自动（YYMW_HOST_ID→boot_id→machine-id）
    "metadata": ""                   // 本节点业务不透明元数据（视频格式等，由应用解释）
  }
}
```

## 后端差异速查

| 字段 | zenoh | nng |
|---|---|---|
| `transport.connect_endpoint` / `listen_endpoint` | 生效 | 生效（`to_nng_url` 自动把 `tcp/host:port` 转 `tcp://host:port`） |
| `transport.peer_mode` / `peer_listen_port` / `connect_retry_ms` / `multicast_interface` | 生效 | 忽略 |
| `transport.rpc.*` | 忽略（service 用 key expression） | 生效（REQ/REP 端点） |
| `discovery.*` | 忽略（zenoh 有 scouting/liveliness） | 生效（周期信标 + 租约补齐发现与掉线） |
| `shm.*` | 生效（含 native 模式） | 传输面当前回退堆拷贝；shm 面为后续适配 |
| `chunked.*` | 生效（pico batch 上限逼出分块） | 通常无需（单条消息原生可达 1GiB），保留可选 |

## 端点格式

- **zenoh 风格**：`tcp/host:port`、`ipc/path`（单斜杠）。
- **nng 风格**：`tcp://host:port`、`ipc:///path`（双斜杠）。
- 配置里**统一写 zenoh 风格即可**，nng 后端内部自动转换；已是 nng 风格则原样使用。

## 兼容与迁移

- 旧扁平配置（`uuid` / `connect_endpoint` 放顶层）无需改动即可继续加载。
- 新配置推荐分组；`backend` 字段已从 schema 移除，历史配置里的该键被忽略。
- `schema_version` 缺失按 1 处理；设置超过库支持的版本会明确报错。

## 构建：选定发布后端

```bash
# 默认 zenoh（PC=zenohc，Android/QNX=zenohpico）
cmake -S . -B build -DYYMW_TRANSPORT=zenoh

# 发布 nng 单后端版（core 直接编入 nng、链 libnng，不依赖 zenoh-c）
cmake -S . -B build-nng -DYYMW_TRANSPORT=nng \
      -DYYMW_NNG_INCLUDE_DIR=/path/nng/include \
      -DYYMW_NNG_LIBRARY=/path/nng/libnng.a      # 共享 libyymw.so 需 PIC 版 libnng
```

> 注：`libyymw.so` 为共享库时，链入的 `libnng.a` 必须是 `-fPIC` 构建
> （nng 侧 `-DCMAKE_POSITION_INDEPENDENT_CODE=ON`）。arm64/Android 默认即 PIC。
