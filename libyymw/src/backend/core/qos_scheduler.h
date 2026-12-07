/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   QoS 调度（DESIGN §5.5）：把"全局默认 → topic 规则 →
 * 单次覆盖"三级合并成
 * @file    qos_scheduler.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once
// QoS 调度（DESIGN §5.5）：把"全局默认 → topic 规则 → 单次覆盖"三级合并成
// 生效 QoS，并为每个远端 Peer 维护一条有界发送队列（PeerSendQueue），绑定到
// 对应传输通道。Router 在选路时把帧交给本调度器入队，写线程按优先级发出。
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "peer_send_queue.h"

#include "transport/itransport.h"
#include "yymw/qos.h"

namespace yymw {
namespace core {

class QosScheduler
{
public:
    QosScheduler() = default;

    QosScheduler( QosConfig def, std::vector<QosTopicRule> rules )
        : default_( def )
        , rules_( std::move( rules ) )
    {
    }

    void set_default( const QosConfig& d ) { default_ = d; }

    void set_rules( std::vector<QosTopicRule> r ) { rules_ = std::move( r ); }

    [[nodiscard]] const QosConfig& default_qos() const { return default_; }

    /// 三级合并生效 QoS（override 可为空）。
    [[nodiscard]] QosConfig resolve(
        const std::string& topic,
        const QosOverride* override_ = nullptr ) const;

    /// 绑定/解绑某对端的发送通道；入队后由队列写线程调用 t.send_to_node。
    void attach_peer( const std::string& node_id, ITransport* t );
    void detach_peer( const std::string& node_id );
    [[nodiscard]] bool has_peer( const std::string& node_id ) const;

    /// 所有对端队列当前待发送帧数之和（flush 排空判定用）。
    [[nodiscard]] std::size_t pending_total() const;

    /// 测试/受控调度：true 时新绑定队列不启写线程，由 drain_peer_one 手动驱动。
    void use_manual_peers( bool m ) { manual_peers_ = m; }

    /// 入队一帧到指定对端；返回 false 表示无该对端队列（丢弃/未缓冲）。
    bool enqueue( const std::string& node_id,
                  const std::string& topic,
                  const std::string& frame_bytes,
                  const QosOverride* override_ = nullptr );

    // 供测试：手动模式的对端队列直接排空一条。
    bool drain_peer_one( const std::string& node_id,
                         std::int64_t now_override = -1 );

    void shutdown();

    struct Stats
    {
        std::uint64_t enqueued         = 0;
        std::uint64_t sent             = 0;
        std::uint64_t failed           = 0;
        std::uint64_t dropped_depth    = 0;
        std::uint64_t dropped_deadline = 0;
        std::uint64_t dropped_lifespan = 0;
        std::uint64_t dropped_no_peer  = 0;
    };

    [[nodiscard]] Stats snapshot_stats() const;

private:
    struct Peer
    {
        std::unique_ptr<PeerSendQueue> queue;
    };

    QosConfig default_ {};
    std::vector<QosTopicRule> rules_;
    mutable std::mutex mu_;
    std::unordered_map<std::string, Peer> peers_;
    bool manual_peers_             = false;
    std::uint64_t dropped_no_peer_ = 0;
};

}  // namespace core
}  // namespace yymw
