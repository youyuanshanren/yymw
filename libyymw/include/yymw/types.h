/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   基础类型与枚举定义（可靠性、传输通道、SHM 模式等）
 * @file    types.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 默认后端为 zenoh；第三方传输层通过继承 IBackendManager
 * （yymw/backend.h）实现并注入 Middleware，适配层由外部维护。
 ************************************************************************/

#pragma once

#include <cstdint>
#include <string>

namespace yymw {

/************************************************************************
 * @brief   QoS / 可靠性
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
enum class Reliability : std::uint8_t
{
    BestEffort = 0,
    Reliable   = 1,
};

/************************************************************************
 * @brief   传输通道类型（DESIGN §3.1 / §6）
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * Unknown 由 Endpoint 解析失败时返回；Inproc 表示同进程投递。
 ************************************************************************/
enum class TransportKind : std::uint8_t
{
    Unknown   = 0,
    Tcp       = 1,
    Udp       = 2,
    Multicast = 3,
    Broadcast = 4,
    Ipc       = 5,
    WebSocket = 6,
    Shm       = 7,
    Inproc    = 8,
};

/************************************************************************
 * @brief   历史缓存策略（DESIGN §5.5）
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
enum class HistoryKind : std::uint8_t
{
    KeepLast = 0,  ///< 队列满丢最旧
    KeepAll  = 1,  ///< 队列满阻塞或返回失败（见 block_on_full）
};

/************************************************************************
 * @brief   发送调度优先级（0 最高 ~ 9 最低）
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
using Priority = std::uint8_t;

/************************************************************************
 * @brief   共享内存工作模式
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * Disabled : 完全关闭，所有消息走拷贝
 * Native   : zenoh-c 原生 SHM（仅 Linux + zenohc）
 * External : 自研段 + 描述符（QNX / Android / 跨后端 / Linux 强制）
 * Auto     : 编译期平台决定（Linux→Native，其余→External）
 ************************************************************************/
enum class ShmMode : std::uint8_t
{
    Disabled = 0,
    Native   = 1,
    External = 2,
    Auto     = 3,
};

/************************************************************************
 * @brief   将 ShmMode 枚举转换为可读名称字符串
 * @param   m 共享内存工作模式枚举值
 * @return  返回 disabled、native、external 或 auto；未知枚举值返回 unknown
 * **********************************************************************
 * @remarks
 ************************************************************************/
inline const char* shm_mode_name( ShmMode m ) noexcept
{
    switch ( m )
    {
        case ShmMode::Disabled :
            return "disabled";
        case ShmMode::Native :
            return "native";
        case ShmMode::External :
            return "external";
        case ShmMode::Auto :
            return "auto";
    }
    return "unknown";
}

/************************************************************************
 * @brief   External 模式的分配方式
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * OneShot : 每条消息创建一个共享内存段（当前默认，兼容旧行为）
 * Pooled  : 启动时创建一个常驻大段，按 slot 复用，fd 只传一次
 ************************************************************************/
enum class ShmAllocMode : std::uint8_t
{
    OneShot = 0,
    Pooled  = 1,
};

/************************************************************************
 * @brief   将 ShmAllocMode 枚举转换为可读名称字符串
 * @param   m External 模式下的共享内存分配方式枚举值
 * @return  返回 oneshot 或 pooled；未知枚举值返回 unknown
 * **********************************************************************
 * @remarks
 ************************************************************************/
inline const char* shm_alloc_mode_name( ShmAllocMode m ) noexcept
{
    switch ( m )
    {
        case ShmAllocMode::OneShot :
            return "oneshot";
        case ShmAllocMode::Pooled :
            return "pooled";
    }
    return "unknown";
}

}  // namespace yymw
