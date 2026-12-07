/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   自动发现与组网（DESIGN §9.1 / DESIGN_OPT §3.0.1 无网络路由表方案）。
 * @file    discovery_manager.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once
// =============================================================================
// 自动发现与组网（DESIGN §9.1 / DESIGN_OPT §3.0.1 无网络路由表方案）。
//
// UDP beacon v2 通道：每个节点周期性在组播组（可选）+ 静态单播 peer 列表上通告
// 自身信息（uuid/host_id/控制面 TCP 端点/能力位/metadata）**以及当前 pub/sub
// 主题 集合（自包含）**。通告自包含 +
// 周期重发，接收侧无状态：每收一拍即做主题匹配 → 未连接则按 key
// 建连（MatchPlanner 在上层 CoreBackend），不维护目录副本。
//
// beacon v2 帧格式（显式小端，magic "YMD"，version=2；v1 直接忽略）：
//   u8[3] magic | u8 version=2 | u8 flags(bit0 leave, bit1 topics_inline)
//   str uuid | str name | str host_id
//   u16 ctrl_port | u16 udp_port | u32 caps
//   u32 topics_version | u64 topic_digest
//   [topics_inline] u16 pub_count + str... | u16 sub_count + str...
//   str metadata
// 内联字节超限时 topics_inline=0（只带 digest 粗筛），连上后靠 SUB 重放自组织。
//
// 保留的最小状态：租约表仅用于判死（掉电/半开连接无
// FIN）与去重，不承载目录语义。
// =============================================================================
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "node_context.h"

namespace yymw {
namespace core {

/// 发现到的对端节点（beacon 载荷 + 来源地址）。
struct DiscoveredNode
{
    std::string uuid_hex;
    std::string name;
    std::string host_id;
    std::string ctrl_ip;               // beacon 来源 IP（发起 TCP 连接的目标）
    std::uint16_t src_port       = 0;  // beacon 来源 UDP 端口（匹配回发通告用）
    std::uint16_t ctrl_port      = 0;  // 对端 TCP 控制面监听端口
    std::uint16_t udp_port       = 0;  // 对端 UDP 数据报端口
    std::uint32_t caps           = 0;
    std::uint32_t topics_version = 0;
    std::uint64_t topic_digest   = 0;
    std::vector<std::string>
        pub_topics;  // 对端发布的具体 topic（v2 内联时有效）
    std::vector<std::string> sub_patterns;  // 对端订阅 pattern（v2 内联时有效）
    std::uint64_t last_seen_ms = 0;
    std::string metadata;
};

/// 本节点通告的主题集合（随 beacon v2 内联；超限自动退化为仅 digest）。
struct BeaconTopics
{
    std::vector<std::string> pubs;  // 本机发布的具体 topic（含 RPC 服务名）
    std::vector<std::string> subs;  // 本机订阅 pattern（含 RPC 客户端服务名）
    std::uint32_t version = 0;      // 每次变更 +1（回发通告去重用）
};

struct DiscoveryOptions
{
    bool enabled             = false;
    std::string mcast_group  = "239.255.42.1";
    std::uint16_t mcast_port = 7400;
    std::uint32_t beacon_ms  = 500;
    std::uint32_t lease_ms   = 2000;
    std::string iface;  // 组播绑定的本机网卡 IP（可空）
    std::vector<std::string>
        unicast_peers;  // "ip:port" 静态兜底（组播不可用链路）
};

class DiscoveryManager
{
public:
    using DiscoveredCb = std::function<void( const DiscoveredNode& )>;
    using LostCb       = std::function<void( const std::string& uuid_hex,
                                             const std::string& reason )>;
    /// 每收到一条（非自身、非 leave）beacon
    /// 即回调一次——接收侧无状态匹配的入口。
    using AnnounceCb = std::function<void( const DiscoveredNode& )>;

    explicit DiscoveryManager( NodeContext& ctx );
    ~DiscoveryManager();

    DiscoveryManager( const DiscoveryManager& )            = delete;
    DiscoveryManager& operator=( const DiscoveryManager& ) = delete;

    void set_callbacks( DiscoveredCb on_disc,
                        LostCb on_lost,
                        AnnounceCb on_announce = nullptr )
    {
        on_disc_     = std::move( on_disc );
        on_lost_     = std::move( on_lost );
        on_announce_ = std::move( on_announce );
    }

    /// 更新本节点通告的 metadata（下一 beacon 生效）。DESIGN §11
    /// update_discovery_metadata。
    void set_self_metadata( std::string m )
    {
        std::lock_guard<std::mutex> lk( meta_m_ );
        self_meta_ = std::move( m );
    }

    /// 更新本节点通告的主题集合（版本号内部自增），并触发立即补发一拍。
    void set_self_topics( BeaconTopics topics );

    /// 立即补发一拍通告（主题变更即时扩散用）。
    void poke() { poke_.store( true, std::memory_order_release ); }

    /// 向指定对端单播回发一拍当前通告（匹配回发快路径，§3.0.1 要点 5）。
    void poke_unicast( const std::string& ip, std::uint16_t port );

    /// 打开 socket 并启动发送/接收线程。opt.enabled=false 或 socket 失败 → 返回
    /// false。
    bool start( const DiscoveryOptions& opt );
    /// 停止（发一条 leave beacon，join 线程）。
    void stop();

    [[nodiscard]] bool running() const { return run_.load(); }

    /// 当前节点表快照（排除自身）。
    std::vector<DiscoveredNode> snapshot();

    // ---- beacon 编解码（显式小端，独立于数据帧；magic "YMD"，version=2）----
    struct Beacon
    {
        std::string uuid_hex;
        std::string name;
        std::string host_id;
        std::uint16_t ctrl_port      = 0;
        std::uint16_t udp_port       = 0;
        std::uint32_t caps           = 0;
        bool leave                   = false;
        bool topics_inline           = false;
        std::uint32_t topics_version = 0;
        std::uint64_t topic_digest   = 0;
        std::vector<std::string> pub_topics;
        std::vector<std::string> sub_patterns;
        std::string metadata;
    };

    static std::string encode_beacon( const std::string& uuid_hex,
                                      const std::string& name,
                                      const std::string& host_id,
                                      std::uint16_t ctrl_port,
                                      std::uint16_t udp_port,
                                      std::uint32_t caps,
                                      const std::string& metadata,
                                      bool leave,
                                      const BeaconTopics& topics = {} );
    static bool decode_beacon( const char* data, std::size_t len, Beacon& out );

private:
    void send_loop();
    void recv_loop();
    void handle_beacon( const Beacon& b,
                        const std::string& from_ip,
                        std::uint16_t from_port );
    std::string build_self_beacon( bool leave );

    NodeContext& ctx_;
    DiscoveryOptions opt_;
    int fd_                   = -1;
    std::uint16_t bound_port_ = 0;

    std::atomic<bool> run_ { false };
    std::thread send_th_, recv_th_;

    DiscoveredCb on_disc_;
    LostCb on_lost_;
    AnnounceCb on_announce_;

    std::mutex meta_m_;
    std::string self_meta_;
    std::mutex topics_m_;
    BeaconTopics self_topics_;  // 通告主题集合（version 由本类维护自增）
    std::atomic<bool> poke_ { false };  // 主题变更/显式 poke → 立即补发一拍

    std::mutex tbl_m_;
    std::unordered_map<std::string, DiscoveredNode>
        table_;  // uuid_hex → node（仅判死/去重用）
};

}  // namespace core
}  // namespace yymw
