# yymw 进程内类型化消息总线设计（Inproc Typed Bus）

> 状态：**已实现（Phase 1 + Phase 2 核心）**，实现落地与设计取舍见 §14  
> 日期：2026-12-16（§14 落地记录 2026-12-17）  
> 关联文档：`DESIGN.md`、`IMPLEMENTED_FEATURES.md`、`FEATURES_ROADMAP.md`  
> 目标：将单进程内“共享对象零拷贝发布/订阅”的能力纳入 yymw，使同一份算法中间结果可以同时分发给本进程多个线程组件（`std::shared_ptr<const T>`）、同系统其他进程（SHM 描述符 / UDS / TCP）和其他设备（TCP / UDP / 组播 / 路由链）。

---

## 1. 背景与问题

### 1.1 现有 yymw 同进程路径

yymw 已经具备同进程投递能力，但它属于**字节视图**（`Message` / `const void* + size_t`）：

- `Router::routePublish()`（`libyymw/src/backend/core/router.cpp`）在发布时调用 `matchLocal(topic)`，对每个本机订阅者执行 `Message::makeCopy(...)` 后投递到 `CallbackExecutor` 的 lane。即每个本机字节订阅者各自持有一份拷贝。
- `Router::deliverShmLocal()` 在同机 SHM 发布时向本机订阅者共享 `yyshm::SegmentPtr`，实现同进程零拷贝，但回调参数仍是 `Message`（字节视图），不是类型化对象。
- `Publisher::publish()` 在超过 `chunked.threshold` 时还会自动切片分块，本机接收端经 `Subscriber` 重组；该路径面向字节流，不保留 C++ 对象语义。
- 公开 API `Middleware / Publisher / Subscriber` 以及后端扩展接口 `IBackendManager / IPublisherBackend / ISubscriberBackend`（`yymw/backend.h`）均以字节为契约。
- 通配符匹配、ACL、自动建连、远端订阅兴趣、QoS 等均位于 `CoreBackend / TopicRegistry` 中。

### 1.2 yytools `yy::MessageBus` 的能力

`yytools/libyytools/include/yy/message_bus.h` 是纯进程内类型化总线：

- 消息本体为 `std::shared_ptr<const T>`，通过 `std::type_index` 做类型擦除；同一 topic 的多个订阅者共享同一份对象，零拷贝扇出。
- 提供 `subscribe<T>(topic, cb)`、`publish<T>(topic, ptr)`、`emplace<T>`、`acquire<T>`、`acquireFrame<T>/subscribeFrame<T>`；内置按类型帧池（`frame_pool.h`）用于算法定长帧复用。
- 每个订阅有独立 strand（待处理队列 + 调度标志）：同一订阅回调串行 FIFO，不同订阅并行。
- 队列有界，支持 `DropOldest / DropNewest`；所有 API 线程安全、可重入（回调内可再发布/订阅/退订）；回调异常在边界截获并统计。
- 限制：仅支持精确 topic 匹配；无通配符、无序列化、无共享内存/网络传输、无跨进程能力。

### 1.3 实际使用矛盾

算法组件的中间结果（如检测结果结构体、图像帧对象、张量句柄）：

- 本进程其他逻辑线程只需要拿到**对象指针只读共享**，不应序列化或拷贝；
- 其他进程/设备订阅者需要**字节流或 SHM 描述符**。

当前若同时满足两类消费者，只能同时使用 `yy::MessageBus` 与 `yymw::Publisher/Subscriber`：同一份数据要发布两次，主题命名、生命周期、统计和关闭顺序都要维护两套。目标是在 yymw 内统一为**一次类型化发布，自动扇出本地类型视图与跨进程字节/SHM 视图**。

---

## 2. 目标与非目标

### 2.1 目标

| 编号 | 目标 |
|---|---|
| T1 | yymw 提供进程内类型化发布/订阅：`std::shared_ptr<const T>` 零拷贝扇出，语义对齐 `yy::MessageBus` |
| T2 | 同一 topic 可同时存在本地类型订阅者与字节/远端订阅者；一次发布同时服务两路 |
| T3 | 本地类型订阅不触发序列化；只有存在字节/远端兴趣时才按需编码一次 |
| T4 | 支持大帧零拷贝：类型对象可持有 SHM 句柄，本地共享指针、跨进程共享描述符 |
| T5 | 保持现有 `Middleware / Publisher / Subscriber / Message / Config` 公开 API 与行为兼容 |
| T6 | 本地类型总线位于 mw 层，独立于传输后端，对注入的自定义 `IBackendManager` 同样可用 |
| T7 | 复用 yymw 通配符主题语义（`*` / `**` / `#`）与配置体系；进程内类型路径免检（绕开 ACL 黑白名单，见 §5.7/§13） |
| T8 | 支持帧池复用（`acquire<T>` / `emplace<T>`，可扩展 `Frame<T>`），降低算法热点链路分配开销 |
| T9 | 支持单发布者 → 多形态订阅者组合：同进程多线程类型订阅、同进程字节订阅、同系统其他进程、其他设备可在同一 topic 下共存，一次发布统一扇出且互不阻塞 |
| T10 | 同进程传递载体统一使用 `std::shared_ptr<const T>`（共享所有权、线程安全引用计数），不暴露裸指针 API |

### 2.2 非目标

- 不修改 `../yytools` 代码；本设计是将 `yy::MessageBus` 的语义与必要组件内化到 yymw，不引入对 yytools 的运行时依赖。
- 不试图跨进程传递任意 C++ 对象（含指针/STL 容器）本身；跨进程边界仍为显式编码字节或 SHM 描述符。
- 不引入跨进程 C++ 类型自动注册/ABI 协商机制；远端类型校验仅作为可选诊断信息（type tag / schema hash）。
- 不改变现有字节 `Publisher/Subscriber` 的同进程投递语义；两条订阅视图独立叠加。
- 不提供阻塞式队列策略（避免回调内重入发布时自锁）。

---

## 3. 总体架构

### 3.1 分层位置

```
┌──────────────────────────── 应用层 ──────────────────────────────┐
│  Middleware / TypedPublisher<T> / TypedSubscription<T>           │
│  Publisher / Subscriber / Message（既有字节 API，不变）            │
└──────────────────────────────┬───────────────────────────────────┘
┌──────────────────────────────┴── mw 层（新增） ──────────────────┐
│  LocalBus（进程内类型化总线）                                      │
│   - 类型擦除路由表（pattern → typed subs）                         │
│   - 每订阅 strand / 工作线程池 / 溢出策略                          │
│   - 帧池 FramePool<T>（可选阶段）                                  │
│  TypedPublisher<T>（兴趣快照 + 本地多线程扇出 + 按需 Codec → 后端 Publisher）│
│  TypedSubscriber（本地共享指针 + 可选远端 decode，汇入同一 lane）            │
└──────────────┬────────────────────────────────┬──────────────────┘
               │ 按需字节/SHM 发布              │ 本地指针 fanout
┌──────────────┴── IBackendManager（不变）──────┐  （不经过网络核心）
│ CoreBackend / 自定义后端                       │
│  Router / TopicRegistry / ShmPlane / Transport│
└───────────────────────────────────────────────┘
```

设计决策：**本地类型总线放在 `mw` 层而非 `CoreBackend`**

- `CoreBackend` 已承载网络、SHM、去重、relay、QoS、发现/建连等职责；类型化对象路由与其传输职责正交。
- yymw 支持注入自定义 `IBackendManager`；本地类型能力不应只对 core 后端有效。
- `TopicMatcher` 可从 core 抽为公共内部工具，供本地类型路由复用，保证通配符语义完全一致。
- `CallbackExecutor`/Lane 可抽为公共线程调度组件，或 LocalBus 使用独立线程池（见 §5.2）。

### 3.2 单发布、异构订阅者模型

同一 topic 字符串下允许**多种形态的订阅者共存**，发布者只调用一次 `publish`，由 yymw 内部分发计划统一扇出：

| 订阅形态 | 订阅入口 | 回调载荷 | 底层传输 / 交付方式 | 零拷贝特性 |
|---|---|---|---|---|
| 本进程类型订阅（1 个或多个线程） | `subscribe<T>(pattern, cb)` | `std::shared_ptr<const T>` | LocalBus 路由 + per-sub strand；同一对象引用计数共享 | 对象本体零拷贝，仅增加引用计数 |
| 本进程字节订阅（兼容既有 API） | 既有 `createSubscriber(topic, MessageHandler)` | `Message` | 后端 `Router` 本机投递：小帧拷贝 / SHM 共享 `SegmentPtr` | 小帧按现有拷贝，大帧 SHM 共享 |
| 同系统其他进程 | 另一进程的 `subscribe<T>`（带 decode）或既有 `createSubscriber` | 远端侧：字节 `Message` 或解码后的 `shared_ptr<const T>` | 同机 SHM 描述符（`MSG_SHM_DATA` + FdChannel/UDS）优先；小帧或不支持 SHM 时 UDS/TCP 字节拷贝 | 大帧跨进程 SHM 零拷贝；小帧拷贝 |
| 其他设备（跨主机） | 远端节点的 `subscribe<T>` 或 `createSubscriber` | 远端侧：字节或解码后的对象 | TCP 可靠传输 / UDP、组播 BestEffort（大帧自动分块重组）；可经 router 链（`router.peers`）与 relay 聚合扇出 | 不支持跨机 SHM，按现有 `shm.fallback_copy` 回退字节拷贝 |

组合关系的关键性质：

- **发布者无感知**：发布端只面对 `TypedPublisher<T>`，不需要知道本进程有几个线程订阅、是否有其他进程或设备订阅。
- **订阅者互相独立**：每个本地类型订阅有独立有界队列与 strand，慢消费者只影响自身（按 `DropOldest/DropNewest` 丢弃），不阻塞发布线程、不影响其他本地订阅，也不阻塞远端发送队列。
- **按形态选择交付物**：本地类型订阅拿共享指针；字节侧共享**一次编码结果**，由 `Router` 按对端能力分别选 SHM 描述符 / UDS / TCP / UDP / 组播，不按订阅者重复序列化。
- **无远端/字节兴趣时零成本**：只有本地类型订阅时，不编码、不构造帧、不触达后端。

一次 `TypedPublisher<T>::publish(...)` 的处理流程（订阅者组合驱动的分发计划）：

1. **采集订阅者组合（Interest Snapshot → DeliveryPlan）**：查询本进程类型订阅、本进程字节订阅、同系统其他进程（SHM 能力 / 仅 UDS/TCP 拷贝）、其他设备、router 下游聚合兴趣，得到本次发布实际已知的订阅者组合。
2. **按组合与负载特征选择“一份主数据表示”**（详见 §3.6）：
   - **SHM 主表示**：大帧、同系统存在 SHM 传输路径且 T/Codec 支持 SHM 视图 → payload 只写入一片 SHM 区域一次；同系统内所有消费者（包括本进程其他线程组件、同机其他进程）都从同一片区域读取，引用计数挂在 SHM 槽位上，不再对 payload 二次拷贝或额外包一层 shared_ptr。
   - **共享对象主表示**：数据不大、不需要 SHM（或没有 SHM 路径）→ 以 `std::shared_ptr<const T>` 为主表示；同进程订阅者直接共享该指针，若另有字节/其他进程/远端订阅者，则复制/编码**一次**后走网络。
   - **仅非本地字节订阅**：若没有任何本进程类型订阅者，则无需为了本地而构造/保留共享对象，直接编码/复制一次发送即可（若调用方已传 shared_ptr 则只读使用）。
3. **按目标形态分发**：SHM 描述符、UDS、TCP、UDP/组播、router relay 等由 Router 按通道能力扇出；本地类型订阅者拿到与主表示对应的只读句柄（共享对象指针，或指向 SHM 区域的轻量类型化视图）。
4. **远端接收与可选类型还原**：远端仍由现有 `Subscriber` 收 `Message`；类型化订阅若声明 `Remote` 源并提供 `decode`，解码后进入该订阅同一 strand（本地/远端源汇入同一 FIFO，不重复）。

### 3.3 “发布即移交”与对象所有权

- `publish` 后调用方不得再修改对象（所有本地订阅者共享同一对象）。
- `shared_ptr` 引用计数决定对象生命周期；池化对象（`acquire<T>`）在最后一个引用释放时归还帧池。
- 本地类型订阅与字节侧编码都可能读取同一个对象；编码在发布线程（或受控同步路径）完成，不延长对象在本地订阅者之外的额外不确定生命周期。

### 3.4 同进程传递载体：默认使用 `shared_ptr<const T>`，不暴露裸指针

同进程传输看起来可以传 `T*` 或 `const T*`，但无法安全满足“一个发布者 → 同进程多个不同线程组件订阅”的要求，因此**本地类型总线对外只暴露共享指针，不提供裸指针发布/订阅接口**：

