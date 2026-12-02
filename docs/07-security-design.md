# docs/07 — 访问控制与安全设计：白名单 / 黑名单

> 状态：**设计稿（未实施）**。本文档只做方案设计与评估，不改代码。
> 目标：防止未授权程序订阅 yymw 通信数据造成敏感信息泄露。
> 相关模块：`src/backend/zenoh/zenoh_backend.cpp`、`src/shm/posix/fd_channel.cpp`、
> `src/shm/windows/win_shm.cpp`、`src/mw/config_loader.cpp`、`include/yymw/config.h`。

---

## 0. 设计原则

1. **强制点优先于配置**：白名单只有落在"不守规矩的程序绕不过去的位置"才有意义。
   只写进 Config 的规则约束不了不用 yymw 的 rogue 程序——这类程序会绕开 yymw 的
   应用层，直接用 zenoh API 订阅，或直接 `shm_open` 段。因此每一层方案必须先回答
   "强制点在哪、rogue 怎么绕"。
2. **协议本性先说透**：zenoh p2p（无 router）是 pub/sub，publisher 在协议层
   **无法阻止**任何匹配 keyexpr 的订阅者收到数据。zenoh 的 ACL（access control）
   是 **zenohd router** 的功能，库节点（zenoh-c / zenoh-pico）之间的网状互联不生效。
   这决定了网络侧的强制点只有三个候选：传输准入、router ACL、密钥分发。
3. **纵深防御**：单一机制必有盲区（见 §9 能力边界），按 L1/L2/L3 分层叠加，
   每层独立有效、组合覆盖完整攻击面。
4. **默认收紧**：新增配置默认值按"更安全"方向取（scout 关、fd token 必填），
   但整体 `security.mode` 默认 `AllowAll`，避免存量使用方式被突然破坏；
   部署期显式切换到 Whitelist。

---

## 1. 威胁模型

### 1.1 保护资产

| 资产 | 载体 | 泄露后果 |
| --- | --- | --- |
| topic 业务数据 | zenoh 消息 payload（InlineCopy / Native SHM / External SHM） | 敏感数据（如图像、定位、业务状态）被未授权方读取 |
| Descriptor 控制消息 | zenoh 消息（约 200 B） | 泄露段标识（lo/hi/generation），可被用于 fd 通道越权请求 |
| 共享内存段 | `/dev/shm`、memfd、Win32 命名映射、QNX `/dev/shmem` | 段内全部历史/在途帧明文可读 |
| 段 fd | fd_channel（`SCM_RIGHTS`） | 拿到 fd 即拿到段读写权 |

### 1.2 攻击者画像

| 编号 | 攻击者 | 位置 | 能力 | 当前是否防住 |
| --- | --- | --- | --- | --- |
| A | 网络陌生设备/进程 | 同网段 | TCP 连入 listen 端点，用 zenoh API `declare_subscriber` 任意 keyexpr；可组播 scout 探测拓扑 | **否**（会话无认证，见 §2-F1） |
| B | 同 uid 本地 rogue 进程 | 本机 | connect fd_channel 抽象 socket 按 key 请求 fd；`shm_open` 同 uid 段；读 `/proc/<pid>/maps` 枚举 | **否**（fd_channel 仅校验 uid，§2-F3） |
| C | 跨 uid 本地进程 | 本机 | 低权限 | 是（shm 0600 + fd_channel uid 校验；Windows 例外，§2-F4） |
| D | 自家程序（误配置/被入侵） | 本机 | 走正常 yymw API 订阅非授权 topic | **否**（无应用层准入，§2-F5） |

**非目标**（明确排除出威胁模型）：root/内核级攻击者、内存 dump、物理接触、
DoS（ listens 端点被灌满）、流量侧信道分析。

### 1.3 攻击面盘点（对照现有代码）

