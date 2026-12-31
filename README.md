# yymw

[English](README.en.md) | [中文](README.md)

跨平台（Linux / Android / QNX / Windows）通信中间件**主线实现**：完全自研 `core` 后端，零第三方传输依赖。

## 创建初衷

yymw 的诞生源于对现有通信中间件的全面审视——对标 zenoh，却发现其缺陷同样明显：

- **zenoh-c**（Rust 编写）：跨平台交叉编译极不方便，Rust 工具链在嵌入式 / QNX / Android 交叉编译链路上门槛高、周期长。
- **zenoh-pico**（C 编写）：没有共享内存（`Z_FEATURE_SHARED_MEMORY` 缺失），无法零拷贝传大数据；`Z_BATCH_UNICAST_SIZE = 2048`，≥4 KB 拷贝消息静默丢失；`z_open` 失败后进程内状态污染，无法干净重试；无自动分包重装。
- **QNX 补丁问题**：zenoh 官方不支持 QNX，需自行打补丁维护，社区无响应。
- **Android 问题**：zenoh-pico 在 Android 上的共享内存 / ashmem 适配不完整。

其他候选方案同样存在硬伤：

| 方案 | 缺陷 |
|---|---|
| **nng** | 无共享内存、无自动分包、无自动发现 |
| **zeromq** | 无共享内存、无自动发现、开源授权（LGPL）对商业闭源不友好 |
| **DDS** | 部署复杂度高（DCPS 配置、发现协议、QoS 矩阵），轻量场景过重 |

因此 yymw 选择完全自研 `core` 后端，吸收各家之长、规避各家之短：

- **借鉴 zenoh 通配符订阅机制**：`*` 单层匹配、`**/#` 任意层匹配（含零层），订阅端零配置即可按主题模式自动建连。
- **共享内存 fd 传输**：`FdChannel`（AF_UNIX + SCM_RIGHTS）跨进程传递 fd，同机大帧零拷贝。
- **共享内存池**：`ShmPool` 常驻大段 + 固定 slot 空闲栈，fd 只传一次，slot 地址全生命周期稳定，`std::vector` / `cv::Mat` 成员容量跨帧保留。
- **自定义共享内存接口**：`Provider` / `Attacher` 插件化，支持 POSIX shm、ashmem、dmabuf、QNX typed memory、厂商自定义段，无 fd 场景（仅物理地址 / 事件）也可接入。
- **自动分包重装**：超 MTU 自动分块（UDP 单 chunk ≤ 1400 B），接收端按 `(source_node, msg_id)` 去重，可靠语义 = "连接内可靠 + 接收端去重"。
- **零配置自动发现**：本机全局注册表段 + UDP beacon v2 + 静态单播 peer 兜底，跨机按 topic 匹配建连、进程崩溃后自动重连；`discovery.scope=local` 可整体关闭跨设备广播，跨设备数据全部经路由链（`router.peers` 静态互联）中继。

- **后端选型**：编译期单选 `YYMW_TRANSPORT=core`（默认且唯一合法值）；不链接 zenoh / nng，仓库内不含 `3rdpart/`。`IBackendManager` 保留为外部传输插件扩展点。
- **控制面**：统一 `Middleware / Publisher / Subscriber / RpcClient / RpcServer` 公开 API；内部 `NodeContext → TopicRegistry → Router → ITransport` 分层，传输线程不直接执行业务回调，统一派发到回调线程池。
- **传输面**：TCP（可靠）、UDP / 组播 / 广播（BestEffort）、UDS 同机数据通道（`net.ipc_mode=uds`，默认）；WebSocket 为设计可选扩展，当前未实现。
- **数据面**：同机大帧走自研共享内存（`ShmPool` / `ShmRing` / `RefCount` + `FdChannel`），同机小帧或无 SHM 能力订阅者走 UDS；远端按 QoS 走 TCP / UDP / 组播。同一条消息可同时命中本地 SHM 与远端网络订阅者（同机零拷贝 + 远端单发，`fanout_demo` 已验证）。
- **发现**：本机全局注册表段（零配置同机 topic 自动建连）+ UDP beacon v2 / 静态单播 peer（跨机按 topic 匹配建连、进程崩溃后自动重连）；`discovery.scope=local` 形态下不启动 beacon，同机走注册表、跨设备只经 router 链（DESIGN §9.5/§18.7）。
- **工程化**：内置迷你 JSON 解析器（零依赖全局配置）、ACL 三维度五生效点、逐主题 `TopicStats`、自研 `FrameCodec`（显式小端序列化）+ 大帧自动拆组包。
- **进程内类型化总线**：`LocalBus` / `TypedPublisher<T, Codec>` 支持同进程以 `std::shared_ptr<const T>` 零拷贝扇出（通配符、每订阅 strand 保序、有界队列、帧池）；大数据且同系统存在 SHM 订阅者时自动走 `ShmFanout`，本进程类型订阅者与远端共享同一片 SHM 的零拷贝视图，避免拷贝；小数据默认共享智能指针，跨进程/跨设备只编码一次发送。
- **错误码**：全局 `ErrorCode`（稳定数值 ID，按模块分段）+ 名称/文字描述映射、`ErrorInfo` 载体与日志流直打；`RpcStatus` / `FdStatus` 可桥接为统一错误码。

