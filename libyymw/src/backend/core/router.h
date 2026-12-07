/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   选路与多发（DESIGN §5.4）：本机 pub/sub 直接投递 +
 * 远端订阅者经传输发送；
 * @file    router.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once
// 选路与多发（DESIGN §5.4）：本机 pub/sub 直接投递 + 远端订阅者经传输发送；
// 接收侧按 (source_node, seq) 去重后经回调线程池保序投递。
// M1 仅本机 + TCP，单跳投递（不做跨节点桥接转发，M2+ 扩展多发）。
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "callback_executor.h"
#include "dedup_window.h"
#include "frame_codec.h"
#include "node_context.h"
#include "topic_registry.h"

#include "transport/itransport.h"
#include "yymw/message.h"
#include "yymw/stats.h"

namespace yymw {
namespace core {

class QosScheduler;

class Router
{
public:
    Router( NodeContext& ctx,
            TopicRegistry& reg,
            DedupWindow& dedup,
            CallbackExecutor& exec,
            ITransport& net );

    /// 配置尽力而为（BestEffort）数据的次级通道（UDP/组播）与 QoS
    /// 调度器（可空）。 设置后，route_publish 依据生效 QoS 的 reliability
    /// 选择通道：BestEffort 优先走
    /// dgram，不可达（对端未登记地址/发送失败）则回退到可靠通道 net。DESIGN
    /// §5.4/§5.5。
    void set_besteffort_channel( ITransport* dgram, QosScheduler* qos ) noexcept
    {
        dgram_ = dgram;
        qos_   = qos;
    }

    /// 配置同机数据通道（UDS，DESIGN §6.2）：pick(node_id) 返回 true 的对端，
    /// DATA 帧优先走 local 通道，发送失败回退可靠通道 net。local/pick 均可空。
    void set_local_channel( ITransport* local,
                            std::function<bool( const std::string& )> pick )
    {
        local_      = local;
        pick_local_ = std::move( pick );
    }

    /// 发布一条精确主题消息：本机匹配订阅直接投递，远端订阅者经传输发送。
    /// 返回是否至少成功送达一路（本机无订阅且无远端时返回
    /// true，视为正常静默）。
    bool route_publish( const std::string& topic,
                        const void* data,
                        std::size_t size );

    /// 处理收到的 DATA 帧（去重 + 本机投递）。from_node
    /// 为链路对端身份，transport_tag 标注来源通道。
    void on_data( const std::string& from_node,
                  const Frame& f,
                  const char* transport_tag = "tcp" );

    /// 投递一个已 attach 的共享内存段给本机订阅者（去重后）。src
    /// 为发布节点身份。DESIGN §7。
    void deliver_shm( const std::string& src,
                      yyshm::SegmentPtr seg,
                      const std::string& topic,
                      std::uint64_t seq );

    /// 本机发起的零拷贝发布：向本进程内订阅者直接投递（不去重）。
    void deliver_shm_local( const std::string& topic,
                            const yyshm::SegmentPtr& seg,
                            const std::string& src_uuid,
                            std::uint64_t seq );

    [[nodiscard]] std::uint64_t next_seq();

    [[nodiscard]] std::uint64_t delivered_local() const
    {
        return delivered_.load();
    }

    [[nodiscard]] std::uint64_t sent_remote() const
    {
        return sent_remote_.load();
    }

    [[nodiscard]] std::uint64_t sent_dgram() const
    {
        return sent_dgram_.load();
    }

    [[nodiscard]] std::uint64_t dup_dropped() const
    {
        return dup_dropped_.load();
    }

    // ---- 主题级指标（DESIGN §3.3 stats.h；NodeStats::topics 数据源）----
    /// 共享内存发布路径的逐主题计数（route_publish_shm 调用，Router
    /// 外的发送侧）。
    void note_shm_published( const std::string& topic );
    /// 发布层 ACL 拒绝等外部丢弃的逐主题计数（Router 外的发送侧）。
    void note_dropped( const std::string& topic, std::size_t n );
    /// 主题级指标快照（CoreBackend::stats() 填充 NodeStats::topics）。
    [[nodiscard]] std::vector<TopicStats> topic_stats() const;

private:
    NodeContext& ctx_;
    TopicRegistry& reg_;
    DedupWindow& dedup_;
    CallbackExecutor& exec_;
    ITransport& net_;
    ITransport* dgram_ = nullptr;  // BestEffort 次级通道（UDP/组播；空=不启用）
    QosScheduler* qos_ = nullptr;  // 生效 QoS 解析（空=全部按可靠处理）
    ITransport* local_ = nullptr;  // 同机 UDS 数据通道（空=不启用）
    std::function<bool( const std::string& )> pick_local_;  // 对端是否走 UDS

    std::atomic<std::uint64_t> out_seq_ { 0 };
    std::atomic<std::uint64_t> delivered_ { 0 };
    std::atomic<std::uint64_t> sent_remote_ { 0 };
    std::atomic<std::uint64_t> sent_dgram_ { 0 };
    std::atomic<std::uint64_t> dup_dropped_ { 0 };

    // 主题级计数（低频路径，锁保护即可）
    void note_published( const std::string& topic );
    void note_received( const std::string& topic, std::size_t n );
    void note_dedup( const std::string& topic );

    mutable std::mutex ts_m_;
    std::unordered_map<std::string, TopicStats> ts_;
};

}  // namespace core
}  // namespace yymw