| # | 攻击面 | 代码位置 | 现状 | 缺口 |
| --- | --- | --- | --- | --- |
| F1 | zenoh 会话无认证 | `zenoh_backend.cpp` `initialize()`：仅设置 mode/connect/listen，无 auth/tls 配置 | 同网段任意进程可连入并订阅 | 传输层无准入 |
| F2 | 组播 scout 默认开启 | zenohc 默认 scouting（代码只配过 `scouting/multicast/interface`，从未关闭） | 拓扑与端点可被探测 | scout 不必要地扩大暴露面 |
| F3 | fd_channel 仅 uid 校验 | `fd_channel.cpp` `handle()`：`verify_peer=true` 时比较 `cred.uid != getuid()`；抽象命名空间 socket `\0yymw-fd-<uuid>` 无文件系统权限 | 同 uid 任意进程可连接并按 `(segment_lo, segment_hi, generation)` 请求 fd | 无身份凭据校验、无段级 ACL |
| F4 | 段权限 | Linux/QNX POSIX shm 0600（跨 uid 已隔离）；Windows `CreateFileMapping` 用**默认 DACL**（同用户+管理员可读） | Windows 侧过宽；同 uid 一律放行 | Windows 显式 DACL；同 uid 细分 |
| F5 | 应用层无准入 | `ZenohSubscriberBackend::initialize()` 对任意 topic 直接 declare | 自家程序可订阅任意 topic | 白/黑名单规则校验缺失 |

---

## 2. 关键事实与硬约束

| 编号 | 事实 | 来源 | 设计影响 |
| --- | --- | --- | --- |
| C1 | zenoh ACL 是 zenohd router 功能；p2p 库节点间不生效 | zenoh 架构（落地时按所用 zenohd 版本文档核实字段） | 网状拓扑下 M-1 不可用，只能 M-2/M-3 |
| C2 | zenoh-c linux-x64 预编译已开 `Z_FEATURE_TRANSPORT_TLS` | `zenoh-c/linux-x64/include/zenoh_configure.h` | PC/Linux 侧 TLS 即刻可用 |
| C3 | zenoh-pico android-arm64 预编译 `Z_FEATURE_LINK_TLS 0`（QNX 预编译树同样需核实） | `zenoh-pico/android-arm64/include/zenoh-pico/config.h` | Android/QNX 走 TLS 必须补编 pico（改 docs/05 补编流程，pico TLS 后端依赖需核实） |
| C4 | fd_channel 抽象命名空间 socket 无文件系统权限；Android 无 `/tmp` 依赖路径 | `fd_channel.cpp` `auto_address()` | 本机准入只能靠协议内校验（uid+token），不能靠文件权限 |
| C5 | Descriptor（含段 key）经由 zenoh 网络发给**所有**匹配订阅者 | `zenoh_subscriber.cpp` `on_sample()` 解码路径 | 网络侧不堵住，段 key 必然外泄；fd 通道防猜 key 无意义 |
| C6 | token 经 zenoh 网络明文下发 ≈ 无保护（rogue 订阅者同样能收到） | 由 C5 推论 | 一切凭据必须**部署期带外分发**，或建立在 L1 TLS 之上；这条决定 P2 必须先于任何网络凭据机制 |
| C7 | 现代 CPU AES-NI 吞吐 >3 GB/s；本项目最大实测流量 ~442 MB/s（Android 单帧 100 MB） | README §8 实测 | payload 加密算力开销可忽略，瓶颈在密钥管理 |
| C8 | 同 uid 下 Linux/Android 可读 `/proc/<pid>/fd`、`/proc/<pid>/maps`，段名可枚举 | OS 行为 | 应用层防不住同 uid rogue；真正边界是 uid 分离 + SELinux（§9） |

---

## 3. 身份体系方案对比（I 系列）

授权的对象是"身份"。先定身份凭据，再谈强制机制。

### I-1 TLS 客户端证书

- 机制：每节点一张证书，CN/SAN 携带节点身份（如 `board-1`、`camera-svc`）；
  listen 端强制 `client_auth=require`，按 CN 白名单放行；吊销 = 删白名单条目。
- 强制位置：TLS 握手，**协议层**，rogue 无法在未持私钥的情况下完成连接。
- 平台可行性：zenohc 即刻可用（C2）；pico 需补编（C3，Android/QNX 有额外工作量，
  且需核实 pico 支持的 TLS 后端及 QNX 工具链可用性）。
- 优点：强度最高；身份可审计（证书即档案）；天然支持吊销与轮换。
- 缺点：证书签发/分发/轮换的运维体系要建立；QNX/Android 无标准证书存放位置，
  路径必须配置化；pico 补编改变现有静态链接产物。

