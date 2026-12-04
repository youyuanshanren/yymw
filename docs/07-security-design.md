# docs/07 — 安全设计：黑白名单准入与端到端防护

> 状态：**设计定稿（未实施）**。本文档是后续实现的唯一依据。
> 文档治理：早期两份安全稿（原 `07-security-design.md` 方案空间/威胁模型、
> 原 `08-security-auth-encryption-design.md` 认证门禁 + E2E 主线）已**合并进本文并删除**，
> 其要点保留在 §6.1 主题对照表，完整历史见 git。本文 §1–4 中对「07/08」的评审指代
> 的即这两份早期稿（现已不在仓库，仅作历史对照）。
> 评估基线：仓库代码 2026-12-02；zenoh-c `1.10.2`；zenoh-pico `1.10.1`。
> 范围：黑白名单策略、认证与密钥分发、数据面加密、本机准入、RPC 准入、
> 审计与分期。本文档不改代码，只给定稿设计与验收标准。

---

## 0. 结论（TL;DR）

1. **07/08 的诊断成立**：yymw 目前没有任何黑白名单强制点。`Middleware::create_*`
   直接透传到 zenoh（`src/mw/middleware.cpp:119-175`），订阅端对任意 keyexpr
   直接 `declare_subscriber`（`src/backend/zenoh/zenoh_subscriber.cpp:221`），
   同网段任何进程用 zenoh API 订阅 `**` 即可收走全部数据。
2. **但“加一张 allow/deny 表”解决不了问题**。peer 网状 + pub/sub 匿名广播下，
   应用层表只能约束自家程序（D 类），挡不住不经过 yymw 的 rogue（A/B 类）。
   真正能强制黑白名单的位置只有三个：**传输准入**（谁能建会话）、
   **密钥分发**（谁能解密）、**本机内核边界**（谁能拿 fd/段）。
   09 的设计就是把三者与策略表组合成一套可执行、可审计的机制。
3. **07 方向正确，需修正 3 处**：QNX 的 fd socket 不是抽象命名空间；
   “默认收紧”与 `mode=AllowAll` 默认自相矛盾；M-3 的
   `HKDF(master, topic)` 让持 master 的节点天然拥有全部 topic 权限，
   topic 级白名单失效。
4. **08 主线正确，协议需重写**。认证门禁 + E2E 加密是网状拓扑下唯一
   topic 级强制方案；但 08 的协议有 4 个必须先修的缺陷：身份自证使白名单
   可伪造；salt/群组密钥派生不自洽且与 per-node PSK 矛盾；auth server
   响应可被任意持 PSK 节点伪造；TTL 内保留旧 key 与“踢人”冲突。
   另有版本号、AEAD 开销、环境变量拼写等事实错误。
5. **09 定稿路线**：每节点 PSK + 认证服务按节点封装群组 epoch 密钥 +
   AEAD 数据面（含 SHM 密文化）+ 应用层策略表 + 本机 fd token/DACL。
   传输 TLS 作为纵深，不作为唯一防线。分期 S0–S5；默认兼容 `AllowAll`，
   生产启用 `profile=secure` 后 fail-closed。
6. **一句话**：黑白名单不是“一个开关”，而是
   **一张策略表（表达意图）+ 三个强制点（传输、密钥、本机）+ 一套审计（发现绕过）**。

### 一页决策图

```
                      ┌──────────────────────────────┐
                      │ 策略表 SecurityPolicy        │
                      │ deny/allow × topic × dir     │
                      │ + key_scopes（密钥成员表）    │
                      └──────────────┬───────────────┘
                                     │ 同一份 manifest 下发
        ┌────────────────────────────┼────────────────────────────┐
        ▼                            ▼                            ▼
┌───────────────┐          ┌──────────────────┐          ┌──────────────────┐
│ L1 传输准入    │          │ L2 认证/密钥门禁  │          │ L3 本机准入       │
│ TLS mTLS      │          │ 每节点 PSK       │          │ fd token + 段 ACL │
│ usrpwd/pubkey │          │ 群组 epoch key   │          │ DACL + uid/SELinux│
│ (zenoh-c)     │          │ AEAD 数据面       │          │ 抽象 socket/0600  │
└───────┬───────┘          └────────┬─────────┘          └────────┬─────────┘
        │ 防 A：无凭据连不上          │ 防 A/B/D：无 key 读不了    │ 防 B/C：拿不到 fd
        └────────────────────────────┴────────────────────────────┘
                                     ▼
                          ┌──────────────────────┐
                          │ L4 审计/告警          │
                          │ denied/auth/replay    │
                          └──────────────────────┘
```

---

## 1. 评估基线（可复核）

评估只做只读代码审计与预编译头/库核对，**未运行渗透测试**；凡标“需实测”的
结论都不作为设计前提。

### 1.1 版本与能力矩阵

| 项 | 事实 | 证据 |
| --- | --- | --- |
| zenoh-c 版本 | `1.10.2` | `3rdpart/zenoh-cpp/zenoh-c/linux-x64/include/zenoh_configure.h:2` |
| zenoh-c TLS | `Z_FEATURE_TRANSPORT_TLS` 已开；TLS 后端为 rustls，无 OpenSSL 系统依赖 | 同上 `:18`；库内 `rustls`/`zenoh-link-tls` 符号 |
| zenoh-c 传输认证 | `Z_FEATURE_AUTH_PUBKEY`、`Z_FEATURE_AUTH_USRPWD` 已开 | 同上 `:19-20` |
| zenoh-c ACL | 预编译 C API 无 ACL；1.10.2 配置结构含 `access_control/AclConfig`，peer 模式是否强制**需实测** | `grep` include 无 ACL；库字符串含 `AclConfig` |
| zenoh-pico 版本 | `1.10.1`（08 写作 1.10.10，有误） | `3rdpart/zenoh-pico-src/version.txt` |
| pico TLS | `Z_FEATURE_LINK_TLS 0`；开启后 CMake 强制 `mbedtls>=3` | `3rdpart/zenoh-cpp/zenoh-pico/android-arm64/include/zenoh-pico/config.h:57`；`3rdpart/zenoh-pico-src/CMakeLists.txt:372-381` |
| pico 传输认证 | 无 `Z_FEATURE_AUTH_*` | `grep` pico `config.h` |
| query attachment | zenoh-c、pico、zenoh-cpp 均提供 | `3rdpart/zenoh-cpp/zenoh-c/linux-x64/include/zenoh_commons.h:5143`；pico `3rdpart/zenoh-cpp/zenoh-pico/android-arm64/include/zenoh-pico/api/primitives.h:1146`；`3rdpart/zenoh-cpp/include/zenoh/api/query.hxx:84,142` |
| keyexpr 关系运算 | 两端均有 `z_keyexpr_relation_to` / `z_keyexpr_intersects` | `3rdpart/zenoh-cpp/zenoh-c/linux-x64/include/zenoh_commons.h:4264,4291`；pico `3rdpart/zenoh-cpp/zenoh-pico/android-arm64/include/zenoh-pico/api/primitives.h:270,336` |

> 结论：**跨平台统一的传输认证只有 TLS 一条路**（pico 无 usrpwd/pubkey），
> 且 pico 走 TLS 必须先补编 mbedtls 3。这是 07 M-2 与 08 D 方案共同的前提，
> 两份文档都低估了 QNX/Android 的交叉编译工程量。

### 1.2 07/08 断言 vs 代码实际

| # | 文档断言 | 代码实际 | 判定 |
| --- | --- | --- | --- |
| 1 | 会话无认证（07 F1） | `initialize()` 只设 mode/connect/listen/scout interface，无 TLS/auth | 成立 |
| 2 | 组播 scout 默认开启（07 F2） | 仅按需写 `scouting/multicast/interface`，从不关闭 | 成立 |
| 3 | fd_channel 仅 uid 校验（07 F3） | `SO_PEERCRED` 比较 `cred.uid != getuid()`，无 token | 成立 |
| 4 | fd socket 是抽象命名空间（07 C4） | 仅 Linux/Android 抽象；QNX 走 `/tmp` 文件 socket | **需修正** |
| 5 | Windows 默认 DACL（07 F4） | `CreateFileMappingA(..., nullptr, ...)` | 成立 |
| 6 | 应用层无准入（07 F5） | `create_*` 无策略 | 成立 |
| 7 | 两端库无 ACL（08 F2/F3） | include 无 ACL API；pico 无 ACL 模块 | 成立 |
| 8 | RPC 无 caller 校验（08 F6） | `on_query` 只读 payload、直接回调 | 成立 |
| 9 | attachment API 可用（08 Q1） | 两端 `z_query_attachment` + reply attachment 均存在 | 成立（但 mutable 仅 zenoh-c） |
| 10 | Descriptor 走网络（07 C5） | 发布端同 topic 发 `Envelope{Descriptor}` | 成立 |
| 11 | `<topic>/@shm` 双 topic（01 架构） | 代码未实现，pub/sub 均直接用 `<topic>` | **文档与代码不一致** |
| 12 | `fallback_copy` 发普通副本（01 架构） | 仅配置字段，发布路径未使用 | **文档与代码不一致** |
| 13 | `Message::sender()` 是发送者 | 实际是 keyexpr 字符串 | **语义不符** |

