# yymw 使用指南

> 本文档面向 **xms_service 集成开发者** 和 **yymw examples 使用者**。
> 源仓库: `/mnt/hdd_data/05-git/yymw`  |  集成包: `3rd/yymw`

---

## 1. 它是什么

yymw 是一个**中间件框架**，提供：
- **发布/订阅**（pub/sub）—— 普通小消息 & 大帧分片（雷达点云等）
- **RPC 请求/应答**
- **共享内存加速**（同机 IPC，支持 Linux POSIX SHM、Android ashmem、QNX SHM、FdChannel）
- **跨平台** linux-x64 / android-arm64 / qnx-aarch64

底层传输后端是 **zenoh**：PC 用 zenoh-c（Rust 实现），Android/QNX 用 zenoh-pico（C 实现）。

---

## 2. 快速上手

### 2.1 C++ 集成（在你的 CMake 工程里）

```cmake
# 方式 A: find_package（推荐，3rd/yymw 自带 cmake/yymw/ 配置）
find_package(yymw REQUIRED)
add_executable(my_app main.cpp)
target_link_libraries(my_app PRIVATE yymw::yymw)

# 方式 B: 手动 add_subdirectory
add_subdirectory(3rd/yymw)
target_link_libraries(my_app PRIVATE yymw)
```

### 2.2 Hello World: 发布 + 订阅

```cpp
#include <yymw/middleware.h>

int main() {
    yymw::Config cfg = yymw::Config::create_default();
    cfg.peer_mode = true;                      // 零配置自动发现
    cfg.shm.mode   = yymw::ShmMode::Auto;      // 超过 threshold 自动走 SHM

    auto& mw = yymw::MiddlewareFactory::get_or_create("demo");
    if (!mw.initialize(cfg)) return 1;

    auto pub = mw.create_publisher("demo/hello");
    auto sub = mw.create_subscriber("demo/hello",
        [](yymw::Subscriber&, const void* data, std::size_t size) {
            std::printf("收到 %zu 字节\n", size);
        });

    pub->publish("hello", 5);
    // sub 回调已触发...
}
```

### 2.3 预编译包目录结构

```
3rd/yymw/
├── CMakeLists.txt                 ← 集成入口
├── README.md
├── MANIFEST.txt                   ← 来源 commit + sha256 清单
├── USAGE.md                       ← 你正在读的这份文档
├── cmake/yymw/
│   ├── yymwConfig.cmake           ← find_package(yymw) 配置
│   └── android_getrandom_shim.c   ← Android NDK 兼容补丁
├── include/
│   ├── yymw/                      ← 公共 API
│   └── yyshm/                     ← 共享内存底层（仅高级用户）
└── lib/
    ├── linux-x64/     libyymw.a / libyymw.so      ← 后端 zenohc，.a 已合并
    ├── android-arm64/ libyymw.a                    ← 后端 zenohpico，.a 已合并
    └── qnx-aarch64/   libyymw.a / libyymw.so / libzenohpico.so
```

---

## 3. 通信模式（决定消息如何流动）

yymw 的 Config 里有四个关键字段决定底层行为：

| 字段 | 类型 | 说明 |
|------|------|------|
| `peer_mode` | bool | **零配置自动发现模式** |
| `listen_endpoint` | string | 本地监听地址 |
| `connect_endpoint` | string | 主动连接对端地址 |
| `multicast_interface` | string | 组播 scouting 用的网卡（多网卡时必填） |

### 3.1 模式速查

| 模式 | 怎么起 | 适用场景 |
|------|--------|----------|
| **peer 零配置** | `peer_mode=true` | 同局域网、单网卡、两端都能独立启动 |
| **显式 listen+connect** | 一端 `listen_endpoint="tcp/0.0.0.0:7447"`, 另一端 `connect_endpoint="tcp/对端IP:7447"` | PC 多网卡、跨子网、USB 共享网络 |
| **client 模式** | 只有 `connect_endpoint` | 有 zenoh router，yymw 只做客户端 |
| **多网卡显式组播** | `peer_mode=true` + `multicast_interface="网卡名或IP"` | PC 有多个 UP 网卡 |

