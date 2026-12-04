# yymw

跨平台（Linux / QNX / Android / Windows）通信中间件方案与骨架实现。

- **控制面**：统一使用 `zenoh-cpp` 标准 API（Session / Publisher / Subscriber / Querier / Queryable / Liveliness）。
- **后端选型**：默认 **zenoh**——Linux 用 **zenoh-c**（Rust 后端），QNX / Android 用 **zenoh-pico**（纯 C 后端）；仓库内不再包含 zmq 等其他传输实现，自定义传输通过注入 `IBackendManager` 接入（见 §4）。
- **数据面**：Linux 走 zenoh-c 原生共享内存；QNX / Android / Windows 走自研共享内存 + 描述符控制消息；同一 SoC 跨 OS 场景支持注入厂商定制共享内存（`Provider`/`Attacher`），见 docs/03 §1。
- **后端链接**：`ZENOH_CPP_PREFER_STATIC`（默认 ON）静态优先链接，产物不依赖 `libzenohc.so` / `libzenohpico.so`。

### 平台支持状态

| 平台 | SHM 层 | zenoh 全量 | 备注 |
| --- | --- | --- | --- |
| Linux x86_64 | ✅ 已验证（Native / External / Pooled） | ✅ `zenoh-c/linux-x64` 预编译就位 | |
| Android arm64 | ✅ 已验证（memfd + fd 传递、Pooled、1 发 2 收、单帧 100 MB） | ✅ `zenoh-pico/android-arm64`（`.so` + `.a`） | 静态库补编见 docs/05 §7 |
| QNX 7.1 aarch64le | ✅ 编译性验证（`YYMW_SHM_ONLY`） | ✅ `zenoh-pico/qnx-aarch64` 预编译就位 | 目标机双进程联调待做 |
| Windows x64（MSVC） | ✅ 已验证（Win32 命名映射，ctest 5/5） | ⏳ 待 `zenoh-c/win-x64` 预编译 | 见 docs/06 |

> 本目录只放方案与骨架，不改动 `../middleware` 与 `../yytools`。`yytools/libyytools/share_memory.cpp` 中已有的 POSIX/SysV 实现作为平台层参考，其“创建/打开 + mmap + 崩溃信号清理”的语义被吸收进 `yyshm` 的 POSIX provider。

---

## 1. 为什么必须分两条 SHM 路线

| 事实 | 影响 |
| --- | --- |
| zenoh-pico **没有** `Z_FEATURE_SHARED_MEMORY`，其 `config.h` 中不存在该宏 | pico 无法使用 `zenoh::ShmProvider` / `ZShmMut` / `Bytes(ZShmMut&&)` |
| `zenoh-cpp/include/zenoh/api.hxx` 中 `api/shm/shm.hxx` 仅在 `Z_FEATURE_SHARED_MEMORY && Z_FEATURE_UNSTABLE_API` 时包含 | SHM 相关 C++ API 只属于 zenohc 后端 |
| zenoh-c 的 `Bytes` 在对面不支持 SHM 时会自动回退为普通字节 | Linux 原生 SHM 可以和 pico 节点混跑，只是跨边界会拷贝 |
| Android（bionic）不暴露 `shm_open`；当前实现的 memfd 段（历史上是 ashmem）名字不可跨进程寻址 | Android 必须走 **fd 传递**，不能只靠名字 attach |
| QNX 的 POSIX shm 位于 `/dev/shmem`，名字可跨进程 | QNX 首选 **name attach**，fd 传递作为备选 |
| 同一 SoC 的 Android+Linux 定制共享内存通常无 fd、只有物理地址/事件 | 需要 **无 fd 的 Custom Provider/Attacher 插件** |

因此：

```
Linux   : zenoh-c  + NativeZenohShmStrategy（zenoh 自己的引用计数）
QNX     : zenoh-pico + ExternalShmStrategy（自研段 + name attach）
Android : zenoh-pico + ExternalShmStrategy（自研段 + fd 传递）
SoC跨OS : zenoh-pico + ExternalShmStrategy + CustomShmProvider（地址+事件，无 fd）
```