| 裸指针的问题 | `std::shared_ptr<const T>` 的解决方式 |
|---|---|
| 生命周期无契约：发布线程栈对象/临时缓冲结束后订阅线程仍访问 → 悬空指针 | 引用计数保证对象在所有本地订阅者释放前存活；订阅者可在回调外拷贝保存 |
| 多个线程订阅时无统一释放时机：谁负责 delete 无法确定，容易出现重复释放或泄漏 | 发布方调用 `publish(std::shared_ptr<const T>)` 移交所有权，最后一个引用归零自动析构/还池 |
| 发布方无法感知订阅方读完，帧池/复用缓冲会被提前改写 | 池化对象由 `shared_ptr` 的自定义 deleter 在最后一个引用归零时回收/清空，可复用内存分配 |
| 回调执行期间退订/关闭/线程切换产生竞态，需要额外手工同步 | `shared_ptr` 自身线程安全（不同实例的读写及引用计数增减安全），跨线程传递/拷贝脱离 Lock 使用 |
| 发布方与订阅方对同一对象有写竞争 | 对外统一为 `std::shared_ptr<const T>`：发布后为只读，业务只读共享；写方在 `publish` 前独占/使用 `acquire<T>()` 可写句柄 |

使用约定：

- 发布 API 签名为 `publish(std::shared_ptr<const T>)` / `subscribe<T>(..., std::function<void(std::shared_ptr<const T>)>)` / `emplace<T>` / `acquire<T>`（返回 `shared_ptr<T>`，发布前可写，发布即移交）。
- 本地广播只复制 `shared_ptr` 控制块引用，不拷贝对象本体；1 个发布者广播给 N 个本地线程订阅者，对象数据只有一份。
- 若需要“事件/轻量标量”级零控制块开销，后续可增加侵入式 `Frame<T>`（仍不是裸指针，带所有权句柄）作为可选进阶 API，不能替代默认共享指针契约。
- `shared_ptr<const T>` 保证对象存活，但要求对象本身在 `publish` 后不再被业务修改；视图是 const，逻辑上只读。
- **SHM 主表示下的引用计数说明**：当大数据走 SHM 路径时，不再额外用 `shared_ptr` 包裹整块 payload；payload 本体在 SHM 槽位中只有一份，生命周期引用计数由 SHM 槽位（`yyshm::RefCount` + attach 引用）维护。交给本进程线程订阅者的是**轻量只读类型化视图句柄**（可由 `shared_ptr` 管理一个小视图对象，或后续采用侵入式 `Frame` 句柄），其职责仅是保证“区域在被本地读者使用期间不会被回收/复用”，不复制也不二次持有 payload 数据。

### 3.5 单发布者 → 多形态订阅者组合的实现方式

实现上把“发布”拆成**分发计划（DeliveryPlan）**与**各通道执行**两层，使组合关系可扩展而不让 `TypedPublisher` 感知具体订阅者：

```text
                ┌──────────── TypedPublisher<T>::publish(输入) ─────────────┐
                │                                                           │
                ├─ 1) InterestSnapshot:                                     │
                │    local_typed_subs = LocalBus.match(pattern)             │
                │    byte_interest    = backend.interest(topic):            │
                │       ├─ 本机 byte 订阅者（非 remote-only）                │
                │       ├─ 同机 peer（SHM 能力 / 仅 UDS/TCP 拷贝）           │
                │       ├─ 远端设备 peer + router/relay 下游聚合兴趣         │
                │       └─ 是否可走 SHM 描述符（peer 同 host 且 kCapShm）    │
                │    结合负载大小 / T 是否 kShmCapable 生成 DeliveryPlan     │
                │                                                           │
                ├─ 2) 选择一份主数据表示（§3.6）:                           │
                │    ├─ ShmFanout：同系统 SHM 有需求且 T 支持 SHM 视图        │
                │    │   → payload 写入 SHM 槽位一次；                        │
                │    │     本进程类型线程读同一片 SHM 的轻量视图；            │
                │    │     同机 SHM peer 走描述符 attach；                    │
                │    │     非 SHM/跨设备生成一份拷贝/描述符后发送             │
                │    ├─ LocalShared：小数据或仅本进程类型订阅                 │
                │    │   → shared_ptr<const T> 共享给本地 N 个线程订阅；      │
                │    │     有字节/远端兴趣时编码/复制一次走 Router            │
                │    └─ RemoteOnly：无本机类型订阅，只有 byte/远端            │
                │        → 直接编码/复制一次，不额外构造本地共享对象          │
                │                                                           │
                ├─ 3) 按形态执行扇出（各订阅/通道互不阻塞）:                │
                │    - 本程序多线程类型订阅：各自 strand/有界队列             │
                │    - 本程序 byte 订阅：Message 拷贝或 SHM SegmentPtr        │
                │    - 同机其他进程：SHM 描述符走 UDS/FdChannel，否则 UDS/TCP│
                │    - 其他设备：TCP 可靠 / UDP、组播 BestEffort（分块重组） │
                │    - router/relay：聚合 SUB 单入口，router 内再扇出         │
                │    - 去重：接收端按 (source_node, seq) 窗口去重             │
                └───────────────────────────────────────────────────────────┘
```

实现要点：

1. **按计划只存一份主数据**：`DeliveryPlan` 决定 SHM 主表示 / 共享对象主表示 / 仅远端字节；不在同一发布中无条件下同时保留两份 payload（除非 T 不支持 SHM 视图，见 §3.6.2 规则 3 的降级）。
2. **一次编码、多路复用**：`Router::routePublish()` 当前已做到同一条消息只 `encodeFrame` 一次再逐 peer `sendToNode`；`routePublishShm()` 只 `serializeDesc` 一次再逐 peer 发送。类型化发布接到该路径后复用该性质，不为每个订阅者重复编码。
3. **通道选择由 Router 决定**：本地类型订阅走 LocalBus；本地/同机/远端字节订阅统一进入 Router，由现有逻辑按订阅者/对端类型选 SHM 描述符、UDS、TCP、UDP/组播。发布者不维护订阅者列表。
4. **大帧 payload 的跨形态共享（ShmFanout）**：当 T 携带 `ShmBuffer` / `yyshm::SegmentPtr`（或池化 slot 句柄）且走 SHM 主表示时：
   - 本地类型线程：（类型化视图句柄）从同一片 SHM 读取，不拷贝 payload；
   - 同机其他进程：只发送 header 字节 + payload 的 SHM 描述符，接收端 attach 同一底层 slot；
   - 跨设备：按现有规则走字节拷贝（`fallback_copy` / 分块），接收端重建 T 或收原始字节；
   - 生命周期：本地视图句柄持有 SHM 槽位引用，跨进程由 `yyshm::RefCount` 控制；共享 slot 必须等到**本地引用与远端引用都释放（并经过延迟回收窗口）**后才允许回收/复用；帧池归还必须挂接在该最终释放点上，不能让发布端在远端仍在读时还池。
5. **异常隔离与返回语义**：`publish` 返回“至少本地成功入队/字节侧发送已提交”，不应因某一路网络失败而回滚本地类型投递；对端发送失败计入对应通道 `dropped`/错误统计，持续提供 `PublishReport`/统计快照用于诊断（计划模式、本地入队数、编码次数、字节侧提交结果、失败原因），避免为了等待远端确认阻塞发布线程。
6. **同机其他进程的两种入口**：本机其他进程可以是“另一个 `Middleware` 进程里的 `subscribe<T>(..., SourceMask::All, Codec)`”（远端 decode 后拿共享指针），也可是既有字节 `createSubscriber`。两者都由后端 `TopicRegistry` 的远端订阅表 / 全局注册表自动建连驱动，订阅发布主题匹配即可。系统内若有 router，远端订阅聚合为 router 单入口，数据只发一份到 router 再在目标系统内 SHM 扇出。

### 3.6 发布时按订阅者组合选择主数据表示（DeliveryPlan）

发布时 yymw 已经能通过订阅表/对端表知道本次 topic 的订阅者组合，因此可以在**编码/拷贝之前**决定使用哪一份主表示，避免“固定地既做本地共享对象，又复制一份到 SHM/网络”的双份数据开销。

#### 3.6.1 订阅者组合输入

| 组合维度 | 来源 | 说明 |
|---|---|---|
| 本进程类型订阅者数量 | LocalBus 路由表（pattern 匹配，含多个线程） | 需要 `shared_ptr<const T>` 或 SHM 类型化视图 |
| 本进程字节订阅者 | core `TopicRegistry` 本机订阅表 | 需要 `Message`（小帧拷贝 / 大帧 SHM 共享） |
| 同系统其他进程（SHM 能力） | 同 host 且已连接/已声明 SUB 的 peer（`kCapShm`） | 可走 `MSG_SHM_DATA` 描述符零拷贝 |
| 同系统其他进程（无 SHM） | 同 host peer 或同机 UDS/TCP 订阅 | 需要 UDS/TCP 字节拷贝 |
| 其他设备 | 跨 host 已连接 peer / router 链下游 | 需要 TCP/UDP/组播字节（大帧分块） |
| router / relay 下游聚合兴趣 | router 上游 SUB 聚合视图 | 发布者只看到 router 一个入口 |

同时结合负载特征：数据总量、是否达到 `shm.threshold`、T/Codec 是否支持 SHM 视图（`kShmCapable`，如 T 携带 `ShmBuffer`/段句柄或 Codec 能提供 header+payload 切分）。组合与特征构成 `DeliveryPlan`（可缓存、随订阅/对端变化失效）。

#### 3.6.2 三种主表示与选择规则

| 主表示 | 触发条件（满足其一） | payload 存放 | 本进程类型订阅者收到 | 字节/其他进程/远端收到 |
|---|---|---|---|---|
| **SHM 主表示** `ShmFanout` | ① 同系统存在 SHM 能力订阅者（同机其他进程）且负载达到 SHM 阈值 / T 支持 SHM 视图；或 ② 同系统 SHM 订阅者与本进程多个线程订阅者共存且希望同源零拷贝 | 仅一份：写入 SHM 槽位/段一次 | 轻量类型化**只读视图**（指向同一片 SHM，不再复制 payload；引用计数挂在 SHM 槽位上） | 同机 SHM peer：描述符零拷贝 attach 同一片区域；同机无 SHM/跨设备：从同一份数据生成**一份**拷贝/描述符后按通道发送 |
| **共享对象主表示** `LocalShared` | 数据不大、不需要 SHM（或同系统无 SHM 路径），且本进程存在类型订阅者 | 一份：`std::shared_ptr<const T>` | 同一个 `shared_ptr<const T>`（引用 +1，不拷贝对象） | 若另有本地 byte / 同机无 SHM / 远端订阅者：复制/编码**一次**后走对应通道；若纯本地类型订阅则**不编码** |
| **仅远端字节** `RemoteOnly` | 本进程无类型订阅者，仅有本地 byte 或同机/远端字节订阅者 | 不需要本地共享对象；直接从调用方输入编码/复制一次 | 无 | 复用同一份编码结果经 Router 扇出；不额外为本地构造共享对象 |

补充规则：

1. **纯本进程且无 SHM 需求**：即使数据很大，也没有必要为了“可能存在的 SHM”而创建 SHM 段；使用 `LocalShared` 共享指针即可（数据本就在本进程一份）。
2. **同系统 SHM 与跨设备并存**：`ShmFanout` 下同系统共享同一片 SHM；跨设备无法 attach，需生成一份字节拷贝（`shm.fallback_copy` / Codec）按现有 TCP/UDP/组播路径发送。注意这份拷贝只在存在跨设备/非 SHM 订阅者时产生一次。
3. **T 不具备 SHM 视图能力时**：任意包含指针/STL 容器的 C++ 对象不能直接放进共享内存给本地当同一对象读取。此时只能采用降级方案：本进程类型订阅者走 `shared_ptr<const T>`，跨进程/其他设备由 Codec 编码一份字节 / SHM 数据发送（即“本地对象 + 跨进程一份字节”的双形态，payload 在本进程与 SHM 各一份无法避免）；若要真正单份零拷贝，算法帧应定义为“可序列化 header + 连续 payload（`ShmBuffer`/段句柄）”，并在本地视图中读取该 payload。该约束必须在类型文档中明确。
4. **无任何订阅者**：按现有 pub/sub 语义直接丢弃并计 `no_subscriber`，不编码、不创建 SHM 段；不提供隐式缓存（需要回看使用 router `HistoryStore`）。订阅者在本发布之后才建立不回溯本次消息。
5. **并发变化语义**：发布开始时取一次订阅者组合快照；发布过程中新增/退订的订阅者不影响本次快照（退订后已入队未执行的消息仍按退订语义跳过）。订阅表/对端表变化时使缓存的 `DeliveryPlan` 失效或升版本。
6. **远端已知订阅者的边界**：这里的“知道有哪些订阅者”指当前**已确认的本机订阅 + 已连接对端上已声明的 SUB + router 聚合的上游 SUB**；不是未来订阅意图，也不保证对端已准备就绪。网络断连/对端未建连时不能假设远端收到；失败只计入对应通道统计。

#### 3.6.3 与现有 yymw 数据面的衔接