### I-2 预共享 token（PSK 思路）

- 机制：每节点一个 token，部署期写入配置文件/环境变量；用于 fd_channel 握手、
  （可选）作为 TLS-PSK 或应用层校验凭据。
- 强制位置：应用层握手。**网络侧 zenoh 协议层仍无准入**——除非配合 TLS-PSK。
- 平台可行性：全平台零依赖，P1 即可落地。
- 优点：实现最简单；QNX/Android 无证书体系也能用。
- 缺点：泄露面大（token 落盘明文）；无细粒度身份与吊销语义（"一密通吃"）；
  若经网络下发则等价明文（C6）。**不能单独作为网络侧防线**。

### I-3 本机凭据

- 机制：`SO_PEERCRED` 取 uid/pid；`/proc/<pid>/exe` 哈希（sha256）标识可执行程序；
  Android 可用 apk 签名。构成"本机合法节点表"。
- 强制位置：fd_channel 握手 / attach 校验。只覆盖本机。
- 平台可行性：Linux/Android 好；QNX（常见全 root 部署）与 Windows（无 uid 对应物，
  用 SID）需按平台适配。
- 优点：无预分发成本；能区分本机不同服务。
- 缺点：exe 哈希可被同 uid 攻击者伪装/替换文件后绕过；QNX 全 root 下退化为无差别放行；
  覆盖不了网络侧。

### I-4 混合（推荐取向）

- 跨设备凭据 = TLS 证书（I-1）；本机凭据 = token + uid（I-2 + I-3）；
  证书 CN 与 token 所属身份是**同一个节点身份的两个凭据面**，配置里用同一个
  `name` 关联。
- 评估：这是 I-1/I-2/I-3 各自盲区的互补组合：证书管"谁能上网络"，
  token 管"本机哪个进程能拿 fd"，uid 是最后兜底。
- 代价：I-1 的证书运维 + I-2 的 token 分发同时存在，配置项最多。

| 维度 | I-1 证书 | I-2 token | I-3 本机凭据 | I-4 混合 |
| --- | --- | --- | --- | --- |
| 协议层强制（网络） | 是 | 否（除非 TLS-PSK） | — | 是 |
| 本机进程细分 | 否 | 是 | 是 | 是 |
| rogue 绕过难度 | 需窃取私钥 | 需窃取 token 落盘文件 | 同 uid 下易 | 需分别窃取 |
| 平台可行性 | pico 需补编 | 全平台 | QNX/Win 需适配 | 综合两者 |
| 运维成本 | 高 | 低 | 低 | 最高 |
| 覆盖攻击者 | A | A(弱)/B | B/C/D | A/B/C/D |

---

## 4. 强制机制方案对比（M 系列，核心章节）

### M-1 zenohd router + ACL（星型拓扑）

- 机制：部署 zenohd router 作为数据汇聚点，所有节点以 client 接入。
  白/黑名单翻译成 router 的 access-control 规则（subject × keyexpr ×
  pub/sub/query 权限），在 router 上协议层强制。
- 能挡住：A（未持有效凭据连不上；持凭据但非授权 keyexpr 的订阅被拒）、D。
- 挡不住：B/C（本机 rogue 走 shm 通道，不经 router）。
- 优点：**唯一在 zenoh 协议层强制白名单的方案**；规则集中管理、可审计；
  与 yymw 解耦（yymw 只需把 SecurityConfig 翻译成 router 配置文件）。
- 缺点：拓扑从网状改星型，引入新组件；router 是单点（需高可用设计）；
  当前 pico 默认 client 模式兼容，但 zenohc 侧网状直连用法（如 PC↔PC）需改造；
  ACL 配置字段需按届时 zenohd 版本核实（C1）。
- 附加收益：router 化之后跨设备链路收敛，也便于统计与限流。

### M-2 TLS 传输准入 + 证书白名单（网状拓扑）

- 机制：listen 端要求客户端证书，CN 白名单准入；scout 默认关闭；
  端点收敛为显式 connect/listen。