对外只暴露一套 `yymw::Publisher / Subscriber / Middleware`，调用者不感知上述差异。

---

## 2. 目录结构

```
yymw/
├── README.md                     # 本文件：总览与决策
├── CMakeLists.txt                # 顶层构建入口
├── docs/
│   ├── 01-architecture.md        # 分层、平台矩阵、三种 SHM 模式、实施阶段
│   ├── 02-shm-design.md          # 段布局、跨进程引用计数、分配器、控制面协议、fd 传递
│   ├── 03-custom-and-build.md    # 第三方 SHM 扩展、构建/交叉编译（含 Windows）、测试与风险
│   ├── 04-multicast-discovery.md # PC↔Android 组播自动发现：不填 IP、只按 topic 连接（含五个必踩坑）
│   ├── 05-zenoh-backend-build.md # zenoh-cpp 两后端各平台编译指南与踩坑（含 Android arm64 静态库补编）
│   ├── 06-windows-test-report.md # Windows/MSVC 兼容性测试报告：问题发现→修复→复测→遗留问题
│   ├── 07-security-design.md     # 安全设计定稿：黑白名单准入、身份/信任根、认证与密钥分发、端到端防护、分期 S0–S5
│   ├── 08-selfbuilt-registry-design.md # 本机注册表 + 自研 SHM + 稳定网络后端（nng）：发现/混合投递设计
│   └── 09-standard-config.md     # yymw 标准配置格式 schema v1：分组、版本化、后端编译期单选
├── include/
│   ├── yymw/                      # 统一通信层（类似 libmw 的对外 API）
│   │   ├── config.h              #   Config + ShmConfig（含 SHM 注入字段）
│   │   ├── types.h               #   Reliability / ShmMode
│   │   ├── backend.h             #   后端抽象接口（IBackendManager/...，可注入自定义传输）
│   │   ├── message.h             #   统一消息视图（含 SHM 句柄）
│   │   ├── shm_buffer.h          #   可借出/发布的零拷贝缓冲区
│   │   ├── publisher.h
│   │   ├── subscriber.h
│   │   └── middleware.h          #   Middleware + MiddlewareFactory
│   └── yyshm/                     # 共享内存抽象层
│       ├── protocol.h            #   协议枚举与能力位
│       ├── descriptor.h          #   线上固定布局描述符
│       ├── envelope.h            #   控制面消息封装
│       ├── segment.h             #   已映射段 RAII 接口
│       ├── refcount.h            #   跨进程引用计数头
│       ├── allocator.h           #   段内分配器接口
│       ├── provider.h            #   分配端接口
│       ├── attacher.h            #   映射端接口
│       ├── registry.h            #   平台 provider/attacher 注册表
│       ├── pool.h                #   池化 provider/attacher 与 slot 表
│       ├── fd_channel.h          #   SCM_RIGHTS fd 传递通道
│       ├── event_notifier.h      #   跨 OS 事件/门铃抽象
│       └── cache_ops.h           #   非一致性互连的 cache flush/invalidate
├── src/
│   ├── mw/                       # 应用层实现
│   │   ├── middleware.cpp        #   Middleware + 工厂
│   │   ├── config_loader.cpp     #   JSON 配置加载
│   │   ├── publisher.cpp
│   │   ├── subscriber.cpp
│   │   ├── message.cpp           #   统一消息视图
│   │   ├── shm_buffer.cpp        #   零拷贝缓冲区
│   │   ├── rpc_server.cpp
│   │   └── rpc_client.cpp
│   ├── backend/                  # 通信后端（默认 zenoh；其他传输经 backend.h 注入）
│   │   └── zenoh/
│   │   │   ├── zenoh_backend.h
│   │   │   ├── zenoh_backend.cpp
│   │   │   ├── zenoh_publisher.cpp
│   │   │   ├── zenoh_subscriber.cpp
│   │   │   ├── zenoh_rpc_server.cpp
│   │   │   ├── zenoh_rpc_client.cpp
│   │   │   ├── zenoh_shm_strategy.h  #   Native / External / Copy 三种策略
│   │   │   ├── zenoh_shm_strategy.cpp#   Copy + External 实现
│   │   │   └── zenoh_native_shm.cpp  #   仅 zenohc 编译
│   ├── shm/                      # 共享内存实现（按平台分层）
│   │   ├── common/               #   平台无关
│   │   │   ├── descriptor.cpp    #     Envelope/Descriptor 编解码
│   │   │   ├── registry.cpp      #     平台 provider/attacher 注册
│   │   │   ├── pool_shm.cpp      #     池化 slot 分配/回收/映射缓存
│   │   │   ├── allocator.cpp     #     Bump / FreeList
│   │   │   └── platform_factories.h
│   │   ├── posix/                #   POSIX 共用
│   │   │   └── fd_channel.cpp    #     AF_UNIX + SCM_RIGHTS
│   │   ├── linux/                #   Linux/桌面
│   │   │   ├── posix_shm.cpp     #     shm_open 段
│   │   │   └── dmabuf_shm.cpp    #     dma-heap/dmabuf（Linux 内核机制）
│   │   ├── android/              #   Android
│   │   │   └── ashmem_shm.cpp    #     memfd_create 直调段（不依赖 /dev/ashmem、libandroid）
│   │   ├── qnx/                  #   QNX
│   │   │   └── qnx_shm.cpp       #     QnxPosix + TypedMem（MAP_PHYS）
│   │   ├── windows/              #   Windows（MSVC / MSYS2）
│   │   │   └── win_shm.cpp       #     CreateFileMapping 命名映射段
│   │   └── custom/               #   预留：单芯片多系统定制 provider
├── examples/
│   ├── pub_shm.cpp / sub_shm.cpp
│   ├── video_pub.cpp             # 视频帧发布（帧头+校验和）
│   ├── video_sub.cpp             # 视频帧接收 + refcount 观测
│   ├── chunked_pub.cpp / chunked_sub.cpp
│   ├── file_pub.cpp / file_sub.cpp
│   ├── rpc_server.cpp / rpc_client.cpp
│   ├── mcast_discovery.cpp       # 组播自动发现示例（docs/04）
│   ├── custom_backend.cpp        # 自定义传输后端注入示例（进程内回环）
│   └── custom_shm_plugin.cpp     # 自定义共享内存注入示例（可运行）
├── tests/
│   ├── test_descriptor.cpp
│   ├── test_refcount.cpp
│   ├── test_allocator.cpp
│   ├── test_fd_channel.cpp
│   ├── test_pool_header.cpp
│   ├── test_win32_shm.cpp        # 仅 Windows 构建参与
│   └── test_multiproc.sh
├── scripts/
│   ├── android_shm_test.sh        # Android 双进程 External SHM 验证
│   ├── android_video_shm_test.sh  # Android 1 发 2 收 100 MB 视频帧验证
│   ├── build_qnx.sh               # QNX aarch64 编译性检查（加载 SDP 环境 + shm-only）
│   └── build_win.bat              # Windows 构建（shm/full/test/clean 四模式）
└── cmake/
    ├── yymwOptions.cmake          # 构建选项、平台默认值、MSVC 选项注入
    ├── android_zenohpico.cmake    # Android zenoh-pico 集成树定位
    ├── qnx-aarch64.toolchain.cmake
    └── qnx_gpp_fix.h              # QNX yvals.h _C2 冲突修复（-include）
```

