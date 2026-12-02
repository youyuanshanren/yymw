# docs/08 — 认证门禁与端到端加密：白名单/黑名单落地设计

> **输出：Qoder（2026-12-02）**
> 状态：**设计稿（未实施）**。本文档只做方案设计与评估，不改代码。
> 与 [`07-security-design.md`](07-security-design.md) 的关系：07 是访问控制总体设计
> （威胁模型 + I/M 系列方案空间 + L1–L3 分层）；本文档是 Qoder 的独立评估，
> 聚焦「**运行时认证门禁 + 端到端加密**」主线（对应 07 的 M-3，但密钥分发采用
> **运行时认证协议**而非仅部署期带外，支持在线轮换/踢人），并补充 07 未覆盖的
> **RPC 面**、**算法性能量级**与**密钥分发渠道**。两份文档的对照见 §9。

---

## 0. 结论（TL;DR）

1. zenoh pub/sub 是匿名广播，publisher 在协议层无法感知/拒绝订阅者；
   两端库（zenoh-pico 1.10.10、zenoh-c linux-x64 预编译）均**无库级 ACL**
   （§2 实测核实）。因此「白名单」的强制实现只能编码为**密钥分发门禁**：
   能解密 ⇔ 在白名单内；「黑名单」通过认证服务拒绝 + 审计实现。
2. 推荐架构：**域 PSK（部署期带外预置）→ 运行时认证（HMAC）→ 群组会话密钥
   （HKDF 确定性派生，salt 旋转）→ AES-256-GCM / ChaCha20-Poly1305 端到端加密**。
   加密前置到写共享内存之前，一处实现同时封住网络面与同机 SHM 面。
3. 单纯的「发布端只向白名单成员单播」防不住 `*` 通配订阅，只是混淆，不可作为
   安全控制（§3 方案 B）。
4. 落地前提只有两个：引入 mbedtls 3 的 **mbedcrypto 子集**（静态编译，三平台统一）
   + 建立 psk 产线烧录渠道（§6，很轻）。

---

## 1. 威胁模型

| 攻击者 | 位置 | 手段 | 现状 | 本方案 |
| --- | --- | --- | --- | --- |
| A 网络未知节点/进程 | 同网段 | 多播发现入网 → `declare_subscriber("*")` 通配收走全部数据 | 不防 | ✅ 只收到密文 |
| B 同机未知进程（非 root） | 本机 | 建 session 订阅任意 topic；枚举 `/dev/shm`、`/dev/shmem`、memfd 段名 attach | 不防 | ✅ 密文 + 段密文化 |
| B' 同机未知进程（非 root） | 本机 | query RPC service | 不防 | ✅ 白名单拒绝 |
| C 跨 uid 本地进程 | 本机 | 低权限 | 已防（shm 0600 + uid 校验） | 保持 |
| D root/内核/物理接触 | 本机 | 读任意文件、内存 | — | ❌ 边界外（需 TEE/HSM） |

**边界声明**：psk 文件 0600 防 root 攻击者是不可能的——root 可读凭据即等价
白名单成员。对抗 root 属硬件信任根范畴，不在本期。

---

## 2. 关键事实（决定方案形态的硬约束）

| # | 事实 | 核实方式 | 设计影响 |
| --- | --- | --- | --- |
| F1 | zenoh pub/sub 匿名广播：subscriber 无准入点，publisher 感知不到订阅者 | 协议模型 | 数据面无「拦截」强制点 |
| F2 | zenoh-pico 1.10.10 源码树无 ACL 模块（`include/`、`src/`、`cmake/` 全量检索仅误匹配） | `grep -ril acl` 于 `3rdpart/zenoh-pico-src` | pico 侧无库级 ACL 可用 |
| F3 | zenoh-c linux-x64 预编译头文件无任何 access-control API | `grep` 于 `3rdpart/zenoh-cpp/zenoh-c/linux-x64/include` | zenoh-c 侧同样无 ACL |
| F4 | zenoh 官方 ACL 仅 zenohd router 功能；yymw 为 peer 网状直连 | zenoh 架构 | 上 router = 改部署形态（§3 方案 C） |
| F5 | External 模式 SHM 段明文可读，段名按 `name_prefix` 可枚举 | `config.h` `shm.name_prefix`、01-architecture §3.2 | 同机 B 类攻击者可绕过网络面直接 attach |
| F6 | RPC 用 `declare_queryable`，query 无 caller 校验 | `zenoh_rpc_server.cpp:46-70` | RPC 面无白名单（07 未覆盖，本文档补） |
| F7 | AES-NI / ARMv8 crypto extension 下 AES-GCM 单核 1–4 GB/s；无硬件加速时软算 150–300 MB/s | CPU 特性 | 无 crypto extension 的 SoC 应选 ChaCha20-Poly1305（§7） |

