/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   大消息自动分块配置（拷贝模式可靠传输）
 * @file    config.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "yymw/acl.h"
#include "yymw/export.h"
#include "yymw/log.h"
#include "yymw/qos.h"
#include "yymw/types.h"
#include "yyshm/attacher.h"
#include "yyshm/provider.h"

namespace yymw {

/************************************************************************
 * @brief   大消息自动分块配置（拷贝模式可靠传输）
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 超过 threshold 的拷贝消息由发布端自动切成 chunk_size 的块（每块一条
 * 普通消息），接收端按 frame_id 重组，对业务透明（DESIGN §5.6）。
 ************************************************************************/
struct YYMW_API ChunkedConfig
{
    /// 自动分块总开关（发布端分块 + 接收端重组同时生效）
    bool enabled = true;

    /// 拷贝消息超过该字节数自动分块；默认 2048
    std::size_t threshold = 2048;

    /// 单个分块的数据字节数（不含 48 字节协议头）。
    /// 默认 1400：48 + 1400 小于常见 MTU，UDP/组播路径可避免 IP 分片。
    std::size_t chunk_size = 1400;
};

/************************************************************************
 * @brief   QNX typed memory 配置（仅 QNX 编译开启 YYMW_HAS_QNX_TYPED_SHM 生效）
 * @date    2026-12-31
 * **********************************************************************
 * @remarks
 * enabled=false 且 device_path 为空时回退环境变量
 * YYMW_ENABLE_QNX_TYPED_MEM / YYMW_QNX_TYPED_MEM_PATH（默认
 * /dev/mem/ram/contig-64M）。
 ************************************************************************/
struct YYMW_API QnxTypedMemoryConfig
{
    bool enabled = false;
    std::string device_path;
};

/************************************************************************
 * @brief   共享内存配置
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
struct YYMW_API ShmConfig
{
    ShmMode mode = ShmMode::Auto;

    /// 小于该字节数直接拷贝，不分配共享内存
    std::size_t threshold = 4096;

    /// 单段大小与单块上限
    /// max_chunk 默认 32 MiB：覆盖 1080p/4K YUYV（含 stride padding）；
    /// 8K 或单帧 100 MB 需显式调大（例如 128 MiB）。
    std::size_t segment_size = 64ull << 20;
    std::size_t max_chunk    = 32ull << 20;
    std::size_t alignment    = 64;

    /// External 模式下是否额外发一份普通字节副本，保证非 SHM 订阅者也能收到
    bool fallback_copy = true;

    /// 是否允许接收端零拷贝持有段
    bool zero_copy_receive = true;

    /// 允许的协议，按优先级排列；空 = 平台默认（posix/qnx-posix/ashmem）
    std::vector<std::string> protocols;

    /// 第三方定制共享内存设备节点（Custom Provider 使用）
    std::string device;

    /// fd 通道地址；空 = 自动生成
    std::string fd_channel;

    /// fd 请求超时
    std::uint32_t fd_timeout_ms = 1000;

    /// fd 通道是否放开 peer uid 校验（默认 false = 仅同 uid 可 attach）。
    /// 跨 uid 场景（root 服务发布、apk 订阅）需置 true。
    bool allow_any_peer_uid = false;

    /// 段名/通道名前缀
    std::string name_prefix = "yymw";

    /// QNX typed memory 配置
    QnxTypedMemoryConfig qnx_typed_memory;

    /// 注入自定义共享内存实现（厂商内置机制，如单芯片多系统平台的
    /// 跨系统共享内存）：非空时强制走 External 路径并优先使用；
    /// custom_attacher 必须同时提供（对端 attach 用）
    yyshm::ProviderPtr custom_provider;  // std::shared_ptr<Provider>
    yyshm::AttacherPtr custom_attacher;

    /// msg_id 去重窗口大小
    std::size_t dedup_window = 1024;

    /// 段延迟回收时间（给订阅端 attach 留出的窗口，毫秒）
    std::uint32_t retire_grace_ms = 3000;

    // ------------------------------------------------------------------
    // External 模式的分配方式
    // ------------------------------------------------------------------
    ShmAllocMode alloc_mode = ShmAllocMode::OneShot;

    /// Pooled 模式下每个 slot 的大小；0 表示按首帧大小自动设置
    std::size_t pool_slot_size  = 8ull << 20;
    std::size_t pool_slot_count = 8;

    /// 池满时等待空闲 slot 的最长时间
    std::uint32_t pool_wait_ms = 1000;

    /// 池化 slot 延迟回收（给订阅端 attach 留窗口，通常 100~500 ms）
    std::uint32_t pool_retire_grace_ms = 200;
};

/************************************************************************
 * @brief   节点发现 / 掉线检测配置（自研 core 后端使用）
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * core 后端用「周期信标 + 租约」实现发现（DESIGN §9.1）：
 *   - 每个节点周期性在组播组与静态单播 peer 列表上通告 {node_id, host_id,
 *     数据面端点, metadata}；
 *   - 收到信标 → on_alive；超过 lease_ms 未收到 → onDead(lease_timeout)；
 *     连接层断开（FIN/RST）→ 立即 onDead(disconnect)。
 *   - scope 判定依据 host_id（共享内存域 ID），不是 IP / 传输类型：
 *     host_id 相同 → local（可走 shm 面），否则 → remote（网络面）。
 ************************************************************************/
struct YYMW_API DiscoveryConfig
{
    /// 信标周期（毫秒）
    std::uint32_t beacon_ms = 1000;