---

## 3. 对外 API 速览

```cpp
#include "yymw/middleware.h"

yymw::Config cfg = yymw::Config::create_default();
cfg.uuid = "node-a";
cfg.shm.mode = yymw::ShmMode::Auto;      // Linux→Native, QNX/Android→External
cfg.shm.threshold = 4096;               // 小于该值直接拷贝
cfg.shm.segment_size = 64ull << 20;

// 默认 zenoh 后端
auto& mw = yymw::MiddlewareFactory::get_or_create("default");
if (!mw.initialize(cfg)) { return 1; }

auto pub = mw.create_publisher("sensor/image");
auto sub = mw.create_subscriber("sensor/image",
    [](const yymw::Message& msg) {
        // msg.data()/msg.size() 统一可读；
        // msg.is_shm() 为 true 时底层是零拷贝段；
        // msg.segment() 持有引用，超出作用域自动释放。
    });

// 零拷贝发送
auto buf = pub->borrow(1920 * 1080 * 3);
std::memcpy(buf.data(), frame, buf.size());
pub->publish(std::move(buf));
```

注入自定义传输后端（zmq / nng / 厂商私有协议等，实现见 `yymw/backend.h`）：

```cpp
// 方式一：直接构造，所有权由 Middleware 接管
yymw::Middleware mw(std::make_unique<MyBackend>());
mw.initialize(yymw::Config::create_default());

// 方式二：经工厂（name 已存在时返回已有实例，传入 backend 被忽略）
auto& mw = yymw::MiddlewareFactory::get_or_create("vendor",
                                                  std::make_unique<MyBackend>());
```

