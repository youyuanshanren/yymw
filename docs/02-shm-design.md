# 02 共享内存设计

本文描述 `External` 模式下的共享内存数据面：段头、跨进程引用计数、分配器、描述符与控制面协议、fd 传递、生命周期与故障恢复。

> `Native` 模式（Linux + zenoh-c）不使用本文的段与引用计数，直接使用 zenoh 的 `ZShmMut` / `ZShm`。
> 本文的接口在 `include/yyshm/` 中定义，两种模式共用 `Descriptor` 与 `Segment` 抽象。

---

## 1. 段布局

每个共享内存段 = **段头 + 数据区**。段头固定 64 字节对齐，便于不同编译器/架构一致访问。

```
offset 0                    ┌──────────────────────────────┐
                            │ ShmHeader (固定 256 B)        │
                            │  magic/version/protocol       │
                            │  segment_size/header_size     │
                            │  refcount (atomic u64)        │
                            │  state    (atomic u32)        │
                            │  generation (atomic u64)      │
                            │  owner_pid/owner_uid          │
                            │  alloc_offset/live_bytes      │
                            │  name[96]                     │
                            │  reserved[..]                 │
offset header_size (256)     ├──────────────────────────────┤
                            │ Chunk 0                       │
                            │ Chunk 1                       │
                            │ ...                           │
                            │ (对齐到 64B)                   │
                            └──────────────────────────────┘
```

```cpp
// include/yyshm/refcount.h
struct ShmHeader {
    static constexpr uint32_t kMagic   = 0x5A53484Du;  // "YYSHM" LE
    static constexpr uint16_t kVersion = 1;
    static constexpr size_t   kAlign   = 64;
    static constexpr size_t   kNameMax = 96;

    uint32_t magic;
    uint16_t version;
    uint16_t header_size;
    uint32_t protocol;          // yyshm::Protocol
    uint32_t flags;
    uint64_t segment_size;      // 含段头
    uint64_t generation;        // 段复用代数，防止 ABA
    std::atomic<uint64_t> refcount;
    std::atomic<uint32_t> state; // ACTIVE / DRAINING / DEAD
    uint64_t owner_pid;
    uint64_t owner_uid;
    std::atomic<uint64_t> alloc_offset; // bump 指针（相对数据区）
    std::atomic<uint64_t> live_bytes;
    uint32_t free_head;         // free list 头（chunk index，0xFFFFFFFF 为空）
    uint32_t chunk_count;
    char     name[kNameMax];
    uint8_t  reserved[64];
};
static_assert(std::atomic<uint64_t>::is_always_lock_free,
              "cross-process refcount requires lock-free 64-bit atomics");
static_assert(sizeof(ShmHeader) <= 256);
```

约束：

- 只用 **lock-free** 的 `std::atomic<uint64_t/u32>`；目标均为 64 位（x86_64 / aarch64），满足。
- 所有多字节字段为固定字节序（建议小端，与目标平台一致），跨架构场景在序列化层转换。
- 段头不使用 `std::mutex`/`pthread_mutex_t`，避免 `PTHREAD_PROCESS_SHARED` 在 bionic/QNX 上的差异。
- `generation` 在段被复用（bump 归零）时递增，描述符携带它，attach 时校验，避免旧描述符命中新段。

## 2. 状态机与生命周期

```
        create()                 last release()
  ───────────────→ ACTIVE ─────────────────────→ DRAINING
                     │                              │
                     │ owner unlink / 崩溃           │ reaper/owner
                     ▼                              ▼
                   DEAD ←───────────────────────────┘
                     │
                     └─ 段被 unlink / 内存回收
```

- `refcount`：创建时为 1（owner 自己持有）；每次 `attach` +1，每次 `release` -1。
- `ACTIVE`：正常读写。
- `DRAINING`：`refcount==0`，不再接受新 attach，分配器可整体 reset。
- `DEAD`：owner 已 `shm_unlink` 或 reaper 判定无主。
- **谁负责 unlink**：Linux/QNX 采用“创建者 unlink + 最后持有者兜底”：
  - 创建者析构时若 `refcount==0` 直接 `shm_unlink`；
  - 否则标记 `DRAINING`，由最后一个 `release` 的进程执行 `shm_unlink`（需要段头记录 `name` 和协议）。
  - 进程崩溃时，`refcount` 不会自动回退。用 **owner_pid 存活检测 + orphan reaper** 兜底：
    `kill(owner_pid, 0)` 为 ESRCH 且 `refcount` 在一段时间内不变 → 强制 `DEAD` + `shm_unlink`。
