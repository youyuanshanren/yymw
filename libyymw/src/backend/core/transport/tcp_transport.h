/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   TCP 传输（DESIGN §6.2）：server/client 网格连接与握手交换节点身份
 * @file    tcp_transport.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 每连接一个读线程（先消费本地累积缓冲，§13.5），写侧按连接加锁 send_all。
 * 身份解析/去重在传输层内部完成，上层只见 node_id。
 ************************************************************************/

#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "itransport.h"

#include "../node_context.h"
#include "yymw/error_code.h"

namespace yymw {
namespace core {

/************************************************************************
 * @brief   TCP 传输实现，负责网格建连、握手、心跳判死与静态重连
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
class TcpTransport : public ITransport
{
public:
    using FrameSink = std::function<void( const std::string& node_id, Frame& )>;
    using PeerUp   = std::function<void( const std::string& node_id,
                                         const std::string& name,
                                         const std::string& host_id,
                                         std::uint32_t caps,
                                         const std::string& endpoint,
                                         const std::string& remote_ip,
                                         const std::string& udp_endpoint,
                                         const std::string& ipc_endpoint )>;
    using PeerDown = std::function<void( const std::string& node_id,
                                         const std::string& reason,
                                         ErrorCode code )>;

    /************************************************************************
     * @brief   构造 TcpTransport 对象，绑定节点上下文
     * @param   ctx 节点上下文
     * **********************************************************************
     * @remarks
     ************************************************************************/
    explicit TcpTransport( NodeContext& ctx );

    /************************************************************************
     * @brief   销毁 TcpTransport 对象
     * **********************************************************************
     * @remarks
     ************************************************************************/
    ~TcpTransport() override;

    /************************************************************************
     * @brief   设置帧接收与对端上/下线回调
     * @param   sink 收到帧回调
     * @param   up 对端上线回调；name 为对端 HELLO 通告的节点名（ACL 节点维度
     *          校验用，outbound 未握手时为空）
     * @param   down 对端掉线回调（DESIGN LINK_MONITOR §4.4）：reason ∈
     *          {"disconnect"(连接断开), "keepalive_timeout"(心跳/静默判死),
     *          "link_down"(本机链路断开), "bye"(对端优雅退出),
     *          "acl_denied"(ACL 拒绝), "unreachable"(网络不可达)}；code 为
     *          对应结构化错误码
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void set_handlers( FrameSink sink, PeerUp up, PeerDown down );

    /************************************************************************
     * @brief   启动 TCP 监听
     * @param   bind_ip 绑定的本机 IP
     * @param   port 期望监听端口
     * @param   actual 输出的实际监听端口
     * @return  true 表示成功；false 表示失败
     * **********************************************************************
     * @remarks
     ************************************************************************/
    bool start_listen( const std::string& bind_ip,
                       std::uint16_t port,
                       std::uint16_t* actual );

    /************************************************************************
     * @brief   异步连接目标（带后台退避重试），非阻塞返回
     * @param   ip 目标 IP
     * @param   port 目标端口
     * @param   persistent true 表示持久重连目标——重试不设上限（200ms→2s 封顶
     *          退避，直至 shutdown），且连接断开后由 drop_peer 自动按原目标
     *          重新发起（DESIGN §6.2）
     * **********************************************************************
     * @remarks
     * 用于静态配置目标（connect_endpoint / 定向订阅）；发现层建连的目标传
     * false，由重新发现触发重拨
     ************************************************************************/
    void connect( const std::string& ip,
                  std::uint16_t port,
                  bool persistent = false );

    /************************************************************************
     * @brief   获取当前已连接的节点 id 列表
     * @return  节点 id 列表
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] std::vector<std::string> connected_nodes() const;

    /************************************************************************
     * @brief   向已建立连接的对端节点发送一帧
     * @param   node_id 对端节点 id
     * @param   bytes 编解码后的帧字节
     * @return  true 表示发送成功；false 表示发送失败
     * **********************************************************************
     * @remarks
     ************************************************************************/
    bool send_to_node( const std::string& node_id,
                       const std::string& bytes ) override;

    /************************************************************************
     * @brief   获取传输类型
     * @return  TransportKind 枚举值，恒为 Tcp
     * **********************************************************************
     * @remarks
     ************************************************************************/
    TransportKind kind() const override { return TransportKind::Tcp; }