注入自定义共享内存（单芯片多系统平台，实现见 docs/03 §1）：

```cpp
cfg.shm.custom_provider = std::make_shared<VendorProvider>();  // 非空即强制 External
cfg.shm.custom_attacher = std::make_shared<VendorAttacher>();
```

不传 `Message` 的旧风格仍可用：`create_subscriber(topic, [](const uint8_t*, size_t, const std::string&){})`，
内部会退化为拷贝视图。

---

## 4. 关键设计决策

1. **一套源码编译两次**
   `src/backend/zenoh/` 只使用 zenohc 与 zenohpico 的公共 API；原生 SHM 代码用
   `#if defined(ZENOHCXX_ZENOHC) && defined(Z_FEATURE_SHARED_MEMORY)` 隔离。
2. **SHM 三态策略**
   `Native`（Linux，zenoh 负责引用计数）、`External`（pico，自研段+描述符）、`Copy`（兜底）。
   `Auto` 按编译期平台选择 `Native` 或 `External`。
3. **控制面与数据面分离**
   External 模式下 zenoh 消息只承载 `yyshm::Descriptor`（几十字节），载荷在共享内存段里；
   订阅端按 `name` 或 fd 通道 attach，读完 `release()` 使引用计数归零、块回到池。
4. **fd 传递插件化**
   `FdChannel` 负责 `AF_UNIX + SCM_RIGHTS`；Android 默认用它，QNX/Linux 优先用 name，
   无 fd 的定制平台不需要实现它。
5. **定制 SHM 是纯插件**
   新增一种共享内存 = 实现 `yyshm::Provider` + `yyshm::Attacher` 并注入
   `cfg.shm.custom_provider/custom_attacher`（或对端仅注册 + `"custom:<id>"` 协议配置），
   不需要改通信层，也不需要改 zenoh 后端。
6. **传输层注入式**
   默认后端固定为 zenoh；第三方传输（zmq / nng / 厂商私有协议）实现
   `IBackendManager` 及四个组件接口（`yymw/backend.h`）后注入
   `Middleware` / `MiddlewareFactory`，适配层完全由外部维护，
   仓库内不携带其他传输实现。与 SHM 注入可自由组合。

---

## 5. 共享内存池（Pooled）

`External` 模式下有两种分配方式，通过 `ShmConfig.alloc_mode` 选择：

| 模式 | 行为 | 适用 |
| --- | --- | --- |
| `OneShot`（默认） | 每条消息创建一个段，传一次 fd | 低频、大小差异大、实现简单 |
| `Pooled` | 启动时创建一个常驻大段，按固定 slot 复用；fd 只传一次 | 摄像头/视频、30/60 fps、固定帧大小 |