- Android ashmem/memfd 没有全局名字，段随最后一个 fd 关闭自动销毁；`refcount` 仅用于池内 chunk 复用，
  不需要 `shm_unlink`。这也是 Android 必须传 fd 的原因。

## 3. 分配器

段内提供两种分配器，由 `ProviderConfig.allocator` 选择：

### 3.1 BumpAllocator（默认，适合短生命周期小消息）

- `alloc(size)`：`offset = fetch_add(size + align)`，返回旧值；跨过段尾返回失败。
- 不回收单个 chunk；当 `live_bytes==0`（所有 chunk 已 release）时，`generation++`、`alloc_offset=0`。
- 优点：无锁、无 ABA；缺点：长尾大消息会导致提前回绕。
- 适用：日志、遥测、视频帧（帧消费完即释放）。

### 3.2 FreeListAllocator（适合大小混合、长生命周期）

- 段头维护固定档位的 free list：`64B, 256B, 1KB, 4KB, 16KB, 64KB, 256KB, 1MB, 4MB`。
- 每个 chunk 前 8 字节存 `next` 索引，栈式 Treiber push/pop（`std::atomic<uint32_t>` + CAS）。
- `alloc`：向上取整到档位，pop 失败则从 bump 区切一块新 chunk 挂到该档位。
- `free`：push 回对应档位；`live_bytes -= size`。
- 适用：RPC 负载、变长事件。

> 两种分配器都只操作**段内**元数据，不依赖进程内堆；所有指针用“相对数据区的偏移”表示，避免不同进程 `mmap` 基址不同。

### 3.3 池化模式（Pooled）

`ShmConfig.alloc_mode == Pooled` 时使用 `PooledProvider / PooledAttacher`。

布局（inner one-shot 段内部）：

```
inner ShmHeader (256B)
PoolHeader {
    magic/version(=2)/header_size
    slot_size / slot_count
    SlotMeta    slots[kMaxPoolSlots = 64]
    SlotHolders holders[kMaxPoolSlots]   // v2：每 slot 最多 16 个持有者 PID
}
slot 0
slot 1
...
```

`SlotMeta`：

| 字段 | 作用 |
| --- | --- |
| `refcount` | 0 空闲；producer `allocate` 置 1；consumer `attach` +1 |
| `state` | 0 空闲 / 1 活跃（诊断） |
| `generation` | slot 复用代数，防 ABA |
| `length` | 当前帧长度 |

`SlotHolders`（v2 新增，与 `slots` 平行）：`pids[16]`（atomic i32，-1 空）。
`attach` 成功后写入本进程 PID，`release` 时清除；供发布者 reaper 探活回收。

流程：

1. 生产端首次 `allocate` 时 lazy 创建池段（`inner->allocate(pool_size)`），初始化 `PoolHeader`
   （`holders` 全置 -1）；`acquire_slot` 拿到 slot 时一并 `holders[slot].reset()`，清上代残留。
2. `allocate`：扫描 `refcount == 0` 的 slot，CAS `0→1`；`generation++`；写 `length`；
   描述符带 `chunk_index / offset / length / chunk_generation`。
3. `deallocate`：把 slot 放入 retired 列表，`pool_retire_grace_ms`（默认 200 ms）后
   释放 producer 引用；50 ms reaper 周期执行。
4. 消费端首次收到该池描述符时，通过 fd/name 映射整段并缓存
   （key = `segment_lo/hi/generation`）。
5. 后续帧：校验 `slot.generation == desc.chunk_generation`、
   `slot.length == desc.length`，CAS `refcount+1`，并把本进程 PID 写入 `holders[slot]`，
   返回 `SlotSegment`（持有 `holder_pid`）。
6. `SlotSegment` 析构 `release`：先从 `holders[slot]` 摘掉自己的 PID，再 CAS `refcount-1`；
   refcount 归零时 `length/state` 清零，slot 可复用。

#### 3.3.1 订阅者崩溃回收（holder-PID 探活）

问题：消费端 `SegmentPtr` 的 `release` 依赖进程正常析构；若订阅者被 SIGKILL，
`refcount` 不会回退 → slot 永久泄漏。