- 能挡住：A（未持私钥的进程/设备连不上，自然订阅不到任何数据）。
- 挡不住：B/C（本机）、已持有效证书但越权订阅敏感 topic 的 D
  （证书白名单是"节点级"，不是"topic 级"——topic 级需 M-3/M-4 补充）。
- 优点：网状拓扑不变；协议层强制；对现有代码改动集中在
  `zenoh_backend.cpp` 会话配置。
- 缺点：pico 需补编 TLS（C3），Android/QNX 有真实工程量；
  证书运维（I-1 的代价）；节点级粒度不解决 topic 级授权。

### M-3 E2E 载荷加密 + 密钥分发（网状拓扑，topic 级强制）

- 机制：敏感 topic 的 payload 加密（AES-256-GCM），密钥经部署期分发或
  L1 TLS 通道下发，**只有白名单节点拿到密钥**。强制点从"能不能订阅"
  移到"有没有密钥"——rogue 即使挂上订阅，拿到的也是密文。
- 能挡住：A、B/C（本机 rogue 拿到密文段也读不了明文）、越权订阅的 D。
  理论上覆盖全部攻击者，**前提是密钥分发通道自身可信**（C6：必须带外或 TLS）。
- 挡不住：持密钥节点自身的 B 类 rogue（同 uid 可 dump 持密钥进程内存——归入
  §9 边界）；Descriptor 等控制消息元数据仍可见（能看到"有人在发多大帧"，拿不到内容）。
- 优点：唯一 topic 级、且对同机 rogue 也有效的强制方案；算力开销可忽略（C7）。
- 缺点：密钥管理体系复杂（分发、存储、轮换、per-topic 派生）；
  调试抓包不可读（需解密工具或调试模式）；
  改动面最大（publisher/subscriber 消息路径 + envelope 头扩展）。

### M-4 应用层规则校验（进程内白名单/黑名单）

- 机制：`Middleware::create_subscriber/create_publisher/create_rpc_*` 时按
  SecurityConfig 规则校验（Whitelist 模式默认拒绝，Blacklist 模式默认放行），
  拒绝时返回失败而非静默。
- 能挡住：D（自家程序误订阅/被入侵后试图订阅敏感 topic）。
- 挡不住：A（rogue 不走 yymw API）、B/C（直接 zenoh/shm）。
- 优点：P1 纯本地改动即可落地；是 L2 策略模型的最低成本生效点；
  与 M-1/M-3 共用同一份规则表。
- 缺点：**不是强制，是自律**——绕过方式为不使用 yymw。必须与其他方案组合。

### M-5 本机数据面加固

- 机制（见 §7-L3 细节）：fd_channel 身份握手（token）+ 段级 ACL +
  Windows 显式 DACL + 段名混淆 + 审计计数。
- 能挡住：B 中"走 fd_channel/名字 attach 的路径"；C（已有 uid 防线加固）；
  Windows 默认 DACL 过宽问题根治。
- 挡不住：同 uid rogue 直接读 `/proc`（C8）——该路径只能靠 uid 分离/SELinux。
- 优点：不动 zenoh；P1 可落地；修复 docs/06 已知 Windows 隐患。
- 缺点：同 uid 边界天花板明确；token 仍是落盘凭据（I-2 的弱点继承）。

### 方案对比总表

| 维度 | M-1 router ACL | M-2 TLS 准入 | M-3 E2E 加密 | M-4 应用层校验 | M-5 本机加固 |
| --- | --- | --- | --- | --- | --- |
| 强制层级 | 协议层（router） | 协议层（TLS） | 密钥层 | 应用层（自律） | 内核/协议混合 |
| 防 A（网络 rogue） | ✅ | ✅ | ✅（密文） | ❌ | ❌ |
| 防 B（同 uid rogue） | ❌ | ❌ | ✅（密文） | ❌ | 部分（fd/attach 路径） |
| 防 C（跨 uid） | ✅（间接） | ✅（间接） | ✅ | ❌ | ✅ |
| 防 D（自家误配） | ✅ | ❌（topic 级粒度外） | ✅ | ✅ | ❌ |
| 拓扑影响 | 星型 | 不变 | 不变 | 无 | 无 |
| 新增组件 | zenohd | 无（pico 补编） | 密钥体系 | 无 | 无 |
| 实施代价 | 高（部署+配置） | 中（pico 补编） | 高（密钥管理+消息路径） | 低 | 中 |
| 单点故障 | router | 无 | master key | 无 | 无 |
| 调试可见性 | 好 | 好（链路加密） | 差（密文） | 好 | 好 |

