# yymw 使用指南（自研 core 后端预编译包）

> 面向 `xms_service` 集成开发者与 yymw examples 使用者。
> 源仓库：`/mnt/hdd_data/05-git/yymw`（`backend-selfbuilt` 分支） → 集成包：`3rd/yymw`

---

## 1. 它是什么

yymw 提供发布/订阅、RPC、共享内存加速（POSIX / ashmem / QNX / fd 通道）和跨平台支持（linux-x64 / android-arm64 / qnx-aarch64）。传输层是**自研 core 后端**：TCP + UDP/IPC 传输、周期信标发现、租约掉线检测，零第三方传输依赖。

## 2. C++ 集成

```cmake
list(APPEND CMAKE_PREFIX_PATH ${CMAKE_SOURCE_DIR}/3rd/yymw/cmake)
find_package(yymw REQUIRED)
target_link_libraries(my_app PRIVATE yymw::yymw)
```

`yymw::yymw` 默认指向静态库 `libyymw.a`（自包含）；设置 `-DYYMW_USE_SHARED=ON` 后指向 `libyymw.so`，并把 `YYMW_RUNTIME_LIBS` 中的 .so 随可执行文件部署。

```cpp
#include <yymw/middleware.h>

int main() {
    yymw::Config cfg = yymw::Config::createDefault();
    cfg.listen_endpoint = "tcp/0.0.0.0:7447";

    yymw::Middleware mw;
    if (!mw.initialize(cfg)) return 1;

    auto pub = mw.createPublisher("demo/hello");
    auto sub = mw.createSubscriber("demo/hello",
        [](const yymw::Message& m) {
            std::printf("收到 %zu 字节 (来自 %s)\n",
                        m.size(), m.sender().c_str());
        });
    (void)sub;
    pub->publish("hello");
}
```

更完整的示例见源仓库 `demo/`（`comm_demo`、`net_pubsub_demo`、`big_frame_demo`、`fanout_demo`、`acl_demo`、`rpc_demo`、`config_demo` 等）及 `docs/设计文档.md`。

## 3. 进程内类型化消息总线（inproc）

> 适用：同进程多线程组件间零拷贝传递共享对象（`std::shared_ptr<const T>`）；需要时自动与同系统 SHM / 跨进程 / 跨设备订阅者共享同一份数据。详细设计与取舍见 `docs/进程内类型化总线设计.md`，配置见 `Config::advanced.inproc`（兼容别名 `Config.inproc`）/ JSON `advanced.inproc`（旧根级 `inproc` 兼容）。

### 3.1 纯本地：共享智能指针零拷贝扇出

类型化本地 API 不要求 `initialize()` 成功；每个 `Middleware` 懒创建一份 `LocalBus`（`advanced.inproc.enabled=false` 时相关 API 返回空句柄/nullptr）。

```cpp
#include <cstdio>
#include <yymw/middleware.h>

struct Detection {
    int x = 0, y = 0, score = 0;
    Detection() = default;
    Detection(int x_, int y_, int s) : x(x_), y(y_), score(s) {}
};

int main() {
    yymw::Middleware mw;

    // 同一类型可被多个线程/组件订阅；lambda 参数为 std::shared_ptr<const T>
    auto subA = mw.subscribe<Detection>("algo/*",
        [](std::shared_ptr<const Detection> d) {
            // 与发布者共享同一对象，零拷贝；回调按订阅独立 strand 串行 FIFO
            std::printf("A: %d\n", d->score);
        });
    auto subB = mw.subscribe<Detection>("algo/det",
        [](std::shared_ptr<const Detection> d, const std::string& topic) {
            std::printf("B: %s -> %d\n", topic.c_str(), d->score);
        });

    // 纯本地发布者：不编码、不触达后端（不需要网络初始化）
    auto pub = mw.createLocalPublisher<Detection>("algo/det");
    auto d = mw.acquire<Detection>(1, 2, 95); // 走帧池（可选）
    pub->publish(d);
    pub->publish(Detection{3, 4, 88});        // 本地存在订阅时会物化共享对象
    mw.emplace<Detection>("algo/det", 5, 6, 77);

    // 订阅句柄 RAII，reset/析构自动退订；可安全晚于 LocalBus 析构
    subA.reset();
}
```

也可直接构造独立总线，不依赖 `Middleware`：