第 11–13 条不是 07/08 的错误，但直接影响安全设计：如果按 01 架构的
“双 topic + 普通副本”去设计加密，会漏掉实际代码路径。09 按**代码实际**
（单 topic + envelope）设计。

---

## 2. 对 docs/07 的评估

### 2.1 成立且应继承的部分

| 结论 | 评价 |
| --- | --- |
| 威胁模型 A/B/C/D 四类攻击者 | 准确，且与代码逐条对得上（§1.2） |
| “pub/sub 匿名广播，publisher 无法拒绝匹配订阅者” | 协议事实；代码中订阅端可声明任意 keyexpr，证实 |
| 强制点只有传输/router/密钥三类 | 正确。09 沿用这一判断，并补上“本机内核边界”作为第四类 |
| C6：凭据必须带外分发，不能经 zenoh 明文下发 | 正确且关键，09 作为硬约束 |
| C7：加解密算力不是瓶颈，瓶颈在密钥管理 | 与 README 实测 442 MB/s 相符（`README.md:334`） |
| 默认兼容 `AllowAll`、部署期切换 | 正确，09 保留，但改为“仅 `enabled=true` 时收紧” |
| Windows 显式 DACL | 必要，09 纳入 S1 |
| 同 uid `/proc` 枚举需 uid 分离 + SELinux | 诚实，09 作为能力边界保留 |

### 2.2 需要修正的事实

| 编号 | 07 原文 | 实际 | 影响 |
| --- | --- | --- | --- |
| 07-E1 | C4/F3：“fd_channel 抽象命名空间 socket `\0yymw-fd-<uuid>` 无文件系统权限” | 仅 `__linux__`/`__ANDROID__` 用抽象地址；QNX 走 `/tmp/yymw-fd-<uuid>.sock`（`src/shm/posix/fd_channel.cpp:39-50`） | QNX 可用文件权限加固（0700/0600），07 的“只能靠协议内校验”对 QNX 不成立；但 QNX 常全 root，仍弱 |
| 07-E2 | §9：“Windows `CreateFileMapping` 默认 DACL（同用户+管理员可读）” | 默认 DACL 随进程 token 变化，通常含创建者用户、SYSTEM、Administrators | 表述过粗，落地必须显式 DACL，不能按“同用户”假设 |
| 07-E3 | C1：“zenoh ACL 是 zenohd router 功能，p2p 不生效” | 方向正确，但 1.10.2 的库配置里已有 `access_control` 结构 | 不能仅凭架构定位下绝对结论；实施前需实测 peer 模式，否则 M-1 的替代方案可能被漏掉 |
| 07-E4 | C3：“pico 走 TLS 必须补编” | 正确，但需 `mbedtls>=3` 交叉编译（pico CMake 硬依赖） | QNX/Android 工程量被低估，需单列工具链验证 |
| 07-E5 | §0-4：“新增配置默认值按更安全方向取（scout 关、fd token 必填）” | 与“`security.mode` 默认 `AllowAll`”并存 | 升级即断：token 未分发时 `fd_token_required=true` 会让存量 fd 通道全部拒绝。必须改为“安全配置整体启用时才收紧” |

### 2.3 设计层面的缺口

| 编号 | 问题 | 说明 |
| --- | --- | --- |
| 07-D1 | M-3 的 `per-topic key = HKDF(master, topic)` 粒度失效 | 只要节点拿到 master，就能派生**所有** topic key；“只有白名单节点拿到密钥”退化为“拿到 master 即全权限”。正确做法是 master 只做**密钥封装**（KEK），topic/群组 key 由 KMS 随机生成并按身份分发；节点永远拿不到 master |
| 07-D2 | 只覆盖机密性，未覆盖真实性/防伪造/重放/降级 | 威胁模型没有“恶意发布者注入数据”“重放旧帧”“强制降级明文”三类；TLS 只证明节点，不证明消息作者；群组密钥下任一成员都可伪造消息 |
| 07-D3 | 未覆盖 `fallback_copy`、Native SHM、Pooled 的加密路径 | §7-L3-4 只说“shm 段存密文”；实际 `fallback_copy` 未实现、Native `ZShm` 接收端只读、Pooled slot 复用，三条路径的加密/解密位置不同 |
| 07-D4 | “默认收紧”与兼容性冲突 | 见 07-E5；且 fd 协议 bump `kVersion` 未给混合版本迁移方案，滚动升级会断链 |
| 07-D5 | P1 的 Windows 验收依赖 zenoh 后端 | README 明确 Windows zenoh 预编译待补（`README.md:17`），P1 只能在 `YYMW_SHM_ONLY` 构建下验收，需写明 |
| 07-D6 | M-2 只解决“节点级”，不解决“topic 级” | 07 自己承认；但组合矩阵里对“封闭设备网”推荐 M-2 + M-5，实际仍挡不住持证节点越权订阅敏感 topic，必须叠加 M-3 或 M-1 |

### 2.4 对 07 的采纳结论

**采纳**：威胁模型、L1/L2/L3 分层、C6、M-4 应用层策略、M-5 本机加固、
Windows DACL、边界声明。
**修正**：C4/F3 平台范围、默认策略、M-3 密钥派生、M-2 工程量、混合版本。
**不作为主线**：M-1（router ACL）保留为“有基础设施时的可选强化”，
M-2（TLS）降为 S4 纵深。

---

## 3. 对 docs/08 的评估

### 3.1 成立且应继承的部分

| 结论 | 评价 |
| --- | --- |
| 两端库无 ACL，白名单只能编码为“密钥门禁” | 与 §1.2 一致；这是网状拓扑下的正确判断 |
| “发布端只向白名单单播”不是安全控制 | 正确：`*`/`**` 通配订阅照样全收 |
| 加密前置到写 SHM 之前，一处实现封住网络面与 SHM 面 | 正确，且是本项目最关键的洞察 |
| RPC 是真正可拒绝的点 | 正确；queryable 在服务端，能校验后决定是否回调 |
| 密钥必须带外，网络只下发 salt/密钥材料 | 正确，09 保留 |
| **算法方向**：有 AES 加速用 AES-GCM，无加速用 ChaCha20-Poly1305 | 方向正确；具体数字是量级估算，需在目标 SoC 实测 |
| 三级密钥体系（PSK → 群组 → 消息 AEAD） | 结构正确，09 保留三级，但重写分发协议 |

### 3.2 事实错误与不精确

| 编号 | 08 原文 | 实际/问题 |
| --- | --- | --- |
| 08-E1 | “zenoh-pico 1.10.10” | 实际 `1.10.1`（`version.txt`） |
| 08-E2 | “AEAD 开销固定 33 B/消息” | 按 08 自己列的字段：1+1+4+12+16 = **34 B**；若复用现有 header 的 version 则为 33 B。实现前必须定死口径，否则测试基准不一致 |
| 08-E3 | `YVMW_PSK_FILE` | 拼写错误，应为 `YYMW_PSK_FILE` |
| 08-E4 | “auth server 无状态” | 只对“不保存每成员密钥”成立；epoch、salt、吊销表、TTL 都必须有状态，否则无法轮换/踢人 |
| 08-E5 | “未认证者即使拿到 psk 也派生不出 key” | 与自家协议矛盾：拿到 psk 就能完成握手并派生通道密钥；identity 自证时还能冒充白名单身份（见 D1） |
| 08-E6 | “升级 per-node PSK” | 与 `HKDF(psk, salt, info=group)` 矛盾：群组密钥要求所有成员同一 psk；per-node psk 下各节点派生结果不同（见 D2） |
| 08-E7 | `crypto_alg=auto` 编译期探测 | 与“运行期按 CPU 选择”混用；二者实现不同，需明确是编译期宏还是运行期 CPUID |
| 08-E8 | “psk 0600 防 root 不可能” | 正确；但漏了 Android app 沙箱、QNX 全 root、Windows ACL/DPAPI 的差异 |

