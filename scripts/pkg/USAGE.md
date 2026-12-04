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
| `discovery.enabled` / `discovery.unicast_peers` | 发现开关 / 组播不可用时直发的静态 peer 列表 |
| `discovery.host_id` | 共享内存域 ID：同 `host_id` 才走同机 SHM 零拷贝 |
| `shm.mode` / `shm.threshold` | 共享内存模式与自动切换阈值 |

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
