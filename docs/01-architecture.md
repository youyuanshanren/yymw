# 01 总体架构

## 1. 分层

```
┌──────────────────────────────────────────────────────────────────────┐
│ 应用                                                                  │
├──────────────────────────────────────────────────────────────────────┤
│ yymw 统一通信层（对外 API，类似 libmw）                                  │
│   Middleware / Publisher / Subscriber / RpcServer / RpcClient          │
│   Message / ShmBuffer / Config(含 ShmConfig)                           │
├──────────────────────────────────────────────────────────────────────┤
│ 后端适配层（可插拔：zenoh / nng，编译期单选 YYMW_TRANSPORT）             │
│   IBackendManager 接口；ZenohBackend / NngBackend 各一实现               │
│   ┌────────────────┬──────────────────┬─────────────────────────────┐ │
│   │ NativeShmStrategy│ ExternalShmStrategy│ CopyStrategy（兜底）      │ │
│   │  zenoh-c 原生 SHM│ 自研段 + 描述符   │ 普通字节                  │ │
│   └────────────────┴──────────────────┴─────────────────────────────┘ │
├──────────────────────────────────────────────────────────────────────┤
│ yyshm 共享内存抽象层                                                     │
│   Provider / Attacher / Segment / Descriptor / Registry                │
│   FdChannel / EventNotifier / CacheOps / Allocator / RefCount          │
│   PooledProvider / PooledAttacher（池化 + holder-PID 崩溃回收）          │
├──────────────────────────────────────────────────────────────────────┤
│ 平台实现                                                                │
│   POSIX(/dev/shm) │ Android(memfd) │ QNX(/dev/shmem,tymem) │ Win32(命名映射) │ 定制 │
├──────────────────────────────────────────────────────────────────────┤
│ 传输：zenoh-c(Rust) / zenoh-pico(C) / nng(C)，统一走 IBackendManager     │
└──────────────────────────────────────────────────────────────────────┘
```

设计原则：

1. **通信层不出现后端类型**：`include/yymw` 全部 PIMPL，zenoh 头只在 `src/backend/zenoh`、
   nng 头只在 `src/backend/nng` 内。
2. **SHM 层不出现后端类型**：`yyshm` 只描述“段、偏移、长度、协议、fd、事件”。
3. **后端适配层是唯一知道两者如何拼接的地方**。
4. **可插拔后端 + 编译期单选**：仓库内置 zenoh 与 nng 两个后端，均实现
   `IBackendManager`（`include/yymw/backend.h`）。发布版通过 CMake
   `YYMW_TRANSPORT=zenoh|nng` **编译期选定唯一后端**：`libyymw.so` 里只编进一个，
   应用与配置文件都不感知、不选择后端（详见 `docs/09-standard-config.md`）。
   第三方传输仍可实现 `IBackendManager` 注入 `Middleware`；第三方共享内存经
   `cfg.shm.custom_provider/custom_attacher` 注入。

## 2. 平台与后端矩阵

| 平台 | zenoh 后端 | 编译宏 | 原生 SHM | 默认 SHM 模式 | 首选 attach | fd 通道 |
| --- | --- | --- | --- | --- | --- | --- |
| Linux x86_64 / aarch64 | zenoh-c | `ZENOHCXX_ZENOHC` | 有 | `Native` | zenoh 内部 | `SCM_RIGHTS`（可选） |
| QNX 7.1 aarch64le | zenoh-pico | `ZENOHCXX_ZENOHPICO` | 无 | `External` | `shm_open("/name")`（`/dev/shmem`） | name 优先，`SCM_RIGHTS` 需实测 |
| Android arm64 (API 28+) | zenoh-pico | `ZENOHCXX_ZENOHPICO` | 无 | `External` | fd 传递 | `AF_UNIX + SCM_RIGHTS` |
| Windows x86_64（Win10+，MSVC） | zenoh-c（需自备 `zenoh-c/win-x64` 预编译；缺省时仅 shm-only 可构建） | `YYMW_HAS_WIN32_SHM` | 无 | `External` | `OpenFileMapping` 按名字 | 无（`supports_fd_passing()==false`） |
| 同 SoC 的 Android+Linux | zenoh-pico（两侧） | `ZENOHCXX_ZENOHPICO` | 无 | `External` | 厂商地址映射 | 无（仅地址+事件） |

