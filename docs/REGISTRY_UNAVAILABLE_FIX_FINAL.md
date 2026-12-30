# 本地注册表不可用时的修复与无注册表互联最终方案

> 日期：2026-12-30
> 状态：**最终评审整合方案（待批准实施）**。本文只做方案整合与代码事实核验，未修改任何业务代码。
> 来源：整合、审核并取代以下两份文档中的分歧、重复与失实内容；两份原文档保留存档：
> - `docs/MINIMAX_REGISTRY_UNAVAILABLE_FIX_PLAN.md`（下称 **A 文 / MiniMax 方案**）
> - `docs/REGISTRY_STARTUP_FAILURE_FIX.md`（下称 **B 文 / 启动失败方案**）
> 关联：`docs/CONFIG_YYPACK_ENV_FINAL.md`（待批准实施，本文与其环境变量/yypack 规划对齐）、DESIGN §9.2 / §9.5
> 核验基准：2026-12-30 当前仓库代码逐行核对 + A 文选主探针 `/tmp/election_probe.cpp` 源码复核。

---

## 0. 结论摘要（TL;DR）

1. **故障本质不是“共享内存坏了”，而是“同机端点交换通道断了”**。注册表在核心后端中的作用是提供 `listAlive()` 节点快照（`node_id/host_id/caps/ctrl_port/publish_topics/subscribe_topics`），驱动 `autoconnectScan()` 做主题兴趣匹配并向 `127.0.0.1:ctrl_port` 拨号（`core_backend.cpp:514-661`）；拨号成功后 UDS/UDP 数据面端点由既有 HELLO 交换并自动 `ipc->addPeer`（`:1625-1639`）。因此跨权限区修复只需要补一条“本机成员目录”，不需要让目录搬运业务数据或手工操作 `ipc->addPeer`。
2. **Android 跨权限区要同时覆盖两种故障形态**：
   - **形态 A（全员无法创建）**：所有相关权限区都无目录写权限，谁都建不出段文件；
   - **形态 B（注册表分裂）**：部分区能建/能打开段、部分区因目录写权限、目录不可遍历或 SELinux 策略打不开。A 文提出的“registry 可用走 registry、不可用才切 EEB”**在形态 B 下会失效**（可用方只看 registry、不可用方只看 EEB，两边永远互不可见）。
3. **统一分期路线**：
   - **P0（先做，低风险）：错误可观测 + 严格启动契约 + 回滚缺陷修复**
     - 新增唯一策略开关 `registry.startup_policy = "retry" | "strict" | "fallback"`，默认 `"retry"` 保持现状；**不再引入独立的 `required` 布尔开关**。
     - 复用**已存在的** `yymw::ErrorInfo`（`error_code.h:176`），`Middleware` 增加 `ErrorInfo lastError() const`；`IBackendManager` 增加 `virtual ErrorInfo lastError() const`。**必须在 `Middleware` 销毁失败 backend 之前拷出错误**。
     - **必须先修一个两文都漏掉的阻断缺陷**：`CoreBackend::shutdown()` 首行检查 `initialized`（`core_backend.cpp:3065`），而 `initialized` 要到 registry 打开之后才置 true（`:3059`）。registry 失败时调 `shutdown()` 会直接空返回，跳过失序组件的有序回收。本方案改为独立 `started_` 生命周期标志。
     - 修复 `NodeStats.registry_error` 首次失败恒空（已核实 `:3726-3733` 只在 `registry` 对象存在时填充）；补非 Android 平台 `segment_dir`/`YYMW_REGISTRY_DIR` 不生效告警。
   - **P1（核心互联解法）：Loopback Directory（本机引导目录，合并 A 的 EEB 与 B 的模型 A）**
     - Leader **只做成员目录**，维护成员快照（完整 pub/sub 列表 + caps + ctrl_port），不中转业务数据（**不采用 B 的中继模型 B 作为默认**）。
     - **默认引导通道统一为 `127.0.0.1` TCP loopback（`SOCK_STREAM`）**，全平台（Linux/Android/QNX/Windows）代码路径一致、跨 SELinux 域行为确定；抽象 UDS `SOCK_STREAM` 作为需统一配置的备选 `transport`。**不采用“各进程自行先试抽象 UDS、失败再换 TCP”的混用选主**（不同 SELinux 域对 UDS 权限不同会造成一半进程在 UDS 总线、一半在 TCP 总线的“双总线分裂”）。
     - 引导名/端口按 `segment_name` 确定性派生，**禁止 A 文的固定全局名 `@yymw_eeb`**（会把同机多个独立 yymw 系统串到一起），禁止动态顺延不同端口。
     - 在 `startup_policy="fallback"` 下，**目录常驻加入，与 registry 双源并存**：自动建连与 `localNodes()` 取 `registry 存活节点 ∪ 目录存活成员` 按 `node_id` 去重后的快照。由此同时覆盖形态 A、形态 B，并自然消除“registry 恢复后切回”的双脑窗口。
   - **P2（低成本配套）：确定性共享目录（受限开放）+ 运维预案 + 诊断增强**
     - 允许显式配置共享候选目录，但**绝不自动回落到每 UID/每应用私有目录**（避免加剧分裂）。
     - 生产强稳定场景优先推荐固定 `yymw-router` / `connect_endpoint` / `router.peers` 或系统托管服务。
     - **否决 `scope=local` 失败后自动放宽为 `scope=all`**（破坏 `local` 不启动网络 beacon 的安全与路由边界，A 文 P3 不采纳）。
4. **工作量估算（修正原文偏乐观数字）**：P0 实现约 220~320 行（测试另计 200~300 行）；P1 实现约 600~900 行（测试另计 300~400 行）；P2 约 60~100 行。A 文“EEB 仅 ~250 行”只覆盖了玩具原型，未计入完整握手、重选、超时剔除、双源去重与回滚测试。

---

## 1. 两份原文档的审核与冲突裁决

### 1.1 各自值得保留的核心贡献

| 来源 | 贡献 | 核验结论 |
| --- | --- | --- |
| A 文 | 指出已发生真实故障：Android 不同权限区目录权限不同导致无法建表，跨权限区交汇点必须落到**内核级通道**而非文件路径 | 成立。`/data/local/tmp` 默认路径已核实（`shm_global_registry.cpp:123`） |
| A 文 | 区分“创建需要目录写权限、打开已有 0666 段只需文件权限+目录可遍历、原地修复无需目录写权限”，归纳形态 A / 形态 B | 成立，与 `shm_global_registry.cpp:594-596` 注释及 `open` 分支一致 |
| A 文 | 探针 `/tmp/election_probe.cpp` 实测抽象 UDS `EADDRINUSE` 选主、loopback TCP 端口选主、抽象名 ≤107 字节限制、抽象 UDS 无文件残留 | 文件存在且内容已复核：P1/P2/P7/P8 用的是 `SOCK_DGRAM` 抽象 UDS，P4~P6 是 TCP。选主原语结论可信 |
| A 文 | 能力矩阵：数据面抽象 UDS 天然无文件权限问题，跨机 beacon 与 loopback TCP 不依赖注册表 | 基本成立（细节修正见 §2.2） |
| B 文 | 指出 `NodeStats.registry_error` 在首次打开失败后为空（`ensureRegistry` 局部 `reg` 析构，stats 只读成员 `registry`） | **属实且重要**，已核对 `core_backend.cpp:3726-3733` |
| B 文 | 指出 Linux/QNX 等非 Android 平台 `segment_dir` / `YYMW_REGISTRY_DIR` 对注册表路径不生效 | **属实**，`resolveSegmentName` 非 Android 分支直接 `return "/" + leaf`（`shm_global_registry.cpp:130-132`） |
| B 文 | 区分 Leader 目录（模型 A）与 Leader 数据中继（模型 B），主张目录模型 + 复用 TCP 直连；提出握手 magic/version/`segment_name` 校验、防误杀非 yymw 端口占用者、防 `0.0.0.0` 暴露、保持 `scope=local` 语义 | 方向正确，全部吸收（`topics_digest` 与 `leader_epoch` 细节需修正，见 §1.2） |
| B 文 | 强调严格失败后的资源回滚与“失败后重新 initialize 不泄漏线程/fd/端口”测试 | 方向正确，且经本次审核发现现有 `shutdown()` 根本做不到部分初始化回滚（见 §1.3） |

### 1.2 原文错误、遗漏与内部矛盾（审核修正清单）