### 3.3 协议缺陷（必须在 09 中修掉）

#### D1 身份自证 → 白名单可伪造

08 §4.1 的请求体是 `{identity, nonce_c, groups[]}`，HMAC 用 `psk` 计算，
服务端“查 allow 名单”按 `identity` 字符串匹配。问题：

- `identity` 由客户端自报，没有任何绑定；
- 若 psk 是**域共享**的，任何持 psk 的节点都能把 `identity` 填成白名单成员，
  算出合法 HMAC，通过 ①②③ 全部检查。

结果：**黑名单只能挡没有 psk 的人；白名单对“有 psk 的 rogue”完全无效**。
这与 08 自己“双保险”的结论相反。

#### D2 salt/群组密钥派生不自洽

08 §4.1 写 `salt=128bit 随机`，§4.2 写
`Group Key = HKDF-SHA256(psk, salt ‖ group_id)`。三种解释都走不通：

1. **salt 每响应随机**：每个订阅者拿到不同 salt，派生出不同群组密钥；
   publisher 用哪一把？订阅者之间无法互通。
2. **salt 每 epoch 固定、全局共用**：任何成员只要拿到该 salt，就能用
   `info="yymw/g/<group>"` 派生出**所有**群组密钥，包括它未被授权的组；
   群组隔离失效。
3. **per-node PSK**：各节点 psk 不同，`HKDF(psk, salt, group)` 结果不同，
   根本不存在共享群组密钥。

根因：把“群组密钥”当成“从共享秘密确定性派生”的产物，而不是
**独立随机 secret 按节点封装分发**。

#### D3 auth server 响应可被任意持 PSK 节点伪造

08 的响应密钥是 `HKDF(psk, nonce_c‖nonce_s, "yymw/auth")`。域 PSK 下：

- 任一成员都持有 psk；
- 它可以在 `yymw/@auth/<domain>` 上伪装成 auth server，收到受害者的
  `nonce_c` 后自选 `nonce_s`，派生出同一把通道密钥，返回伪造的
  `{status, key_version, salt, ttl}`；
- 客户端没有“服务端身份”校验，会接受。

即使受害者拿不到真密钥，攻击者也可以下发**自己的**群组密钥，诱导受害者
把后续数据“加密”到攻击者可控的 key（如果客户端也参与发布），或至少
造成拒绝服务/错误密钥。

#### D4 TTL 内保留旧 key 与“踢人”冲突

08 §4.3/§4.6 一方面说“踢人 = 旋转 salt，被踢成员拿不到新 key”，
另一方面说“订阅端同时持有新旧 key（老 key 保留一个 TTL），避免轮换瞬间
解密失败”。两者合起来意味着：**被踢成员在 TTL（默认 60 s）内仍能解密
新数据**（只要 publisher 还在用旧 key 过渡）。踢人延迟没有被定义，
也没有“旧 epoch 只允许在途数据、超过 N ms 即拒绝”的规则。

#### D5 RPC token 无新鲜度 → 可重放

08 §4.5 只写“attachment 携带 identity + HMAC”。没有 nonce、时间戳、
service 绑定、epoch 绑定。攻击者抓到一次合法 token 就能重放，
或以同一 token 调用其它 service。RPC 是“真正能拒绝”的点，但 token
设计不成立时这个点会被绕过。

#### D6 头字段未纳入 AAD → 篡改/降级

08 §4.3 的 `[ver][flags][key_version][nonce][ciphertext][tag]` 只对
ciphertext 做 AEAD。攻击者可以改 `flags`（把 encrypted 改成 plaintext）、
改 `key_version`（触发旧 key 路径）、改 `msg_id`（绕过去重窗口）。
必须把 header 作为 AAD 绑定，并显式拒绝“敏感 topic 的 flags=0”。

#### D7 群组密钥内成员可伪造消息（无发送者认证）

AEAD 只证明“某个持群组 key 的成员发的”，不证明“是谁”。任何成员都能
伪造任意 topic 的数据帧，业务层无法区分。当前 `Message::sender()` 返回
的是 keyexpr，不是发布者身份（`src/backend/zenoh/zenoh_subscriber.cpp:116`），所以连
“按 sender 做业务校验”都做不到。

若“防伪造”在威胁模型内，必须增加**每发送者认证**：envelope 带
`sender_id`，用该节点的独立 key 做 MAC/签名；至少对控制类 topic 启用，
高码率视频可只做群组 AEAD（性能取舍见 §5.8）。

#### D8 零拷贝成本与解密位置未量化

- **Native（Linux zenoh-c）**：订阅端 `ZShm` 的 `writable() == false`
  （`src/backend/zenoh/zenoh_subscriber.cpp:37-50`），不能原地解密；必须复制到新缓冲。
- **External**：`mmap(PROT_READ|PROT_WRITE, MAP_SHARED)`（`src/shm/linux/posix_shm.cpp:373`），
  但多个订阅者映射的是同一物理页；原地解密会把明文写回共享段，
  等于向所有 attach 者泄露。必须**复制后解密**。
- **Pooled**：slot 复用，解密同样要复制；且池头 `refcount/generation`
  是明文，未认证，同 uid 可篡改（DoS/提前复用）。

结论：**加密 topic 会失去接收端零拷贝**，成本 = 一次 AEAD 解密 + 一次
拷贝/订阅者。08 §7 只算了 AES 吞吐，没算这次拷贝。

#### D9 `fallback_copy` 明文副本

`fallback_copy` 当前只存在于配置和示例，发布路径未使用（`include/yymw/config.h:34`、
`src/mw/config_loader.cpp:409`、`examples/yymw_config.json:22`）。一旦后续实现，
External 模式会额外发一份普通字节副本；如果加密只做在 SHM 段，
这份副本就是**明文泄露**。09 规定：加密 topic 默认 `fallback_copy=false`；
若必须开，副本必须走同一 envelope 加密。

#### D10 可用性与时钟

- auth server 是加入/轮换的单点；server 离线时新节点无法加入，已认证
  节点只能靠 TTL 内的缓存 key 工作。
- 若用时间戳做新鲜度，必须要求全设备时钟同步（NTP/GPTP）；08 未声明
  这个部署前提。09 改为“nonce 缓存为主、时间戳为辅”。

### 3.4 对 08 的采纳结论

**采纳**：认证门禁 + E2E 加密主线、SHM 密文化、RPC 可拒绝、三级密钥结构、
密钥带外、算法选择方向。
**重写**：认证协议（每节点 PSK、随机群组 key、按节点封装）、密钥轮换/踢人、
RPC token、envelope 格式（AAD/降级保护）、零拷贝策略。
**修正**：版本号、AEAD 开销、环境变量、状态性、per-node PSK 描述。

---

## 4. 07 与 08 的分歧裁决

| 主题 | 07 | 08 | 09 裁决 | 理由 |
| --- | --- | --- | --- | --- |
| 起步路线 | I-4 + M-2（TLS 先行） | A（认证 + E2E）先行 | **08 主线**，TLS 降为 S4 | TLS 只到节点级，挡不住持证越权与同机 attach；E2E 是唯一 topic 级强制 |
| 密钥粒度 | per-topic `HKDF(master, topic)` | 域 PSK + 群组 key | **独立随机群组 key，按节点封装** | 07 的派生让 master 持有者拥有全部权限；08 的派生不自洽 |
| 轮换/踢人 | V1 不做在线 rekey | salt 旋转，在线踢人 | **在线 epoch 轮换 + 有界重叠** | 08 方向对，但 TTL 重叠要收紧为“在途窗口” |
| RPC | 未覆盖 | attachment token | **attachment + nonce + 时间戳 + service/epoch 绑定** | 08 token 缺新鲜度，可重放 |
| 默认策略 | AllowAll + 默认收紧 | AllowAll | **AllowAll 兼容；`profile=secure` fail-closed** | 避免升级即断；安全模式必须显式开启 |
| 拓扑 | 可选星型 + router ACL | peer 网状 | **peer 默认；router ACL 作为园区网选项** | 设备网无基础设施；不把 router 作为前提 |
| 同机边界 | uid + SELinux；QNX 全 root 弱 | 密文 + 段密文化 | **密文 + uid + token + DACL；QNX 残余风险明示** | 两者互补，不能只靠任一层 |
| 凭据分发 | 证书/token 带外 | 域 PSK 带外 | **每节点 PSK 带外 + 证书可选** | 每节点 PSK 修复身份伪造；证书运维成本高，作为 S4 |

---

## 5. 09 定稿设计

### 5.1 设计原则