> 主线即本实现。第三方 zenoh / nng 后端的最后状态保留在 `backend-thirdparty` 分支作历史存档，不再随主线演进。

### 平台支持状态

| 平台 | SHM / 本机面 | 网络面 | 备注 |
| --- | --- | --- | --- |
| Linux x86_64 | 已验证（POSIX shm + fd 通道、池化、崩溃强收） | 已验证（TCP / UDP / UDS / 组播 beacon） | 32/32 ctest + 12 个自校验 demo 全绿 |
| Android arm64 | 已验证（ashmem/memfd + fd 传递、UDS 抽象命名空间） | 已验证（PC ↔ 板 RNDIS 跨机收发与重连） | 20/20 测试 + 11/11 demo 全 PASS；ctest 须上板跑 |
| QNX 7.1 aarch64le | 代码就绪（GCC 8.3 降为 C++17 + 专用 toolchain） | 代码就绪 | 未完成目标机双进程联调 |
| Windows x86_64（mingw 交叉） | 已验证（CreateFileMappingA 命名映射 + PooledProvider/Attacher，零配置 auto-discovery + SHM fanout 零拷贝） | 已验证（TCP / UDP / 组播 / 发现 / UDP 回环 IPC / router relay / history） | Win10 实机回归 **31/31** 全绿 |

> 本目录只放方案与实现，不改动 `../middleware` 与 `../yytools`。`yytools/libyytools/src/share_memory.cpp` 中的 POSIX/SysV 实现作为平台层参考，其“创建/打开 + mmap + 崩溃信号清理”的语义被吸收进 `yyshm` 的 POSIX provider。

---

## 1. 为什么主线改成完全自研后端

| 事实 | 影响 |
| --- | --- |
| zenoh-pico 没有 `Z_FEATURE_SHARED_MEMORY` | 无法使用 `zenoh::ShmProvider` / `ZShmMut`，大数据必须走自研段 + 描述符 |
| zenoh-pico `Z_BATCH_UNICAST_SIZE = 2048`，≥4 KB 拷贝消息静默丢失 | 传输必须“超 MTU 自动分块 + 明确错误/计数”，禁止静默丢帧路径 |
| zenoh-pico `z_open` 失败后进程内状态污染 | 连接失败必须可干净重试，连接对象不留全局残留状态 |
| nng 无自动分片、PUSH drain 丢尾帧、无自动发现 | 拆组包、`flush(timeout_ms)` 与发现层必须是一等公民 |
| 同一 SoC 上 Android + Linux / QNX 的定制共享内存常无 fd，只有物理地址/事件 | 需要无 fd 的 `Provider` / `Attacher` 插件，不能绑死某一种传输的 SHM 机制 |
| 组播在 USB RNDIS / 车载网络不稳定、双网卡容易走错卡 | 发现必须支持静态单播 peer 兜底与显式绑卡 |

因此主线收敛为一套自研 `core`：用 OS socket / shm / 线程原语实现 pub-sub、RPC、传输、共享内存与发现；第三方传输只能通过 `IBackendManager` 从外部注入，仓库内不再维护第二套后端。

---

## 2. 目录结构

