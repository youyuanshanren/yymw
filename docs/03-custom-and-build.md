# 03 第三方扩展（传输层 / SHM）、构建与测试

## 1. 第三方扩展

### 1.0 传输层注入

仓库只内置 zenoh 后端。第三方传输（zmq / nng / 厂商私有总线 / 共享内存环形队列等）
实现 `IBackendManager` 及四个组件接口（发布 / 订阅 / RPC 服务端 / RPC 客户端，
全部定义在公开头 `include/yymw/backend.h`），即可注入使用——上层
`Publisher / Subscriber / RpcServer / RpcClient` 与配置加载完全不变：

```cpp
class MyBackend final : public yymw::IBackendManager { /* ... */ };

// 方式一：直接构造，所有权由 Middleware 接管（析构自动 shutdown）
yymw::Middleware mw(std::make_unique<MyBackend>());
mw.initialize(cfg);

// 方式二：经工厂按名管理
auto& mw = yymw::MiddlewareFactory::get_or_create("vendor",
                                                  std::make_unique<MyBackend>());
```

注入语义：

- 后端由外部**构造完成**（构造函数中消化自己的配置）；`initialize(cfg)` 对注入后端
  只调用 `backend->initialize()`，不走任何工厂/枚举选择；
- `backend_name()` 返回自定义名字（如 `"loopback"`），`backend_name()`/`effective_shm_mode()`/
  `shm_capability()`/`shm_provider()` 由实现如实汇报；
- 传输注入与 SHM 注入（§1.6）可自由组合；
- 配置文件的 `"backend"` 字段只接受 `zenoh/zenohc/zenohpico`（忽略），其他值报错。

完整可运行示例：`examples/custom_backend.cpp`（进程内回环传输，演示四个组件接口的最小实现）。

### 1.1 场景

一颗 SoC 同时跑 Android 与 Linux（或 QNX + Linux），两侧通过厂商提供的共享内存通道通信：

- 共享内存是**物理地址固定**或由厂商驱动分配；
- **不能传 fd**，甚至两侧文件系统互相不可见；
- 同步通常靠**事件/门铃**，而不是 socket；
- 可能要求 cache flush / invalidate。

这类平台只需实现两个接口并注入，通信层与 zenoh 后端无需改动。

### 1.2 扩展接口

```cpp
// include/yyshm/provider.h
class Provider {
public:
    virtual ~Provider() = default;
    virtual Protocol protocol() const = 0;
    virtual bool supports_fd_passing() const = 0;
    virtual bool supports_name_attach() const = 0;
    virtual bool is_pooled() const = 0;
    virtual bool init(const ProviderConfig&, std::string* err) = 0;
    virtual bool allocate(size_t size, Descriptor& desc, void** out_ptr) = 0;
    virtual void deallocate(const Descriptor&) = 0;
    virtual size_t available() const = 0;
    virtual void defragment() {}
    virtual void shutdown() = 0;
};

// include/yyshm/attacher.h
class Attacher {
public:
    virtual ~Attacher() = default;
    virtual Protocol protocol() const = 0;
    virtual bool can_attach(const Descriptor&) const = 0;
    virtual SegmentPtr attach(const Descriptor&, const AttachOptions&, std::string* err) = 0;
};

// include/yyshm/registry.h
yyshm::Registry::instance().register_provider(std::move(provider));
yyshm::Registry::instance().register_attacher(std::move(attacher));
```

### 1.3 定制协议编号

`Protocol` 预留 `CustomBase = 0x10000`，厂商从 `0x10001` 起申请：

```cpp
enum class Protocol : uint32_t {
    Invalid = 0, Posix = 1, Ashmem = 2, Memfd = 3,
    QnxPosix = 4, QnxTypedMem = 5, ZenohNative = 6,
    CustomBase = 0x10000,
};
```

描述符中 `flags |= AddressValid | CrossOs | NoRefcount`，`address` 放物理地址/厂商句柄，
`event_id` 放门铃编号，`name` 放厂商 key。

### 1.4 事件与 cache

```cpp
// include/yyshm/event_notifier.h
class EventNotifier {
public:
    virtual ~EventNotifier() = default;
    virtual bool signal(uint64_t event_id) = 0;
    virtual bool wait(uint64_t event_id, uint32_t timeout_ms) = 0;
    virtual bool try_wait(uint64_t event_id) = 0;
};

// include/yyshm/cache_ops.h
class CacheOps {
public:
    virtual ~CacheOps() = default;
    virtual bool enabled() const = 0;
    virtual void flush(const void* addr, size_t len) = 0;
    virtual void invalidate(void* addr, size_t len) = 0;
};
```

