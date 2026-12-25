# 全局注册表损坏自愈 —— 剩余待办与未采纳项（fix_plan）

> 初版：2026-12-25（五份分析文档统稿）
> 2026-12-25 更新：**库侧共识（原五重校验/flock/原地修复/退避重试/运行期自检/配置化/可观测/日志级别/测试矩阵）已全部修改并通过 PC、Android 真机、QNX 编译验证**，按要求从本文件删除；缺陷根因与最终实现已记录到 [DESIGN.md](DESIGN.md) §9.6。
> 本计划只针对 **yymw 库本身**，不引入任何外部项目：验证统一用本仓库的 demo 与 `catch_test` 用例完成。已修改内容不再保留在本文件。

---

## 1. 剩余事项总览

| # | 事项 | 归属 | 状态 |
|---|---|---|---|
| 1 | D7 过渡方案：仅当来不及重编时，在 `on post-fs-data` 加 `rm -f`（**不 `chmod 0777`**），新包发布后移除 | 设备/业务 rc | 待决策 |
| 2 | D8/R5 `static_peers` 固定拓扑兜底（库侧配置或业务显式 endpoint） | yymw | **待业务拍板，未做** |
| 3 | P4：inode（`st_dev/st_ino`）比对与外部 `rm` 换段后的自动重映射；`healthy()` 看门狗 close/reopen | yymw | 下期 |
| 4 | P5：段名版本化 `yymw_registry.vN`、头部 CRC32、UDS 抽象命名空间发现 broker | yymw | 按需单独立项 |

**已完成并从本文件移除的内容**（实现细节与验证证据见 [DESIGN.md](DESIGN.md) §9.6）：五重校验 `probeHeader`、`flock(LOCK_EX)` 持锁复检与 QNX 无 flock 退化、同 inode 原地修复（只增不缩、magic 最后 release 发布、msync/fsync）、`magic=0` 创建中等待、blob/定长字符串有界读、`Options.segment_dir` 与路径三级优先级、`registry_m_` 并发收口、`autoconnLoop` 指数退避重试 + 成功后 `syncRegistryTopics()` 补登记、`tick()` 头部原地重写与自身槽重认领 + 主题重放回调、`NodeStats` 六个 registry 字段、`YYMW_LOG` 未设置时默认 Error 的级别修正、两个新测试文件与 CMake 接入、PC ctest 37/37、Android 真机 8+1 用例及既有 e2e/crash 回归、QNX aarch64 库编译通过。

---

## 2. 验证方式（库级：demo + catch_test，不依赖外部项目）

库侧故障注入已通过**本仓库自带的测试二进制**在设备 `27a0dc4f01234567`（Android 16，root shell）上验证，全程**未重启设备**：`test_registry_corruption` 8 用例 79 断言、`test_registry_retry_e2e` 1 用例 19 断言、`test_pubsub_registry_e2e` 3 用例 147 断言、`test_registry_crash` 1 用例 9 断言；测试使用独立段名/目录并自清。

如需在库层面人工复现/演示（不涉及任何业务项目），用现有 demo 即可：

```bash
# 构建 demo（Linux/Android 均在 demo/ 目录）
cmake --build build-android --target registry_demo comm_demo fanout_demo -j4

# A. 注册表登记与遍历：registry_demo 内建两个 Middleware 节点（reg-A/reg-B，
#    段名 yymw_registry_demo），B 启动后 A 的 localNodes() 应看到 B 及主题摘要
adb push build-android/output/bin/registry_demo /data/local/tmp/
adb shell 'cd /data/local/tmp && ./registry_demo'

# B. 损坏注入 → 自愈：registry_demo 运行中，对它正在使用的段做原地清零
#    （注意：必须 pwrite/dd conv=notrunc 原地写零，禁止 O_TRUNC 缩容，
#     否则后台 tick 访问越界页会 SIGBUS）
adb shell 'dd if=/dev/zero of=/data/local/tmp/yymw_registry_demo bs=1 count=64 conv=notrunc'
#    数秒内 tick 自检：头部原地重写（保留槽位）→ 自身槽重认领 → 主题重放，
#    demo 进程无需重启即可恢复互见

# C. 打开失败 → 退避重试：启动前用同名普通文件占住段路径（errno=ENOTDIR），
#    demo 进入退避重试；随后删除占位文件，demo 不重启自动恢复
adb shell 'cd /data/local/tmp && touch yymw_registry_demo'   # 占位文件
adb shell 'cd /data/local/tmp && ./registry_demo'           # 重试中
adb shell 'rm /data/local/tmp/yymw_registry_demo'           # 恢复路径
#    demo 自动重开注册表、补登记主题、恢复 localNodes 互见

# D. 零配置自动建链：comm_demo / fanout_demo 走注册表 auto_connect，
#    两端各起一个进程即自动直连 127.0.0.1:ctrl_port 并互发数据
adb shell 'cd /data/local/tmp && ./comm_demo server & ./comm_demo client'
```