---

## 3. 候选方案对比与选择

| 方案 | 防 A | 防 B | 防链路嗅探 | 依赖/代价 | 结论 |
| --- | --- | --- | --- | --- | --- |
| **A. 认证门禁 + E2E 加密（本文档主线）** | ✅（密文） | ✅（含 SHM 密文化） | ✅ | mbedcrypto 子集 + psk 烧录 | **推荐** |
| B. 发布端单播白名单投递（不加密） | ❌（`*` 通配全收） | ❌ | ❌ | 无 | 仅混淆，不是安全控制 |
| C. zenohd router + 官方 ACL | ✅ | ✅（间接） | 可选 | 引入 broker、网状改星型、单点 | 未来中心化组网时的官方正解，当前不适用 |
| D. TLS/mTLS 传输准入 | 证书级 ✅ | ❌（同机照样建 TLS 连接订阅） | ✅ | 同样需引入 mbedtls + 证书运维 | 传输面补充，非主体（与 07 M-2 对齐，可叠加） |
| E. topic 名混淆/哈希 | ❌ | ❌ | ❌ | 无 | 不算安全控制 |

> 组合建议：A 为主体；若 07 的 M-2（TLS 双向认证）后续落地，则 A+D 形成双层
> （TLS 管「谁能上网络」，A 管「谁能读哪些 topic」），互不冲突。

---

## 4. 推荐架构：认证门禁 + 端到端加密

### 4.1 认证协议（auth queryable 握手）

```
Subscriber（任意节点）                        Auth Server（域内白名单 publisher 兼任）
  │ 订阅 <topic>（收到密文，无 key 解不开）        │ key = yymw/@auth/<domain>
  │ zenoh get：{identity, nonce_c(32B), groups[]} │
  │ ──────────────────────────────────────────→ │ ① 查 deny → 拒绝 + 审计告警
  │                                             │ ② Whitelist 模式查 allow → 未命中拒绝
  │                                             │ ③ 校验 HMAC-SHA256(psk,
  │                                             │      domain‖identity‖nonce_c‖nonce_s)
  │                                             │ ④ salt=128bit 随机 + key_version
  │                                             │ ⑤ 群组密钥 = HKDF-SHA256(psk, salt,
  │                                             │      info="yymw/g/<group>")
  │ ←──── 响应体 = AEAD 加密（见下）──────────── │ ⑥ 响应 {status, key_version, salt, ttl}
  │ 通道密钥 = HKDF(psk, nonce_c‖nonce_s,        │
  │                info="yymw/auth")             │
  │ 派生同一把 group_key → 解密后续数据            │
```

要点：

- **session key 是确定性派生而非服务端生成**：订阅端拿到 `salt` 自行派生，认证响应
  只有几十字节，auth server 无状态（不需要保存每个成员的密钥）。
- 未认证者即使拿到 psk 也派生不出 key：当前 `salt` 是 128-bit 随机值，仅通过
  加密响应分发，穷举不可行。
- 双保险：无 psk 者过不了 HMAC（第 ③ 步）；有 psk 但不在白名单者过不了第 ①② 步。
- ttl 到期自动重新认证（续期同一协议），key_version 过期前新 key 已可用。

### 4.2 三级密钥体系