```
yymw/
├── README.md                     # 本文件：总览与决策
├── CMakeLists.txt                # 顶层构建入口；YYMW_TRANSPORT=core 编译期单选
├── LICENSE
├── docs/
│   ├── 设计文档.md               # 自研中间件详细设计：目标/架构/API/传输/SHM/RPC/发现/ACL/坑/类清单/中心 router（§18）/进程内类型化总线（§5.7）
│   ├── 进程内类型化总线设计.md   # 进程内类型化消息总线设计与实现落地记录（§14）
│   ├── 已实现功能.md             # 当前已具备功能清单（含 yymw-router / 固定 relay / 历史回看 / 进程内类型化总线 / 日志与版本）
│   ├── 待实现功能.md             # 未来规划：OPT-02~05 实施状态、注册表故障恢复后续增强与里程碑
│   ├── 缺陷与问题记录.md         # 已修复/已知缺陷、原因与解决方法、测试排查经验
│   ├── archive/                  # 待评审方案存档（注册表不可用修复与无注册表互联）
│   └── doxygen/                  # Doxygen 生成配置
├── libyymw/                      # 库本体（源码 + 公开头）
│   ├── include/
│   │   ├── yymw/                 # 统一通信层（对外 API，与既有 yymw 头文件兼容）
│   │   │   ├── middleware.h      #   Middleware / MiddlewareFactory
│   │   │   ├── publisher.h / subscriber.h
│   │   │   ├── typed_bus.h / typed_publisher.h / frame_pool.h # 进程内类型化总线与帧池
│   │   │   ├── message.h / shm_buffer.h
│   │   │   ├── rpc_client.h / rpc_server.h / rpc_result.h
│   │   │   ├── error_code.h      #   全局错误码、文字描述、RpcStatus/FdStatus 桥接
│   │   │   ├── config.h / qos.h / acl.h / endpoint.h / stats.h
│   │   │   ├── backend.h         #   传输插件接口（扩展点，默认后端即 core）
│   │   │   ├── global_registry.h #   本机全局节点表只读遍历
│   │   │   ├── chunked.h / chunk_reassembler.h
│   │   │   └── types.h / platform.h / export.h / environment.h
│   │   └── yyshm/                # 共享内存抽象层：protocol / descriptor / envelope /
│   │                             # segment / provider / attacher / registry / pool /
│   │                             # refcount / allocator / fd_channel / event_notifier / cache_ops
│   └── src/
│       ├── mw/                   # 应用层实现：middleware / error_code / environment / endpoint /
│       │                         # publisher / subscriber / typed_bus / message / shm_buffer / rpc_*
│       ├── backend/core/         # 自研后端（主线）
│       │   ├── core_backend.cpp/.h   #   后端总装：选路、组网、ACL、RPC、统计
│       │   ├── node_context.*        #   uuid / host_id / 生命周期
│       │   ├── topic_matcher.* / topic_registry.* #  zenoh 风格通配符匹配与订阅表
│       │   ├── router.* / qos_scheduler.* / peer_send_queue.* / dedup_window.h
│       │   ├── chunker.* / frame_codec.* / callback_executor.*
│       │   ├── discovery_manager.*   #   beacon v2、租约、静态 peer
│       │   ├── shm_plane.* / shm_global_registry.* # 本机数据面与全局注册表
│       │   ├── acl_engine.* / rpc_dispatcher.* / common.*
│       │   └── transport/
│       │       ├── itransport.h
│       │       ├── tcp_transport.*   #     长度前缀帧 + 持久重连
│       │       ├── datagram_transport.* #   UDP 单播 / 组播 / 广播
│       │       └── ipc_transport.*   #     UDS 同机数据通道
│       ├── shm/                  # 共享内存实现（按平台分层）
│       │   ├── common/           #   descriptor / registry / allocator / pool_shm
│       │   ├── posix/fd_channel.cpp  #   AF_UNIX + SCM_RIGHTS
│       │   ├── linux/            #   posix_shm / dmabuf_shm
│       │   ├── android/ashmem_shm.cpp
│       │   ├── qnx/qnx_shm.cpp
│       │   ├── windows/win_shm.cpp
│       │   └── custom/           #   厂商定制 Provider/Attacher 插槽
│       └── pal/                  # 平台适配：pal_socket / pal_time（其余原语按平台条件编译）
├── demo/                         # 17 个自校验 demo，均打印 PASS/FAIL 并返回退出码
│   ├── hello_pubsub.cpp          #   基础 API、通配符、Message 元数据、stats
│   ├── net_pubsub_demo.cpp / comm_demo.cpp / big_frame_demo.cpp
│   ├── qos_demo.cpp / chunked_demo.cpp / shm_demo.cpp / yyshm_pool_demo.cpp
│   ├── rpc_demo.cpp / config_demo.cpp / acl_demo.cpp
│   ├── discovery_demo.cpp / registry_demo.cpp
│   ├── fanout_demo.cpp           #   同机 SHM + 远端 TCP 多发
│   ├── router_video_demo.cpp     #   router 单入口扇出 / 历史回看价值演示（router|pub|sub|joiner）
│   ├── bridge_demo.cpp           #   跨子网桥接：Linux router 桥接 Android 与 Windows（router|pub|sub）
│   └── reconnect_demo.cpp        #   跨机零配置按 key 建连 + 崩溃重启重连
├── apps/
│   └── yymw-router/              # 中心路由节点常驻进程（DESIGN §18；YYMW_BUILD_ROUTER 默认 ON）
├── bridge/                       # 跨子网桥接配置与说明（Linux 单机桥接 Android 与 Windows）
├── catch_test/                   # Catch2 测试目标（单测 + 本机/跨机 e2e，含 test_inproc_bus）
├── scripts/
│   ├── package.sh                #   三平台预编译包打包入口
│   ├── test.sh                   #   测试构建/运行入口（支持只编单个测试目标）
│   └── pkg/                      #   集成包 CMakeLists / README / USAGE / yymwConfig
├── cmake/                        # QNX toolchain、QNX 编译补丁、find_package 模板
├── build-pkg/ / dist/            # 打包中间产物与 dist/yymw 集成包
└── .clang-format / .gitignore
```

---

## 3. 对外 API 速览