1. **强制点优先**：任何规则必须回答“rogue 怎么绕”；绕不过去的才叫控制，
   绕得过去的只是自律。
2. **密钥即权限**：topic 的读权限由“是否持有该 scope 的 key”决定；
   应用层 allow/deny 只负责表达意图与早期拒绝。
3. **fail-closed**：启用安全后，缺 key、缺 token、缺证书、时钟超窗、
   未知 epoch 一律拒绝；不允许“降级为明文继续跑”。
4. **默认兼容、显式收紧**：`security.enabled=false` 时行为与今天完全一致；
   `profile=secure` 才启用白名单/fail-closed。
5. **一处策略、多处执行**：同一份 manifest 生成节点配置与 auth server 表，
   避免三套规则漂移。
6. **可审计**：拒绝、认证失败、解密失败、重放、epoch 切换都有计数与日志；
   日志不含密钥。

### 5.2 威胁模型（扩展 07/08）

| 编号 | 攻击者/行为 | 位置 | 手段 | 09 是否覆盖 |
| --- | --- | --- | --- | --- |
| A | 网络未知节点/进程 | 同网段 | 建 session，`declare_subscriber("**")` 收全部 | 密文（L2/L3）；传输认证（L1） |
| B | 同 uid 本地 rogue | 本机 | 枚举 `/dev/shm`、memfd、`/dev/shmem`，按名 attach；fd 通道按 key 请求 fd | 密文 + fd token + 随机段名 + fd-only |
| B' | 同 uid 本地 rogue | 本机 | query RPC service | RPC token + 新鲜度 |
| C | 跨 uid 本地进程 | 本机 | 低权限读段/连 fd | 0600 + uid + DACL（已有） |
| D | 自家程序误配/被入侵 | 本机 | 走 yymw API 订阅/发布非授权 topic | 应用层策略 + key 门禁 |
| **E** | **恶意发布者注入/伪造** | 网络/本机 | 向合法 topic 发伪造数据，冒充某设备 | **部分**：群组 AEAD 防外部；成员伪造需 per-sender MAC（可选） |
| **F** | **重放** | 网络/本机 | 重发旧帧/旧 RPC token | msg_id+nonce 窗口 + RPC 新鲜度 |
| **G** | **降级** | 网络 | 把加密帧改成明文/旧 epoch | AAD + `require_encryption` + epoch 检查 |
| **H** | **元数据侧信道** | 网络/本机 | 观察 topic 名、帧大小、节奏 | 部分：加密 descriptor 隐藏段名；流量分析不覆盖 |

**明确排除**：root/内核级、内存 dump、物理接触、DoS（端点灌满/段耗尽）、
供应链攻击。E 的“成员伪造”默认不在范围内；若业务需要，按 §5.7 开启
per-sender 认证。

### 5.3 身份与信任根

| 层级 | 凭据 | 生成/分发 | 用途 | 生命周期 |
| --- | --- | --- | --- | --- |
| L0 节点身份 | `identity`（如 `cam_front`）+ **每节点 PSK**（32 B 随机） | 产线/刷机带外写入；auth server 持 `identity → psk` 表 | 认证握手、身份绑定 | 长期；泄露即轮换该节点 |
| L1 群组密钥 | 每个 `key_scope` 一把随机 32 B key，按 epoch 版本化 | auth server 生成，按节点 PSK 封装下发 | 数据面 AEAD | `key_rotation_ms`（建议 1 h）或踢人时立即 |
| L2 消息密钥 | 由 L1 key + 12 B nonce 直接用于 AEAD | 本地派生 | 单条消息 | 单帧 |
| 可选 | TLS 证书（CN=identity） | PKI/自签 CA 带外 | 传输准入 | 证书有效期 |

关键约束：

- **PSK 绝不经 yymw/zenoh 网络明文下发**（继承 07 C6）。网络只传
  “被节点 PSK 加密的群组 key”。
- **auth server 持有全部节点 PSK**，是高价值目标；生产建议独立进程/独立
  uid，不与业务 publisher 混部。资源受限时可指定一个可信节点兼任，
  但客户端必须固定 `auth.server_identity`，只信任该身份。
- **identity 必须唯一**；manifest 生成时做冲突检查。

### 5.4 黑白名单策略模型

#### 5.4.1 模式

| 模式 | 语义 | 适用 |
| --- | --- | --- |
| `allow_all` | 不校验（默认，兼容） | 开发调试 |
| `whitelist` | 默认拒绝，命中 allow 才放行 | 生产 |
| `blacklist` | 默认放行，命中 deny 才拦截 | 快速封禁已知主体 |

#### 5.4.2 规则结构

```json5
{
  "deny":  ["replay_tool", "*_test"],          // 身份黑名单；命中即拒绝全部
  "allow": ["fusion", "dvr", "logger"],        // 身份白名单（可选）
  "rules": [
    { "topic": "cam/**",  "dir": "publish",   "identities": ["cam_front"] },
    { "topic": "cam/**",  "dir": "subscribe", "identities": ["dvr", "fusion"] },
    { "topic": "cmd/**",  "dir": "subscribe", "identities": ["cam_front"] },
    { "topic": "diag/**", "dir": "both",      "identities": ["*"], "action": "deny" }
  ]
}
```

- `topic` 使用 zenoh keyexpr 通配语义（`*` 单层、`**` 多层、`$*` 子串），
  不引入第二套通配符。
- `dir`：`publish` / `subscribe` / `both` / `rpc`。
- `identities`：空或 `["*"]` 表示任意已认证身份。
- `action` 缺省为 `allow`；`deny` 规则可覆盖更宽的 allow。

#### 5.4.3 匹配顺序（裁决 07 的“首条命中”与 08 的“deny 优先”）

采用 **deny-first + 列表内首条命中**，算法固定为：

```
decide(identity, topic, dir):
  1. identity ∈ deny（身份黑名单）              → DENY
  2. allow 非空且 identity ∉ allow              → DENY（身份门）
  3. 遍历 rules 中 action=deny 的规则（声明顺序）
       若 intersects(topic, rule.topic) 且 dir 覆盖 且 identity 命中 → DENY
  4. 遍历 rules 中 action=allow 的规则（声明顺序）
       若 topic ⊆ rule.topic 且 dir 覆盖 且 identity 命中 → ALLOW
  5. 按 mode 默认：whitelist→DENY，blacklist/allow_all→ALLOW
```

两条不对称关系是刻意的：

- **allow 用包含**：请求必须是允许集的子集，否则 `**` 会吞掉全部；
- **deny 用相交**：请求只要与封禁集有交集就拒绝，否则在 blacklist
  模式下，`**` 订阅会绕过 `diag/**` 的封禁。

为什么不是 07 的“所有规则首条命中”：一条宽泛的 allow（如 `**`）会
遮蔽后面更具体的 deny，黑名单形同虚设。deny-first 让“封禁”永远生效，
且列表内仍可预测。为什么不用“最长前缀”：keyexpr 不是纯前缀语言，
长度比较会产生反直觉结果。

#### 5.4.4 关键：通配订阅的覆盖检查

只做 `intersects` 不够：规则 `cam/**` 与请求 `**` 相交，若按相交放行，
rogue 用 `**` 就能订阅全部。必须用 **包含关系**：

- allow：请求的 keyexpr 必须是某条 allow 规则的**子集**
  （`rule.topic includes requested`，或两者相等），才允许
  `declare_subscriber`；
- deny：请求与某条 deny 规则**相交**即拒绝（请求是封禁集的超集时，
  一旦放行就会收到被封禁的 topic）；
- 请求 `**` 只有在显式 allow `**` 时才通过；
- 关系判断用 `z_keyexpr_relation_to` / `z_keyexpr_includes`
  （两端均可用，§1.1）。

这条是“应用层白名单”唯一能挡住“自家程序误订阅 `**`”的关键；否则
策略表会被一个通配符绕过。

#### 5.4.5 作用域与 key_scope

策略表负责“意图”，`key_scopes` 负责“密码学成员”：

```json5
"key_scopes": [
  { "name": "video",   "topics": ["cam/**"], "members": ["cam_front", "dvr"] },
  { "name": "control", "topics": ["cmd/**"], "members": ["fusion", "cam_front"] }
]
```

- 每个 scope 一把独立随机 key；成员才分发。
- topic 落在某 scope 内 → 该 topic 强制加密；无 key 的节点
  `create_publisher/create_subscriber` 直接失败（fail-closed）。