`ProviderConfig` 可选注入 `EventNotifier` / `CacheOps`；未注入时使用 `NoopEventNotifier` / `NoopCacheOps`。

### 1.5 与 zenoh-c 原生自定义 SHM 的关系（Linux 可选）

zenoh-c 本身提供 `zenoh::CppShmProviderBackend` / `CppShmClient` / `ProtocolId`，
可以在 **Linux + zenohc** 上把定制段直接接进 zenoh 的 SHM 协议：

```cpp
class SocShmBackend : public zenoh::CppShmProviderBackend { /* alloc/free/id/... */ };
auto provider = zenoh::CppShmProvider(std::make_unique<SocShmBackend>());
auto bytes    = zenoh::Bytes(std::move(yyshm_mut));
```

适配层 `src/backend/zenoh/zenoh_custom_shm_adapter.h` 预留了把 `yyshm::Provider` 包装成
`CppShmProviderBackend` 的实现位；**仅 zenohc 可用**，pico 端仍走 External 描述符。

### 1.6 注入方式与协议选择（推荐用法）

实现好 Provider/Attacher 后，**发布端**通过 `ShmConfig` 注入（无需再手动注册 Registry）：

```cpp
cfg.shm.custom_provider = std::make_shared<VendorProvider>();  // 非空即强制 External 路径
cfg.shm.custom_attacher = std::make_shared<VendorAttacher>();  // 必须同时提供
```

- 注入的 Provider 会在 `ExternalShmStrategy::initialize()` 中以 `ProviderConfig`
  完成初始化并注册进 `yyshm::Registry`（与平台默认实现共存）；
- 协议选择优先级：**注入的 custom_provider** → `cfg.shm.protocols` 白名单 → 平台默认 → Posix 兜底；
- `ProviderConfig.device` 由 `cfg.shm.device` 透传，可承载厂商设备节点等参数；
- 所有权为 `shared_ptr`，与 Registry 共享；策略 shutdown 时调用 `provider->shutdown()`。

**对端进程**（另一个 OS 的订阅端）不注入 Provider，只需：

```cpp
// 1. 注册映射端
yyshm::Registry::instance().register_attacher(std::make_shared<VendorAttacher>());
```

```json
// 2. 配置文件指定自定义协议编号（十进制或 0x 十六进制）
{ "shm": { "protocols": ["custom:0x10001"] } }
```

`custom:<id>` 由 `choose_protocol()` 解析并要求该协议已有注册的 Provider/Attacher，
不认识则返回 Invalid。

### 1.7 示例插件

`examples/custom_shm_plugin.cpp` 给出一个**可运行**的完整示例：
`VendorProvider`/`VendorAttacher`（示例用进程内 malloc 模拟厂商分配器，真实实现替换为
ioctl/mmap/门铃）→ `cfg.shm.custom_provider/custom_attacher` 注入 → 默认 zenoh 传输 +
厂商共享内存发布 10 帧 1 MB。已在本机 Linux（zenohc）与 Android 真机（zenohpico）验证。

---

## 2. 构建与交叉编译

### 2.1 顶层选项（`cmake/yymwOptions.cmake`）

| 选项 | 默认 | 说明 |
| --- | --- | --- |
| `YYMW_TRANSPORT` | `zenoh` | **编译期单选后端**：`zenoh` / `nng`。发布版只编进一个，应用与配置不感知。选 `nng` 时 core 直接编 `backend/nng` 并链 libnng，不再依赖 zenoh-c（见 §2.11） |
| `YYMW_BACKEND` | 自动 | zenoh 后端 flavor：`zenohc` / `zenohpico`（仅 `YYMW_TRANSPORT=zenoh` 时有意义） |
| `YYMW_NNG_INCLUDE_DIR` | 自动 | nng 头目录（含 `nng/nng.h`） |
| `YYMW_NNG_LIBRARY` | 自动 | 要链接的 `libnng`（共享 libyymw.so 需 **PIC** 版静态库） |
| `YYMW_BUILD_SHARED` | `ON` | 动态库 / 静态库 |
| `YYMW_SHM_ONLY` | `OFF` | 只构建共享内存层（不依赖 zenoh），QNX / Windows 编译性检查 |
| `ZENOH_CPP_PREFER_STATIC` | `ON` | zenoh 静态优先链接，OFF 退回动态（见 §2.9） |
| `YYMW_SHM_NATIVE` | Linux `ON` | zenoh-c 原生 SHM |
| `YYMW_SHM_POSIX` | `ON`（Windows 强制 `OFF`） | POSIX `/dev/shm` provider/attacher |
| `YYMW_SHM_ASHMEM` | Android `ON` | Android memfd 段 provider（`memfd_create` 直调，不依赖 `/dev/ashmem`） |
| `YYMW_SHM_QNX` | QNX `ON` | `/dev/shmem` 与 typed mem |
| `YYMW_SHM_WIN32` | Windows `ON` | Win32 命名映射 provider（`YYMW_HAS_WIN32_SHM`） |
| `YYMW_SHM_FD_CHANNEL` | Android `ON` | `AF_UNIX + SCM_RIGHTS`（Windows 强制 `OFF`） |
| `YYMW_SHM_CUSTOM` | `ON` | 注册表与插件接口 |
| `YYMW_BUILD_EXAMPLES` | `OFF` | 示例 |
| `YYMW_BUILD_TESTS` | `OFF` | 单测 |