**池策略三平台通用**：`PooledProvider`/`PooledAttacher` 是协议无关的装饰器，
内层可以是 Android ashmem、Linux POSIX shm、QNX QnxPosix（甚至 QnxTypedMem）。
平台差异只体现在内层段如何被订阅端拿到（Android 必须传 fd，Linux/QNX 优先 name attach）。

```cpp
cfg.shm.mode                = yymw::ShmMode::External;
cfg.shm.alloc_mode          = yymw::ShmAllocMode::Pooled;
cfg.shm.pool_slot_size      = 4 << 20;   // 0 = 发布端按首帧大小自动（64B 对齐）
cfg.shm.pool_slot_count     = 8;         // 在途帧数，8~16 适合 30/60 fps
cfg.shm.pool_wait_ms        = 1000;      // 池满时生产端等待
cfg.shm.pool_retire_grace_ms = 200;      // 生产端延迟释放 slot
```

要点：

- 池段布局：`inner ShmHeader` + `PoolHeader` + `slot_count × slot_size`。
- `PoolHeader` 内每个 slot 有独立的 `refcount / generation / length`。
- 生产端 `allocate` CAS `refcount 0→1` 并 `generation++`；
  `deallocate` 延迟 `pool_retire_grace_ms` 后释放自己的引用。
- 订阅端首次收到该池的描述符时映射整段并缓存（Android 走 fd 通道，
  Linux/QNX 按 `name` 直接 `shm_open`）；后续帧只校验 `generation`
  并对 slot `refcount +1`，不再传 fd。
- 所有引用归零时 slot 自动回到空闲队列；`generation` 防止迟到订阅端读到已复用 slot。
- 纯订阅进程的 `PooledProvider` 是 lazy 的，不会分配池段。
- 池段由内层 one-shot provider 一次性分配，总大小
  （`sizeof(PoolHeader) + slot_size × slot_count`）不得超过内层 `max_chunk`；
  超限时报明确错误提示调大 `segment_size`/`max_chunk`。
- `pool_slot_size = 0` 时按首帧大小自动设置；此后更大的帧分配不到 slot，
  会自动回退堆拷贝路径。
- 示例入口：`yymw_pub/yymw_sub --pool [--slot-size N] [--slots N]`。
  注意 Linux + zenohc 下默认 `Auto→Native` 走 zenoh 自带 SHM；
  要验证自研池需 `--shm external --pool`。

Linux 实测（2026-11-18）：`--shm external --pool`，4 MB 帧 × 50，50/50 `shm=yes`，
订阅端 `attach_fail=0 dup=0`；自动 slot 模式（2 MB 帧）同样通过，`/dev/shm` 无残留段。

## 6. 文档索引

| 文档 | 内容 |
| --- | --- |
| [`docs/01-architecture.md`](docs/01-architecture.md) | 分层架构、平台矩阵（含 Windows）、三种模式时序、实施阶段 |
| [`docs/02-shm-design.md`](docs/02-shm-design.md) | 段头布局、跨进程引用计数、分配器、控制面协议、fd 传递细节、Win32/QNX 平台补充 |
| [`docs/03-custom-and-build.md`](docs/03-custom-and-build.md) | 第三方 SHM 扩展、构建与交叉编译（Linux/Android/QNX/Windows）、zenoh 静态链接、测试矩阵、风险清单 |
| [`docs/04-multicast-discovery.md`](docs/04-multicast-discovery.md) | **PC↔Android 组播自动发现**：不填 IP、只按 topic 连接；pico 端点约束、启动顺序、网卡/路由配置、排障命令 |
| [`docs/05-zenoh-backend-build.md`](docs/05-zenoh-backend-build.md) | zenoh-cpp 两个后端（zenoh-c / zenoh-pico）在 Linux/QNX/Android 的编译指南与踩坑，含 Android arm64 静态库补编 |
| [`docs/06-windows-test-report.md`](docs/06-windows-test-report.md) | Windows/MSVC 兼容性测试报告：问题发现 → 修复实施 → 复测结果 → 遗留问题 |
| [`docs/07-security-design.md`](docs/07-security-design.md) | **安全设计定稿（未实施）**：威胁模型 A–H、身份与信任根、黑白名单策略模型、强制点 L1–L4、认证与密钥分发 v3、envelope v2、本机/RPC 准入、分期 S0–S5（早期 07/08 稿已合并删除） |
| [`docs/08-selfbuilt-registry-design.md`](docs/08-selfbuilt-registry-design.md) | 本机注册表 + 自研 SHM + 稳定网络后端（nng）：注册表布局、帧协议、beacon/DECL 同步、混合投递决策（nng 后端与发现/掉线已实现，注册表/混合投递为后续） |
| [`docs/09-standard-config.md`](docs/09-standard-config.md) | **yymw 标准配置 schema v1**：分组 `node/transport/shm/chunked/discovery`、`schema_version` 版本化、后端编译期单选（`YYMW_TRANSPORT`）、后端差异速查、端点格式与迁移 |