- 不用“从共享 salt 派生群组 key”，避免 D2 的跨组推导。
- 显式 member 列表就是“密码学白名单”，比“规则交集推导”可审计。
- **scope 是机密性粒度**：同 scope 成员能解密该 scope 下所有 topic；
  策略表若在 scope 内再 deny 某个 topic，只能阻止应用层调用，挡不住
  成员直接解密。需要更细粒度就拆 scope（每子组一把 key）。
- **scope 之间 topic 不得重叠**；manifest 生成时校验。scope member 必须
  同时有覆盖该 scope topics 的 allow 规则，否则生成失败（防止“有 key
  但策略未授权”或反之）。

### 5.5 强制点矩阵

| 层 | 机制 | 防谁 | rogue 绕过方式 | 平台可用性 | 09 定位 |
| --- | --- | --- | --- | --- | --- |
| L0 网络面收敛 | 绑定业务 IP、关组播 scout、防火墙 | 缩小暴露面 | 同网段仍可连 | 全平台 | S0，零代码 |
| L1 传输准入 | TLS mTLS（证书 CN 白名单） | A：无凭据连不上 | 窃取私钥；同机有证书的进程 | zenoh-c 可用；pico 需补编 mbedtls | S4 纵深 |
| L1' 传输认证 | zenoh `usrpwd` / `pubkey` | A：无凭据连不上 | 窃取口令/私钥 | **仅 zenoh-c**；pico 无 | 可选，Linux/PC |
| L2 认证门禁 | 每节点 PSK + 群组 key 分发 | A/B/D：无 key 读不了 | 窃取 PSK；内存 dump | 全平台（应用层） | **主线 S2** |
| L3 数据面 | AEAD + SHM 密文化 | A/B：拿到段也是密文 | 持 key 成员；内存 dump | 全平台（mbedcrypto） | **主线 S3** |
| L4 本机 | fd token + 段 ACL + DACL + uid | B/C：拿不到 fd/打不开映射 | 同 uid `/proc` 枚举 | Linux/Android/QNX；Windows DACL | S1 |
| L5 应用 | create_* 策略 + 通配覆盖检查 | D：自家程序越权 | 不用 yymw | 全平台 | S1 |
| L6 RPC | attachment token + 新鲜度 | B'/D：拒调用 | 窃取 token | 两端 attachment 可用 | S5 |
| L7 审计 | 计数/日志/告警 | 发现绕过 | 关闭日志 | 全平台 | S1 起持续 |

> 读法：**L2+L3 是“黑白名单”真正的强制层**；L5 只是把策略表达出来并
> 尽早拒绝；L1 是网络侧纵深；L4 是同机侧纵深。任何一层单独都不够。

### 5.6 认证与密钥分发协议 v3

#### 5.6.1 前置

- 每节点有唯一 `identity` 与 32 B PSK；auth server 持全表。
- 客户端固定 `auth.server_identity` 与 keyexpr `yymw/@auth/<domain>`
  （`@` 是 zenoh verbatim chunk，合法；见 zenoh 官方 key expression 规范）。
- 全设备时钟尽量同步；协议以 nonce 缓存为主，时间戳只做辅助。

#### 5.6.2 握手

```
Client(identity=i, psk_i)                    Auth Server(identity=s, 持 {i→psk_i})
  │ 1. AuthReq = { i, nonce_c(16B), scopes[], ts }
  │    mac_c = HMAC-SHA256(psk_i, "req"|domain|i|nonce_c|ts|scopes)
  │ ─────────────────────────────────────────────────────────→
  │                                     2. 查 deny/allow：i 被拒 → 返回 DENY 并审计
  │                                     3. 校验 ts ∈ ±clock_skew（可选）；nonce_c 未见过
  │                                     4. 校验 mac_c（constant-time）
  │                                     5. 仅取 i ∈ key_scopes.members 的 scope key
│                                        （随机 32B，已存在则复用；未授权 scope 不返回）
  │                                     6. nonce_s(16B)
  │                                        k_resp = HKDF-SHA256(psk_i, nonce_c|nonce_s,
  │                                                                 "yymw/auth/resp")
  │ ←── AuthResp = { nonce_s(16B), ct, tag }，其中
  │       ct/tag = AEAD(k_resp, {status, epoch, keys{scope:key}, ttl},
  │                     aad = H(req) || nonce_s) ────────────────
  │ 7. 先读明文 nonce_s → 派生 k_resp → 解密；校验 aad/H(req)；安装 keys（epoch）
  │ 8. 之后：frame = AEAD(scope_key, nonce, plaintext,
  │                      aad = envelope_header_v2 || topic)
```

其中 `H(x) = SHA-256(canonical(x))`，AuthReq/AuthResp 字段按固定顺序编码。
`nonce_s` 明文随响应发送（它不是秘密），客户端先取它再派生 `k_resp`，
避免“密钥依赖密文内字段”的循环。

要点（逐条对应 08 的缺陷）：

| 缺陷 | 09 的修法 |
| --- | --- |
| D1 身份自证 | HMAC 用 **该 identity 的 psk_i**；声称别的 identity 时服务端用对应 psk 校验，rogue 没有该 psk，失败 |
| D2 salt 派生不自洽 | 群组 key 由 server **随机生成**，不用 `HKDF(psk, salt, group)`；salt 只用于本次响应的通道密钥 |
| D3 auth server 可伪造 | 响应密钥 = `HKDF(psk_i, nonce_c‖nonce_s)`；只有 server 和 i 知道 psk_i，其他节点（含持自己 psk_j 的 rogue）无法伪造给 i 的响应；客户端固定 `server_identity`，并拒绝无法解密的响应 |
| D4 踢人与 TTL 冲突 | 踢人 = 移除 manifest + epoch+1 + 只向剩余成员分发新 key；旧 epoch 仅保留 `overlap_ms`（默认 2000 ms，覆盖在途帧），超时拒绝 |
| D5 RPC 可重放 | RPC token 带 `nonce_r + ts + service + epoch`，server 按 identity 缓存 nonce_r 至 TTL；token 绑定 service，不能跨服务重放 |
| D10 时钟/单点 | nonce 缓存为主；server 离线时缓存 key 用到 ttl；新加入/轮换需 server 在线（明示可用性边界） |

#### 5.6.3 轮换、踢人、回滚

- **周期轮换**：`key_rotation_ms` 到期，server 生成新 epoch 的随机 key；
  客户端在 `ttl/2` 时续期自然拿到；publisher 收到新 epoch 后立即切换。
- **踢人**：manifest 移除 identity → server 拒绝其认证；epoch+1；
  剩余成员拿新 key。被踢者最多在 `overlap_ms` 内解密在途旧帧，之后
  新帧不可读。
- **回滚**：server 保留上一 epoch key 仅用于 `overlap_ms` 解密；
  不接受更老的 epoch（防重放/降级）。
- **PSK 泄露**：轮换该节点 PSK（重刷），并 epoch+1；该节点历史流量
  若已被抓包，因无前向保密仍可解密（见边界）。
- **server 重启**：epoch key 必须持久化（加密存储，0600），或重启后
  epoch+1 并强制全网重新认证；两者都不做会导致旧 key 失效、全网中断。

#### 5.6.4 失败处理

| 情况 | 行为 |
| --- | --- |
| 无 PSK / PSK 文件不可读 | 初始化失败（fail-closed），不进入降级 |
| 认证被拒 | `create_*` 失败 + 审计；不缓存任何 key |
| 响应无法解密/AAD 不符 | 丢弃，尝试下一个合法响应；全部失败则拒绝 |
| ttl 到期且无法续期 | 停止使用旧 key；新订阅/发布失败；已有订阅在 `overlap_ms` 后停止解密 |
| epoch 不匹配 | 拒绝该帧，计数 `epoch_mismatch` |

### 5.7 数据面格式 v2（envelope）

#### 5.7.1 布局

```
offset  size  field
0       4     magic = "ZMW2"
4       1     version = 2
5       1     type (Descriptor/InlineCopy/Release/...)
6       2     flags (bit0 encrypted, bit1 descriptor, bit2 sender_signed 预留)
8       8     msg_id
16      4     key_epoch
20      12    nonce
32      4     body_len
36      32    sender_id (UTF-8, NUL 填充)
68      N     body (ciphertext 或 plaintext)
68+N    16    tag (仅 encrypted)
```

- `AAD = header[0..68] || topic`；tag 覆盖 AAD + ciphertext。
- 明文 topic：`flags.encrypted=0`，无 tag；但 `require_encryption=true`
  的 topic 收到 `flags.encrypted=0` 一律拒绝（防 D6 降级）。
- `sender_id` 进 AAD，业务层可据此做发送者校验；这是修复
  `Message::sender()` 语义（当前返回 keyexpr）的载体。