| # | 出处 | 原文表述 | 代码/逻辑核验结果与本文修正 |
| --- | --- | --- | --- |
| 1 | A §4.1 | 新增 `ErrorCode { Ok=0, ..., RegistryUnavailable, ... }`“追加在末尾不破坏既有值” | `ErrorCode` 是**显式分段数值**（`error_code.h:50-129`），末尾是 `Unknown = 9999`。直接往枚举末尾追加会变成 **10000+**，越出 0~9999 分段约定，且必须同步改 `src/mw/error_code.cpp` 三张表和 `test_error_code.cpp:36` 的全枚举用例。本文改在**发现段 4000 空闲号（4005~4008）**插入、`Unknown` 之前，并更新全部映射表 |
| 2 | A §4.1 vs B §4.2 | A 用 `initialize(config, std::string* err)` 出参；B 前置声明 `struct ErrorInfo;` 并加 `Middleware::lastError()` | `yymw::ErrorInfo { ErrorCode code; std::string detail; }` **已经存在**（`error_code.h:176-199`），B 的前置声明多余，A 的裸字符串出参丢失结构化错误码。统一复用 `ErrorInfo`，只加 `Middleware::lastError()` getter（两个 `initialize` 重载、配置加载失败都能覆盖），不加出参重载 |
| 3 | B §4.2 | `IBackendManager` / `Backend::lastError()` 只有 `ErrorCode` 枚举 | `IBackendManager`（`backend.h:132`）**当前没有 `lastError()`**；`backend.h:533` 的 `lastError()` 属于 `IPublisherBackend`（供 `Publisher::lastError` 查询单次 publish 错误）。给 `IBackendManager` 新加 `virtual ErrorInfo lastError() const` 不会与 `IPublisherBackend::lastError()` 冲突（`CoreBackend` 只继承 `IBackendManager`，`core_backend.h:33`） |
| 4 | 两文共同遗漏 | 失败后 `backend.reset()` 或调 `shutdown()` 即可安全回收 | **两个隐藏坑**：① `Middleware::initialize` 在 `backend->initialize()` 返回 false 后立刻 `pimpl_->backend.reset()`（`middleware.cpp:92-95`），不在 reset 前取错误就会丢掉 `CoreBackend` 内的错误；② `CoreBackend::shutdown()` 首行 `if (!pimpl_->initialized.exchange(false)) return;`（`core_backend.cpp:3065`），而 registry 失败发生在 `:3034`、`initialized` 在 `:3059` 才置 true——**此时 `shutdown()` 直接返回**，跳过 `:3081-3164` 的有序 teardown（只依赖成员析构兜底，且 `netmon`/`leave`/`exec`/传输关闭顺序不受控） |
| 5 | B §4.2 | `Middleware::initialize(config_file)` 失败原因 | `middleware.cpp:113-116` 中局部变量 `std::string err` 在 `loadConfigFile` 失败后被直接丢弃，未进任何成员。统一在 `Middleware::Impl::last_error` 中一并保存（含 `ConfigParseError` / `ConfigFileNotFound`） |
| 6 | A §5.2 / §4.2.5 | 引用 `docs/CONFIG_YYPACK_ENV_REVIEW.md`、`environment.h`、`YY_PACK_JSON` 当作现有/同期确定项；称加 `RegistryConfig` 字段要注意 `Config` 成员上限 | 仓库只有 `docs/CONFIG_YYPACK_ENV_FINAL.md`（状态：**待批准实施**），`environment.h` 和 `YY_PACK_JSON` **当前代码里都不存在**。当前配置解析是 `src/mw/config_loader.cpp:728 applyRegistry()` 手写 `readBool/readString/readU32`。另外新字段加在 `RegistryConfig` 内部，**不占用 `Config` 顶层成员名额** |
| 7 | A §4.4.2 / 门禁 13 | “Windows 等无 shm 平台永久退避重试刷日志”，门禁要求“Windows 构建不刷重试日志” | **事实错误**。Windows 有完整命名映射实现 `YYMW_WIN32_REG`（`shm_global_registry.cpp:54-55`、`:672` `CreateFileMappingA`），非 Windows 全走 `YYMW_POSIX_REG`（`:53`）。Windows 只在真实创建/映射失败时重试，行为与 Linux 一致，不需要“Windows 平台不支持不重试”特判 |
| 8 | A 测试门禁 vs A §2 步骤 6 | 前文说“现有 11 个注册表用例”，门禁写“`test_registry_corruption` 8 用例” | 实测 `TEST_CASE` 数：`test_registry_corruption.cpp` 为 **8**，`test_registry_retry_e2e.cpp` 为 **2**（其中 1 个在非 Android 是 stub），另有 `test_registry_crash.cpp` **1**、`test_pubsub_registry_e2e.cpp` **3**。回归清单在本文统一写准 |
| 9 | A §4.2.6 | EEB 用固定抽象名 `@yymw_eeb`，`SOCK_DGRAM` bind 后“client connect 总线”；成员表只列 `ctrl_port/udp_port/ipc_endpoint/caps`，并提议直接调 `ipc->addPeer` | ① 固定名不含 `segment_name`/`system_id`，同机多套独立系统互相串线；② `LocalNodeInfo`（`global_registry.h:30-44`）本身就没有 `udp_port` 字段；③ 直连后 UDS 对端登记由 HELLO 回调 `:1630-1633` 自动完成，目录**不需要也不应该**直接调 `ipc->addPeer`；④ 目录成员表**必须带完整 `publish_topics`/`subscribe_topics`**，否则无法驱动兴趣匹配 |
| 10 | B §5.1 模型 A | 目录注册信息用 `topics_digest`（主题摘要） | 摘要做不了通配符/模式匹配。`autoconnectScan` 用 `TopicMatcher` 对具体 topic/pattern 做 `match`（`:564-596`），RPC 服务名还要精确比对（`:598-627`）。目录成员条目直接使用现有 `yymw::LocalNodeInfo` 的完整 `publish_topics`/`subscribe_topics`（与注册表 blob 内容一致），**不能用 digest 替代** |
| 11 | B §5.3 | 用自增 `leader_epoch` 防脑裂 | Leader 进程重启后内存计数器归零，旧 epoch 可能不小于新 epoch。改为每次当选生成随机 **`generation_id`（128-bit UUID 字符串）**，每次任期唯一，无需持久化 |
| 12 | A §4.2.4 / B 默认未明 | A 推荐“抽象 UDS 优先、失败自动降级 loopback TCP”；B 也写“抽象 UDS 优先，TCP 兜底” | **跨域混用风险**：不同 SELinux 域对 `unix_stream_socket` 权限可能不同——域甲能 bind UDS、域乙只能走 TCP，于是“各自降级”产生**两个互不相通的目录总线**。本文默认**统一固定 `transport="tcp"`（127.0.0.1 loopback）**，保证跨平台跨域确定性；抽象 UDS 仅在所有参与进程显式统一配置 `transport="abstract_uds"` 时启用，握手携带 transport 字段以发现配置漂移 |
| 13 | A M4 / A §4.2.6 vs B §5.7 | A：“registry 可用优先 registry，EEB 仅兜底”；B：“应急保持到重启”或“对账平滑迁移” | A 规则在形态 B（部分进程能开 registry、部分不能）下**直接断路**。本文改为：`startup_policy="fallback"` 下目录**常驻并存、快照取并集去重**（详见 §5.6），无需切换、无双脑窗口，也不用在恢复时迁移连接 |
| 14 | B §6.1 | 确定性备用目录候选列表列出 `/run/user/<uid>/yymw`、`/tmp/yymw-<uid>`，随后又写“跨 UID 共享场景不能使用它们” | 自相矛盾。`<uid>` 目录天然按 UID 分裂，跨权限区故障下使用只会让分裂更多。本文**不把这些列入自动候选**，只允许显式配置的共享候选目录 |
| 15 | A P3 / B §6.3 | A 建议 `scope=local` 失败兜底放宽到 `scope=all`（标需评审） | `scope=local` 明确“不启动网络 beacon、跨设备一律走 router 链”（`config.h` `DiscoveryConfig::scope` 注释）。静默放宽会把本机发现流量外发到网卡组播并改变路由路径。**本文明确不实现自动放宽** |

### 1.3 严格失败回滚的代码级证据（本次审核新发现）

调用链现状：

```
CoreBackend::initialize()                       core_backend.cpp:2781
  ├─ 启动 exec / IPC(:2856) / TCP(:2875) / UDP / discovery / netmon(:3020)
  ├─ I.ensureRegistry()                         :3034  ← strict 模式在此失败
  │     └─ 失败时 reg 是局部 unique_ptr，:893 直接析构 return false
  ├─ 启动 autoconn_th_                          :3039-3045（registry 步骤之后，故此刻尚未启动）
  └─ I.initialized.store(true)                  :3059  ← 失败路径到不了这里

CoreBackend::shutdown()                         :3063
  └─ if ( !pimpl_->initialized.exchange( false ) ) return;   :3065 ← 直接 return！
```

后果：

- 若在 `strict` 失败分支直接 `return false` 或调 `shutdown()`，`shutdown()` 因 `initialized == false` **完全空转**。
- `Middleware` 随后 `backend.reset()` → `~CoreBackend()` 再调 `shutdown()` 仍空转 → 进入 `Impl` 成员逆序析构。虽然 `~Impl()`（`:134-141`）会兜住 `leave_th_` 不触发 `std::terminate`，但这套“成员析构顺序”**绕过了** `:3081-3164` 专门设计的关闭顺序（先停链路监控/beacon → 停 autoconn → 注销注册表 → 停 TCP/UDP/IPC reader → 停 exec 回调池），运行中回调可能访问半拆除状态，且资源释放依赖各子对象析构是否彻底。
- 同时核实：`CoreBackend::initialize()` 当前除“已初始化”外**没有任何 `return false` 路径**（TCP listen 失败 `:2915` 也只打 Warning 继续跑）。`strict` 是第一条运行期中途 `return false` 路径，必须配套真正幂等、支持部分初始化的 teardown。

**修正方案（纳入 P0 必做）**：

1. `Impl` 新增 `std::atomic<bool> started_{false};` 与 `std::atomic<bool> teardown_done_{false};`。
2. `CoreBackend::initialize()` 确认未初始化后、启动任何资源**之前**置 `started_ = true`、`teardown_done_ = false`。
3. `CoreBackend::shutdown()` 首行改为：
   ```cpp
   if ( !pimpl_->started_.load() || pimpl_->teardown_done_.exchange( true ) )
   {
       return;
   }
   pimpl_->initialized.store( false );
   ```
   后续走原有 `:3081-3164` 的完整有序 teardown（未创建的组件均为空 `unique_ptr` 或不可 join 的 thread，现有代码全部判空/判 joinable，安全）。
4. `strict` 模式 `ensureRegistry()` 失败时：填好 `last_error_` → 调用 `shutdown()`（走完整有序 teardown）→ `return false`。这样 `Middleware` 随后 `backend.reset()` 触发二次 `shutdown()` 也会因 `teardown_done_` 幂等返回，**彻底避免双重释放或空转**。
5. 注意 `CoreBackend::initialize()` 开头 `if (pimpl_->initialized.load()) return true;` 保留；失败回滚后 `initialized == false`、`teardown_done_ == true`、`started_ == false`（teardown 末尾复位 `started_`），因此**同一实例可以再次调用 `initialize()` 重试**（满足 B §4.4 验收）。再次初始化前确保 `leave_stop_` 等标志按各启动函数既有逻辑复位（`leave_th_` 若曾启动，`shutdown()` 已 join 并清空句柄）。

---

## 2. 背景、故障机理与能力边界（核验版）

### 2.1 注册表路径与权限模型

`resolveSegmentName`（`shm_global_registry.cpp:101-134`）优先级：

1. `segment_name` 以 `/` 开头 → 直接作为绝对路径（Android 历史兼容）；
2. Android（`__ANDROID__`）→ `registry.segment_dir` > `YYMW_REGISTRY_DIR` > `/data/local/tmp`，拼 `<dir>/<leaf>`；
3. 非 Android POSIX（Linux/QNX）→ `shm_open("/<leaf>")`（通常对应 `/dev/shm/<leaf>`），**忽略 `segment_dir` 与 `YYMW_REGISTRY_DIR`**；
4. Windows → `CreateFileMappingA` 命名映射，不存在普通目录权限问题（`shm_global_registry.cpp:672` 起）。