### 2.2 平台自动选择（`cmake/yymwOptions.cmake`）

```cmake
if(NOT YYMW_BACKEND)
    if(ANDROID OR CMAKE_SYSTEM_NAME STREQUAL "QNX")
        set(YYMW_BACKEND zenohpico)
    else()
        set(YYMW_BACKEND zenohc)
    endif()
endif()
```

Windows 落 `else()` 分支默认 `zenohc`；但仓库内置预编译树尚无 `zenoh-c/win-x64`，
顶层 `CMakeLists.txt` 在配置期直接 `FATAL_ERROR` 并给出三种解决方式
（shm-only / 按 `<root>/zenoh-c/win-x64` 布局放置 Windows 版 zenoh-c / `-DZENOH_CPP_ROOT` 指到自备集成树）。
Windows 编译走 §2.8。

### 2.3 Linux（zenoh-c）

```bash
cmake -S . -B build-linux -DCMAKE_BUILD_TYPE=Release \
      -DYYMW_BACKEND=zenohc \
      -DYYMW_SHM_NATIVE=ON -DYYMW_SHM_POSIX=ON \
      -DYYMW_BUILD_EXAMPLES=ON -DYYMW_BUILD_TESTS=ON \
      -DZENOH_CPP_ROOT=3rdpart/zenoh-cpp   # 仓库内置预编译树（默认值）
cmake --build build-linux -j
```

依赖：`zenoh-c` 必须由 `-DZENOHC_BUILD_WITH_SHARED_MEMORY=ON` 构建，且开启 `unstable`，
否则 `api/shm/*` 不会被包含。

### 2.4 Android（zenoh-pico，已在 arm64 真机验证）

```bash
NDK=/path/to/android-ndk-r27d
cmake -S . -B build-android \
  -DCMAKE_TOOLCHAIN_FILE=$NDK/build/cmake/android.toolchain.cmake \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-28 \
  -DANDROID_STL=c++_shared \
  -DYYMW_BACKEND=zenohpico \
  -DYYMW_SHM_ASHMEM=ON -DYYMW_SHM_FD_CHANNEL=ON -DYYMW_SHM_NATIVE=OFF
cmake --build build-android -j
```

- Android 与 QNX 统一走 `3rdpart/zenoh-cpp/zenoh-pico/<platform>/`：其中包含
  `include/`、`lib/libzenohpico.{so,a}` 和 `lib/cmake/zenohpico`。
  `zenoh-cppConfig.cmake` 会按平台自动选中，无需再指定 `YYMW_ZENOH_PICO_ROOT`。
- bionic/NDK **不暴露** `shm_open`/`shm_unlink`，因此 Android 不编译
  `src/shm/linux/posix_shm.cpp`，只编译 `src/shm/android/ashmem_shm.cpp`。
- `ZENOHCXX_ZENOHPICO` 会排除所有 `api/shm/*`，`zenoh_native_shm.cpp` 只保留空实现。
- Android arm64 静态库（`libzenohpico.a`）的补编过程见
  [`05-zenoh-backend-build.md`](05-zenoh-backend-build.md) §7（2026-11-27 实测）。

运行前推送（默认静态链接，`libyymw.so` 已包含 pico，无需推送 `libzenohpico.so`）：

```bash
D=/data/local/tmp/yymw_android
adb shell mkdir -p $D
adb push build-android/output/bin/yymw_pub build-android/output/bin/yymw_sub \
         build-android/output/lib/libyymw.so \
         $NDK/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so \
         $D/
adb shell chmod 755 $D/yymw_pub $D/yymw_sub
```

