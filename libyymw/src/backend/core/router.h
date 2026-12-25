/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   选路与多发（DESIGN §5.4）：本机 pub/sub 直接投递 + 远端订阅者经传输发送
 * @file    router.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 接收侧按 (source_node, seq) 去重后经回调线程池保序投递。
 * M1 仅本机 + TCP，单跳投递（不做跨节点桥接转发，M2+ 扩展多发）。
 ************************************************************************/

#pragma once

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
#include "yymw/types.h"

namespace yymw {
namespace core {

class QosScheduler;

/************************************************************************
 * @brief   消息路由器，负责本机投递、远端发送与接收侧去重保序
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
class Router
{
public:
    /************************************************************************
     * @brief   构造 Router 对象，绑定节点上下文与各协作组件
     * @param   ctx 节点上下文
     * @param   reg 主题注册表
     * @param   dedup 去重窗口
     * @param   exec 回调执行器
     * @param   net 可靠传输通道
     * **********************************************************************
     * @remarks
     ************************************************************************/
    Router( NodeContext& ctx,
            TopicRegistry& reg,
            DedupWindow& dedup,
            CallbackExecutor& exec,
            ITransport& net );

    /************************************************************************
     * @brief   配置尽力而为（BestEffort）数据的次级通道（UDP/组播）与 QoS 调度器
     * @param   dgram 次级通道；空表示不启用
     * @param   qos QoS 调度器；空表示全部按可靠处理
     * **********************************************************************
     * @remarks
     * 设置后，routePublish 依据生效 QoS 的 reliability 选择通道：
     * BestEffort 优先走 dgram，不可达（对端未登记地址/发送失败）则回退到
     * 可靠通道 net。DESIGN §5.4/§5.5。
     ************************************************************************/
    void setBesteffortChannel( ITransport* dgram, QosScheduler* qos ) noexcept
    {
        dgram_ = dgram;
        qos_   = qos;
    }

    /************************************************************************
     * @brief   配置同机数据通道（UDS，DESIGN §6.2）
     * @param   local 同机通道；空表示不启用
     * @param   pick 判定对端是否走同机通道的回调；为空表示全部不走
     * **********************************************************************
     * @remarks
     * pick(node_id) 返回 true 的对端，DATA 帧优先走 local 通道，
     * 发送失败回退可靠通道 net。
     * 另被 Router 用于 scope 过滤时的同机/异机对端分类。
     ************************************************************************/
    void setLocalChannel( ITransport* local,
                            std::function<bool( const std::string& )> pick )
    {
        local_      = local;
        pick_local_ = std::move( pick );
    }

    /************************************************************************
     * @brief   数据接收入钩子（router 固定 relay 扇出 + 历史回看写入，DESIGN §18）
     * @param   hook 形如 f(from_node, src_uuid, frame, body)；空=不启用
     * **********************************************************************
     * @remarks
     * onData 去重通过后、本机投递前调用（无论本机是否有匹配订阅）；非 router
     * 节点不设置，行为与现状完全一致。
     ************************************************************************/
    using IngestHook = std::function<void( const std::string& from_node,
                                            const std::string& src_uuid,
                                            const Frame& f,
                                            const std::string& body )>;
    void setIngestHook( IngestHook hook )
    {
        ingest_ = std::move( hook );
    }

    /************************************************************************
     * @brief   发布一条精确主题消息，本机匹配订阅直接投递，远端订阅者经传输发送
     * @param   topic 主题名
     * @param   data 数据指针
     * @param   size 数据字节数
     * @return  true 表示至少成功送达一路；false 表示全部失败
     * **********************************************************************
     * @remarks
     * 本机无订阅且无远端时返回 true，视为正常静默
     ************************************************************************/
    bool routePublish( const std::string& topic,
                        const void* data,
                        std::size_t size );

    /************************************************************************
     * @brief   按发布范围发布消息：本机/同机/异机投递按 scope 位过滤
     * @param   topic 主题名
     * @param   data 数据指针
     * @param   size 数据字节数
     * @param   scope 发布范围（创建时声明、生命周期内不变）
     * @return  true 表示至少成功送达一路；false 表示全部失败
     * **********************************************************************
     * @remarks
     * InProc 位：本机直接投递（同进程字节订阅者，不含 LocalBus 类型订阅）
     * Host 位：同机对端（UDS/TCP）发送；Remote 位：异机对端发送
     * scope == All 时与 routePublish 三参版本行为完全一致
     ************************************************************************/
    bool routePublish( const std::string& topic,
                        const void* data,
                        std::size_t size,
                        PubScope scope );