## 7. 与现有工程的关系

- `middleware/libmw`：提供 `Middleware / Publisher / Subscriber / RpcServer / RpcClient` 的分层与 PIMPL 写法，`yymw` 直接沿用其结构，只增加 SHM 相关能力。
- `3rdpart/zenoh-cpp/`：本仓库内置的 zenoh 预编译集成树。`CMakeLists.txt` 默认
  `ZENOH_CPP_ROOT=3rdpart/zenoh-cpp`，按 `CMAKE_SYSTEM_NAME` + 架构自动选
  `zenoh-c/linux-x64`、`zenoh-pico/android-arm64`、`zenoh-pico/qnx-aarch64`（Windows 需自备
  `zenoh-c/win-x64`，缺省时配置期给出提示）；`ZENOH_CPP_PREFER_STATIC=ON`（默认）静态优先链接，
  产物不依赖 `libzenohc.so` / `libzenohpico.so`。Android arm64 静态库补编见
  [`docs/05-zenoh-backend-build.md`](docs/05-zenoh-backend-build.md) §7。
  不再依赖 `../middleware`。
- `3rdpart/zenoh-pico-src`（git 子模块）+ `3rdpart/zenoh-pico-src-patches`（QNX 补丁）：zenoh-pico **源码模式**。`-DYYMW_ZENOH_PICO_FROM_SOURCE=ON`（默认 OFF）时从子模块现编 pico，便于换工具链时随源码交叉编译；包装成同一个 `zenoh-cpp::zenohpico` 目标，下游无需改动。zenoh-c（Rust）不参与源码模式。详见 [`docs/05-zenoh-backend-build.md`](docs/05-zenoh-backend-build.md) §8。
- `yytools/libyytools/share_memory.cpp`：POSIX/SysV 的创建、`mmap`、信号清理逻辑作为 `yyshm::PosixProvider` 的参考；**不直接依赖 yytools，不修改该目录**。

---

## 8. 本机验证记录

环境：Linux Mint 22 / GCC 13.3 / zenoh 1.10.2（zenoh-c，`Z_FEATURE_SHARED_MEMORY` + `Z_FEATURE_UNSTABLE_API`）。

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
      -DYYMW_BUILD_EXAMPLES=ON -DYYMW_BUILD_TESTS=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