    /// 租约：超过该时长未收到对端信标即判掉线（毫秒），建议 >= 3 × beacon_ms
    std::uint32_t lease_ms = 3000;

    /// 共享内存域 ID；空 = 自动（环境变量 YYMW_HOST_ID → boot_id → machine-id）
    std::string host_id;

    /// 本节点通告给对端的业务不透明元数据（视频格式等，由应用解释）
    std::string metadata;

    /// 组播 beacon 组地址（默认 239.255.42.1）
    std::string mcast_group = "239.255.42.1";

    /// 组播 beacon 端口（默认 7400）
    std::uint16_t mcast_port = 7400;

    /// 静态 peer 单播 beacon 直发列表（组播不可用链路兜底，如
    /// "192.168.42.129:7400"）
    std::vector<std::string> unicast_peers;

    /// 发现作用域（DESIGN §9.5）：
    ///   "all"（默认）= beacon 全网通告（组播 + 静态单播 peer）；
    ///   "local"     = 仅本机——不启动网络 beacon，同机建连走注册表
    ///                 auto_connect（router 可见性经注册表 caps 登记），
    ///                 跨设备数据一律经 router 链（router.peers 静态互联），
    ///                 业务节点不再拥有任何跨设备直连路径。
    ///                 依赖 registry.enabled=true（否则同机也无法发现）。
    std::string scope = "all";
};

/************************************************************************
 * @brief   网络传输配置（DESIGN §11.2 net）
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
struct YYMW_API NetConfig
{
    /// 参与收发/组播的网卡 IP 列表；空 = 全部（双网卡必须显式指定）
    std::vector<std::string> interfaces;

    bool enable_udp = true;

    /// 连接重试窗口（毫秒）
    std::uint32_t connect_retry_ms = 30000;

    /// 应用层心跳周期（毫秒）
    std::uint32_t keepalive_ms = 1000;

    /// 对端静默判死超时（毫秒）
    std::uint32_t peer_timeout_ms = 5000;

    /// 链路监控（DESIGN LINK_MONITOR §4.2/§5）：CoreBackend 内部周期探测本机
    /// 网卡链路状态，拔线秒级上报 link_down、插回重触发启动握手自动恢复。
    struct LinkMonitorConfig
    {
        bool enabled = true;      ///< 是否启用链路监控
        int interval_ms = 1000;   ///< 探测周期（最小 100ms）
    };
    LinkMonitorConfig link_monitor;

    /// UDP 接收缓冲字节数（默认 4MB，高速组播关键）
    std::uint32_t rcvbuf_bytes = 4u << 20;

    /// 单帧最大字节数（畸形长度头防护）
    std::uint32_t max_frame_bytes = 64u << 20;

    /// 同机进程间数据通道模式（core backend）：
    ///   "uds"（默认）= 同机对端数据帧走 Unix domain socket（控制面/发现仍走
    ///   TCP）； 其他值（如 "tcp"/"off"）= 关闭 UDS 通道，同机对端数据走 TCP
    ///   回环（旧行为）。
    std::string ipc_mode = "uds";

    /// UDS 绑定路径；空 = 自动生成。
    ///
    /// 默认行为（Linux / Android）：
    ///   ipcBindAuto 强制使用抽象命名空间套接字（@ 前缀，内核中不创建任何文件），
    ///   无视 YYMW_IPC_DIR 环境变量。进程正常退出或崩溃后内核自动回收，
    ///   不会在文件系统残留 socket 文件。
    ///
    /// 默认行为（QNX / 其它 POSIX）：
    ///   不支持抽象套接字，走文件路径。目录优先级：YYMW_IPC_DIR → /tmp。
    ///   启动时会自动扫描清理上一次进程非正常退出残留的孤儿 socket 文件
    ///   （kill(pid, 0) 判定存活）。
    ///
    /// UDS 目录（区别于完整路径 ipc_path）；仅 QNX/其它文件路径平台生效。
    /// 优先级：显式 ipc_path（'@' 或绝对路径）> ipc_dir > YYMW_IPC_DIR > 平台默认。
    /// Linux/Android 自动绑定使用抽象命名空间套接字，忽略目录。
    std::string ipc_dir;

    /// 显式路径规则：
    ///   - 以 '@' 开头 → Linux/Android 抽象命名空间套接字
    ///   - 以 '/' 开头 → 绝对文件路径（QNX / 用户强制场景）
    ///   - 其它（相对路径）→ Linux/Android 自动转换为抽象套接字；QNX 走 cwd
    std::string ipc_path;

    /// UDS 数据通道接收缓冲字节数（SO_RCVBUF，默认 4MB）；0 = 用系统默认。
    /// 大帧分块突发（≥8KB/块）场景建议加大，避免对端缓冲溢出导致 sendto 失败。
    std::uint32_t ipc_rcvbuf_bytes = 4u << 20;

    /// UDS 数据通道发送缓冲字节数（SO_SNDBUF，默认 4MB）；0 = 用系统默认。
    std::uint32_t ipc_sndbuf_bytes = 4u << 20;
};

/************************************************************************
 * @brief   本机引导目录配置（注册表不可用时的回退互联通道）
 * @date    2026-12-31
 * **********************************************************************
 * @remarks
 * 仅在 registry.startup_policy="fallback" 时启用。默认使用 127.0.0.1
 * loopback TCP（全平台一致、跨 SELinux 域确定性），抽象 UDS 仅 Linux/
 * Android 且需同组所有进程显式统一配置。
 ************************************************************************/
struct YYMW_API RegistryFallbackConfig
{
    /// 引导目录传输："tcp"（默认，127.0.0.1 loopback）或
    /// "abstract_uds"（仅 Linux/Android，需同组所有进程显式配成一致）
    std::string transport = "tcp";

