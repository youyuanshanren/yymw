/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   自动发现与组网（DESIGN §9.1 / DESIGN_OPT §3.0.1 无网络路由表方案）
 * @file    discovery_manager.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * UDP beacon v2 通道：每个节点周期性在组播组（可选）+ 静态单播 peer 列表上
 * 通告自身信息（uuid/host_id/控制面 TCP 端点/能力位/metadata）**以及当前
 * pub/sub 主题集合（自包含）**。通告自包含 + 周期重发，接收侧无状态：
 * 每收一拍即做主题匹配 → 未连接则按 key 建连（MatchPlanner 在上层
 * CoreBackend），不维护目录副本。
 *
 * beacon v2 帧格式（显式小端，magic "YMD"，version=2；v1 直接忽略）：
 *   u8[3] magic | u8 version=2 | u8 flags(bit0 leave, bit1 topics_inline)
 *   str uuid | str name | str host_id
 *   u16 ctrl_port | u16 udp_port | u32 caps
 *   u32 topics_version | u64 topic_digest
 *   [topics_inline] u16 pub_count + str... | u16 sub_count + str...
 *   str metadata
 *   str system_id（可选尾部字段，DESIGN §18；旧版本解码到 metadata 即停、
 *   忽略尾部剩余，天然向后兼容）
 * 内联字节超限时 topics_inline=0（只带 digest 粗筛），连上后靠 SUB 重放
 * 自组织。
 *
 * 保留的最小状态：租约表仅用于判死（掉电/半开连接无 FIN）与去重，
 * 不承载目录语义。
 ************************************************************************/

#pragma once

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

