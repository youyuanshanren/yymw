# QNX 共享内存崩溃残留文件名问题：发现与修复方案

## 1. 问题现象

QNX 端 `QnxPosix` 协议（`Protocol::QnxPosix`）使用 POSIX 共享内存，`shm_open` 创建的段对应 `/dev/shmem/<name>` 下的一个文件。程序崩溃（SIGKILL、段错误发生在析构之前等）后，`/dev/shmem` 下残留该段的**文件名**，不会自动消失。

- 残留段占用 `/dev/shmem` 空间；
- 若进程重启后 pid 复用，`make_name()` 生成的名字可能与残留文件撞名，`shm_open(O_CREAT|O_EXCL)` 返回 `EEXIST`，导致新段创建失败。

## 2. 根因

文件名只在 `shm_unlink()` 时被移除，而当前代码中唯一的 unlink 点是
`src/shm/qnx/qnx_shm.cpp` 中 `QnxPosixSegment::release()`（约 164-168 行）：

```cpp
// 最后一个持有者移除 /dev/shmem 下的名字
if ( left == 0 && !name_.empty() )
{
    ::shm_unlink( name_.c_str() );
}
```

即：**仅当段引用计数 `refcount` 归零（最后一个持有者析构）时才 unlink**。

崩溃路径下：

1. 进程崩溃 → 析构函数不执行 → `release()` 不执行；
2. `refcount` 不会自动回退（跨进程原子计数，无内核级清理）；
3. 没有任何进程会调用 `shm_unlink` → 文件名永久残留在 `/dev/shmem`。

即使订阅端持有引用、发布端崩溃，`refcount` 也会卡在大于 0 的值，同样无人 unlink。

## 3. 文档规定 vs 代码现状

设计文档已经规定了标准解法，但代码未实现。

### 3.1 文档规定（`docs/02-shm-design.md`）

§2「状态机与生命周期」与 §9「故障恢复清单」明确采用**创建者 unlink + 最后持有者兜底 + orphan reaper** 三层：

- 创建者析构时若 `refcount==0` 直接 `shm_unlink`；否则标记 `DRAINING`，由最后一个 `release` 的进程执行 `shm_unlink`；
- 崩溃兜底：`kill(owner_pid, 0)` 为 `ESRCH` 且 `refcount` 在一段时间内不变 → 强制 `DEAD` + `shm_unlink`。

### 3.2 代码现状（缺口）

`src/shm/qnx/qnx_shm.cpp` 中 `QnxPosixProvider::collect()`（约 390-409 行）的 250 ms reaper 线程**只处理 `retired_` 列表**（本进程自己 `deallocate` 之后的延迟回收），存在三个缺失：

1. **没有扫描 `/dev/shmem`** 目录下的段名；
2. **没有 owner 存活检测**（`kill(owner_pid, 0)`）；
3. **没有 `refcount` 稳定性判断**（防误删活跃段）。

全工程 `src/` 中搜索不到 `kill(`、`ESRCH`、`readdir`，说明崩溃清理逻辑完全未落地。

> Linux 侧 `src/shm/linux/posix_shm.cpp` 的 `PosixProvider` 存在完全相同的缺口（文档 §9 同样要求扫描 `/dev/shm`），修复模式一致，可同步对齐。

### 3.3 附加缺口：`DRAINING` 状态定义了但从未使用

设计文档 §2 规定的生命周期是 `ACTIVE → DRAINING → DEAD`，其中 DRAINING 表示"refcount==0 但 owner 还在，等待最后持有者兜底 unlink"。段头 `ShmHeader` 有 `state` 原子字段，`refcount.h` 也提供了 `mark_draining()` 内联函数，但：

- 全工程 `src/` 中**没有任何地方调用 `mark_draining()`**；
- `QnxPosixSegment::release()` / `PosixSegment::release()` 只看 refcount，**完全不读也不写 state**；
- `validate_header()` 仅拒绝 `Dead` 状态，`Draining` 段仍可被 attach。

这意味着 DRAINING 状态虽然有定义但从未被实际使用，实际上段只有"活着"和"死了"两态。不过这与本次 orphan reaper 修复是**两个独立问题**——即使不引入 DRAINING，orphan reaper 仍然可以正常工作（`validate_header` 不拒绝 Draining）。若后续要补 DRAINING，需要同时改动 `release()`（owner 析构时标记 Draining）和 Attacher（拒绝 Draining 段的新 attach）。

## 4. 修复方案：在 QnxPosixProvider 实现 orphan reaper

段头已记录 `owner_pid`（`allocate()` 中写入，约 288 行），名字中已嵌入 owner pid（`make_name()`，约 62-69 行），所需数据条件均已具备。只需补上回收逻辑。

### 4.1 在 reaper 线程中加入孤儿段扫描

扫描周期建议 1~2 s（慢于现有 250 ms 的 `retired_` 回收，避免频繁 `opendir` 开销；也可用独立的 `orphan_grace_ms` 配置项控制）。