    /// 显式指定引导端口；0 = 按 segment_name 确定性哈希到
    /// [bootstrap_port_base, bootstrap_port_base + bootstrap_port_range)
    std::uint16_t bootstrap_port       = 0;
    std::uint32_t bootstrap_port_base  = 17450;
    std::uint32_t bootstrap_port_range = 1000;

    /// 可选共享口令（默认空 = 不校验）；跨不可信 UID 环境建议配置
    std::string token;
};

/************************************************************************
 * @brief   本机全局注册表配置（DESIGN §9.2 / §11.2 registry）
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
struct YYMW_API RegistryConfig
{
    bool enabled               = true;
    std::string segment_name   = "yymw_registry";

    /// 段文件目录（仅 Android 普通文件实现生效）。为空时回退环境变量
    /// YYMW_REGISTRY_DIR，再回退 /data/local/tmp。优先级：本字段 >
    /// YYMW_REGISTRY_DIR > 平台默认。同机所有参与注册表的进程必须配置为
    /// 同一目录与同一 segment_name，否则会各开各段、互相不可见。
    std::string segment_dir;

    std::uint32_t max_nodes    = 256;
    std::uint32_t heartbeat_ms = 1000;
    std::uint32_t dead_ms      = 3000;

    /// 注册表首次打开失败后的退避重试：初始间隔/封顶间隔（毫秒）。
    /// retry_initial_ms=0 表示关闭后台重试，保持"一次性打开、失败即降级"
    /// 的旧行为。重试由 autoconn 守护线程执行，成功后自动补登记全部主题。
    std::uint32_t retry_initial_ms = 1000;
    std::uint32_t retry_max_ms     = 30000;

    /// 零配置同机 topic 自动建连（DESIGN_OPT §3.0 加速视图）：扫描注册表存活
    /// 节点的发布/订阅主题，与本地 pub/sub 匹配成功且未连接时自动直连
    /// 127.0.0.1:ctrl_port；节点重启后经注册表新槽自动重建连接，无需配置对端
    /// IP。
    /// 未配置任何监听端点时，本节点会自动监听临时端口（否则无法被同机对端直连）。
    bool auto_connect = true;

    /// 启动策略："retry"（默认，失败后台退避重试、initialize 返回 true）|
    /// "strict"（首次同步打开失败即回滚并令 initialize 返回 false）|
    /// "fallback"（常驻 Loopback Directory 与 registry 双源并存，覆盖注册表
    /// 全员不可用与部分进程不可用两种形态）
    std::string startup_policy = "retry";

    /// Loopback Directory 配置（startup_policy="fallback" 生效）
    RegistryFallbackConfig fallback;
};

/************************************************************************
 * @brief   节点角色配置（DESIGN §18 / ROADMAP OPT-02 node_role）
 * @date    2026-12-11
 * **********************************************************************
 * @remarks
 * 固定 relay 形态：部署专用 router 后 relay 归属由配置确定，不经选举。
 ************************************************************************/
struct YYMW_API NodeRoleConfig
{
    /// 逻辑系统 ID（聚合多台机器为一个系统）；空 = 取 host_id
    std::string system_id;