> 若 `-DZENOH_CPP_PREFER_STATIC=OFF` 退回动态链接，则需额外推送
> `3rdpart/zenoh-cpp/zenoh-pico/android-arm64/lib/libzenohpico.so` 并设置 `LD_LIBRARY_PATH`。

> 本机实测 Android 16 / arm64：External SHM（ashmem + `SCM_RIGHTS`）1 MB × 50
> 全部收到且 `shm=1`。纯拷贝受 pico `Z_BATCH_UNICAST_SIZE = 2048` 限制，
> 64 B 稳定、512 B~1 KB 有丢包、4 KB 以上收不到，大负载必须走 External SHM。
>
> 一键复现：`PORT=17476 ./scripts/android_shm_test.sh`
>
> 视频帧 1 发 2 收：`PORT=17483 ./scripts/android_video_shm_test.sh`，
> 默认 100 × 1 MB = 100 MB；实测两个订阅端各 100/100，`rc_min=2 rc_max=3`，
> 发布端 fds 107→5。4 MB 大帧（25 × 4 MB）与 10 帧 burst 同样通过。
> 单帧 100 MB：`FRAMES=1 FRAME_SIZE=104857600 MAX_CHUNK=134217728
> SEGMENT_SIZE=134217728 ./scripts/android_video_shm_test.sh`，实测 1/1 × 2，
> `rc=3`，约 438 MB/s，fds 8→5。

### 2.5 Android 单块共享内存上限与视频帧尺寸

**Android 系统本身没有小的固定上限。** `ASharedMemory_create(name, size)` 的 `size`
是 `size_t`，只在 size==0 时返回 `-EINVAL`；实际限制来自 64 位虚拟地址空间、
设备内存/tmpfs 以及进程 fd 数。Binder 的 1 MB transaction 限制**不适用**，
因为这里传的是 fd + 描述符，不是把帧数据塞进 Binder。

> 实现注：本节上限探测基于 `ASharedMemory_create`；当前 `AshmemProvider`
> （`src/shm/android/ashmem_shm.cpp`）实际用 `memfd_create` 直调创建匿名段
> （不依赖 `/dev/ashmem`、不链接 `libandroid`），fd 传递路径不变，上限结论同样适用。

本机实测（Android 16 / arm64，24 GB RAM，`/dev` tmpfs 5.2 GB）：

| 单块大小 | create + mmap |
| --- | --- |
| 4 / 16 / 64 / 128 / 256 / 512 MB | OK |
| 1 GB | OK |
| 2 GB | `mmap` 成功但 `ASharedMemory_getSize` 返回异常值（32 位 ashmem ioctl 路径不可靠），不建议依赖 |

**中间件层的限制**是 `ShmConfig.max_chunk`（默认 32 MiB）和 `segment_size`
（默认 64 MiB）：

| 场景 | 单帧大小（无 stride） | 建议 `max_chunk` |
| --- | --- | --- |
| 720p YUYV (1280×720×2) | 1.76 MiB | 8 MiB |
| 1080p YUYV (1920×1080×2) | 3.96 MiB | 8–16 MiB |
| 1080p YUYV + 2048 stride | 4.22 MiB | 8–16 MiB |
| 4K YUYV (3840×2160×2) | 15.82 MiB | 32 MiB |
| 4K YUYV + 4096 stride | 16.88 MiB | 32 MiB |
| 8K YUYV (7680×4320×2) | 63.28 MiB | 128 MiB |
| 单帧 100 MiB | 100 MiB | 128 MiB |

> 注意：`1080p YUYV` 单帧约 **4 MB**，不是上百兆；100 MB 约等于 24 帧
> 1080p YUYV、6 帧 4K YUYV，或 1.5 帧 8K YUYV。若业务确实要单帧 100 MB，
> 把 `max_chunk` 和 `segment_size` 都设到 128 MiB 即可（已实测通过）。
>
> 摄像头的实际 buffer 往往带 stride padding，按 `stride × height × 2` 计算，
> 不要只用 `width × height × 2`。默认 4 MiB 对 1080p + stride 偏紧，已调到 32 MiB。
>
> 实测：24 帧 `2048×1080×2`（4.22 MiB/帧，约 101 MB）在默认 32 MiB 下通过；
> 单帧 100 MiB 在 `max_chunk=128 MiB` 下通过。两个订阅端各 24/24，
> `verify_fail=0`、`attach_fail=0`，发布端 fds 31→5 / 8→5。
>
> **生产建议**：当前 `AshmemProvider` 是 one-shot，每帧建一个段、传一次 fd。
> 30/60 fps 的摄像头管线建议改成 **帧池**：启动时建一个 `N × frame_size` 的大段，
> 按 slot 复用，描述符只带 `offset/chunk_index`，fd 只在建池时传一次。
> `Descriptor.offset/chunk_index`、`BumpAllocator/FreeListAllocator` 和
> `ShmHeader.refcount` 已经为此预留。

