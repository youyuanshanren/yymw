/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   Android ashmem 段
 * @file    ashmem_shm.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "../common/platform_factories.h"

#if defined( __ANDROID__ )

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#include "yyshm/fd_channel.h"
#include "yyshm/refcount.h"

namespace yyshm {
namespace {

std::uint64_t next_generation()
{
    static std::atomic<std::uint64_t> gen { 1 };
    return gen.fetch_add( 1, std::memory_order_relaxed );
}

// 进程内 provider 实例序号：fd 通道地址唯一化。同一进程可有多个 Provider
// 实例（如两个 Middleware 各持一个 ShmPlane），uuid 不含序号会在抽象 socket
// bind 时 EADDRINUSE。
std::atomic<int> g_provider_seq { 0 };

/************************************************************************
 * @brief   Android ashmem 段
 * **********************************************************************
 * @remarks
 * ashmem 没有全局可寻址的名字，必须通过 fd 共享；段随最后一个 fd
 * 关闭由内核回收，因此 release() 只 munmap + close。
 ************************************************************************/
class AshmemSegment final : public Segment
{
public:
    AshmemSegment( int fd, void* base, std::size_t size, Descriptor desc )
        : fd_( fd )
        , base_( base )
        , size_( size )
        , desc_( desc )
    {
    }

    ~AshmemSegment() override { release(); }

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

    [[nodiscard]] Protocol protocol() const override
    {
        return Protocol::Ashmem;
    }

    [[nodiscard]] std::uint64_t generation() const override
    {
        return desc_.generation;
    }

    void retain() override
    {
        if ( auto* h = static_cast<ShmHeader*>( base_ ); h != nullptr )
        {
            yyshm::retain( h );
        }
    }

    [[nodiscard]] std::uint64_t refcount() const override
    {
        if ( auto* h = static_cast<ShmHeader*>( base_ ); h != nullptr )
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
        if ( auto* h = static_cast<ShmHeader*>( base_ ); h != nullptr )
        {
            // 与 POSIX 段一致：只有最后一个持有者才标记死亡
            if ( yyshm::release( h ) == 0 )
            {
                mark_dead( h );
            }
        }
        if ( base_ != nullptr )
        {
            ::munmap( base_, size_ );
            base_ = nullptr;
        }
        if ( fd_ >= 0 )
        {
            ::close( fd_ );
            fd_ = -1;
        }
    }

private:
    int fd_           = -1;
    void* base_       = nullptr;
    std::size_t size_ = 0;
    Descriptor desc_;
    std::atomic<bool> released_ { false };
};

class AshmemProvider final : public Provider
{
public:
    [[nodiscard]] Protocol protocol() const override
    {
        return Protocol::Ashmem;
    }

    [[nodiscard]] bool supports_fd_passing() const override { return true; }

    [[nodiscard]] bool supports_name_attach() const override { return false; }

    [[nodiscard]] bool is_pooled() const override { return false; }