    /// 本节点是否为 router 角色（启用后 beacon caps 带 kCapRouter）
    bool router = false;
};

/************************************************************************
 * @brief   relay 数据面配置（DESIGN §18.3 / ROADMAP OPT-03 relay）
 * @date    2026-12-11
 * **********************************************************************
 * @remarks
 ************************************************************************/
struct YYMW_API RelayConfig
{
    /// relay 扇出总开关（仅 node_role.router=true 的节点实际激活）
    bool enabled = true;

    /// 本系统扇出方式："shm"（零拷贝描述符，失败自动拷贝兜底）| "copy"
    std::string fanout = "shm";

    /// router 不可达时订阅者直连 publisher 兜底（回退现有直连路径）
    bool direct_fallback = true;

    /// 扇出队列满时策略："block" | "drop_oldest" | "drop_newest"
    std::string backpressure = "drop_oldest";

    /// 每 peer 扇出队列深度上限
    std::uint32_t max_queue_depth = 128;
};

/************************************************************************
 * @brief   router 进程能力配置（DESIGN §18 / ROADMAP OPT-05 router）
 * @date    2026-12-11
 * **********************************************************************
 * @remarks
 ************************************************************************/
struct YYMW_API RouterConfig
{
    /// router 总开关（yymw-router 进程置 true）
    bool enabled = false;

    /// 是否在 beacon caps 通告 kCapRouter|kCapRelay|kCapDirectory
    bool advertise = true;

    /// 是否注册控制面/历史查询 RPC 服务（yymw.ctrl.* / yymw.router.*）
    bool control_services = true;