### 2.6 共享内存池（Pooled）

通过 `ShmConfig.alloc_mode` 选择，无需改通信层代码：

```cpp
cfg.shm.mode                 = yymw::ShmMode::External;
cfg.shm.alloc_mode           = yymw::ShmAllocMode::Pooled;
cfg.shm.pool_slot_size       = 4 << 20;   // 0 = 发布端按首帧大小自动
cfg.shm.pool_slot_count      = 8;
cfg.shm.pool_wait_ms         = 1000;
cfg.shm.pool_retire_grace_ms = 200;
```

- `PooledProvider` 在发布端首次 `allocate` 时 lazy 创建池段；纯订阅端的 provider
  不会分配池段。
- `PooledAttacher` 首次收到该池描述符时映射整段并缓存，后续帧只操作 slot 元数据。
- 每个 slot 独立 `refcount/generation/length`，最后一个 release 归还 slot。

Android 实测（1 发 2 收）：

| 场景 | 结果 |
| --- | --- |
| 100 × 1 MB，16 slot | 100/100 × 2，`rc=2/3`，fds 8→6，约 44.8 MB/s |
| 25 × 4 MB，8 slot | 25/25 × 2，`rc=2/3`，fds 8→6，约 127.6 MB/s |
| 单帧 100 MB，2 slot | 1/1 × 2，`rc=2/3`，fds 8→6，约 423.7 MB/s |
| 100 × 1 MB，8 slot，10 帧 burst | 100/100 × 2，`rc=2/3`，slot 复用正常 |

> 对比 OneShot：100 × 1 MB 时发布端 fds 为 107→5；Pooled 仅 8→6，
> 因为池段只传一次 fd，没有每帧 fd 创建/传递/关闭。

### 2.7 QNX（编译性检查 / zenoh-pico）

QNX 共享内存层已实现两种模型（`src/shm/qnx/qnx_shm.cpp`）：

- **QnxPosix**（`Protocol::QnxPosix`）：`shm_open` 名字映射到 `/dev/shmem/<name>`，
  one-shot 段 + 段头引用计数 + 延迟回收，行为与 Linux Posix 一致，协议号独立；
- **QnxTypedMem**（`Protocol::QnxTypedMem`）：QNX 专有 typed memory object，
  `posix_typed_mem_open(path, O_RDWR, POSIX_TYPED_MEM_ALLOCATE_CONTIG)` +
  `mmap(MAP_SHARED | MAP_PHYS, offset=0)`。固定 contig 区域（如
  `/dev/mem/ram/contig-64M`）offset 0 物理地址确定，发布端与订阅端对同一 path
  各自 open + mmap 即共享同一块物理连续内存——适用于 SoC 内跨 OS（安卓/Linux/QNX）
  与 DMA buffer 场景。不支持 fd 传递，typed object 不 unlink（BSP 管理的持久资源）。
  通过编译开关 `YYMW_HAS_QNX_TYPED_SHM`（`YYMW_SHM_QNX=ON`，QNX 下默认开）+
  运行时环境变量 `YYMW_ENABLE_QNX_TYPED_MEM` 注册；typed path 由
  `YYMW_QNX_TYPED_MEM_PATH` 或 `ProviderConfig.device` 指定。

编译性检查（只编译 shm 层，不依赖 zenoh）：

```bash
# 参考 xms_service/lk2a_8775_meter/scripts/buildQnx.sh 的工具链加载方式
./scripts/build_qnx.sh           # 或 clean 全量
./scripts/build_qnx.sh env       # 只加载 QNX 环境，手动 cmake
```

脚本内部等价于：

```bash
source $QNX_SDP/qnxsdp-env.sh
cmake -S . -B build-qnx \
  -DCMAKE_TOOLCHAIN_FILE=cmake/qnx-aarch64.toolchain.cmake \
  -DYYMW_SHM_ONLY=ON
cmake --build build-qnx -j
```

QNX 7.1 SDP（GCC 8.3.0）编译要点：

- C++ 标准用 `gnu++17`（`CMAKE_CXX_EXTENSIONS ON`）：严格 `c++17` 的
  `__STRICT_ANSI__` 下 QNX 头文件不暴露 `__EXT_QNX`（`MAP_PHYS` 等）与 POSIX 声明；
