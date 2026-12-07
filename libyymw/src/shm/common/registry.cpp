/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   Win32 命名映射对象：同一会话内按名字 attach，无需 fd 传递
 * @file    registry.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "yyshm/registry.h"

#include <cstdlib>

#include "platform_factories.h"

namespace yyshm {

Registry& Registry::instance()
{
    static Registry registry;
    return registry;
}

void Registry::register_provider( ProviderPtr provider )
{
    if ( !provider )
    {
        return;
    }
    const auto key = static_cast<std::uint32_t>( provider->protocol() );
    std::lock_guard<std::mutex> lk( mutex_ );
    providers_[ key ] = std::move( provider );
}

void Registry::register_attacher( AttacherPtr attacher )
{
    if ( !attacher )
    {
        return;
    }
    const auto key = static_cast<std::uint32_t>( attacher->protocol() );
    std::lock_guard<std::mutex> lk( mutex_ );
    attachers_[ key ] = std::move( attacher );
}

void Registry::unregister_provider( Protocol protocol )
{
    std::lock_guard<std::mutex> lk( mutex_ );
    providers_.erase( static_cast<std::uint32_t>( protocol ) );
}

void Registry::unregister_attacher( Protocol protocol )
{
    std::lock_guard<std::mutex> lk( mutex_ );
    attachers_.erase( static_cast<std::uint32_t>( protocol ) );
}

Provider* Registry::provider( Protocol protocol ) const
{
    std::lock_guard<std::mutex> lk( mutex_ );
    const auto it = providers_.find( static_cast<std::uint32_t>( protocol ) );
    return it == providers_.end() ? nullptr : it->second.get();
}

Attacher* Registry::attacher( Protocol protocol ) const
{
    std::lock_guard<std::mutex> lk( mutex_ );
    const auto it = attachers_.find( static_cast<std::uint32_t>( protocol ) );
    return it == attachers_.end() ? nullptr : it->second.get();
}

ProviderPtr Registry::provider_shared( Protocol protocol ) const
{
    std::lock_guard<std::mutex> lk( mutex_ );
    const auto it = providers_.find( static_cast<std::uint32_t>( protocol ) );
    return it == providers_.end() ? nullptr : it->second;
}

AttacherPtr Registry::attacher_shared( Protocol protocol ) const
{
    std::lock_guard<std::mutex> lk( mutex_ );
    const auto it = attachers_.find( static_cast<std::uint32_t>( protocol ) );
    return it == attachers_.end() ? nullptr : it->second;
}

std::vector<Protocol> Registry::protocols() const
{
    std::lock_guard<std::mutex> lk( mutex_ );
    std::vector<Protocol> out;
    out.reserve( providers_.size() );
    for ( const auto& kv : providers_ )
    {
        out.push_back( static_cast<Protocol>( kv.first ) );
    }
    return out;
}

bool Registry::supports( Protocol protocol ) const
{
    std::lock_guard<std::mutex> lk( mutex_ );
    return providers_.count( static_cast<std::uint32_t>( protocol ) ) != 0;
}

bool Registry::bootstrap( const ProviderConfig& cfg, std::string* err )
{
    bool ok = true;

#if YYMW_PLATFORM_WINDOWS
    // Win32 命名映射对象：同一会话内按名字 attach，无需 fd 传递
    {
        auto provider = make_win32_provider();
        if ( !provider || !provider->init( cfg, err ) )
        {
            ok = false;
        }
        else
        {
            register_provider( std::move( provider ) );
            register_attacher( make_win32_attacher() );
        }
    }
#endif

#if YYMW_PLATFORM_POSIX && !YYMW_PLATFORM_ANDROID && !YYMW_PLATFORM_QNX
    // POSIX shm：Linux/macOS 有 shm_open；Android 的 NDK 不暴露该接口，
    // 只注册 ashmem/memfd provider；QNX 走下方专用分支。
    {
        auto provider = make_posix_provider();
        if ( !provider || !provider->init( cfg, err ) )
        {
            ok = false;
        }
        else
        {
            register_provider( std::move( provider ) );
            register_attacher( make_posix_attacher() );
        }
    }
#endif

#if YYMW_PLATFORM_QNX
    // QNX POSIX shm（/dev/shmem），协议号 QnxPosix
    {
        auto provider = make_qnx_posix_provider();
        if ( !provider || !provider->init( cfg, err ) )
        {
            ok = false;
        }
        else
        {
            register_provider( std::move( provider ) );
            register_attacher( make_qnx_posix_attacher() );
        }
    }

    // QNX typed memory：编译开关 YYMW_HAS_QNX_TYPED_SHM + 运行时环境变量
    // YYMW_ENABLE_QNX_TYPED_MEM 同时开启才注册。
    //   YYMW_QNX_TYPED_MEM_PATH 指定 typed path（默认 /dev/mem/ram/contig-64M）
#if defined( YYMW_HAS_QNX_TYPED_SHM )
    {
        const char* enable = ::getenv( "YYMW_ENABLE_QNX_TYPED_MEM" );
        if ( enable != nullptr && enable[ 0 ] != '\0' && enable[ 0 ] != '0' )
        {
            ProviderConfig typed_cfg    = cfg;
            typed_cfg.protocol          = Protocol::QnxTypedMem;
            typed_cfg.enable_fd_channel = false;
            const char* path            = ::getenv( "YYMW_QNX_TYPED_MEM_PATH" );
            typed_cfg.device = path != nullptr ? path
                                               : "/dev/mem/ram/contig-64M";
            auto provider    = make_qnx_typed_provider();
            if ( !provider || !provider->init( typed_cfg, err ) )
            {
                // typed mem 属可选能力，失败不阻塞整体初始化
                ok = false;
            }
            else
            {
                register_provider( std::move( provider ) );
                register_attacher( make_qnx_typed_attacher() );
            }
        }
    }
#endif
#endif  // YYMW_PLATFORM_QNX

#if !YYMW_PLATFORM_WINDOWS && !YYMW_PLATFORM_QNX
    // dmabuf（dma-heap）：Linux 内核机制，Android 同样可用。
    // init 只创建 fd 通道、不触碰堆节点，设备无 dma-heap 时也不阻塞。
    {
        auto provider = make_dmabuf_provider();
        if ( !provider || !provider->init( cfg, err ) )
        {
            ok = false;
        }
        else
        {
            register_provider( std::move( provider ) );
            register_attacher( make_dmabuf_attacher() );
        }
    }
#endif

#if YYMW_PLATFORM_ANDROID
    {
        auto provider = make_ashmem_provider();
        if ( !provider || !provider->init( cfg, err ) )
        {
            ok = false;
        }
        else
        {
            register_provider( std::move( provider ) );
            register_attacher( make_ashmem_attacher() );
        }
    }
#endif

    // 至少要有一个可用 provider，否则数据面完全不可用。
    // 早期实现会静默返回 true，调用方无法感知（Windows 曾出现"能编能链、
    // 零拷贝能力为 0"），这里改为显式失败。
    {
        std::lock_guard<std::mutex> lk( mutex_ );
        if ( providers_.empty() )
        {
            if ( err != nullptr && err->empty() )
            {
                *err = std::string( "shm: no provider available on platform '" )
                       + YYMW_PLATFORM_NAME + "'";
            }
            ok = false;
        }
    }

    return ok;
}

void Registry::clear()
{
    std::lock_guard<std::mutex> lk( mutex_ );
    providers_.clear();
    attachers_.clear();
}

}  // namespace yyshm
