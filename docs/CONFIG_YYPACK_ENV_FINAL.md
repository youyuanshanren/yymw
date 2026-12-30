# 配置体系 yypack 化与环境变量统一 —— 最终方案与实施指南

> 日期：2026-12-30
> 状态：**最终方案（待批准实施）**。本文件只做方案整合，未修改任何 yymw 业务代码。
> 来源：整合并取代以下两份文档中的方案分歧与重复内容；原评估中的实测数据、风险清单与评审中的补充探针结论均已合并，原评审指出的缺陷已在本文修正。
> - `docs/CONFIG_YYPACK_ENV_EVALUATION.md`（2026-12-28，可行性评估）
> - `docs/CONFIG_YYPACK_ENV_REVIEW.md`（2026-12-29，评审与补充探针）

---

## 0. 最终结论与决策

### 0.1 总体结论

**建议实施，按修订后的架构与顺序推进。**

改造同时解决两个真实痛点：

1. **配置映射维护成本高**：`config_loader.cpp` 共 1089 行，其中约 420 行是自研 JSON 解析器、约 600 行是逐字段映射。新增配置字段需要同步修改结构体、映射代码和测试，结构体与磁盘 schema 容易漂移。引入 yypack 后，结构体成员声明成为映射的唯一来源，并免费获得 JSON encode 能力（配置导出、启动快照、回写）。
2. **环境变量缺少统一权威清单**：库运行时共 6 个环境变量，读取点散落在 backend、pal、shm 深层模块；`config.h` 已为 `host_id`、`ipc_path`、`segment_dir` 写好优先级注释，但全库没有一份完整清单，也没有统一的应用入口。新增 `environment.h` 元数据表与 `applyEnvironment()` 可直接补齐。

预期收益与成本（已按评审实测修正）：

- **代码行数**：删除约 420 行自研解析器与约 500~600 行逐字段映射；新增规范化兼容层约 150~250 行、15 个结构体宏声明与 5 类枚举 codec 约 200~300 行、P1 分段/分字段隔离解码约 100~150 行。**净减少预计约 300~500 行**（不是早期估计的 500~700 行）。
- **依赖边界**：yypack 纯头文件、无额外链接库，但 JSON 族依赖 vendored `nlohmann/json.hpp`（v3.11.3，MIT）。以 git submodule 引入 yytools，include 目录仅对 `yymw` target **PRIVATE** 生效；公开 `config.h` 不暴露 `yy/` 或 `nlohmann/`，安装包布局与 `yymwConfig.cmake` 不变，`libyymw.so` 的 DT_NEEDED 不增加。

### 0.2 六项关键决策（最终建议值）

| 编号 | 决策项 | 最终选择 | 核心理由 |
| --- | --- | --- | --- |
| Q1 | 依赖引入方式 | **A：完整 git submodule 到 `3rdpart/yytools`**，固定 commit；`.gitmodules` URL 用 `../yytools` | 符合子仓库诉求；两仓库同属 gitee `youyuanshanren` 账号，相对 URL 自动解析为 `https://gitee.com/youyuanshanren/yytools.git`；固定 commit 隔离 yypack 宏族不兼容演进（2026-12-21 已有过一次） |
| Q2 | `YY_PACK_JSON` 宏位置 | **A：库内部**（`src/mw/config_codec.h` 或 `config_loader.cpp`），公开 `config.h` 保持纯净 | nlohmann 重型模板头只由一个 TU 承担编译开销；安装头与下游 CMake 不变；未来外部需要导出配置时由库提供 C++ API |
| Q3 | 环境变量优先级 | **默认模型甲（`FillMissing`）**：C++ 显式赋值 > JSON 文件 > 环境变量补缺 > 编译默认/OS 探测；同时提供显式可选的 `Override` 模式 | 与现行 `YYMW_REGISTRY_DIR`、`YYMW_HOST_ID` 优先级一致；Android 注册表损坏恢复测试依赖该行为，默认切到 `Override` 可能静默改变已交付设备行为 |
| Q4 | 解析容错严格度 | **P1 分段/分字段隔离**，且必须按本文 §3.3 的“子对象 + 副本解码成功后提交 + 根级字段单独解码”实现 | 最接近旧解析器“错误字段不影响其他配置”的容错契约；`Middleware::initialize(config_file)` 加载失败会直接返回 false，P0 严格失败可能让含历史脏字段的现场配置无法启动中间件 |
| Q5 | 实施顺序与分期 | **先环境变量统一，后 yypack 替换；深层旋钮下沉放到第四期**，共四期（见 §5） | 第一阶段不引入 submodule、不动解析器、行为逐位兼容，最快兑现“统一设置处 + 公开头可见”的收益；跨平台模板风险放到最小试点中前置验证；pal/shm 深层路径改造单独隔离 |
| Q6 | 样例与扩展输出 | **交付 `bridge/config_full.example.json`（手工维护、带中文注释）**；`YY_PACK_PRINT` 启动配置快照与对外 `dumpConfigJson` 列为可选增强，不进首期必交付范围 | nlohmann encode 输出标准 JSON，无法生成注释；先保证核心链路稳定，避免扩大首期验证面 |

---

## 1. 现状与事实契约

### 1.1 配置结构体与枚举

| 头文件 | 结构体 | 主要内容与序列化注意事项 |
| --- | --- | --- |
| `libyymw/include/yymw/config.h` | `ChunkedConfig` | 分块开关、`threshold`、`chunk_size` |
| 同上 | `ShmConfig` | 模式/阈值/段大小/协议/设备/fd 通道/uid 校验/池化参数；`custom_provider`、`custom_attacher`（`shared_ptr` 注入点）**不进 JSON 宏声明** |
| 同上 | `DiscoveryConfig` | beacon/lease、`host_id`、metadata、enabled、mcast 组/端口、`unicast_peers`、scope |
| 同上 | `NetConfig`（含内嵌 `LinkMonitorConfig`） | interfaces、tcp_listen、udp/ws、重试/心跳/超时、缓冲、最大帧、`ipc_mode`/`ipc_path`/收发缓冲 |
| 同上 | `RegistryConfig` | enabled、`segment_name`/`segment_dir`、max_nodes、心跳/死亡、退避重试、auto_connect |
| 同上 | `NodeRoleConfig` | system_id、router |
| 同上 | `RelayConfig` | enabled、fanout、direct_fallback、backpressure、队列深度 |
| 同上 | `RouterConfig` | enabled、priority、advertise、control_services、peers |
| 同上 | `HistoryConfig` | patterns、字节/帧数上限、depth、ttl |
| 同上 | `InprocConfig` | enabled、workers、queue_capacity、overflow、pool 参数 |
| 同上 | `Config` | 顶层 **23 个直接成员**（含上述全部子配置与扁平字段） |
| `libyymw/include/yymw/qos.h` | `QosConfig` / `QosOverride` / `QosTopicRule` | `QosTopicRule` 带 `has_reliability` / `has_transport` 位；`QosOverride` 是单次发布覆盖参数，**不进配置文件、不包宏** |
| `libyymw/include/yymw/acl.h` | `AclConfig` | 节点/CIDR/topic 三维 allow/deny 列表 |

参与字符串化的 **5 个枚举**（`libyymw/include/yymw/types.h`）：

- `Reliability`：`reliable` / `best_effort`，兼容 `besteffort`。
- `HistoryKind`：`keep_last` / `keep_all`，兼容 `keeplast` / `keepall`。
- `TransportKind`：`tcp` / `udp` / `mcast`（=`multicast`）/ `bcast`（=`broadcast`）/ `ipc` / `ws`（=`websocket`）/ `shm`。
- `ShmMode`：`auto` / `external` / `disabled`。
- `ShmAllocMode`：`oneshot` / `pooled`。