- C++ 变体用 `gcc_ntoaarch64le_gpp`（GNU libstdc++，C++17 完整支持）；
- **已知冲突**：QNX 的 `yvals.h` 定义 `_C2=1`，会破坏 GCC 8 libstdc++ 的
  `stl_map.h`（模板参数 `_C2`），通过 `-include cmake/qnx_gpp_fix.h`
  （先展开 `yvals.h` 再 `#undef _C2`）解决；
- QNX 下 AF_UNIX 位于 `libsocket`，构建已自动链接。

zenoh 后端在 QNX 上的补丁细节（去掉 `-pipe`、显式 `#include <sys/socket.h>`、
`ZENOH_QNX` 平台头、`/dev/urandom` 随机数）见
[`05-zenoh-backend-build.md`](05-zenoh-backend-build.md) §3.5；
预编译树 `3rdpart/zenoh-cpp/zenoh-pico/qnx-aarch64/` 已按该补丁集成（`.so` 与 `.a` 均就位）。

### 2.8 Windows（MSVC）

Windows 只验证了 MSVC + Ninja 工具链；共享内存层走 Win32 命名映射 provider（见
[`02-shm-design.md`](02-shm-design.md) §8.1），全量构建需自备 `zenoh-c/win-x64` 预编译。

```bat
rem 默认 / shm：只构建共享内存层（不依赖 zenoh）
scripts\build_win.bat

rem test：共享内存层 + 单元测试，并运行 ctest
scripts\build_win.bat test

rem full：全量构建（zenohc 后端，需 3rdpart/zenoh-cpp/zenoh-c/win-x64 就位）
scripts\build_win.bat full

rem clean：删除 build-win 后按默认模式重建
scripts\build_win.bat clean
```

`build_win.bat` 自动探测 VS（VS2022/VS2019，可用 `VS_DIR` 指定）并加载 `vcvars64`，
默认使用 `%QT_DIR%\Tools` 下的 cmake/ninja（`QT_DIR` 默认 `C:\App\Qt`，可用环境变量覆盖）。

等价手动命令（test 模式）：

```bat
cmake -S . -B build-win -G Ninja -DYYMW_SHM_ONLY=ON -DYYMW_BUILD_TESTS=ON
cmake --build build-win --parallel
ctest --test-dir build-win --output-on-failure
```

要点：

- MSVC 编译选项由 `cmake/yymwOptions.cmake` 统一注入，无需手动传：
  `/utf-8 /permissive- /Zc:__cplusplus /Zc:preprocessor /W3` +
  `NOMINMAX / WIN32_LEAN_AND_MEAN / _WIN32_WINNT=0x0A00 / _CRT_SECURE_NO_WARNINGS`。
  `/utf-8` 必加：源码是无 BOM 的 UTF-8 中文注释，缺省时 MSVC 按 CP936 解码会吞掉换行，
  产生成片 C2838/C2059 语法错误（首轮测试的 P0 问题，见
  [`06-windows-test-report.md`](06-windows-test-report.md) §3.1）。
- Windows 下 `YYMW_SHM_WIN32` 强制 ON（`YYMW_HAS_WIN32_SHM`），
  `YYMW_SHM_POSIX` / `YYMW_SHM_FD_CHANNEL` / `YYMW_SHM_NATIVE` 强制 OFF；
  `src/CMakeLists.txt` 只编译 `src/shm/windows/win_shm.cpp`，排除 posix/dmabuf/fd_channel。
- 全量构建缺 `win-x64` 预编译时，顶层 `CMakeLists.txt` 配置期即 `FATAL_ERROR`
  并列出三种解决方式（shm-only / 放置 win-x64 树 / 指定 `ZENOH_CPP_ROOT`）。
- 实测环境与结果（MSVC 19.43 / Win10，`ctest` 5/5 PASS 含 `test_win32_shm`）
  与遗留问题清单见 [`06-windows-test-report.md`](06-windows-test-report.md)。

### 2.9 zenoh 后端静态链接（三平台）

- `ZENOH_CPP_PREFER_STATIC`（默认 ON，定义于 `cmake/yymwOptions.cmake`）由
  `3rdpart/zenoh-cpp` 各包配置（`zenohcConfig.cmake` / `zenohpicoConfig.cmake`）消费：
  静态库存在时优先链接静态库，`OFF` 退回动态。