- `ShmFanout` 复用 `ShmPlane`（槽位分配/attach/描述符序列化/引用计数）与 `Router::deliverShmLocal` / `routePublishShm` 的扇出逻辑，并扩展本进程类型订阅者也从同一 `Segment`/slot 构造只读视图后入 LocalBus strand；本地 byte 订阅者收到 `Message`（`isShm()==true`）共享同一段。
- `LocalShared` 复用 LocalBus 共享指针扇出；存在 byte/远端兴趣时调用一次 Codec/拷贝后走现有 `Router::routePublish`（或 `routePublishShm`，若 T 支持 SHM 但无同系统 SHM 订阅者时无需走描述符）。
- `RemoteOnly` 不经过 LocalBus 的共享对象生命周期（若调用方传入 `shared_ptr<const T>`，仅临时只读引用，发送提交后即可释放），避免无意义的本地类型队列与引用保活。
- Router 现有的“同一条消息只编码一次、逐 peer 多通道发送”和接收端 `(source_node, seq)` 去重继续保证不会因 SHM/拷贝回退重复投递。

#### 3.6.4 这套设计的收益与代价

**收益**

- 大数据+同系统多消费者（同进程线程、同机跨进程）只存一份：避免“本地 shared_ptr 一份对象 + SHM 再复制一份”的双份内存与拷贝开销。
- 小数据/纯本地链路避免 SHM 槽位、描述符序列化、fd attach、跨进程引用计数的额外开销，只共享指针。
- 仅远端订阅时不做本地共享对象包装，只编码一次直接发送。
- 发布者仍然无感知：调用一次 `publish`，由 `DeliveryPlan` 自动选择表示与通道。

**代价与约束**

- `T`/Codec 需要区分是否支持 SHM 视图；不支持时退化为“本地对象 + 编码一份”，这是 C++ 对象语义与跨进程共享内存的客观边界。
- 本进程类型订阅者回调载荷在主表示不同时可能是“共享对象”或“SHM 类型化视图”；建议用统一只读视图接口封装（如 `TypedFrame<T>`/`SampleView<T>`，提供 `data()`/`isShm()`/`size()`/`operator*` 风格访问，具体 API 见 §11 待定项），或在 T 约定为“header + payload 句柄”后统一保持 `shared_ptr<const T>`。
- SHM 槽位生命周期需同时等待本地视图句柄与远端 attach 引用释放，并配合延迟回收窗口，不能提前还池/覆盖。
- 需要维护可靠的订阅者组合快照与 `DeliveryPlan` 缓存一致性（订阅、对端上下线、router SUB/UNSUB 变化时失效）。
- “当前已知订阅者”存在网络时序与多端动态变化；不提供持久化/历史补发（订阅晚于发布不会收到），与现有 pub/sub 语义一致。

---

## 4. 公开 API 设计

### 4.1 配置：`InprocConfig`

在 `yymw/config.h` 的 `Config` 中新增 `inproc` section，JSON 加载器新增对应解析（默认值向后兼容）：

```cpp
struct YYMW_API InprocConfig
{
    /// 本地类型化总线总开关
    bool enabled = true;

    /// 回调工作线程数（0 按 1 处理）
    std::size_t workers = 1;

    /// 每订阅待处理消息上限（0 按 1 处理）
    std::size_t queue_capacity = 1024;

    /// 队列满策略："drop_oldest" | "drop_newest"（不提供 block）
    std::string overflow = "drop_oldest";

    /// 每类型帧池槽位上限；0 自动取 queue_capacity / 4
    std::size_t pool_capacity = 0;

    /// 是否启用帧池；false 时 acquire/emplace 回退 make_shared
    bool enable_frame_pool = true;
};
```

`LocalBus` 本身应可独立构造和运行（不依赖网络初始化成功），便于单进程程序与单元测试；`Middleware` 内部组合持有。

### 4.2 Middleware 新增入口

保持既有方法与签名不变，新增：

```cpp
class Middleware {
public:
    // ... 既有接口不变 ...

    /// 获取本 Middleware 的进程内类型化总线（可显式共享或单独使用）
    [[nodiscard]] std::shared_ptr<LocalBus> localBus() const;

    /// 创建类型化发布者：本地指针发布 + 按需编码走后端
    template <class T, class Codec = NoCodec<T>>
    [[nodiscard]] std::unique_ptr<TypedPublisher<T, Codec>>
    createTypedPublisher( const std::string& topic, Codec codec = {} );

    /// 创建仅本地类型化发布者（不触达后端，不要求 codec）
    template <class T>
    [[nodiscard]] std::unique_ptr<TypedPublisher<T, NoCodec<T>>>
    createLocalPublisher( const std::string& topic );

    /// 类型化订阅，返回 RAII 句柄；默认仅本地源
    template <class T>
    [[nodiscard]] TypedSubscription<T> subscribe(
        const std::string& pattern,
        std::function<void( std::shared_ptr<const T> )> handler );

    /// 类型化订阅（指定源与远端解码器）
    template <class T, class Codec>
    [[nodiscard]] TypedSubscription<T> subscribe(
        const std::string& pattern,
        std::function<void( std::shared_ptr<const T> )> handler,
        SourceMask sources,
        Codec codec );

    /// 从帧池取可写对象（发布后由帧池/引用计数管理归还）
    template <class T, class... Args>
    [[nodiscard]] std::shared_ptr<T> acquire( Args&&... args );

    /// 就地构造并发布
    template <class T, class... Args>
    void emplace( const std::string& topic, Args&&... args );
};
```

说明：

- `Middleware::createTypedPublisher` 沿用 `initialize()` 前置检查；`LocalBus` 单独使用不要求 `Middleware` 已初始化。
- 多 `Middleware` 实例默认各自独立 `LocalBus`；同进程组件共享时应使用同一 `Middleware` 实例（或 `MiddlewareFactory` 同名实例），或通过 `localBus()` 显式共享同一 `LocalBus`。是否引入进程级默认 domain 见 §11 待定项。
- 类型化发布者创建时应按需同步本机发布 topic 到后端注册表（类似 `createPublisher` 的 `addLocalPub`/`syncRegistryTopics`），保证“类型化发布者 + 远端字节订阅者”能被同机/跨机自动建连发现。

### 4.3 `TypedPublisher<T, Codec>`

```cpp
template <class T, class Codec = NoCodec<T>>
class TypedPublisher
{
public:
    ~TypedPublisher();
    TypedPublisher( const TypedPublisher& )            = delete;
    TypedPublisher& operator=( const TypedPublisher& ) = delete;
    TypedPublisher( TypedPublisher&& ) noexcept;
    TypedPublisher& operator=( TypedPublisher&& ) noexcept;

    /// 发布：按发布时订阅者组合（DeliveryPlan）选择主数据表示并扇出
    /// 传入 shared_ptr 时本地共享该对象；若当前无本地类型订阅者，仅只读用于编码发送
    bool publish( std::shared_ptr<const T> data );

    /// 按值发布：无本地类型订阅时可直接从值编码发送，无需先包 shared_ptr；
    /// 有本地类型订阅时等价于 make_shared<const T>(data) 后共享发布
    bool publish( const T& data );

    /// 就地构造并发布（走帧池 / 按计划物化）
    template <class... Args>
    bool emplace( Args&&... args );

    /// 从帧池获取可写对象
    template <class... Args>
    [[nodiscard]] std::shared_ptr<T> acquire( Args&&... args );

    void shutdown();
    [[nodiscard]] bool isInitialized() const;

    // 统计（诊断）
    [[nodiscard]] std::uint64_t publishedCount() const;
    [[nodiscard]] std::uint64_t localSubscriberCount() const;
    [[nodiscard]] std::uint64_t encodedCount() const;
    [[nodiscard]] std::uint64_t encodeFailures() const;
    [[nodiscard]] ErrorCode lastError() const;
};
```

行为语义：

- `publish(nullptr)` 直接返回（与 `yy::MessageBus` 一致）。
- 发布时先取订阅者组合生成 `DeliveryPlan`（§3.6），选择 `ShmFanout` / `LocalShared` / `RemoteOnly` 主表示后再执行；不再无条件“本地一份 + SHM/字节一份”。
- 本地类型订阅为 0 且仅有字节/远端订阅者时，`publish(const T&)` / `emplace<T>` 可直接编码发送，不必构造本地共享对象；若调用方传入了 `shared_ptr<const T>`，仅作为只读输入使用，提交后不对其额外保活。
- 存在字节/远端兴趣且主表示为 `LocalShared` 时，才会调用一次 Codec 编码；`ShmFanout` 主表示下 payload 已在一份 SHM 中，非 SHM/跨设备接收者仅按需生成一份描述符或拷贝。
- 未提供有效 Codec（`NoCodec<T>`）但存在远端/字节兴趣时：本地类型投递（若适用）仍成功，字节侧跳过并累加 `encodeFailures`/打印告警（或按配置视为错误），不崩溃。
- `localSubscriberCount()` 可查询当前匹配该 topic 的本地类型订阅数量；`encodedCount()` 统计实际执行编码的次数；新增 `fanoutModeCount` / `PublishReport` 可诊断本次实际使用的表示模式（用于验证纯本地零编码、纯 SHM 单份等）。
- 同进程交付载体以 `std::shared_ptr<const T>` 为默认契约（小数据/无 SHM 场景）；SHM 主表示下交付指向同一 SHM 区域的轻量类型化视图句柄（payload 不二次拷贝），不提供裸指针重载。
- 面向“多形态订阅者共存”的诊断能力：发布后可查看本次发布的计划模式、本地类型入队数、是否触发编码、字节侧提交是否成功及失败原因；本地入队与远端发送失败互不回滚。

### 4.3.1 共享指针发布调用方式与类型擦除

#### 1) 常规类型化调用（推荐，编译期安全）

调用方不需要手工做类型擦除，直接创建/传入 `std::shared_ptr<T>` 即可；`shared_ptr<T>` 隐式转换为 `shared_ptr<const T>`（发布后只读约定），转换不拷贝对象、保留原控制块和 deleter：

```cpp
auto pub = mw->createTypedPublisher<DetResult>( "algo/det", DetResultCodec{} );

// 方式 A：已有 shared_ptr<T>（已有代码直接传）
std::shared_ptr<DetResult> r = std::make_shared<DetResult>();
r->score = 0.9f;
pub->publish( r );                      // shared_ptr<DetResult> → shared_ptr<const DetResult>
pub->publish( std::move( r ) );         // 发布即移交，之后 r 为空

// 方式 B：就地构造（推荐，少一次调用方显式 make_shared）
pub->emplace( /* args... */ );

// 方式 C：帧池获取可写对象，填充后发布
auto f = pub->acquire();
f->score = 0.9f;
pub->publish( std::move( f ) );         // shared_ptr<DetResult> → shared_ptr<const DetResult>

// 方式 D：按值发布（由 DeliveryPlan 决定是否物化 shared_ptr）
DetResult v;
pub->publish( v );
```

#### 2) yymw 内部如何“弱化类型”

内部用“`type_index` + `shared_ptr<const void>`”做类型擦除（沿用 `yy::MessageBus::Sample` 模型）：

```cpp
struct Sample
{
    std::type_index type { typeid( void ) };
    std::shared_ptr<const void> data;   // 擦除后的共享对象；控制块/原始 deleter 保留
    std::uint64_t seq = 0;
    std::chrono::steady_clock::time_point stamp {};
    std::string topic;
};

template <class T>
bool publishImpl( const std::string& topic, std::shared_ptr<const T> p )
{
    if ( !p )
    {
        return false;
    }
    Sample s;
    s.type = std::type_index( typeid( T ) );
    s.data = std::shared_ptr<const void>( p );  // 隐式转换，保留控制块与原始 deleter
    // ... 按 DeliveryPlan 投递本地类型订阅 / 编码远端 ...
    return true;
}

// 订阅侧：先比对 type_index，再安全还原
auto typed = std::static_pointer_cast<const T>( s.data );
```

说明：

- `shared_ptr<T> → shared_ptr<const T> → shared_ptr<const void>` 都是零拷贝指针/控制块转换，不移动 `T` 对象本体。
- `shared_ptr<const void>` 仍持有原始 `shared_ptr<T>` 的控制块，最后一个引用释放时会调用正确的 `T` deleter（池化对象则还池）。
- 本地类型订阅匹配依赖 `type` 必须等于具体发布的 `T` 的 `type_index`；不同 `T` 不会互相触发回调（计入 mismatch）。
- 如果发布的是基类接口，`shared_ptr<const IDetResult>` 的 `type` 是基类类型，订阅 `IDetResult` 匹配；若发布的是派生类型 `DetResult`，订阅基类不会自动匹配（需要业务按基类发布或显式转换后再发布）。

#### 3) 运行时弱类型调用方（无法在编译期写出 T）

如果调用方是通用流水线/插件桥接层，编译期拿不到 `T`，可使用类型擦除入口（携带类型标识与已擦除共享指针）：

```cpp
struct ErasedSample
{
    std::type_index type { typeid( void ) };   // 或稳定 TypeKey/type 名
    std::shared_ptr<const void> data;          // 由 shared_ptr<const T> 隐式转换而来
};

// LocalBus / 类型化发布者的擦除入口
bool publishErased( const std::string& topic, ErasedSample sample );

// 订阅擦除入口（由调用方自行保证 T 匹配与转换）
TypedSubscription<void> subscribeErased(
    const std::string& pattern,
    std::type_index type,
    std::function<void( std::shared_ptr<const void> )> handler );
```