    /************************************************************************
     * @brief   处理收到的 DATA 帧，去重后投递给本机订阅者
     * @param   from_node 链路对端身份
     * @param   f 收到的 DATA 帧
     * @param   transport_tag 来源通道标注
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void onData( const std::string& from_node,
                  const Frame& f,
                  const char* transport_tag = "tcp" );

    /************************************************************************
     * @brief   投递一个已 attach 的共享内存段给本机订阅者，去重后投递
     * @param   src 发布节点身份
     * @param   seg 已 attach 的共享内存段
     * @param   topic 主题名
     * @param   seq 序列号
     * **********************************************************************
     * @remarks
     * DESIGN §7
     ************************************************************************/
    void deliverShm( const std::string& src,
                      yyshm::SegmentPtr seg,
                      const std::string& topic,
                      std::uint64_t seq );

    /************************************************************************
     * @brief   本机发起的零拷贝发布，向本进程内订阅者直接投递（不去重）
     * @param   topic 主题名
     * @param   seg 共享内存段
     * @param   src_uuid 发布节点身份
     * @param   seq 序列号
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void deliverShmLocal( const std::string& topic,
                            const yyshm::SegmentPtr& seg,
                            const std::string& src_uuid,
                            std::uint64_t seq );

    /************************************************************************
     * @brief   获取下一个发送序列号
     * @return  自增后的序列号
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] std::uint64_t nextSeq();

    /************************************************************************
     * @brief   获取本机投递消息累计数
     * @return  累计投递条数
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] std::uint64_t deliveredLocal() const
    {
        return delivered_.load();
    }

    /************************************************************************
     * @brief   获取远端发送消息累计数
     * @return  累计发送条数
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] std::uint64_t sentRemote() const
    {
        return sent_remote_.load();
    }

    /************************************************************************
     * @brief   获取次级通道（UDP/组播）发送消息累计数
     * @return  累计发送条数
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] std::uint64_t sentDgram() const
    {
        return sent_dgram_.load();
    }

    /************************************************************************
     * @brief   获取重复消息丢弃累计数
     * @return  累计丢弃条数
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] std::uint64_t dupDropped() const
    {
        return dup_dropped_.load();
    }

    // ---- 主题级指标（DESIGN §3.3 stats.h；NodeStats::topics 数据源）----

    /************************************************************************
     * @brief   累计共享内存发布路径的逐主题计数
     * @param   topic 主题名
     * **********************************************************************
     * @remarks
     * route_publish_shm 调用，Router 外的发送侧
     ************************************************************************/
    void noteShmPublished( const std::string& topic );

    /************************************************************************
     * @brief   累计发布层 ACL 拒绝等外部丢弃的逐主题计数
     * @param   topic 主题名
     * @param   n 丢弃条数
     * **********************************************************************
     * @remarks
     * Router 外的发送侧
     ************************************************************************/
    void noteDropped( const std::string& topic, std::size_t n );

    /************************************************************************
     * @brief   获取主题级指标快照
     * @return  TopicStats 列表
     * **********************************************************************
     * @remarks
     * CoreBackend::stats() 填充 NodeStats::topics
     ************************************************************************/
    [[nodiscard]] std::vector<TopicStats> topicStats() const;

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
    IngestHook ingest_;  // router 数据接收入钩子（DESIGN §18；空=关）

    std::atomic<std::uint64_t> out_seq_ { 0 };
    std::atomic<std::uint64_t> delivered_ { 0 };
    std::atomic<std::uint64_t> sent_remote_ { 0 };
    std::atomic<std::uint64_t> sent_dgram_ { 0 };
    std::atomic<std::uint64_t> dup_dropped_ { 0 };

    /************************************************************************
     * @brief   累计本机发布路径的逐主题计数
     * @param   topic 主题名
     * **********************************************************************
     * @remarks
     * 主题级计数属低频路径，锁保护即可
     ************************************************************************/
    void notePublished( const std::string& topic );

    /************************************************************************
     * @brief   累计接收侧的逐主题计数
     * @param   topic 主题名
     * @param   n 接收条数
     * **********************************************************************
     * @remarks
     * 主题级计数属低频路径，锁保护即可
     ************************************************************************/
    void noteReceived( const std::string& topic, std::size_t n );

    /************************************************************************
     * @brief   累计去重丢弃的逐主题计数
     * @param   topic 主题名
     * **********************************************************************
     * @remarks
     * 主题级计数属低频路径，锁保护即可
     ************************************************************************/
    void noteDedup( const std::string& topic );

    mutable std::mutex ts_m_;
    std::unordered_map<std::string, TopicStats> ts_;
};

}  // namespace core
}  // namespace yymw