```
Level 0  Domain PSK     32 B，产线烧录，0600，root 属主；起步 per-domain，升级 per-node
Level 1  Group Key      HKDF-SHA256(psk, salt ‖ group_id)；运行时派生；旋转 = 换 salt
Level 2  Message AEAD   AES-256-GCM(key, 12B nonce) 或 ChaCha20-Poly1305（按硬件能力，§7）
         Auth 通道密钥   HKDF-SHA256(psk, nonce_c ‖ nonce_s, info="yymw/auth")，仅用于认证响应
```

nonce 要求：12 B 随机 + `msg_id` 重放窗口（复用 subscriber 现有去重逻辑
`zenoh_subscriber.cpp` `is_duplicate()`）；同 key 下 nonce 绝不重复。

### 4.3 消息格式（envelope 头扩展，version bump）

```
[1B ver][1B flags(0x01=encrypted)][4B key_version][12B nonce][ciphertext][16B tag]
```

- AEAD 开销固定 33 B/消息（含 tag）。
- 非敏感 topic `flags=0`，走现有路径，存量行为不变。
- key_version 用于轮换过渡：订阅端同时持有新旧 key（老 key 保留一个 TTL），
  避免「轮换瞬间全部解密失败」。

### 4.4 SHM 密文化（本方案对同机 rogue 的核心防线）

- 加密位置：publisher 在 **写 SHM 段之前** 对 payload 加密——External 模式下
  `/dev/shm`、memfd、`/dev/shmem` 段内即为密文，同机进程 attach 成功也读不到明文；
  InlineCopy 副本同为密文。
- Descriptor 控制消息（几十字节，仅段名/偏移）不加密，也不需要加密。
- 一处实现同时封住网络面（A）与 SHM 面（B），不需要两套加密逻辑。
- Native 模式（Linux zenoh-c 原生 SHM）同样适用：payload 进 zenoh SHM chunk 前加密。

### 4.5 RPC 白名单（真拦截点）

RPC 是请求/响应模型，server 端真正能拒绝：

- caller 在 zenoh query 的 **attachment** 中携带认证 token（identity + HMAC）；
- `zenoh_rpc_server.cpp` 的 on_query 回调先校验（deny 优先，再查 allow），
  失败直接不调用业务 handler 并审计；
- attachment API 在 zenohc/pico 两侧的覆盖度需实测（§10 开放问题）。

### 4.6 踢人与密钥轮换

- **踢人 = auth server 旋转 salt**：被踢成员（黑名单/吊销）无法通过认证拿到新
  `salt`，也拿不到 `key_version`，解不开新数据；旧 key 随 TTL 过期自然失效。
- 轮换周期由 `key_rotation_ms` 配置（建议 1h 量级）；轮换在 ttl 续期时自然发生。
- 与 07 的差异：07 的 M-3 V1「不做在线 rekey（轮换 = 重新部署）」；本方案通过
  运行时认证协议支持在线轮换与踢人，这是选择本主线的主要理由之一。

### 4.7 审计与入网告警

1. 认证失败 / deny 命中：统一计数 + 日志（`log_denied`）。
2. liveliness 扫描：架构已声明 `yymw/@cap/<uuid>` token（01-architecture §4/§5），
   定期列举存活节点，**白名单外节点入网即告警**——不阻断，但提供发现能力。
3. 异常订阅告警（可选）：zenoh publisher `matching_status` 变化（07 §7-L3-5 同款
   思路）作为「有未知订阅者出现」的弱信号。

---

## 5. 配置面（SecurityConfig JSON 草案）

对齐 `config_loader.cpp` 现有 `read_*` 风格，`Config` 下新增 `"security"` 段：

```json5
{
  "security": {
    "enabled": true,
    "identity": "cam_front",               // 本节点身份；allow/deny/规则表按此匹配
    "domain": "vehicle-adas",              // 域标识；auth key 与派生 info 均含它
    "psk_file": "/etc/yymw/psk",           // 0600 文件路径（推荐）；禁止明文进配置
    // psk_file 为空时可用环境变量 YVMW_PSK_FILE（开发调试）
    "mode": "whitelist",                   // allow_all | whitelist | blacklist
    "deny":  ["replay_tool", "*_test"],    // 黑名单，显式拒绝；命中即审计
    "allow": ["fusion", "dvr", "logger"],  // 白名单；whitelist 模式下空 = 拒绝所有
    "auth_ttl_ms": 60000,                  // 认证有效期，到期自动续期
    "encrypted_topics": ["cam/*", "pos/*"],// 强制加密 topic 集（zenoh 通配语义）
    "key_rotation_ms": 3600000,
    "crypto_alg": "auto",                  // auto | aes-256-gcm | chacha20-poly1305
    "audit": true
  }
}
```

