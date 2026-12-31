/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   主题级指标（DESIGN §3.3 / §13）
 * @file    stats.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace yymw {

/************************************************************************
 * @brief   主题级指标（DESIGN §3.3 / §13）
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
struct TopicStats
{
    std::string topic;
    std::uint64_t published     = 0;
    std::uint64_t received      = 0;
    std::uint64_t dropped       = 0;  ///< BestEffort 队列满 / deadline 丢弃
    std::uint64_t dedup_dropped = 0;  ///< 去重窗口丢弃的重复帧
    std::uint64_t reassemble_timeouts = 0;
};

/************************************************************************
 * @brief   节点级指标（诊断用，flush()/stats() 返回）
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
struct NodeStats
{
    std::string node_id;
    std::string host_id;
    std::uint64_t tcp_sent            = 0;
    std::uint64_t tcp_recv            = 0;
    std::uint64_t udp_sent            = 0;
    std::uint64_t udp_recv            = 0;
    std::uint64_t mcast_sent          = 0;
    std::uint64_t mcast_recv          = 0;
    std::uint64_t ipc_sent            = 0;
    std::uint64_t ipc_recv            = 0;
    std::uint64_t shm_published       = 0;
    std::uint64_t shm_received        = 0;
    std::uint64_t shm_forced_reclaims = 0;  ///< 读者崩溃后强收的 slot 数
    std::uint64_t net_dropped         = 0;  ///< 网络路径丢帧总数
    std::uint64_t peers_connected     = 0;
    // ---- router/relay/历史回看指标（DESIGN §18；非 router 节点恒为 0）----
    std::uint64_t relay_fanout_sent   = 0;  ///< relay 扇出帧数（含 SHM 描述符）
    std::uint64_t relay_fanout_dropped = 0;  ///< relay 扇出丢弃帧数
    std::uint64_t relay_shm_alloc_fail = 0;  ///< 扇出 SHM 分配失败（回退拷贝）
    std::uint64_t relay_direct_fallback = 0;  ///< router 不可见回退直连的订阅重放次数
    std::uint64_t history_stored      = 0;  ///< 历史缓存累计存入帧
    std::uint64_t history_evicted     = 0;  ///< 历史缓存淘汰帧（丢最旧）
    std::uint64_t history_evicted_bytes = 0;  ///< 淘汰累计字节
    // ---- 全局注册表健康度（损坏自愈/重试可观测，见 fix_plan §5.3）----
    bool          registry_active   = false;  ///< 注册表当前是否已打开
    std::string   registry_path;              ///< 实际段路径/名称
    std::string   registry_error;             ///< 最近失败原因（成功为空）
    std::uint64_t registry_repairs  = 0;      ///< 原地修复次数（打开期+tick）
    std::uint64_t registry_reclaims = 0;      ///< 运行期槽位重新认领次数
    std::uint64_t registry_reopens  = 0;      ///< 退避重试打开成功次数
    std::vector<TopicStats> topics;
    // ---- 注册表启动策略与本机 fallback 可观测性 ----
    std::string registry_mode;        ///< "shm" | "loopback_directory" | "disabled"
    std::string bootstrap_role;       ///< "none" | "leader" | "follower" | "reconnecting"
    std::string bootstrap_endpoint;   ///< 如 "tcp/127.0.0.1:17832" 或 "uds/@yymw_ldb_xxxx"
    std::string bootstrap_generation; ///< 当前 Leader 任期 generation_id
    std::string fallback_reason;      ///< 进入/维持 fallback 的原因
};

}  // namespace yymw
