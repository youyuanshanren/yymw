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
    magic/version/header_size
    slot_size / slot_count
    SlotMeta slots[kMaxPoolSlots = 64]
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

流程：

1. 生产端首次 `allocate` 时 lazy 创建池段（`inner->allocate(pool_size)`），初始化 `PoolHeader`。
2. `allocate`：扫描 `refcount == 0` 的 slot，CAS `0→1`；`generation++`；写 `length`；
   描述符带 `chunk_index / offset / length / chunk_generation`。
3. `deallocate`：把 slot 放入 retired 列表，`pool_retire_grace_ms`（默认 200 ms）后
   释放 producer 引用；50 ms reaper 周期执行。
4. 消费端首次收到该池描述符时，通过 fd/name 映射整段并缓存
   （key = `segment_lo/hi/generation`）。
5. 后续帧：校验 `slot.generation == desc.chunk_generation`、
   `slot.length == desc.length`，CAS `refcount+1`，返回 `SlotSegment`。
6. `SlotSegment` 析构 `release`；refcount 归零时 `length/state` 清零，slot 可复用。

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

- Android 的 `ASharedMemory_create` / `shm_open` 底层是 ashmem，名字只用于调试，**不能跨进程按名打开**。
- 因此描述符只能携带段 id，真正的句柄由发布端通过 Unix 域套接字以 `SCM_RIGHTS` 传给订阅端。
- Linux/QNX 的 POSIX shm 有名字，可优先 name attach；fd 通道作为“名字不可见/权限受限”时的备选。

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

## 8. Cache 一致性与内存序

- 同一 OS 内的多进程共享内存默认一致性由硬件保证；`std::atomic` 使用 `memory_order_acquire/release`。
- 跨 OS（同一 SoC 的 Android+Linux）若互连非一致性：
  - `yyshm::CacheOps::flush(addr,len)` 在发布端写完后调用；
  - `CacheOps::invalidate(addr,len)` 在订阅端读取前调用；
  - 由 `Custom Provider` 返回具体实现，默认 `NoopCacheOps`。
- 释放语义：`refcount.fetch_sub(1, acq_rel) == 1` 才执行回收，保证之前的所有读写对回收者可见。

## 9. 故障恢复清单

| 故障 | 检测 | 处理 |
| --- | --- | --- |
| 发布端崩溃，段未 unlink | reaper 周期扫描 `/dev/shm`，`kill(owner_pid,0)==ESRCH` | 标记 DEAD，`shm_unlink` |
| 接收端崩溃，refcount 未减 | 段头 `refcount` 长时间不降 + 持有者 pid 检测（可选记录 pid 位图） | 保守：等 owner 退出后整段回收 |
| attach 超时 | `FdChannel` 超时 | 回退 `RequestCopy` 或丢弃并计数 |
| 段被复用导致 ABA | `generation` 不匹配 | attach 失败，回退拷贝 |
| fd 泄漏 | 测试脚本统计 `/proc/<pid>/fd` | 单测门禁 |
| Android SELinux 拒绝 | `SCM_RIGHTS` 返回 EACCES | 记录策略，改用同 uid 通道或 Binder |

## 10. 与 yytools 已有实现的关系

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
