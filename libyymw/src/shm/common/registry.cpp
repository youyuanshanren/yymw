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

void Registry::registerProvider( ProviderPtr provider )
{
    if ( !provider )
    {
        return;
    }
    const auto key = static_cast<std::uint32_t>( provider->protocol() );
    std::lock_guard<std::mutex> lk( mutex_ );
    providers_[ key ] = std::move( provider );
}

void Registry::registerAttacher( AttacherPtr attacher )
{
    if ( !attacher )
    {
        return;
    }
    const auto key = static_cast<std::uint32_t>( attacher->protocol() );
    std::lock_guard<std::mutex> lk( mutex_ );
    attachers_[ key ] = std::move( attacher );
}

void Registry::unregisterProvider( Protocol protocol )
{
    std::lock_guard<std::mutex> lk( mutex_ );
    providers_.erase( static_cast<std::uint32_t>( protocol ) );
}

void Registry::unregisterAttacher( Protocol protocol )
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

ProviderPtr Registry::providerShared( Protocol protocol ) const
{
    std::lock_guard<std::mutex> lk( mutex_ );
    const auto it = providers_.find( static_cast<std::uint32_t>( protocol ) );
    return it == providers_.end() ? nullptr : it->second;
}

AttacherPtr Registry::attacherShared( Protocol protocol ) const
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
        auto provider = makeWin32Provider();
        if ( !provider || !provider->init( cfg, err ) )
        {
            ok = false;
        }
        else
        {
            registerProvider( std::move( provider ) );
            registerAttacher( makeWin32Attacher() );
        }
    }
#endif

#if YYMW_PLATFORM_POSIX && !YYMW_PLATFORM_ANDROID && !YYMW_PLATFORM_QNX
    // POSIX shm：Linux/macOS 有 shm_open；Android 的 NDK 不暴露该接口，
    // 只注册 ashmem/memfd provider；QNX 走下方专用分支。
    {
        auto provider = makePosixProvider();
        if ( !provider || !provider->init( cfg, err ) )
        {
            ok = false;
        }
        else
        {
            registerProvider( std::move( provider ) );
            registerAttacher( makePosixAttacher() );
        }
    }
#endif

#if YYMW_PLATFORM_QNX
    // QNX POSIX shm（/dev/shmem），协议号 QnxPosix
    {
        auto provider = makeQnxPosixProvider();
        if ( !provider || !provider->init( cfg, err ) )
        {
            ok = false;
        }
        else
        {
            registerProvider( std::move( provider ) );
            registerAttacher( makeQnxPosixAttacher() );
        }
    }

    // QNX typed memory：编译开关 YYMW_HAS_QNX_TYPED_SHM + 运行时环境变量
    // YYMW_ENABLE_QNX_TYPED_MEM 同时开启才注册。
    //   YYMW_QNX_TYPED_MEM_PATH 指定 typed path（默认 /dev/mem/ram/contig-64M）
#if defined( YYMW_HAS_QNX_TYPED_SHM )
    {
        // 优先级：Config（ProviderConfig）> 环境变量 > 默认
        bool enabled = cfg.enable_qnx_typed_mem;
        if ( !enabled )
        {
            const char* enable = ::getenv( "YYMW_ENABLE_QNX_TYPED_MEM" );
            enabled = ( enable != nullptr && enable[ 0 ] != '\0'
                        && enable[ 0 ] != '0' );
        }
        if ( enabled )
        {
            ProviderConfig typed_cfg    = cfg;
            typed_cfg.protocol          = Protocol::QnxTypedMem;
            typed_cfg.enable_fd_channel = false;
            std::string path = cfg.qnx_typed_mem_path;
            if ( path.empty() )
            {
                if ( const char* env_path = ::getenv( "YYMW_QNX_TYPED_MEM_PATH" );
                     env_path != nullptr && env_path[ 0 ] != '\0' )
                {
                    path = env_path;
                }
                else
                {
                    path = "/dev/mem/ram/contig-64M";
                }
            }
            typed_cfg.device = path;
            auto provider    = makeQnxTypedProvider();
            if ( !provider || !provider->init( typed_cfg, err ) )
            {
                // typed mem 属可选能力，失败不阻塞整体初始化
                ok = false;
            }
            else
            {
                registerProvider( std::move( provider ) );
                registerAttacher( makeQnxTypedAttacher() );
            }
        }
    }
#endif
#endif  // YYMW_PLATFORM_QNX

#if !YYMW_PLATFORM_WINDOWS && !YYMW_PLATFORM_QNX
    // dmabuf（dma-heap）：Linux 内核机制，Android 同样可用。
    // init 只创建 fd 通道、不触碰堆节点，设备无 dma-heap 时也不阻塞。
    {
        auto provider = makeDmabufProvider();
        if ( !provider || !provider->init( cfg, err ) )
        {
            ok = false;
        }
        else
        {
            registerProvider( std::move( provider ) );
            registerAttacher( makeDmabufAttacher() );
        }
    }
#endif

#if YYMW_PLATFORM_ANDROID
    {
        auto provider = makeAshmemProvider();
        if ( !provider || !provider->init( cfg, err ) )
        {
            ok = false;
        }
        else
        {
            registerProvider( std::move( provider ) );
            registerAttacher( makeAshmemAttacher() );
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