```cpp
#include <yymw/typed_bus.h>

yymw::InprocConfig opts;
opts.workers = 2;
opts.queue_capacity = 1024;
opts.overflow = "drop_oldest"; // 或 "drop_newest"
yymw::LocalBus bus(opts);
auto sub = bus.subscribe<Detection>("algo/**", [](std::shared_ptr<const Detection>) {});
bus.emplace<Detection>("algo/det", 1, 2, 95); // 从帧池构造并发布
auto st = bus.stats(); // published/delivered/dropped/callback_errors/...
auto ps = bus.poolStats<Detection>(); // capacity/slots/inUse/recycled/fallback
```

### 3.2 带 Codec：本地 + 跨进程/跨设备同时发布

`subscribe<T>(pattern, handler)` 默认只收本地源；需要接收其他进程/设备消息时使用 `SourceMask` + Codec：

```cpp
#include <cstdio>
#include <cstring>
#include <vector>
#include <yymw/middleware.h>

struct Detection {
    int x = 0, y = 0, score = 0;
    Detection() = default;
    Detection(int x_, int y_, int s) : x(x_), y(y_), score(s) {}
};

struct DetectionCodec {
    static constexpr bool kShmCapable = true; // 可选：支持 SHM 主表示
    bool encode(const Detection& v, std::vector<std::uint8_t>& out) const {
        // 显式序列化（不要 memcpy 含指针/容器的结构体）
        out.resize(12);
        std::memcpy(out.data(), &v.x, 4);
        std::memcpy(out.data() + 4, &v.y, 4);
        std::memcpy(out.data() + 8, &v.score, 4);
        return true;
    }
    bool decode(const yymw::Message& m, Detection& out) const {
        if (m.size() < 12) return false;
        std::memcpy(&out.x, m.data(), 4);
        std::memcpy(&out.y, m.data() + 4, 4);
        std::memcpy(&out.score, m.data() + 8, 4);
        return true;
    }
    std::size_t shmSize(const Detection&) const { return 12; }
    bool encodeShm(const Detection& v, void* dst, std::size_t size) const {
        if (!dst || size < 12) return false;
        auto* p = static_cast<std::uint8_t*>(dst);
        std::memcpy(p, &v.x, 4);
        std::memcpy(p + 4, &v.y, 4);
        std::memcpy(p + 8, &v.score, 4);
        return true;
    }
};

// 接前文：yymw::Middleware mw; 需要跨进程时先 mw.initialize(cfg)
// 并确保 advanced.inproc.enabled=true
auto pub = mw.createTypedPublisher<Detection, DetectionCodec>("algo/det", DetectionCodec{});
// 发布：本进程类型订阅者收到 shared_ptr<const T>；有同系统 SHM 订阅者时走
// ShmFanout（payload 只写一片 SHM，本地与其他进程共享同一片数据）；
// 否则按需只编码一次走普通 Publisher（保留自动分块）。
pub->publish(Detection{1, 2, 95});
std::printf("mode=%d encoded=%llu\n", (int)pub->lastMode(),
            (unsigned long long)pub->encodedCount());

// 远端类型订阅：Remote 经 Subscriber 分块重组后 decode，并汇入同一 strand
// SourceMask::All = 本地 + 远端都收
auto remoteSub = mw.subscribe<Detection, DetectionCodec>(
    "algo/det", [](std::shared_ptr<const Detection> d) { /* ... */ },
    yymw::SourceMask::All, DetectionCodec{});
```

- 简单 POD 可直接使用 `yymw::TrivialCodec<T>`（要求 `T` trivially copyable，仅适合同 ABI/同字节序场景）；含指针、STL 容器、跨平台结构体必须自定义 Codec。
- `TypedPublisher` 自身计数：`publishedCount()` / `encodedCount()` / `encodeFailures()` / `lastMode()`（`LocalShared`、`RemoteOnly`、`ShmFanout`）/ `lastError()`；`LocalBus::stats()` 提供 `dropped`、`type_mismatch`、`callback_errors`、`decode_failures` 等。
- 若类型含大块 payload，`T` 内成员可用 `yymw::ShmBuffer` 承载：`ShmFanout` 下发布端 `Codec::encodeShm` 写入 SHM，本进程及远端 `Codec::decode` 通过 `shmBufferView(m, offset, length)` 得到指向同一片 SHM 的只读零拷贝视图（`m.isShm()` 为真时使用），引用计数由 `SegmentPtr` 保活。
- `createLocalPublisher` 不触达后端、不触发本机主题登记/自动建连；`createTypedPublisher` 在网络已初始化时会创建字节 `Publisher`，存在跨进程/跨设备订阅者时才会实际编码发送。
- `advanced.inproc` JSON 配置（旧根级 `inproc` 兼容）：`enabled`（默认 true）、`workers`（默认 1）、`queue_capacity`（默认 1024）、`overflow`（`drop_oldest`/`drop_newest`）、`pool_capacity`（0 = 自动按 `queue_capacity/4`）、`enable_frame_pool`（默认 true）。
- 进程内类型化路径（`LocalBus`）不接 ACL；远端类型订阅代理注册到后端时仍按 `acl` 校验。

