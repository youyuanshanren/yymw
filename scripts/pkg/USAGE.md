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
    yymw::Config cfg = yymw::Config::create_default();
    cfg.listen_endpoint = "tcp/0.0.0.0:7447";

    auto& mw = yymw::MiddlewareFactory::get_or_create("demo");
    if (!mw.initialize(cfg)) return 1;

    auto pub = mw.create_publisher("demo/hello");
    auto sub = mw.create_subscriber("demo/hello",
        [](yymw::Subscriber&, const void* data, std::size_t size) {
            std::printf("收到 %zu 字节\n", size);
        });
    (void)sub;
    pub->publish("hello", 5);
}
```

更完整的示例见源仓库 `examples/`（`comm_demo`、`net_pubsub_demo`、`big_frame_demo`、`fanout_demo`、`acl_demo`、`rpc_demo` 等）及 `docs/DESIGN.md`。

## 3. 常用配置

| 字段 | 说明 |
|------|------|
| `listen_endpoint` / `connect_endpoint` | TCP 监听 / 主动连接端点，如 `tcp/0.0.0.0:7447` |
| `net.interfaces` | 参与收发、组播的网卡 IP 列表；多网卡时显式指定 |
| `net.ipc_mode` | 同机数据通道模式：`"uds"`（默认，同机进程间数据帧走 Unix domain socket，控制面仍走 TCP）/ `"tcp"` 或 `"off"`（关闭 UDS，同机走 TCP 回环）。仅自研 backend 生效，zenoh 后端忽略 |
| `net.ipc_path` | UDS 绑定路径；空 = 自动生成（目录优先级：`YYMW_IPC_DIR` 环境变量 → Android 抽象命名空间套接字 → 桌面 `/tmp`）。以 `@` 开头 = Linux 抽象套接字（无文件系统权限问题，Android 跨 uid 场景推荐） |
| `net.ipc_rcvbuf_bytes` | UDS 接收缓冲字节数（`SO_RCVBUF`，默认 4MB，`0` = 系统默认）。大帧高吞吐场景建议调大；内核实际值受 `net.core.rmem_max` 截顶 |
| `net.ipc_sndbuf_bytes` | UDS 发送缓冲字节数（`SO_SNDBUF`，默认 4MB，`0` = 系统默认）。内核实际值受 `net.core.wmem_max` 截顶 |
| `registry.auto_connect` | 零配置同机 topic 自动建连（默认开）：节点把 pub/sub 主题写入本机全局注册表，周期扫描匹配（订阅 pattern × 对端 pub、本机 pub × 对端 sub）后自动直连 `127.0.0.1:ctrl_port`；**同机任何节点崩溃重启，经注册表新槽自动重建连接，无需配置对端 IP、无需 discovery**。未配置任何监听端点时节点会自动监听临时端口。设 `false` 关闭 |
| `discovery.enabled` / `discovery.unicast_peers` | 发现开关 / 组播不可用时直发的静态 peer 列表 |
| `discovery.scope` | 发现作用域（默认 `all`）：`local` = 不启动网络 beacon，同机走注册表、跨设备数据全部经路由链（`router.peers` 静态互联）中继，业务节点零跨设备配置（DESIGN §9.5/§18.7） |
| `router.peers` | router 静态互联对端列表（如 `"192.168.42.1:7447"`），持久重连自动恢复，不依赖 beacon 发现；建议链式/星型部署，避免成环 |
| `discovery.host_id` | 共享内存域 ID：同 `host_id` 才走同机 SHM 零拷贝与 UDS 通道 |
| `shm.mode` / `shm.threshold` | 共享内存模式与自动切换阈值 |

同机传输说明：同机大帧（≥ `shm.threshold`）数据面走共享内存零拷贝，描述符帧与小于阈值的数据帧默认走 UDS（`net.ipc_mode="uds"`）；诊断计数见 `stats().ipc_sent / ipc_recv`，收到的消息 `Message::transport()` 标注为 `"ipc"`。

断线重连：静态连接目标（`connect_endpoint`、定向订阅端点）为持久重连目标——对端崩溃/重启后自动带退避重拨（200ms→2s 封顶，不设上限直至 shutdown），重连后订阅关系与 RPC 服务自动重放恢复，无需应用干预；开启 discovery 时对端重启后还会经重新发现兜底。断连窗口内的消息不缓存补发（丢帧计入 `stats().net_dropped`）。

发布早于订阅端点传播时，第一批消息可能丢失（订阅注册竞态），业务侧需按 DESIGN §13.3 处理。

## 4. 预编译包目录结构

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

## 5. 更新产物

```bash
# 在 yymw 源仓库重新编译打包（可只选需要的平台）
scripts/package.sh --platform linux-x64 --platform android-arm64 --platform qnx-aarch64

# 增量同步到 xms 工程 3rd/yymw（默认全平台，可用 linux|android|qnx|all 限制）
/mnt/hdd_data/05-git/temp_scripts/sync_yymw.sh linux
```

同步脚本会刷新 `include/`、`cmake/`、`CMakeLists.txt`、`README.md`、`MANIFEST.txt`、`USAGE.md`，并仅更新本次构建平台的 `lib/<平台>/`，最后逐一比对 sha256。刷新后 xms 工程重新 cmake 配置即可生效。