### 组合建议矩阵

| 部署场景 | 推荐组合 | 理由 |
| --- | --- | --- |
| 封闭设备网（PC↔板子专线，如当前 RNDIS 组网） | M-2 + M-5（+ M-3 敏感 topic） | 无基础设施可部署 router；链路固定，证书白名单即完整准入 |
| 有基础设施的园区网/车载以太骨干 | M-1 + M-5（+ M-3 最高敏） | 有条件部署 router，换取协议层 topic 级强制 |
| 纯本机多进程（IPC 场景） | M-4 + M-5 | 网络面不存在；重点在本机通道与自律校验 |
| 最高敏数据（跨任何场景） | 上述组合 + M-3 | 密钥层兜底，防"接入但越权" |

> 取向说明：M-2 是网状拓扑下性价比最高的第一步（协议层强制、拓扑不变）；
> M-1 是强制强度上限（topic 级协议强制）但改变拓扑；
> M-3 是唯一同时覆盖同机 rogue 的 topic 级方案。三者不互斥，
> SecurityConfig 设计为同一份策略驱动所有机制（§5、§7）。

---

## 5. 白名单 / 黑名单策略模型

### 5.1 模式

| 模式 | 语义 | 适用 |
| --- | --- | --- |
| `AllowAll`（默认） | 不校验，存量行为不变 | 开发调试 |
| `Whitelist` | 默认拒绝，命中 allow 规则才放行 | 生产部署 |
| `Blacklist` | 默认放行，命中 deny 规则才拦截 | 快速封禁已知敏感 topic |

### 5.2 规则语义

- 规则项：`topic`（zenoh keyexpr 通配符，`*` 单层 / `**` 多层）+
  `action`（allow/deny）+ `dir`（subscribe / publish / both）+
  `identities`（空 = 任意合法身份）。
- 匹配顺序：**按声明顺序首条命中生效**，未命中任何规则时按模式默认值。
  （选首条命中而非"deny 优先"：顺序语义可预测、易审计，deny 优先会在
  规则数量增长后产生难以推理的隐式优先级。）
- keyexpr 匹配使用 zenoh keyexpr 自身的通配语义，与线上 topic 命名一致，
  不引入第二套通配符。
- 生效点 1（进程内，M-4）：`create_subscriber` / `create_publisher` /
  `create_rpc_server` / `create_rpc_client` 校验 `dir`，拒绝返回失败并记审计。
- 生效点 2（router，M-1）：配置翻译器把规则表转成 zenohd ACL 规则
  （`identities` → subject，`topic` → key_expr，`action` → permission）。
- 生效点 3（密钥分发，M-3）：`payload_encryption=true` 的 topic，只有命中
  allow 规则（且 identities 非空时身份命中）的节点参与密钥分发；
  拿不到密钥的节点 create_subscriber 敏感 topic 时 fail-closed。

---

## 6. 配置结构草案

```cpp
struct SecurityConfig {
    enum class Mode { AllowAll, Whitelist, Blacklist };
    Mode mode = Mode::AllowAll;

    // 节点身份表：I-4 混合（跨设备=证书 CN；本机=token+uid）
    struct Identity {
        std::string name;        // 节点名 = TLS CN，规则表 identities 引用它
        std::string token;       // 本机握手凭据；亦可为 token_file 路径
    };
    std::vector<Identity> allowed_identities;

    struct TopicRule {
        std::string topic;
        bool allow;
        enum class Dir { Subscribe, Publish, Both } dir = Dir::Both;
        std::vector<std::string> identities;
    };
    std::vector<TopicRule> topic_rules;

    // L1 传输准入（M-2）
    struct Tls {
        bool enable = false;
        bool require_client_cert = true;   // listen 端强制双向认证
        std::string ca, cert, key;         // 路径全部配置化（QNX/Android 无标准位置）
        std::vector<std::string> allowed_cns;
    };
    Tls tls;
    bool scouting_multicast = false;       // 默认关，显式打开才允许（改 F2）

    // L3 数据面（M-5 / M-3）
    bool fd_token_required = true;         // fd_channel 身份握手（改 F3）
    bool payload_encryption = false;       // 仅敏感 topic 开启（M-3）
    std::string master_key_file;           // 密钥派生源，部署期带外分发

    // 审计
    bool log_denied = true;                // denied 事件统一计数+日志
};
```