调用示例：

```cpp
std::shared_ptr<DetResult> p = std::make_shared<DetResult>();
ErasedSample es;
es.type = std::type_index( typeid( DetResult ) );
es.data = std::shared_ptr<const void>( p );   // 等价于已有 weak/erased 视图，类型信息放在 es.type
mw->publishErased( "algo/det", std::move( es ) );
```

- 远端/字节侧仍需要该类型的 Codec：建议由 `TypedPublisher<T>` 导出/生成擦除发布句柄（内部捕获 T 的 `type_index` 与 Codec 编码函数），避免运行时再注册 Codec；`publishErased` 只适合纯本地类型化或调用方已持有对应擦除编码器的情况。
- 跨模块/插件场景建议使用稳定 `TypeKey`（字符串或显式注册的数值/哈希）而非裸 `std::type_index`，规避不同 DSO 的 `type_info` 不一致（见 §8.3）。

#### 4) 关于 `std::weak_ptr` 与“弱化类型”的区别

- `publish` 不接受 `std::weak_ptr`：发布后对象生命周期必须由共享所有权保证，否则回调执行前对象就可能过期。若调用方只有 `weak_ptr`，需先 `auto p = w.lock(); if (p) pub->publish(p);`。
- 订阅者若只希望在回调内临时读取、不延长对象生命周期，可在回调内自行保存 `std::weak_ptr<const T>(p)`；但这是订阅者侧的可选观察策略，不能替代发布时传入的 `shared_ptr`。
- “弱化类型”本设计指**类型擦除**（`shared_ptr<const T>` → `shared_ptr<const void>` + `type_index/TypeKey`），不是 `weak_ptr` 的弱引用语义。

### 4.4 `LocalBus` 与订阅句柄

`LocalBus` 负责纯进程内类型路由，接口对齐 `yy::MessageBus` 的核心能力，并支持通配符：

```cpp
class YYMW_API LocalBus
{
public:
    explicit LocalBus( InprocConfig opts = {} );
    ~LocalBus();

    // 多实例而非全局单例；由 Middleware 或调用者持有
    template <class T>
    TypedSubscription<T> subscribe(
        const std::string& pattern,
        std::function<void( std::shared_ptr<const T> )> handler );

    template <class T>
    void publish( const std::string& topic, std::shared_ptr<const T> data );

    template <class T, class... Args>
    void emplace( const std::string& topic, Args&&... args );

    template <class T, class... Args>
    [[nodiscard]] std::shared_ptr<T> acquire( Args&&... args );

    template <class T>
    [[nodiscard]] LocalBus::PoolStats poolStats() const;

    [[nodiscard]] LocalBusStats stats() const;
    [[nodiscard]] std::size_t subscriberCount( const std::string& pattern ) const;
    void close();
};

// 类型化订阅 RAII 句柄：析构/reset 自动退订，可安全晚于 LocalBus 析构
template <class T>
class TypedSubscription
{
public:
    TypedSubscription() = default;
    TypedSubscription( TypedSubscription&& ) noexcept;
    TypedSubscription& operator=( TypedSubscription&& ) noexcept;
    ~TypedSubscription();

    void reset();
    [[nodiscard]] std::uint64_t mismatchCount() const;
    explicit operator bool() const;
};
```

`TypedSubscription<T>` 内部持 `weak_ptr<LocalBusState>` + 订阅实现 `shared_ptr<SubBase>` + id，行为对齐 `yy::Subscription`：可移动不可拷贝；退订不等待在途回调，未执行的已入队消息被跳过。

`LocalBus` 的发布/订阅接口只接受/交付 `std::shared_ptr<const T>`：多个不同线程的订阅者可以各自在回调中持有同一对象；即使某订阅者退订、发布线程退出或回调被延迟调度，对象也会因引用计数保持有效，直到最后一个持有者释放。

### 4.5 Codec / 编码接口

跨进程不能传 C++ 指针对象，必须显式编码。提供可分级的 Codec 定制点：

```cpp
/// 无编码器标记：仅适合纯本地类型化发布
template <class T>
struct NoCodec {};

/// Codec 可声明的能力/特性（或以 traits 特化提供）
/// - kShmCapable：T/Codec 支持“可序列化 header + 连续 payload（ShmBuffer/段）”的 SHM 视图
/// - kShmThreshold：按大小决定是否进入 SHM 主表示（默认取 shm.threshold）
struct DetResultCodec
{
    static constexpr bool kShmCapable = false;

    bool encode( const DetResult& v, std::vector<std::uint8_t>& out ) const;

    // 可选：远端字节还原为 T（SourceMask 含 Remote 时需要）
    bool decode( const yymw::Message& m, DetResult& out ) const;
};

/// 进阶：大帧走“header + ShmBuffer”借用/描述符路径，声明 kShmCapable=true
struct FrameCodec
{
    static constexpr bool kShmCapable = true;
    bool encode( const Frame& v, yymw::Publisher& pub ) const;
    // 或者：
    // bool encode( const Frame& v, ShmBuffer& out ) const;
    // 可选：从 SHM 描述符/段构造供本地线程读取的类型化只读视图
    bool viewFromShm( const yymw::Message& m, FrameView& out ) const;
};
```

约定：

- 只有字节侧/远端有兴趣时才调用 `encode`，且一次发布最多编码一次，复用同一份字节结果给后端多发。
- 默认不提供任意类型的隐式 `memcpy` 编码；可提供显式启用的 `TrivialCodec<T>`，仅允许 `std::is_trivially_copyable_v<T>` 的 POD，并声明仅适用于同 ABI、同字节序环境。包含指针、STL 容器、`cv::Mat` 的类型必须显式实现 Codec。
- 类型化订阅需要同时接收远端源时，提供 `decode(const Message&, T&)`；解码后消息进入该订阅同一 strand，保证本地源与远端源在该回调上串行 FIFO。
- 跨进程不校验 C++ `type_index`；可在编码头中可选写入稳定类型名/schema hash 做诊断告警。

### 4.6 大帧零拷贝模型

推荐模式：**T = 轻量元数据 + 大负载句柄**

```cpp
struct AlgoFrame
{
    FrameHeader header;            // 可序列化的小元数据
    yymw::ShmBuffer payload;       // 或 yyshm::SegmentPtr / 池化 slot 句柄
};
```

- 当 `DeliveryPlan` 选择 `ShmFanout`（大帧且同系统存在 SHM 传输需求）：payload 本体只写入 SHM 槽位/段一次；本进程类型订阅者拿到的是指向同一片 SHM 的**轻量类型化只读视图句柄**（不再对 payload 做 shared_ptr 二次包装或拷贝），同机其他进程通过描述符 attach 同一片区域，跨设备/无 SHM 订阅者才生成一份字节拷贝。
- 当仅本进程类型订阅（无同系统其他进程/设备需要）：即使数据很大也不必创建 SHM，采用 `LocalShared`，`std::shared_ptr<const T>` 直接共享。
- 跨进程/跨设备只发送 `header` 字节 + payload 的 SHM 描述符（复用 `Publisher::publish(ShmBuffer&&)` 与 `routePublishShm`）；异机不支持 SHM 时按现有 `shm.fallback_copy` 回退拷贝。
- T 本身不整体跨进程，不要求其 C++ 布局可移植；跨进程可移植性由 header 的显式序列化和 payload 原始字节保证。
- 生命周期：最后一个本地视图句柄/共享指针引用与远端段引用都释放后回收资源；需核对与现有 `yyshm` 引用计数、池化 slot 延迟回收（`pool_retire_grace_ms` / `retire_grace_ms`）的配合。

---

## 5. 内部设计

### 5.1 LocalBus 核心组件

直接内化 `yy::MessageBus` 已验证的模型：

| 组件 | 设计 |
|---|---|
| `State` | 路由表、统计、工作线程池、帧池注册表；由 `shared_ptr` 持有，句柄持 `weak_ptr` |
| 路由表 | `pattern → vector<weak_ptr<SubBase>>`；发布时用 `TopicMatcher` 匹配（支持 `*`/`**`/`#`）；可优化为精确 topic 缓存 + 通配符列表两级 |
| `Sample` | `std::type_index type;` 载荷句柄（共享对象 `std::shared_ptr<const void>` 或 SHM 区域类型化只读视图句柄）`; std::uint64_t seq; stamp; topic;` |
| `SubBase` | 虚接口 `deliver(Sample)` / `drain(State&)`；含 `active`、`mismatch`、`strand_mutex`、`pending` 队列、`scheduled` 标志 |
| `SubImpl<T>` | 校验 `s.type == typeid(T)`，不匹配累加 mismatch；否则入 strand；drain 时 `static_pointer_cast<const T>` 执行回调，截获异常 |
| 帧池 | 每类型一个 `FramePool<T>`（按 `type_index` 注册，写时复制快照无锁读）；`acquire<T>` 复用槽位，池满回退/扩展并计数 |
| 统计 | `published / delivered / no_subscriber / type_mismatch / callback_errors / dropped / pool_acquire / pool_fallback` |

与 `yy::MessageBus` 的差异点：

1. **通配符**：使用 yymw `TopicMatcher` 语义（`*` 一层、`**`/`#` 任意层），回调可通过订阅信息获知实际发布 topic（`Sample` 可增加 `topic` 字段，或在 `TypedSubscription` 回调重载中提供，便于通配订阅区分实际 topic）。
2. **类型不匹配统计**：同一 topic 发布不同类型 T 时，已有订阅类型不符只累加 mismatch，不触发回调。
3. **ACL**：进程内类型路径**免检**——`LocalBus::publish` / `subscribe` 不接 ACL 引擎，不应用 `Config::acl` 的任何黑白名单（同进程代码即信任边界，见 §5.7 与 §13）。
4. **可选类型键**：支持自定义稳定 `TypeKey`（字符串/hash）替代/补充 `std::type_index`，规避插件/DSO 场景下 typeinfo 跨模块差异（见 §8.3）。

### 5.2 线程与调度

两种可选实现策略：

- **方案 A（推荐）**：LocalBus 自带工作线程池与 per-subscription strand，线程数与队列容量由 `InprocConfig` 配置。优点是与传输后端解耦、可独立运行、可复用 `yy::MessageBus` 实现；缺点是进程内多一套线程池（通常 1~2 个线程）。
- **方案 B**：把 `CallbackExecutor` / `Lane` 抽成 mw 层公共组件，core 后端与 LocalBus 共享线程池。优点是线程更少、回调调度统一；缺点是需要改动 core 内部并暴露内部工具，且 LocalBus 独立使用时仍需自带池。

落地建议：先按方案 A 实现，后续如需统一线程模型再抽公共 executor；二者对公开 API 无影响。

语义保证：

- 回调统一在工作线程异步执行，不在 `publish` 调用线程直接执行。
- 同一订阅串行 FIFO（strand 中任意时刻至多一个 drain 任务在线程池）；不同订阅可并行。
- 所有公开 API 线程安全、可重入：回调内可以再发布、再订阅、退订；`publishSample` 在释放路由锁后再投递。
- 队列满策略：`DropOldest` / `DropNewest`，无 `Block`（防止回调内重入发布时自锁）。
- `close()`：拒绝新发布/新订阅，等待在途 drain 任务排空后停止工作线程；不销毁帧池（保证 `poolStats()` close 后仍可读）；不可在工作线程回调内调用 `close()` 或销毁 `LocalBus`。

### 5.3 订阅者组合驱动的分发计划与按需编码

`TypedPublisher<T>` 每次发布先查询当前订阅者组合（InterestSnapshot），结合负载特征选择主数据表示（§3.6），再执行对应通道扇出：