- `msg_id` 进 AAD，防篡改去重键；去重窗口按
  `(sender_id, key_epoch, msg_id)` 维护，不再全局按 msg_id。
- 重放：同一 `(sender_id, epoch)` 下 msg_id 单调递增或窗口去重；
  nonce 由 CSPRNG 生成，同 key 下不重复。

#### 5.7.2 加密位置

| 模式 | 段内内容 | 发送前处理 | 接收端 |
| --- | --- | --- | --- |
| External | 密文 payload | publisher 在 `publish()` 内对段内明文原地加密；descriptor 也走 envelope 加密 | attach 后复制密文 → 解密到新缓冲 |
| Pooled | 每个 slot 密文 | 同上；slot 复用前覆盖 | 同上；池头 refcount 不加密（见边界） |
| Native | 不建议用于加密 topic | 若要支持：在 ZShm 头部预留 68 B，加密后 put | `ZShm` 只读 → 复制后解密 |
| Copy | 堆缓冲 | 直接 AEAD | 直接 AEAD 解密 |

**定稿选择**：加密 topic 默认 `force_external=true`，禁用 Native。
理由：Native 路径没有 envelope 头、接收端只读，改造面大且收益低；
External 已经有 descriptor 控制面，加密位置清晰。代价是 Linux 上
加密 topic 失去 zenoh 原生 SHM 零拷贝，用一次拷贝换机密性，可接受。

#### 5.7.3 `borrow()` 的明文驻留窗口

`borrow()` 返回段内缓冲，应用 memcpy 明文后到 `publish()` 之间有窗口。
09 的约束：

- 加密 topic 的 descriptor **不带可用 name**（`kNameValid=0`,
  `kFdRequired=1`），只能走 fd 通道 + token attach；
- 段名使用随机后缀（不是 `prefix-pid` 可预测格式）；
- `publish()` 第一件事就是原地加密，缩短窗口；
- Windows 无 fd 通道 → 加密 topic 走 Copy 模式（堆加密后发送），
  不落命名映射，避免“按名 attach 读明文”。

这样同 uid rogue 即使枚举 `/dev/shm`，也拿不到可 attach 的名字；
唯一剩余路径是 `/proc/<pid>/maps`（边界，见 §5.17）。

#### 5.7.4 加密 descriptor

敏感 topic 的 `Descriptor` 也放进加密 body：段名、segment id、generation
都被密文保护。订阅端先解密再 attach；无 key 者在 attach 前就失败。
非敏感 topic 保持明文 descriptor，兼容存量。

### 5.8 本机准入（L4）

1. **fd 通道 token 握手（协议 v2）**
   - token 用 **scope key**，不用节点 PSK：client 发送
     `FdAuth{scope, nonce, HMAC(scope_key, "fd"|scope|segment_key|nonce)}`，
     其中 `segment_key = segment_lo|segment_hi|generation`；server 用自己
     持有的 scope key 校验，失败回 `Denied` + 计数 + 断连。
     这样 publisher 不必持有全部节点 PSK（避免把认证服务的高价值密钥
     表扩散到每个业务进程）。
   - 身份字段只作审计；授权单元是 scope（与 `key_scopes` 一致）。
     若业务要求“同 scope 内按 identity 细分 fd 权限”，改用 auth server
     签发的 capability（与 §5.9 同机制），V1 不做。
   - `FdRequest::kVersion` bump 到 2；server 同时接受 v1 仅当
     `fd_token_required=false`（两阶段迁移，见 §5.14）。
   - uid 校验保留（防 C）；token 校验新增（防 B 细分）。
2. **段级 ACL**：`register_segment` 记录 `(segment → scope)`；
   `request_fd` 校验 token 的 scope 与段 scope 一致；Pooled 按池粒度。
3. **段名**：加密 topic 用随机后缀 + fd-only；非加密 topic 可保留
   `prefix-pid`（便于排障），但同 uid 可见（边界）。
4. **Windows 显式 DACL**：`CreateFileMapping` 传 `SECURITY_ATTRIBUTES`，
   DACL 仅含白名单 SID（`ConvertStringSecurityDescriptorToSecurityDescriptor`
   构造）；`OpenFileMapping` 侧不变。加密 topic 在 Windows 走 Copy，
   不创建命名映射。
5. **QNX**：`/tmp/yymw-fd-*.sock` 创建后 `chmod 0600`/`0700`；
   全 root 部署下本机边界退化为“持 token 与否”，明示。
6. **Android**：memfd + fd 通道天然无名字；依赖 per-app uid 沙箱；
   PSK 放 app 私有目录，尽量用 Keystore 包装。

### 5.9 RPC 准入（L6）

RPC 不能用“服务端查 caller PSK”的做法：那要求每个 RPC 服务持有全部
节点 PSK，等于把认证服务的高价值密钥表复制到每个业务进程。改用
**capability（授权票据）+ scope key（载荷加密）** 两段式：

- 认证通过后，auth server 按策略签发 `RpcCapability`：
  ```
  { identity, services[], exp, cap_nonce(16B), mac_cap }
  mac_cap = HMAC(rpc_authority_key, "cap"|identity|services|exp|cap_nonce)
  ```
  `rpc_authority_key` 只在 auth server 与 RPC 服务端之间共享（服务端密钥，
  不扩散到普通节点）。
- 调用时 `get()` 在 **attachment** 放：
  ```
  { cap, nonce_r(16B), ts, service }
  ```
- 服务端 `on_query`：
  1. 读 attachment；缺失 → 拒绝（fail-closed）。
  2. 用 `rpc_authority_key` 校验 `mac_cap`；校验 `exp`、`service ∈ services`。
  3. 校验 `nonce_r` 未见过、`ts` 在窗口内。
  4. 按策略表 `dir=rpc` 复核 identity × service。
  5. 全部通过才调用业务 handler；否则回错误 + 审计。
- 载荷：request/reply 用该 service 对应的 **scope key** 做 AEAD
  （`key_scopes` 可包含 `rpc/**`）；无 scope 的 RPC 默认明文，
  敏感服务必须配置 scope。
- 重放：`nonce_r` 缓存至 `ttl`；同一 nonce 第二次直接拒绝；
  捕获的 capability 不能单独重放（每次请求换 nonce_r）。
- 注意：zenoh query 可能收到多个 queryable 的回复；客户端只接受
  能通过 AEAD/身份校验的那一条，其余丢弃。
- `rpc_authority_key` 泄露 = 可伪造任意 capability；它只部署在可信
  RPC 服务端，不进入普通节点配置；轮换需 auth server 与所有 RPC 服务
  同步（建议随 epoch 轮换）。

### 5.10 统一配置面（SecurityConfig）

在 `Config` 下新增 `"security"` 段（`include/yymw/config.h:88` 目前无此字段；
`src/mw/config_loader.cpp:452-481` 目前不解析）：

```json5
{
  "security": {
    "enabled": true,
    "profile": "secure",              // compat | secure | isolated
    "identity": "cam_front",
    "domain": "vehicle-adas",
    "mode": "whitelist",              // allow_all | whitelist | blacklist
    "deny":  ["replay_tool", "*_test"],
    "allow": ["fusion", "dvr", "logger"],
    "rules": [
      { "topic": "cam/**",  "dir": "publish",   "identities": ["cam_front"] },
      { "topic": "cam/**",  "dir": "subscribe", "identities": ["dvr", "fusion"] }
    ],
    "key_scopes": [
      { "name": "video", "topics": ["cam/**"], "members": ["cam_front", "dvr"] }
    ],

    "auth": {
      "server_identity": "auth-svc",
      "keyexpr": "yymw/@auth/vehicle-adas",
      "psk_file": "/etc/yymw/psk/cam_front.key",   // 0600；禁止明文进配置
      "psk_table_file": "/etc/yymw/psk/psk_table.json", // 仅 auth server；0600
      "rpc_authority_key_file": "/etc/yymw/psk/rpc_authority.key", // 仅 auth server + RPC 服务端
      "ttl_ms": 60000,
      "clock_skew_ms": 30000,
      "epoch_overlap_ms": 2000
    },

    "crypto": {
      "algorithm": "auto",              // auto | aes-256-gcm | chacha20-poly1305
      "require_encryption": true,
      "force_external": true,           // 加密 topic 禁用 Native
      "fallback_copy": false,
      "allow_legacy_plaintext": false,  // 迁移期临时 true，完成后必须 false
      "replay_window": 4096
    },

    "local": {
      "fd_token_required": true,
      "segment_acl": true,
      "windows_dacl": true
    },

    "tls": {
      "enable": false,
      "require_client_cert": true,
      "ca": "/etc/yymw/tls/ca.pem",
      "cert": "/etc/yymw/tls/node.pem",
      "key": "/etc/yymw/tls/node.key",
      "allowed_cns": ["cam_front", "dvr"]
    },

    "audit": {
      "enabled": true,
      "log_denied": true,
      "rate_limit_per_s": 20
    }
  }
}
```