```cpp
#include "yymw/middleware.h"

yymw::Config cfg = yymw::Config::createDefault();
cfg.node_name = "camera-front";
cfg.net.interfaces = {"192.168.42.1"};              // 双网卡必须显式指定
cfg.discovery.unicast_peers = {"192.168.42.129:7400"}; // 组播不可用时兜底

auto mw = std::make_unique<yymw::Middleware>();
if (!mw->initialize(cfg)) { return 1; }             // backendName() == "core"

// 订阅支持 zenoh 风格通配符：* 一层，**/# 任意层（含零层）
auto sub = mw->createSubscriber("vehicle/camera/#", [](const yymw::Message& m) {
    // m.topic() / m.seq() / m.transport() / m.data() / m.size()
});
auto pub = mw->createPublisher("vehicle/camera/front/yuv");
pub->publish("hello");

// 发布范围（PubScope）：topic 级静态契约，创建时声明、运行期不变（默认 All
// 等价旧行为）。具名组合可直接填单个值（Qt 风格）：
auto pub_closed = mw->createPublisher("sensor/imu", yymw::PubScope::LocalAndHost);
// LocalOnly（仅本进程）/ HostOnly（同机 SHM 优先）/ RemoteOnly（仅出网）/
// LocalAndHost（本机闭环不出网）/ All（默认）/ AllNoShm（全范围走拷贝）
pub_closed->publish("gx=1");
pub_closed->shutdown();

// 零拷贝发送：达到阈值且 SHM 可用时借出共享内存块，否则堆缓冲兜底
auto buf = pub->borrow(1920 * 1080 * 3);
// ... 填充 buf.data() ...
pub->publish(std::move(buf));

// 进程内类型化总线：同一进程内共享智能指针零拷贝扇出；不要求 initialize 成功
struct Detection { int x, y; int score; };
auto typedSub = mw->subscribe<Detection>("algo/det", [](const std::shared_ptr<const Detection>& d) {
    // 与发布者共享同一对象；通配符 algo/* 可匹配实际 topic
});
auto typedPub = mw->createLocalPublisher<Detection>("algo/det"); // 纯本地：不编码、不触达后端
typedPub->publish(std::make_shared<Detection>(Detection{1, 2, 95}));

// 需要跨进程/跨设备时：提供 Codec（如 TrivialCodec<Detection> 或自定义 encode/decode/SHM codec）
// 存在同系统 SHM 订阅者时自动走 ShmFanout：本地类型订阅者与远端共享同一片 SHM 视图
// 远端类型订阅：mw->subscribe<T, Codec>(pattern, handler, yymw::SourceMask::All, codec)

mw->flush(1000);
auto st = mw->stats();                              // NodeStats，含 st.topics 逐主题指标
for (const auto& t : st.topics) {
    // t.topic / t.published / t.received / t.dropped / t.dedup_dropped
}

// 收尾顺序：先组件 shutdown，再 Middleware shutdown
sub->shutdown();
pub->shutdown();
mw->shutdown();
```

库的配置公开 API 只保留结构体方式：构造/修改 `yymw::Config` 后调用 `mw->initialize(cfg)`。JSON 配置文件解析由 `apps/yymw-router` 进程内置的 yypack 解析器独立完成（不进入 `libyymw` 产物与安装头）。环境变量通过 `yymw/environment.h` 的 `environmentVariables()` / `applyEnvironment(cfg, EnvApplyMode::FillMissing)` 统一应用到 `Config`。`IBackendManager` 仍可从外部注入（`Middleware(std::unique_ptr<IBackendManager>)`），但主线不内置 zenoh / nng 实现。

### 错误处理

`yymw/error_code.h` 定义全局 `ErrorCode`（`std::uint32_t` 数值 ID，发布后不再变更）：`0` 成功；`1000~1999` 通用、`2000~2999` 配置、`3000~3999` 传输、`4000~4999` 发现、`5000~5999` 共享内存、`6000~6999` RPC、`7000~7999` ACL、`8000~8999` 分块/重组、`9000~9999` 中间件，`9999` 为未知。未登记数值统一按 `Unknown` 处理。

```cpp
#include "yymw/error_code.h"

auto code = yymw::ErrorCode::ShmAttachFailed;
yymw::error_name(code);               // "ShmAttachFailed"
yymw::error_message(code);            // "附加共享内存段失败"
yymw::format_error(code, "seg=42");   // "[5003 ShmAttachFailed] 附加共享内存段失败: seg=42"
// 日志流可直接输出：os << code;

yymw::ErrorInfo err{code, "seg=42"};  // 可保存后统一打印：err.message()
auto rpc_code = yymw::to_error_code(yymw::RpcStatus::Timeout); // ErrorCode::RpcTimeout
// RpcResult 亦可直接取：result.error_code() / result.message()
```

---

## 4. 关键设计决策

1. **编译期后端单选**  
   `YYMW_TRANSPORT=core` 是唯一合法值；传其他值在 CMake 配置期直接报错。运行时不再有“多后端切换”，避免两套语义分叉。

2. **分层与线程约束**  
   核心层不直接依赖平台 socket API，统一走 `pal::*` 与 `ITransport`；传输线程只做收发，业务回调进回调线程池，每订阅者保序。

3. **Router 只面对逻辑订阅者**  
   `Publisher::publish` → `Router::route` 按订阅者逐个生成 `DeliveryPlan`：同机 SHM / UDS、远端 TCP / UDP / 组播；同机已走 SHM 的订阅者不再收网络副本，避免双投递。

4. **发现是一等公民**  
   本机靠全局注册表段启动即得节点与主题表；跨机靠 beacon v2（主题内联 + 周期重发）+ 无状态 MatchPlanner 按 key 匹配建连，uuid 字典序小者发起。不维护中心目录副本 / gossip / LWW，租约表只判死。

5. **零配置为默认，静态配置可覆盖**  
   `registry.auto_connect=true`（默认）时，同机主题匹配即直连 `127.0.0.1:ctrl_port`；跨机无端点时靠 beacon 自动建连。固定拓扑可用 `listen_endpoint` / `connect_endpoint` / `unicast_peers` / ACL 锁定；要求业务节点不参与跨设备发现的部署用 `discovery.scope=local` + `router.peers`（路由链，DESIGN §9.5/§18.7）。

6. **显式线格式 + 分块 + 去重**  
   所有帧显式小端序列化，禁止裸结构体上线；超阈值自动分块（UDP 单块 ≤ 1400 B），接收端按 `(source_node, msg_id)` 去重，可靠语义为“连接内可靠 + 去重”，不承诺 exactly-once。