- demo 与自动化用例的覆盖矩阵、实测断言数与日志证据见 [DESIGN.md](DESIGN.md) §9.6.5；
- `registry_demo` 头注释仍写着"Android 为空实现桩、打印 SKIP"（旧 `shm_open` 时代的注释）；新库 Android 走普通文件 + mmap，该 demo 在 Android 上**实际可运行**，注释陈旧，可顺手更新。

---

## 3. 待拍板与下期设计（未修改项的五方立场）

> 标签：【风】=风险稿，【百】=Baidu，【K】=Kimi，【S】=SenseNova，【M】=MiniMax。

### 3.1 D7 · init 开机清理 / `chmod 0777` 是否保留（待决策，当前未改任何 rc）

| 方 | 立场 |
|---|---|
| 【风】 | 方案 B 作为"不改二进制的过渡"：post-fs-data `chmod 0777` + `rm -f`，boot_completed 恢复 `0771/0666`；强调不要预建 0 字节文件 |
| 【百】 | 直接迁进程自有目录；不预建文件；方案 B 未作为推荐 |
| 【K】 | **明确撤回** `chmod 0777` 与 boot_completed 恢复（安全窗口、时序不可控），也不建议 post-fs-data `rm`（inode 替换可能与早启进程分裂）；原地修复后完全不需要 |
| 【S】 | 修复后删除方案 B，无需 `chmod 0777`/`rm` 窗口 |
| 【M】 | 保留 F9 为**库来不及重编时**的过渡，库修复落地后退役；同样禁止预建 0 字节 |

**统稿建议**：新发布版本以库内 R1–R3（打开期原地修复 + 退避重试 + 运行期自检）为准，**不保留 `chmod 0777`**；唯一相对安全的过渡形式是在 `on post-fs-data`（严格早于任何参与注册表的进程启动，此时没有进程 mmap）执行一次 `rm -f <registry>`，只删不建、不 chmod 目录、不做 `boot_completed` 权限恢复，库重编发布后立即移除。它解决不了**运行期**损坏（要等重启），而新库的原地修复 + 运行期自检可以不重启恢复。

**唯一可接受的"删除"场景**：

- 人工 root 止血：先停掉全部参与注册表的进程、确认无存活映射者后再 `rm`（【风险稿】§3 已实测有效）；`rm/unlink` 是 inode 替换，已有进程 mmap 旧 inode 时会造成注册表分裂，因此它不是程序自修复路径；
- 未来布局不兼容升级时的**段名版本化**（如 `yymw_registry.v3`，见 §3.4）：新老版本用不同文件，互不共享 inode。

### 3.2 D8 · 静态端点 / 本地 socket 第二发现通道（待业务拍板，本期未做）

**先区分两个平面（关键事实）**：

- **数据面**：自动匹配后本来就是本地 socket（`127.0.0.1:ctrl_port` TCP 直连，再协商 UDS/SHM 零拷贝）。注册表损坏**不会破坏已建立的数据连接**，它破坏的是"新连接的发现与匹配"。
- **发现/匹配面**：当前 `scope=local` 只有注册表（共享内存段）。要冗余的是这一层，不是再叠加一条数据 socket。

**为什么本期没有默认实现"第二套动态发现 socket"**：