示例按 **auth server 角色**给出；普通节点删去 `psk_table_file` 与
`rpc_authority_key_file`，只保留自己的 `psk_file`。所有凭据文件 0600，
禁止写进 JSON/版本库。

字段语义与默认值：

| 字段 | 类型 | 默认 | 说明 |
| --- | --- | --- | --- |
| `enabled` | bool | `false` | 关闭时完全沿用现有行为；开启后按 `mode` 执行 |
| `profile` | string | `compat` | `secure` 预设：whitelist + require_encryption + fd token + DACL；`isolated` 再加 TLS |
| `identity` | string | 空 | 必填；空则初始化失败 |
| `mode` | string | `allow_all` | 见 §5.4 |
| `deny`/`allow` | array | `[]` | 身份级黑白名单，glob 匹配 |
| `rules[].topic` | keyexpr | — | 子集语义见 §5.4.4 |
| `key_scopes[].members` | array | `[]` | 密码学白名单；空 = 无人有 key |
| `auth.psk_file` | path | 空 | 空时读 `YYMW_PSK_FILE`；都没有则 fail-closed |
| `auth.psk_table_file` | path | 空 | 仅 auth server；`identity → psk` 全表，0600 |
| `auth.rpc_authority_key_file` | path | 空 | 仅 auth server 与 RPC 服务端需要；缺失则 RPC 准入关闭（fail-closed） |
| `crypto.require_encryption` | bool | `true`（secure） | 敏感 topic 拒明文 |
| `crypto.allow_legacy_plaintext` | bool | `false`（secure） | 迁移期临时放行 v1/明文；完成后必须关闭 |
| `local.fd_token_required` | bool | `true`（secure） | 兼容模式可关 |
| `tls.enable` | bool | `false` | 仅 zenoh-c 后端生效；pico 需补编 |

**配置来源单一化**：建议由 `scripts/gen_security_manifest.py`（新增）从
一份 `security.manifest.json5` 生成：
- 每节点 `security.json5`（只含自己的 identity/PSK 路径/规则子集）；
- auth server 的 `psk_table.json`（0600，含全表）；
- 可选 TLS 证书清单。
避免人手维护多份 allow 列表导致漂移。

### 5.11 审计与告警

| 事件 | 计数 | 日志字段 | 告警建议 |
| --- | --- | --- | --- |
| `auth_denied` | per identity | ts, identity, reason, peer | 连续 > N 次 |
| `policy_denied` | per identity/topic/dir | ts, identity, topic, dir | 突增 |
| `decrypt_failed` | per sender/topic | ts, sender, topic, reason | 持续 > 0 |
| `replay_dropped` | per sender | ts, sender, msg_id | 突增 |
| `epoch_mismatch` | per sender | ts, sender, epoch | 持续 > 0 |
| `fd_denied` | per identity | ts, identity, reason | 连续 > N 次 |
| `unknown_identity_join` | — | ts, identity（liveliness） | 白名单外出现即告警 |

要求：日志不含 PSK/key/nonce 明文；拒绝日志限速；计数通过
`Middleware::security_stats()` 暴露，便于测试与运维。

### 5.12 平台落地矩阵

| 平台 | 传输认证（L1） | E2E（L2/L3） | 本机（L4） | 残余风险 |
| --- | --- | --- | --- | --- |
| Linux x86_64 | TLS mTLS（rustls，现成）；或 usrpwd/pubkey | mbedcrypto 子集；External 密文 | POSIX 0600 + 抽象 fd token + SELinux | 同 uid `/proc`；root 外 |
| Android arm64 | pico 需补编 `LINK_TLS=1` + mbedtls 3；否则仅 E2E | 同左；memfd + fd-only | per-app uid 沙箱 + app 私有 PSK | root/越狱设备；同 app 进程 |
| QNX 7.1 | pico 补编 mbedtls（工具链待验证） | 同左；`/dev/shmem` 密文 | `/tmp` socket 0600；全 root 弱 | 全 root 下本机无边界 |
| Windows x64 | zenoh-c 预编译待补；TLS 可用后启用 | 加密 topic 走 Copy（无 fd） | 显式 DACL + PSK ACL/DPAPI | 同用户进程；无 fd 通道 |

### 5.13 分期与验收

| 阶段 | 内容 | 覆盖 | 依赖 | 验收 |
| --- | --- | --- | --- | --- |
| **S0 网络收紧（零代码）** | listen 绑业务 IP（禁 `0.0.0.0` 入生产）、生产关组播 scout、防火墙收敛、PSK 产线烧录脚本 | 缩面 | 无 | 未授权网段无法连接/无 scout 响应；两节点 PSK 指纹一致 |
| **S1 策略与本机加固** | SecurityConfig + 策略引擎（含通配覆盖检查）+ 审计计数；fd token 握手 v2；段级 ACL；Windows DACL；QNX socket 0600 | D + B/C 的 fd 路径 | S0 | ① 同 uid 无 token fd 请求 Denied；② Whitelist 下非授权/过宽 `**` 订阅失败；③ Windows 非白名单 SID 打不开映射；④ 全量 ctest 通过 |
| **S2 认证与密钥分发** | 每节点 PSK 表 + auth queryable 服务端/客户端 + key_scopes + epoch 分发（暂不加密数据） | A/D 的准入 | S1 | ① 伪造 identity 认证失败；② 重放 nonce 被拒；③ rogue 伪造 auth 响应被客户端拒绝；④ allow_all 默认行为不变 |
| **S3 数据面加密** | envelope v2（AAD/epoch/nonce/sender）+ mbedcrypto 子集 + External 密文 + descriptor 加密 + 解密复制 + 轮换/踢人 | A/B 的机密性 + E/F/G | S2 | ① 白名单外订阅 `**` 只收密文；② 段 attach 后读不到明文；③ 改 header/降级被拒；④ 踢人后新 epoch 不可解；⑤ 50/50 数据一致（沿用 README 基准） |
| **S4 传输纵深** | TLS mTLS + CN 白名单 + scout 默认关 + 端点收敛；pico 补编 mbedtls（Android/QNX） | A 的链路准入 | S1（凭据带外原则） | ① 无证书 TCP 连入被拒；② 白名单外 CN 被拒并审计；③ Android 真机 TLS 50/50；④ 无 scout 响应 |
| **S5 RPC 与告警** | query attachment token（nonce/ts/service/epoch）+ reply 加密 + liveliness 白名单外告警 | B'/D + 发现 | S2 | ① 无 token/重放/跨 service 调用被拒；② 白名单外节点入网告警 |

> 顺序理由：S1 无外部依赖，立即降低本机与误配风险；S2/S3 是“黑白名单”
> 的主体；S4 依赖 pico 工具链与证书运维，放后；S5 收口 RPC 与运营。

### 5.14 兼容与迁移

| 变更 | 兼容策略 |
| --- | --- |
| envelope v1 → v2 | subscriber 同时解析 v1/v2；迁移期置 `allow_legacy_plaintext=true`（且 topic 不在 `require_encryption`）才接受 v1；全网升级完成后置 `false` 并复测 T10 |
| fd 协议 v1 → v2 | server 同时接受 v1/v2；`fd_token_required=false` 时接受 v1；迁移分两步：先全网升级库（token 可选），再打开开关 |
| 新增 security 段 | `enabled=false` 时完全忽略；旧配置无需改 |
| 默认值收紧 | 只在 `profile=secure` 下生效；`compat` 保持现状 |
| epoch 切换 | 客户端同时持有当前/上一 epoch，`overlap_ms` 后丢弃；publisher 收到新 epoch 立即切换 |
| 混合版本集群 | 先升级订阅端（能解 v1+v2），再升级发布端（开始发 v2）；回滚时发布端切回 v1，订阅端仍兼容 |

### 5.15 安全测试矩阵（负向）