    /// router 静态互联对端列表（DESIGN §18.7 链式拓扑），如 "192.168.1.10:7447"
    /// 或 "tcp/192.168.1.10:7447"。持久重连（对端重启自动恢复），不依赖 beacon
    /// 发现——discovery.scope="local" 形态下这是唯一的跨设备建连通道。
    /// 建议链式/星型部署，避免静态成环（环上 SUB 双向传播靠 DedupWindow
    /// 吸收重复，浪费带宽）。
    std::vector<std::string> peers;
};

/************************************************************************
 * @brief   历史回看缓存配置（DESIGN §18.4 / router history）
 * @date    2026-12-11
 * **********************************************************************
 * @remarks
 * 仅内存环形，不落盘（DESIGN §1.2 非目标不变）；备份有带宽/内存代价，
 * 必须按 pattern 显式开启，默认空 = 不备份。
 ************************************************************************/
struct YYMW_API HistoryConfig
{
    /// 备份主题 pattern 列表（支持 * / ** / # 通配）；空 = 不备份
    std::vector<std::string> patterns;

    /// 每 topic 字节上限，超限丢最旧并计数
    std::size_t max_bytes_per_topic = 64ull << 20;

    /// 每 topic 帧数上限（视频帧 4MB×64=256MB，默认深度必须小）
    std::uint32_t depth = 64;

    /// 条目存活时长（毫秒），0 = 不按时间淘汰
    std::uint32_t ttl_ms = 60000;
};

/************************************************************************
 * @brief   进程内类型化消息总线配置（进程内类型化总线设计 §4.1）
 * @date    2026-12-17
 * **********************************************************************
 * @remarks
 * 本地类型总线（LocalBus）独立于传输后端运行，可单独使用。
 ************************************************************************/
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

/************************************************************************
 * @brief   日志配置
 * @date    2026-12-31
 * **********************************************************************
 * @remarks
 * 环境变量 YYMW_LOG 未设置/空串 → Error；显式 0 → None；1 → Warning，
 * 2 → Info，≥3 → Debug。has_level 表示 level 由调用方/JSON/环境变量显式
 * 设置（未设置时保留日志模块默认/早期引导行为）。运行期 setLogLevel()
 * 仍可覆盖。
 ************************************************************************/
struct YYMW_API LogConfig
{
    bool has_level = false;
    LogLevel level = LogLevel::Info;
};

/************************************************************************
 * @brief   高级参数集合（调优 / 平台特化 / router 部署细节）
 * @date    2026-12-31
 * **********************************************************************
 * @remarks
 * 普通业务节点只需关注 Config 顶层普通参数（node_name / uuid /
 * connect_endpoint / listen_endpoint / qos / acl / log），其余细节统一收口
 * 到 Config::advanced；Config 仍保留旧顶层访问名作为兼容别名。
 ************************************************************************/
struct YYMW_API AdvancedConfig
{
    /// 大消息自动分块（拷贝模式可靠传输）
    ChunkedConfig chunked;

    /// 节点发现 / 掉线检测
    DiscoveryConfig discovery;

    /// 共享内存配置
    ShmConfig shm;

    /// 网络传输配置（DESIGN §11.2 net）
    NetConfig net;

    /// 本机全局注册表（DESIGN §9.2）
    RegistryConfig registry;

    /// 节点角色 / relay / router / 历史回看（DESIGN §18）
    NodeRoleConfig node_role;
    RelayConfig relay;
    RouterConfig router;
    HistoryConfig history;

    /// 进程内类型化消息总线（进程内类型化总线设计 §4.1）
    InprocConfig inproc;
};

/************************************************************************
 * @brief   通用配置
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 配置分为两层：
 *   - 普通参数（Config 顶层）：傻瓜连接通常无需修改即可同机/局域网互通，
 *     仅按需设置 node_name、listen_endpoint、qos_topics、acl 等；
 *   - 高级参数（Config::advanced）：调优、平台适配、router 部署等细节。
 * 为兼容旧代码，顶层仍提供 chunked/discovery/shm/net/registry/node_role/
 * relay/router/history/inproc 引用别名，等价于 advanced 内同名字段。
 ************************************************************************/
struct YYMW_API Config
{
    /// 显式连接端点，如 "tcp/192.168.42.1:7447"
    std::string connect_endpoint;

    /// 监听端点，如 "tcp/0.0.0.0:7447"；空 = 自动
    std::string listen_endpoint;

    /// 节点唯一标识；为空时自动生成
    std::string uuid;

    /// 全局 QoS 默认 + topic 级规则（DESIGN §5.5 / §11.2 qos）
    QosConfig qos_default;
    std::vector<QosTopicRule> qos_topics;

