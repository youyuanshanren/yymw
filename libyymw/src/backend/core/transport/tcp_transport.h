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
 * 单事件循环线程模型（DESIGN §6.3 演进）：accept、收发、心跳判死、拨号
 * 退避重试全部收敛于一个 Poller 循环线程，线程数 O(1) 不随节点数增长。
 * 写侧两级缓冲：外部线程追加 pend 区（send_m 保护）→ CAS 排队 flush →
 * 循环线程无锁非阻塞写 socket。跨线程关闭/拨号请求经 LoopOp 队列交由
 * 循环线程执行，规避回调重入死锁。身份解析/去重在传输层内部完成，上层
 * 只见 node_id。
 ************************************************************************/

#pragma once

#include <atomic>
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

#include "../../pal/pal_poller.h"
#include "../node_context.h"
#include "../timer_heap.h"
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
                                         const std::string& ipc_endpoint,
                                         const std::string& system_id )>;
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
    void setHandlers( FrameSink sink, PeerUp up, PeerDown down );

    /************************************************************************
     * @brief   启动 TCP 监听
     * @param   bind_ip 绑定的本机 IP
     * @param   port 期望监听端口
     * @param   actual 输出的实际监听端口
     * @return  true 表示成功；false 表示失败
     * **********************************************************************
     * @remarks
     ************************************************************************/
    bool startListen( const std::string& bind_ip,
                       std::uint16_t port,
                       std::uint16_t* actual );

    /************************************************************************
     * @brief   异步连接目标（带退避重试），非阻塞返回
     * @param   ip 目标 IP
     * @param   port 目标端口
     * @param   persistent true 表示持久重连目标——重试不设上限（200ms→2s 封顶
     *          退避，直至 shutdown），且连接断开后按原目标自动重新发起
     *          （DESIGN §6.2）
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
    [[nodiscard]] std::vector<std::string> connectedNodes() const;

    /************************************************************************
     * @brief   向已建立连接的对端节点发送一帧
     * @param   node_id 对端节点 id
     * @param   bytes 编解码后的帧字节
     * @return  true 表示发送成功；false 表示发送失败
     * **********************************************************************
     * @remarks
     * 非阻塞写入连接输出缓冲后即返回，实际写出由事件循环驱动
     ************************************************************************/
    bool sendToNode( const std::string& node_id,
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
    bool isReliable() const override { return true; }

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
    void closeNode( const std::string& node_id );

    /************************************************************************
     * @brief   优雅关闭与指定节点的连接（对端发来 MSG_BYE，正常退出）
     * @param   node_id 节点 id
     * **********************************************************************
     * @remarks
     * 清理连接并触发 down 回调，不置 deny——静态持久目标在对端重启后仍会
     * 重拨（§3.0.1 要点 6）
     ************************************************************************/
    void gracefulClose( const std::string& node_id );

    /************************************************************************
     * @brief   查询节点是否仍有存活连接
     * @param   node_id 节点 id
     * @return  true 表示有存活连接；false 表示没有
     * **********************************************************************
     * @remarks
     * leave/掉线去重判断用
     ************************************************************************/
    [[nodiscard]] bool isNodeConnected( const std::string& node_id ) const;

    /************************************************************************
     * @brief   链路感知拨号控制（DESIGN LINK_MONITOR §4.5）
     * @param   paused true 表示暂停全部拨号（含在途重试）；false 表示恢复
     *          并重拨全部持久目标
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void setDialPaused( bool paused );

    /************************************************************************
     * @brief   立即重拨全部持久目标（link-up 恢复编排用）
     * **********************************************************************
     * @remarks
     * 在途/已连目标自动去重
     ************************************************************************/
    void redialPersistent();

    /************************************************************************
     * @brief   断开全部连接（链路 down 事件）
     * @param   reason 断开原因
     * @param   code 结构化错误码
     * **********************************************************************
     * @remarks
     * 秒级上报 link_down，不等心跳/内核超时
     ************************************************************************/
    void dropAll( const std::string& reason, ErrorCode code );

    /************************************************************************
     * @brief   按原因断开指定节点连接（链路 down 编排用）
     * @param   node_id 节点 id
     * @param   reason 断开原因
     * @param   code 结构化错误码
     * **********************************************************************
     * @remarks
     * 不置 deny，恢复后可重连
     ************************************************************************/
    void dropNode( const std::string& node_id,
                    const std::string& reason,
                    ErrorCode code );

    /************************************************************************
     * @brief   获取已发送帧累计数
     * @return  累计发送帧数
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] std::uint64_t sentFrames() const { return tcp_sent_.load(); }

    /************************************************************************
     * @brief   获取已接收帧累计数
     * @return  累计接收帧数
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] std::uint64_t recvFrames() const { return tcp_recv_.load(); }

    /************************************************************************
     * @brief   获取实际 TCP 监听端口
     * @return  监听端口号；0 表示未启用监听
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] std::uint16_t listenPort() const { return listen_port_; }

private:
    /************************************************************************
     * @brief   单条 TCP 连接的对端状态
     * @date    2026-12-07
     * **********************************************************************
     * @remarks
     * 收发状态（acc/out_buf/want_out 等）仅事件循环线程访问，无锁；
     * pend_buf 由外部线程追加（send_m 保护），循环线程搬运消费。
     ************************************************************************/
    struct Peer
    {
        std::atomic<int> fd { -1 };  // 原子化避免 shutdown 兜底与循环关闭竞态 double-close
        std::mutex send_m;  // 保护 pend_buf/pend_off（外部线程追加区）
        std::string pend_buf;  // 待写出缓冲（外部线程追加，send_m 保护）
        std::size_t pend_off = 0;  // pend_buf 已搬运偏移
        std::atomic<bool> flush_queued { false };  // flush 排队去重（CAS）
        std::string out_buf;  // 输出工作区（循环线程独占，自 pend 区搬运）
        std::size_t out_off = 0;  // out_buf 已写出偏移
        std::string acc;  // 输入累积缓冲（循环线程独占，§13.5）
        bool want_out = false;  // 是否注册 kPollOut（输出缓冲待续写）
        bool connecting = false;  // 非阻塞 connect 进行中（kPollOut 完成检测）
        bool dial_persistent = false;  // 本次拨号是否持久目标
        std::uint32_t dial_backoff_ms = 200;  // 下次重试退避时长
        std::int64_t dial_deadline_ms = 0;  // 非持久目标放弃时刻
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
        std::string system_id;     // 对端逻辑系统 ID（HELLO 尾字段，DESIGN §18）
        std::uint32_t caps = 0;
        bool hello_sent    = false;
        std::atomic<bool> alive { false };
        bool counted = false;  // 是否已登记到 node 映射（避免重复 on_peer_up）
        // 心跳活性（DESIGN LINK_MONITOR §4.3 路径 B）：任意帧收/发都刷新
        std::atomic<std::uint64_t> last_send_ms { 0 };
        std::atomic<std::uint64_t> last_recv_ms { 0 };
    };

    /************************************************************************
     * @brief   跨线程请求：外部线程投递，事件循环线程经 processLoopOps 消费
     * @date    2026-12-10
     * **********************************************************************
     * @remarks
     * closeNode/dropAll 等关闭请求与 connect 拨号请求统一走此队列，关闭
     * 动作由循环线程执行——onPeerUp 回调内重入 closeNode 不会死锁。
     ************************************************************************/
    struct LoopOp
    {
        enum class Kind
        {
            Close,
            Dial
        };
        Kind kind = Kind::Close;
        std::shared_ptr<Peer> p;  // Close：目标连接
        std::string ip;  // Dial：目标 IP
        std::uint16_t port = 0;  // Dial：目标端口
        bool persistent = false;  // Dial：是否持久目标
        bool deny = false;  // Close：ACL 拒绝标记（不参与静态重连）
        bool silent = false;  // Close：静默关闭（§13.3，无 down 回调/无重拨）
        std::string reason;  // Close：断开原因
        ErrorCode code = ErrorCode::TransportDisconnected;
    };

    /************************************************************************
     * @brief   懒启动事件循环（首次 startListen/connect 时调用）
     * **********************************************************************
     * @remarks
     * 创建 Poller、注册监听 fd、缓存配置并启动 loop 线程
     ************************************************************************/
    void ensureLoop();

    /************************************************************************
     * @brief   单事件循环主函数：事件处理 + flush 排空 + 请求队列 + 定时器
     * **********************************************************************
     * @remarks
     * 兜底 tick 上限 200ms，等价原 readerLoop 轮询节奏
     ************************************************************************/
    void loop();

    /************************************************************************
     * @brief   排空监听 fd 的待接受连接（每次非阻塞 accept 一次）
     * **********************************************************************
     * @remarks
     * 持续错误（如 fd 耗尽）按连续失败计数熔断休眠，防止忙转
     ************************************************************************/
    void handleAccept();

    /************************************************************************
     * @brief   可读事件处理：非阻塞收包并解析帧分发（带单轮读预算防饿死）
     * @param   p 对端连接状态
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void handleReadable( const std::shared_ptr<Peer>& p );

    /************************************************************************
     * @brief   单帧分发：HELLO 身份交换/去重、PING/PONG 心跳、DATA 上抛
     * @param   p 对端连接状态
     * @param   f 已解码帧
     * @return  true 表示连接继续有效；false 表示连接已被关闭
     * **********************************************************************
     * @remarks
     ************************************************************************/
    bool dispatchFrame( const std::shared_ptr<Peer>& p, Frame& f );

    /************************************************************************
     * @brief   非阻塞连接完成检测（kPollOut）：SO_ERROR 判定成败
     * @param   p 对端连接状态
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void handleConnectDone( const std::shared_ptr<Peer>& p );

    /************************************************************************
     * @brief   连接建立后的公共装配（accept/dial 共用）：注册可读并发 HELLO
     * @param   p 对端连接状态
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void setupConnectedPeer( const std::shared_ptr<Peer>& p );

    /************************************************************************
     * @brief   外部线程追加待发送数据到 pend 区（含高水位检查）
     * @param   p 对端连接状态
     * @param   data 待发送字节
     * @param   len 待发送字节数
     * @return  0 表示成功；-1 表示连接已关闭；-2 表示输出缓冲超高水位
     * **********************************************************************
     * @remarks
     ************************************************************************/
    int appendOutput( const std::shared_ptr<Peer>& p,
                       const char* data,
                       std::size_t len );

    /************************************************************************
     * @brief   将 pend 区待发数据搬运到循环线程工作区（send_m 持有时间最小化）
     * @param   p 对端连接状态
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void drainPending( Peer& p );

    /************************************************************************
     * @brief   非阻塞写出工作区缓冲直至写完/EAGAIN/失败
     * @param   p 对端连接状态
     * @return  true 表示连接继续有效；false 表示已判死关闭
     * **********************************************************************
     * @remarks
     * 部分写/EAGAIN 注册 kPollOut，待可写事件续写；写完回退仅监听 kPollIn
     ************************************************************************/
    bool flushOutput( const std::shared_ptr<Peer>& p );

    /************************************************************************
     * @brief   向指定连接发送一帧（事件循环线程内同步发送）
     * @param   p 对端连接状态
     * @param   f 待发送的帧
     * @return  true 表示发送成功；false 表示失败
     * **********************************************************************
     * @remarks
     ************************************************************************/
    bool sendFrame( const std::shared_ptr<Peer>& p, const Frame& f );

    /************************************************************************
     * @brief   发起一次非阻塞拨号（事件循环线程内）
     * @param   ip 目标 IP
     * @param   port 目标端口
     * @param   persistent 是否持久目标
     * @param   backoff 本次失败后的重试退避时长
     * @param   deadline 非持久目标放弃时刻
     * **********************************************************************
     * @remarks
     * 链路 down 暂停期间定时重试自身，直至 resume
     ************************************************************************/
    void startDial( const std::string& ip,
                     std::uint16_t port,
                     bool persistent,
                     std::uint32_t backoff,
                     std::int64_t deadline );

    /************************************************************************
     * @brief   拨号失败处理：清理在途连接并安排退避重试或放弃
     * @param   p 在途连接状态
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void dialFailed( const std::shared_ptr<Peer>& p );

    /************************************************************************
     * @brief   拨号重试编排：按退避重排或判定放弃（无在途连接时用）
     * @param   ip 目标 IP
     * @param   port 目标端口
     * @param   persistent 是否持久目标
     * @param   backoff 本次重试前的退避时长
     * @param   deadline 非持久目标放弃时刻
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void retryOrGiveUpDial( const std::string& ip,
                             std::uint16_t port,
                             bool persistent,
                             std::uint32_t backoff,
                             std::int64_t deadline );

    /************************************************************************
     * @brief   断开指定连接（事件循环线程内）：关 fd、摘登记、上报、重拨
     * @param   p 对端连接状态
     * @param   reason 断开原因
     * @param   code 结构化错误码
     * @param   silent true 表示静默关闭（无 down 回调、无重拨）
     * **********************************************************************
     * @remarks
     * outbound 持久目标断开自动重拨（DESIGN §6.2）
     ************************************************************************/
    void dropPeerNow( const std::shared_ptr<Peer>& p,
                       const std::string& reason,
                       ErrorCode code,
                       bool silent = false );

    /************************************************************************
     * @brief   重复连接静默关闭（§13.3）：不触发 down 回调、不重拨
     * @param   p 对端连接状态
     * **********************************************************************
     * @remarks
     * 互拨场景下后到连接被丢弃，若触发重拨会导致重复连接循环重建
     ************************************************************************/
    void silentClose( const std::shared_ptr<Peer>& p );

    /************************************************************************
     * @brief   从节点映射与全部连接表中摘除指定连接
     * @param   p 对端连接状态
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void removeFromRegistries( const std::shared_ptr<Peer>& p );

    /************************************************************************
     * @brief   投递跨线程关闭请求（外部线程调用）
     * @param   p 目标连接
     * @param   reason 断开原因
     * @param   code 结构化错误码
     * @param   deny ACL 拒绝标记
     * @param   silent 静默关闭标记
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void enqueueClose( const std::shared_ptr<Peer>& p,
                        const std::string& reason,
                        ErrorCode code,
                        bool deny,
                        bool silent );

    /************************************************************************
     * @brief   投递跨线程拨号请求（外部线程调用）
     * @param   ip 目标 IP
     * @param   port 目标端口
     * @param   persistent 是否持久目标
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void enqueueDial( const std::string& ip, std::uint16_t port, bool persistent );

    /************************************************************************
     * @brief   外部线程发送入队成功后排期 flush（CAS 去重 + 唤醒循环）
     * @param   p 目标连接
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void queueFlush( const std::shared_ptr<Peer>& p );

    /************************************************************************
     * @brief   消费跨线程请求队列（事件循环线程内）
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void processLoopOps();

    /************************************************************************
     * @brief   排空外部线程 flush 请求并写出对应连接缓冲（事件循环线程内）
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void drainFlushList();

    /************************************************************************
     * @brief   兜底 tick：握手完成连接的心跳探测与静默判死（≤200ms 节奏）
     * @param   now 当前单调毫秒时间戳
     * **********************************************************************
     * @remarks
     * 应用层心跳（DESIGN LINK_MONITOR §4.3 路径 B），等价原 readerLoop 轮询
     ************************************************************************/
    void tickPeers( std::uint64_t now );

    /************************************************************************
     * @brief   构造本节点 HELLO 通告帧
     * @return  HELLO 帧
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] Frame makeHello();

    /************************************************************************
     * @brief   关闭指定节点连接的内部实现
     * @param   node_id 节点 id
     * @param   deny 是否标记为 ACL 拒绝（不参与静态重连）
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void closeNodeImpl( const std::string& node_id, bool deny );

    /************************************************************************
     * @brief   查询目标是否登记为静态持久重连目标
     * @param   ip 目标 IP
     * @param   port 目标端口
     * @return  true 表示是持久目标；false 表示不是
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] bool isPersistentTarget( const std::string& ip,
                                             std::uint16_t port );

    // 静态持久重连目标集合（"ip,port"）：connect(..., persistent=true) 登记，
    // 断开后据此对 outbound 连接自动重拨
    mutable std::mutex targets_m_;
    std::set<std::pair<std::string, std::uint16_t>> persistent_targets_;
    std::set<std::pair<std::string, std::uint16_t>>
        connecting_;  // 拨号在途（DESIGN_OPT §3.5 CAS）

    NodeContext& ctx_;
    std::atomic<bool> stop_ { false };
    std::atomic<bool> dial_paused_ { false };  // 链路 down 期间暂停拨号（§4.5）

    int listen_fd_ = -1;
    std::uint16_t listen_port_ = 0;

    std::atomic<std::uint64_t> tcp_sent_ { 0 };
    std::atomic<std::uint64_t> tcp_recv_ { 0 };

    mutable std::mutex peers_m_;
    std::unordered_map<std::string, std::shared_ptr<Peer>> by_node_;
    std::vector<std::shared_ptr<Peer>> all_peers_;

    // ---- 单事件循环（DESIGN §6.3）：除 ops_m_/flush_m_ 保护成员外仅循环线程访问 ----
    mutable std::mutex loop_m_;  // ensureLoop 懒启动串行化
    pal::PollerHandle poller_ = nullptr;
    std::thread loop_thread_;
    std::unordered_map<int, std::shared_ptr<Peer>>
        peer_by_fd_;  // fd → 连接状态
    int accept_fails_ = 0;  // accept 连续失败计数（忙转熔断）

    // 跨线程请求队列（Close/Dial），循环线程经 processLoopOps 批量消费
    std::mutex ops_m_;
    std::vector<LoopOp> pending_ops_;

    // 外部线程 sendToNode 入队成功后的 flush 请求（flush_queued CAS 去重）
    std::mutex flush_m_;
    std::vector<std::shared_ptr<Peer>> flush_list_;

    TimerHeap timers_;  // 统一定时源：心跳探测/拨号退避/连接超时均由 loop 驱动

    // 配置缓存（ensureLoop 时读取一次）
    std::uint32_t ka_ms_ = 1000;  // 心跳间隔 ms（0 关闭）
    std::uint32_t pt_ms_ = 5000;  // 静默判死阈值 ms（0 关闭）
    std::uint32_t retry_ms_ = 30000;  // 非持久目标拨号重试窗口 ms
    std::size_t max_frame_ = 64u << 20;  // 单帧上限字节

    FrameSink sink_;
    PeerUp up_;
    PeerDown down_;
};

}  // namespace core
}  // namespace yymw