- 注册表承担的不只是"找到对端端口"，还有 pub/sub/RPC **主题集合交换、存活心跳、死节点回收、host_id/角色 caps 匹配**；另起一套 socket 发现通道等于复制整套匹配/同步逻辑，双通道状态不一致时会产生更难排查的"半发现"状态。
- 经典 UDS/TCP 做法要求"有一方先 listen 知名地址"，会重新引入"谁是第一个/谁 bind"问题：固定 listener 只适合两点固定拓扑，通用多节点（router、viewer、meter 多进程）没有天然常驻 listener；若引入 init 托管 broker，则变成新增一个常驻服务及其高可用/权限/SELinux 问题。
- 现有抽象命名空间 UDS（`@yymw-fd-*.sock`）无文件路径、随进程死亡释放、不受 `/data` 目录权限影响，是很好的**数据 fd 通道**，但它是按 uuid 命名的点对点通道，**不是**知名 rendezvous，不能直接充当注册表替代。

| 方 | 立场 |
|---|---|
| 【风】 | 方案 C.1 明确列出 `endpoint=tcp/127.0.0.1:7448` 或 `RegistryConfig.static_peers`，同时注明与"不指定 endpoint IP"约束冲突，**需业务确认** |
| 【百】 | 不纳入核心修复；主张注册表自愈 + 重试 + `NodeStats` 即可 |
| 【K】 | 聚焦注册表自愈；说明数据面已用 `127.0.0.1:ctrl_port` 本地连接，未另提发现通道 |
| 【S】 | 静态端点可选、需业务签字；更干净的 `static_peers` 列为后续项 |
| 【M】 | `static_peers`、固定本地端口兜底均列为 P2 可选增强 |

**待拍板的可选形态（R5）**：

- 做法 A（业务侧，零库改动）：一端固定监听知名端口，另一端显式配 `tcp/127.0.0.1:<port>`；缺点是与"不指定 endpoint IP（零配置）"约束冲突，**需业务签字**，且只覆盖固定一条链路。
- 做法 B（库侧，推荐形态）：在发现配置增加 `static_peers`（如 `["tcp/127.0.0.1:7448"]`），由 core 后端在注册表不可用时仍对静态 peer 做 HELLO/主题匹配/直连；业务 JSON 不写死 IP 到 `video.yymw.endpoint`，语义更干净。
- 前置条件：进程未配置固定监听端口时，库当前会自动监听**临时端口**，静态兜底将无确定目标；做静态冗余必须先固化监听端口。

**若决策要做"UDS 本地发现冗余"（P5 候选，需单独立项评审）**：

- 推荐形态：抽象命名空间知名 socket（如 `@yymw_registry_disc`，避开文件系统权限/孤儿文件问题）+ **init 托管的轻量 broker**（或指定固定 listener 并支持 listener 重启后他节点重连），避免"谁 bind"竞态；
- 职责限定为**在线节点与主题的实时交换**（不持久化，天然规避文件损坏），与文件注册表并行、数据去重、先到先用；
- 安全约束：Linux/Android 抽象 socket 同 uid 进程均可连接（现有 fd_channel 仅做 uid 校验），需复用本机凭据/uid 握手，SELinux 域规则同步评估；
- 该方案是新增通道与协议，**不属于本次 P0 修复**。

### 3.3 P4 · 运行期外部替换的自愈范围（D4 中未做的部分）

本期库内已完成 D4 的 P2 范围：循环上界按 `slot_count_`/映射容量钳制、字符串/blob 有界读、`mapped_` 原子化、`tick()` 头部自检原地重写、自身槽丢失重新 `claimSlot` 并经 `retopics_cb_` 回调 `syncRegistryTopics()` 重放主题、`reclaims` 计数。

**仍未实现（P3/P4，下期）**：

- **inode 比对与换段重映射**（【K】）：`tick()`/看门狗中比对 `fstat(fd)` 与 `stat(path)` 的 `st_dev/st_ino`，识别"外部 `rm` 后新建段"，重新 mmap 并收敛到新 inode（当前实现坚持同 inode 原地修复，不会主动跟随路径上的新 inode）；
- **`healthy()` 看门狗式 reopen**（【S】）：CoreBackend 新增健康判定，持续 N 秒不健康后 close→reopen（reopen 内仍有 flock/五重校验/原地修复/退避重试）。

