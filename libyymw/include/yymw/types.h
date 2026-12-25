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
 * 默认后端为自研 core；外部传输实现通过继承 IBackendManager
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
 * External : 自研段 + 描述符（当前唯一的数据面实现）
 * Auto     : 由后端按平台能力决定（支持则按 External 生效，否则等同
 *            Disabled）
 ************************************************************************/
enum class ShmMode : std::uint8_t
{
    Disabled = 0,
    External = 2,
    Auto     = 3,
};

/************************************************************************
 * @brief   发布范围（topic 级静态契约，创建时声明、生命周期内不变）
 * @date    2026-12-25
 * **********************************************************************
 * @remarks
 * 基础位为底层位掩码，可直接按位组合；常用组合已具名，调用方填单个
 * 枚举值即可（Qt 风格，如 QIODevice::ReadWrite）。
 * Shm 为修饰位，仅与 Host 组合有效：置位时同机投递优先零拷贝，对端
 * 能力不满足自动退拷贝（实现细节降级，不改变范围语义）。
 ************************************************************************/
enum class PubScope : std::uint8_t
{
    // ---- 基础位（底层值，高级用户可按位组合）----
    InProc = 0x01,   ///< 本进程（LocalBus 类型化投递）
    Host   = 0x02,   ///< 同机其它进程（UDS / SHM）
    Remote = 0x04,   ///< 跨网络节点
    Shm    = 0x08,   ///< 修饰位：同机强制 SHM 优先（仅与 Host 组合）

    // ---- 常用组合（调用方填这些就够了）----
    LocalOnly    = InProc,                          ///< 仅本进程
    HostOnly     = Host | Shm,                       ///< 同机其它进程，SHM 优先
    RemoteOnly   = Remote,                           ///< 仅出网
    LocalAndHost = InProc | Host | Shm,               ///< 本机闭环，不出网
    All          = InProc | Host | Shm | Remote,      ///< 不限制（等价旧签名默认行为）
    AllNoShm     = InProc | Host | Remote,           ///< 不限制，同机走拷贝通道
};

/************************************************************************
 * @brief   判断 PubScope 是否包含指定位
 * @param   scope 发布范围
 * @param   bit 待查询的位（仅 InProc/Host/Remote/Shm 基础位有意义）
 * @return  true 表示包含
 * **********************************************************************
 * @remarks
 ************************************************************************/
[[nodiscard]] constexpr bool hasScope( PubScope scope, PubScope bit ) noexcept
{
    return ( static_cast<std::uint8_t>( scope )
             & static_cast<std::uint8_t>( bit ) )
           != 0;
}

/************************************************************************
 * @brief   将 PubScope 枚举转换为可读名称字符串
 * @param   s 发布范围枚举值
 * @return  返回具名组合名或按位组合的 hex 表示（如 "0x03"）
 * **********************************************************************
 * @remarks
 ************************************************************************/
inline std::string pubScopeName( PubScope s )
{
    switch ( s )
    {
        case PubScope::LocalOnly :
            return "local_only";
        case PubScope::HostOnly :
            return "host_only";
        case PubScope::RemoteOnly :
            return "remote_only";
        case PubScope::LocalAndHost :
            return "local_and_host";
        case PubScope::All :
            return "all";
        case PubScope::AllNoShm :
            return "all_no_shm";
        // 基础位与对应具名组合值相同（LocalOnly==InProc、RemoteOnly==
        // Remote），上面的 case 已覆盖；此处仅列尚未命中的 Host/Shm。
        case PubScope::Host :
            return "host";
        case PubScope::Shm :
            return "shm";
    }
    return "0x" + std::to_string(
                     static_cast<unsigned>( static_cast<std::uint8_t>( s ) ) );
}

/************************************************************************
 * @brief   将 ShmMode 枚举转换为可读名称字符串
 * @param   m 共享内存工作模式枚举值
 * @return  返回 disabled、external 或 auto；未知枚举值返回 unknown
 * **********************************************************************
 * @remarks
 ************************************************************************/
inline const char* shmModeName( ShmMode m ) noexcept
{
    switch ( m )
    {
        case ShmMode::Disabled :
            return "disabled";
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
inline const char* shmAllocModeName( ShmAllocMode m ) noexcept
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