    /************************************************************************
     * @brief   查询是否为可靠通道
     * @return  恒为 true
     * **********************************************************************
     * @remarks
     ************************************************************************/
    bool is_reliable() const override { return true; }

    /************************************************************************
     * @brief   关闭传输并断开全部连接
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void shutdown() override;

    /************************************************************************
     * @brief   主动断开与指定节点的连接
     * @param   node_id 节点 id
     * **********************************************************************
     * @remarks
     * ACL 连接层拒绝（DESIGN §12）；断开不参与静态重连
     ************************************************************************/
    void close_node( const std::string& node_id );

    /************************************************************************
     * @brief   优雅关闭与指定节点的连接（对端发来 MSG_BYE，正常退出）
     * @param   node_id 节点 id
     * **********************************************************************
     * @remarks
     * 清理连接并触发 down 回调，不置 deny——静态持久目标在对端重启后仍会
     * 重拨（§3.0.1 要点 6）
     ************************************************************************/
    void graceful_close( const std::string& node_id );

    /************************************************************************
     * @brief   查询节点是否仍有存活连接
     * @param   node_id 节点 id
     * @return  true 表示有存活连接；false 表示没有
     * **********************************************************************
     * @remarks
     * leave/掉线去重判断用
     ************************************************************************/
    [[nodiscard]] bool is_node_connected( const std::string& node_id ) const;

    /************************************************************************
     * @brief   链路感知拨号控制（DESIGN LINK_MONITOR §4.5）
     * @param   paused true 表示暂停全部拨号（含在途拨号线程）；false 表示恢复
     *          并重拨全部持久目标
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void set_dial_paused( bool paused );

    /************************************************************************
     * @brief   立即重拨全部持久目标（link-up 恢复编排用）
     * **********************************************************************
     * @remarks
     * 在途/已连目标自动去重
     ************************************************************************/
    void redial_persistent();

    /************************************************************************
     * @brief   断开全部连接（链路 down 事件）
     * @param   reason 断开原因
     * @param   code 结构化错误码
     * **********************************************************************
     * @remarks
     * 秒级上报 link_down，不等心跳/内核超时
     ************************************************************************/
    void drop_all( const std::string& reason, ErrorCode code );

    /************************************************************************
     * @brief   按原因断开指定节点连接（链路 down 编排用）
     * @param   node_id 节点 id
     * @param   reason 断开原因
     * @param   code 结构化错误码
     * **********************************************************************
     * @remarks
     * 不置 deny，恢复后可重连
     ************************************************************************/
    void drop_node( const std::string& node_id,
                    const std::string& reason,
                    ErrorCode code );

    /************************************************************************
     * @brief   获取已发送帧累计数
     * @return  累计发送帧数
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] std::uint64_t sent_frames() const { return tcp_sent_.load(); }

    /************************************************************************
     * @brief   获取已接收帧累计数
     * @return  累计接收帧数
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] std::uint64_t recv_frames() const { return tcp_recv_.load(); }

    /************************************************************************
     * @brief   获取实际 TCP 监听端口
     * @return  监听端口号；0 表示未启用监听
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] std::uint16_t listen_port() const { return listen_port_; }

private:
    /************************************************************************
     * @brief   单条 TCP 连接的对端状态
     * @date    2026-12-07
     * **********************************************************************
     * @remarks
     ************************************************************************/
    struct Peer
    {
        std::atomic<int> fd { -1 };  // 原子化避免并发 drop 的 double-close
        std::mutex send_m;
        std::string node_id;
        std::string name;  // 对端节点名（HELLO 通告）
        std::string host_id;
        std::string remote_ip;  // 该连接的对端 IP（用于 UDP 通告端点兜底解析）
        std::uint16_t remote_port = 0;  // 对端端口（outbound 时为连接目标端口）
        bool outbound = false;  // 是否本侧主动发起的连接（静态重连依据）
        bool deny     = false;  // ACL 拒绝关闭（不参与静态重连）
        std::string
            udp_endpoint;  // 对端 HELLO 通告的 UDP 端点（"udp/ip:port"）
        std::string ipc_endpoint;  // 对端 HELLO 通告的 UDS 端点（"ipc/<路径>"）
        std::uint32_t caps = 0;
        bool hello_sent    = false;
        std::atomic<bool> alive { false };
        bool counted = false;  // 是否已登记到 node 映射（避免重复 on_peer_up）
        // 心跳活性（DESIGN LINK_MONITOR §4.3 路径 B）：任意帧收/发都刷新
        std::atomic<std::uint64_t> last_send_ms { 0 };
        std::atomic<std::uint64_t> last_recv_ms { 0 };
    };