## 4. 常用配置

配置分两层：`Config` 顶层为普通参数（傻瓜互联通常无需配置），`Config::advanced` 为高级参数；JSON 根级放普通参数、`advanced{}` 放高级参数，旧根级 section 仍兼容解析。下表以 C++ 规范路径为主（JSON 对应 `advanced.<段名>`）。

### 4.1 普通参数

| 字段 | 说明 |
|------|------|
| `node_name` / `uuid` | 节点名（空 = 自动生成）/ 节点唯一标识（空 = 自动生成） |
| `listen_endpoint` / `connect_endpoint` | TCP 监听 / 主动连接端点，如 `tcp/0.0.0.0:7447` |
| `qos_default` / `qos_topics` | 全局 QoS 默认与 topic 级规则 |
| `acl` | 访问控制 allow/deny 规则（节点名 / IP/CIDR / topic） |
| `log.level` | 日志级别（对应 `YYMW_LOG`；JSON 支持 `none/fatal/critical/error/warning/notice/info/debug/trace`） |

### 4.2 高级参数（`advanced.*`）

| 字段 | 说明 |
|------|------|
| `advanced.net.interfaces` | 参与收发、组播的网卡 IP 列表；多网卡时显式指定 |
| `advanced.net.ipc_mode` | 同机数据通道模式：`"uds"`（默认，同机进程间数据帧走 Unix domain socket，控制面仍走 TCP）/ `"tcp"` 或 `"off"`（关闭 UDS，同机走 TCP 回环） |
| `advanced.net.ipc_dir` | UDS 绑定目录（仅 QNX/文件路径平台生效）；优先级：显式 `advanced.net.ipc_path` > `advanced.net.ipc_dir` > `YYMW_IPC_DIR` > 平台默认 |
| `advanced.net.ipc_path` | UDS 绑定路径；空 = 自动生成（Linux/Android 抽象命名空间套接字忽略目录；QNX 目录优先级：`advanced.net.ipc_dir` → `YYMW_IPC_DIR` → `/tmp`）。以 `@` 开头 = Linux 抽象套接字（无文件系统权限问题，Android 跨 uid 场景推荐） |
| `advanced.shm.qnx_typed_memory` | QNX typed memory 配置：`enabled` / `device_path`（对应 `YYMW_ENABLE_QNX_TYPED_MEM` / `YYMW_QNX_TYPED_MEM_PATH`） |
| `advanced.net.ipc_rcvbuf_bytes` | UDS 接收缓冲字节数（`SO_RCVBUF`，默认 4MB，`0` = 系统默认）。大帧高吞吐场景建议调大；内核实际值受 `net.core.rmem_max` 截顶 |
| `advanced.net.ipc_sndbuf_bytes` | UDS 发送缓冲字节数（`SO_SNDBUF`，默认 4MB，`0` = 系统默认）。内核实际值受 `net.core.wmem_max` 截顶 |
| `advanced.registry.auto_connect` | 零配置同机 topic 自动建连（默认开）：节点把 pub/sub 主题写入本机全局注册表，周期扫描匹配（订阅 pattern × 对端 pub、本机 pub × 对端 sub）后自动直连 `127.0.0.1:ctrl_port`；**同机任何节点崩溃重启，经注册表新槽自动重建连接，无需配置对端 IP、无需 discovery**。未配置任何监听端点时节点会自动监听临时端口。设 `false` 关闭 |
| `advanced.registry.startup_policy` / `advanced.registry.fallback` | 启动策略：`retry`（默认）/ `strict` / `fallback`（注册表不可用时经 Loopback Directory 同机互联） |
| `advanced.discovery.scope` | 发现作用域（默认 `all`）：`local` = 不启动网络 beacon，同机走注册表、跨设备数据全部经路由链（`advanced.router.peers` 静态互联）中继，业务节点零跨设备配置（DESIGN §9.5/§18.7） |
| `advanced.discovery.unicast_peers` | 组播不可用时的静态 peer 列表（静态单播 beacon 兜底） |
| `advanced.discovery.host_id` | 共享内存域 ID：同 `host_id` 才走同机 SHM 零拷贝与 UDS 通道 |
| `advanced.router.peers` | router 静态互联对端列表（如 `"192.168.42.1:7447"`），持久重连自动恢复，不依赖 beacon 发现；建议链式/星型部署，避免成环 |
| `advanced.shm.mode` / `advanced.shm.threshold` | 共享内存模式与自动切换阈值 |
| `advanced.inproc.enabled` / `advanced.inproc.workers` / `advanced.inproc.queue_capacity` | 进程内类型化总线开关、工作线程数、每个订阅队列容量（默认 1 线程 / 1024）；`enabled=false` 时 `localBus()` 返回空 |
| `advanced.inproc.overflow` | 订阅队列满策略：`drop_oldest`（默认，丢最旧）或 `drop_newest`（丢弃新消息）；非法值告警并回退 `drop_oldest` |
| `advanced.inproc.pool_capacity` / `advanced.inproc.enable_frame_pool` | 帧池容量（0 = 自动按 `queue_capacity/4`）与开关（默认开启）：`acquire<T>()` 优先复用槽位，池满回退堆分配并计数 |