解决（`PooledProvider::reap_dead_holders()`，与 retire 收集同在 50 ms reaper 循环）：

- 遍历每个活跃 slot 的 `holders.pids[]`；
- 对每个非空 PID 执行 `kill(pid, 0)`：
  - `0` / `EPERM` → 进程存活，跳过；
  - `ESRCH` → 进程已死，`force_remove_pid(pid)` 摘除并**代理 `refcount-1`**，归零则释放 slot。
- 全 lock-free（holders 是段内 atomic 数组，除 `kill()` 外无锁无 syscall）。
- 降级：holders 满（>16 持有者）时仍允许 attach，只是不记录 PID，退化为依赖 `retire_grace_ms` 兜底。
- PID 复用风险极低（slot 生命周期短）；量产可换 `pidfd`（Linux 5.3+）。

验证：`test_crash_reap`（1 个订阅者崩溃）、多子进程同时崩溃场景均通过。


与 3.1/3.2 的 Bump/FreeList 的区别：

- Bump/FreeList 用于**单个段内**变长分配；
- Pooled 用**固定 slot 表**，slot 大小一致，生产端/消费端都只操作 slot 元数据；
- Pooled 的 fd 只传一次，适合 30/60 fps 视频；OneShot 每帧传 fd。

## 4. 描述符（Descriptor）

描述符是 External 模式在线路上传递的唯一 SHM 信息，固定长度、可直接 `memcpy`。

```cpp
// include/yyshm/descriptor.h
struct Descriptor {
    static constexpr uint32_t kMagic   = 0x5A53484Du;
    static constexpr uint16_t kVersion = 1;
    static constexpr size_t   kNameMax = 96;

    uint32_t magic;          // kMagic
    uint16_t version;        // kVersion
    uint16_t flags;          // NameValid / FdRequired / AddressValid / ...
    uint32_t protocol;       // yyshm::Protocol
    uint32_t header_size;    // sizeof(Descriptor)，用于前向兼容
    uint64_t segment_lo;     // 段 id（128 位，随机生成）
    uint64_t segment_hi;
    uint64_t generation;
    uint64_t offset;         // 相对数据区
    uint64_t length;         // 有效载荷长度
    uint32_t chunk_index;    // 池内索引，OneShot 时为 0xFFFFFFFF
    int32_t  owner_pid;
    uint64_t address;        // Custom：物理地址/厂商句柄
    uint64_t event_id;       // Custom：事件/门铃编号
    uint32_t payload_crc32;  // 可选
    uint32_t name_len;       // name 实际长度（允许内嵌 '\0'）
    char     name[kNameMax]; // POSIX/QNX 名字、Android fd 通道地址、或 Custom key
};
static_assert(std::is_trivially_copyable_v<Descriptor>);
```

`flags`：

| 位 | 名称 | 含义 |
| --- | --- | --- |
| 0 | `NameValid` | `name` 可用于 `shm_open` attach |
| 1 | `FdRequired` | 必须通过 fd 通道获取句柄（Android） |
| 2 | `AddressValid` | `address` 有效（Custom / 物理地址） |
| 3 | `EventValid` | `event_id` 有效，需要 `EventNotifier` |
| 4 | `ReadOnly` | 接收端只读映射 |
| 5 | `CrossOs` | 跨 OS 定制段，禁止 fd/name 路径 |
| 6 | `NoRefcount` | 生命周期由厂商/owner 管理，不操作段头计数 |
| 7 | `Pooled` | 段是池，`chunk_index` 有效 |

## 5. 控制面协议（Envelope）

External 模式下，zenoh payload 是一个 `Envelope`：

```
 0        4      5      6        8                 16
 ┌────────┬──────┬──────┬────────┬─────────────────┬──────────────┐
 │ "YYMW1" │ ver  │ type │ flags  │ msg_id (u64)    │ body_len(u32)│
 └────────┴──────┴──────┴────────┴─────────────────┴──────────────┘
 │ body: Descriptor 或 内联字节                                     │
 └──────────────────────────────────────────────────────────────────┘
```

