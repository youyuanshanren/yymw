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
#include <vector>

#include "yymw/acl.h"
#include "yymw/export.h"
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
 * zenoh-pico 的 Z_BATCH_UNICAST_SIZE=2048：单条拷贝 put 超过 batch 上限
 * 时静默丢失（pico→pico ≥4KB 全丢）；分片路径在 pico 接收端重组不可靠。
 * 超过 threshold 的拷贝消息由发布端自动切成 chunk_size 的块（每块一条
 * 普通 put，远小于 batch 上限），接收端按 frame_id 重组，对业务透明。
 ************************************************************************/
struct YYMW_API ChunkedConfig
{
    /// 自动分块总开关（发布端分块 + 接收端重组同时生效）
    bool enabled = true;

    /// 拷贝消息超过该字节数自动分块；默认 2048（pico batch 上限）
    std::size_t threshold = 2048;

    /// 单个分块的数据字节数（不含 48 字节协议头）。
    /// 必须满足 48 + chunk_size + zenoh 帧开销 < Z_BATCH_UNICAST_SIZE(2048)，
    /// 默认 1400 对 pico 与 zenohc 两端都安全。
    std::size_t chunk_size = 1400;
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

    /// 是否允许 Native 模式（Linux + zenohc）；关闭后即使平台支持也走 External
    bool allow_native = true;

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
 * @brief   节点发现 / 掉线检测配置（仅自带发现的传输后端使用，如 nng）
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * nng 没有 zenoh 的 scouting / Liveliness，后端用「周期信标 + 租约」补齐：
 *   - 每个节点在 listen_endpoint 上 PUB 信标 {node_id, host_id, 数据面端点,
 *     metadata}，并 SUB 静态 peers 列表中各对端的信标端点；
 *   - 收到信标 → on_alive；超过 lease_ms 未收到 → on_dead(lease_timeout)；
 *     连接层断开（FIN/RST）→ 立即 on_dead(disconnect)。
 *   - scope 判定依据 host_id（共享内存域 ID），不是 IP / 传输类型：
 *     host_id 相同 → local（可走 shm 面），否则 → remote（网络面）。
 * zenoh 后端忽略本配置。
 ************************************************************************/
struct YYMW_API DiscoveryConfig
{
    /// 本节点信标监听端点（zenoh 风格，如 "tcp/0.0.0.0:7460"）；空 = 不监听信标
    std::string listen_endpoint;

    /// 静态对等节点信标端点列表（车机拓扑通常固定）；空 = 不订阅任何对端
    std::vector<std::string> peers;

    /// 信标周期（毫秒）
    std::uint32_t beacon_ms = 1000;

    /// 租约：超过该时长未收到对端信标即判掉线（毫秒），建议 >= 3 × beacon_ms
    std::uint32_t lease_ms = 3000;

    /// 共享内存域 ID；空 = 自动（环境变量 YYMW_HOST_ID → boot_id → machine-id）
    std::string host_id;

    /// 本节点通告给对端的业务不透明元数据（视频格式等，由应用解释）
    std::string metadata;

    /// 发现总开关（DESIGN §11.2 discovery.enabled）
    bool enabled = true;

    /// 组播 beacon 组地址（默认 239.255.42.1）
    std::string mcast_group = "239.255.42.1";

    /// 组播 beacon 端口（默认 7400）
    std::uint16_t mcast_port = 7400;

    /// 静态 peer 单播 beacon 直发列表（组播不可用链路兜底，如
    /// "192.168.42.129:7400"）
    std::vector<std::string> unicast_peers;

    /// 是否使用 UDP 广播发现（默认 false，用组播）
    bool broadcast = false;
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

    /// TCP 监听端点（如 "0.0.0.0:7447"）；空 = 用 Config.listen_endpoint 或自动
    std::string tcp_listen;

    bool enable_udp = true;
    bool enable_ws  = false;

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

    /// 同机进程间数据通道模式（core backend；zenoh 后端忽略）：
    ///   "uds"（默认）= 同机对端数据帧走 Unix domain socket（控制面/发现仍走
    ///   TCP）； 其他值（如 "tcp"/"off"）= 关闭 UDS 通道，同机对端数据走 TCP
    ///   回环（旧行为）。
    std::string ipc_mode = "uds";