同机传输说明：同机大帧（≥ `advanced.shm.threshold`）数据面走共享内存零拷贝，描述符帧与小于阈值的数据帧默认走 UDS（`advanced.net.ipc_mode="uds"`）；诊断计数见 `stats().ipc_sent / ipc_recv`，收到的消息 `Message::transport()` 标注为 `"ipc"`。

断线重连：静态连接目标（`connect_endpoint`、定向订阅端点）为持久重连目标——对端崩溃/重启后自动带退避重拨（200ms→2s 封顶，不设上限直至 shutdown），重连后订阅关系与 RPC 服务自动重放恢复，无需应用干预；开启 discovery 时对端重启后还会经重新发现兜底。断连窗口内的消息不缓存补发（丢帧计入 `stats().net_dropped`）。

发布早于订阅端点传播时，第一批消息可能丢失（订阅注册竞态），业务侧需按 DESIGN §13.3 处理。

环境变量：`libyymw` 只提供结构体配置 API（`Config` + `initialize(const Config&)`），不包含 JSON 解析器；如需统一应用环境变量，调用 `yymw/environment.h` 的 `applyEnvironment(cfg, yymw::EnvApplyMode::FillMissing)`。权威变量清单（6 个）见 `environmentVariables()`：`YYMW_LOG`、`YYMW_HOST_ID`、`YYMW_REGISTRY_DIR`、`YYMW_IPC_DIR`、`YYMW_ENABLE_QNX_TYPED_MEM`、`YYMW_QNX_TYPED_MEM_PATH`。`yymw-router` 进程自带 yypack 配置解析（仅进程内使用，不进入本集成包头文件）。

## 5. 预编译包目录结构

```
3rd/yymw/
├── CMakeLists.txt                 ← 集成入口
├── README.md
├── MANIFEST.txt                   ← 来源 commit + sha256 清单
├── USAGE.md                       ← 本文档
├── cmake/yymw/yymwConfig.cmake    ← find_package(yymw) 配置
├── include/{yymw,yyshm}/          ← 头文件
└── lib/
    ├── linux-x64/     libyymw.a / libyymw.so
    ├── android-arm64/ libyymw.a / libyymw.so
    └── qnx-aarch64/   libyymw.a / libyymw.so
```

## 6. 更新产物

```bash
# 在 yymw 源仓库重新编译打包（可只选需要的平台）
scripts/package.sh --platform linux-x64 --platform android-arm64 --platform qnx-aarch64

# 增量同步到 xms 工程 3rd/yymw（默认全平台，可用 linux|android|qnx|all 限制）
/mnt/hdd_data/05-git/temp_scripts/sync_yymw.sh linux
```

同步脚本会刷新 `include/`、`cmake/`、`CMakeLists.txt`、`README.md`、`MANIFEST.txt`、`USAGE.md`，并仅更新本次构建平台的 `lib/<平台>/`，最后逐一比对 sha256。刷新后 xms 工程重新 cmake 配置即可生效。