| 动作 | 需要的权限 | 代码依据 |
| --- | --- | --- |
| 首次 `open(O_CREAT\|O_EXCL)` 创建段文件 | **目录写权限 + 目录可遍历 + SELinux 允许** | `shm_global_registry.cpp` `open` 创建分支 |
| 打开已存在的 0666 段文件 | **文件读写权限 + 目录可遍历（不需要目录写权限）** | `:594-596` 原地修复设计注释 |
| `repairSegmentInPlace` 同 inode 原地修复 | **仅文件自身写权限**（不 unlink、不换 inode） | `:594-598` |

由此区分两种故障形态：

- **形态 A（全员创建失败）**：所有参与进程都无目录写权限 → 没有任何段文件或所有人都打不开 → 全员注册表 `active=false`。
- **形态 B（注册表分裂）**：A 区进程能建/能开段（registry `active=true`），B 区进程不能打开（如目录无搜索权限、SELinux 拒绝、或各进程被误配了不同的 `segment_dir`/`segment_name`）→ **有的日志成功、有的失败**。若各自再回退到私有目录，分裂会进一步固化。

### 2.2 注册表不可用时的真实能力矩阵

| 通道 / 能力 | 依赖注册表？ | 跨权限区说明 | 代码依据 |
| --- | --- | --- | --- |
| 跨机 UDP beacon（`scope=all` 默认） | 否 | 不受目录权限影响；受组播路由/SELinux 网络策略影响 | `DiscoveryManager` 独立启动 |
| 静态端点（`connect_endpoint` / `router.peers`） | 否 | 可用；只要 loopback 或网络 TCP 可达 | `core_backend.cpp:3000-3015` 等 |
| TCP 控制面 + 同机自动拨号（对已知 `ctrl_port`） | 拨号本身否，发现是 | `tcp->connect("127.0.0.1", n.ctrl_port)` | `core_backend.cpp:658` |
| 数据面 UDS（`net.ipc_mode="uds"` 默认） | 否 | **Linux/Android 默认绑定抽象命名空间** `@yymw_ipc_<pid>_<seq>`（`SOCK_DGRAM`），无文件权限问题；UDS bind 失败会告警并回退 TCP | `config.h:220`；`core_backend.cpp:2856-2873`；`pal_socket.cpp:674,698-705` |
| 数据面 UDS 对端登记（跨权限区） | 否 | 建连后 HELLO 收到 `ipc_endpoint` 且同 `host_id` 时自动 `ipc->addPeer` | `core_backend.cpp:1630-1633` |
| **零配置同机自动发现与拨号** | **是** | `autoconnectScan` 只读 `registry->listAlive()` | `core_backend.cpp:521-525,981` |
| **`discovery.scope="local"` 的同机发现** | **是** | 明确不启动网络 beacon，注册表是同机发现唯一入口（同机 router 发现也走这里） | `core_backend.cpp:886-891,3503` 附近；`config.h` scope 注释 |

`host_id` 一致性前提：`autoconnectScan` 第 547 行要求 `n.host_id == ctx.host_id` 才视为同机。`resolveHostId` 默认取系统 `boot_id`（`common.cpp:25-38`），同机不同 UID 默认一致；**但若部署方给不同权限区进程设置了不同的 `YYMW_HOST_ID` 或 `discovery.host_id`，即使交换到端点也不会自动直连**。P0 诊断和部署文档必须提示这一点。

---

## 3. 目标与非目标

### 3.1 目标

1. 默认行为零变化：`startup_policy` 默认 `"retry"`，现有 Linux/Android/QNX/Windows 部署不强制失败、不新增常驻目录进程/线程连接。
2. 严格模式：`startup_policy="strict"` 且 `registry.enabled=true` 时，首次同步打开注册表失败立即令 `initialize()` 返回 `false`，完整有序回收资源，`Middleware::lastError()` 返回含 `ErrorCode`、路径、errno、影响范围与修复建议的 `ErrorInfo`。
3. 错误可观测：无论是否 strict，首次 registry 失败的路径与原因都写入 `NodeStats.registry_path` / `registry_error`，不再随局部 `reg` 析构丢失；非 Android 误配目录时给出一次性 Warning。
4. 本机退化互联：`startup_policy="fallback"` 提供不依赖共享文件系统的 **Loopback Directory**，在 `scope="local"` 下也能恢复同机零配置建连与同机 router 发现，且**同时覆盖形态 A 与形态 B**。
5. 安全与边界：目录只绑定 loopback 或抽象 UDS，不监听 `0.0.0.0`，不静默放宽 `scope=local`；不 `chmod`/`chown`、不 unlink 他人 socket、不 kill 占用端口的进程；目录退化完全可观测。

### 3.2 非目标

1. 不把本机目录扩展为跨设备零配置发现；跨设备继续依赖 beacon、`router.peers` 或静态端点。
2. 不绕过 Android UID、SELinux、Windows DACL 或文件系统权限。
3. 不让目录 Leader 默认承担业务数据中继（relay/broker）。
4. 不自动切换进程的运行期路径到私有目录造成新的分裂。
5. 不解决“同 UID 内部恶意进程伪造元数据”级别的攻击（沿用项目既有安全边界，见 §5.8）。

---

## 4. P0：启动策略、结构化错误与严格模式（必做）

### 4.1 配置设计（单一开关，去除 `required` 冗余）

在 `RegistryConfig`（`libyymw/include/yymw/config.h:254-281`）追加字段（均在 `RegistryConfig` 内，不影响 `Config` 顶层成员数）：

```cpp
struct YYMW_API RegistryFallbackConfig
{
    /// 引导目录传输："tcp"（默认，127.0.0.1 loopback，跨平台跨域确定一致）
    /// 或 "abstract_uds"（仅 Linux/Android，需同组所有进程显式配成一致）
    std::string transport = "tcp";

    /// 显式指定引导端口；0 = 按 segment_name 确定性哈希到
    /// [bootstrap_port_base, bootstrap_port_base + bootstrap_port_range)
    std::uint16_t bootstrap_port       = 0;
    std::uint32_t bootstrap_port_base  = 17450;
    std::uint32_t bootstrap_port_range = 1000;

    /// 可选共享口令（默认空 = 不校验）；跨不可信 UID 环境建议配置
    std::string token;
};

// RegistryConfig 内追加：
std::string startup_policy = "retry";  // "retry" | "strict" | "fallback"
RegistryFallbackConfig fallback;
```

**三态语义**：

| `startup_policy` | `registry.enabled=true` 时行为 | 适用场景 |
| --- | --- | --- |
| `"retry"`（默认） | 首次同步 `ensureRegistry()`，失败仅记 Error 日志并保存 stats 错误，后台按 `retry_initial_ms`→`retry_max_ms` 指数退避重试（`retry_initial_ms=0` 则不重试，保持现有契约），`initialize()` 返回 **true** | 现有全部部署，行为零变化 |
| `"strict"` | 首次同步打开失败：记录 `last_error_` → 执行完整有序回滚 → `initialize()` 返回 **false**，不启动后台重试和目录 | 要求“同机自动发现必须可用，否则宁可不起”的业务 |
| `"fallback"` | **同时**加入/建立 Loopback Directory（常驻）并尝试 registry；扫描与 `localNodes()` 取两者并集；registry 失败仍后台退避重试；目录自身启动失败不阻断 `initialize()`（仍退化为 beacon/静态端点），但打 Error 日志并写 `NodeStats` | Android 跨权限区、目录权限不可控的生产部署 |

补充规则：

- **`registry.enabled=false` 优先级最高**：用户显式禁用注册表时，不执行 strict 失败、也不启动 fallback 目录（保持“显式关闭”语义；`scope=local` 且 `enabled=false` 沿用现有 Warning 日志）。
- **不新增 `required: bool`**：它与 `strict` 完全等价，双开关只会引入“同时为真/假时谁赢”的配置歧义。如已有外部草案写过 `required=true`，解析层可不必兼容（目前代码中并不存在该字段）。
- 配置解析当前落在 `src/mw/config_loader.cpp` 的 `applyRegistry()`（`:728-744`）：新增 `readString(*obj, "startup_policy", ...)`，校验非法值处理策略与现有枚举字符串一致（非法值保留默认 `"retry"` 或打 Warning，参照同文件其它字符串枚举做法），并解析 `fallback` 子对象。
- 若未来实施 `CONFIG_YYPACK_ENV_FINAL.md` 的 yypack 迁移：在库内部 codec（`config_codec.h` 或 `config_loader.cpp` 内，公开 `config.h` 不暴露 yypack/nlohmann 头）补 `YY_PACK_JSON` 声明即可。`YYMW_REGISTRY_DIR` 已有读取点，无需新增环境变量；若 `environment.h` 同期落地，按其规则保留深层 `getenv` fallback。

### 4.2 `ErrorCode` 扩展（放在 4000 发现段）

在 `libyymw/include/yymw/error_code.h` 的 `Unknown = 9999` **之前**、发现段追加：

```cpp
    // ---- 发现 4000（原有 4001~4004 之后）----
    RegistryUnavailable        = 4005,  ///< 注册表打开失败（strict 下初始化致命）
    RegistryPermissionDenied   = 4006,  ///< 注册表路径权限不足（EACCES/EPERM）
    RegistryNoSpace            = 4007,  ///< 注册表空间/槽位不足（ENOSPC/槽满）
    BootstrapEndpointConflict  = 4008,  ///< fallback 引导端口被非本协议进程占用
```

同步修改（缺一不可，否则 `test_error_code` 全枚举用例会挂）：

1. `libyymw/src/mw/error_code.cpp`：`errorName`、`errorMessage`、`isKnownError`（按现有表实现同步登记）；
2. `catch_test/test_error_code.cpp:36` 起的枚举列表加入新值并断言唯一性。

errno → `ErrorCode` 映射规则：

