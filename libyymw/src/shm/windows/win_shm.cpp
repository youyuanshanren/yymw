/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   Win32 命名映射段
 * @file    win_shm.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

// ======================================================================
// Windows 共享内存实现（命名映射对象）
//
// 语义对齐 posix_shm.cpp：
//   - CreateFileMappingA(INVALID_HANDLE_VALUE, ...) 创建页文件支撑的命名
//     映射对象，名字放在当前会话命名空间（"Local\" 前缀），跨进程可直接
//     OpenFileMappingA 按名字打开，因此不需要 fd 传递通道；
//   - 段头 / 引用计数 / 延迟回收流程完全复用 yyshm 公共实现；
//   - 最后一个持有者释放时关闭自己的句柄即可：对象在所有句柄关闭、视图
//     全部解除映射后由内核销毁，等价于 POSIX 的 shm_unlink；
//   - 名字在创建者关闭句柄后即从命名空间移除（对新 attach 不可见），
//     与 POSIX unlink 行为一致。
//
// 限制：
//   - "Local\" 为会话内可见，服务进程（session 0）与用户进程互通需要
//     "Global\" 前缀 + SeCreateGlobalPrivilege，属部署选项，不在默认路径；
//   - 无 fd 传递，跨进程只能按名字 attach（supports_fd_passing() = false）。
// ======================================================================

#include "../common/platform_factories.h"
#include "yymw/platform.h"

#if YYMW_PLATFORM_WINDOWS

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include <windows.h>

#include "yyshm/refcount.h"

namespace yyshm {
namespace {

std::string make_name( const std::string& prefix )
{
    static std::atomic<std::uint64_t> counter { 0 };
    std::ostringstream os;
    // Local\ = 当前会话命名空间；进程内自增 + pid 保证唯一
    os << "Local\\" << prefix << "_" << ::GetCurrentProcessId() << "_"
       << counter.fetch_add( 1, std::memory_order_relaxed );
    return os.str();
}

std::uint64_t next_generation()
{
    static std::atomic<std::uint64_t> gen { 1 };
    return gen.fetch_add( 1, std::memory_order_relaxed );
}

std::string last_error_text( const char* what )
{
    std::ostringstream os;
    os << what << " failed, GetLastError=" << ::GetLastError();
    return os.str();
}

bool close_handle( HANDLE& h )
{
    if ( h == nullptr || h == INVALID_HANDLE_VALUE )
    {
        return false;
    }
    ::CloseHandle( h );
    h = nullptr;
    return true;
}

/************************************************************************
 * @brief   Win32 命名映射段
 * **********************************************************************
 * @remarks
 ************************************************************************/
class Win32Segment final : public Segment
{
public:
    Win32Segment( std::string name,
                  HANDLE mapping,
                  void* base,
                  std::size_t size,
                  Descriptor desc )
        : name_( std::move( name ) )
        , mapping_( mapping )
        , base_( base )
        , size_( size )
        , desc_( desc )
    {
    }

    ~Win32Segment() override { release(); }

    [[nodiscard]] const Descriptor& descriptor() const override
    {
        return desc_;
    }

    [[nodiscard]] void* base() override { return base_; }

    [[nodiscard]] const void* base() const override { return base_; }

    [[nodiscard]] void* data() override
    {
        return static_cast<std::uint8_t*>( base_ ) + ShmHeader::kHeaderSize
               + desc_.offset;
    }

    [[nodiscard]] const void* data() const override
    {
        return static_cast<const std::uint8_t*>( base_ )
               + ShmHeader::kHeaderSize + desc_.offset;
    }

    [[nodiscard]] std::size_t size() const override
    {
        return static_cast<std::size_t>( desc_.length );
    }

    [[nodiscard]] std::size_t segment_size() const override { return size_; }

    [[nodiscard]] bool writable() const override { return true; }

    [[nodiscard]] Protocol protocol() const override { return Protocol::Win32; }

    [[nodiscard]] std::uint64_t generation() const override
    {
        return desc_.generation;
    }

    void retain() override
    {
        if ( auto* h = header(); h != nullptr )
        {
            yyshm::retain( h );
        }
    }

    [[nodiscard]] std::uint64_t refcount() const override
    {
        if ( auto* h = header(); h != nullptr )
        {
            return h->refcount.load( std::memory_order_acquire );
        }
        return 0;
    }

    void release() override
    {
        if ( released_.exchange( true ) )
        {
            return;
        }
        if ( auto* h = header(); h != nullptr )
        {
            yyshm::release( h );
        }
        if ( base_ != nullptr )
        {
            ::UnmapViewOfFile( base_ );
            base_ = nullptr;
        }
        close_handle( mapping_ );
    }

private:
    [[nodiscard]] ShmHeader* header() const
    {
        return static_cast<ShmHeader*>( base_ );
    }