```text
publish(input):
  if input 为空: return false

  # 0) 订阅者组合快照 + 计划选择（一次查询；可命中按 topic 缓存的计划）
  snap = {
      local_typed        = local_bus.matchLocalTyped(topic),      # 本进程多线程类型订阅
      local_byte         = backend 本机字节订阅数量（排除 remote-only 代理）
      same_host_shm_peers= 同机 kCapShm 且已声明 SUB 的对端数量
      same_host_copy_peers = 同机无 SHM / 仅 UDS/TCP 的订阅者
      remote_peers       = 跨 host 已连接订阅者 / router 下游聚合兴趣
  }
  size = input 字节大小 / T 声明的 payload 大小
  shm_capable = codec.kShmCapable && T 能提供 SHM 视图
  plan = choosePlan(snap, size, shm_capable, config.shm.threshold):
      # 见 §3.6.2
      # SHM 主表示：存在同系统 SHM 订阅者 && 负载较大/策略要求 && shm_capable
      #   若同系统有 SHM 能力 peer 但本机无类型订阅者？仍可由 SHM 主表示服务，
      #   本机 byte 订阅者共享同一 SegmentPtr
      # 共享对象主表示：需要本机类型订阅 && 不走 SHM 主表示
      # 仅远端字节：无 local_typed

  match plan.mode:

    case ShmFanout:
        # payload 只写入一片 SHM 槽位/段一次（从 T 的 payload 获取/直接分配）
        shm_slot = ensureShmPayloadWrittenOnce(input)
        # 同系统所有消费者从同一片 SHM 读取，payload 只有一份
        for sub in snap.local_typed:
            view = makeTypedShmView(shm_slot, sub.T)   # 轻量只读视图/句柄，持有 slot 引用
            sub.enqueue_view(view)                     # 各自 strand 异步回调
        if snap.local_byte:
            backend_deliver_local_shm(shm_slot)        # Message(isShm()==true) 共享 SegmentPtr
        if snap.same_host_shm_peers or snap.remote_peers or snap.same_host_copy_peers:
            descriptor = codec.encodeHeaderOrDesc(shm_slot)   # 一次序列化描述符/header
            backend_publish_shm(descriptor)            # Router: 同机 SHM 描述符多发；
                # 同机无 SHM / 跨设备按 fallback_copy 用同一份字节拷贝发送
        # 若无任何本地类型订阅且无 SHM peer（纯本地 byte/无订阅）不会进入此模式

    case LocalShared:
        # 本地共享对象为主表示（小数据/无 SHM 路径）
        if !hasLocalTyped(snap):
            # 无本地类型订阅者时不必保留共享对象，转 RemoteOnly 处理
            等价于进入 RemoteOnly 分支
        else:
            obj = materialize_shared_ptr(input)        # 发布即移交；同进程 N 个订阅者共享
            for sub in snap.local_typed:
                sub.enqueue_shared(obj)                # 引用 +1，不拷贝 T
            if hasByteConsumers(snap):                 # local_byte / same_host / remote / router
                encoded = codec.encode(*obj)           # 最多一次；失败不影响本地投递
                backend_publish(encoded)               # Router 按目标通道多发

    case RemoteOnly:
        # 无本机类型订阅者，只有 byte/同机/远端；不需要本地共享对象生命周期
        encoded = codec.encode(input)                  # 从值/输入直接编码一次
        backend_publish(encoded)                       # Router 按目标通道多发

  return 提交结果（计划模式 + 各通道提交汇总；单路远端失败不回滚其他路）
```

后端兴趣查询：

当前 `IBackendManager / IPublisherBackend` 没有该能力，建议新增可选虚函数（默认保守返回“有字节兴趣”以兼容自定义后端）：

```cpp
/// 订阅/对端兴趣快照（按 topic 精确查询；通配 pattern 需在后端按匹配语义返回）
struct ByteInterest {
    bool local_byte = false;               // 本机 byte Subscriber 存在（排除 remote-only 代理）
    std::size_t same_host_shm_peers = 0;   // 同机 kCapShm 且声明订阅的对端数
    std::size_t same_host_copy_peers = 0;  // 同机其他需要字节拷贝的订阅者数
    std::size_t remote_peers = 0;          // 跨设备/跨 host 订阅者数
    bool relay_downstream = false;         // router/relay 下游聚合兴趣
};

virtual ByteInterest byteInterest( const std::string& topic ) {
    return ByteInterest { true, 0, 0, 0, false };  // 保守默认
}
```

`CoreBackend` 实现：

- 本机字节订阅：`TopicRegistry::matchLocal(topic)` 中存在非 remote-only 的字节订阅者；
- 同机 SHM peer：`peers` 中 `host_id == ctx.host_id` 且 `caps & kCapShm` 且该 peer 的订阅声明匹配 topic；
- 同机拷贝 peer：同机非 SHM 或仅 UDS/TCP 的匹配订阅者；
- 远端：`peersMatching(topic)` 中跨 host 的匹配对端；router/relay 视图标记下游聚合兴趣；
- 可按 topic 缓存 `ByteInterest`/`DeliveryPlan`，在 SUB/UNSUB、对端上下线、router 聚合变化时通过版本号失效或回调更新（性能优化项）。

优化收益：

- 纯本地小数据链路（`LocalShared`，仅本地类型订阅）：共享指针零拷贝、零编码、不触达后端。
- 纯本地大数据链路（仅本进程多个线程订阅）：无需创建 SHM，直接共享 `shared_ptr`。
- 大帧 + 同系统 SHM 消费者（`ShmFanout`）：payload 只存 SHM 一份，本地线程从同片 SHM 读取，同机其他进程描述符零拷贝；跨设备才产生一份字节拷贝。
- 仅远端订阅（`RemoteOnly`）：不额外构造本地共享对象，直接编码一次发送。

### 5.4 多形态组合下的去重与一致性

当同一条发布同时命中本进程多线程类型订阅、本进程字节订阅、同机其他进程与跨设备订阅时：

1. **本地类型与远端互斥不重复**：类型化订阅默认只注册 LocalBus（`SourceMask::Local`）；当 `SourceMask` 含 `Remote` 时，它在 backend 注册的是 remote-only 代理订阅（跳过 `Router::routePublish`/`deliverShmLocal` 的本机回环投递），只接收来自远端 DATA/SHM 的消息并解码后投递回该订阅 strand。因此一次本地 `publish<T>` 不会让该订阅收到“指针 + 字节”两份。
2. **本进程既有字节订阅**：由 backend 的本机投递路径接收（小帧拷贝 / SHM 共享），与类型化订阅是两条独立视图；若业务同时注册两者，应按设计接收两份不同形态的数据，文档明确。
3. **同机 SHM 与 `fallback_copy` 并存**：沿用现有接收端 `DedupWindow` 按 `(source_node, seq)` 去重，同一条消息不会因同时走描述符帧与拷贝帧而重复投递。
4. **router/relay 形态**：系统内存在 router 时，下游兴趣聚合为 router 单入口，发布者只向 router 发一份；router 收到后在本机/本系统按目标拓扑继续 SHM/UDS/TCP 扇出，仍受去重窗口保护，避免路由链回声。

### 5.5 避免同进程重复投递（SourceMask 语义）

现状：`Router::routePublish()` 会把本机字节发布投递给本机所有匹配的 `Subscriber`。当类型化订阅为了接收远端而向 backend 注册代理订阅时，本地 typed publish 经 backend 发布可能使同一逻辑订阅收到两次（本地指针路径 + 本地字节回环）。

解决方案：

1. 给 `CoreBackend` 的 `LocalSub` 增加“跳过本机发布回环”标志（remote-only）；仅接收远端 DATA / SHM 路径，不参与 `routePublish` / `deliverShmLocal` 的本机投递。
2. 类型化订阅按 `SourceMask`：
   - `Local`：只注册 LocalBus；
   - `Remote`：只注册 backend（remote-only 代理）+ 解码后投递到 LocalBus 该订阅的 lane（或独立 typed sink）；
   - `All`：LocalBus 注册 + backend remote-only 注册；本地源与远端解码源都汇入同一订阅 strand，保证单回调 FIFO 且无重复。
3. 既有字节 `Subscriber` 与类型化订阅是两个独立订阅对象，同时订阅同一 topic 时分别收到字节拷贝与类型化指针（两条视图的正常叠加），在文档中明确。

### 5.6 远端接收与类型还原

- 远端仍以现有字节 `Subscriber`/backend 路径进入：解码前不得走分块重组（若大帧走 SHM 描述符，解码/还原可直接基于 `Message::segment()`；若走字节分块，需要由现有 `Subscriber::onBackendMessage` 重组后再解码，或让 remote-only typed 代理复用 `ChunkReassembler`）。
- `decode(const Message&, T&)` 将字节/SHM 视图还原为 `T`；对于“T = header + ShmBuffer”的大帧模型，远端解码可只解析 header，并将 `Message::segment()`/descriptor 包装进 `T` 的 payload 句柄，实现接收侧零拷贝。
- 解码失败的统计与告警单独计数，不向业务回调投递无效对象。

### 5.7 ACL、注册表与配置

- **进程内免检（已定）**：`LocalBus::publish` / `subscribe` **绕开所有授权黑白名单**——不接 ACL 引擎，不应用 `Config::acl` 的节点/IP/topic 任何 allow/deny 规则，也不受 auth key 约束。同进程内的代码即信任边界，进程内分发无对端概念，ACL/凭证在此没有作用对象。既有字节路径的 `createSubscriber` topic ACL 生效点（`core_backend.cpp:2999`）不受影响、维持原状。
- **跨进程/跨设备 auth key（§13 部署简化模型）**：节点注册自身时附带一组 key；握手（HELLO）时 key 校验/计算匹配则可互操作，不匹配则拒连。auth key 只作用于跨进程/跨设备边界，与进程内免检原则配套，详见 §13。
- **注册表/自动建连**：`createTypedPublisher` 在存在后端时调用 `addLocalPub(topic)` + `syncRegistryTopics()`；`subscribe<T>` 若 `SourceMask` 含 `Remote` 则向 backend 注册 pattern（走现有 `broadcastSub` 与 `syncRegistryTopics`）。纯本地 `createLocalPublisher` 可在配置关闭注册，避免无意义的网络发现。
- **JSON 配置**：在 `config_loader.cpp` 新增 `inproc` section 解析与校验（未知字段 warning、缺省值兼容）。

---

## 6. 配置与示例

### 6.1 JSON 配置示例

```json
{
  "inproc": {
    "enabled": true,
    "workers": 2,
    "queue_capacity": 1024,
    "overflow": "drop_oldest",
    "pool_capacity": 0,
    "enable_frame_pool": true
  }
}
```

### 6.2 使用示例：本进程多线程 + 跨进程/跨设备订阅

```cpp
auto mw = std::make_unique<yymw::Middleware>();
mw->initialize(cfg);

// 本进程多个逻辑线程组件：各自 subscribe，同一对象共享读取，零拷贝
auto subRender = mw->subscribe<DetResult>(
    "algo/det",
    []( std::shared_ptr<const DetResult> r )
    {
        renderOverlay( *r );
    } );

auto subLogger = mw->subscribe<DetResult>(
    "algo/det",
    []( std::shared_ptr<const DetResult> r )
    {
        logResult( *r );
    } );

// 本进程旧式字节订阅者（可选，继续接收 Message；与类型订阅是两条独立视图）
auto byteSub = mw->createSubscriber(
    "algo/det",
    []( const yymw::Message& m ) { /* ... */ } );

// 同系统其他进程 / 其他设备：各自在远端节点订阅同一 topic
// - 同机进程若支持：类型化订阅 subscribe<DetResult>(..., SourceMask::All, Codec)
// - 或既有字节订阅 createSubscriber("algo/det", handler)
// 自动发现/建连由 registry/beacon/router 完成，发布端无需配置订阅者

// 一次发布同时服务以上所有订阅形态
auto pub = mw->createTypedPublisher<DetResult>(
    "algo/det",
    DetResultCodec{} );

auto r = pub->acquire();
r->score = 0.9f;
// ... 填充 r ...
pub->publish( std::move( r ) );
// 本进程两个类型订阅：共享同一个 shared_ptr<const DetResult>，不编码
// 本进程字节订阅 / 同机进程 / 远端设备：仅存在对应兴趣时编码一次，
// 由 Router 按各自通道（inproc byte / SHM 描述符 / UDS / TCP / UDP）分发
```

### 6.3 使用示例：大帧（SHM 零拷贝）

```cpp
struct CameraFrame
{
    FrameHeader header;
    yymw::ShmBuffer payload;  // 大块像素数据
};

struct CameraFrameCodec
{
    bool encode( const CameraFrame& f, yymw::Publisher& pub ) const
    {
        // 发送 header 字节 + payload ShmBuffer（描述符路径）
        // 实际接口可按最终确定的 Codec 形态实现
        return publishHeaderAndShm( f.header, f.payload, pub );
    }
};

auto pub = mw->createTypedPublisher<CameraFrame>(
    "camera/front", CameraFrameCodec{} );
auto frame = pub->acquire();
frame->header = makeHeader();
frame->payload = pub->borrowPayload( width * height * 3 );
fillPixels( frame->payload.data() );
pub->publish( std::move( frame ) );
```

### 6.4 多形态订阅者组合的数据形态对照

以 `pub->publish(shared_ptr<const CameraFrame>)` 为例（本进程 2 个类型订阅线程、1 个本地字节订阅、同机进程 B 支持 SHM、同机进程 C 无 SHM、远端设备 D 经 router 链）：

| 订阅者 | 实际收到 | 数据是否拷贝对象/载荷 | 路径 |
|---|---|---|---|
| 本进程线程 1 / 线程 2（`subscribe<CameraFrame>`） | 同一个 `shared_ptr<const CameraFrame>` | 否（仅控制块引用 +1） | LocalBus → 各自 strand |
| 本进程旧式字节订阅 | `Message`（大帧 `isShm()==true`，共享段；小帧拷贝） | 小帧拷贝 / 大帧共享段 | Router 本机投递 |
| 同机进程 B（SHM 能力） | `Message`（SHM 描述符 attach 后为零拷贝 `SegmentPtr`；若带 decode 则还原为 `shared_ptr<const CameraFrame>`） | payload 零拷贝，仅 header 字节 | Router `routePublishShm` → UDS/FdChannel 描述符 |
| 同机进程 C（无 SHM 或小帧） | `Message` 字节拷贝（可 decode 为 T） | 字节拷贝 | Router → UDS/TCP |
| 远端设备 D | `Message`（经分块重组）或 decode 后的 T | 跨设备必须字节拷贝 | Router → TCP/UDP/组播 → router relay/链 |