7. **ACL 与指标内建**  
   节点名 / IP-CIDR / topic 三维度，deny 优先；在发现、连接、订阅、发布、RPC 五个点强制生效，同机 SHM 路径同样过 ACL。`TopicStats` 逐主题统计 published / received / dropped / dedup_dropped。

8. **有序关停**  
   先停组件与数据面，再停回调池与发现；`flush(timeout_ms)` 排空可靠队列，`shutdown()` 幂等且 `Middleware` 析构前保留 backend，避免回调访问已销毁对象。

9. **类型化进程内总线与按订阅者分发**
   `LocalBus` 独立于传输后端，每个 `Middleware` 懒创建一份；默认载荷为 `std::shared_ptr<const T>`，共享对象零拷贝扇出到本进程多个线程订阅者。发布时综合本机类型订阅与后端 `ByteInterest` 选择 `ShmFanout`（同系统 SHM 对端存在时，本进程类型订阅者也拿到指向同一片 SHM 的只读视图）、`LocalShared`（共享智能指针 + 字节侧只编码一次）或 `RemoteOnly`（无本地类型订阅者时直接编码发送）。完整设计与取舍见 `docs/进程内类型化总线设计.md`。

---

## 5. 共享内存与同机多发

| 路径 | 触发条件 | 行为 |
| --- | --- | --- |
| SHM | 同机、`host_id` 相同、对端声明 SHM 能力、消息 ≥ `shm.threshold` | 写共享环一次，所有同机读者共享同一 slot（引用计数 = 读者数） |
| UDS | 同机小帧，或对端无 SHM 能力 | `net.ipc_mode="uds"`（默认）走 Unix domain socket；`"tcp"` / `"off"` 退回 TCP 回环 |
| UDP / 组播 | 远端且 QoS = BestEffort | 单播；同组多个订阅者只发一次组播 |
| TCP | 远端且 QoS = Reliable | 每 Peer 独立发送队列与写线程，按 priority 调度 |

- 两类段职责分离：**全局注册表段**小而稳定（节点表、主题摘要、心跳），**数据段池**大而高频；两者合一会让注册表被数据流拖累且异常清理粒度太粗。
- 数据环按发布者组织，slot 头含 `state / seq / payload_len / refcount / timestamp`；写者先设 refcount 再以 release 语义置 Ready，读者从 `latest_seq + 1` 起步并在本地做主题过滤。
- 池化：`ShmPool` 常驻大段 + 固定 slot 空闲栈，fd 只传一次；`generation` 防止迟到读者读到已复用 slot，`retire_grace_ms` 给 attach 留窗口。
- 崩溃兜底：注册表心跳 + `pid` 存活探测（含启动时间防 pid 复用）+ 超时强收；纯 RAII 无法覆盖进程崩溃，这三件套是必备而非可选。
- 跨 uid 场景（root 服务 ↔ APK）：`FdChannel` 用 `SO_PEERCRED` 校验 uid，需显式放开 `allow_any_peer_uid`；Android 用抽象命名空间 UDS（`"@"` 前缀）避开目录权限问题。
- 进程内类型化总线复用已有 SHM 段池：`ShmFanout` 下 `shmBufferView()` 从 `Message` 构造只读 `ShmBuffer` 视图，由 `SegmentPtr` 引用计数保活；本进程类型订阅者与同机远端共享同一片 payload，不再二次拷贝。

---

## 6. 自动发现与零配置建连

| 通道 | 范围 | 用途 |
| --- | --- | --- |
| 全局注册表段 | 同机 | 启动即得全量本机节点与主题，直接握手建数据面 |
| UDP beacon v2 | 同子网 | 周期通告 node_id / host_id / 端点 / 能力 / 主题摘要与版本，租约淘汰 |
| 静态单播 peer | 任意可达 | 组播不可用链路（RNDIS / 跨子网）或固定拓扑兜底 |
| 路由链（scope=local） | 跨设备 | `discovery.scope=local` 时不启动 beacon；同机走注册表，跨设备数据全部经 `router.peers` 静态互联的 router 链中继（DESIGN §9.5/§18.7） |

- 主题变更走增量 `SUB/UNSUB/PUB_ADVERTISE`；`SVC_ADVERTISE` 把 RPC 服务名纳入通告（server → pub，client → sub）。
- 静态 `connect_endpoint` 为持久重连目标：断线后退避重拨，重连后自动重放订阅与 RPC 服务；ACL 拒绝关闭的连接不重拨。
- 双向确认：先发现对方的一方不得停止发 beacon；租约超时与 FIN/RST 分别判 `lease_timeout` / `disconnect`。
- 多网卡：beacon 在配置网卡上各发一份，组播收发显式绑 `IP_MULTICAST_IF`，避免“本机通、跨机不通”。
- 跨设备全走路由（`discovery.scope=local` + `router.peers`）：业务节点零跨设备配置、零跨设备直连路径（攻击面收敛为仅 router 暴露端口）；router 链持久重连自动收敛，代价是跨设备可用性绑定 router 链且时延随链深增长。部署形态为一机一路由。
- 测试约定：`registry.auto_connect` 默认开启，共享注册表段会让并行 ctest 因 topic 撞车误连；e2e 测试必须显式设 `false`，并使用独立 `segment_name` 与专属 topic 前缀。

---

## 7. 配置速览