另有 **4 个受校验普通字符串字段**：`discovery.scope`（all/local）、`relay.fanout`（shm/copy）、`relay.backpressure`（block/drop_oldest/drop_newest）、`inproc.overflow`（drop_oldest/drop_newest）。

### 1.2 `loadConfigFile` 的既有契约（迁移必须保持）

公开入口：[`yymw::loadConfigFile(path, Config& out, std::string* err)`](../libyymw/include/yymw/config_loader.h)，实现位于 [`config_loader.cpp`](../libyymw/src/mw/config_loader.cpp)。

必须保持的语义：

1. **merge 语义**：JSON 中缺失的字段保留调用方预置的 `out` 值（含嵌套字段；测试会用预置 `registry.auto_connect=false` 做并行隔离）。
2. **未知键忽略**。
3. **类型不匹配字段容错**：旧解析器逐字段跳过类型错误的值；迁移后由 P1 隔离承担（粒度为“段/根字段”，详见 §3.3）。
4. **多形态磁盘 schema 并存**：旧扁平根键（`uuid`、`connect_endpoint`、`reliability` 等）与分组键（`node{}`、`transport{}`）并存，**分组键优先于旧扁平键**。
5. **`qos` 嵌套映射**：磁盘 `qos: { "default": {...}, "topics": [...] }` 映射到 `Config.qos_default` / `Config.qos_topics`（成员名不同构，必须适配）。
6. **`schema_version`**：缺省视为 1；大于当前支持上限（1）直接返回 false。
7. **非法枚举/受控字符串策略**：`reliability`/`history`/`transport` 等枚举非法值静默忽略（保留目标字段当前值）；4 个受控字符串非法值打 `YYMW_LOG_WARNING` 并按旧逻辑回退/忽略（以 `test_config_ext.cpp` 断言为准）。
8. **致命错误返回 false + err**：文件不存在/打不开、JSON 语法错误、`schema_version` 超限。

调用点与回归基线：