    /// UDS 绑定路径；空 = 自动生成。自动路径目录优先级：YYMW_IPC_DIR 环境变量 →
    /// Android 默认抽象命名空间套接字（"@" 前缀，无目录权限问题）→ 桌面 /tmp。
    /// 显式路径以 '@' 开头 = Linux 抽象命名空间套接字。
    std::string ipc_path;

    /// UDS 数据通道接收缓冲字节数（SO_RCVBUF，默认 4MB）；0 = 用系统默认。
    /// 大帧分块突发（≥8KB/块）场景建议加大，避免对端缓冲溢出导致 sendto 失败。
    std::uint32_t ipc_rcvbuf_bytes = 4u << 20;

    /// UDS 数据通道发送缓冲字节数（SO_SNDBUF，默认 4MB）；0 = 用系统默认。
    std::uint32_t ipc_sndbuf_bytes = 4u << 20;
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
    std::uint32_t max_nodes    = 256;
    std::uint32_t heartbeat_ms = 1000;
    std::uint32_t dead_ms      = 3000;

    /// 零配置同机 topic 自动建连（DESIGN_OPT §3.0 加速视图）：扫描注册表存活
    /// 节点的发布/订阅主题，与本地 pub/sub 匹配成功且未连接时自动直连
    /// 127.0.0.1:ctrl_port；节点重启后经注册表新槽自动重建连接，无需配置对端
    /// IP。
    /// 未配置任何监听端点时，本节点会自动监听临时端口（否则无法被同机对端直连）。
    bool auto_connect = true;
};

/************************************************************************
 * @brief   通用配置
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
struct YYMW_API Config
{
    /// Zenoh JSON5 配置文件；存在时优先于默认配置
    std::string config_file;

    /// 显式连接端点，如 "tcp/192.168.42.1:7447"
    std::string connect_endpoint;

    /// 监听端点，如 "tcp/0.0.0.0:7447"
    std::string listen_endpoint;

    /// 节点唯一标识；为空时自动生成
    std::string uuid;

    Reliability reliability = Reliability::Reliable;

    /// pico 下是否强制 peer 模式（默认 client，需要 connect/listen 才能互联）
    bool peer_mode = false;

    /// peer 模式（pico）自动补开的 TCP 监听端口。
    /// 注意：zenoh-pico 不支持端口 0（随机绑定），必须显式端口；
    /// 默认 7448 避开 xms_service 等占用的 7447。
    std::uint16_t peer_listen_port = 7448;

    /// connect 方 session open 失败后的重试窗口（毫秒）；0 = 不重试。
    /// 默认 30000：覆盖"对端监听晚于本端启动"的任意顺序场景。
    /// 注意：仅 zenohc 端生效；zenoh-pico 端 z_open 失败后存在进程内状态
    /// 污染（库行为，不可修改），pico 端快失败，由集成方进程级重启兜底。
    std::uint32_t connect_retry_ms = 30000;

    /// 组播 scouting 使用的网卡（可选）
    std::string multicast_interface;

    /// 大消息自动分块（拷贝模式可靠传输）
    ChunkedConfig chunked;

    /// RPC 端点（仅自定义传输层后端使用，如 zmq REQ/REP；空 = 后端默认端口）
    /// zenoh 后端用 key expression 表示 service，忽略这两个字段。
    std::string rpc_listen_endpoint;
    std::string rpc_connect_endpoint;

    /// 节点发现 / 掉线检测
    DiscoveryConfig discovery;

    ShmConfig shm;

    /// 网络传输配置（DESIGN §11.2 net）
    NetConfig net;

    /// 全局 QoS 默认 + topic 级规则（DESIGN §5.5 / §11.2 qos）
    QosConfig qos_default;
    std::vector<QosTopicRule> qos_topics;

    /// 访问控制（DESIGN §12）
    AclConfig acl;

    /// 本机全局注册表（DESIGN §9.2）
    RegistryConfig registry;

    /// 本节点名称（发现通告 / ACL 节点名维度）；空 = 进程名
    std::string node_name;

    /************************************************************************
     * @brief   创建并返回各字段为默认值的 Config 对象
     * @return  返回默认配置的 Config 对象
     * **********************************************************************
     * @remarks
     * node_name 为空时表示使用进程名作为节点名称
     ************************************************************************/
    static Config create_default() { return {}; }
};

}  // namespace yymw