其中只需一次 `Codec` 编码（生成 header + payload 描述符或字节），由 Router 按每条目标的实际能力和拓扑复用同一编码结果。

在上述组合存在同机 SHM 能力进程时，`DeliveryPlan` 选择 `ShmFanout`：本进程两个类型订阅线程也直接读取同一片 SHM 的只读视图，而不是把 payload 再包一份 `shared_ptr` 拷贝；若没有同机其他进程/设备消费者，同样的负载会走 `LocalShared`，不创建 SHM，直接共享 `shared_ptr<const CameraFrame>`（其中 payload 本身只存一份）。

---

## 7. 兼容性与迁移

### 7.1 与现有 yymw 的关系

**结论：现有 yymw 字节 API 的调用代码不需要修改；新增类型化 API 是可选增量。** `DeliveryPlan` 是 yymw 内部的分发策略变化，对既有调用方透明。

| 现有调用/对象 | 是否需要修改调用代码 | 说明 |
|---|---|---|
| `Middleware()` / `initialize(Config)` / `initialize(json)` | 不需要 | `Config` 增加 `inproc` 字段且默认值可用；旧 JSON 不含 `inproc` 段时按默认值工作；`inproc.enabled=true` 不要求网络初始化成功 |
| `createPublisher(topic)`、`Publisher::publish(const void*, size)`、`publish(string)`、`borrow(size)`、`publish(ShmBuffer&&)` | 不需要 | 签名与语义不变；内部继续走现有 Router（同机 SHM 描述符/拷贝/UDS/TCP/多播），可选内部接入兴趣快照优化但不改变语义 |
| `createSubscriber(topic, MessageHandler)`、`LegacyHandler`、`Message` 所有访问器/元数据 | 不需要 | 回调签名、`Message` 字段、通配符、分块重组、去重、统计保持兼容 |
| `RpcClient` / `RpcServer` / 发现 / ACL / `flush` / `stats` / `localNodes` | 不需要 | 与 DeliveryPlan 无直接 API 变化 |
| 自定义 `IBackendManager` 后端实现 | 不需要改实现即可继续工作（源码级） | 新增的兴趣查询能力为可选虚函数，默认保守返回“有字节兴趣”；若不能提供兴趣组合，类型化发布退回常规本地+字节发送路径；如增加虚函数需重新编译自定义后端 |
| yytools `yy::MessageBus` 调用 | 不需要 | 保持独立可用；若要使用统一 yymw 能力，再迁移到 `LocalBus` / `Middleware::subscribe<T>` / `createTypedPublisher<T>`（新 API，不强制） |

代码示例对比（已有代码无需改动）：

```cpp
// 原有字节发布/订阅：保持原样
auto pub = mw->createPublisher("camera/front");
auto sub = mw->createSubscriber("camera/front", [](const yymw::Message& m) {
    handle(m.data(), m.size());
});
pub->publish(buf, len);

// 新需求：同进程多线程类型订阅 + 跨进程/跨设备共存，才使用新增类型化 API
auto typedSub = mw->subscribe<DetResult>("algo/det", [](std::shared_ptr<const DetResult> r) {
    consume(*r);
});
auto typedPub = mw->createTypedPublisher<DetResult>("algo/det", DetResultCodec{});
typedPub->publish(std::make_shared<DetResult>(...));
```

内部/兼容注意点：

- 现有同进程字节投递（`Router::routePublish` 的 local match、`deliverShmLocal`）保留；类型化发布者经字节后端的按需路径命中本机既有字节订阅者时，按现有拷贝/分块/SHM 路径投递。
- 现有字节 `Publisher` 发布的是字节，无法在无 Codec 的情况下还原为本地类型 T，因此不会自动投递给本地 `subscribe<T>`；需要本地类型视图的组件应改用类型化发布者（或提供解码桥接，属于业务显式选择）。反之旧 `Subscriber` 仍能收到类型化发布者编码后的字节（若存在字节兴趣）。
- 新增头文件独立（如 `yymw/typed_bus.h`、`yymw/typed_publisher.h`、`yymw/frame_pool.h`），不改变既有函数签名；仅 `config.h` 的 `Config` 追加 `inproc` 字段、后端接口可能追加可选虚函数：
  - **源码级兼容**（重新编译即可）；
  - **二进制/ABI 级不保证兼容**：`Config` 结构体大小变化、类虚表变化要求应用与 `libyymw` 使用同一版本头文件重新编译；若必须与旧二进制库/旧插件混用，需要把新增配置和可选能力做成独立扩展接口或版本协商（Phase 2 评估）。

### 7.2 与 `yy::MessageBus` 的关系

- 语义吸收：类型擦除 `Sample`、`SubImpl<T>`、per-sub strand、溢出策略、帧池（`acquire/emplace`）、统计项。
- 不直接链接/包含 yytools：yymw 保持零第三方依赖与独立跨平台构建（Linux / Android / QNX / Windows）；相关头文件在 yymw 内重新实现或移植。
- 迁移方式：原使用 `yy::MessageBus` 的组件可逐步改用 `yymw::LocalBus` 或 `Middleware::subscribe<T>/createTypedPublisher<T>`；纯单进程场景可直接用 `LocalBus`，无需网络配置。
- `yy::MessageBus` 与 yymw 新接口同进程载体一致，均为 `std::shared_ptr<const T>`（帧句柄形态 `Frame<T>` 为可选扩展），迁移不改变对象所有权语义。

---

## 8. 风险与边界

### 8.1 跨进程类型安全

- 本地 `std::type_index` 只在进程内有效，不能用于跨进程校验。
- 跨进程数据格式完全由 Codec 决定；若需防呆，可在编码头中记录 schema 版本/类型名，接收侧不匹配时计数告警或丢弃，但不在本设计中强制。
- 对任意 C++ 对象做裸 `memcpy` 跨进程仅在同 ABI/字节序/无指针成员时成立，必须显式启用，默认禁止。

### 8.2 大帧生命周期

- `ShmFanout` 模式下，本进程多个类型订阅线程的视图句柄与同机远端 attach 共享底层 slot；需确保回收时机不早于最后一个本地视图/远端引用释放，并与现有 `yyshm::RefCount`、延迟回收窗口配合验证。
- 若同一 SHM slot 既要给本地视图句柄使用又要走远端 descriptor，需避免“本进程还池后远端/本地线程仍在读”的竞争；帧池归还只能挂接在“本地视图句柄 + 远端引用均归零并过延迟窗口”的最终释放点上，必要时本地帧池与 SHM 槽位统一管理或保持独立生命周期。
- `LocalShared` 模式下对象本体只由本地 `shared_ptr` 引用计数保活；与远端无关，发布线程不得在 `publish` 后继续改写。

### 8.3 DSO / 插件边界

- `typeid(T)` 在 `-fvisibility=hidden` 或多个共享库/静态库实例下可能出现不唯一的 `type_info`，导致模板订阅匹配失败；`std::shared_ptr` 的 deleter 也要求对象所在 DSO 在引用释放前保持加载。
- 缓解：统一公共类型头可见性；提供可选稳定 `TypeKey`；文档约定持有类型化消息期间不能卸载提供该类型/析构器的动态库。

### 8.4 双重接收与并发语义

- 同一逻辑消费者同时创建 `subscribe<T>` 与 `createSubscriber` 会收到两份不同视图的数据；文档明确按需选一种，或明确这是两条独立订阅。
- 类型化订阅同时接收本地源与远端源时，两者在回调中的相对顺序不承诺全局一致，仅保证进入同一订阅后串行 FIFO。

### 8.5 性能与编码开销

- 需要确认订阅者组合/字节兴趣查询的成本；CoreBackend 本地订阅匹配已有锁与线性匹配，热点 topic 可缓存 `ByteInterest`/`DeliveryPlan`（在 SUB/UNSUB、对端上下线、router 聚合变化时失效或版本递增），或在 TypedPublisher 创建/订阅变化时维护兴趣计数（需要后端通知机制，可作为后续优化）。
- 本地类型扇出（`LocalShared`）每条消息每次回调一次 `shared_ptr` 控制块操作，帧池化后稳态仅剩控制块开销；`ShmFanout` 下本地回调持有轻量 SHM 视图句柄，仍有一次引用/释放计数开销，但 payload 只存一份。
- 共享指针只复制控制块引用，但每个在途消息会增加原子引用计数操作；高吞吐本地 hot topic 如达到瓶颈，可评估批量/侵入式句柄优化，但不得破坏生命周期安全。

### 8.6 多形态订阅者组合下的隔离性

- **慢本地类型订阅者**：各自有界队列 + strand；队列满按自身策略丢帧并计数，不阻塞发布线程和其他本地订阅者，也不影响字节/远端通道。
- **网络/远端阻塞或失败**：本地类型投递已在 `publish` 中完成入队/视图提交，远端发送交给现有后端队列/传输线程；某一路对端失败只计入对应通道丢弃/错误统计，不回滚本地类型投递，也不阻塞其他对端。
- **编码失败 / SHM 分配失败**：`LocalShared` 主表示下仅影响字节/远端通道，本地类型订阅照常收到共享对象；`ShmFanout` 主表示下若 SHM 分配失败应带明确错误返回/或按配置降级（如回退 `LocalShared` + 字节拷贝），不得产生半初始化状态。
- **同一 topic 多发布者/多订阅者动态变化**：发布时采集订阅者组合快照与 `DeliveryPlan`；订阅者在发布后新增不会收到历史消息，退订后已入队未执行消息按退订语义跳过（与 `yy::MessageBus` 一致）；对端上下线/SUB 变化使计划缓存失效。
- **跨形态一致性边界**：不承诺不同订阅者之间的全局顺序或同刻到达；仅保证每个订阅自身回调串行 FIFO。同一条消息跨类型视图与字节视图共享同一 `seq` 便于关联诊断。

---

## 9. 分阶段实施计划

### Phase 1：本地类型总线核心（✅ 已完成，见 §14）

- 新增 `InprocConfig` 与 JSON 解析。
- 新增 `LocalBus` / `TypedSubscription<T>` / `TypedPublisher<T, NoCodec<T>>`（本地路径）。
- 路由表支持 yymw 通配符；实现 per-sub strand、队列溢出、统计、RAII 生命周期、线程池。
- `Middleware::localBus()`、`createLocalPublisher<T>`、`subscribe<T>`（仅本地）、`acquire<T>/emplace<T>`。
- 测试：
  - 多线程并发 publish/subscribe/unsubscribe 安全；
  - 同订阅 FIFO 顺序、不同订阅可并行；
  - 回调内重入发布/订阅/退订；
  - 订阅句柄先于/晚于 Middleware 析构；
  - 类型不匹配与队列溢出统计；
  - 通配符 `*`、`**`、`#` 与 topic 元数据；
  - 帧池复用与 fallback 统计。

### Phase 2：订阅者组合分发计划、Codec 与远端类型订阅（✅ 核心已完成，见 §14；计划缓存待后续）

- `Codec<T>` 接口、`TrivialCodec<T>` 显式陷阱门与 `kShmCapable` 能力声明。
- 后端新增 `byteInterest(topic)`（返回本地 byte/同机 SHM/同机拷贝/远端/router 下游组合；默认保守兼容），TypedPublisher 据此生成 `DeliveryPlan`：实现 `ShmFanout` / `LocalShared` / `RemoteOnly` 选择与执行。
- `CoreBackend` 支持 remote-only 本地订阅标志；`TypedSubscription<T>` 支持 `SourceMask` 与远端 `decode`，本地/远端源汇入同一 lane。
- 类型化发布者同步本机发布主题到注册表，保证自动建连；`DeliveryPlan`/`ByteInterest` 可按 topic 缓存并在订阅/对端变化时失效。
- 增加“单发布者 → 多形态订阅者”组合测试用例与可选 `PublishReport` 诊断。
- 测试：
  - 计划选择：纯本地小数据 → `LocalShared` 且 `encodedCount()==0`；仅远端/字节 → `RemoteOnly` 且不保留本地共享对象；大帧 + 同机 SHM 订阅者 → `ShmFanout` 且本地类型视图与远端共享同一片 SHM；
  - 本地 typed 多线程（≥2 个不同线程订阅）+ 本机 byte + 同机其他进程（SHM / UDS）+ 远端设备（TCP/UDP）多形态订阅共存；
  - 同一次发布所有形态都收到且仅一份，无重复投递、无回环；
  - 远端 decode 与跨进程收发（含通配符）；
  - T 不支持 SHM 视图时的降级路径；SHM 分配失败/编码失败降级或错误返回；
  - 无订阅者时丢弃且不编码、不创建 SHM；订阅者/对端变化后计划缓存正确失效；
  - 慢本地订阅者/网络失败不影响其他形态；
  - 进程内免检：配置了 `Config::acl` 黑名单/白名单（deny_topics 命中等）时，LocalBus 路径的发布/订阅仍全部放行；既有字节路径 ACL 生效点不受影响；
  - 自定义后端注入时 LocalBus 仍可用。

### Phase 3：帧池内化与大帧 SHM 视图零拷贝（⚠️ 部分完成：简化 `FramePool<T>`、`shmBufferView`、`ShmFanout` 本地视图已落地；`Frame<T>/FrameBox`、demo/迁移说明延后，见 §14.3）