- 默认产物**不再依赖 `libzenohc.so` / `libzenohpico.so`**，部署无需携带 zenoh 运行库。
- 静态库位置（均为仓库内置预编译树内）：

  | 平台 / 后端 | 静态库 |
  | --- | --- |
  | Linux x64 / zenoh-c | `3rdpart/zenoh-cpp/zenoh-c/linux-x64/lib/libzenohc.a` |
  | Linux x64 / zenoh-pico | `3rdpart/zenoh-cpp/zenoh-pico/linux-x64/lib/libzenohpico.a` |
  | Android arm64 / zenoh-pico | `3rdpart/zenoh-cpp/zenoh-pico/android-arm64/lib/libzenohpico.a`（补编见 [`05-zenoh-backend-build.md`](05-zenoh-backend-build.md) §7） |
  | QNX aarch64 / zenoh-pico | `3rdpart/zenoh-cpp/zenoh-pico/qnx-aarch64/lib/libzenohpico.a` |

- Windows：`win-x64` 集成树尚缺；补齐时按
  `3rdpart/zenoh-cpp/zenoh-c/win-x64/lib/`（含 `libzenohc.a`/`.lib` 与 `lib/cmake/zenohc`）布局放置即可。
- Android 实测：静态链接后 `libyymw.so` 的 `DT_NEEDED` 不再包含 `libzenohpico.so`。

### 2.10 产物

| 平台 | 库 | 依赖 |
| --- | --- | --- |
| Linux | `libyymw.so` / `libyymw.a` | 默认静态包含 `libzenohc.a`；`ZENOH_CPP_PREFER_STATIC=OFF` 时依赖 `libzenohc.so` |
| Android | `libyymw.so` | 默认静态包含 `libzenohpico.a`；不链接 `libandroid`（memfd 直调，vendor 分区可用） |
| QNX | `libyymw.so` | 默认静态包含 `libzenohpico.a`；`libc.so.5`、`libsocket`（AF_UNIX） |
| Windows | `yymw_shm.lib`（shm-only）/ `yymw.lib`（全量） | `kernel32`；全量另需自备 `zenoh-c/win-x64` 预编译 |

### 2.11 nng 后端（编译期单选，PC / Android 已验证）

发布 nng 单后端版：`YYMW_TRANSPORT=nng`，core 直接编入 `backend/nng/nng_backend.cpp`
并链 `libnng`，产物**不依赖 zenoh-c**（`ldd libyymw.so` 无 zenoh）。

```bash
# 先编一个 PIC 版 nng 静态库（共享 libyymw.so 必需 -fPIC）
cmake -S nng -B nng/build-pc-pic -G Ninja -DBUILD_SHARED_LIBS=OFF \
      -DBUILD_STATIC_LIBS=ON -DNNG_TESTS=OFF -DCMAKE_POSITION_INDEPENDENT_CODE=ON
cmake --build nng/build-pc-pic

# 再编 yymw（nng 后端）
cmake -S . -B build-nng -DYYMW_TRANSPORT=nng \
      -DYYMW_NNG_INCLUDE_DIR=<nng>/include \
      -DYYMW_NNG_LIBRARY=<nng>/build-pc-pic/libnng.a \
      -DYYMW_BUILD_TESTS=ON
cmake --build build-nng
```

要点：
- **PIC 必需**：非 PIC 的 `libnng.a` 链进共享库会报
  `relocation R_X86_64_PC32 ... recompile with -fPIC`。arm64/Android NDK 默认即位置无关。
- **端点自动转换**：配置里写 zenoh 风格 `tcp/host:port` 即可，nng 后端内部转 `tcp://host:port`。
- **发现/掉线**：nng 无组播 scouting，靠 `discovery`（beacon + lease）在 yymw 内补齐，见 `docs/09`。
- **SHM 面**：nng 后端当前 `allocate_shm` 回退堆拷贝（传输面纯 nng）；接 yyshm 零拷贝为后续项，见 `docs/08`。
- Android 用 `build-android/libnng.a`（NDK r27d，arm64-v8a）。

---

## 3. 测试矩阵

### 3.1 单元测试

| 用例 | 内容 |
| --- | --- |
| `test_descriptor` | 序列化/反序列化、版本兼容、非法 magic/长度拒绝 |
| `test_refcount` | 多线程 + 多进程 retain/release、generation ABA、last-release 回收 |
| `test_allocator` | bump 回绕、free list 各档位、并发分配、碎片化 |
| `test_pool_header` | 池段布局、slot 元数据、复用与回收、holder-PID 记录（v2） |
| `test_crash_reap` | 订阅者崩溃（SIGKILL）后 reaper 经 `kill(pid,0)` 探活代理释放 slot 引用（POSIX 平台） |
| `test_fd_channel` | `SCM_RIGHTS` 传 fd、超时、peer uid 校验、fd 上限（POSIX 平台；Windows 跳过） |
| `test_win32_shm` | Win32 bootstrap → allocate → 按名 attach → 数据一致 → refcount（仅 Windows） |