- `EACCES` / `EPERM` → `ErrorCode::RegistryPermissionDenied`
- `ENOENT` / `ENOTDIR` → `ErrorCode::RegistryUnavailable`（detail 中明确“父目录不存在或路径中间不是目录”，errno 原文保留）
- `ENOSPC` → `ErrorCode::RegistryNoSpace`（`ShmSegmentFull=5006` 也可用于共享内存槽满 detail，统一用 `RegistryNoSpace` 便于上层识别）
- 其它 → `ErrorCode::RegistryUnavailable`

### 4.3 错误传递通路（复用 `ErrorInfo`，处理 `reset()` 断点）

公开 API 改动：

```cpp
// libyymw/include/yymw/backend.h  —— IBackendManager 内追加（虚函数末尾追加，不调整既有声明顺序）
#include "yymw/error_code.h"  // 若尚未包含

/// @brief 最近一次初始化/生命周期失败的结构化错误（Ok 表示无致命错误）
virtual ErrorInfo lastError() const { return ErrorInfo {}; }

// libyymw/include/yymw/middleware.h —— public 追加
/// @brief 最近一次 initialize / shutdown 相关错误详情
/// 语义约定：initialize 返回 false 时返回非 Ok；initialize 返回 true（含降级运行）时返回 Ok，
/// 非致命降级原因通过 NodeStats.registry_error / fallback_reason 与日志查看。
[[nodiscard]] ErrorInfo lastError() const;
```

内部接线：

1. `CoreBackend::Impl` 新增 `ErrorInfo last_error_`、`std::string registry_last_path_`、`std::string registry_last_error_`（`last_error_` 在锁保护或初始化单线程阶段写入，`lastError()` 读取加锁或拷贝快照）。
2. `ensureRegistry()` 失败分支（`core_backend.cpp:877-893`）：
   - 局部 `reg` 析构前保存 `reg->path()` → `registry_last_path_`，`reg->lastError()` → `registry_last_error_`；
   - 组装详细 `detail`（见 §4.4 模板），非 strict 模式写 `last_error_detail` 供 stats 使用但保持 `last_error_` 为 `Ok`（或在 `last_error_` 只记录致命错误、stats 单独读 `registry_last_error_`——**推荐后者**：`IBackendManager::lastError()` 只在 `initialize` 返回 false 等致命失败时非 Ok，语义最干净；stats 直接读 `registry_last_error_`）；
   - strict 模式：`last_error_ = {mapped_code, detail}`，调用 `shutdown()`（按 §1.3 修正后可完整回滚），由 `CoreBackend::initialize()` 返回 `false`。
3. `CoreBackend::lastError()` 覆写返回 `last_error_`。
4. `Middleware::Impl` 新增 `ErrorInfo last_error;`（由 `pimpl_->mutex` 保护）：
   - `Middleware::initialize(const Config&)`（`middleware.cpp:92-96`）：
     ```cpp
     if ( !pimpl_->backend || !pimpl_->backend->initialize() )
     {
         if ( pimpl_->backend )
         {
             pimpl_->last_error = pimpl_->backend->lastError();  // 先拷！
             if ( pimpl_->last_error.ok() )  // 防御自定义后端未覆写
                 pimpl_->last_error = { ErrorCode::MiddlewareError, "backend initialize failed" };
         }
         pimpl_->backend.reset();  // 后销毁
         ...
     }
     ```
     初始化成功时清空 `pimpl_->last_error = {}`；开头已初始化直接返回 true 的分支不动。
   - `Middleware::initialize(const std::string& config_file)`（`middleware.cpp:113-116`）：`loadConfigFile` 失败时把当前被丢弃的 `err` 写入 `pimpl_->last_error = {ErrorCode::ConfigFileNotFound 或 ConfigParseError, err}`（按 `err` 来源区分或统一 `ConfigParseError` 并在 detail 带原文），再返回 `false`。
   - `Middleware::shutdown()` 后 `lastError()` 保留最后一次失败原因或清空均可，本文约定 `shutdown()` 清空为非 Ok 之外的状态（清空为 Ok），避免误读。
   - 自定义后端（`Middleware(custom_backend)`）不实现新虚函数也能编译运行（默认 `{Ok, ""}` 由上面的 `MiddlewareError` 兜底为非 Ok），**ABI 说明**：在 `IBackendManager` 增加虚函数会改变 vtable 布局，属于需要重新编译下游自研 backend 的 ABI 变更；由于 `IBackendManager` 是公开接口，需在发布说明中注明“自定义后端插件需重新编译”（本仓库 `Middleware` 默认实现与自定义后端均随源码构建，风险低）。如果不想动 `IBackendManager` vtable，也可仅在 `CoreBackend` 暴露并通过 `dynamic_cast<CoreBackend*>` 获取，但破坏抽象且对自定义后端不友好——**推荐显式加虚函数并注明重编译**。

### 4.4 错误文本模板与 `NodeStats` 修复

错误 `detail` 统一包含四要素（**影响范围**必须写，纠正“注册表失败=完全无法通信”的误解）：

```text
registry 打开失败: resolved_path=/data/local/tmp/yymw_registry
policy=strict platform=android segment_dir=<cfg> env.YYMW_REGISTRY_DIR=<unset|值>
errno=13(EACCES) raw=<ShmGlobalRegistry::lastError() 原文>
影响: 同机零配置自动发现/自动拨号不可用；scope=local 下同机发现完全中断（跨机 router.peers 仍可用）；
      scope=all 下跨机 beacon 与已配置的静态 TCP 连接不受影响
建议: ① 确认目录存在且当前 UID 具备 rwx、SELinux 允许：ls -ldZ /data/local/tmp；
      ② 让所有同机进程使用同一 segment_dir 与 segment_name，且不要给不同区设置不同 host_id；
      ③ 跨权限区无共享可写目录时改用 registry.startup_policy="fallback"（Loopback Directory）；
      ④ 或接受降级改用显式 connect_endpoint / router.peers
```

`NodeStats` 修改（`core_backend.cpp:3723-3735`）：

- `pimpl_->registry` 存在时保持现有逻辑，并在打开成功后**清空** `registry_last_error_`（`stats.h` 注释写明“最近失败原因（成功为空）”）；
- `pimpl_->registry` 为空时：
  - `s.registry_path = registry_last_path_;`（尽量在 `ensureRegistry` 内先通过 `resolveSegmentName` 逻辑或失败时 `reg->path()` 拿到真实路径；`reg->path()` 已能返回解析后的路径，`shm_global_registry.cpp:880` 已在用）；
  - `s.registry_error = registry_last_error_;`（**首次失败也能看到 errno 与路径**）；
  - `registry_active = false`。

非 Android 平台误配一次性 Warning：

在 `CoreBackend::initialize()`（或 `ensureRegistry` 首次调用前）检测：

- `!Android && (!config.registry.segment_dir.empty() || getenv("YYMW_REGISTRY_DIR") != nullptr)` → 打一次 Warning：
  `registry.segment_dir/YYMW_REGISTRY_DIR 在非 Android POSIX 平台对注册表不生效，实际对象 /dev/shm/<segment_name>（Windows 为命名映射）`。
- 注意判断条件在非 Android POSIX 与 Windows 下分别表述准确（Windows 本来就不读这两个配置）。

### 4.5 P0 顺带做的小修（P2 合并进 P0 项）

- **永久不支持平台**（若某嵌入式裁剪平台既非 `_WIN32` 又非 POSIX shm）可通过编译宏直接打一次明确日志并停止无意义重试；Windows **不**做此特判（修正 A 文错误）。
- **槽位容量满**（`max_nodes` 满导致 `open`/入槽失败）：`ShmGlobalRegistry::lastError()` 已有原因，P0 在日志和 `registry_error` 中明确标注“容量满，请调大 `registry.max_nodes` 或清理僵尸节点”，不静默。

---

## 5. P1：Loopback Directory 本机引导目录（核心互联方案）

### 5.1 定位与总体模型

- **模型选择**：采用 **Leader 轻量目录模型**（B 文模型 A 与 A 文 EEB 的统一），**Leader 只维护成员表并分发快照，不转发业务消息**。拒绝首实例默认承担 Relay/Broker（B 文模型 B 仅作为已有显式 router 部署的运维替代，不在本机制内动态改变 `node_role`）。
- **复用既有建连链路，不发明数据通路**：

```text
目录成员快照 (LocalNodeInfo 列表)
      │
      ▼
autoconnectScanNodes(nodes)  ← 由现有 autoconnectScan() 抽出，逻辑逐行不变
      │  过滤 host_id == ctx.host_id、ACL allowPeer、pub/sub/RPC TopicMatcher 兴趣匹配、
      │  kCapRouter 优先、uuid 小者拨号仲裁、peers 已连接去重
      ▼
tcp->connect("127.0.0.1", n.ctrl_port)           core_backend.cpp:658
      │
      ▼
既有 HELLO / SUB / SVC 握手                      :1625-1642
      ├─ registerUdpPeer(...)                    UDP 数据面端点交换
      ├─ ipc->addPeer(node, ipc_endpoint)        抽象 UDS 数据面端点交换（同 host_id + kCapIpc）
      └─ replaySubsTo / replaySvcsTo             订阅与 RPC 服务自动下发
```

由此，目录成员条目**只需要**现有 `yymw::LocalNodeInfo` 字段 + 协议层附带 `system_id` 校验：

| 字段 | 来源/说明 |
| --- | --- |
| `node_id` | `ctx.uuid_hex`（去重、拨号仲裁主键） |
| `name` / `pid` | 用于 ACL `allowPeer(n.name, ...)` 与诊断展示 |
| `host_id` | `ctx.host_id`（必须与同机其它进程一致才满足 `:547` 过滤） |
| `caps` | `ctx.caps`（含 `kCapRouter`/`kCapShm`/`kCapIpc`；HELLO 还会复核） |
| `ctrl_port` | `ctx.tcp_port`（TCP 控制面监听端口） |
| `publish_topics` / `subscribe_topics` | **完整列表**，生成逻辑与 `syncRegistryTopics()`（`core_backend.cpp:456-499`）写入注册表的一致：host_local pubs + RPC service 名；sub patterns + RPC client 服务名（+ relay 聚合 remote patterns，如适用） |
| `last_heartbeat_ms` | 本地收到该成员心跳/快照时填 `pal::nowMs()` |
| `system_id`（协议外层字段） | 用于 router/系统归属一致性诊断（既有 HELLO 也会按 `system_id` 复核，目录不做额外过滤以免误伤跨系统 router 拓扑） |