- 内化/移植 `FramePool/FrameBox/Frame<T>`（或先提供 `acquire<T>/emplace<T>`，后续提供 `subscribeFrame<T>` 零分配句柄）。
- 实现 `ShmFanout` 本进程类型订阅的 SHM 只读类型化视图句柄：与同机远端 attach 共享同一片 SHM；本地 `Message`（`isShm()==true`）与类型化视图共享同一 `SegmentPtr`/slot 引用计数。
- 提供“元数据 + ShmBuffer/池化 slot”大帧示例与 Codec 接入：本地类型线程读同一片 SHM，远端 SHM 描述符零拷贝；评估与 `yyshm` 池/Slot 生命周期协同及压力测试。
- 补充 demo（含同进程多线程 + 同系统进程 + 远端设备组合演示）、用户文档及从 `yy::MessageBus` 迁移说明。

---

## 10. 测试与验收要点

| 类别 | 验收点 |
|---|---|
| 基本功能 | 同进程类型化发布/订阅按 topic 匹配，`shared_ptr<const T>` 零拷贝共享（同一对象地址一致） |
| 通配符 | `a/*/c`、`a/**`、`a/#` 行为与 yymw `TopicMatcher` 一致；回调可获取实际 topic |
| 线程安全 | 多线程并发发布/订阅/退订无崩溃、无数据竞争（TSAN/压力测试） |
| 顺序 | 同一订阅严格 FIFO；不同订阅并发执行 |
| 重入 | 回调内再次 publish/subscribe/unsubscribe 不死锁 |
| 队列 | `DropOldest/DropNewest` 行为与 dropped 计数正确 |
| 生命周期 | 订阅句柄晚于 Middleware/LocalBus 析构安全；回调持有的对象引用延长对象生命周期 |
| 类型安全 | 同 topic 不同类型 T 不触发错误回调，mismatch 统计正确 |
| 分发计划选择 | 小数据纯本地 → `LocalShared` 零编码；仅远端/字节 → `RemoteOnly` 不构造本地共享对象；大帧 + 同系统 SHM → `ShmFanout`；无订阅者 → 丢弃不编码；T 不支持 SHM 正确降级 |
| 按需编码 | 仅本地订阅时零编码零后端调用；存在字节/远端订阅时每发布最多编码一次 |
| 双面 | 一次 publish 同时被本地 typed（指针/视图）与本地/远端 byte（消息）收到，无重复投递 |
| 多形态组合 | 单发布者一次发布 → 本进程多个多线程类型订阅 + 本进程 byte 订阅 + 同机其他进程 + 远端设备均按预期收到；只需一次主数据表示/编码、各形态互不阻塞、失败不回滚本地投递 |
| 共享指针所有权 | 单发布者广播给 N 个线程订阅者共享同一对象（地址一致、引用计数正确）；订阅者拷贝保留后发布端释放仍安全；池化对象在所有持有者释放后回收 |
| SHM 单份零拷贝 | `ShmFanout` 下本进程多线程类型视图与同机跨进程描述符指向同一片 SHM（验证数据地址落于同段、无 payload 二次拷贝）；本地引用与远端引用全释放并过延迟窗口后才回收，无 use-after-free |
| 兼容性 | 既有 `demo`/ctest/单机/跨机用例全部保持通过；自定义后端注入路径无回归 |
| 配置 | `inproc` JSON 缺省兼容旧配置，非法字段/值有告警校验；SHM 阈值/策略配置生效 |

---

## 11. 待评审确认项

> 2026-12-17 落地决议（对应 §14）：1）每 `Middleware` 懒创建一份独立 `LocalBus`；2）`subscribe<T>` 默认仅本地，远端需显式 `SourceMask::Remote/All` + Codec；3）先提供 `encode(T, vector)` + `shmSize/encodeShm/decode`，借用式编码延后；4）采用“T 持有 header + `ShmBuffer`/段句柄”模型，统一返回 `shared_ptr<const T>`（选项 ①）；5）Phase 1 即提供简化 `FramePool<T>`（`shared_ptr<T>` 形态），`Frame<T>` 延后；6）暂用 `std::type_index`，不引入 `TypeKey`；8）`publish` 保持 `bool` + `TypedPublisher`/`LocalBus` 统计；9）字节侧复用既有自动建连/注册表通告，不新增隔离前缀；10）选择选项 ①；11）仅当同系统 SHM 对端存在 + Codec `kShmCapable` + `borrow` 实际返回 SHM 时走 `ShmFanout`，暂不新增强制/禁用开关，纯本地走 `LocalShared`；12）当前每次发布实时查询 `ByteInterest`，缓存与失效通知延后；13）进程内已免检，§13 auth key 仍为独立待评审项。

1. **本地总线域**：默认每 `Middleware` 一份独立 `LocalBus`（推荐），还是需要进程级默认共享 domain，使同进程不同 `Middleware` 实例默认互通？
2. **类型化订阅默认源**：`subscribe<T>` 默认仅本地（零成本，推荐），远端需显式 `SourceMask::Remote/All` + Codec；还是默认 `All` 要求所有订阅提供 Codec？
3. **Codec 形态**：是否 Phase 2 同时支持“编码到字节缓冲”和“直接写 `Publisher`/`ShmBuffer` 的借用式编码”，还是先简单字节接口、Phase 3 再补大帧借用接口？
4. **大帧对象约定**：是否正式采用“T 持有 header + `ShmBuffer`/段句柄，跨进程只传 header 字节 + 描述符”的模型，并统一解决其生命周期/回收？
5. **帧池节奏**：Phase 1 是否即内化 `acquire<T>/emplace<T>`（简化 API 统一），还是先做普通 `shared_ptr<T>`，帧池与侵入式 `Frame<T>` 延后？
6. **类型键**：是否需要提供自定义 `TypeKey` 作为 `std::type_index` 替代（针对插件/DSO 场景），还是先约定类型可见性并观察实际使用？
7. ~~**本地 ACL**：本地类型路径是否强制复用 `Config::acl` 的 topic 规则，还是提供 `inproc` 开关单独控制？~~ **已定（2026-12-17）**：进程内类型路径绕开所有授权黑白名单（免检），不接 ACL 引擎，见 §5.7。
8. **发布返回/诊断形态**：`publish` 是否保持简单 `bool` 并另提供 `PublishReport`/统计查询，还是直接返回包含本次 `DeliveryPlan` 模式、本地入队与各通道提交结果的报告结构？
9. **多形态订阅者发现**：类型化订阅者（`SourceMask::All`）在字节侧的兴趣是否与既有字节订阅等价参与自动建连/注册表主题通告（默认应是），是否需要单独的 `inproc` 主题前缀或隔离域避免本地类型 topic 触发无意义跨机建连？
10. **类型化回调载荷统一形态**：`ShmFanout` 下本进程类型订阅者收到的 SHM 只读视图与 `LocalShared` 下的 `shared_ptr<const T>` 如何统一暴露？推荐确定一种：① 约定 T 为“header + payload 句柄”，两种模式都返回 `shared_ptr<const T>`（payload 在 SHM 时不复制）；② 提供统一只读视图句柄 `TypedFrame<T>`/`SampleView<T>`（`isShm()`/`data()`/`operator*`）。
11. **SHM 主表示选择策略**：除“存在同系统 SHM 订阅者 + 达到 `shm.threshold` + `kShmCapable`”外，是否允许 `InprocConfig`/topic 级策略强制 SHM 或强制禁用 SHM；纯同进程多线程订阅是否永远走 `LocalShared`（推荐是）。
12. **计划缓存与失效接口**：`DeliveryPlan`/`ByteInterest` 是每次发布实时查询（简单、慢）还是缓存并按订阅/对端事件失效（后端需提供变化通知或版本号）；自定义后端如何提供字节兴趣快照（默认保守有字节）？
13. **部署简化（§13）**：“进程内免检”已定（第 7 项）。剩余待定：① 跨进程/跨设备 auth key 握手是否采纳；② auth key 线格式扩展（HELLO 可选尾字段）与旧对端兼容策略（双方空 key 互通还是收紧拒绝）需定稿。

---

## 12. 结论

- yymw 已有同进程字节投递与同机 SHM 零拷贝，但缺少类型化共享对象视图；`yy::MessageBus` 补齐了单进程语义但无法跨进程。
- 在 `Middleware` 层组合 `LocalBus`，发布时通过**订阅者组合快照（InterestSnapshot）生成 DeliveryPlan**，选择一份主数据表示：
  - `ShmFanout`：大帧 + 同系统 SHM 需求 + T 支持 SHM 视图时，payload 只写入一片 SHM，本进程多个线程组件也读取同一片 SHM 的类型化视图（引用计数挂 SHM 槽位），同机其他进程描述符零拷贝，跨设备才生成一份拷贝；不再额外保留一份本地 shared_ptr 拷贝。
  - `LocalShared`：小数据/无 SHM 路径时，用 `std::shared_ptr<const T>` 共享给本进程多线程订阅者；有字节/远端订阅者时复制/编码一次走 Router，纯本地零编码。
  - `RemoteOnly`：无本进程类型订阅者时，直接从值/输入编码一次发送，不构造无意义的本地共享对象。
- 同进程载体不暴露裸指针：默认共享指针，SHM 主表示下为指向共享区域的轻量只读视图句柄（payload 不重复持有）。同系统其他进程走 SHM 描述符 / UDS，其他设备走 TCP/UDP/组播/路由链，各订阅形态独立背压、异常隔离、无重复投递。
- 部署授权模型（§13）：**进程内类型路径绕开所有授权黑白名单与 auth key（已定）**；跨进程/跨设备拟采用 auth key 握手（节点附带 key 集合、HELLO 交集判定，待评审），与既有 topic ACL 分工并存。
- 实现按三阶段推进：先落地本地类型总线与帧池基础，再实现订阅者组合分发计划、按需编码与远端类型订阅，最后完善大帧 SHM 单份零拷贝、视图生命周期与多形态组合测试。

---

## 13. 部署简化：进程内免检 + 跨进程/跨设备 auth key

> 决策状态：**进程内免检已定（2026-12-17）**——同进程 pub/sub 绕开所有授权黑白名单与 auth key；**auth key 握手模型待评审**。
>
> 思路：进程内订阅者始终允许（不受黑名单/白名单/auth key 约束）；跨进程与跨设备使用 auth key——节点注册自身时附带一组 key，握手时 key 校验/计算匹配则可互操作，不匹配则不能互操作。

### 13.1 可行性结论

**可行，且与现有架构高度兼容**。理由（基于现有代码事实）：

1. **HELLO 线格式已有可选尾字段扩展位**。现有格式（`frame_codec.h:156-161`）：
   `name_len u8 | name | uuid16 | host_id | caps u32 | endpoint | udp_endpoint(可选) | ipc_endpoint(可选) | system_id(可选)`。
   `udp_endpoint`/`ipc_endpoint`/`system_id` 均为“可选尾字段，缺省=空”，`decodeHello` 按存在性解析。auth key 可照此追加为又一个可选尾字段（如 `auth u16+bytes`），**旧对端缺省为空 → 按现有行为互通，向后兼容**。
2. **握手校验点已存在，替换成本低**。TCP 通道收到 `MSG_HELLO`（`tcp_transport.cpp:426`）后回调 `onPeerUp`（`core_backend.cpp:1323`），其中第一道闸门就是 `acl.allowPeer(name, remote_ip)`（`core_backend.cpp:1335`），拒绝即 `tcp->closeNode`。auth key 校验可加在同一位置，复用“校验失败→关连接”的现成路径。
3. **进程内路径天然无对端概念**。`LocalBus` 分发不经过 ACL、不经过 HELLO，"进程内始终允许"是自然结果，不需要额外放行逻辑；同机跨进程 SHM 已有 `SO_PEERCRED` uid 校验（`fd_channel.cpp:283`）作为独立防线，与 auth key 正交。
4. **部署模型确实更简单**。现状 ACL 需要在每个节点维护全局节点名/IP 名单（`AclConfig` 六个名单），且名单是启动时静态加载、无运行时更新 API；key 集合模型把授权决策变为"对端自带凭证"，部署侧只需保证 key 分发，不维护名单。

### 13.2 建议的 key 语义

节点注册（`Middleware::initialize` 配置或代码 API）附带一组 key，握手时取交集判定：

```
规则：本地 key 集合 K_local 与对端 key 集合 K_peer 交集非空 → 允许互操作；
     交集为空 → 关闭连接（复用 onPeerUp 的 closeNode 路径），统计拒绝原因。
缺省：双方都未配置 key → 保持现状互通（向后兼容，可选收紧为拒绝）。
```

- key 是**不透明字节串**（部署上可以是口令、证书指纹、`hmac(node_id, secret)` 等），中间件只比较、不解释内容，与 DESIGN §1.2"不内置 TLS/加密、预留扩展点"一致。
- 可选加强：key 带 `key_id` + `expires_at`，支持轮换；校验从"相等"升级为"HMAC 签名"（对端用 secret 对 `name+uuid+nonce` 签名，防重放），但 Phase 1 建议只做集合交集，签名留扩展点。
- topic 维度 ACL（`allow_topics`/`deny_topics`）与 key 维度正交：key 决定"能不能连"，topic ACL 决定"能连上之后能订什么"，两者可并存，也可在简化部署中把 topic ACL 留空全放行。