### 3.2 多进程集成

| 场景 | 平台 | 判定 |
| --- | --- | --- |
| Native SHM 8 MB 文件 | Linux | `as_shm()` 非空，`sha256` 一致 |
| External POSIX 8 MB | Linux（强制 External） | 描述符传输 + name attach，`sha256` 一致 |
| External memfd + fd | Android | 双进程，`/proc/<pid>/fd` 前后无增长 |
| External Win32 命名映射 | Windows（MSVC） | `test_win32_shm`：bootstrap → allocate → 按名 attach → 数据一致 → refcount 归零 |
| External QNX POSIX | QNX | name attach 成功 |
| Custom 物理地址 | SoC 两侧 | 地址映射 + 事件唤醒，内容一致 |
| **传输层注入** | Linux / Android | `yymw_custom_backend`（回环）：pub→sub 投递 + RPC，`backend=loopback` |
| **SHM 注入** | Linux / Android | `yymw_custom_plugin`：厂商 Provider 分配 10 × 1 MB，`shm=external`，`alloc_fail=0` |
| 混合后端 | Linux(zenohc) ↔ Android(pico) | 自动回退 Copy，数据正确 |
| 崩溃恢复 | 各平台 | `kill -9` 发布端，reaper 清理段，订阅端不 hang（方案见 [`02-shm-design.md`](02-shm-design.md) §8.2） |
| 压力 | Linux/Android | 4 pub × 8 sub，1KB/64KB/4MB，30 min，RSS/fd 稳定 |

### 3.3 性能基线（P0 先测 Linux）

- 消息延迟：1 KB / 64 KB / 1 MB / 8 MB 的 P50/P99；
- 吞吐：单 pub 单 sub、单 pub 多 sub；
- 对比：纯拷贝 vs Native SHM vs External SHM；
- 关注：`alloc` 失败率、`fallback_copy` 比例、`attach` 超时率。

---

## 4. 风险与对策

| 风险 | 影响 | 对策 |
| --- | --- | --- |
| Android SELinux 拒绝跨应用 `SCM_RIGHTS` | fd 传不过去 | 同 uid 通道；或改用 Binder 传 fd；文档记录策略 |
| Android 低版本无 `memfd_create` | provider 不可用 | 用 `ASharedMemory_create`（API 26+）或 `ashmem` ioctl |
| QNX `SCM_RIGHTS` 支持不确定 | fd 路径不可用 | 默认 name attach，fd 仅作备选；P3 实测 |
| QNX typed memory 需 BSP 支持 | 物理连续内存不可用 | 退回普通 POSIX shm |
| 跨 OS 非一致性互连 | 读到脏数据 | 强制 `CacheOps` flush/invalidate |
| `std::atomic` 非 lock-free | 引用计数错误 | 编译期 `static_assert`；只支持 64 位目标 |
| 双发导致带宽翻倍 | 带宽浪费 | 关闭 `fallback_copy`，用阶段 4 能力协商 |
| 段被复用 ABA | 读到错误数据 | `generation` 校验 + attach 失败回退 |
| pico 无 SHM，跨后端零拷贝失效 | 跨 Linux/Android 退化为拷贝 | 明确边界：零拷贝只在同后端同协议内保证 |
| zenoh-c SHM 为 unstable API | 升级可能破坏接口 | 锁定 zenoh 1.10.2；适配层隔离 |

---

## 5. 后续工作项

1. orphan reaper 落地：QNX `/dev/shmem` 与 Linux `/dev/shm` 崩溃残留扫描 + owner 存活检测
   （方案已定稿，见 [`02-shm-design.md`](02-shm-design.md) §8.2 / §10）。
2. `include/yyshm/` 公共接口补 `YYMW_API` 导出宏并切回 hidden 可见性
   （Windows DLL 发布场景需要，见 [`06-windows-test-report.md`](06-windows-test-report.md) §7）。
3. Windows 全量打通：补 `3rdpart/zenoh-cpp/zenoh-c/win-x64` 预编译（含静态库与 cmake 包配置）。
4. 定制插件示例与 SoC 联调。
5. 能力协商与混合模式（阶段 4，见 [`01-architecture.md`](01-architecture.md) §5）。