JSON 配置在 `Config` 下新增 `"security"` 段，由 `config_loader.cpp` 按现有
`read_*` 风格加载。自定义后端注入时，SecurityConfig 的进程内校验（M-4）在
`Middleware` 层执行，与后端无关；M-2 仅对 zenoh 后端生效。

---

## 7. 分层落地设计

### L1 传输准入（M-2，防 A）

1. `zenoh_backend.cpp` `initialize()` 按 `security.tls` 注入 zenoh 配置：
   zenohc 走 `transport/tls` JSON5 段（预编译已带 TLS，C2）；
   zenohpico 走 `Z_CONFIG_*` TLS 端点（`tls/...` 端点格式），**需先补编**
   `Z_FEATURE_LINK_TLS=1`（C3，改 docs/05 §7 补编记录）。
2. 组播 scout：zenohc `scouting/multicast/enabled=false`；pico 关闭对应 scouting
   配置键；仅当 `security.scouting_multicast=true` 时保留。
3. listen 端点使用文档引导绑具体 IP；`0.0.0.0` 仅允许显式配置。
4. 防火墙为部署层补充，不入库。

### L2 主题级授权（M-4 / M-1 / M-3 的策略层）

1. `Middleware` 层实现规则校验（M-4）：四个 create 入口统一走
   `SecurityPolicy::check(topic, dir, &identity)`；Whitelist 模式下
   `identities` 引用了本进程不具备的身份同样拒绝。
2. （M-1 时）提供配置翻译工具：SecurityConfig → zenohd ACL 配置片段；
   yymw 自身不做 router 内嵌。
3. （M-3 时）密钥分发依据：见 L3-4。

### L3 数据面加固（M-5 / M-3，防 B/C）

1. **fd_channel 协议升级**（`FdRequest::kVersion` bump）：
   - 握手：client 连接后先发 `FdAuth{token_hash}`，server 以 constant-time
     比较校验 `allowed_identities` 中的 token；失败回 `Denied` + 计数 + 断连。
     `fd_token_required=false` 时跳过（兼容模式，审计记录）。
   - 段级 ACL：`register_segment` 扩展允许身份集合（Pooled 池按池粒度）；
     `request_fd` 校验 `(segment, identity)`。
   - uid 校验保留（防 C）；token 校验新增（防 B 细分）。
2. **Windows 显式 DACL**（改 F4）：`CreateFileMapping` 传
   `SECURITY_ATTRIBUTES`，DACL 仅含白名单 SID
   （`ConvertStringSecurityDescriptorToSecurityDescriptor` 构造）；
   `OpenFileMapping` attach 侧行为不变。
3. **段名混淆**：段名混入由 token 派生的随机成分，防按名字枚举。
   标注为弱防护：同 uid 下 `/proc/<pid>/maps` 仍可枚举（C8）。
4. **E2E 载荷加密（M-3，仅敏感 topic）**：
   - 密钥：`master_key_file` 部署期带外分发（C6）；per-topic key =
     `HKDF(master, topic)`；V1 不做在线 rekey（轮换 = 重新部署，显式标注）。
   - 加密位置：publisher 在 `borrow()` 填充后、`publish()` 前对 payload 加密；
     External 模式下 **shm 段内存放密文**（本机拿到段也读不了明文），
     InlineCopy 同为密文；subscriber 在回调前解密。
   - envelope 头扩展 crypto 标志与算法/密钥版本字段（`envelope.h` version bump）。
   - 无密钥节点对敏感 topic：fail-closed（L2 生效点 3）。
5. **审计**：fd_channel denied/token 失败计数、规则拒绝计数、
   publisher matching 事件（zenoh `matching_status` 回调可感知"有匹配订阅者
   出现/消失"——拿不到对方身份，但异常时间窗的订阅者出现可作为告警信号）
   统一经 `log_denied` 导出。