    std::string name_;
    HANDLE mapping_   = nullptr;
    void* base_       = nullptr;
    std::size_t size_ = 0;
    Descriptor desc_;
    std::atomic<bool> released_ { false };
};

/************************************************************************
 * @brief   Win32 Provider（one-shot 段，按需创建）
 * **********************************************************************
 * @remarks
 ************************************************************************/
class Win32Provider final : public Provider
{
public:
    ~Win32Provider() override { shutdown(); }

    [[nodiscard]] Protocol protocol() const override { return Protocol::Win32; }

    [[nodiscard]] bool supports_fd_passing() const override { return false; }

    [[nodiscard]] bool supports_name_attach() const override { return true; }

    [[nodiscard]] bool is_pooled() const override { return false; }

    bool init( const ProviderConfig& cfg, std::string* err ) override
    {
        cfg_      = cfg;
        grace_ms_ = cfg.retire_grace_ms < 100 ? 100 : cfg.retire_grace_ms;

        if ( cfg.enable_fd_channel )
        {
            // Win32 后端无 fd 通道，显式提示而非静默忽略
            (void)err;
        }

        reaper_stop_.store( false, std::memory_order_release );
        if ( reaper_.joinable() )
        {
            reaper_.join();
        }
        reaper_ = std::thread(
            [ this ]
            {
                while ( !reaper_stop_.load( std::memory_order_acquire ) )
                {
                    std::this_thread::sleep_for(
                        std::chrono::milliseconds( 250 ) );
                    collect();
                }
            } );
        return true;
    }

    bool allocate( std::size_t size, Descriptor& desc, void** out_ptr ) override
    {
        if ( size == 0 || size > cfg_.max_chunk )
        {
            return false;
        }

        const std::size_t total = ShmHeader::kHeaderSize + size;
        const std::string name  = make_name( cfg_.name_prefix );

        const auto hi = static_cast<DWORD>(
            ( static_cast<std::uint64_t>( total ) >> 32 ) & 0xFFFFFFFFu );
        const auto lo = static_cast<DWORD>( static_cast<std::uint64_t>( total )
                                            & 0xFFFFFFFFu );

        HANDLE mapping = ::CreateFileMappingA( INVALID_HANDLE_VALUE,
                                               nullptr,
                                               PAGE_READWRITE,
                                               hi,
                                               lo,
                                               name.c_str() );
        if ( mapping == nullptr )
        {
            return false;
        }
        if ( ::GetLastError() == ERROR_ALREADY_EXISTS )
        {
            close_handle( mapping );
            return false;
        }

        void* base = ::MapViewOfFile( mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0 );
        if ( base == nullptr )
        {
            close_handle( mapping );
            return false;
        }

        auto* header = static_cast<ShmHeader*>( base );
        init_header( header,
                     Protocol::Win32,
                     total,
                     next_generation(),
                     name,
                     static_cast<std::uint64_t>( ::GetCurrentProcessId() ),
                     0 );

        desc = Descriptor {};
        desc.finalize();
        desc.protocol    = static_cast<std::uint32_t>( Protocol::Win32 );
        desc.generation  = header->generation.load( std::memory_order_relaxed );
        desc.offset      = 0;
        desc.length      = size;
        desc.chunk_index = kInvalidChunk;
        desc.owner_pid   = static_cast<std::int32_t>( ::GetCurrentProcessId() );
        desc.set_name( name );

        std::hash<std::string> hasher;
        desc.segment_lo = static_cast<std::uint64_t>( hasher( name ) );
        desc.segment_hi =
            ( static_cast<std::uint64_t>( ::GetCurrentProcessId() ) << 32 )
            ^ desc.generation;

        auto seg =
            std::make_shared<Win32Segment>( name, mapping, base, total, desc );

        {
            std::lock_guard<std::mutex> lk( mutex_ );
            active_[ desc.segment_lo ] = seg;
        }

        *out_ptr = seg->data();
        return true;
    }

    void deallocate( const Descriptor& desc ) override
    {
        std::shared_ptr<Win32Segment> seg;
        {
            std::lock_guard<std::mutex> lk( mutex_ );
            auto it = active_.find( desc.segment_lo );
            if ( it != active_.end() )
            {
                seg = it->second;
                active_.erase( it );
            }
        }
        if ( seg )
        {
            std::lock_guard<std::mutex> lk( retired_mutex_ );
            retired_.push_back(
                { std::move( seg ),
                  std::chrono::steady_clock::now()
                      + std::chrono::milliseconds( grace_ms_ ) } );
        }
        collect();
    }