### 3.2 命令行示例（scripts/pkg/ 里的可执行文件）

```bash
# ---- pub/sub ----
# 同机或同局域网单网卡: 零配置 peer mode
yymw_pub  --peer --size 1024 --shm disabled
yymw_sub  --peer --duration 6 --shm disabled

# 跨设备（PC 多网卡）: 显式 listen+connect
# 终端 A (PC):
yymw_sub  --peer --listen tcp/0.0.0.0:7447 --duration 8 --shm disabled
# 终端 B (Android):
yymw_pub  --peer --connect tcp/192.168.42.1:7447 --size 1024 --shm disabled

# 指定组播网卡
yymw_sub  --peer --multicast-interface 192.168.42.1 --duration 6
yymw_sub  --peer --multicast-interface enxc2ad6cc7175d --duration 6

# ---- RPC ----
# 需要 JSON 配置文件，示例见 scripts/pkg/
yymw_rpc_server rpc_server.json
yymw_rpc_client rpc_client.json hello

# ---- 大帧分片 (8M/256K = 32 chunks/frame) ----
yymw_chunk_pub --peer --listen tcp/0.0.0.0:7470 \
               --size 8M --chunk 256K --fps 5 --duration 6 --shm disabled
yymw_chunk_sub --peer --connect tcp/192.168.42.1:7470 --duration 5 --shm disabled
```

### 3.3 JSON 配置示例

```json
// rpc_server.json
{
  "peer_mode": true,
  "listen_endpoint": "tcp/0.0.0.0:7447",
  "connect_endpoint": "",
  "multicast_interface": "192.168.42.1"
}
```

---

## 4. ⚠️ 组播自动发现（peer mode）踩坑点

### 4.1 哪些情况下 peer mode 零配置直接能通

- 两端在**同一个子网**（同一个 WiFi AP、同一个交换机）
- PC **只有一个 UP 网卡**（或者主网卡就是你要的那个）
- 两端 peer_mode=true 同时起（没先后强依赖）

### 4.2 哪些情况下 peer mode 零配置会挂

| 症状 | 根因 | 解法 |
|------|------|------|
| 一端 `scouting 无结果 (-87)` 直接起不来 | zenoh-pico 纯 peer mode 无对端就失败 | 让对端先起，或显式 `listen_endpoint` |
| **两端 peer mode 都 listen 但互发消息 0 条** | PC 多网卡，zenohc 组播选错网卡 | 加 `multicast_interface=你要的那个` |
| **Android  peer mode 报 -87** | Android 组播 IGMP 没正确处理 | 让 PC 端先起 peer（会自动 listen），再让 Android 起 peer |
| **USB 共享网络**上 peer mode 零配置不通 | rndis0 虚拟网卡 IGMP 支持有限 | 用 **listen + connect** 显式跨，别依赖 scouting |

### 4.3 推荐的**生产稳妥做法**

两端各起的时候**同时指定 listen + 对端 connect**：

```cpp
// 终端 A (PC)
cfg.peer_mode      = true;
cfg.listen_endpoint  = "tcp/0.0.0.0:7447";
cfg.connect_endpoint = "tcp/安卓IP:7447";   // connect 到 B 端点

// 终端 B (Android)
cfg.peer_mode      = true;
cfg.listen_endpoint  = "tcp/0.0.0.0:7447";
cfg.connect_endpoint = "tcp/PC_IP:7447";    // connect 到 A 端点
```

这样**两端各自 listen 一个固定端口 + connect 对方**，完全绕开组播，任何网络环境（USB 共享、跨子网、VPN）都稳。

---

## 5. 共享内存（SHM）策略 —— 什么时候走 SHM

### 5.1 自动判定逻辑