语义约定：

- 通配匹配复用 zenoh keyexpr 语义（`*` 单层 / `**` 多层），与 07 §5.2 一致，
  不引入第二套通配符。
- `deny` 命中优先于 `allow`（黑名单语义是「显式封禁 + 审计」，非排序问题）。
- `mode=allow_all`（默认）时存量行为完全不变，部署期显式切换，避免突然破坏
  存量使用（与 07 §0-4 一致）。
- 自定义后端注入时：认证/加密在 `Middleware` 层实现，与传输后端无关。

---

## 6. 密钥分发渠道设计（当前无渠道，一并设计）

| 阶段 | 渠道 | 说明 |
| --- | --- | --- |
| 产线/刷机 | psk 文件（32 B 随机 hex）烧入 `/oem` 或 `/data` 分区，0600，root 属主 | 与平台组约定分区与权限；per-domain 一把起步 |
| 开发调试 | `YVMW_PSK_FILE` 环境变量 / 测试配置文件路径 | 不进版本库；`.gitignore` 明确排除 |
| 配套工具 | `scripts/gen_psk.sh`（生成 + 指纹打印）+ 打包脚本注入 | 指纹（SHA256 前 8 B）用于运维核对两节点是否同域 |
| 升级路径 | 协议不变，psk 来源换成「节点级 psk + 中央授权服务」 | 中央授权即把 auth server 独立部署，规则动态下发 |

**硬约束**（与 07 C6 一致）：psk 绝不经 yymw/zenoh 网络明文下发；运行时经网络
下发的只有 `salt`（且在 AEAD 通道内），psk 本身永远走带外。

---

## 7. 性能评估（敏感 topic）

| 场景 | 帧大小 | AES-256-GCM（有 crypto ext，1–4 GB/s） | AES 软算（150–300 MB/s） | ChaCha20-Poly1305 软算（约 2–3× AES 软算） |
| --- | --- | --- | --- | --- |
| 1080p YUYV | 8.3 MB | 2–8 ms/帧 | 28–55 ms/帧 | 约 10–25 ms/帧 |
| 4K YUYV | 15.9 MB | 4–16 ms/帧 | 53–106 ms/帧 | 约 20–50 ms/帧 |
| 小消息（状态/描述符级） | <4 KB | 可忽略 | 可忽略 | 可忽略 |

结论：

1. SoC 有 AES 硬件加速 → 30fps 视频流无压力，用 AES-256-GCM；
2. 无硬件加速且要加密大帧视频 → 选 **ChaCha20-Poly1305**（mbedtls 3 内建，
   纯软件实现明显快于无加速 AES）；
3. `crypto_alg=auto` 默认：编译期探测 CPU crypto extension 决定；
4. 实施前先在目标 SoC 跑 mbedcrypto benchmark 定型（列为 §10 开放问题）；
5. mbedcrypto 子集（AEAD + HKDF + SHA256 + DRBG）静态体积约 200–400 KB。

---

## 8. 分期路线

