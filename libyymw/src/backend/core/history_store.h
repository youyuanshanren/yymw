/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   内存环形历史回看缓存（DESIGN §18.4）：router 专用，仅内存不落盘
 * @file    history_store.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-11
 * **********************************************************************
 * @remarks
 * 对标 zenoh storage 插件的 "Subscriber + Queryable 组合"（router 核心不
 * 缓存；z_pub_cache 同）内建化：按 history.patterns 命中的主题把收到的帧
 * 存入每 topic 环形队列，供迟加入节点经 RPC 查询回看。
 * 三重上限：depth（帧数）/ max_bytes_per_topic / ttl_ms，满则丢最旧并计数
 * （禁止静默丢帧，DESIGN §13.8）。
 * 分块消息（大帧）不入历史：单条 chunk 碎片无法独立回放，put 拦截携带分块
 * 头的帧并计数（chunkedSkipped），视频帧等大帧天然被排除。
 * 条目保留原始 (src_uuid, seq, ts)，回放与实时流并行时由接收端 DedupWindow
 * 吸收重复（DESIGN §18.4 无重叠合并约定）。
 ************************************************************************/

#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "yymw/config.h"

namespace yymw {
namespace core {

/************************************************************************
 * @brief   历史条目（值语义，payload 为自有拷贝）
 * @date    2026-12-11
 * **********************************************************************
 * @remarks
 ************************************************************************/
struct HistoryEntry
{
    std::string src_uuid;  // 原始发布者 uuid（透传，不改写）
    std::uint64_t seq = 0;  // 原始帧序号
    std::uint64_t ts_ms = 0;  // 入store 时刻（monotonic ms）
    std::string payload;
};

/************************************************************************
 * @brief   查询条件（映射 zenoh selector：start/stop 时间窗、last、limit）
 * @date    2026-12-11
 * **********************************************************************
 * @remarks
 ************************************************************************/
struct HistoryQuery
{
    std::string topic;  // 精确主题
    std::uint64_t start_ms = 0;    // 时间窗起点（含）；0=不限
    std::uint64_t stop_ms = 0;     // 时间窗终点（含）；0=不限
    std::uint64_t before_seq = 0;  // 仅返回 seq < before_seq 的条目；0=不限
    std::uint32_t limit = 0;       // 返回条数上限（取最新侧）；0=不限
    bool last_only = false;        // 仅返回最新一条
    std::uint64_t max_bytes = 0;   // 响应总字节上限；超限截断最旧并置 truncated
};

/************************************************************************
 * @brief   查询结果
 * @date    2026-12-11
 * **********************************************************************
 * @remarks
 ************************************************************************/
struct HistoryQueryResult
{
    std::vector<HistoryEntry> entries;  // 按 seq 升序
    bool truncated = false;  // 因 max_bytes 丢弃过更旧条目
};

/************************************************************************
 * @brief   每 topic 回看概览（ListBacklog 数据源）
 * @date    2026-12-11
 * **********************************************************************
 * @remarks
 ************************************************************************/
struct HistoryBacklog
{
    std::string topic;
    std::uint32_t count = 0;
    std::uint64_t bytes = 0;
    std::uint64_t min_seq = 0;
    std::uint64_t max_seq = 0;
    std::uint64_t min_ts_ms = 0;
    std::uint64_t max_ts_ms = 0;
};

/************************************************************************
 * @brief   历史回看缓存后端接口。本期唯一实现为内存环形；磁盘后端
 *          （对齐 zenoh-backend 思路）替换实现即可，查询线格式不变。
 * @date    2026-12-11
 * **********************************************************************
 * @remarks
 ************************************************************************/
class IHistoryBackend
{
public:
    virtual ~IHistoryBackend() = default;

    virtual void put( const std::string& topic,
                       const std::string& src_uuid,
                       std::uint64_t seq,
                       std::uint64_t ts_ms,
                       const char* data,
                       std::size_t len ) = 0;

    virtual HistoryQueryResult query( const HistoryQuery& q ) = 0;

    virtual std::vector<HistoryBacklog> backlog(
        const std::string& topic_filter ) = 0;
};

/************************************************************************
 * @brief   内存环形历史缓存（线程安全；传输线程写、RPC 线程读）
 * @date    2026-12-11
 * **********************************************************************
 * @remarks
 ************************************************************************/
class HistoryStore final : public IHistoryBackend
{
public:
    explicit HistoryStore( const HistoryConfig& cfg );

    HistoryStore( const HistoryStore& )            = delete;
    HistoryStore& operator=( const HistoryStore& ) = delete;

    /************************************************************************
     * @brief   存入一条帧数据；超 depth/字节/TTL 上限时丢最旧并计数
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void put( const std::string& topic,
               const std::string& src_uuid,
               std::uint64_t seq,
               std::uint64_t ts_ms,
               const char* data,
               std::size_t len ) override;

    /************************************************************************
     * @brief   按条件查询（时间窗 / before_seq / limit / last）
     * @param   q 查询条件
     * @return  命中条目（seq 升序）
     * **********************************************************************
     * @remarks
     ************************************************************************/
    HistoryQueryResult query( const HistoryQuery& q ) override;

    /************************************************************************
     * @brief   回看概览；topic_filter 为空返回全部 topic
     * @param   topic_filter 精确主题过滤
     * @return  每 topic 的 count/bytes/seq/时间范围
     * **********************************************************************
     * @remarks
     ************************************************************************/
    std::vector<HistoryBacklog> backlog(
        const std::string& topic_filter ) override;

    /// 被淘汰（丢最旧）条目数
    [[nodiscard]] std::uint64_t evicted() const { return evicted_.load(); }

    /// 被淘汰条目累计字节数
    [[nodiscard]] std::uint64_t evictedBytes() const
    {
        return evicted_bytes_.load();
    }

    /// 因单帧超过 max_bytes_per_topic 被拒存的条目数
    [[nodiscard]] std::uint64_t rejected() const { return rejected_.load(); }

    /// 因携带分块头（大帧自动分块的碎片，无法独立回放）被拦截的条目数
    [[nodiscard]] std::uint64_t chunkedSkipped() const
    {
        return chunked_skipped_.load();
    }

private:
    struct TopicRing
    {
        std::deque<HistoryEntry> entries;
        std::uint64_t bytes = 0;  // 含 payload 累计字节
    };

    HistoryConfig cfg_;
    std::mutex m_;
    std::unordered_map<std::string, TopicRing> rings_;

    // 超限淘汰属低频路径，原子计数即可
    std::atomic<std::uint64_t> evicted_ { 0 };
    std::atomic<std::uint64_t> evicted_bytes_ { 0 };
    std::atomic<std::uint64_t> rejected_ { 0 };
    std::atomic<std::uint64_t> chunked_skipped_ { 0 };
};

}  // namespace core
}  // namespace yymw