### 5.2 引导端点与传输选择（消灭跨域双总线分裂）

**默认 `transport="tcp"`（推荐且为默认值）**：

- 监听地址**硬编码 `127.0.0.1`**（不读 `0.0.0.0`、不允许配置成外网网卡 IP）。
- 端口确定性计算（禁止动态顺延到其它端口，否则先起者与后起者会落在不同端口上）：
  - `fallback.bootstrap_port != 0` → 使用该端口；
  - 否则 → `port = bootstrap_port_base + (hash32(segment_name) % bootstrap_port_range)`，默认落在 `[17450, 18450)`。
  - `hash32` 用简单确定性的 FNV-1a 32bit 即可（跨进程稳定，不要用 `std::hash<std::string>`——标准不保证跨实现/版本稳定）。
- 为什么默认 TCP loopback 而不是抽象 UDS：
  1. Linux/Android/QNX/Windows **全平台同一实现**，不存在 QNX/Windows 不支持抽象命名空间的分支（已核实 `pal_socket.cpp:705` 只对 `__ANDROID__ || __linux__` 走抽象命名空间；`pal_socket.h:17` Windows 无 AF_UNIX）；
  2. 跨 SELinux 域对 `unix_stream_socket` 的策略可能不一致，而 TCP loopback 本来就是 `autoconnectScan` 建立业务连接必走的通道——**若两进程间 TCP loopback 都被禁，即便目录用 UDS 把端点交换成功，业务也建不了 TCP 控制连接**。用 TCP 做目录不会比业务建连引入额外的不可能权限要求；
  3. 避免“甲进程 UDS bind 成功、乙进程 UDS EPERM 退到 TCP”的双总线分裂。

**可选 `transport="abstract_uds"`（Linux/Android，显式统一配置才开启）**：

- 抽象名：`@yymw_ldb_<8位hex FNV1a(segment_name)>`（约 19 字节，远低于 107 字节上限；不同 `segment_name` 天然隔离）。
- 类型 **`SOCK_STREAM`**（`socket(AF_UNIX, SOCK_STREAM)` + `bind` + `listen`），不用 DGRAM。原因：Leader 需要主动向每个 Follower 推送快照、并靠连接 EOF/读失败立即感知 Follower 退出；`IpcTransport`/`ipcBind` 是面向数据面的 `SOCK_DGRAM`（`pal_socket.cpp:674`），不复用它，直接在小模块内用原生 socket 或轻量 PAL 封装实现。
- 进程退出/崩溃后抽象端点由内核自动释放，无文件残留、无需 unlink。
- 握手首帧携带 `transport` 字段，若对端返回的 transport 与本地不一致，明确报错 `引导 transport 配置不一致` 并断开，不静默混跑。

### 5.3 选举与连接流程（单总线、原子、无端口顺延）

以默认 TCP 为例（抽象 UDS 流程相同，仅 `bind`/`connect` 目标换成抽象名）：

1. **快照探测 vs 原子抢占**：进程进入 fallback 目录客户端逻辑时，直接在随机抖动（`0~150ms`）后尝试 `bind(127.0.0.1:port)`（复用 `pal::tcpListen("127.0.0.1", port, &actual)`，已确认其设置 `SO_REUSEADDR` 且**未**设 `SO_REUSEPORT`，`pal_socket.cpp:158-180`；Linux 下 `SO_REUSEADDR` 不允许两个活跃 LISTEN 同绑一个地址，A 文探针 P6 也实测了二次 bind `EADDRINUSE`）。
   - **为精确区分 `EADDRINUSE` 与其它错误**，给 `pal::tcpListen` 增加可选尾参 `int* err_out = nullptr`（默认参数不破坏既有调用方，内部记录 `bind/listen` 失败时的 `errno`/Windows `WSAGetLastError()`）。
2. **bind 成功 → 成为 Leader**：
   - `listen()`（backlog 建议 ≥64），生成本任期随机 `generation_id`（UUID），启动目录服务线程；
   - 自身也作为一条成员记录写入成员表（Leader 自己也参与快照分发与自动建连，不自外于集群）。
3. **bind 失败且 errno == `EADDRINUSE`（或抽象 UDS 同名占用）→ 候选 Follower**：
   - `connect("127.0.0.1", port)`（`pal::tcpConnect(ip, port, timeout_ms)`，`pal_socket.h:120` 已存在）；
   - 连接成功后立即发送 `REGISTER` 并等待 `WELCOME`（超时建议 1000ms）；
   - 校验响应 `magic == "YYMW-LDB"`、`version`、`segment_name`、`transport`；失败则关闭连接，按“端口被未知进程占用”处理（见下）；
   - 若 connect 返回 `ECONNREFUSED`：可能是旧 Leader 刚崩溃端口释放窗口 → **回到步骤 1 重新尝试 bind 参与选举**（带随机抖动 50~300ms，避免多 Follower 同时 bind 惊群）。
4. **端口被非 yymw / 不兼容进程占用**：
   - connect 成功但 magic/version 握手超时或校验失败，或 bind 持续 `EADDRINUSE` 且 connect 被拒长时间无法自愈 → 判定引导端点冲突；
   - 记录明确 Error（端口、期望 magic、`BootstrapEndpointConflict` 到 fallback 状态字段）、**不 kill 进程、不抢占/不删除任何 socket 文件**；
   - 退避重试探测（上限 5~10s 一次），若用户显式配置了固定 `bootstrap_port` 冲突，运维改端口或清理占用进程。
5. **防端口复用双 Leader**：不设 `SO_REUSEPORT`；每次下发帧都携带当前连接的 `generation_id`，Follower 只接受当前活跃 Leader 连接的帧，旧连接数据直接丢弃。

### 5.4 目录线协议（最小、可容错、抗状态漂移）

帧格式：**4 字节小端无符号长度前缀 + UTF-8 JSON 文本**（单帧上限 1 MB，超限直接断开连接防内存攻击）。JSON 解析可复用项目自研 JSON 能力（当前 `src/mw/config_loader.cpp` 内部 `Json` 若不可直接外部引用，则将极简 JSON 读取下沉到内部共享头，或采用 key-value 行式编码——实现时任选其一，线协议字段名保持下表固定）。

| 消息 | 方向 | 字段 | 语义 |
| --- | --- | --- | --- |
| `REGISTER` | Follower → Leader | `magic:"YYMW-LDB"`, `version:1`, `transport`, `segment_name`, `token`, `generation_id`(首连填空), `self:{node_id,name,pid,host_id,system_id,ctrl_port,caps,publish_topics[],subscribe_topics[]}` | 连接建立后的首帧；同时作为后续**周期心跳+全量自描述刷新**（复用 `registry.heartbeat_ms`，默认 1000ms；本地 pub/sub 变化时立即发送，见 §5.5） |
| `WELCOME` | Leader → Follower | `magic`, `version`, `generation_id`, `members:[self,...]` | 握手应答，含本任期 `generation_id` 与初始全量成员表 |
| `SNAPSHOT` | Leader → Follower | `generation_id`, `members:[...]` | 全量成员快照。成员增删/主题变化/周期心跳时下发（默认每 `heartbeat_ms` 一次，兼顾保活与自愈） |

**为什么用全量快照而不是增量 delta**：
- 同机成员数受 `max_nodes`（默认 256，典型个位数到几十）约束，单条快照通常几 KB～几十 KB，每秒一次对 loopback TCP 完全无压力；
- TCP 本身保序可靠，但进程重连、`generation_id` 切换后 delta 基线容易错位；全量快照天然幂等、自愈、无需维护版本号对账；
- Leader 收 `REGISTER` 更新该连接对应成员（**以连接句柄绑定 `node_id`**，防止同一连接冒充多个 `node_id` 刷爆成员表；成员总数硬上限取 `max(registry.max_nodes, 256)` 防止恶意占用内存）。

**成员判死与剔除**：

- Leader 侧：某连接超过 `dead_ms`（默认 3000ms）未收到 `REGISTER` 刷新，或 socket 读返回 EOF/错误 → 关闭该连接、从成员表移除、立即向其余 Follower 广播新 `SNAPSHOT`。
- Follower 侧：超过 `dead_ms` 未收到当前 `generation_id` 的有效 `SNAPSHOT` → 判定 Leader 失联（见 §5.5 重选）。
- **剔除目录成员不调用 `onPeerDown`**：只把该成员从“自动建连候选快照”中移除。已经建立的 TCP/UDS 业务连接继续沿用现有 keepalive / `peer_timeout_ms` / TCP 断开机制判活，避免目录抖动误杀健康业务连接。

### 5.5 Leader 崩溃、重选与旧 Leader 恢复

1. Follower 检测到目录连接断开或 `dead_ms` 超时：
   - 标记目录状态为 `reconnecting`（stats 可见）；
   - **保留所有已建立的 `peers` 业务连接不断开**；
   - 随机抖动 `100~500ms` 后回到 §5.3 步骤 1 参与选举（bind 成功则成为新 Leader，生成全新随机 `generation_id`）。
2. 新 Leader 初期成员表只有自己；其它 Follower 重连并 `REGISTER` 后，1 个周期内通过 `SNAPSHOT` 重新汇聚完整成员表。
3. 旧 Leader 恢复或从网络分区恢复：
   - 不保留“我曾经是 Leader”的任何特权，重连时统一走 `bind` → 失败则 `connect` 当普通 Follower；
   - 旧任期 `generation_id` 随旧 socket 关闭而失效，不存在持久化 epoch 回退问题。
4. 退避参数：目录重连初始间隔 `max(retry_initial_ms, 200ms)`（`retry_initial_ms` 默认 1000ms），倍增封顶 `min(retry_max_ms, 5000ms)` 并叠加 ±30% 随机抖动，避免与业务拨号风暴叠加。

### 5.6 与注册表的并存、主题同步与双源合并（核心裁决）

这是本方案与 A/B 原文最大的区别，也是能同时治好形态 A 与形态 B 的关键。

**规则 1：`startup_policy="fallback"` 时目录常驻，不做“registry 一好就关目录”的切换。**