`libyymw` 只接受 `yymw::Config` 结构体配置；`yymw-router` 进程使用内置拷贝的 yypack JSON 宏解析配置文件（支持 `//`、`/* */` 注释，缺失字段保留预置值，未知键忽略，非法枚举保留原值，段/字段级错误告警并隔离）。运行时环境变量统一入口为 `yymw/environment.h`（6 个库变量：`YYMW_LOG`、`YYMW_HOST_ID`、`YYMW_REGISTRY_DIR`、`YYMW_IPC_DIR`、`YYMW_ENABLE_QNX_TYPED_MEM`、`YYMW_QNX_TYPED_MEM_PATH`），默认 `FillMissing` 优先级：C++/JSON 显式值 > 环境变量 > 编译默认/OS 探测。

```jsonc
{
  "node": { "name": "camera-front", "host_id": "" },
  "net": {
    "interfaces": ["192.168.42.1"],
    "tcp_listen": "0.0.0.0:7447",
    "ipc_mode": "uds",
    "ipc_rcvbuf_bytes": 4194304
  },
  "discovery": {
    "enabled": true,
    "scope": "all",
    "mcast_group": "239.255.42.1", "mcast_port": 7400,
    "unicast_peers": ["192.168.42.129:7400"]
  },
  "node_role": { "system_id": "", "router": false },
  "router": {
    "enabled": false, "advertise": true, "control_services": true,
    "peers": []
  },
  "relay": { "enabled": true, "fanout": "shm", "direct_fallback": true },
  "registry": {
    "enabled": true, "segment_name": "yymw_registry",
    "heartbeat_ms": 1000, "dead_ms": 3000, "auto_connect": true
  },
  "shm": {
    "mode": "auto", "threshold": 4096,
    "alloc_mode": "pooled", "pool_slot_size": 8388608, "pool_slot_count": 8,
    "fallback_copy": true, "allow_any_peer_uid": false
  },
  "chunked": { "enabled": true, "threshold": 2048, "chunk_size": 1400 },
  "qos": {
    "default": { "reliability": "reliable", "history": "keep_last", "depth": 64 },
    "topics": [
      { "pattern": "vehicle/camera/**", "reliability": "best_effort", "transport": "mcast" },
      { "pattern": "vehicle/control/#", "reliability": "reliable", "priority": 9 }
    ]
  },
  "acl": {
    "allow_nodes": ["camera-*", "display-*"],
    "deny_nodes": [], "allow_cidrs": ["192.168.42.0/24"],
    "deny_topics": ["secret/**"], "allow_topics": []
  },
  "rpc": { "default_timeout_ms": 10000 },
  "inproc": {
    "enabled": true, "workers": 1, "queue_capacity": 1024,
    "overflow": "drop_oldest", "pool_capacity": 0, "enable_frame_pool": true
  }
}
```

跨设备全走路由的最小部署示例（设备 B 侧 router；设备 A 侧类似，`peers` 填对端地址；业务节点配置相同 `discovery.scope` 即可，无需任何跨设备参数）：

```jsonc
{
  "node": { "name": "yymw-router", "uuid": "", "host_id": "" },
  "net": { "tcp_listen": "0.0.0.0:7447" },
  "node_role": { "router": true, "system_id": "dev-b" },
  "discovery": { "scope": "local" },
  "router": { "enabled": true, "peers": ["192.168.42.1:7447"] },
  "relay": { "enabled": true, "fanout": "shm" }
}
```

端点格式：`tcp/192.168.42.1:7447`、`udp/...`、`mcast/239.255.0.1:7400@if=eth0`、`shm/domain0`、`ipc//tmp/xx.sock`。

---

## 8. 文档索引

| 文档 | 内容 |
| --- | --- |
| [`docs/设计文档.md`](docs/设计文档.md) | 设计基线与强约束：目标/非目标、总体架构、公开头文件、pub-sub、传输、SHM、RPC、发现、PAL、全局配置、ACL、坑位清单、类清单、测试计划、里程碑、中心路由节点 yymw-router（§18）、进程内类型化总线（§5.7）、日志与版本 API（§4.7） |
| [`docs/进程内类型化总线设计.md`](docs/进程内类型化总线设计.md) | 进程内类型化消息总线设计：LocalBus / TypedPublisher / Codec / ShmFanout / 接口与实现落地记录（§14） |
| [`docs/已实现功能.md`](docs/已实现功能.md) | 当前已具备功能清单（含 yymw-router / 固定 relay 单入口扇出 / HistoryStore 历史回看 / 进程内类型化总线 / 发布范围 PubScope / 统一日志与版本 API） |
| [`docs/待实现功能.md`](docs/待实现功能.md) | 后续规划：OPT-02~05 实施状态、独立功能规划、注册表故障恢复后续增强与风险清单 |
| [`docs/缺陷与问题记录.md`](docs/缺陷与问题记录.md) | 缺陷与问题留痕：现象、原因、解决方法，已知未修复问题及测试排查经验 |
| [`docs/archive/`](docs/archive/) | 尚未批准实施的待评审方案存档（注册表不可用修复与无注册表互联） |
| [`scripts/pkg/USAGE.md`](scripts/pkg/USAGE.md) | `scripts/package.sh` 产出的 `dist/yymw` 集成包使用指南（头文件、静态/动态库、`find_package(yymw)`） |

