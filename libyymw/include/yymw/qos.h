/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   QoS 配置（DESIGN §5.5）
 * @file    qos.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once

#include <cstdint>

#include "yymw/types.h"

namespace yymw {

/************************************************************************
 * @brief   QoS 配置（DESIGN §5.5）
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 可三处配置：全局默认 → topic 级（JSON）→ 单次发布覆盖（QosOverride）。
 * 后者覆盖前者。首版实现 Reliability / History / Depth / Deadline /
 * Priority / Lifespan 六项。
 ************************************************************************/
struct QosConfig
{
    Reliability reliability   = Reliability::Reliable;
    HistoryKind history       = HistoryKind::KeepLast;
    std::uint32_t depth       = 64;  ///< 每订阅者发送队列深度
    std::uint32_t deadline_ms = 0;   ///< 0 = 无 deadline
    std::uint32_t lifespan_ms = 0;   ///< 0 = 不过期
    std::uint8_t priority     = 5;   ///< 0 最高 ~ 9 最低
    bool block_on_full =
        false;  ///< KeepAll 且队列满时：true 阻塞，false 返回失败
};

/************************************************************************
 * @brief   单次发布 QoS 覆盖
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 仅当字段被显式置位（has_xxx）时才覆盖发布/订阅 QoS，其余沿用配置值。
 ************************************************************************/
struct QosOverride
{
    bool has_reliability = false;
    bool has_priority    = false;
    bool has_deadline    = false;

    Reliability reliability   = Reliability::Reliable;
    std::uint8_t priority     = 5;
    std::uint32_t deadline_ms = 0;

    /************************************************************************
     * @brief   设置本次发布要覆盖的可靠性策略
     * @param   r 要覆盖的可靠性枚举值，BestEffort 或 Reliable
     * @return  返回当前 QosOverride 引用，支持链式调用
     * **********************************************************************
     * @remarks
     * 调用后 has_reliability 置为 true，该字段才会在发布/订阅时覆盖配置值
     ************************************************************************/
    QosOverride& set_reliability( Reliability r ) noexcept
    {
        reliability     = r;
        has_reliability = true;
        return *this;
    }

    /************************************************************************
     * @brief   设置本次发布要覆盖的发送优先级
     * @param   p 优先级数值，0 最高、9 最低
     * @return  返回当前 QosOverride 引用，支持链式调用
     * **********************************************************************
     * @remarks
     * 调用后 has_priority 置为 true，该字段才会在发布/订阅时覆盖配置值
     ************************************************************************/
    QosOverride& set_priority( std::uint8_t p ) noexcept
    {
        priority     = p;
        has_priority = true;
        return *this;
    }

    /************************************************************************
     * @brief   设置本次发布要覆盖的 deadline
     * @param   ms deadline 时长，单位为毫秒，0 表示无 deadline
     * @return  返回当前 QosOverride 引用，支持链式调用
     * **********************************************************************
     * @remarks
     * 调用后 has_deadline 置为 true，该字段才会在发布/订阅时覆盖配置值
     ************************************************************************/
    QosOverride& set_deadline( std::uint32_t ms ) noexcept
    {
        deadline_ms  = ms;
        has_deadline = true;
        return *this;
    }
};

/************************************************************************
 * @brief   topic 级 QoS 规则（JSON 配置 qos.topics[]，DESIGN §11.2）
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * pattern 支持通配符；命中时覆盖全局默认 QoS。
 ************************************************************************/
struct QosTopicRule
{
    std::string pattern;  ///< 主题通配表达式
    bool has_reliability    = false;
    Reliability reliability = Reliability::Reliable;
    bool has_transport      = false;
    TransportKind transport =
        TransportKind::Unknown;      ///< 期望通道（tcp/udp/mcast...）
    std::string transport_endpoint;  ///< 如 mcast 组地址 "239.255.42.10:7410"
    std::uint32_t depth       = 0;   ///< 0 = 沿用默认
    std::uint8_t priority     = 5;
    std::uint32_t deadline_ms = 0;
};

}  // namespace yymw