    /// 访问控制（DESIGN §12）
    AclConfig acl;

    /// 日志级别配置（对应环境变量 YYMW_LOG）
    LogConfig log;

    /// 本节点名称（发现通告 / ACL 节点名维度）；空 = 自动生成
    std::string node_name;

    /// 高级参数
    AdvancedConfig advanced;

    /// 兼容别名（等价于 advanced.chunked，后续版本可能移除）
    ChunkedConfig& chunked;
    DiscoveryConfig& discovery;
    ShmConfig& shm;
    NetConfig& net;
    RegistryConfig& registry;
    NodeRoleConfig& node_role;
    RelayConfig& relay;
    RouterConfig& router;
    HistoryConfig& history;
    InprocConfig& inproc;

    Config()
        : advanced(),
          chunked( advanced.chunked ),
          discovery( advanced.discovery ),
          shm( advanced.shm ),
          net( advanced.net ),
          registry( advanced.registry ),
          node_role( advanced.node_role ),
          relay( advanced.relay ),
          router( advanced.router ),
          history( advanced.history ),
          inproc( advanced.inproc )
    {
    }

    Config( const Config& other )
        : connect_endpoint( other.connect_endpoint ),
          listen_endpoint( other.listen_endpoint ),
          uuid( other.uuid ),
          qos_default( other.qos_default ),
          qos_topics( other.qos_topics ),
          acl( other.acl ),
          log( other.log ),
          node_name( other.node_name ),
          advanced( other.advanced ),
          chunked( advanced.chunked ),
          discovery( advanced.discovery ),
          shm( advanced.shm ),
          net( advanced.net ),
          registry( advanced.registry ),
          node_role( advanced.node_role ),
          relay( advanced.relay ),
          router( advanced.router ),
          history( advanced.history ),
          inproc( advanced.inproc )
    {
    }

    Config( Config&& other ) noexcept
        : connect_endpoint( std::move( other.connect_endpoint ) ),
          listen_endpoint( std::move( other.listen_endpoint ) ),
          uuid( std::move( other.uuid ) ),
          qos_default( std::move( other.qos_default ) ),
          qos_topics( std::move( other.qos_topics ) ),
          acl( std::move( other.acl ) ),
          log( std::move( other.log ) ),
          node_name( std::move( other.node_name ) ),
          advanced( std::move( other.advanced ) ),
          chunked( advanced.chunked ),
          discovery( advanced.discovery ),
          shm( advanced.shm ),
          net( advanced.net ),
          registry( advanced.registry ),
          node_role( advanced.node_role ),
          relay( advanced.relay ),
          router( advanced.router ),
          history( advanced.history ),
          inproc( advanced.inproc )
    {
    }

    Config& operator=( const Config& other )
    {
        if ( this != &other )
        {
            connect_endpoint = other.connect_endpoint;
            listen_endpoint  = other.listen_endpoint;
            uuid             = other.uuid;
            qos_default      = other.qos_default;
            qos_topics       = other.qos_topics;
            acl              = other.acl;
            log              = other.log;
            node_name        = other.node_name;
            advanced         = other.advanced;
        }
        return *this;
    }

    Config& operator=( Config&& other ) noexcept
    {
        if ( this != &other )
        {
            connect_endpoint = std::move( other.connect_endpoint );
            listen_endpoint  = std::move( other.listen_endpoint );
            uuid             = std::move( other.uuid );
            qos_default      = std::move( other.qos_default );
            qos_topics       = std::move( other.qos_topics );
            acl              = std::move( other.acl );
            log              = std::move( other.log );
            node_name        = std::move( other.node_name );
            advanced         = std::move( other.advanced );
        }
        return *this;
    }

    /************************************************************************
     * @brief   创建并返回各字段为默认值的 Config 对象
     * @return  返回默认配置的 Config 对象
     * **********************************************************************
     * @remarks
     * node_name 为空时自动生成 "node-" + uuid 前 8 位 hex（见
     * NodeContext::init；uuid 未配置时亦为每进程随机生成）
     ************************************************************************/
    static Config createDefault() { return Config(); }
};

}  // namespace yymw