```

| 验证项 | 结果 |
| --- | --- |
| `test_descriptor` / `test_refcount` / `test_allocator` / `test_fd_channel` | 4/4 PASS |
| Linux Native SHM：sub `--listen` + pub `--connect`，1 MB × 50 | 50/50 收到，`shm=1`，`attach_fail=0`，`dup=0` |
| Linux External POSIX：双方 `--shm external` | 50/50 收到，`shm=1`，运行后 `/dev/shm` 无 `yymw_*` 残留 |
| Linux Disabled：双方 `--shm disabled` | 50/50 收到，数据正确 |
| fd 通道 `SCM_RIGHTS` | 同 uid 传 fd 成功；未注册 segment 被拒绝 |
| 传输层注入（`yymw_custom_backend` 回环后端） | `backend=loopback`，pub→sub 投递 + RPC 正常 |
| 共享内存注入（`yymw_custom_plugin`，厂商 Provider 分配 1 MB × 10） | `shm=external`，10/10 `shm=yes`，`alloc_fail=0` |
| 配置兼容：`"backend":"zenoh"` / `"backend":"zmq"` | 前者忽略；后者报错 `unsupported backend` |
| **Android External SHM（ashmem + fd），1 MB × 50** | **50/50 收到，`shm=1`，`attach_fail=0`，`dup=0`** |
| Android Disabled，64 B × 50 | 50/50 收到，`shm=0` |
| **Android 1 发 2 收，100 × 1 MB（100 MB）** | SUB1/SUB2 各 100/100，`shm=100`，`verify_fail=0`，`attach_fail=0`；`rc_min=2 rc_max=3`；发布端 fds 107→5 |
| Android 1 发 2 收，10 帧 burst，100 × 1 MB | 同上，523 ms 完成，约 191 MB/s |
| Android 1 发 2 收，25 × 4 MB（100 MB） | 25/25 × 2，`rc=2/3`，fds 32→5，约 247 MB/s |
| **Android 单帧 100 MB（1 发 2 收，`max_chunk=128 MiB`）** | **1/1 × 2，`rc=2/3`，fds 8→5，约 442 MB/s** |
| Android 1080p YUYV + 2048 stride（4.22 MiB/帧，24 帧≈101 MB，默认 32 MiB） | 24/24 × 2，`rc=2/3`，fds 31→5，约 86.6 MB/s（含填充+校验） |
| **Android Pooled，100 × 1 MB（16 slot），1 发 2 收** | 100/100 × 2，`rc=2/3`，fds 8→6，约 44.8 MB/s |
| **Android Pooled，25 × 4 MB（8 slot），1 发 2 收** | 25/25 × 2，`rc=2/3`，fds 8→6，约 127.6 MB/s |
| **Android Pooled，单帧 100 MB（2 slot），1 发 2 收** | 1/1 × 2，`rc=2/3`，fds 8→6，约 423.7 MB/s |
| **Android Pooled，10 帧 burst（8 slot）** | 100/100 × 2，`rc=2/3`，fds 8→6，slot 复用正常 |
| Android 原始 `ASharedMemory_create` 探测 | 4 MB~1 GB create+mmap OK；2 GB `getSize` 异常，attacher 已回退 `fstat` |

### Windows（MSVC）

环境：Windows 10 / MSVC 19.43（VS2022）/ CMake 3.30 + Ninja。

```bat
rem 共享内存层 + 单元测试（不依赖 zenoh）
scripts\build_win.bat test

rem 等价手动命令
cmake -S . -B build-win -G Ninja -DYYMW_SHM_ONLY=ON -DYYMW_BUILD_TESTS=ON
cmake --build build-win --parallel
ctest --test-dir build-win --output-on-failure
```

| 验证项 | 结果 |
| --- | --- |
| `YYMW_SHM_ONLY=ON` 构建（`win_shm.cpp` + 公共层） | 0 error / 0 warning |
| `test_descriptor` / `test_refcount` / `test_allocator` / `test_pool_header` | 4/4 PASS |
| `test_win32_shm`（bootstrap → allocate → 按名字 attach → 数据一致 → refcount） | PASS |
| 全量构建（zenohc 后端） | 需自备 `zenoh-c/win-x64` 预编译；缺省时 CMake 直接给出三种解决方式的提示 |

> MSVC 必加 `/utf-8`（已由 `cmake/yymwOptions.cmake` 统一注入）：源码是无 BOM 的中文注释
> UTF-8，缺该选项时 MSVC 按 CP936 解码会吞掉换行，导致枚举定义成片语法错误。
> Windows 侧 SHM 走 `CreateFileMapping` 命名映射 + `OpenFileMapping` 按名字 attach，
> 无 fd 传递通道（`supports_fd_passing() == false`）。

Android 端实测（设备 `arm64-v8a` / SDK 36，NDK r27d，zenoh-pico）：

```bash
# 默认静态链接（ZENOH_CPP_PREFER_STATIC=ON），libyymw.so 已包含 zenoh-pico，
# 无需推送 libzenohpico.so
adb push build-android/output/bin/yymw_pub build-android/output/bin/yymw_sub \
         build-android/output/lib/libyymw.so \
         $NDK/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so \
         /data/local/tmp/yymw_android/