- [`middleware.cpp`](../libyymw/src/mw/middleware.cpp#L110-L120)：`Middleware::initialize(config_file)` 加载失败直接返回 false。
- [`apps/yymw-router/main.cpp`](../apps/yymw-router/main.cpp)：daemon 与 query 两处，加载失败时打印告警并以默认配置继续。
- [`demo/config_demo.cpp`](../demo/config_demo.cpp)：带注释 JSON 与 merge 断言。
- 测试：`catch_test/test_config_ext.cpp`（5 个用例）、`test_json_merge.cpp`（注释/merge/空对象/文件缺失）、`test_inproc_bus.cpp:173`；现有用例中**没有“字段类型错误”用例**。
- 真实混合 schema 样例：[`bridge/router_linux.json`](../bridge/router_linux.json)、`bridge/node_android.json`、`bridge/node_win.json`（`node{}` 与顶层扁平 `connect_endpoint` 混用）。

### 1.3 环境变量全量盘点

#### 1.3.1 库运行时环境变量（6 个）

| # | 变量名 | 当前读取位置 | 用途与取值 | 现行优先级/特殊语义 |
| --- | --- | --- | --- | --- |
| 1 | `YYMW_LOG` | `src/backend/core/common.h:155`（`logLevel()` 内 static 一次性引导） | 日志级别：**未设置或空串 → Error**；显式 `0` → None（全关）；1 → Warning；2 → Info；≥3 → Debug | 环境变量只做首次引导；运行期以 `yymw::setLogLevel()` 为准。**“未设置”与“=0”必须区分**。**当前 `Config` 没有对应日志字段** |
| 2 | `YYMW_HOST_ID` | `src/backend/core/common.cpp:31`（`resolveHostId`） | 共享内存域 / 主机 ID 覆盖 | 显式 `DiscoveryConfig.host_id` > **环境变量** > `/proc/sys/kernel/random/boot_id` > `/etc/machine-id` > `/var/lib/dbus/machine-id` > Windows MachineGuid > 随机 `host-xxxxxxxx` |
| 3 | `YYMW_REGISTRY_DIR` | `src/backend/core/shm_global_registry.cpp:116`；`src/pal/pal_socket.cpp:591` | ① Android 注册表普通文件段目录；② pal 孤儿 socket 扫描候选目录之一 | 注册表目录：`RegistryConfig.segment_dir` > **环境变量** > `/data/local/tmp`。非 Android POSIX 走 `shm_open` 忽略目录；pal 扫描中作为第 4 候选目录 |
| 4 | `YYMW_IPC_DIR` | `src/pal/pal_socket.cpp:581、709` | UDS 目录：① 孤儿 socket 清理候选目录；② QNX/文件路径形态绑定时的目录（再回退 `/tmp`） | **Linux/Android 默认抽象命名空间套接字（`@` 前缀）刻意无视此变量**；仅 QNX/文件路径形态生效。`NetConfig.ipc_path` 是完整路径，语义不同 |
| 5 | `YYMW_ENABLE_QNX_TYPED_MEM` | `src/shm/common/registry.cpp:165` | QNX typed memory provider 开关：非空且首字符非 `0` 即启用 | 仅 QNX 编译（`YYMW_HAS_QNX_TYPED_SHM`）；纯环境变量，当前无 Config 字段 |
| 6 | `YYMW_QNX_TYPED_MEM_PATH` | `src/shm/common/registry.cpp:171` | QNX typed memory 设备路径，默认 `/dev/mem/ram/contig-64M` | 同上 |

#### 1.3.2 测试、demo 与打包期变量（不混入库运行时契约）

- `YYMW_REGISTRY_DIR` 同时被 `catch_test/test_registry_corruption.cpp:54` 用于定位并破坏注册表文件做恢复测试——**收口后必须继续可用**。
- `RVD_FANOUT`（`demo/router_video_demo.cpp:193`）：demo 进程扇出模式旋钮，非库 API。在元数据表中标注 `scope="demo"`（或不进入库变量过滤结果），后续也可改为 demo 自有 `--fanout` 参数。
- 打包/构建期变量：`ANDROID_NDK`、`ANDROID_PLATFORM`、`HQX_TOOLCHAIN_PATH`（`scripts/package.sh`），不属于运行时库环境变量。
- 文档现状：`config.h` 第 146、220-234、255-263 行附近已注释 `host_id`/`ipc_path`/`segment_dir` 优先级，`scripts/pkg/USAGE.md:179` 也记录了 `YYMW_IPC_DIR`，但缺少全量清单与自省/统一应用接口。

### 1.4 其它参数入口（不在本期强行合并）

- `ShmGlobalRegistry::Options`（`shm_global_registry.h:95`）：由 `core_backend.cpp:854` 从 `Config.registry` 填充，是“Config → 深层组件”既有管道样板，第四期深层旋钮下沉可复用该模式。
- `yyshm::ProviderConfig`（`yyshm/provider.h:28`）：由 `ShmConfig` 映射；QNX typed memory 参数可沿此管道下发。
- `QosOverride`：单次发布覆盖，带 `has_*` 显式置位语义，不包装 JSON 宏。
- 命令行参数：仅 `yymw-router`（`--config/--once/--stats/...`）与各 demo 自行解析，无统一 CLI 框架，**本期不并入**。

---

## 2. yypack 能力与已实测确认的语义

### 2.1 集成形态与头依赖

- yypack 位于 `yytools/libyytools/include/yy/`（`yypack_json.h`、`yypack/` 目录等），全模板/宏实现，**无 .cpp、无链接依赖**，基线 C++17。
- JSON 头链：`yy/yypack_json.h` → `yy/yypack/yypack_json_pack.h` → encoder/decoder → `yy/YJson.h` → `nlohmann/json.hpp`（位于 `yytools/third_party/nlohmann/nlohmann/json.hpp`，v3.11.3，MIT）。
- `yy::json` 即 `nlohmann::json` 别名。需要两个 include 根：
  - `3rdpart/yytools/libyytools/include`
  - `3rdpart/yytools/third_party/nlohmann`
- **不要 `add_subdirectory(yytools)`**：那会拉入整个 yytools 库、demo、测试和第三方目标。
- QNX 交叉编译需要沿用现有 `-include qnx_gpp_fix.h`；Android NDK 默认开启异常与 RTTI，yymw 未禁用二者。

### 2.2 宏与自定义 codec 规则

- `YY_PACK_JSON` 必须在**全局命名空间**调用，类型写全限定名（如 `::yymw::Config`）。每个类型只声明一次。
- JSON 族宏内成员用分组语法：`O(m1, m2, ...)` 声明普通成员，`C(prefix, F(0), member)` 声明自定义 codec 成员（`prefix` 对应 `prefix_decode` / `prefix_encode`）。
- 基础展开成员上限为 **30**。当前 `Config` 23 个、`ShmConfig` 参与 JSON 的 20 个均未超限；未来继续增长时按当期 yypack 文档的 `O(...)` 分组方式拆分检查，不沿用旧版其它宏族的 MEMBER 宏叫法。
- **允许只声明部分成员**（官方指南明确支持），未声明成员不参与 JSON。因此：
  - `ShmConfig.custom_provider/custom_attacher` 直接不列出；
  - `QosTopicRule.has_reliability/has_transport` 直接不列出（详见 §2.4）。
- 自定义 codec 放在 **`namespace yypack`** 中（与探针及宏展开后的非限定查找一致），写成 **Owner 模板**即可一对函数服务多个宿主结构体：

```cpp
// 在 namespace yypack 中：
// 解码：de.decode(name, tmp, ext) 返回 true 表示键存在且已读入 tmp；
//       返回 false 表示键不存在；类型不符（如数字给字符串）会抛异常。
template <class Decoder, class Owner>
bool reliability_decode(Decoder& de, Owner& self, const char* name,
                        ::yymw::Reliability& value, const Extend* ext) {
    std::string raw;
    if (!de.decode(name, raw, ext)) return false;  // 键缺失：保留原值与 has_ 位

    ::yymw::Reliability parsed;
    if (raw == "reliable") {
        parsed = ::yymw::Reliability::Reliable;
    } else if (raw == "best_effort" || raw == "besteffort") {
        parsed = ::yymw::Reliability::BestEffort;
    } else {
        // 非法枚举：框架会吞掉 false 返回值并继续解码，不会自动中止；
        // 在此处显式保持 value 原值（回退/告警策略与旧契约一致）。
        return false;
    }
    value = parsed;
    return true;
}

template <class Encoder, class Owner>
bool reliability_encode(Encoder& en, const Owner& self, const char* name,
                        const ::yymw::Reliability& value, const Extend* ext) {
    // 必须构造 std::string，不能直接传 const char*（会触发指针静态断言失败）
    std::string s = (value == ::yymw::Reliability::Reliable) ? "reliable" : "best_effort";
    return en.encode(name, s, ext);
}

// 对应声明示例（全局命名空间）：
// YY_PACK_JSON(::yymw::QosTopicRule,
//              O(pattern, transport_endpoint),
//              C(reliability, F(0), reliability),
//              C(transport, F(0), transport))
```

### 2.3 跨平台与行为探针结论

探针文件（临时目录，未污染仓库）：`/tmp/yypack_spike.cpp`、`/tmp/yypack_spike2..6.cpp`。

| 验证项 | 结论 |
| --- | --- |
| Linux g++ 13.3 `-std=c++17` 编译+链接+运行 | ✅ PASS；小探针 TU 全量编译约 5.4s（含 nlohmann 模板与链接） |
| QNX 7.1 q++ GCC 8.3 aarch64（`-Vgcc_ntoaarch64le_gpp -include qnx_gpp_fix.h -std=c++17 -c`） | ✅ 独立 TU 编译通过（2.57 MB 带 `-g` .o）；**完整 yymw 库链接未验证** |
| Android NDK r27d `aarch64-linux-android28-clang++ -std=c++17` | ✅ 独立 TU 编译通过（2.10 MB 带 `-g` .o） |
| 一层/二层嵌套 merge、未知键忽略、结构体数组 `vector<QosTopicRule>` 解码 | ✅ 通过 |
| 自定义 codec 包装字符串枚举 | ✅ 通过；encode 侧必须传 `std::string` |
| 带 `//` 注释的 JSON | ⚠️ yypack 便捷入口不支持；需自行 `nlohmann::json::parse(text, nullptr, true, /*ignore_comments=*/true)` 后调 `JsonDecoder::decode(const yy::json&, T&)` |
| 字段类型错误（如整数给字符串） | ⚠️ 抛 `std::exception`，`what()` 带路径（如 `not integer. (path:discovery.link_monitor.interval_ms)`），并**中止当前 decode 调用** |
| 整个段不是 object（如 `"discovery": "not-an-object"`） | ⚠️ 抛 `not object. (path:discovery)`，不是静默忽略（旧解析器静默忽略） |
| 非法枚举且 codec 返回 false | ⚠️ 框架忽略返回值并继续解码，字段保持原值，**不抛异常** |
| 数组解码实现 | ⚠️ `decode_vector` 使用 `val.resize(n)` 后逐元素解码，**不是 `clear() + push_back()`** |

### 2.4 四条必须写进实施规范的硬约束

1. **注释解析重载陷阱**：只能用 `JsonDecoder::decode(const yy::json&, T&)`。`decode(const std::string&, T&)` 与 `decode_file(...)` 内部走 `yy::jsonParse` → `json::parse(text)`，默认 `ignore_comments=false`，会让带注释配置全部失败。
2. **`has_*` 位不进宏声明，由 codec 经 `self` 置位**：
   - `C(...)` 的 decode 回调第二参数 `self` 是宿主对象引用（如 `QosTopicRule&`），可在“键存在且值合法”时写 `self.has_reliability = true;`。
   - 若把 `has_reliability` 写进 `O(...)`，encode 会输出 `"has_reliability": true`，**污染磁盘 schema**；不列出后，用户手写该键也会被当作未知键忽略（与旧 schema 一致）。
   - 非法枚举必须**先校验、再置位**，不能先置位再返回 false。
   - **`QosConfig` 没有 `has_reliability`/`has_transport` 成员，而 `QosTopicRule` 有**：不要在同一个通用模板里无条件写 `self.has_reliability`（实例化到 `QosConfig` 会编译失败）。实现时用共享的枚举字符串转换函数，再提供薄封装前缀：普通 `reliability_decode`（只写 `value`）与 `topic_reliability_decode`（额外写 `self.has_reliability`）；`transport` 同理。也可以用 C++17 `if constexpr` 检测宿主是否有该成员。
3. **数组先清空再解码**：`decode_vector` 的 `resize(n)` 对 `vector<string>` 会逐项覆盖（结果等价替换），但对 `vector<QosTopicRule>` 这类含可选字段的结构体数组，会从预置元素拷贝残留字段（例如预置元素 `depth=99` 而 JSON 只写 `pattern`，`depth` 会变成 99 而不是默认 0）。因此，当 JSON 中出现对应数组键时，必须在解码副本上先 `clear()` 再 decode（尤其 `qos_topics`）。
4. **整对象一次 decode 不满足 P1 隔离**：整块 `decode(doc, cfg)` 抛异常时，**异常发生前已解码的成员已经写入 `cfg`**，中止范围由 `Config` 的成员声明顺序决定（不是 JSON 书写顺序）。`net` 出错会连带丢掉声明在其后的多个 section，根级扁平字段也会被牵连。因此禁止用整块 decode 冒充 P1。

### 2.5 可复用的额外能力（本期非必选）

同一批宏声明未来可扩展 `YY_PACK_TEXT`（多行文本/代码声明）、`YY_PACK_PRINT`（`operator<<` 快照）、`YY_PACK_BUFFER`/`YY_PACK_STREAM`（二进制序列化），JSON 头族也可支撑 TOML（依赖 yytools vendored toml++）。这些各族宏相互独立、需分别声明，不在首期交付范围内强绑。

---

## 3. 目标架构设计

### 3.1 依赖引入与 CMake

采用方案 A（完整 submodule）：

- 放置路径：`3rdpart/yytools`；固定 commit；`.gitmodules` 中 `url = ../yytools`。
- 本地初始化可先用本地路径 `/mnt/hdd_data/05-git/yytools` 执行 `git submodule add`，再将 `.gitmodules` URL 改为 `../yytools` 并执行 `git submodule sync`，最后把子模块 checkout 固定到选定 commit。
- 根 CMake 或 `libyymw/CMakeLists.txt` 在 configure 期检查 `3rdpart/yytools/libyytools/include/yy/yypack_json.h` 是否存在；不存在时 `FATAL_ERROR` 并给出明确命令 `git submodule update --init --recursive`。

`libyymw/CMakeLists.txt` 改动形态：

```cmake
target_include_directories(yymw PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../3rdpart/yytools/libyytools/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../3rdpart/yytools/third_party/nlohmann)
```

shared/static 双模式构建共用同一个 `yymw` target，include 目录对两种形态同时生效。

### 3.2 宏封装位置

- 全部 `YY_PACK_JSON` 声明与 5 类枚举/自定义字段 codec 集中在库内部：
  - 推荐独立内部头 `libyymw/src/mw/config_codec.h`（被 `config_loader.cpp` 唯一包含），或直接写在 `config_loader.cpp`；
  - 自定义 codec 放 `namespace yypack`，宏在全局命名空间调用，类型写 `::yymw::Xxx`。
- 公开 `config.h` 只新增必要的普通 C++ 配置字段（第四期），**不 include `yy/` 或 `nlohmann/`**。
- 不包装 `QosOverride`，不声明 `ShmConfig` 的两个 `shared_ptr` 成员，不声明任何 `has_*` 位。
- 外部若未来需要“导出当前配置/生成样例”，在库内通过 yypack encode 后做磁盘 schema 反映射（见 §3.3.4），新增 `dumpConfigJson` / `saveConfigFile` 等 C++ API，不把 yypack 类型暴露到公开头。

### 3.3 新配置加载链路（P1 修正版）

#### 3.3.1 总体流程

```
JSON 文件（允许 // 与 /* */ 注释）
   │  ① 读文件（保留 cannot-open 语义与 err 文案）
   ▼
nlohmann::json::parse(text, nullptr, true, /*ignore_comments=*/true)
   │  ② JSON 语法错误 → 返回 false + err
   ▼
schema_version 校验（缺省=1，>1 → 返回 false + err）
   ▼
normalizeLegacySchema(doc)          ← 手写兼容层（约 150~250 行）
   │  · 旧扁平根键 → 规范位置（目标已存在则不覆盖，保证分组优先）
   │  · node{} / transport{} 别名 → 对应规范键
   │  · qos{default,topics} → 内部规范化键 qos_default / qos_topics
   │  · 受控字符串/枚举非法值预检：按旧契约告警+回退或静默忽略（见下）
   ▼
P1 分段/分字段隔离 decode（每个单元独立 try/catch + 副本解码成功后提交）
   │  · 命名 section 子对象逐个解码到 cfg.<section>
   │  · qos_default / qos_topics 分别解码
   │  · 根级约 10 个扁平标量/字符串字段逐个单独解码
   │  · 单单元失败：仅丢弃该单元本次修改，收集 warning 并 YYMW_LOG_WARNING，继续其它单元
   ▼
postValidate(cfg)（可选数值范围/联动约束增强）
   ▼
applyEnvironment(cfg, EnvApplyMode::FillMissing)   ← 第一期提供后接入
   ▼
返回 true（err 仅保留致命错误语义；非致命 warnings 走日志/内部收集）
```

**`err` 出参约定**：文件不存在、JSON 语法错误、`schema_version` 超限仍返回 `false` 并写 `err`；P1 容忍的字段/段错误返回 `true`，`err` 不写入致命错误（避免调用方误判为加载失败），告警统一通过 `YYMW_LOG_WARNING` 输出，测试通过日志捕获或内部 warning 收集器断言。公开 `loadConfigFile` 签名不变。

#### 3.3.2 `normalizeLegacySchema` 处理内容

核对全部 73 个 JSON 键与 `Config` 23 个成员后，好消息是：**除 `qos` 段外，各分组 section 名与 `Config` 子配置成员名一一对应**（`acl`/`registry`/`node_role`/`relay`/`router`/`history`/`inproc`/`net`/`shm`/`discovery`/`chunked`），不需要逐 section 改名。规范化层只需处理：

1. 旧扁平根键 → 规范位置：仅当规范键不存在时填入，保证 `node{}`、`transport{}` 等分组键优先。
2. `node{}` → `node_name` / `discovery.host_id` / `discovery.metadata` / `reliability` 等既有目标（与现行 `config_loader.cpp` 的 `applyNode` 映射保持一致）。
3. `transport{}` → `connect_endpoint` / `listen_endpoint` / `multicast_interface` / `connect_retry_ms` 及现有 rpc 端点目标（逐项对照现行 `applyTransport` 保留）。
4. `qos: { "default": ..., "topics": [...] }` → 内部规范化文档的顶层 `qos_default` 与 `qos_topics`，便于按 `Config` 成员名分别解码。
5. 非法枚举与 4 个受控字符串的值域预检：按 §1.2 第 7 条旧策略提前过滤（非法枚举直接从规范化 JSON 中移除该键以保留预置值；受控字符串打 WARNING 后按旧逻辑处理），不要依赖 codec 返回 false 来中止或回退。

#### 3.3.3 P1 解码单元与“副本提交”实现要点

P1 解码单元包括：

- 13 个配置段/子配置单元：11 个同名嵌套 section（`chunked`、`shm`、`discovery`、`net`、`registry`、`acl`、`node_role`、`relay`、`router`、`history`、`inproc`）加上规范化拆分出的 `qos_default`、`qos_topics`；
- 10 个根级扁平标量/字符串成员：逐个作为独立单元解码，不能用整块 `decode(doc, cfg)` 顺带完成（13 + 10 = `Config` 的 23 个直接成员）。

**真正的段级隔离必须解码到副本，成功后再提交**。直接 `de.decode(doc.at("net"), cfg.net)` 在段内第 3 个字段抛异常时，前 2 个字段已经写进 `cfg.net`，并不是“整段跳过”。

参考实现骨架（内部辅助函数；数组单元使用全新容器避免 `resize` 复用旧元素）：

```cpp
// 对 section 子对象：传 obj.at(key)，不传整个 obj
// 传整个 doc 给子结构体 decoder 时，decoder 会在根层找子结构体的字段名而全部找不到，导致静默不生效。
template <typename T>
bool decodeUnitAtomic(const yy::json& obj, const char* key, T& target,
                      std::vector<std::string>& warnings) {
    if (!obj.is_object() || !obj.contains(key)) return true;  // 缺失：保留预置值
    try {
        T tmp = target;  // 保留未在 JSON 中出现的字段预置值；shared_ptr 浅拷贝安全
        yypack::JsonDecoder decoder;
        decoder.decode(obj.at(key), tmp);  // 使用 yy::json 重载；此 doc 已完成注释解析
        target = std::move(tmp);           // 仅完整解码成功才整体提交
        return true;
    } catch (const std::exception& e) {
        warnings.emplace_back(std::string(key) + ": " + e.what());
        return false;
    }
}

template <typename ArrayT>
bool decodeArrayUnitAtomic(const yy::json& obj, const char* key, ArrayT& target,
                           std::vector<std::string>& warnings) {
    if (!obj.is_object() || !obj.contains(key)) return true;
    try {
        ArrayT tmp;  // 全新空数组：JSON 出现即整体替换，杜绝预置元素字段渗漏
        yypack::JsonDecoder decoder;
        decoder.decode(obj.at(key), tmp);
        target = std::move(tmp);
        return true;
    } catch (const std::exception& e) {
        warnings.emplace_back(std::string(key) + ": " + e.what());
        return false;
    }
}

// 用法：
// decodeUnitAtomic(normalizedDoc, "net", cfg.net, warnings);
// decodeUnitAtomic(normalizedDoc, "uuid", cfg.uuid, warnings);  // 10 个根字段同理
// decodeArrayUnitAtomic(normalizedDoc, "qos_topics", cfg.qos_topics, warnings);
// 对 section 内嵌套数组（如 discovery.unicast_peers）：vector<string> 由 resize 逐项覆盖，
// 结果等价整体替换；若未来出现“段内嵌套结构体数组”，同样需先 clear 副本中的该成员再 decode。
```

异常消息 `what()` 自带内部路径；若使用规范化后的内部键（如 `qos_default`），对外 warning 文案可替换回磁盘键路径（如 `qos.default`），便于现场定位。

#### 3.3.4 磁盘 schema 稳定性与反向导出（round-trip 口径）

- 宏声明里只有真实配置成员，所以 yypack encode **不会**产生 `has_reliability`、`custom_provider`、`custom_attacher`。
- 但由于内部规范化把 `qos.default` 改名为 `qos_default`，直接把 `Config` 宏 encode 出来的 JSON 仍是“内部规范形”，包含 `qos_default`/`qos_topics` 而非磁盘 `qos.default`/`qos.topics`。若未来提供对外 `dumpConfigJson()` / `saveConfigFile()`，必须在 encode 后执行 `normalize` 的**逆变换 `toDiskSchema(json)`**（把 `qos_default`/`qos_topics` 折回 `qos.default`/`qos.topics`），输出真正的磁盘 schema。
- round-trip 验收口径：
  1. 对 `bridge/` 三个真实文件分别加载原文件与导出文件，断言得到的 `Config` 语义等价；
  2. 对**规范化后的规范 JSON**比较往返键集合一致（旧扁平别名折叠后不要求原始未规范化键集合逐字相等）；
  3. 断言导出 JSON 任意层级都不含 `has_*`、`custom_provider`、`custom_attacher`。

### 3.4 环境变量统一设计

#### 3.4.1 新增公开头 `include/yymw/environment.h`

```cpp
#include <vector>
#include "yymw/config.h"   // Config；YYMW_API 沿用项目公开头的导出头文件

namespace yymw {

// 环境变量元数据（公开头中写全中文 Doxygen 说明）
struct EnvironmentVariableInfo {
    const char* name;           // 如 "YYMW_REGISTRY_DIR"
    const char* config_path;    // 对应 Config 字段路径，如 "registry.segment_dir"；无则 ""
    const char* type;           // "string" / "int(0..N)" / "bool" / "path"
    const char* default_value;  // 编译期默认或取值说明
    const char* platforms;      // "ALL" / "Android,Linux" / "QNX"
    const char* scope;          // "library" / "demo"（测试复用变量不重复建行）
    const char* precedence;     // 优先级链简述
    const char* description;    // 用途、取值、历史注意事项
};

// 全量权威清单（库运行时变量 + 明确标注 scope 的 demo 旋钮）
YYMW_API const std::vector<EnvironmentVariableInfo>& environmentVariables();

enum class EnvApplyMode {
    FillMissing,  // 仅填 Config 中未显式设置的字段（默认，兼容现行优先级）
    Override      // 环境变量覆盖文件值（仅显式调用时启用）
};

// 按统一优先级把环境变量应用到 Config；warnings 收集非法值等告警
YYMW_API bool applyEnvironment(Config& cfg,
                               EnvApplyMode mode = EnvApplyMode::FillMissing,
                               std::vector<std::string>* warnings = nullptr);

}  // namespace yymw
```

实现要求：

- 用 **`YYMW_ENV_TABLE(X)` X-macro 表**作为唯一数据源，同时生成 `environmentVariables()` 与 `applyEnvironment` 的分支/映射元数据，避免清单和代码再次漂移。
- 每条变量的 Doxygen 注释写明取值、平台差异、默认值和优先级链；公开头本身即可作为全库环境变量文档。
- 优先级模型：
  - `FillMissing`（默认）：**C++ 显式赋值（含调用方预置非空值）/ JSON 文件 > 环境变量 > 编译默认或 OS 探测**。
  - `Override`（仅显式传入）：环境变量覆盖 JSON 与默认字段，但 `setLogLevel()` 等运行期显式 API 仍在之后调用时最高优先。
- 配置加载链中，`loadConfigFile` 在 JSON merge 完成后调用 `applyEnvironment(cfg, EnvApplyMode::FillMissing, &warnings)`。纯 C++ `Config` 初始化路径保留现有深层 getenv fallback 不变，保证不调用 `loadConfigFile` 的用户行为也逐位不变。

#### 3.4.2 6 个变量的分阶段落位方案

> **事实修正**：`YYMW_LOG` 当前**没有**现成 `Config` 字段（早期资料把它与 `host_id`、`segment_dir` 一起称为已有字段是不准确的，只有后两者直接复用现有字段）。

| 环境变量 | 第一期落位 | 第四期深化（可选/独立验收） |
| --- | --- | --- |
| `YYMW_HOST_ID` | 进元数据表；`applyEnvironment` 在 `discovery.host_id` 为空（FillMissing）或 Override 时写入。`resolveHostId` 保留 boot_id/machine-id/MachineGuid/随机后缀等 OS 兜底链（OS 探测不塞进 Config） | 无需再改，保持深层 `resolveHostId` 读取顺序兼容 |
| `YYMW_REGISTRY_DIR` | 进元数据表；`applyEnvironment` 在 `registry.segment_dir` 为空（FillMissing）时填入。`shm_global_registry.cpp` 与 `pal_socket.cpp` 原 getenv **保留为最终 fallback** | 无需再改；确保损坏恢复测试在仅设环境变量、不设 `segment_dir` 时仍走原路径 |
| `YYMW_LOG` | **只进元数据表**（`config_path` 暂标 `""` 或预留 `"log.level"`）；`common.h:155` 早期 getenv 一次性引导**原样保留**（未设置/空串=Error、显式 `0`=None） | 新增 `LogConfig { LogLevel level; ... } log` 并映射到 `cfg.log`；若 FillMissing 需区分“用户显式写了 level=Error”与“默认 Error”，应配 `has_level` 或仅在明确模式下覆盖。`setLogLevel()` 运行期调用仍为最高优先级 |
| `YYMW_IPC_DIR` | 进元数据表（注明平台与抽象命名空间例外）；`pal_socket.cpp` 原 getenv 逻辑不动 | 新增 `NetConfig.ipc_dir`（区别于完整路径 `ipc_path`）。解析链：显式 `ipc_path`（`@`/绝对路径）> `ipc_dir` > `YYMW_IPC_DIR` > 平台默认。用进程级 `RuntimePaths` 小单例把 CoreBackend 解析结果传给无 Config 上下文的 pal（含 `std::call_once` 的 `cleanupOrphanSockFiles`），pal 未拿到单例值时仍回退 getenv；Linux/Android 抽象套接字忽略目录行为不变 |
| `YYMW_ENABLE_QNX_TYPED_MEM` | 进元数据表；`src/shm/common/registry.cpp` getenv 不动 | 新增 `ShmConfig.qnx_typed_memory { bool enabled=false; std::string device_path; }`，沿 `ShmConfig → ProviderConfig` 管道传入 provider 注册工厂，getenv 保留 fallback；新字段同步加入 `ShmConfig` 宏列表 |
| `YYMW_QNX_TYPED_MEM_PATH` | 同上，元数据默认路径注明 `/dev/mem/ram/contig-64M` | 同上，写入 `device_path` |

**为什么 `YYMW_LOG` 早期 getenv 不能删**：`loadConfigFile` 解析过程中就会发 `YYMW_LOG_WARNING`，早于 `Middleware::initialize` 应用 `Config.log`，若只从 `Config.log` 读级别会产生先有鸡还是先有蛋的问题，导致加载期告警被静默或形成循环依赖。

#### 3.4.3 不纳入库 Config 的变量

- `RVD_FANOUT`：以 `scope="demo"` 列入元数据或在 demo 文档单独列出，`applyEnvironment` 不处理它；也可后续改为 `router_video_demo --fanout`。
- 打包期 `ANDROID_NDK`、`ANDROID_PLATFORM`、`HQX_TOOLCHAIN_PATH`：只写进构建/打包文档，不进 `environmentVariables()`。

---

## 4. 完整风险与问题清单

| 编号 | 风险/问题 | 影响 | 应对与本文落点 |
| --- | --- | --- | --- |
| R1 | yypack 字符串便捷 API 不解析注释（`ignore_comments=false`） | 带注释配置、`test_json_merge`、`config_demo` 解析失败 | 强制自行 `nlohmann::json::parse(..., true, true)`，只调 `decode(const yy::json&, T&)`（§2.4-1） |
| R2 | 类型错误与非 object 段抛异常并中止当前 decode；整块 decode 部分写入且连带丢后续段 | 行为与旧“逐字段静默忽略”不同；P0 可致 `Middleware::initialize` 失败 | 采用 P1 + 子对象 `doc.at` + **副本解码成功后提交** + 根字段独立解码（§3.3.3） |
| R3 | 自定义 codec 返回 false 被框架吞掉，不中止也不回退 | 非法枚举值若先写 `value` 再返回 false 会误改配置 | codec 内先解析到临时变量校验，成功才赋 `value`/置 `has_*`；受控字符串在规范化层预检（§2.2、§2.4） |
| R4 | 磁盘 schema 与 `Config` 不同构（旧扁平键、`node{}`、`transport{}`、`qos{}`） | 只写宏无法兼容既有文件 | 保留 150~250 行 `normalizeLegacySchema`，以 3 个 bridge JSON 与现有测试为基线（§3.3.2） |
| R5 | `has_*` 若写入宏会污染 JSON；手写得当与否影响语义 | 输出磁盘出现非标准键或非法值误置 `has_` | `has_*` 不进 `O(...)`，由 Owner 模板 codec 经 `self` 在合法时置位；round-trip 加键集合断言（§2.4、§3.3.4） |
| R6 | `decode_vector` 用 `resize` 导致结构体数组预置字段渗漏 | `qos_topics` 预置 `depth` 渗进新规则 | 数组键存在时在解码副本上先 `clear()`；新增专门回归测试（§2.4-3） |
| R7 | 宏约束：全局命名空间、全限定名、单类型一次声明、30 成员上限、encode 禁 `const char*` | 编译失败或声明遗漏 | 按 §2.2 模板规范写；当前 23/20 成员未超限，新增字段注意上限；宏内成员顺序保持与阅读顺序一致便于 review |
| R8 | nlohmann 重型模板头编译与体积开销（探针小 TU 编译约 5.4s） | 构建时间、`.o`/静态库体积增加 | 严格 PRIVATE 且只被一个 TU 包含；记录 Release 实测变化；不进安装头与 `yymwConfig.cmake` |
| R9 | submodule 流程成本：需 `--recursive` 或 `submodule update --init`；gitee tag 自动 zip/tar 不含子模块 | 新机器/CI 直接构建报缺头文件；源码归档不可直接编译 | CMake configure 期显式检查并给出初始化命令；README/CI/`test.sh`/`package.sh` 前置自检；发布统一走 `package.sh` 或附带 yytools 头快照 |
| R10 | yytools/yypack 演进快（2026-12-21 有不兼容宏重构） | 跟随 master 可能突发编译失败 | submodule 固定 commit；升级作为独立改动跑全平台门禁；MANIFEST 记录子模块 commit |
| R11 | 第三方许可合规：nlohmann MIT、yypack 源自 xpack（Apache-2.0）、yytools LICENSE | 二进制/源码发行合规风险 | submodule 原样保留 LICENSE；发行包 `dist/yymw/third_party/NOTICE` 汇总版权声明与许可证 |
| R12 | QNX 只验证了独立 TU 编译，未验证完整库链接与真机 | GCC 8.3 + `qnx_gpp_fix.h` 下重型模板/stdlib 链接未知 | 以现有 `build-qnx` 完整编译（含链接）作为硬门禁；无 QNX 设备则明确记录“仅编译验证” |
| R13 | Android 真机回归依赖 `YYMW_REGISTRY_DIR`、`/data/local/tmp` 与注册表故障恢复流程 | 优先级或路径语义改动会破坏已验证工作流 | 默认 `FillMissing`、保留深层 getenv fallback、不改变非文件初始化路径；adb 真机复测且不重启设备 |
| R14 | `YYMW_LOG` 引导早于 Config 加载 | 若删早期 getenv 会导致加载期告警丢失 | `common.h` 一次性引导保留；`Config.log`（若加）只负责后续统一与可观测（§3.4.2） |
| R15 | pal `cleanupOrphanSockFiles` 为无参 `call_once` 全局函数，无 Config 上下文 | 改签名波及 ipc_transport/fd_channel 等稳定模块 | 第四期用 `RuntimePaths` 小单例 + getenv 兜底；第一期不动 pal 代码（§3.4.2） |
| R16 | 安装包泄漏或下游依赖变化（`dist/yymw/include` 出现 `yy/`、`nlohmann/`） | 下游编译被迫引入 nlohmann，CMake 包配置复杂化 | 坚持宏库内部化；验收 `dist` 头目录与外部示例工程编译（§7） |
| R17 | shared/static 双形态与 Windows/MSVC 宏展开兼容未验证 | `/permissive-` 下宏或预处理器展开报错 | include 加在同一 target；跑 `build-win32`（MSVC `/permissive- /Zc:preprocessor`）或 MinGW 工具链门禁（§7） |
| R18 | 内部规范化键（`qos_default`）若直接 encode 导出会改变磁盘 schema | 导出文件与手写文件形态不一致 | 对外导出（若启用）必须经过 `toDiskSchema` 逆映射（§3.3.4） |
| R19 | 自动 JSON encode 不能输出注释 | 无法自动生成带中文说明的样例文件 | 手工维护 `bridge/config_full.example.json`；结构体注释 + `environment.h` 承担在线文档 |

---

## 5. 四期实施计划（替代原评估的顺序）

| 期次 | 目标与内容 | 依赖/改动面 | 完成判据 |
| --- | --- | --- | --- |
| **第一期：环境变量统一**（不引入 submodule，不动解析器） | 新增 `include/yymw/environment.h` 与实现（元数据表、`environmentVariables()`、`EnvApplyMode`、`applyEnvironment()`）；`YYMW_HOST_ID`/`YYMW_REGISTRY_DIR` 接入 FillMissing；`YYMW_LOG`/`YYMW_IPC_DIR`/QNX 两变量登记入表，早期 getenv 与 pal/shm getenv 全部保留；`loadConfigFile` 末尾（merge 完成后）调用 `applyEnvironment(..., FillMissing)` | 仅 `libyymw` 内部与一个公开头；零新第三方依赖 | 现有 37 个 ctest 全过；新增环境变量清单/优先级/fallback 单测全过；Android `YYMW_REGISTRY_DIR` 相关测试通过 |
| **第二期：submodule 引入与 yypack 最小试点** | 引入 `3rdpart/yytools`（固定 commit、URL `../yytools`）；CMake PRIVATE 两个 include 目录 + 缺 submodule 明确报错；只包装 1~2 个简单结构体（如 `ChunkedConfig`、`DiscoveryConfig`）打通“读文件 → 注释 parse → normalize → P1 子对象副本 decode”全链路；验证三平台编译 | 开始引入 submodule 与 nlohmann 单 TU 编译成本 | Linux 全量测试通过；QNX `build-qnx` 编译链接通过；Android NDK 编译通过；Windows 至少一次工具链试编（提前暴露 MSVC 风险） |
| **第三期：全量 yypack 替换 + P1 + 规范化层** | 补齐 15 个结构体宏声明、5 类枚举 Owner 模板 codec、`has_*` 置位、数组清空；实现完整 `normalizeLegacySchema` 与全部 P1 解码单元；删除自研 `Parser/Json` 和旧 `read*/apply*`；保持 `loadConfigFile` 签名与 `err` 致命错误约定；补齐新单测 | 只改 `config_loader.cpp`（+ 内部 `config_codec.h`）与测试，不改调用点 | §7 全部配置类门禁通过；`config_loader.cpp` 净减约 300~500 行；3 个 bridge 文件加载等价 |
| **第四期：深层旋钮下沉、样例、打包与文档收尾** | 视批准范围新增 `LogConfig`、`NetConfig.ipc_dir`、`ShmConfig.qnx_typed_memory`（含 `has_level` 需求评估、`RuntimePaths` 单例、`ProviderConfig` 映射）并同步进宏列表与 `environment.h`；产出 `bridge/config_full.example.json`；更新 `package.sh` MANIFEST 与 `third_party/NOTICE`、README/USAGE；如批准则加 `dumpConfigJson`/`toDiskSchema` 或 `YY_PACK_PRINT` | 触及 pal/shm/日志深层路径，单独评审与回归 | 深层变量文件/环境/C++ 三源优先级测试通过；打包无头依赖泄漏；完整验证矩阵通过 |

每一期独立成提交、独立跑门禁，不跨期混改。若某期未获批准，前几期的成果也能独立成立（例如第一期本身就是完整可交付的环境变量收口）。

---

## 6. 文件改动清单

### 新增

- `.gitmodules`、`3rdpart/yytools`（第二期，submodule，固定 commit）
- `libyymw/include/yymw/environment.h`（第一期）
- `libyymw/src/mw/environment.cpp`（第一期，文件名以 `libyymw/CMakeLists.txt` 源码组织为准）
- `libyymw/src/mw/config_codec.h`（第二/三期可选，集中放 `YY_PACK_JSON` 与 codec）
- `bridge/config_full.example.json`（第四期，手工维护带中文注释全字段样例）
- `docs/CONFIG_YYPACK_ENV_FINAL.md`（本文档）

### 修改

- `libyymw/CMakeLists.txt`：第一期登记 `environment.cpp`；第二期 PRIVATE 两个 include 目录并加 submodule 存在性检查。
- `libyymw/src/mw/config_loader.cpp`：第一期在 merge 后接 `applyEnvironment(FillMissing)`；第三期整体替换解析器与映射层，保持 `loadConfigFile` 公开签名。
- `libyymw/include/yymw/config.h`：第四期按需新增 `LogConfig`、`NetConfig.ipc_dir`、`ShmConfig.qnx_typed_memory`（全部带中文 Doxygen 注释），**不 include yypack/nlohmann**。
- `libyymw/src/backend/core/common.h` / `common.cpp`：保留 `YYMW_LOG` 早期引导与 `YYMW_HOST_ID` OS 兜底链；如需接 `Config.log` 仅在第四期明确接入。
- `libyymw/src/backend/core/shm_global_registry.cpp`、`src/pal/pal_socket.cpp`、`src/shm/common/registry.cpp`：第一期保持 getenv 不动作为 fallback；第四期按 §3.4.2 改为优先读 Config/`RuntimePaths`/`ProviderConfig` 解析值，getenv 兜底。
- `scripts/package.sh`：MANIFEST 增加 `git submodule status` 与 yytools commit；`dist/yymw` 增加 `third_party/NOTICE`（nlohmann MIT、xpack/yypack Apache-2.0、yytools LICENSE）。
- `scripts/test.sh`（或 CI 配置）、`README.md`、`README.en.md`、`scripts/pkg/USAGE.md`：补充 `git clone --recursive` / `git submodule update --init`、环境变量章节指向 `environment.h`。
- `catch_test/`：新增环境变量清单/优先级用例、yypack 注释/merge/往返/`has_*`/数组清空/P1 隔离/schema 稳定性用例；现有用例不删不改断言契约。

### 明确不改动（前提：坚持库内部宏方案）

- `libyymw/include/yymw/config_loader.h` 公开函数签名；
- `middleware.cpp`、`apps/yymw-router` 的加载调用逻辑（`middleware.cpp` 失败返回 false 的行为不变）；
- 各 demo 加载方式（`RVD_FANOUT` 除文档登记外不动）；
- 现有 `bridge/router_linux.json`、`node_android.json`、`node_win.json`；
- `scripts/pkg/yymwConfig.cmake`、安装头目录布局；
- `QosOverride`。

---

## 7. 验证门禁与验收标准

### 7.1 各平台硬门禁

1. **Linux x86_64**：使用现有 `build-pc` 或 `scripts/test.sh` 全量构建与 ctest，既有 **37/37** 全部通过（含 `test_config_ext`、`test_json_merge`、`test_inproc_bus`、注册表系列），新增用例全部通过。
2. **Android arm64 真机（adb 已连接，不重启设备）**：重编推送后运行 `config_ext`、`test_registry_corruption`、`test_registry_retry_e2e`、chain/relay 等设备用例；重点确认 `YYMW_REGISTRY_DIR` 定位与 `/data/local/tmp` 注册表原地修复流程不变。
3. **QNX aarch64**：`source qnxsdp-env.sh` 后使用现有 `build-qnx` **完整编译并链接通过**（不止独立 TU）；记录无设备运行验证的事实。
4. **Windows**：至少一次 `build-win32`（MSVC `/permissive- /Zc:preprocessor`）或 `cmake/mingw-*.toolchain.cmake` 编译门禁。
5. **打包与下游消费**：按需运行 `scripts/package.sh --platform linux-x64 --platform android-arm64 --platform qnx-aarch64`；检查 `dist/yymw/include` 下**不出现** `yy/`、`nlohmann/`；MANIFEST 有子模块 commit；`third_party/NOTICE` 齐全；用 dist 产物 + 原 `yymwConfig.cmake` 编译一个最小下游程序。
6. **真实配置兼容**：用 `bridge/router_linux.json`、`node_android.json`、`node_win.json` 分别启动 router/节点（PC 与 Android），确认旧混合 schema 全部正确加载且与迁移前 `Config` 结果一致。
7. **动态依赖与体积**：`readelf -d libyymw.so` 确认 DT_NEEDED 无新增（Android 仍只应有 libm/libdl/libc 等既有项）；记录 Release 库体积与编译时间相对基线的变化。

### 7.2 必须新增的测试用例清单

**第一期（环境变量）**

- 元数据表完整性：名称无重复；6 个库变量全部在列且 `config_path`/平台/优先级说明非空；`RVD_FANOUT` 若列入则 `scope="demo"`。
- `applyEnvironment`：`FillMissing` 下非空 `cfg` 字段不被覆盖、空字段被补齐；`Override` 下按预期覆盖。
- `YYMW_REGISTRY_DIR`：未设 `segment_dir` 时环境变量生效，显式设置 `segment_dir` 时环境变量不抢占（与现行优先级一致）。
- `YYMW_LOG` 早期引导：区分“未设置/空串 → Error”与“显式 `0` → None”，不受配置文件加载时机影响。

**第三/四期（yypack 与 P1）**

1. **注释与 merge**：`//`、`/* */` 注释正常解析；缺失字段保留预置值（含二层嵌套）；未知键忽略；分组键优先于旧扁平键；`schema_version` 超限返回 false。
2. **`has_*` 三态**：`reliability` 缺失 → `has_reliability == false`；合法值 → `true`；非法字符串 → `false` 且按契约告警/保留默认值。
3. **容器清空防渗漏**：预置 `cfg.qos_topics` 元素 `depth=99`，加载只含 `pattern` 的数组 JSON，断言结果元素 `depth` 为结构体默认值而非 99；预置数组比新数组长时结果被正确截断；JSON 不含该数组键时预置数组完整保留。
4. **P1 隔离（标量/段内错误 + 段整体非 object）**：
   - `net` 中 `port` 给字符串时：`net` 段原有预置值**整体不变**（验证副本提交原子性），`discovery`/`qos`/`registry` 以及 `net` 之后才声明的段全部正常生效，`loadConfigFile` 返回 true，warnings/日志非空且错误文本带路径；
   - `"discovery": "not-an-object"`：`discovery` 保持预置值，其它段照常生效，返回 true。
5. **5 类枚举与别名**：合法值、历史别名（`besteffort`/`keeplast`/`multicast`/`websocket` 等）及非法值行为与旧契约一致；4 个受控字符串非法值有 WARNING 且回退/保留正确。
6. **JSON schema 稳定性**：encode（及可选 `dumpConfigJson` 经 `toDiskSchema` 后）结果中无 `has_*`、`custom_provider`、`custom_attacher`；对外磁盘形态无内部键 `qos_default`/`qos_topics`；3 个 bridge 文件“加载原文件 → 导出 → 再加载”得到的 `Config` 语义一致。
7. **`custom_provider`/`custom_attacher` 保留**：JSON 解码不影响调用方预置的两个 `shared_ptr` 指针。

---

## 8. 尚未验证事项（诚实边界）

以下项目探针未覆盖，必须在实施对应期次实测，不得提前声称完成：

1. **完整 yymw 静态/共享库在 QNX 下的链接**（探针只编译了独立 TU）。
2. **Windows MSVC `/permissive-` 或 MinGW 下 yypack 宏表现**（完全未验证）。
3. **Android 真机收口后回归**（需实施后在已连接设备实测，本次方案整合未执行设备测试）。
4. **Release 模式体积与全量构建时间增量**（探针数字为 Debug/小 TU 编译参考，不代表最终库）。
5. **yytools 锁定 commit 的长期稳定性**：submodule 固定 commit 可防意外漂移，但升级 yytools 必须作为独立任务重新验证全部宏声明与 codec。

---

## 附录 A：探针复现命令

探针源码位于 `/tmp/yypack_spike.cpp`、`/tmp/yypack_spike2..6.cpp`（临时文件，不属于仓库）。核心验证编译命令：

```bash
# Linux x86_64
g++ -std=c++17 \
    -I/mnt/hdd_data/05-git/yytools/libyytools/include \
    -I/mnt/hdd_data/05-git/yytools/third_party/nlohmann \
    /tmp/yypack_spike.cpp -o /tmp/yypack_spike && /tmp/yypack_spike

# QNX aarch64（先 source qnxsdp-env.sh）
q++ -Vgcc_ntoaarch64le_gpp -std=c++17 -include qnx_gpp_fix.h \
    -I/mnt/hdd_data/05-git/yymw/cmake \
    -I/mnt/hdd_data/05-git/yytools/libyytools/include \
    -I/mnt/hdd_data/05-git/yytools/third_party/nlohmann \
    -c /tmp/yypack_spike.cpp -o /tmp/yypack_spike_qnx.o

# Android arm64（NDK r27d）
/home/wangyongliang/android/ndk/android-ndk-r27d/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android28-clang++ \
    -std=c++17 \
    -I/mnt/hdd_data/05-git/yytools/libyytools/include \
    -I/mnt/hdd_data/05-git/yytools/third_party/nlohmann \
    -c /tmp/yypack_spike.cpp -o /tmp/yypack_spike_android.o
```

## 附录 B：关键代码位置索引

- 配置结构体：[`config.h`](../libyymw/include/yymw/config.h)、[`qos.h`](../libyymw/include/yymw/qos.h)、[`acl.h`](../libyymw/include/yymw/acl.h)、[`types.h`](../libyymw/include/yymw/types.h)
- 加载器：[`config_loader.h`](../libyymw/include/yymw/config_loader.h)、[`config_loader.cpp`](../libyymw/src/mw/config_loader.cpp)
- 环境变量读取点：`libyymw/src/backend/core/common.h:155`、`common.cpp:31`、`shm_global_registry.cpp:116`、`libyymw/src/pal/pal_socket.cpp:581/591/709`、`libyymw/src/shm/common/registry.cpp:165/171`
- 深层参数管道样板：`libyymw/src/backend/core/shm_global_registry.h`（`Options`）、`libyymw/src/backend/core/core_backend.cpp:854`、`libyymw/include/yyshm/provider.h`（`ProviderConfig`）
- 契约测试：[`test_config_ext.cpp`](../catch_test/test_config_ext.cpp)、`catch_test/test_json_merge.cpp`、`catch_test/test_registry_corruption.cpp`
- 打包：[`package.sh`](../scripts/package.sh)、[`yymwConfig.cmake`](../scripts/pkg/yymwConfig.cmake)、[`USAGE.md`](../scripts/pkg/USAGE.md)
- yypack 资料：`../../yytools/docs/yypack宏使用指南.md`、`../../yytools/libyytools/include/yy/yypack/yypack_macro.h`、`../../yytools/libyytools/include/yy/yypack/yypack_json_decoder.h`、`../../yytools/libyytools/include/yy/yypack/yypack_decoder.h`