```cpp
cfg.shm.mode      = yymw::ShmMode::Auto;  // 默认
cfg.shm.threshold = 1024;                // 小于此值走 TCP, 大于走 SHM
```

- `shm.mode = Auto` → 运行时检测平台能力
- **同机 pub/sub** → 消息大小 `>= threshold` 自动走 SHM（IPC），否则走 TCP 内循环
- **跨设备 pub/sub** → SHM 自动 fallback 为 TCP（远端不能 attach 本地内存段）

### 5.2 跨设备 pub/sub 必加 `--shm disabled`

这是**最常见坑**。pub 端默认 `shm=yes`，但把 SHM handle 发给对端后对端 attach 不上：

```
pub 端: shm=yes, 发布了
sub 端: 收到 0 条 (因为 SHM attach 失败被丢掉)
```

**解决**：跨设备 pub/sub 两端都加 `--shm disabled`：

```bash
# 跨 PC ↔ Android
yymw_pub --peer --listen tcp/0.0.0.0:7447 --size 1024 --shm disabled
yymw_sub --peer --connect tcp/对端IP:7447 --duration 8 --shm disabled
```

### 5.3 shm.mode 四个值

| 值 | 行为 | 适用平台 |
|----|------|----------|
| `Auto` | 运行时检测，能 Native 就 Native | 全部 |
| `Native` | 强制用后端原生 SHM（zenoh native） | Linux、QNX |
| `External` | 用 yymw 自带共享内存实现（Posix SHM / ashmem / FdChannel） | Android (ashmem)、Linux、QNX |
| `Disabled` | **强制走 TCP**（跨设备必须用） | 全部 |

---

## 6. 大数据分片（chunked）

当单帧很大（雷达点云、摄像头帧 MB 级），用 `ChunkedPublisher / ChunkedSubscriber`：

```cpp
auto chunk_pub = mw.create_chunked_publisher("radar/points", /*chunk_size=*/256*1024);
auto chunk_sub = mw.create_chunked_subscriber("radar/points",
    [](uint64_t frame_id, const void* data, std::size_t size) {
        // 拿到完整帧，已重组校验
    });

chunk_pub->publish(frame_data.data(), frame_data.size());
```

**规则**：
- pub 端帧大小随意，chunk_size 决定分片粒度（128K~1M 推荐）
- sub 端**等完整帧收齐后**才回调，每帧带 frame_id + 确定性格式校验
- pub/sub 两端必须**完全相同的 chunk_size + 校验 pattern**（目前硬编码，后续开放配置）
- 跨设备必须加 `shm.disabled`（同 pub/sub）

### chunked 命令行

```bash
# Android 发 8M 帧 / 256K 分片 / 5fps
yymw_chunk_pub --peer --listen tcp/0.0.0.0:7470 \
               --size 8M --chunk 256K --fps 5 --duration 6 --shm disabled

# PC 收
yymw_chunk_sub --peer --connect tcp/192.168.42.129:7470 \
               --duration 5 --shm disabled
```

---

## 7. RPC

RPC 需要显式 JSON 配置（因为命令行参数不够表达）：

```json
{
  "peer_mode": true,
  "listen_endpoint": "tcp/0.0.0.0:7447"
}
```

```cpp
// Server
auto server = mw.create_rpc_server("math",
    [](const std::string& req) -> std::string {
        if (req == "ping") return "pong";
        return "echo:" + req;
    });

// Client
auto client = mw.create_rpc_client("math");
std::string reply = client->call("ping");   // "pong"
```

---

## 8. 安装目录更新

### 8.1 一键同步脚本

```bash
# 编译 + 打包 + 全量同步到 3rd/yymw
bash /mnt/hdd_data/03-Project/01-xms/work_code/temp_scripts/sync_yymw.sh all --clean

# 只编 Android
bash sync_yymw.sh android

# 只编 PC
bash sync_yymw.sh linux
```