### 13.3 进程内免检的影响与边界

| 事项 | 结论 |
|---|---|
| 进程内类型化 pub/sub（LocalBus） | **始终允许，绕开所有授权黑白名单**：不查 `AclConfig` 任何维度（节点/IP/topic），不受 key 约束（同进程代码即信任边界）——已定 |
| 进程内既有字节路径 | `createSubscriber` 的 `acl.allowTopic` 生效点（`core_backend.cpp:2999`）是既有行为，本设计不改动其语义；免检承诺针对新增的 LocalBus 路径，避免对存量部署产生行为变化。若未来确认"同进程一律免检"扩展到既有字节路径，另行评审 |
| 同机跨进程 | auth key（TCP/UDS 握手）+ 既有 `SO_PEERCRED` uid 校验双重把关 |
| 跨设备 | auth key（TCP/HELLO 握手）；UDP/组播通告为明文、无连接握手，key 只能拦建连后通信，**防不了被动嗅探**——DESIGN §1.2 已把加密列为非目标，此处仅明确边界 |
| 节点名可信度 | 现状 HELLO 的 name/uuid 全为自报、无认证（`HelloInfo` 无凭证字段）；key 模型相当于给"自报身份"加了最低限度的凭证约束，不解决冒充问题（除非升级为签名，见 13.2） |

### 13.3.1 节点名与 UUID 的现状（背景事实）

理解 auth key 提案前需先明确现状（`NodeContext::init`，`node_context.cpp:23-42`）：

| 标识 | 来源 | 唯一性 | 用途 |
|---|---|---|---|
| **name**（节点名） | 配置 `node.name` / `cfg.node_name`；空则自动生成 `"node-" + uuid 前 8 位 hex` | **不保证**：自动名派生自每进程随机 UUID 故通常不撞，但显式配置撞名无检测、无报错 | 日志显示 + ACL 节点名维度匹配（自报、可伪造） |
| **uuid_hex**（node_id） | 配置 `node.uuid`；空则 `Uuid::random()`（16 字节随机） | **每进程唯一**（除非人为配成相同） | 连接身份真键：`by_node_` 表、SHM src、去重、注册表、router 可见集 |

由此推出节点名维度 ACL 的部署约束：

1. **名单必须提前静态准备**：ACL 在 `initialize` 时一次性 `acl.configure()` 静态加载，无运行时更新 API；己方信任名单与对端节点名写在各自配置里，两边需人工对齐，没有自动发现/协商机制。
2. **校验对象是自报名**：`allowPeer(name, ip)` 校验的是对端 HELLO/beacon 自报的 name，无法在校验前获得对端"真实"标识——节点名维度 ACL 防误入不防冒充。
3. **机器级隔离应靠 IP/CIDR 维度**：来源 IP 取自 socket 真实地址、不可伪造；这是比节点名可靠一道防线。
4. **同机多进程配名靠人保证唯一**：撞名不影响连接管理（按 UUID 区分），但会让 ACL 按名字误放行/误拒绝。
5. 推荐做法：按角色规划命名前缀 + 通配（`camera-*`，见 `demo/acl_demo.cpp`）；或固定各节点 `node.uuid` 后用自动名 `node-<uuid前8位>` 入名单（两处维护、易漂移）；或干脆放弃节点名维度、只用 IP/CIDR + topic。auth key（§13.2）是对以上所有方案的替代方向：凭证比自报名可靠。

### 13.4 与现有 `AclConfig` 的关系（推荐）

不删除、不改造 `AclConfig`，按维度重新分工：

- **保留（仅作用于跨进程/跨设备边界）**：topic 维度 ACL（发布/订阅/RPC service 生效点原样保留）；节点/IP 维度作为可选的运维级黑名单继续可用。
- **新增**：`Config`/JSON 增加 `auth_keys: [ ... ]`（独立的 `auth` section），`HelloInfo` 增加可选 `auth` 尾字段，`onPeerUp` 在 `allowPeer` 之后（或替代之，由配置开关 `auth.require_key` 决定）做交集校验。
- **进程内（已定）**：LocalBus 路径不接 ACL 引擎、不接 auth key——§5.7 与第 7 项待评审确认项已按此结论修订。

### 13.5 实施要点（若采纳）

1. `frame_codec.h`：`encodeHello`/`decodeHello` 增加可选 `auth` 尾字段（复用现有可选尾字段模式，兼容旧对端）。
2. `config.h`：`Config` 增加 `auth_keys` + `require_key` 开关；`config_loader.cpp` 增加解析。
3. `core_backend.cpp::onPeerUp`：key 交集校验，失败 `closeNode` + 拒绝计数（可复用 ACL 的 deny 日志风格）。
4. UDP 通告路径（`onDiscoveryAnnounce`，`core_backend.cpp:598`）无握手，key 校验延迟到 TCP/UDS HELLO 阶段，行为一致。
5. 测试：key 匹配互通、不匹配拒连、双方空 key 兼容旧对端、HELLO 尾字段新旧混跑。

---

## 14. 实现落地记录（2026-12-17）

> 本节记录当前代码实际落地的范围、设计取舍与暂缓项；前文 Phase 1~3 与 §13 auth key 的完整目标仍作为后续演进基线。

### 14.1 已实现范围

| 模块 | 位置 | 说明 |
|---|---|---|
| 配置 | `libyymw/include/yymw/config.h`、`src/mw/config_loader.cpp` | 新增 `InprocConfig`（`enabled/workers/queue_capacity/overflow/pool_capacity/enable_frame_pool`）与 JSON `inproc` section 解析；非法 `overflow` 告警并回退 `drop_oldest`，旧配置缺省兼容 |
| 本地类型总线 | `include/yymw/typed_bus.h`、`src/mw/typed_bus.cpp` | `LocalBus`、`TypedSubscription<T>`、`SourceMask`、`LocalBusStats`；通配符 `* / ** / #`、每订阅独立 strand FIFO、有界队列 `drop_oldest/drop_newest`、回调异常隔离、类型不匹配统计、`stats()`/`subscriberCount()`、`close()`；支持回调内重入发布/订阅/退订与句柄晚于总线析构 |
| 帧池 | `include/yymw/frame_pool.h` | 简化 `FramePool<T>`（`shared_ptr<T>` 形态）：按类型复用槽位，最后一次引用释放自动还池；池满回退堆分配并计数；`enable_frame_pool=false` 直接回退 `make_shared` |
| 类型化发布/订阅 | `include/yymw/typed_publisher.h`、`include/yymw/middleware.h` | `TypedPublisher<T, Codec>`、`NoCodec<T>`、`TrivialCodec<T>`、`DeliveryMode`；`Middleware` 新增 `localBus()`、`createTypedPublisher`、`createLocalPublisher`、`subscribe<T>`（含实际 topic 回调重载、`SourceMask` + Codec 远端解码重载）、`acquire<T>`、`emplace<T>` |
| 分发计划 | `typed_publisher.h` | 发布时查询本进程类型订阅数与后端 `byteInterest(topic)`，在编码/拷贝前选择 `ShmFanout` / `LocalShared` / `RemoteOnly`；纯本地不编码、不触达后端；字节侧编码一次后复用 `Publisher`（保留自动分块） |
| SHM 视图 | `include/yymw/shm_buffer.h`、`src/mw/shm_buffer.cpp`、`typed_publisher.h` | 新增 `shmBufferView(Message, offset, length)` 返回持有 `SegmentPtr` 引用的只读 `ShmBuffer` 视图；`ShmFanout` 下本进程类型订阅者收到指向同一片 SHM 的 `shared_ptr<const T>`（`T` 持有 `ShmBuffer` 视图，payload 不二次拷贝），远端仍走 SHM 描述符/UDS/TCP 回退 |
| 后端扩展 | `include/yymw/backend.h`、`src/backend/core/core_backend.cpp`、`topic_registry.*`、`router.cpp` | 新增 `ByteInterest` 与可选虚函数 `byteInterest(topic)`、`createRemoteSubscriber`、`shareShm`；`LocalSub` 增加 `remote_only` 标志，本机发布回环（`routePublish` / `deliverShmLocal`）跳过 remote-only 订阅，远端接收（`onData` / `deliverShm`）正常投递 |
| 测试 | `catch_test/test_inproc_bus.cpp` | 9 个用例覆盖 LocalBus 基础/通配符/类型不匹配/FIFO/重入/溢出/回调异常/生命周期/帧池、配置解析、本地 typed 零编码、typed+byte 共存单次编码、跨 TCP 远端类型订阅、SHM Fanout 本地视图共享 |

### 14.2 关键设计取舍

1. **回调载荷统一为 `std::shared_ptr<const T>`（对应 §11 第 10 项）**：不引入第二套 `TypedFrame<T>` 回调类型。`ShmFanout` 下 `T` 约定为“可序列化 header + `ShmBuffer`/段句柄”，Codec 通过 `shmBufferView(m, offset, length)` 从 `Message` 构造 payload 的零拷贝只读视图；本地所有类型订阅者共享同一个解码出的 `shared_ptr<const T>`，payload 本体留在 SHM，引用计数由视图持有的 `SegmentPtr` 维系。
2. **ShmFanout 的触发条件**：同系统（同 `host_id`）存在 `kCapShm` 且已声明订阅的对端，且 Codec 声明 `kShmCapable = true` 并提供 `shmSize/encodeShm`（`T` 需可默认构造以还原视图）；`Publisher::borrow(size)` 实际返回 SHM 缓冲区（达到 `shm.threshold`）才进入 SHM 主表示，否则降级 `LocalShared`。同系统 SHM 订阅者存在而 Codec 无 `decode` 时，本地类型订阅回退共享堆对象，字节/SHM 侧仍发送 SHM。
3. **`LocalShared` / `RemoteOnly`**：小数据或无需 SHM 时默认共享智能指针；存在字节/远端兴趣时由 `Codec::encode` 只编码一次，经 `Publisher` 发送（保留 `chunked` 自动分块）；无本类型订阅者时直接编码发送（`RemoteOnly`），不构造本地共享对象。
4. **LocalBus 作用域与初始化**：每个 `Middleware` 懒创建一份独立 `LocalBus`（对应 §11 第 1 项推荐项），按当前 `Config.inproc` 构造；类型化本地 API 不要求网络初始化成功；`Middleware::shutdown()` 一并关闭并释放 `LocalBus`；`inproc.enabled=false` 时 `localBus()` 返回空、类型化入口返回空句柄/nullptr。
5. **帧池节奏（对应 §11 第 5 项）**：Phase 1 即提供简化 `FramePool<T>` 与 `acquire/emplace/poolStats`；`FrameBox`/`Frame<T>` 零分配句柄暂缓。
6. **远端类型订阅**：`SourceMask::Local/Remote/All` 已实现；`Remote/All` 向 backend 注册 remote-only 代理（跳过本机发布回环），复用 `Subscriber` 分块重组后 `Codec::decode`，再经 `bus_detail::feedExternal` 汇入同一订阅 strand，避免同一逻辑订阅收到“本地指针 + 本机字节回环”两份。
7. **ACL（对应 §5.7 / §11 第 7 项）**：`LocalBus` 路径不接 ACL 引擎，进程内免检；远端类型订阅注册到后端的 remote-only 代理仍按既有订阅 ACL（`allowTopic`）校验。
8. **后端兼容性**：新增能力均为带默认实现的可选虚函数；未实现 `byteInterest` 的自定义后端默认保守返回 `local_byte=true`，类型化发布继续走编码/发送路径，不会被跳过。
9. **发布者注册副作用**：`Middleware::createTypedPublisher` 在网络已初始化时会创建字节 `Publisher`（触发本机发布主题登记/同机自动建连发现），纯本地发布可使用 `createLocalPublisher` 避免后端注册与网络发现。

### 14.3 暂缓 / 未实现项

- `publishErased` / `subscribeErased` 类型擦除入口，以及 `TypedSubscription` 模板参数进一步收敛（当前保留 `TypedSubscription<T>` 形态但内部实现与 `T` 无关）。
- `DeliveryPlan` / `ByteInterest` 按 topic 缓存及变化通知/版本失效机制（当前每次发布实时查询）。
- `Frame<T>` / `FrameBox` 零分配句柄与 `subscribeFrame<T>`。
- `Codec` 的“直接写 `Publisher`/借用式编码”进阶形态；当前提供 `encode(T, vector<uint8_t>&)` 与 `shmSize/encodeShm/decode` 约定。
- §13 跨进程/跨设备 auth key 握手与 HELLO 扩展（进程内免检已落地；auth key 仍为独立待评审项）。
- 本地 byte 订阅单独存在（无同机 SHM 对端）时的 SHM 主表示优化；当前 `ShmFanout` 由同系统 SHM 订阅者对端触发，本地字节订阅随 `Publisher` 既有拷贝/分块路径处理。

### 14.4 验收现状

- `test_inproc_bus`：9 个用例 188 断言全部通过（Linux x86_64）。

