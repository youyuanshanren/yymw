#pragma once

#include <cstdint>
#include <string>

namespace yymw {

/************************************************************************
 * @brief 底层通信后端
 *
 * 新增后端只需：实现 IBackendManager → 在 BackendRegistry 注册 →
 * 配置文件中填 "backend": "<名字>"。应用层无需修改。
 *
 * 注意：Zmq / Nng 仅在编译期启用对应后端时才可用；未启用时
 * IBackendManager::create() 会自动回退到 Zenoh。
 ************************************************************************/
enum class BackendType : std::uint8_t
{
    Zenoh = 0,
    Zmq   = 1,
    Nng   = 2,
};

inline const char* backend_type_name( BackendType t ) noexcept
{
    switch ( t )
    {
        case BackendType::Zenoh :
            return "Zenoh";
        case BackendType::Zmq :
            return "Zmq";
        case BackendType::Nng :
            return "Nng";
    }
    return "Unknown";
}

/************************************************************************
 * @brief 解析后端名字（配置文件 / 命令行使用）
 * @return false 表示名字无法识别
 ************************************************************************/
inline bool backend_type_from_string( const std::string& name,
                                       BackendType& out ) noexcept
{
    if ( name == "zenoh" || name == "zenohc" || name == "zenohpico" )
    {
        out = BackendType::Zenoh;
        return true;
    }
    if ( name == "zmq" || name == "zeromq" )
    {
        out = BackendType::Zmq;
        return true;
    }
    if ( name == "nng" )
    {
        out = BackendType::Nng;
        return true;
    }
    return false;
}

/// QoS / 可靠性
enum class Reliability : std::uint8_t
{
    BestEffort = 0,
    Reliable   = 1,
};

/************************************************************************
 * @brief 共享内存工作模式
 *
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
 * @brief External 模式的分配方式
 *
 * OneShot : 每条消息创建一个共享内存段（当前默认，兼容旧行为）
 * Pooled  : 启动时创建一个常驻大段，按 slot 复用，fd 只传一次
 ************************************************************************/
enum class ShmAllocMode : std::uint8_t
{
    OneShot = 0,
    Pooled  = 1,
};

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