    bool init( const ProviderConfig& cfg, std::string* err ) override
    {
        cfg_      = cfg;
        grace_ms_ = cfg.retire_grace_ms < 100 ? 100 : cfg.retire_grace_ms;
        FdChannelOptions opts;
        opts.address = cfg.fd_channel_address;
        opts.uuid    = cfg.name_prefix + "-ashmem-"
                       + std::to_string( static_cast<long>( ::getpid() ) ) + "-"
                       + std::to_string( g_provider_seq.fetch_add(
                           1, std::memory_order_relaxed ) );
        // 默认只允许同 uid 的进程来取 fd；跨 uid 协作（root 发布 + apk 订阅）
        // 必须由 provider 显式放开，否则对端 attach 会拿到 Denied
        opts.verify_peer = !cfg.allow_any_peer_uid;
        std::string actual;
        fd_channel_ = FdChannel::create_server( opts, &actual, err );
        if ( !fd_channel_ )
        {
            return false;
        }
        fd_address_ = actual;

        // 后台回收线程：即使没有新消息，也要在 grace 到期后释放段与 fd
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

    ~AshmemProvider() override { shutdown(); }

    bool allocate( std::size_t size, Descriptor& desc, void** out_ptr ) override
    {
        if ( size == 0 || size > cfg_.max_chunk )
        {
            return false;
        }

        const std::size_t total = ShmHeader::kHeaderSize + size;
        const std::string name =
            cfg_.name_prefix + "_" + std::to_string( ::getpid() );

        // memfd：普通文件，ftruncate 预分配后接收端 fstat 直接读 st_size，
        // 不依赖系统 libandroid.so 的 ASharedMemory（其内部为 ashmem 字符设备，
        // 跨分区/跨库创建的段 getSize 不兼容）。
        // NDK 中 memfd_create 声明需 API 30+，低 API 目标走 syscall 直调。
        const int fd = static_cast<int>(
            ::syscall( SYS_memfd_create, name.c_str(), MFD_CLOEXEC ) );
        if ( fd < 0 )
        {
            return false;
        }
        if ( ::ftruncate( fd, static_cast<off_t>( total ) ) != 0 )
        {
            ::close( fd );
            return false;
        }

        void* base =
            ::mmap( nullptr, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0 );
        if ( base == MAP_FAILED )
        {
            ::close( fd );
            return false;
        }

        auto* header = static_cast<ShmHeader*>( base );
        init_header( header,
                     Protocol::Ashmem,
                     total,
                     next_generation(),
                     name,
                     static_cast<std::uint64_t>( ::getpid() ),
                     0 );

        desc = Descriptor {};
        desc.finalize();
        desc.protocol    = static_cast<std::uint32_t>( Protocol::Ashmem );
        desc.flags       = desc_flags::kFdRequired;
        desc.generation  = header->generation.load( std::memory_order_relaxed );
        desc.offset      = 0;
        desc.length      = size;
        desc.chunk_index = kInvalidChunk;
        desc.owner_pid   = static_cast<std::int32_t>( ::getpid() );
        // ashmem 没有跨进程名字，把 fd 通道地址放在 name 里带给订阅端
        desc.set_name( fd_address_ );
        desc.segment_lo = static_cast<std::uint64_t>( fd );
        desc.segment_hi = static_cast<std::uint64_t>( ::getpid() ) << 32;

        auto seg = std::make_shared<AshmemSegment>( fd, base, total, desc );
        fd_channel_->register_segment(
            desc.segment_lo, desc.segment_hi, desc.generation, fd );

        {
            std::lock_guard<std::mutex> lk( mutex_ );
            active_[ desc.segment_lo ] = seg;
        }

        *out_ptr = seg->data();
        return true;
    }

    void deallocate( const Descriptor& desc ) override
    {
        std::shared_ptr<AshmemSegment> seg;
        {
            std::lock_guard<std::mutex> lk( mutex_ );
            auto it = active_.find( desc.segment_lo );
            if ( it != active_.end() )
            {
                seg = it->second;
                active_.erase( it );
            }
        }
        // 延迟释放，给对端留出 fd 请求窗口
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
        if ( fd_channel_ )
        {
            fd_channel_->stop();
            fd_channel_.reset();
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
        std::shared_ptr<AshmemSegment> seg;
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
            if ( fd_channel_ && it->seg )
            {
                const auto& d = it->seg->descriptor();
                fd_channel_->unregister_segment(
                    d.segment_lo, d.segment_hi, d.generation );
            }
            it = retired_.erase( it );
        }
    }

    ProviderConfig cfg_;
    FdChannel::Ptr fd_channel_;
    std::string fd_address_;
    std::uint32_t grace_ms_ = 1000;

    std::mutex mutex_;
    std::unordered_map<std::uint64_t, std::shared_ptr<AshmemSegment>> active_;
    std::vector<Retired> retired_;
    std::mutex retired_mutex_;

    std::atomic<bool> reaper_stop_ { false };
    std::thread reaper_;
};

class AshmemAttacher final : public Attacher
{
public:
    [[nodiscard]] Protocol protocol() const override
    {
        return Protocol::Ashmem;
    }

    [[nodiscard]] bool can_attach( const Descriptor& desc ) const override
    {
        return desc.protocol_enum() == Protocol::Ashmem
               && desc.has( desc_flags::kFdRequired );
    }

    SegmentPtr attach( const Descriptor& desc,
                       const AttachOptions& opts,
                       std::string* err ) override
    {
        if ( !can_attach( desc ) )
        {
            if ( err )
            {
                *err = "ashmem: unsupported descriptor";
            }
            return nullptr;
        }
        // 描述符的 name 携带发布端的 fd 通道地址（抽象 socket 可能以 '\0'
        // 开头）
        std::string address = desc.name_string();
        if ( address.empty() )
        {
            address = opts.fd_channel_address;
        }
        if ( !opts.allow_fd || address.empty() )
        {
            if ( err )
            {
                *err = "ashmem: fd channel required";
            }
            return nullptr;
        }

        const int fd =
            FdChannel::request_fd( address, desc, opts.fd_timeout_ms, err );
        if ( fd < 0 )
        {
            return nullptr;
        }

        // memfd 为普通文件，ftruncate 预分配后 st_size 即段大小，
        // fstat 直接可读，不依赖系统 libandroid.so 的 ASharedMemory_getSize。
        struct stat st {};
        std::size_t total = 0;
        if ( ::fstat( fd, &st ) == 0 && st.st_size > 0 )
        {
            total = static_cast<std::size_t>( st.st_size );
        }
        if ( total == 0 )
        {
            ::close( fd );
            if ( err )
            {
                *err = "ashmem: bad segment size";
            }
            return nullptr;
        }

        void* base =
            ::mmap( nullptr, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0 );
        if ( base == MAP_FAILED )
        {
            ::close( fd );
            if ( err )
            {
                *err = "ashmem: mmap failed";
            }
            return nullptr;
        }

        auto* header = static_cast<ShmHeader*>( base );
        if ( !validate_header( header, Protocol::Ashmem, err )
             || desc.offset + desc.length > data_area_size( *header )
             || yyshm::retain( header ) == 0 )
        {
            ::munmap( base, total );
            ::close( fd );
            return nullptr;
        }

        return std::make_shared<AshmemSegment>( fd, base, total, desc );
    }
};

}  // namespace

ProviderPtr make_ashmem_provider()
{
    return std::make_shared<AshmemProvider>();
}

AttacherPtr make_ashmem_attacher()
{
    return std::make_shared<AshmemAttacher>();
}

}  // namespace yyshm

#endif  // __ANDROID__