    [[nodiscard]] std::size_t available() const override
    {
        return cfg_.segment_size;
    }

    void shutdown() override
    {
        reaper_stop_.store( true, std::memory_order_release );
        if ( reaper_.joinable() )
        {
            reaper_.join();
        }
        {
            std::lock_guard<std::mutex> lk( mutex_ );
            active_.clear();
        }
        {
            std::lock_guard<std::mutex> lk( retired_mutex_ );
            retired_.clear();
        }
    }

    [[nodiscard]] const ProviderConfig& config() const override { return cfg_; }

private:
    struct Retired
    {
        std::shared_ptr<Win32Segment> seg;
        std::chrono::steady_clock::time_point due;
    };

    void collect()
    {
        const auto now = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> lk( retired_mutex_ );
        for ( auto it = retired_.begin(); it != retired_.end(); )
        {
            if ( it->due > now )
            {
                ++it;
                continue;
            }
            it = retired_.erase( it );
        }
    }

    ProviderConfig cfg_;
    std::uint32_t grace_ms_ = 1000;

    mutable std::mutex mutex_;
    std::unordered_map<std::uint64_t, std::shared_ptr<Win32Segment>> active_;

    std::mutex retired_mutex_;
    std::vector<Retired> retired_;

    std::atomic<bool> reaper_stop_ { false };
    std::thread reaper_;
};

/************************************************************************
 * @brief   Win32 Attacher（按名字打开映射对象）
 * **********************************************************************
 * @remarks
 ************************************************************************/
class Win32Attacher final : public Attacher
{
public:
    [[nodiscard]] Protocol protocol() const override { return Protocol::Win32; }

    [[nodiscard]] bool can_attach( const Descriptor& desc ) const override
    {
        return desc.protocol_enum() == Protocol::Win32
               && desc.has( desc_flags::kNameValid );
    }

    SegmentPtr attach( const Descriptor& desc,
                       const AttachOptions& opts,
                       std::string* err ) override
    {
        if ( !can_attach( desc ) )
        {
            if ( err )
            {
                *err = "win32: unsupported descriptor";
            }
            return nullptr;
        }
        if ( !opts.allow_name )
        {
            if ( err )
            {
                *err = "win32: name attach disabled by options";
            }
            return nullptr;
        }

        const std::string name = desc.name_string();
        HANDLE mapping =
            ::OpenFileMappingA( FILE_MAP_ALL_ACCESS, FALSE, name.c_str() );
        if ( mapping == nullptr )
        {
            if ( err )
            {
                *err = last_error_text( "win32: OpenFileMapping" );
            }
            return nullptr;
        }

        // 段大小由段头携带，先整体映射再校验
        void* base = ::MapViewOfFile( mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0 );
        if ( base == nullptr )
        {
            if ( err )
            {
                *err = last_error_text( "win32: MapViewOfFile" );
            }
            close_handle( mapping );
            return nullptr;
        }

        auto* header = static_cast<ShmHeader*>( base );
        if ( !validate_header( header, Protocol::Win32, err ) )
        {
            ::UnmapViewOfFile( base );
            close_handle( mapping );
            return nullptr;
        }

        const std::size_t total =
            static_cast<std::size_t>( header->segment_size );
        if ( total < ShmHeader::kHeaderSize
             || total < ShmHeader::kHeaderSize + desc.offset + desc.length )
        {
            if ( err )
            {
                *err = "win32: payload out of range";
            }
            ::UnmapViewOfFile( base );
            close_handle( mapping );
            return nullptr;
        }
        if ( opts.verify_generation
             && header->generation.load( std::memory_order_acquire )
                    != desc.generation )
        {
            if ( err )
            {
                *err = "win32: generation mismatch";
            }
            ::UnmapViewOfFile( base );
            close_handle( mapping );
            return nullptr;
        }
        if ( yyshm::retain( header ) == 0 )
        {
            if ( err )
            {
                *err = "win32: segment already dead";
            }
            ::UnmapViewOfFile( base );
            close_handle( mapping );
            return nullptr;
        }

        return std::make_shared<Win32Segment>(
            name, mapping, base, total, desc );
    }
};

}  // namespace

ProviderPtr make_win32_provider()
{
    return std::make_shared<Win32Provider>();
}

AttacherPtr make_win32_attacher()
{
    return std::make_shared<Win32Attacher>();
}

}  // namespace yyshm

#endif  // YYMW_PLATFORM_WINDOWS