- 进程启动时：先正常初始化传输与 registry（`ensureRegistry` 成败不阻断启动），同时启动目录客户端状态机（绑定或加入引导总线）。
- 该进程**只要选择了 `fallback` 策略，就在目录中持续注册/心跳上报自己**（哪怕它自己的 registry 已经 `active=true`）。
- 为什么必须这样：如果 A 区进程 registry 正常、B 区进程 registry 权限失败，A 若“registry 好就不进目录”，B 就永远看不到 A。A 也常驻目录上报后，B 一定能通过目录拿到 A 的 `ctrl_port` 和主题。

**规则 2：自动建连与 `localNodes()` 取双源并集，按 `node_id` 去重。**

1. 把 `autoconnectScan()`（`core_backend.cpp:514-661`）拆成两层：
   - `collectLocalScanNodes()`：加锁取 `registry->listAlive()`（若 `registry && registry->active()`）；若 fallback 目录处于已握手在线状态，再并入目录成员快照（按 `node_id` 建 map 合并：同一 `node_id` 两边都有时以 registry 条目为基础，并可用目录较新的心跳时间戳，主题/caps 一致因为都来自同一进程）。最后剔除自身（`node_id == ctx.uuid_hex`）。
   - `autoconnectScanNodes(const std::vector<LocalNodeInfo>& nodes)`：原有 `:527-660` 的 pub/sub/RPC 匹配、ACL、`kCapRouter`、uuid 拨号裁决、`tcp->connect` 原样搬入。
2. 执行时机：
   - `autoconnLoop()`（`:919-986`）当前只有 `alive && config.registry.auto_connect` 才调 `autoconnectScan()`（`:981`）。修改为：
     ```cpp
     const bool dir_ready = fallbackDirReady();  // fallback 策略且目录已握手在线
     if ( ( alive || dir_ready ) && config.registry.auto_connect )
     {
         autoconnectScan();  // 内部使用 collectLocalScanNodes()
     }
     ```
   - 保留原有 `autoconnLoop` 线程启动条件（`registry.enabled && (auto_connect || retry_initial_ms > 0)`），使 `retry` 默认模式线程模型完全不变；`fallback` 模式因 `auto_connect` 默认 true 本就会启动该守护线程，目录重连/心跳可直接复用独立轻量 IO 线程，避免与 `autoconn` 锁耦合。
3. `localNodes()`（`core_backend.cpp:3739`）合并逻辑同步扩展：在现有“已连 peers + registry 未连节点”合并之后，若目录在线，再把目录成员中尚未出现的 `node_id` 合并进去（回填 `name/pid/caps/ctrl_port` 等），保证 `Middleware::localNodes()` 在 fallback 下也能列出同机未连节点。

**规则 3：主题变化同步双写。**

在 `syncRegistryTopics()`（`core_backend.cpp:456-509`）末尾（或紧随其后的 `reg` 更新点）增加：

- 计算本机用于自动建连匹配的 `pubs/subs`（直接复用 `:458-492` 已算好的集合，注意送给目录的 pubs 应与 registry 一致用 `host_pubs` 而非 `remote_pubs`，保持与 `autoconnectScan` 原有 `hostLocalPubs` 语义一致）；
- 若目录在线，立即向 Leader（或自身 Leader 表）发送刷新后的 `REGISTER`（含新 pub/sub），Leader 随即广播 `SNAPSHOT`；
- 目录线程与 `syncRegistryTopics()` 调用方之间用有界队列/最新快照覆盖投递（`std::mutex` + 最新自描述缓存 + condvar 唤醒发送），**不在持 `registry_m_` 锁时做阻塞 socket 写**（沿用 `:494` 注释强调的锁纪律）。

**规则 4：双源重复拨号防护已由现有代码天然保证。**

- `autoconnectScanNodes` 内已有 `peers.count(n.node_id)` 检查（`:634`）和 `ctx.uuid_hex < n.node_id` 单方拨号裁决（`:648-655`），合并后的候选列表即使同一节点两个源各出现一次也会先按 `node_id` 去重，不会产生额外拨号或双连接。

### 5.7 与 `discovery.scope`、`scope=local` 及 router 的关系

- **完全遵守 `scope=local`**：
  - 不启动 `DiscoveryManager` 网络 beacon（维持 `:3503` 附近既有分支）；
  - 目录 TCP 只 bind `127.0.0.1`，抽象 UDS 只 bind `@yymw_ldb_*`，均**不对非本机网卡暴露**；
  - 同机 router 的 `caps` 含 `core::kCapRouter`，进入目录成员表后，`autoconnectScanNodes` 现有的 `n_router` 分支（`:560-563,644-647`）会让同机业务节点无条件拨号同机 router，随后按既有 HELLO/SUB 机制进入 router 链——**`scope=local` 的跨设备通信能力经“业务节点 → 同机 router → `router.peers`”完整恢复**；
  - 目录成员匹配**不额外按 `system_id` 阻断**（与 `autoconnectScan` 现状一致，跨系统 router 场景由 HELLO 按 `caps`+`system_id` 复核，见 `:556-559` 注释）。
- 明确**不实现** A 文 P3 的“registry 失败自动把 `scope=local` 放宽为 `scope=all`”。若用户需要跨机发现，应显式改配置 `discovery.scope` 或配置 `router.peers`。

### 5.8 安全边界与 ACL

1. **ACL 自动继承**：因为复用 `autoconnectScanNodes`，`acl.allowPeer(n.name, "127.0.0.1")`（`:552`）对每个目录候选节点照常生效，连接层 ACL 不因换发现源而失效。
2. **本机伪造与嗅探风险（如实说明）**：
   - TCP `127.0.0.1` 上**任何本地 UID**都能尝试 connect 引导端口；对端无法仅凭 IP 区分 UID。
   - 防护措施：
     - 可选 `fallback.token` 共享口令（非空时 `REGISTER` 必须携带匹配 token，否则 Leader 拒绝并记录 Warning）；同机可信运维通道带外分发；
     - `transport="abstract_uds"` 时 Leader 可通过 `getsockopt(SO_PEERCRED)` 获取对端 pid/uid 写入日志便于审计（注意：抽象 UDS 受 SELinux 策略约束，跨域能否连通以真机实测为准）；
     - 目录只交换 `node_id/端口/主题/能力位` 等元数据，**不交换消息 payload、不交换 SHM fd**；敏感 topic 仍依赖既有 ACL、传输准入或端到端加密。
3. **禁止的“修复”动作**：绝不自动 `chmod`/`chown` 系统目录、绝不 `unlink` 引导 socket 文件、绝不 `kill` 占用引导端口的其它进程、绝不为了连上目录而连接非 `127.0.0.1` 地址。

---

## 6. P2：确定性共享目录（受限）与标准运维预案

### 6.1 确定性共享目录（受限开放，默认关闭自动跳转）

- **不做**“失败后自动从候选列表找一个可写目录建段”的隐式回退。理由（A §4.3 与 B §3.1 共识）：不同进程可写目录不同，各自跳到不同目录 = 制造更多形态 B 分裂。
- 若运维确认存在**跨权限区共同可写/可遍历**的共享目录（如已调整 SELinux 规则与 `0777`/组权限的专用目录），应直接在配置里统一设置 `registry.segment_dir`（所有同机进程配置一致），或仅通过**显式配置**的有序共享候选列表选择第一个对**当前进程可用**的目录——前提是候选列表和权限模型保证所有区选出**同一个**目录。
- 选定的最终路径必须写入启动 Info 日志和 `NodeStats.registry_path`（修复失败态后此字段始终可信）。
- `/data/data/<pkg>/cache`、`/run/user/<uid>`、`/tmp/yymw-<uid>` 等按应用或按 UID 隔离的私有目录**禁止**作为跨权限区自动回退目标（仅单应用同 UID 多进程场景可用，但那本来用显式 `segment_dir` 配置即可）。

### 6.2 生产环境标准运维预案（优先于任何自研选举的场景）

当业务拓扑固定或设备有系统守护能力时，以下方式比“业务进程互相选 Leader”更稳，应写进部署手册：

1. **固定本机 `yymw-router` + 静态 `connect_endpoint`**：所有本机业务节点显式连接 `tcp/127.0.0.1:<固定端口>` 的 router；现有 `router.peers` 持久重连已支持。router 进程由 init / systemd / Android init.rc 守护并配置好 UID/SELinux。
2. **系统托管 `yymw-router` 统一承担 relay / ACL / 历史**：适合“一机一个 router”架构（B 文模型 B 的正确落法是**部署专用 router**，而不是临时把第一个普通业务进程变成 router）。
3. **预建共享段文件 + 宽文件权限**（适合纯 Linux/Android POSIX 文件场景）：管理员预先在共享可遍历目录创建好段文件并 `chmod 0666`，后续各 UID 进程**打开**它不需要目录写权限（但需注意初始 `open` 的创建者逻辑与尺寸/头校验，真机验证后方可依赖，不作为首推）。

---

## 7. 最终配置示例

```json
{
  "discovery": {
    "scope": "local"
  },
  "registry": {
    "enabled": true,
    "segment_name": "yymw_registry",
    "segment_dir": "",
    "max_nodes": 256,
    "heartbeat_ms": 1000,
    "dead_ms": 3000,
    "startup_policy": "fallback",
    "retry_initial_ms": 1000,
    "retry_max_ms": 30000,
    "auto_connect": true,
    "fallback": {
      "transport": "tcp",
      "bootstrap_port": 0,
      "bootstrap_port_base": 17450,
      "bootstrap_port_range": 1000,
      "token": ""
    }
  }
}
```

同机需要参与 fallback 互联的所有进程必须使用**相同**的 `segment_name`、`startup_policy="fallback"` 与 `fallback` 参数（尤其 `transport`、`bootstrap_port*`、`token`），以及一致的 `host_id`。任何一侧在握手时检测到 `segment_name`/`transport`/`token` 不一致都会拒绝并打明确错误日志。

---

## 8. 可观测性设计（`NodeStats` 扩展）

在 `libyymw/include/yymw/stats.h` 的 `NodeStats` **最末尾（`topics` 之后）**追加带默认值字段（保持所有既有成员偏移不变，仅 `sizeof(NodeStats)` 变化，依赖方需重编译）：