---

## 9. 与现有工程的关系

- `middleware/libmw`：沿用 `Middleware / Publisher / Subscriber / RpcServer / RpcClient` 的分层与 PIMPL 写法；`yymw` 不依赖、不修改该目录。
- `yytools/libyytools/src/share_memory.cpp`：POSIX/SysV 的创建、`mmap`、信号清理逻辑作为 `yyshm::PosixProvider` 参考；不直接链接 yytools。
- `backend-thirdparty` 分支：第三方 zenoh / nng 后端的最后状态，仅作存档与对照，不再合入主线。
- 预编译包：`scripts/package.sh` 产出 `dist/yymw/{include,lib/<platform>,cmake/yymw}`，含来源 commit 与 sha256 的 `MANIFEST.txt`；下游通过 `find_package(yymw)` 接入。

---

## 10. 构建、测试与验证记录

### Linux

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
      -DYYMW_BUILD_EXAMPLES=ON -DYYMW_BUILD_TESTS=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
```

### 帮助文档

源码中已包含 Doxygen 风格的注释（`@brief` / `@param` / `@return` 等），可通过 Doxygen 生成 HTML 文档：

```bash
# 需要本机已安装 Doxygen（https://www.doxygen.nl/）
cmake -S . -B build -DYYMW_BUILD_DOC=ON
cmake --build build --target docs
# 文档输出：build/docs/doxygen/html/index.html
```

生成 PDF 文档（需要本机安装 LaTeX，如 texlive 或 tectonic）：

```bash
cmake -S . -B build -DYYMW_BUILD_DOC=ON -DYYMW_BUILD_DOC_PDF=ON
cmake --build build --target docs
# PDF 输出：build/docs/doxygen/latex/refman.pdf
```

27 个测试目标彼此独立，日常只关心某个模块时不必全量重编：

```bash
./scripts/test.sh --list          # 列出全部测试目标
./scripts/test.sh acl             # 前缀匹配，只构建并运行 test_acl / test_acl_runtime
./scripts/test.sh -j8 qos rpc     # 多个模块
./scripts/test.sh                 # 全量构建 + 全量 ctest
```

> Catch2 采用「实现体单点展开 + 预编译头复用」：`CATCH_CONFIG_MAIN` 只在 `catch_test/catch_main.cpp` 中定义，`catch.hpp` 由 `CatchPch` 预编译一次供各目标 `REUSE_FROM`。切勿在测试源文件里重新 `#define CATCH_CONFIG_MAIN`——那会使该 TU 的宏集合与 PCH 不一致，GCC 静默丢弃 PCH 并回退全量解析（单 TU 由约 2 s 退化到约 21 s）。

自校验 demo（构建后位于 `build/output/bin`）：

```bash
./hello_pubsub            # 基础 API / 通配符 / stats
./fanout_demo pub         # 另开终端：./fanout_demo local、./fanout_demo remote
./reconnect_demo pc dev 47001 192.168.42.129:47002 45   # 跨机零配置建连 + 崩溃重连
```

### 跨子网桥接（Linux 单机桥接 Android 与 Windows）

场景：Linux 主机双网卡——USB RNDIS（`192.168.42.1`）↔ Android、局域网（`10.75.50.193`）↔
Windows。Android 与 Windows 不在同一子网、无法直接互通。在 Linux 上跑一个
`yymw-router`（router 角色 + 固定 relay），Android / Windows 各跑一个业务节点，
经静态 `connect_endpoint` 连到 Linux router，router 按 `system_id` 差异做跨系统中继：
Android pub → router → Windows sub，Windows pub → router → Android sub。

三个角色（Linux / Android / Windows 上各运行其一）：

```bash
# 1) Linux：启动 router（常驻，监听 0.0.0.0 双网卡均可连）
./build/output/bin/bridge_demo router --listen tcp/0.0.0.0:7447

# 2) Windows：订阅端（经局域网连 Linux）
ssh win10 "bridge_demo.exe sub --connect tcp/10.75.50.193:7447 --expect 10 --tag win"

# 3) Android：发布端（经 RNDIS 连 Linux）
adb shell "/data/local/tmp/bridge_demo pub --connect tcp/192.168.42.1:7447 --count 10 --tag android"
```

反向（Windows 发布、Android 订阅）把 `pub` / `sub` 对调、`--tag` 对调即可。
也可直接用 `bridge/*.json` 配置 + `yymw-router --config` 跑（`router_linux.json` /
`node_android.json` / `node_win.json`，三端均关闭 SHM / 注册表 / 发现，纯走 TCP 静态连接）。

特例与约束：

- **拓扑为星型**（Android / Windows 都直连 Linux router），非 router 链；route 深 = 1，
  跨子网时延仅一跳。router 监听 `0.0.0.0` 时双网卡均可连入。
- **业务节点零跨设备配置**：只需各自一条 `connect_endpoint` 指向 Linux router，
  关闭发现/注册表/SHM（`discovery.enabled=false`、`registry.enabled=false`、
  `shm.mode=disabled`），确定性强、无组播依赖。
- **跨系统必然走拷贝转发**：`relay.fanout="copy"`（跨 host 无 SHM），大帧走 TCP 流式
  + 长度前缀，不分块；如需同机段零拷贝可在同系统段内开 SHM，跨子网段仍走 TCP 拷贝。