> 说明：Linux 上也可以强制 `External`，用于与 Android/QNX/Windows 做同构验证；
> QNX/Android 上不能选 `Native`，编译期会剔除 `api/shm/*`。
> Windows 的 SHM 走 Win32 命名映射 provider（`src/shm/windows/win_shm.cpp`，协议 `Protocol::Win32`），
> 实测报告见 [`06-windows-test-report.md`](06-windows-test-report.md)。

**后端静态优先链接**：`ZENOH_CPP_PREFER_STATIC`（默认 ON，定义于 `cmake/yymwOptions.cmake`）。
各平台的 zenoh 包配置（`3rdpart/zenoh-cpp/*/lib/cmake/*/…Config.cmake`）在静态库可用时优先链接
`libzenohc.a` / `libzenohpico.a`，`libyymw` 产物**不再依赖 `libzenohc.so` / `libzenohpico.so`**，
部署时无需携带 zenoh 运行库；`OFF` 退回动态链接。三平台静态库位置见
[`03-custom-and-build.md`](03-custom-and-build.md) §2.9。

## 3. 三种 SHM 模式

### 3.1 Native（Linux + zenoh-c）

```
Publisher                                   Subscriber
   │ ShmProvider.alloc_gc_defrag_blocking()     │
   │ → ZShmMut (段内 chunk)                      │
   │ 写入数据                                     │
   │ Bytes(ZShmMut&&)                            │
   │ publisher.put(Bytes) ── zenoh 协议 ────────→ │ Sample
   │                                             │ payload.as_shm()
   │                                             │ ZShm::data()/len()
   │                                             │ 引用计数由 zenoh 管理
```

- 优点：零拷贝、引用计数、跨进程段生命周期全部由 zenoh-c 负责，代码量最小。
- 限制：要求双方都是 zenoh-c 且开启 `shared-memory`；pico 对端会自动回退成字节拷贝。
- 开关：`cfg.shm.mode = Native`，编译期必须有 `Z_FEATURE_SHARED_MEMORY && Z_FEATURE_UNSTABLE_API`。

### 3.2 External（QNX / Android / Windows / 跨后端）

```
Publisher                                        Subscriber
   │ yyshm::Provider.allocate(size)                   │
   │ → Descriptor{proto,id,offset,len,name,addr}     │
   │ 写入段                                            │
   │ Envelope{Descriptor} 作为 zenoh payload          │
   │ publisher.put(bytes) ── zenoh ─────────────────→ │ Sample
   │                                                  │ Envelope 解析
   │                                                  │ yyshm::Attacher.attach(desc)
   │                                                  │   name 或 fd 通道
   │                                                  │ 读取 → segment.release()
```

- 控制面：zenoh 只传几十字节描述符，受 MTU 影响小。
- 数据面：真正的共享内存段。
- 引用计数：段头内的跨进程原子计数（见 `02-shm-design.md`）。
- 大消息可只发描述符；小消息仍可直接拷贝，阈值由 `cfg.shm.threshold` 控制。

### 3.3 Copy（兜底）

- 平台不支持、attach 失败、对端能力不足、或 `size < threshold` 时使用。
- `External` 模式下若 `fallback_copy=true`，发布端会同时向 `topic` 发一份普通字节副本，
  接收端用 `msg_id` 去重并优先使用 SHM 版本。详见 `02-shm-design.md` 第 6 节。

## 4. 消息路径与键空间

| Key | 用途 |
| --- | --- |
| `<topic>` | 普通字节消息 / Native SHM 消息 |
| `<topic>/@shm` | External 模式的 `Envelope{Descriptor}` |
| `<topic>/@shm/ack` | 可选：接收端确认已 attach（用于长生命周期缓冲） |
| `yymw/@cap/<uuid>` | Liveliness token：节点能力（backend、SHM 协议、fd 方式、最大段） |
| `yymw/@sub/<topic-hash>/<uuid>` | Liveliness token：订阅者能力（阶段 4 的能力协商用） |

接收端同时订阅 `<topic>` 与 `<topic>/@shm`，按 `msg_id` 去重。

## 5. 能力协商（分阶段）

**阶段 1–3：静态策略。** 按编译期平台选 `Native` / `External`，`fallback_copy` 保证正确性。