    /************************************************************************
     * @brief   accept 线程主循环，接受入站连接
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void accept_loop();

    /************************************************************************
     * @brief   单连接读线程主循环，解析帧并分发回调
     * @param   p 对端连接状态
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void reader_loop( std::shared_ptr<Peer> p );

    /************************************************************************
     * @brief   向指定连接发送一帧
     * @param   p 对端连接状态
     * @param   f 待发送的帧
     * @return  true 表示成功；false 表示失败
     * **********************************************************************
     * @remarks
     ************************************************************************/
    bool send_frame( std::shared_ptr<Peer>& p, const Frame& f );

    /************************************************************************
     * @brief   连接握手完成后登记节点映射并触发上线回调
     * @param   p 对端连接状态
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void on_established( std::shared_ptr<Peer> p );

    /************************************************************************
     * @brief   断开指定连接并触发掉线回调
     * @param   p 对端连接状态
     * @param   reason 断开原因
     * @param   code 结构化错误码
     * **********************************************************************
     * @remarks
     * outbound 连接按静态持久目标自动重拨
     ************************************************************************/
    void drop_peer( const std::shared_ptr<Peer>& p,
                    const std::string& reason = "disconnect",
                    ErrorCode code            = ErrorCode::TransportDisconnected );

    /************************************************************************
     * @brief   登记后台线程以便集中持有与 join
     * @param   t 线程对象
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void add_thread( std::thread t );

    /************************************************************************
     * @brief   关闭指定节点连接的内部实现
     * @param   node_id 节点 id
     * @param   deny 是否标记为 ACL 拒绝（不参与静态重连）
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void close_node_impl( const std::string& node_id, bool deny );

    /************************************************************************
     * @brief   查询目标是否登记为静态持久重连目标
     * @param   ip 目标 IP
     * @param   port 目标端口
     * @return  true 表示是持久目标；false 表示不是
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] bool is_persistent_target( const std::string& ip,
                                             std::uint16_t port );

    /************************************************************************
     * @brief   拨号在途守卫，目标拨号线程退出（成功/放弃/停止）时清除在途标记
     * @date    2026-12-07
     * **********************************************************************
     * @remarks
     ************************************************************************/
    struct ConnectingGuard
    {
        TcpTransport* t;
        std::pair<std::string, std::uint16_t> key;

        /************************************************************************
         * @brief   析构守卫并清除目标的拨号在途标记
         * **********************************************************************
         * @remarks
         ************************************************************************/
        ~ConnectingGuard()
        {
            std::lock_guard<std::mutex> lk( t->targets_m_ );
            t->connecting_.erase( key );
        }
    };

    // 静态持久重连目标集合（"ip,port"）：connect(..., persistent=true) 登记，
    // drop_peer 据此对断开的 outbound 连接自动重拨
    mutable std::mutex targets_m_;
    std::set<std::pair<std::string, std::uint16_t>> persistent_targets_;
    std::set<std::pair<std::string, std::uint16_t>>
        connecting_;  // 拨号在途（DESIGN_OPT §3.5 CAS）

    NodeContext& ctx_;
    std::atomic<bool> stop_ { false };
    std::atomic<bool> dial_paused_ { false };  // 链路 down 期间暂停拨号（§4.5）

    int listen_fd_ = -1;
    std::thread accept_thread_;
    std::uint16_t listen_port_ = 0;

    std::atomic<std::uint64_t> tcp_sent_ { 0 };
    std::atomic<std::uint64_t> tcp_recv_ { 0 };

    mutable std::mutex peers_m_;
    std::unordered_map<std::string, std::shared_ptr<Peer>> by_node_;
    std::vector<std::shared_ptr<Peer>> all_peers_;

    // 后台线程（accept / reader / connect）集中持有并 join（DESIGN §13.1）
    std::mutex threads_m_;
    std::vector<std::thread> threads_;

    FrameSink sink_;
    PeerUp up_;
    PeerDown down_;
};

}  // namespace core
}  // namespace yymw