- **可用性绑定 Linux router**：router 挂掉则跨子网数据中断（同机不受影响），恢复依赖
  `connect_endpoint` 持久重连自动收敛。
- **system_id 必须显式区分两侧**：Android / Windows 节点各自设 `system_id`（如
  `android` / `win`），router 据此判定跨系统中继；缺省取 host_id，两侧 host_id 不同
  亦可，但显式更清晰。

### 预编译包

```bash
./scripts/package.sh                                   # 默认 linux-x64
./scripts/package.sh --platform linux-x64 --platform android-arm64 --platform qnx-aarch64
```

Android 需 `ANDROID_NDK`，QNX 需 `HQX_TOOLCHAIN_PATH`；Android 上 `ctest` 宿主机不可执行，必须 `adb push` 二进制后上板运行。

### 本机验证结论

环境：Linux x86_64 / GCC 13 / CMake 3.20+；Android arm64-v8a（NDK r27d，设备 `27a0dc4f01234567`）；跨机 PC `192.168.42.1` ↔ 板 `rndis0 192.168.42.129`；Windows 10（mingw i686 交叉编译，静态 PE32）。

| 验证项 | 结果 |
| --- | --- |
| Linux ctest | 32/32 全绿（连续多轮），含 fanout / RPC / ACL / 注册表崩溃清理 / 主题目录 e2e / router relay / 路由链（scope=local + peers） |
| Linux demo | 13 个自校验 demo 全 PASS（含 `bridge_demo` 跨子网桥接真机双向验证） |
| Android | 20/20 测试 + 11/11 demo 全 PASS |
| 跨机综合 | `comm_demo`、4 MB `big_frame_demo`、`fanout_demo` 三节点真机全 PASS（板 pub 零拷贝 → 板 local `via=shm` + PC remote `via=tcp`，逐字节校验） |
| 跨子网桥接 | `bridge_demo` Linux router 桥接 Android（`192.168.42.129`）与 Windows（`10.75.50.208`）：Android pub → Windows sub 10/10、Windows pub → Android sub 10/10，双向 PASS |
| 零配置 + 崩溃重连 | 无 `connect_endpoint`，仅 beacon 按 key 建连；`kill -9` 板端后约 5 s 判掉线，重启（新 uuid）后首拍 beacon 自动重建，PC `recv_peer=34`、板 `recv_peer=25`，均 PASS |
| 同机零配置 topic 自动建连 | 注册表槽 v2（pub/sub 主题内联）+ 周期扫描匹配建连，节点重启后自动重建 |
| ACL 运行时 | 发现 / 连接 / 订阅 / 发布 / RPC 五点全部挂接；`test_acl_runtime` 与 `acl_demo` 覆盖 |
| 逐主题统计 | `mw.stats().topics` 填充 published / received / dropped / dedup_dropped |
| 进程内类型化总线 | `test_inproc_bus` 9 用例 188 断言全绿：配置解析 / LocalBus 扇出与通配符 / FIFO 与重入 / 溢出与异常 / 生命周期与帧池 / 本地 typed 零编码 / typed+byte 单次编码 / 跨 TCP 远端类型订阅 / SHM Fanout 本地视图共享 |
| Windows 实机 | **Win10 回归 31/31 全通过**。SHM 数据面已移植（CreateFileMappingA 命名映射 + PooledProvider/Attacher），零配置 auto-discovery + SHM fanout 零拷贝全部就绪；网络面（TCP/UDP/组播/发现/UDS 回环 IPC/router relay/history）同步实测通过 |

> QNX 代码已按 GCC 8.3 / C++17 适配并编译就绪，目标机双进程联调待做；Windows 已完成 SHM 数据面与全局注册表移植（CreateFileMappingA 命名映射，跨进程按名 attach，无需 fd 传递），Win10 实机 31/31 测试全绿。

---

## 11. 已知边界与后续

- **未实现**：WebSocket 传输（配置字段保留）、转发者自动选举与故障切换（OPT-04，有固定 router 形态后按需）、磁盘持久化历史后端（`IHistoryBackend` 预留）。已实现：relay 聚合订阅 / 单 TCP 入口扇出、中心 `yymw-router` daemon、内存历史回看查询（`docs/设计文档.md` §18、`docs/待实现功能.md`）；进程内类型化总线 Phase 1 + Phase 2 核心（`docs/进程内类型化总线设计.md` §14，`publishErased/subscribeErased`、`DeliveryPlan` 缓存、`Frame<T>` 零分配句柄、§13 auth key 延后）。
- **不承诺**：跨互联网 NAT 穿透、TLS/加密、磁盘持久化、exactly-once；可靠语义为“连接内可靠 + 接收端去重”。
- **平台**：QNX 实机待验证；Windows 已完整实现 SHM 数据面与全局注册表（CreateFileMappingA，跨进程按名 attach，Win10 31/31 全通过）；Android 上 SHM 与注册表按 `YYMW_SHM_ASHMEM` / `YYMW_SHM_FD_CHANNEL` 开关编译。
- **并发测试**：涉及同机注册表的用例必须隔离 `segment_name` 与 topic 前缀，并显式关闭 `registry.auto_connect`。

---

## 打赏 / 赞助

如果这个项目对你有帮助，欢迎扫码支持：

![赞赏码](赞赏码.jpg)