```cpp
// include/yyshm/envelope.h
enum class MsgType : uint8_t {
    Descriptor   = 1,  // body = Descriptor
    InlineCopy   = 2,  // body = 原始字节（小消息走这里，省一次分配）
    Release      = 3,  // body = Descriptor 子集：显式释放长生命周期块
    RequestCopy  = 4,  // 接收端无法 attach，请求发布端补发拷贝
    Capability   = 5,  // 能力通告
    Heartbeat    = 6,
};

struct EnvelopeHeader {
    char     magic[4];   // 'Z','M','W','1'
    uint8_t  version;
    MsgType  type;
    uint16_t flags;
    uint64_t msg_id;
    uint32_t body_len;
};
```

规则：

1. `msg_id` 由发布端单调递增（每 Publisher 一个计数器），接收端用它去重和关联 `RequestCopy`。
2. `Envelope` 的 `body` 若是 `Descriptor`，接收端 attach 成功后**必须**在消费完调用 `segment->release()`；
   若消费是异步的，由 `Message` 持有 `SegmentPtr`，析构时自动 release。
3. `Release` 仅用于“发布端持有、接收端延后释放”的长生命周期缓冲（如环形帧池）。
4. `RequestCopy` 走 `<topic>/@shm/ack`，发布端收到后在 `<topic>` 补发一条 `InlineCopy`（同一 `msg_id`）。

## 6. 双发与去重（fallback_copy）

发布端在 External 模式下的决策：

```
if (size < cfg.shm.threshold)      -> 只发 InlineCopy 到 <topic>
else if (provider.allocate 成功)   -> 发 Descriptor 到 <topic>/@shm
                                      if (fallback_copy) 同时发 InlineCopy 到 <topic>
else                               -> 发 InlineCopy 到 <topic>
```

接收端：

- 同时订阅 `<topic>` 和 `<topic>/@shm`。
- 维护一个 `msg_id` 的近期 LRU（默认 1024 条，时间窗 2 s）。
- 收到 Descriptor 后记录 `msg_id` 为“已用 SHM”；随后收到同 `msg_id` 的 InlineCopy 直接丢弃。
- 若先收到 InlineCopy（网络乱序），则先投递拷贝；随后到达的 Descriptor 若 `msg_id` 已投递则只 release、不重复回调。
- 无法 attach（协议不支持/超时）时，向 `<topic>/@shm/ack` 发 `RequestCopy`，并等待 InlineCopy；
  超时则丢弃并计数 `shm_attach_failed`。

> 双发会让不支持 SHM 的节点也能收到数据，代价是 SHM 节点多收一份小拷贝。
> 对带宽敏感的场景可关闭 `fallback_copy`，此时要求所有订阅者都具备 SHM 能力（由阶段 4 的能力协商保证）。

## 7. fd 传递

### 7.1 为什么需要

- Android（bionic）不暴露 `shm_open`；当前 `AshmemProvider`（`src/shm/android/ashmem_shm.cpp`）用
  `memfd_create` 直调（`syscall(SYS_memfd_create)`，NDK 的 libc 声明需 API 30+，低 API 目标走 syscall）
  创建匿名段，**没有可跨进程寻址的名字**；同时不链接 `libandroid`，保证 vendor 分区可用。
- 因此描述符只能携带段 id，真正的句柄由发布端通过 Unix 域套接字以 `SCM_RIGHTS` 传给订阅端。
- Linux/QNX 的 POSIX shm 有名字，可优先 name attach；fd 通道作为“名字不可见/权限受限”时的备选。
- Windows（Win32 命名映射）按名字 attach，不需要 fd 通道（见 §8.1）。

### 7.2 通道模型

每个进程启动时创建一个 `FdChannel` 服务端：

```cpp
// include/yyshm/fd_channel.h
struct FdChannelOptions {
    std::string address;          // 空 = 自动生成
    int  max_fds       = 4;       // 单次最多传几个 fd
    int  backlog       = 8;
    uint32_t timeout_ms = 1000;
    bool verify_peer   = true;    // SO_PEERCRED 校验 uid
};

class FdChannel {
public:
    static std::unique_ptr<FdChannel> create_server(
        const FdChannelOptions&, std::string* actual_address, std::string* err);
    static int request_fd(const std::string& address,
                          const Descriptor&,
                          uint32_t timeout_ms,
                          std::string* err);
    const std::string& address() const;
    void stop();
};
```

- 地址：
  - Linux / Android：抽象命名空间 `"\0yymw-fd-<uuid>"`，无需清理文件；
  - QNX：`/tmp/yymw-fd-<uuid>.sock`（QNX 抽象 socket 支持需实测）。