现场主形态（同 inode 被清零/截断/坏字段、启动期打不开、路径暂时不可用）已被现有 R1/R2/R3 覆盖；"root 在运行期 `rm` 并替换段文件"属罕见运维动作，当前需人工重启相关进程恢复。

### 3.4 P5 · 其他可选增强（不阻塞发布）

- `static_peers` 静态兜底（见 §3.2，待业务拍板）；
- **段名版本化** `yymw_registry.vN`：未来布局/`kRegVersion` 不兼容升级时，新老版本使用不同文件，避免新旧二进制"版本乒乓"与 inode 分裂，旧文件由清理策略回收；本次布局不变、**不 bump 版本**；
- **头部 CRC32**：当前五重校验只覆盖字段自洽性与长度，不覆盖"magic 合法但其余字节发生静默比特翻转"；CRC 可作为可选完整性增强；
- **UDS 抽象命名空间发现 broker**：见 §3.2，单独立项。

---

## 4. 部署风险与回滚（剩余相关项）

| 风险 | 缓解 |
|---|---|
| 配置/环境两端不一致导致"都打开但互不可见" | 启动日志与 `NodeStats.registry_path` 打印最终绝对路径（已实现）；同机进程启动时强制比对 path；同机一致性写入配置注释 |
| SELinux 拦截新目录（如 `/data/vendor` 下自建目录） | `ls -Z` + `avc denied` 检查；必要时补 sepolicy |
| 混合版本部署 | 本次 `kRegVersion`/`SegHeader`/`RegSlot` 布局未变，新旧库可共读同一文件；但只有新库进程具备自愈/重试/重认领，要求同机进程同批升级，发布说明注明 |
| 只增不缩导致文件变大 | 256 槽下单次修复最多约 1.1MB；`slot_count` 硬上限 4096 时理论上限约 17.7MB；偏大尾部不映射、不影响寻址 |
| 新增 ABI 字段 | 库与业务同版本重编（本修复本就要求重编），不承诺跨版本二进制兼容 |

**回滚**：

- 删除环境变量 `YYMW_REGISTRY_DIR`（或显式改回默认目录）即回到默认路径；
- `registry.retry_initial_ms=0` 可关闭后台退避重试，回到"一次性打开、失败即降级"的旧行为（该配置开关已实现）；
- 原地修复目前**没有配置开关**（统稿时 `repair_inplace`/`init_wait_ms` 定为代码常量、未进 JSON），如需紧急停用修复路径只能回滚库版本；
- 库回滚旧版后仍能读新文件（版本/布局未变、文件只增不缩），无需数据迁移，仅丢失自愈、退避重试与 registry 可观测字段；
- 过渡包若使用了 `on post-fs-data` 的 `rm -f`，必须在新包发布时同步移除；任何情况下不得保留 `chmod 0777` 与 `boot_completed` 权限恢复。

---

## 附录 A · 五份输入文档定位

| 文档 | 主要贡献 |
|---|---|
| `REGISTRY_CORRUPTION_RISK_AND_MITIGATION.md` | 现场事故因果链、止血实测、方案 A/B/C 与验收清单（原 §1/§3/§5.1 的事实来源） |
| `REGISTRY_CORRUPTION_FIX_baidu_fix.md` | 探测三态、flock + 持锁复检、原地重建参考实现、段代际 P8、10 个测试矩阵、配置最小面 |
| `REGISTRY_CORRUPTION_FIX_kimi-fix.md` | 最完整的代码行号核对、inode 分裂论证、线程/UAF 收口、inode 自检、有界读、SELinux、U1–U9/R1–R3 测试 |
| `REGISTRY_CORRUPTION_FIX_sensenova_fix.md` | SIGSEGV/0 字节/启动竞态故障注入复现、默认日志级别 None 陷阱、`mapped_` 原子化、`slot_count_` 钳制、`YYMW_LOG` 部署项 |
| `REGISTRY_CORRUPTION_MINIMAX_FIX.md` | R1–R9 缺陷清单、修复阶梯与退避重试参考实现、`segment_dir` 等配置化、F12–F16 增强项与回滚开关 |