| ID | 场景 | 期望 |
| --- | --- | --- |
| T1 | 同网段 rogue 用 zenoh API 订阅 `**` | 只收到密文；无 key 无法解密 |
| T2 | 同 uid 进程按段名 attach | 加密 topic 无可用 name / fd-only；即使 attach 也只读密文 |
| T3 | 同 uid 进程向 fd 通道请求 fd，不带 token | `Denied` + 计数 |
| T4 | 跨 uid 进程请求 fd | `Denied`（uid 校验） |
| T5 | Windows 非白名单 SID `OpenFileMapping` | 打开失败 |
| T6 | Whitelist 下 `create_subscriber("**")` | 返回 nullptr + 审计（覆盖检查拒绝） |
| T7 | 非授权 topic `create_publisher` | 返回 nullptr + 审计 |
| T8 | RPC 无 attachment / 重放 nonce / 跨 service | 拒绝 + 审计 |
| T9 | 篡改 envelope header（flags/msg_id/epoch） | tag 校验失败，丢弃 |
| T10 | 敏感 topic 收到 `flags.encrypted=0` | 拒绝（降级保护） |
| T11 | 重放同一帧 | 窗口去重丢弃 |
| T12 | 被踢节点在新 epoch 解密 | 失败；`overlap_ms` 后旧 epoch 也失败 |
| T13 | rogue 节点伪造 auth server 响应 | 客户端无法解密/AAD 不符，拒绝 |
| T14 | 认证请求时钟超窗 | 拒绝并给出明确错误（若启用 ts） |
| T15 | auth server 离线，已认证节点继续收发 | 缓存 key 到 ttl 内正常；新节点加入失败 |
| T16 | 加密 topic 在 Linux Native 模式 | 配置拒绝或强制 External（`force_external`） |

### 5.16 实施落点（文件级）

| 模块 | 改动 |
| --- | --- |
| `include/yymw/config.h` | 新增 `SecurityConfig`（§5.10），`Config.security` |
| `src/mw/config_loader.cpp` | 新增 `apply_security()`；缺省不改行为 |
| `include/yymw/security.h`（新增） | `SecurityPolicy`、`SecurityStats`、`AuthClient` 接口 |
| `src/mw/security_policy.cpp`（新增） | 规则匹配、keyexpr 包含检查、审计计数 |
| `src/mw/middleware.cpp` | `create_*` 前置 `policy.check()`；失败返回 nullptr |
| `src/backend/zenoh/zenoh_auth.cpp`（新增） | auth queryable 服务端 + 客户端（S2） |
| `src/backend/zenoh/zenoh_publisher.cpp` | envelope v2、加密、descriptor 加密、epoch |
| `src/backend/zenoh/zenoh_subscriber.cpp` | 解析 v1/v2、AAD 校验、解密复制、sender_id、去重键 |
| `include/yyshm/envelope.h` | v2 头、AAD 辅助、flags 定义 |
| `src/shm/posix/fd_channel.cpp` | token 握手 v2、段 ACL、QNX socket 权限 |
| `src/shm/windows/win_shm.cpp` | 显式 DACL；加密 topic 不走命名映射 |
| `3rdpart/mbedtls` + `cmake/mbedcrypto.cmake`（新增） | mbedcrypto 子集（AEAD/HKDF/SHA256/DRBG），三平台静态编译 |
| `scripts/gen_security_manifest.py`（新增） | 生成节点配置/PSK 表/证书清单 |

### 5.17 能力边界（诚实声明）

1. **root/内核/物理接触/内存 dump 不在模型内**。持 key 进程被 dump 即失守；
   对抗它需要 TEE/HSM。
2. **同 uid rogue 在 Linux 上可用 `/proc/<pid>/maps` 枚举段**；09 的
   随机名 + fd-only 只挡住“按名 attach”，挡不住 `/proc`。真正边界是
   uid 分离（敏感服务独立 uid）+ SELinux/SEAndroid。
3. **QNX 全 root 部署**下本机边界退化为“持 token 与否”；E2E 仍能保护
   网络面与段内容，但本机进程可读 PSK/内存。
4. **群组内成员可伪造消息**（无 per-sender 认证时）；若业务需要
   防伪造，按 §5.7 `sender_id` + 每发送者 MAC/签名扩展，代价是密钥表与
   算力。
5. **无前向保密**：PSK 泄露 + 历史密文被抓包 → 可解密。需要前向保密时，
   在认证握手中加 X25519 临时密钥（后续版本）。
6. **元数据可见**：topic 名、帧大小、节奏、订阅者出现/消失仍可观察；
   加密 descriptor 只隐藏段名，不隐藏流量分析。
7. **auth server 单点**：离线只影响新加入/轮换；已认证节点靠 ttl 缓存。
8. **加密 topic 失去接收端零拷贝**：一次解密 + 一次复制/订阅者；
   高码率多订阅场景需在目标 SoC 实测（08 §7 的数字不含拷贝）。
9. **Pooled 池头未认证**：`refcount/generation` 是明文，同 uid 可篡改，
   导致 DoS/提前复用；09 用 uid + 随机名 + token 降低，但不消除。
10. **Windows 加密 topic 走 Copy**：没有 fd 通道，无法做“密文命名映射 +
    fd-only”；用拷贝换安全，性能低于 Linux/Android。

### 5.18 开放问题

| # | 问题 | 影响 |
| --- | --- | --- |
| Q1 | zenoh-c 1.10.2 的 `access_control` 在 peer 模式是否部分强制 | 若强制，可多一个协议层选项；否则仍按 router-only 设计 |
| Q2 | pico `LINK_TLS=1` + mbedtls 3 在 QNX qcc / Android NDK 的交叉编译 | S4 的工程量与可行性 |
| Q3 | Android Keystore 包装 PSK 的兼容版本与性能 | S2 的凭据存储 |
| Q4 | Windows zenoh-c 预编译与跨进程 handle 复制 | Windows 加密 topic 能否摆脱 Copy |
| Q5 | auth server 高可用（双活/选举）与 epoch 一致性 | 生产可用性 |
| Q6 | 是否需要 per-sender 认证（业务是否要求防伪造） | §5.7 扩展与否 |
| Q7 | 目标 SoC 的 AES/ChaCha 实测吞吐与拷贝带宽 | 算法与 topic 范围定型 |
| Q8 | 全设备时钟同步条件（NTP/GPTP） | 时间戳新鲜度是否启用 |
| Q9 | pico `matching_status`/liveliness 语义一致性 | 审计告警的可用性 |
| Q10 | mbedcrypto 子集在三平台的体积/编译适配 | S3 依赖 |

---

## 6. 与 07/08 的关系及文档治理

### 6.1 主题对照

| 主题 | 07 | 08 | 09（本文档） |
| --- | --- | --- | --- |
| 威胁模型 | A–D，机密性为主 | A/B/B'/C/D，补 RPC | A–H，补伪造/重放/降级/元数据 |
| 身份体系 | I-1..I-4（证书/token/本机/混合） | 域 PSK | **每节点 PSK + 可选证书** |
| 强制机制 | M-1..M-5 全展开 | A–E 对比，选 E2E | **L1-L4 组合；E2E 主线** |
| 密钥粒度 | per-topic `HKDF(master)` | 群组 key（salt 派生） | **独立随机 scope key，按节点封装** |
| 轮换/踢人 | V1 不做在线 rekey | salt 旋转，TTL 重叠 | **epoch 轮换 + 有界重叠** |
| RPC | 未覆盖 | attachment token | **token + nonce/ts/service/epoch** |
| 默认策略 | AllowAll + 默认收紧 | AllowAll | **AllowAll 兼容；secure fail-closed** |
| SHM 密文化 | L3-4 提出 | §4.4 细化 | **External-only + 解密复制 + 池头边界** |
| 本机加固 | fd token/段 ACL/DACL | 未覆盖 | **S1 完整落地** |
| 分期 | P1–P3 | P0–P4 | **S0–S5（合并并修正顺序）** |

### 6.2 文档状态（治理已完成）

- 原 `07-security-design.md`、原 `08-security-auth-encryption-design.md`：已合并进本文并删除，
  历史见 git。本文即唯一安全设计定稿。
- `01-architecture.md`：§4 的 `<topic>/@shm` 与 `fallback_copy` 描述需与当前代码对齐（已随本次整理更新）。
- `README.md` 文档索引：已更新为 01–09 连续编号。

---

## 7. 变更记录

| 日期 | 变更 |
| --- | --- |
| 2026-12-03 | 文档治理：合并早期 07/08 安全稿进本文并删除，重编号为 `07-security-design.md`（去掉 v3 后缀） |
| 2026-12-02 | 初稿：07/08 逐项评估（含事实修正与协议缺陷 D1–D10）、分歧裁决、09 定稿设计（策略模型/强制点/认证协议 v3/envelope v2/本机与 RPC 准入/配置面/分期 S0–S5/测试矩阵/边界） |