- **抽象地址以 `'\0'` 开头**：描述符用 `name_len` 记录真实长度，不能按 C 字符串扫描，
  否则 `name_string()` 会在首字节截断为空。Android ashmem 的 `name` 字段就是发布端的
  fd 通道地址。
- 传输：`AF_UNIX` + `SOCK_SEQPACKET`，一次请求/响应一个数据报。
- 请求体：`{magic, version, op=GET_FD, segment_lo/hi, generation}`。
- 响应体：`{status, fd_count}` + `SCM_RIGHTS` 附带的 fd。
- **fd 所有权**：`FdChannel` 只记录裸 fd，不 `dup`；`sendmsg(SCM_RIGHTS)` 本身会把 fd
  复制到接收进程。发送时临时 `dup` 一份，避免与段回收竞争；fd 的关闭由 `Segment` 负责。
- **后台回收**：Provider 启动 250 ms reaper 线程，即使没有新消息，也会在
  `retire_grace_ms` 到期后注销 fd 通道条目并释放段；长跑视频管线不会累积 fd。
- 服务端按 `(segment_id, generation)` 在自己的段表中查找；找到则 `dup(fd)` 传出。
- 安全：
  - `SO_PEERCRED` 校验 `uid`（Android 上同一应用/同一 uid 才允许）；
  - `verify_peer=false` 仅用于调试；
  - 限制单次 fd 数与请求频率，防止 fd 耗尽。

### 7.3 attach 决策树

```
attach(desc):
  if desc.flags & CrossOs:          -> custom_attacher(desc.address, desc.event_id)
  elif desc.flags & AddressValid:   -> custom_attacher
  elif desc.flags & NameValid
       and platform_supports_name:  -> shm_open(desc.name) + mmap + 校验段头
  elif desc.flags & FdRequired
       or name attach 失败:          -> FdChannel.request_fd(desc) + mmap + 校验段头
  else:                              -> 失败，返回 nullptr
```

校验项：`magic`、`version`、`segment_size >= offset+length`、`generation == desc.generation`、`state != DEAD`。

### 7.4 厂商共享内存注入入口

发布端 / 订阅端把自定义实现交给 `ExternalShmStrategy` 的入口是 `ShmConfig`：

```cpp
cfg.shm.custom_provider = std::make_shared<VendorProvider>();  // 非空即强制 External
cfg.shm.custom_attacher = std::make_shared<VendorAttacher>();  // 必须同时提供
```

- 注入的 Provider 由策略调 `init(ProviderConfig)` 完成初始化并注册进 `yyshm::Registry`，
  `ProviderConfig.device` 来自 `cfg.shm.device`；
- 协议选择优先级：注入的 `custom_provider->protocol()` → `cfg.shm.protocols`
  （含 `custom:<id>` 数字形式）→ 平台默认 → Posix 兜底；
- 对端进程可不注入 Provider：仅 `register_attacher()` + 配置 `"custom:<id>"` 即可接收；
- 生命周期为 `shared_ptr` 与 Registry 共享；策略 shutdown 时调 `provider->shutdown()`。
  详细用法与示例见 [`03-custom-and-build.md`](03-custom-and-build.md) §1.6 / §1.7。

## 8. 平台 provider 补充：Win32 与 QNX 残留回收

### 8.1 Win32 命名映射 provider（Windows）

实现位于 `src/shm/windows/win_shm.cpp`（`Win32Provider` / `Win32Attacher` / `Win32Segment`），协议号
`Protocol::Win32 = 8`（`protocol_name` 返回 `"win32"`），语义对齐 POSIX provider：

- **创建**：`CreateFileMappingA(INVALID_HANDLE_VALUE, ..., PAGE_READWRITE, 高/低 32 位长度,
  "Local\\<prefix>_<pid>_<n>")` + `MapViewOfFile`。页文件支撑的**命名映射对象**，跨进程直接按名字共享。
- **attach**：`OpenFileMappingA` 按名字打开 + 整段映射 + 校验段头（magic/version/generation/越界），
  `retain` 后返回段。**无 fd 传递**（`supports_fd_passing() == false`），描述符只需 `NameValid`。