脚本内部会调 `scripts/package.sh`（源仓库），然后增量同步到 `3rd/yymw/`，自动刷新 include / cmake / 目标平台 lib，其它平台的 lib 保留不动。

### 8.2 手动步骤

```bash
cd /mnt/hdd_data/05-git/yymw

# 三平台全量打包 (会自动重编)
bash scripts/package.sh --platform linux-x64 --platform android-arm64 \
                        --platform qnx-aarch64 --clean

# 拷贝到 xms
DEST=/mnt/hdd_data/03-Project/01-xms/work_code/workspace/xms_service/lk2a_8775_meter/3rd/yymw
cp -a dist/yymw/* "$DEST/"

# 在 xms 工程里重新 cmake 配置即可生效
```

---

## 9. 命令行示例总表

所有可执行文件支持的通用参数：

| 参数 | 说明 |
|------|------|
| `--peer` | peer mode（零配置自动发现） |
| `--listen tcp/0.0.0.0:PORT` | 显式监听 |
| `--connect tcp/IP:PORT` | 显式连接 |
| `--multicast-interface IP_or_name` | 指定组播 scouting 用的网卡 |
| `--shm auto\|native\|external\|disabled` | SHM 策略（**跨设备必须 disabled**） |
| `--duration SEC` | 运行时长（sub/chunked_sub） |
| `--size BYTES` | 消息/帧大小（pub/chunked_pub），支持 `1024 / 1M / 8K` |
| `--chunk BYTES` | 分片大小（chunked），支持 K/M 后缀 |
| `--fps N` | chunked_pub 发送帧率 |
| `--topic KEYEXPR` | 订阅/发布主题 |
| `--pool --slot-size N --slots N` | 池化分配（降低碎片） |

可执行文件清单：

| 文件 | 作用 | 平台 |
|------|------|------|
| `yymw_pub` | 简单发布（带 SHM 演示） | 全部 |
| `yymw_sub` | 简单订阅（带 SHM 演示） | 全部 |
| `yymw_rpc_server` | RPC 服务端（需 JSON 配置） | 全部 |
| `yymw_rpc_client` | RPC 客户端（需 JSON 配置） | 全部 |
| `yymw_chunk_pub` | 大帧分片发布 | 全部 |
| `yymw_chunk_sub` | 大帧分片订阅 | 全部 |
| `yymw_file_pub` / `yymw_file_sub` | 文件分片传输演示 | 全部 |
| `yymw_video_pub` / `yymw_video_sub` | 视频流演示 | 全部 |
| `yymw_mcast_discovery` | 组播发现演示 | 全部 |

---

## 10. 快速故障诊断

| 症状 | 诊断命令 | 根因 | 解法 |
|------|----------|------|------|
| `initialize failed` | 看 stderr 是否有 `ZException: -87` | pico peer mode 找不到对端 | 让对端先起，或显式 `listen` |
| pub 发了 sub 0 条 | pub 加 `--shm disabled` 重试 | 跨设备 SHM handle attach 失败 | `--shm disabled` |
| 两端 peer mode 起了 0 条 | 加 `--multicast-interface <USB网卡>` | PC 多网卡 scouting 选错 | 指定正确网卡 |
| Android peer mode `-87` | 让 PC 端先起 peer | pico 需要 peer 预先存在 | PC 先起 → Android 再起 |
| peer mode 全挂 | 用显式 listen+connect | USB 共享/跨子网 IGMP 不行 | 用 listen+connect 组合 |
| chunked 统计 `bad>0` | pub/sub 的 chunk_size 必须一致 | 分片粒度不一致 | 保证两端 chunk_size 相同 |
| RPC `initialize failed` | `rpc_*.json` 没写 peer_mode | JSON 缺必要字段 | 参照第 3.3 节模板 |

---

**源仓库 commit**: 见 `MANIFEST.txt`
**打包脚本**: `scripts/package.sh`
**同步脚本**: `sync_yymw.sh`