```cpp
    // ---- 注册表启动策略与本机 fallback 可观测性 ----
    std::string registry_mode;        // "shm" | "loopback_directory" | "disabled"
    std::string bootstrap_role;       // "none" | "leader" | "follower" | "reconnecting"
    std::string bootstrap_endpoint;   // 如 "tcp/127.0.0.1:17832" 或 "uds/@yymw_ldb_xxxx"
    std::string bootstrap_generation; // 当前 Leader 任期 generation_id（非目录成员为空）
    std::string fallback_reason;      // 进入/维持 fallback 的原因（如最近一次 registry 错误摘要）
```

- `registry_mode`：
  - `registry.enabled=false` → `"disabled"`；
  - `registry_active=true` → `"shm"`（注意：fallback 策略下即便 `registry_mode=="shm"`，目录仍可能同时在线，此时看 `bootstrap_role != "none"`）；
  - `registry.enabled=true && !registry_active` 且目录在线 → `"loopback_directory"`。
- `Middleware::stats()`（若经 `IBackendManager::stats()` 透传，无需改签名）自动携带以上字段；同时建议补充一个便捷日志：每次 `bootstrap_role` 或 `registry_mode` 变化时打一条状态迁移日志（Info 级，不刷屏）。

---

## 9. 代码改动清单（按文件核对到现有符号）

| 文件 | 改动内容 | 阶段 |
| --- | --- | --- |
| `libyymw/include/yymw/config.h` | `RegistryConfig` 增加 `startup_policy`、`RegistryFallbackConfig fallback`（附 Doxygen 注释与线程/锁/平台说明） | P0 |
| `libyymw/src/mw/config_loader.cpp` | `applyRegistry()`（`:728`）解析 `startup_policy`、`fallback.*` 并校验合法值 | P0 |
| `libyymw/include/yymw/error_code.h` | 发现段插入 `RegistryUnavailable=4005`、`RegistryPermissionDenied=4006`、`RegistryNoSpace=4007`、`BootstrapEndpointConflict=4008`（位于 `Unknown` 之前） | P0 |
| `libyymw/src/mw/error_code.cpp` | 注册 4 个新错误码的 name/message/`isKnownError` | P0 |
| `libyymw/include/yymw/backend.h` | `IBackendManager` 末尾增加默认虚函数 `virtual ErrorInfo lastError() const` | P0 |
| `libyymw/include/yymw/middleware.h` + `libyymw/src/mw/middleware.cpp` | 增加 `Middleware::lastError()`；`Impl` 保存 `last_error`；在 `backend.reset()` 前拷错误；补 `initialize(config_file)` 配置错误保存；成功/`shutdown` 时清理 | P0 |
| `libyymw/src/backend/core/core_backend.cpp`（及 `core_backend.h` 如需） | ① `Impl` 增加 `started_`/`teardown_done_` 修复 `shutdown()` 部分初始化回滚（`:3065`）；② `last_error_`、`registry_last_path_`、`registry_last_error_` 与 `lastError()` 覆写；③ `ensureRegistry()` 失败保存 path/error 并实现 strict 分支（`:877-893`）；④ `NodeStats` 失败态填充（`:3723-3735`）；⑤ 非 Android 目录误配一次性 Warning | P0 |
| `libyymw/include/yymw/stats.h` | `NodeStats` 新增 §8 五个观测字段（P0 可只先保证既有 `registry_*` 字段正确） | P1（P0 修既有字段） |
| `libyymw/src/pal/pal_socket.h` / `pal_socket.cpp` | `tcpListen` 增加可选 `int* err_out = nullptr`（`SO_REUSEADDR` 保留，确认不设 `SO_REUSEPORT`）；如需 Windows/QNX 兼容性在 pal 内补跨平台 socket 读写辅助 | P1 |
| 新增 `libyymw/src/backend/core/loopback_directory.{h,cpp}` | 引导端点哈希派生、`bind` 选主 / `connect` 加入状态机、随机 `generation_id`、4 字节长度前缀 JSON 帧编解码（限长 1MB）、Leader 成员表（按连接绑定 `node_id`、心跳超时剔除、全量快照广播）、Follower 断线重选与退避、可选 `token`/`SO_PEERCRED`、仅绑 `127.0.0.1` 或指定抽象名 | P1 |
| `libyymw/src/backend/core/core_backend.cpp` | ① `autoconnectScan()` 拆为快照收集 + `autoconnectScanNodes(nodes)`，双源按 `node_id` 合并；② `autoconnLoop()` 允许 `alive \|\| dir_ready` 时扫描；③ `syncRegistryTopics()` 同步刷新目录自描述（不持 `registry_m_` 阻塞写 socket）；④ `localNodes()` 并入目录成员；⑤ `NodeStats` 与角色变化日志；⑥ `shutdown()` 有序 teardown 中先停目录客户端/Leader 服务（在停 `tcp` 之前停目录建连驱动） | P1 |
| `libyymw/CMakeLists.txt`（或对应 core 源列表） | 登记新增 `loopback_directory.cpp` | P1 |
| 部署文档 / `bridge` 示例配置（若存在相应模板） | 补充 `startup_policy` 三态、跨权限区 `host_id` 一致性要求、固定 router 运维预案说明 | P0/P1 |

**shutdown 顺序注意**：目录服务线程的 socket 若被对端阻塞写满可能卡住，停止时先置停止标志并 `shutdown(fd, SHUT_RDWR)` / `close` 唤醒所有阻塞读写，再 `join`；目录 Leader 向 Follower 广播时逐连接非阻塞/短超时写或独立队列，避免一个僵死 Follower 拖慢整个成员表广播。

---

## 10. 分期实施计划与工作量

| 期次 | 交付内容 | 预估实现代码量 | 预估测试代码量 | 风险 | 依赖 |
| --- | --- | --- | --- | --- | --- |
| **P0** | `startup_policy`（retry/strict）、`ErrorInfo lastError()` 通路、4005~4008 错误码、`NodeStats` 失败态路径/errno 修复、`shutdown()` 部分初始化回滚修复、非 Android 目录告警 | ~220~320 行 | ~200~300 行 | **低-中**（改了 `shutdown` 幂等条件与新增中途失败路径，但默认 retry 行为不变，且有专门测试兜底） | 无 |
| **P1** | Loopback Directory（默认 loopback TCP stream，抽象 UDS 可选统一配置）+ 双源并集扫描 + `localNodes`/主题双写 + Leader 重选 + stats 扩展 | ~600~900 行 | ~300~400 行 | **中**（仅 `startup_policy="fallback"` 启用，默认路径零影响） | 建议先合 P0（复用 `last_error` 与回滚机制） |
| **P2** | 共享目录受限配置说明、固定 router/系统托管运维模板与手册、真机跨权限区诊断脚本 | ~60~100 行（主要是文档/脚本） | 真机验收脚本 | 低 | 可与 P1 并行 |

**建议合并节奏**：

1. **第一批合 P0**（独立交付价值：用户立刻能知道哪里错、怎么修，`strict` 让关键业务 fail-fast，`retry` 默认不破坏任何现有用户）。
2. **第二批合 P1**（解决根因：跨权限区无共享文件系统时的零配置互联）。Android 跨权限区落地时，目标配置即 `startup_policy="fallback"`（无需先配 `strict`）。

**上线前必须先做、但只做一次低成本真机取证（不作为代码开发阻塞项）**：
在两个权限区分别以 `YYMW_LOG=3` 启动现有版本，观察 `registry: 打开全局注册表失败` 与 `registry: 已打开` 的分布及 `errno`，确认现场是形态 A 还是形态 B（若两边各自 `已打开` 但互不可见，则排查是否配置了不同 `segment_dir`/`segment_name`/`host_id`）。**本方案 P1 的双源并集对两种形态均已覆盖**，此取证用于选择最终运维参数（端口、token、是否顺手修复共享目录权限），不再用于“决定押注哪套方案”。

---

## 11. 测试与验收门禁

### 11.1 现有回归（全部保持通过、不改断言放松标准）

- `catch_test/test_registry_corruption.cpp`：**8 个 `TEST_CASE`**（含 `:455` “concurrent cold starts stay one segment”、`:524` “Options.segment_dir is honored on Android” 的 Android 分支）；
- `catch_test/test_registry_retry_e2e.cpp`：**2 个 `TEST_CASE`**（`:76` 路径修复后重连恢复、`:154` Android 场景）；
- `catch_test/test_registry_crash.cpp`（1 个）、`catch_test/test_pubsub_registry_e2e.cpp`（3 个）、`catch_test/test_pubsub_registry_e2e` / `test_pubsub_scope.cpp`（验证 `scope=local` 与 registry 原有契约）；
- `catch_test/test_config_ext.cpp`、`catch_test/test_error_code.cpp`（更新枚举列表后须全绿）。

### 11.2 P0 新增测试

1. `startup_policy="retry"`（默认）且目录无权限（Android/可注入路径失败）：`initialize()` 返回 `true`，`lastError().ok()==true`，`NodeStats.registry_active==false`、`registry_error` 非空且含路径与 errno。
2. `startup_policy="strict"` 三种故障注入：
   - 父目录 `chmod 000`（无写/无遍历）→ `false`，错误码 `RegistryPermissionDenied`；
   - `segment_dir` 指向普通文件或不存在路径 → `false`（`ENOTDIR`/`ENOENT` 原文在 `detail` 中）；
   - 只读文件系统（或挂载 namespace 模拟 `EROFS`）→ `false`。
3. 错误通路验证：设置 `YYMW_LOG=0` 关闭日志后，strict 失败时 `Middleware::lastError()` 仍返回非 Ok、`detail` 含路径、errno、“影响”、“建议”；配置文件不存在/损坏时 `initialize(file)` 返回 false 且 `lastError()` 同样可读。
4. **部分初始化回滚与重入测试（对应 §1.3）**：
   - strict 失败后立即再次调用同一 `Middleware` 实例的 `initialize()`（先恢复目录权限/改回合法配置）能成功；
   - 对比初始化前后 `/proc/self/fd` 数量与 `/proc/self/task` 线程数无持续增长；监听端口可立即被其它进程绑定（证明 socket 已释放，无残留监听）；
   - 自定义 mock `IBackendManager` 未覆写 `lastError()` 返回 false 时，`Middleware` 兜底返回 `MiddlewareError` 且不崩溃。