- **生命周期**：段头、跨进程引用计数、延迟回收复用 yyshm 公共实现；最后一个持有者 `CloseHandle`
  关闭句柄，内核在所有句柄关闭且视图解除映射后销毁对象——**等价 `shm_unlink`**；创建者关闭句柄后
  名字对新 attach 不可见，与 POSIX unlink 行为一致。
- **崩溃安全**：进程崩溃时内核自动关闭其句柄，段随最后一个句柄消失，**不需要 orphan reaper**。
- **限制**：`Local\` 前缀仅当前会话可见；服务进程（session 0）与用户进程互通需要 `Global\` 前缀 +
  `SeCreateGlobalPrivilege`，属部署选项，不在默认路径。
- **编译开关**：`YYMW_SHM_WIN32`（Windows 下强制 ON）→ `YYMW_HAS_WIN32_SHM`；Windows 下
  `YYMW_SHM_POSIX` / `YYMW_SHM_FD_CHANNEL` / `YYMW_SHM_NATIVE` 强制 OFF（见 `cmake/yymwOptions.cmake`
  与 `src/CMakeLists.txt` 的平台化源文件选择）。Windows 实测见 [`06-windows-test-report.md`](06-windows-test-report.md)。

### 8.2 QNX 崩溃残留与孤儿段回收

QNX 端 `QnxPosix` 协议（`Protocol::QnxPosix`）的段对应 `/dev/shmem/<name>` 下的一个文件，存在
Linux POSIX 同款的“崩溃残留文件名”问题，并多一个 pid 复用撞名场景。

**残留文件名机制**

- 文件名只在 `shm_unlink()` 时被移除；当前代码中唯一的 unlink 点是
  `src/shm/qnx/qnx_shm.cpp` 的 `QnxPosixSegment::release()`——最后一个持有者
  （`yyshm::release` 返回 `left == 0`）析构时才 `shm_unlink`。
- 崩溃路径（SIGKILL、段错误发生在析构之前）：析构不执行 → `release()` 不执行；
  `refcount` 是跨进程原子计数，无内核级清理 → 没有任何进程会调用 `shm_unlink` →
  名字永久残留在 `/dev/shmem`，占用空间。即使订阅端持有引用、发布端崩溃，
  `refcount` 也会卡在大于 0，同样无人 unlink。
- **pid 复用撞名**：`QnxPosixProvider::make_name()` 生成 `/<prefix>_<pid>_<n>`（pid + 进程内计数）。
  进程重启后 pid 复用时，`allocate()` 中的 `shm_open(O_CREAT | O_EXCL)` 可能撞上残留文件名返回
  `EEXIST`，新段创建失败。
- `QnxTypedMem` 不受影响：typed object 是 BSP 管理的持久资源，按设计不 `shm_unlink`，无文件名残留。

**修复方案（orphan reaper，方案已定稿，代码尚未落地）**

当前 `QnxPosixProvider::collect()` 的 reaper 线程只处理本进程 `retired_` 延迟回收列表，
`src/` 中尚无 `/dev/shmem` 目录扫描与 `kill(owner_pid, 0)` 存活检测。定稿方案：

1. reaper 线程以 1~2 s 周期扫描 `/dev/shmem`，只处理 `<prefix>_` 前缀条目。注意
   `readdir` 返回的 `dirent.d_name` 不带前导 `/`，而 `make_name()` 返回的名字带 `/`，
   匹配前缀时要先去掉前导 `/`，拼路径给 `shm_open` 时再补上。
2. 对候选名 `shm_open(name, O_RDWR, 0600)` + `fstat` + `mmap` 首屏，校验段头
   `magic` / `version` / `protocol == Protocol::QnxPosix` / `state != DEAD`，
   且段头 `owner_pid` 与名字中嵌入的 pid 一致，避免误删其他进程/协议的段。
3. 存活检测：`kill(owner_pid, 0)` **仅 `ESRCH` 视为 owner 已死**；`EPERM`（进程存在但属主不同）
   按存活处理，不得删除；`EACCES`（段权限 0600、非属主无法 `shm_open`）视为无法确认、跳过——
   orphan reaper 实际只能清理同 uid 的孤儿段；`owner_pid` 等于本进程 pid 时跳过。
4. 稳定性判断：记录上一轮扫描的 `refcount`，连续 N 轮（约 1 s）不变才回收，防止误删被存活订阅端
   活跃使用的段；这层判断同时兜住 **pid 复用盲区**——即使 `owner_pid` 被新进程复用（`kill` 成功），
   只要 refcount 长期不变，说明新进程不是原始 owner、也没人在活跃使用，仍应回收。
5. 回收动作：无条件 store `state = DEAD`（`refcount.h` 的 `mark_dead()` 是 store 而非 CAS，
   多进程并发 reaper 时第二次 `shm_unlink` 返回 `ENOENT` 属正常忽略；要严格防竞争可补
   `compare_exchange_strong(ACTIVE, DEAD)` 版本），然后 `shm_unlink(name)`、`munmap` + `close`。
6. `allocate()` 中 `shm_open(O_CREAT | O_EXCL)` 返回 `EEXIST` 时，先触发一次孤儿扫描再重试创建，
   解决 pid 复用撞残留名导致的新建失败。

安全要点：`shm_unlink` 只移除名字，已建立的 `mmap` 映射与 fd 仍有效，存活订阅端不受影响；
只处理前缀/协议/owner 匹配且 owner 确认死亡的段，**绝不触碰** BSP 管理的 typed memory 路径
（`/dev/mem/...`）。Linux 的 `PosixProvider`（`src/shm/linux/posix_shm.cpp`）存在同类缺口
（§10 要求扫描 `/dev/shm`），落地时同步对齐。

另：段头 `state` 的 `DRAINING` 已定义（`refcount.h` 提供 `mark_draining()`）但当前无调用点，
`release()` 与 attach 校验只区分 ACTIVE/DEAD；若后续引入 DRAINING，需同时修改 release
（owner 析构时标记）与 Attacher（拒绝 Draining 段的新 attach），与 orphan reaper 是相互独立的问题。

## 9. Cache 一致性与内存序

- 同一 OS 内的多进程共享内存默认一致性由硬件保证；`std::atomic` 使用 `memory_order_acquire/release`。
- 跨 OS（同一 SoC 的 Android+Linux）若互连非一致性：
  - `yyshm::CacheOps::flush(addr,len)` 在发布端写完后调用；
  - `CacheOps::invalidate(addr,len)` 在订阅端读取前调用；
  - 由 `Custom Provider` 返回具体实现，默认 `NoopCacheOps`。
- 释放语义：`refcount.fetch_sub(1, acq_rel) == 1` 才执行回收，保证之前的所有读写对回收者可见。

## 10. 故障恢复清单

| 故障 | 检测 | 处理 |
| --- | --- | --- |
| 发布端崩溃，段未 unlink | reaper 周期扫描 `/dev/shm`，`kill(owner_pid,0)==ESRCH`（方案见 §8.2，代码尚未落地；Win32 无此问题，见 §8.1） | 标记 DEAD，`shm_unlink` |
| 接收端崩溃，refcount 未减 | 段头 `refcount` 长时间不降 + 持有者 pid 检测（可选记录 pid 位图） | 保守：等 owner 退出后整段回收 |
| attach 超时 | `FdChannel` 超时 | 回退 `RequestCopy` 或丢弃并计数 |
| 段被复用导致 ABA | `generation` 不匹配 | attach 失败，回退拷贝 |
| fd 泄漏 | 测试脚本统计 `/proc/<pid>/fd` | 单测门禁 |
| Android SELinux 拒绝 | `SCM_RIGHTS` 返回 EACCES | 记录策略，改用同 uid 通道或 Binder |

## 11. 与 yytools 已有实现的关系

`yytools/libyytools/share_memory.cpp` 的 `PosixShareMemory` 已经覆盖：

- `shm_open` 创建/打开（`O_CREAT|O_EXCL` 失败后回退打开）；
- `ftruncate` + `mmap`；
- `shm_unlink` + `munmap` + `close`；
- 通过 `CrashExit` 注册信号回调，异常退出时释放。

`yyshm::PosixProvider` 吸收其语义，但做了三点增强：

1. 段头取代“裸缓冲区”，加入 magic/version/refcount/generation；
2. 不再“析构即 unlink”，改为引用计数归零后回收，支持多读者；
3. 崩溃清理从“信号回调”扩展为“信号回调 + orphan reaper”双保险（`SIGKILL` 无法被捕获）。

**不修改 yytools 目录**，新实现独立放在 `src/shm/linux/posix_shm.cpp`。