adb shell "cd /data/local/tmp/yymw_android && LD_LIBRARY_PATH=. ./yymw_sub \
           --listen tcp/127.0.0.1:17470 --duration 9 --shm external"
adb shell "cd /data/local/tmp/yymw_android && LD_LIBRARY_PATH=. ./yymw_pub \
           --connect tcp/127.0.0.1:17470 --shm external"
```

或直接运行封装脚本：

```bash
PORT=17476 ./scripts/android_shm_test.sh
```

注入示例同样已在 Android 真机验证（2026-11-30）：

| 验证项 | 结果 |
| --- | --- |
| 传输层注入 `yymw_custom_backend`（回环） | `backend=loopback`，收发 + RPC 正常 |
| 共享内存注入 `yymw_custom_plugin`（厂商 Provider，1 MB × 10） | `shm=external`，10/10 `shm=yes` |

> 注意：该设备上 zenoh-pico **peer 模式无端点时组播 scout 失败**（错误码 -87），
> 无端点会话打不开；示例与脚本均显式给 listen/connect 端点绕开（详见 docs/04 §5）。

### Android 视频帧 1 发 2 收（100 MB）

```bash
# 100 帧 × 1 MB，50 fps
PORT=17483 ./scripts/android_video_shm_test.sh

# 10 帧 burst 压力
PORT=17484 BURST=10 GAP_MS=20 ./scripts/android_video_shm_test.sh

# 4 MB 大帧，25 帧 = 100 MB
PORT=17485 FRAMES=25 FRAME_SIZE=4194304 BURST=5 ./scripts/android_video_shm_test.sh
```

判定：两个订阅端均 `received=100 shm=100 verify_fail=0 attach_fail=0`，
发布端 `published=100 shm=100 alloc_fail=0`；`rc_min/rc_max` 应为 2/3
（发布端 1 + 两个订阅端各 1），发布端 `fds_after_hold` 回落到基线。

> **pico 大负载限制**：本机 Android 版 zenoh-pico 的 `Z_BATCH_UNICAST_SIZE = 2048`。
> 纯拷贝模式下实测 64 B 稳定 50/50，512 B/1 KB 有丢包，4 KB 及以上全部收不到；
> 因此大负载必须走 External SHM（线上只传约 200 B 的描述符），这正是本方案的目的。

```bash
cd build/output/bin

# 终端 1
./yymw_sub --listen tcp/127.0.0.1:17450 --duration 9
# 终端 2
./yymw_pub --connect tcp/127.0.0.1:17450

# External 自研段
./yymw_sub --listen tcp/127.0.0.1:17453 --duration 9 --shm external
./yymw_pub --connect tcp/127.0.0.1:17453 --shm external

# 纯拷贝
./yymw_sub --listen tcp/127.0.0.1:17454 --duration 9 --shm disabled
./yymw_pub --connect tcp/127.0.0.1:17454 --shm disabled
```

> `--shm disabled` 只关闭**应用层** SHM 分配；zenoh-c 在本机 peer 之间仍可能使用其内部
> SHM 传输，因此订阅端 `is_shm()` 仍可能为 true，这不影响数据正确性。
>
> Android（memfd + fd）与 QNX（`/dev/shmem`）与 Windows（Win32 命名映射）路径已按平台条件编译隔离，
> 需在对应 NDK / QNX 工具链 / MSVC 下构建后按 `docs/03-custom-and-build.md` 的矩阵验证。