5. `registry.enabled=false` 且 `startup_policy="strict"`：不报错、不启动目录（显式禁用优先）。
6. 非 Android 设置 `segment_dir` / `YYMW_REGISTRY_DIR`：输出一次性说明 Warning，不重复刷屏。

### 11.3 P1 新增集成测试（建议新增 `catch_test/test_registry_fallback_e2e.cpp`）

在 Linux（及可注入段路径失败的 POSIX 环境）覆盖：

1. **无注册表三进程互联**：令所有进程注册表路径不可创建，`scope="local"`、`startup_policy="fallback"`、`auto_connect=true`，启动 A/B/C 三个节点，验证两两 pub/sub（含通配符订阅）和 RPC 均能收发；`NodeStats` 显示 `registry_active=false`、`bootstrap_role` 分别为 1 个 `leader` + 2 个 `follower`。
2. **形态 B（注册表分裂）**：A 进程给可写 `segment_dir`，B/C 进程给不可写目录（模拟只有部分进程能用 registry），统一 `startup_policy="fallback"` → A 与 B/C 仍能自动发现、建连并互发消息（直接验证双源并集设计，堵 A 文 M4 漏洞）。
3. **`scope=local` 边界验证**：检查引导监听 socket 仅绑定 `127.0.0.1`（`ss -lntp` 或代码断言），不加入组播、不发外部网卡 beacon；同机有 router 时业务节点能经目录找到同机 router 并走 `router.peers` 链路到另一台模拟远端。
4. **Leader `kill -9` 故障切换**：A(Leader)/B/C 建连成功后杀掉 A → B/C 保留彼此已建立的直连，并在超时+退避窗口（建议验收阈值 < 10s）内完成重选（B 或 C 成为新 `generation_id` 的 Leader）；新启动的 D 能加入新 Leader 并与存活节点互发消息。
5. **旧 Leader 重启不复辟**：重启 A，验证 A 以 Follower 身份加入现有 `generation_id`，全集群同一时刻只有一个 Leader。
6. **主题动态变更**：目录在线且 registry 不可用时，运行期新增 `subscribe` / `publish` 或 RPC 服务，`syncRegistryTopics` 触发目录刷新，对端在 1~2 个心跳周期内自动建连。
7. **端口被无关进程占用**：用普通 Python/nc 进程监听计算出的引导端口 → yymw 节点不误连为 Leader、不 kill 该进程，日志/`bootstrap` 状态明确报告端口冲突；无关进程退出后 yymw 节点能自愈建目录。
8. **配置隔离与防串线**：同机两组不同 `segment_name` 节点各自形成独立目录互不发现；`segment_name` 相同但 `token` 不同（token 非空）的节点拒绝握手。
9. **双源重复节点去重与 ACL**：同一节点同时出现在 registry 和目录中，只建立一个逻辑 peer（`peers_connected` 不翻倍、数据不重复扇出）；ACL deny 的 `node.name` 不会被目录自动拨号。
10. **QNX / Windows 构建与基础用例**：`transport="tcp"` 代码路径原生编译通过（QNX aarch64 交叉编译、Windows MinGW/MSVC 构建），TCP loopback 目录用例在无 `__ANDROID__` 平台直接可跑；显式配置 `abstract_uds` 在非 Linux/Android 时给出明确配置错误日志且不崩溃。

### 11.4 Android 真机验收（本故障最终验收）

1. 准备两个不同 UID / 不同 SELinux 域的进程（例如一个 `system` uid 原生服务 + 一个普通 App `com.hsae.xms.vlm` 进程内跑 yymw 节点，或两个不同签名/uid 的原生测试程序），均**无** `/data/local/tmp` 写权限或故意配置不可写 `segment_dir`。
2. 配置 `discovery.scope="local"`、`startup_policy="fallback"`、相同 `segment_name` 与一致的 `host_id`（不显式改 `YYMW_HOST_ID`）。
3. 验收项：
   - 两进程互 pub/sub 成功，`peers_connected >= 1`，`registry_error` 如实记录权限错误但 `bootstrap_role` 正常；
   - 若两端 SELinux 允许 loopback TCP（既有 `autoconnectScan` 能连则必允许），验证收流稳定；如需要数据面走 UDS，验证 HELLO 后 `kCapIpc` 与 `ipc_endpoint` 交换是否成功，失败时确认自动回退 TCP（数据不中断）；
   - 重启其中一个进程，另一个进程能自动重连恢复；
   - 对比 `retry`（不 fallback）基线确认故障复现（两者互相收不到），证明修复确实生效而非环境偶然互通。

---

## 12. 风险清单与应对

| # | 风险 | 影响 | 应对 |
| --- | --- | --- | --- |
| M1 | 误把默认策略改成 `strict` 或 `fallback` | 现役部署起不来或平白多一条常驻连接 | 默认硬编码 `"retry"`，JSON 缺省也是 `"retry"`；配置默认值测试断言 |
| M2 | `ErrorCode` 插入破坏 `test_error_code` 或下游数值假设 | 测试失败/外部按数值硬编码解析 | 固定使用 4005~4008 显式数值（不改 4001~4004 与 9999），同步三张表与单测；在发布说明列出新增码 |
| M3 | `IBackendManager` 新增虚函数导致外部旧插件 vtable 错位 | 未重编译的自定义 backend 崩溃 | 新虚函数加在**末尾**并提供默认实现；发布说明明确要求自定义 `IBackendManager` 插件重新编译 |
| M4 | `Middleware` 在取错误前 `backend.reset()` | 返回的 `lastError()` 恒为默认 Ok | §4.3 代码顺序强约束 + “mock backend 返回 false 且 `lastError` 有值”单测直接断言非 Ok |
| M5 | 部分初始化回滚未生效（`shutdown()` 因 `initialized=false` 空转） | strict 失败后端口/fd/线程泄漏 | 用独立 `started_`/`teardown_done_` 替换首行判据；专项测试断言线程/fd/端口释放且可重新 initialize |
| M6 | 不同进程引导 `transport` 或端口配置不一致造成多总线 | 部分节点互通、部分不通 | 默认统一 TCP loopback + 确定性哈希端口；握手校验 `segment_name`/`transport` 不一致明确报错；文档强调同组配置一致 |
| M7 | 固定 TCP 端口被无关进程占用或TIME_WAIT影响重选 | fallback 选主失败 | `SO_REUSEADDR`（无 `SO_REUSEPORT`）保证监听端口在 TIME_WAIT 后可重 bind；占用时握手 magic 校验识别非本协议进程，不杀进程，报错并退避重试 |
| M8 | 目录 Leader 成为新单点 | Leader 崩溃导致新成员发现短暂中断 | 目录只存软状态、全量快照易重建；已建业务连接不中断；随机抖动重选 + 随机 `generation_id`；`scope=all` 还有 beacon 兜底 |
| M9 | 目录剔除成员误杀健康业务连接 | 连接闪断 | 目录成员过期只从自动拨号候选快照移除，不调 `onPeerDown`；已建连接生命周期仍由 TCP 断连与现有 keepalive 管理 |
| M10 | 跨权限区 `host_id` 被环境/配置改成不同值 | 目录交换端点后 `autoconnectScan` 仍因 `n.host_id != ctx.host_id` 跳过 | P0/P1 文档与诊断日志显著提示；fallback 启动时若发现对端同机但 `host_id` 不同可在目录侧打一次诊断提示（拨号仍遵守既有 `host_id` 契约，不擅自绕过） |
| M11 | 同机其它不可信 UID 连接 loopback 引导端口伪造成员 | 节点被诱导向伪造 `ctrl_port` 拨号（数据仍受 ACL/HELLO 约束） | 支持可选 `fallback.token`；审计 `SO_PEERCRED`（UDS 模式）；敏感场景改用系统托管固定 router + 静态 `connect_endpoint`（运维预案 §6.2） |
| M12 | 与 yypack / `environment.h` 改造冲突 | 配置字段两边改两遍或映射遗漏 | 当前先在 `config_loader.cpp applyRegistry` 落地并加 `test_config_ext` 断言；若后续 yypack 落地，以 `RegistryConfig` 结构体字段为唯一源同步 codec（见 `CONFIG_YYPACK_ENV_FINAL.md`） |

---

## 13. 对最初三个用户诉求的最终回应

1. **“初始化报错，返回错误，让一开始就知道无法建立连接”**
   → 采纳并以 **P0** 交付。修正两点：(a) 默认不改行为（用 `startup_policy="strict"` 显式开启 fail-fast，默认 `"retry"` 保证兼容）；(b) 错误返回走项目已有的结构化 `ErrorInfo` + `Middleware::lastError()`，内容必须写明 errno、路径、**哪些能力受影响、哪些不受影响**和具体修复建议；同时把失败原因沉淀进 `NodeStats`（修掉当前首次失败 `registry_error` 为空的 bug）。
2. **“无法创建文件时自动退化成网络互联，首个程序当服务器”**
   → 采纳方向并改造为 **P1 Loopback Directory**。“首个程序占固定端点当服务器”用于**选举和端点目录**是正确且经过探针验证的直觉；但固定端点本身不能完成多节点互联，所以由 Leader 维护**本机成员目录并分发全量成员快照**，各节点拿到彼此临时 `ctrl_port` 后复用既有 `tcp->connect` + HELLO 直连，Leader 不做业务数据中转。
   相对原始构想的关键工程化补强：
   - 默认用 `127.0.0.1` TCP loopback（全平台一致、跨 SELinux 域确定性，避免 UDS/TCP 混合降级产生双总线）；
   - 端口按 `segment_name` 确定性哈希（不固定全局同名，防止多套独立系统串线）；
   - 握手 magic + 版本 + `segment_name` 校验，防把占用端口的无关进程误认为 Leader；
   - **`fallback` 模式下目录与 registry 双源并存、扫描取并集**，彻底覆盖“全员建不了”与“一部分建得了、一部分建不了”两种权限故障形态。
3. **“其他方式”**
   → 整合为：errno/错误码结构化与可观测补齐（P0）、共享目录只限显式统一配置绝不跳私有目录（P2 §6.1）、固定 `yymw-router`/`router.peers`/系统托管服务作为生产首选运维预案（P2 §6.2）。**明确不采纳** `scope=local` 自动放宽到 `scope=all`、不采纳自动按 UID 回退私有目录、不采纳默认让首个普通进程承担 Relay 数据转发。