| 阶段 | 内容 | 涉及文件 | 验收 |
| --- | --- | --- | --- |
| **P0 网络收紧（零代码）** | listen 绑业务 IP（禁 `0.0.0.0` 入生产配置）、生产关多播 scouting、防火墙放行收敛 | 配置规范 + 文档 | 未授权网段无法入网/被 scout |
| **P1 身份与认证面** | SecurityConfig + 白/黑名单数据结构 + auth queryable 服务端/客户端（HMAC 握手，暂不加密数据） | `config.h`、`config_loader.cpp`、新增 `src/backend/zenoh/zenoh_auth.cpp`、`middleware.cpp` | deny 优先生效；认证失败有审计；allow_all 默认行为不变 |
| **P2 数据面加密** | mbedcrypto 子集集成 + 敏感 topic 加密/解密 + SHM 密文化 + key_version 双 key 过渡 | `zenoh_publisher.cpp`、`zenoh_subscriber.cpp`、shm strategy、`envelope.h` version bump；新增 `3rdpart/mbedtls` 子模块 + `cmake/mbedcrypto.cmake` | 白名单外订阅者只收密文；SHM 段 attach 后读不到明文；密钥轮换后旧成员解不开新 key |
| **P3 RPC 白名单** | query attachment 携带 token，rpc_server 校验后调 handler | `zenoh_rpc_server.cpp`、`zenoh_rpc_client.cpp` | 黑名单 caller 被拒并审计 |
| **P4 审计与告警** | 认证失败/deny 计数日志 + liveliness 白名单外节点告警 | middleware 层 | 异常入网可被发现 |

> P1 的 fd_channel token 握手、Windows DACL、段级 ACL 等本机加固项（07 的
> M-5/L3-1..3）与本路线**正交**，按 07 的 P1 分期执行即可，两份设计可并行。

---

## 9. 与 docs/07 的对照

| 主题 | 07（访问控制总设计） | 08（本文档，Qoder） |
| --- | --- | --- |
| 方案空间 | I-1..4 身份体系、M-1..5 强制机制全展开 | 只展开 M-3 主线并给出协议级设计 |
| 推荐起步 | I-4 + M-2（TLS 传输准入）为先，M-3 兜底 | A（认证门禁 + E2E 加密）为安全主体；TLS 为可选叠加 |
| 密钥分发 | 部署期带外；V1 不做在线 rekey（轮换=重新部署） | 运行时认证协议 + salt 旋转：支持**在线轮换与踢人** |
| 认证协议 | 未定义运行时握手 | auth queryable + HMAC + HKDF 确定性派生（§4.1） |
| RPC 面 | 未覆盖 | attachment token 校验（§4.5） |
| 算法选择 | 未涉及 | AES-GCM / ChaCha20-Poly1305 按硬件自动选 + 帧级性能量级（§7） |
| SHM 密文化 | L3-4：shm 段存密文 | 一致（§4.4），并明确加密前置到写段前 |
| 默认策略 | `AllowAll` 默认、部署期切 Whitelist | 一致（§5） |
| 边界声明 | root/内存 dump/物理接触排除；同 uid `/proc` 枚举需 uid 分离 + SELinux | 一致（§1、§10） |

分歧处理建议：若项目决定走 07 的 M-2 TLS 路线，本文档的认证协议仍可作为其上的
topic 级授权层使用（TLS 管「谁能上网」，本文档管「谁能读哪个 topic 的明文」），
两者不冲突。

---

## 10. 能力边界与开放问题

**边界**：root、内存 dump、物理接触不在威胁模型内；psk 落盘文件保护是运维责任；
Descriptor 元数据（帧大小、节奏、topic 名）对订阅者始终可见。

| # | 开放问题 | 影响 |
| --- | --- | --- |
| Q1 | zenoh query attachment API 在 zenohc 与 zenohpico 两侧的覆盖度与语义一致性 | P3 前实测；不可用则退化为请求体内嵌 token 字段 |
| Q2 | 目标 SoC 是否有 ARMv8 crypto extension / AES-NI | §7 算法定型；跑 benchmark 确认 |
| Q3 | psk 烧录分区与权限约定（Android `/data`、QNX `/fs` 布局） | §6 渠道落地，与平台组确认 |
| Q4 | auth server 选举：第一版每个 publisher 兼任自己 topic 组的 auth server（无状态最简）；是否需要独立认证节点 | 域内拓扑确认 |
| Q5 | mbedcrypto 子集在 QNX qcc 的编译适配（对齐 07 已有 QNX 补丁经验） | P2 前试编 |

---

## 11. 变更记录

| 日期 | 变更 |
| --- | --- |
| 2026-12-02 | Qoder 初稿：威胁模型、F1–F7 硬约束、A–E 方案对比、认证门禁协议、三级密钥体系、SHM 密文化、RPC 白名单、密钥分发渠道、性能量级、P0–P4 分期、与 docs/07 对照 |