**阶段 4：动态协商。** 每个节点在 session 打开后声明 `yymw/@cap/<uuid>` liveliness token，
内容为紧凑二进制或 JSON5：

```json
{
  "backend": "zenohc",
  "shm": ["zenoh-native", "posix", "memfd"],
  "fd": ["scm-rights"],
  "max_segment": 67108864,
  "alignment": 64
}
```

发布端对某个 topic 查询 `yymw/@sub/<topic-hash>/*`，取所有订阅者能力的交集，
选择“能覆盖全部订阅者”的最优协议；交集为空则退回 `Copy`。
这一步不阻塞前三个阶段，本地能力已由 `yymw::Middleware::shm_capability()` 暴露，
后续在此基础上增加 peer 能力表。

## 6. 与现有 libmw 的差异

| 能力 | libmw | yymw |
| --- | --- | --- |
| 后端 | 仅 Zenoh | 内置 zenoh（zenohc / zenohpico）+ nng 两个后端，编译期 `YYMW_TRANSPORT` 单选；第三方仍可 `IBackendManager` 注入 |
| 零拷贝 | `std::string` 所有权转移，仍是一次堆拷贝 | 真 SHM；`borrow()` 直接写段 |
| 接收回调 | `(const uint8_t*, size_t, sender)` | `(const Message&)`，可持有段引用 |
| 配置 | 后端、端点、可靠性 | 标准配置文件 `docs/09`（`schema_version` + 分组）；增加 `ShmConfig`、`DiscoveryConfig` |
| 发现/掉线 | 依赖 zenoh | zenoh 走 scouting/liveliness；nng 走 beacon + lease（yymw 内实现） |
| 平台 | Windows/Linux | Linux / QNX / Android / Windows |
| RPC | 有 | 保留，SHM 只作用于 pub/sub 数据面 |

兼容策略：保留旧回调重载，内部构造一个指向栈上拷贝的 `Message`，业务可渐进迁移。

## 7. 实施阶段

| 阶段 | 目标 | 验收 |
| --- | --- | --- |
| P0 | Linux zenoh-c 原生 SHM 双进程 | 8 MB 文件经 SHM 传输，`sha256` 一致，接收端 `as_shm()` 非空 |
| P1 | `yyshm` + POSIX Provider/Attacher + `FdChannel` | Linux 上强制 `External` 模式，双进程互传 |
| P2 | Android memfd + fd 传递 | 真机双进程，/proc/fd 无泄漏，SELinux 策略记录 |
| P3 | QNX POSIX/typed mem | QNX 目标机双进程，name attach 成功 |
| P4 | 定制 SHM 插件 + 事件/缓存操作 | SoC 两侧（Android+Linux）地址映射互通 |
| P5 | 能力协商与混合模式 | Linux↔Android 自动选择、无重复投递 |
| Win | Windows Win32 命名映射 provider | MSVC shm-only 构建 0 warning，`ctest` 5/5（含 `test_win32_shm`）；zenoh 全量待 `win-x64` 预编译 |

## 8. 已知问题（迁移时一并修复）

1. `middleware/libmw/src/backend/zenoh_middleware.cpp` 使用 `#ifdef ZENOH_CPP_ZENOHC`，
   而 zenoh-cpp 定义的是 `ZENOHCXX_ZENOHC`，导致 `connect_endpoint` 分支在 Linux 上被静默跳过。
   新工程 `src/backend/zenoh/zenoh_backend.cpp` 使用正确宏，并显式区分 `ZENOHCXX_ZENOHPICO`。
2. zenoh-pico 默认 `Z_CONFIG_MODE_CLIENT`，需要显式 `Z_CONFIG_MODE_PEER` 或 `connect/listen`，
   否则两个默认 pico 进程无法互联（已有实测结论）。
3. QNX 的 `netinet/in.h` 不间接包含 `sys/socket.h`，移植 zenoh-pico 时需保留已有补丁。
4. Android 的 bionic/NDK 不暴露 `shm_open`/`shm_unlink`，`PosixProvider` 在 Android 上不参与编译；
   Android 只注册 `AshmemProvider`——当前实现用 `memfd_create` 直调（`syscall(SYS_memfd_create)`，
   见 `src/shm/android/ashmem_shm.cpp`），不依赖 `/dev/ashmem`，也不链接 `libandroid`。