/************************************************************************
 * @brief   发现到的对端节点（beacon 载荷 + 来源地址）
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
struct DiscoveredNode
{
    std::string uuid_hex;
    std::string name;
    std::string host_id;
    std::string system_id;           // 逻辑系统 ID（尾部可选字段，缺省同 host_id）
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

/************************************************************************
 * @brief   本节点通告的主题集合（随 beacon v2 内联；超限自动退化为仅 digest）
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
struct BeaconTopics
{
    std::vector<std::string> pubs;  // 本机发布的具体 topic（含 RPC 服务名）
    std::vector<std::string> subs;  // 本机订阅 pattern（含 RPC 客户端服务名）
    std::uint32_t version = 0;      // 每次变更 +1（回发通告去重用）
};

/************************************************************************
 * @brief   自动发现运行参数
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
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

/************************************************************************
 * @brief   自动发现管理器，周期收发 beacon 通告并维护对端租约表
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
class DiscoveryManager
{
public:
    using DiscoveredCb = std::function<void( const DiscoveredNode& )>;
    using LostCb       = std::function<void( const std::string& uuid_hex,
                                             const std::string& reason )>;
    using AnnounceCb = std::function<void( const DiscoveredNode& )>;

    /************************************************************************
     * @brief   构造 DiscoveryManager 对象，绑定节点上下文
     * @param   ctx 节点上下文
     * **********************************************************************
     * @remarks
     ************************************************************************/
    explicit DiscoveryManager( NodeContext& ctx );

    /************************************************************************
     * @brief   销毁 DiscoveryManager 对象
     * **********************************************************************
     * @remarks
     ************************************************************************/
    ~DiscoveryManager();

    /************************************************************************
     * @brief   禁用拷贝构造与拷贝赋值
     * @param   DiscoveryManager 被禁用拷贝的源对象
     * **********************************************************************
     * @remarks
     ************************************************************************/
    DiscoveryManager( const DiscoveryManager& )            = delete;
    DiscoveryManager& operator=( const DiscoveryManager& ) = delete;

    /************************************************************************
     * @brief   设置发现/丢失/通告三类事件回调
     * @param   on_disc 新发现对端回调
     * @param   on_lost 对端丢失回调
     * @param   on_announce 每收到一条（非自身、非 leave）beacon 即回调一次，
     *          接收侧无状态匹配的入口；可为空
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void setCallbacks( DiscoveredCb on_disc,
                        LostCb on_lost,
                        AnnounceCb on_announce = nullptr )
    {
        on_disc_     = std::move( on_disc );
        on_lost_     = std::move( on_lost );
        on_announce_ = std::move( on_announce );
    }

    /************************************************************************
     * @brief   更新本节点通告的 metadata，下一 beacon 生效（DESIGN §11
     *          update_discovery_metadata）
     * @param   m 新的 metadata 字符串
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void setSelfMetadata( std::string m )
    {
        std::lock_guard<std::mutex> lk( meta_m_ );
        self_meta_ = std::move( m );
    }

    /************************************************************************
     * @brief   更新本节点通告的主题集合（版本号内部自增），并触发立即补发一拍
     * @param   topics 新的主题集合
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void setSelfTopics( BeaconTopics topics );

    /************************************************************************
     * @brief   立即补发一拍通告，主题变更即时扩散用
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void poke() { poke_.store( true, std::memory_order_release ); }

    /************************************************************************
     * @brief   向指定对端单播回发一拍当前通告（匹配回发快路径，§3.0.1 要点 5）
     * @param   ip 对端 IP 地址
     * @param   port 对端 UDP 端口
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void pokeUnicast( const std::string& ip, std::uint16_t port );

    /************************************************************************
     * @brief   打开 socket 并启动发送/接收线程
     * @param   opt 发现运行参数
     * @return  true 表示成功；false 表示未启用（opt.enabled=false）或 socket
     *          创建失败
     * **********************************************************************
     * @remarks
     ************************************************************************/
    bool start( const DiscoveryOptions& opt );

    /************************************************************************
     * @brief   停止发现（发一条 leave beacon，join 线程）
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void stop();

    /************************************************************************
     * @brief   查询发现是否正在运行
     * @return  true 表示正在运行；false 表示已停止
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] bool running() const { return run_.load(); }

    /************************************************************************
     * @brief   获取当前节点表快照（排除自身）
     * @return  DiscoveredNode 列表
     * **********************************************************************
     * @remarks
     ************************************************************************/
    std::vector<DiscoveredNode> snapshot();

    // ---- beacon 编解码（显式小端，独立于数据帧；magic "YMD"，version=2）----

    /************************************************************************
     * @brief   beacon 通告帧结构
     * @date    2026-12-07
     * **********************************************************************
     * @remarks
     ************************************************************************/
    struct Beacon
    {
        std::string uuid_hex;
        std::string name;
        std::string host_id;
        std::string system_id;  // 尾部可选字段；旧版本不发则解码为空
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

    /************************************************************************
     * @brief   编码一帧 beacon 通告
     * @param   uuid_hex 本节点 uuid 十六进制串
     * @param   name 节点名
     * @param   host_id 主机 id
     * @param   ctrl_port 控制面 TCP 监听端口
     * @param   udp_port 数据报 UDP 端口
     * @param   caps 能力位
     * @param   metadata 元数据
     * @param   leave 是否为离开通告
     * @param   topics 内联主题集合；可为空
     * @param   system_id 逻辑系统 ID（DESIGN §18）；空 = 尾部不发（兼容旧格式）
     * @return  编码后的字节串
     * **********************************************************************
     * @remarks
     ************************************************************************/
    static std::string encodeBeacon( const std::string& uuid_hex,
                                      const std::string& name,
                                      const std::string& host_id,
                                      std::uint16_t ctrl_port,
                                      std::uint16_t udp_port,
                                      std::uint32_t caps,
                                      const std::string& metadata,
                                      bool leave,
                                      const BeaconTopics& topics = {},
                                      const std::string& system_id = {} );

    /************************************************************************
     * @brief   解码一帧 beacon 通告
     * @param   data 帧数据指针
     * @param   len 帧数据长度
     * @param   out 输出的解码结果
     * @return  true 表示解码成功；false 表示数据非法
     * **********************************************************************
     * @remarks
     ************************************************************************/
    static bool decodeBeacon( const char* data, std::size_t len, Beacon& out );

private:
    /************************************************************************
     * @brief   通告发送线程主循环，周期广播 beacon
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void sendLoop();

    /************************************************************************
     * @brief   通告接收线程主循环，接收并分发 beacon
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void recvLoop();

    /************************************************************************
     * @brief   处理一帧收到的 beacon，更新租约表并触发回调
     * @param   b 解码后的 beacon
     * @param   from_ip 来源 IP
     * @param   from_port 来源端口
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void handleBeacon( const Beacon& b,
                        const std::string& from_ip,
                        std::uint16_t from_port );

    /************************************************************************
     * @brief   按当前状态构建本节点的 beacon 通告帧
     * @param   leave 是否为离开通告
     * @return  编码后的通告字节串
     * **********************************************************************
     * @remarks
     ************************************************************************/
    std::string buildSelfBeacon( bool leave );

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