流程：

1. `opendir("/dev/shmem")`，只处理名字以 `name_prefix + "_"` 开头的条目（注意：`readdir` 返回的 `dirent.d_name` **不带前导 `/`**，而 `make_name()` 返回的名字带 `/`，匹配前缀时要去掉前导 `/`，拼路径给 `shm_open` 时再补上）；
2. 对每个候选名：
   - `shm_open(name, O_RDWR, 0600)`，`fstat` 取大小，`mmap` 首屏；
   - 校验段头：`magic == 0x5A53484D`、`version` 匹配、`protocol == Protocol::QnxPosix`、`state != DEAD`；
   - 校验段头 `owner_pid` 与名字中嵌入的 pid 一致，避免误删其他进程/协议的段；
3. 存活检测：
   - `kill(header->owner_pid, 0)`：**仅 `ESRCH` 视为 owner 已死**；
   - `EPERM` 表示进程存在但属主不同，按存活处理，**不得删除**；
   - `EACCES` 处理 `shm_open` 失败时同理——段权限 0600，若属主不是本进程 uid 则无法打开，**视为无法确认、跳过**；orphan reaper 实际只能清理同 uid 的孤儿段；
   - `owner_pid` 等于本进程 pid 时跳过；
4. 稳定性判断：记录上一轮扫描的 `refcount`，要求**连续 N 轮（约 1 s）不变**才回收，防止误删被存活订阅端活跃使用（refcount 正在变化）的段。这层判断还能兜住 **pid 复用盲区**——即使 owner_pid 被新进程复用（`kill` 成功），只要 refcount 长期不变，说明新进程根本不是原始 owner、也没人在活跃使用该段，仍应尝试回收；
5. 回收动作：**无条件 store `state = DEAD`**（注：`refcount.h` 中现有的 `mark_dead()` 是 store 而非 CAS，多进程同时跑 orphan reaper 时会竞争 unlink；`shm_unlink` 返回 `ENOENT` 已在忽略范围，因此重复 unlink 无害；若要严格避免竞争，可补一个 `compare_exchange_strong(ACTIVE, DEAD)` 版本），然后 `shm_unlink(name)`、`munmap` + `close`；`shm_unlink` 返回 `ENOENT` 忽略。

### 4.2 补充：创建失败时的机会式清理

`allocate()` 中 `shm_open(O_CREAT|O_EXCL)` 若返回 `EEXIST`（pid 复用撞上残留文件），先触发一次孤儿扫描再重试创建，解决重启后残留文件占用名字导致新建失败的问题。

### 4.3 安全要点

- `shm_unlink` 只移除**名字**，已建立的 `mmap` 映射和 fd 仍然有效。因此即使订阅端还活着、正在使用该段，回收名字也不影响其读写；订阅端后续 `release()` 中的 `shm_unlink` 会返回 `ENOENT`，无害。
- 只处理 `magic`/`protocol`/前缀匹配且 `owner_pid` 确认死亡的段，**绝不触碰** BSP 管理的 typed memory 路径（如 `/dev/mem/...`）。
- `EPERM` 必须按存活处理，避免误删其他用户进程的段；`EACCES` 同理——段权限 0600 时非属主进程无法 `shm_open`，reaper 只能清理同 uid 的孤儿段；
- 多进程 orphan reaper 竞争：订阅端和发布端的 reaper 线程都会扫描，多个进程同时标记 DEAD + unlink 无害（`mark_dead` 是 store 而非 CAS，`shm_unlink` 第二次返回 `ENOENT` 正常忽略）；若后续改为 CAS，需注意 `Draining` 状态的段也应允许被 reaper 标记 DEAD。

## 5. 影响范围

| 模块 | 是否受影响 | 说明 |
| --- | --- | --- |
| `QnxPosix`（`src/shm/qnx/qnx_shm.cpp`） | **是，需修复** | 问题本体，按 §4 实现 orphan reaper |
| `QnxTypedMem`（`src/shm/qnx/qnx_shm.cpp`） | 否 | typed object 是 BSP 管理的持久资源，按设计不 `shm_unlink`，无文件名残留问题 |
| Linux `Posix`（`src/shm/linux/posix_shm.cpp`） | 同类缺口 | 文档 §9 同样要求扫描 `/dev/shm`，修复模式一致，建议同步对齐 |
| Android（ashmem/memfd） | 否 | 无全局名字，段随最后一个 fd 关闭自动销毁 |

## 6. 验收标准

- `kill -9` 发布端进程后，`/dev/shmem` 下的段名在 orphan grace 窗口（约 1 s）内被自动清理，订阅端不 hang、不崩溃；
- 发布端崩溃后订阅端仍持有映射时，读取正常，引用释放正常，名字最终被回收；
- 进程重启后（含 pid 复用场景），新段创建不因残留文件 `EEXIST` 失败；
- 误删防护：owner 存活、`EPERM`、非本协议前缀的段均不被回收。