---

## 8. 实施分期

| 阶段 | 内容 | 覆盖 | 前置依赖 | 验收标准 |
| --- | --- | --- | --- | --- |
| **P1 本机加固** | SecurityConfig + M-4 规则校验 + M-5（fd token 握手、段级 ACL、Windows DACL、段名混淆）+ 审计计数 | B/C/D 全部 + A 的 fd 路径 | 无 | ① 同 uid 无 token 进程 fd 请求被拒并有计数；② Whitelist 下非授权 topic create_subscriber 失败；③ Windows 非白名单 SID 打不开映射；④ 全量 ctest 通过 |
| **P2 传输准入** | M-2：TLS 双向认证 + CN 白名单 + scout 默认关 + 端点收敛；pico TLS 补编（Android/QNX） | A | P1（token 带外分发原则） | ① 无证书进程 TCP 连入被 TLS 拒绝；② 白名单外 CN 被拒并审计；③ Android 真机 TLS 链路 50/50 收发（沿用 README §8 基准）；④ 组播 scout 默认无探测响应 |
| **P3 强制授权（二选一或并存）** | 路线一 M-1：zenohd + ACL 翻译器；路线二 M-3：payload 加密 + 密钥分发（仅敏感 topic） | A/D 越权 + B（密文） | P2（密钥分发需 TLS 通道） | 路线一：router ACL 下非授权 keyexpr 订阅被拒；路线二：无密钥 rogue 订阅敏感 topic 仅收到密文，持密钥节点 50/50 收发数据一致 |

> 分期理由：P1 无外部依赖、修复确定性缺口（F3/F4/F5）；P2 需要补编决策
> （C3）与证书运维启动；P3 需要拓扑决策（router 与否）。P2 先于任何
> "网络分发凭据"的机制（C6 硬约束）。

---

## 9. 能力边界（诚实声明，随文档发布）

1. **网状 + 无加密时，白名单挡不住不经过 yymw 的 rogue 订阅者**（直接 zenoh API
   或裸 `shm_open`）。这是 pub/sub 协议本性（C1），不是实现缺陷；协议层强制的
   唯一路径是 router ACL（M-1），同机 rogue 的唯一 topic 级防线是加密（M-3）。
2. **同 uid rogue 进程**：Linux/Android 桌面级机制防不住 `/proc` 枚举（C8）。
   真正边界是 uid 分离（敏感服务独立 uid；Android 天然每 app 一个 uid；
   Linux 建议按服务拆 systemd 单元）+ SELinux/SEAndroid 策略。
   QNX 全 root 部署下本机边界退化为"持 token 与否"。
3. **root、内存 dump、物理接触**不在威胁模型内。
4. **凭据即边界**：私钥/token 落盘文件的保护（权限、keystore）是运维责任，
   middleware 只负责"不用明文网络通道发凭据"（C6）。
5. Descriptor 元数据（帧大小、节奏、topic 名）任何方案下对订阅者可见；
   需要隐藏元数据属新需求，另立设计。

## 10. 开放问题（实施前必须核实）

| # | 问题 | 影响 |
| --- | --- | --- |
| Q1 | zenoh-pico 当前版本 TLS 后端支持（OpenSSL？mbedtls？）与 QNX 工具链可用性 | P2 的 pico 补编方案 |
| Q2 | zenohd ACL 配置字段（subject 凭据类型、rule 语法）随版本变化 | M-1 翻译器实现 |
| Q3 | zenohc `transport/tls` JSON5 键的完整字段（client_auth、verify_server 等） | L1-1 实现 |
| Q4 | master key 在 Android（无标准文件位置）与 QNX 的存放约定 | M-3 密钥分发 |
| Q5 | `matching_status` 回调在 zenohc/zenohpico 两侧的 feature 开关与语义一致性（pico 预编译 `Z_FEATURE_MATCHING 1` 已具备） | L3-5 审计告警 |

## 11. 变更记录

| 日期 | 变更 |
| --- | --- |
| 2026-12-02 | 初稿：威胁模型、I/M 系列方案对比、L1-L3 分层设计、P1-P3 分期 |
