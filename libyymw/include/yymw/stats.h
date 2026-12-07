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
    std::vector<TopicStats> topics;
};

}  // namespace yymw
