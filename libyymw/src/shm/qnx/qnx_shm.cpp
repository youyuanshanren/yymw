/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   QnxPosix one-shot 段（与 PosixSegment 同构，协议号不同）
 * @file    qnx_shm.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

// ======================================================================
// QNX 共享内存实现
//
// 提供两套 QNX 自带的共享内存模型：
//
// 1. QnxPosix（Protocol::QnxPosix）
//    QNX 7.1 的 POSIX shm：shm_open/shm_unlink/mmap 语义与 Linux 一致，
//    名字映射到 /dev/shmem/<name>。one-shot 段，与 posix_shm.cpp 相同的
//    段头/引用计数/延迟回收流程，协议号独立，避免与 Linux 端混淆。
//
// 2. QnxTypedMem（Protocol::QnxTypedMem）
//    QNX 专有的 typed memory object：
//      fd = posix_typed_mem_open(path, O_RDWR,
//      POSIX_TYPED_MEM_ALLOCATE_CONTIG); ptr = mmap(nullptr, size,
//      PROT_READ|PROT_WRITE,
//                 MAP_SHARED | MAP_PHYS, fd, 0);
//    典型 path：/dev/mem/ram/contig-4M、BSP 提供的 /dev/mem/dma/...。
//    固定 contig 区域在 offset 0 处物理地址确定，因此发布端与订阅端对
//    同一 path 各自 open + mmap(offset=0) 即共享同一块物理连续内存。
//    用途：一颗 SOC 上安卓/Linux/QNX 跨 OS 传输大块数据、DMA buffer。
//
//    - 不支持 fd 传递（MAP_PHYS 映射不依赖 fd 语义）、不 shm_unlink
//      （typed object 由 BSP/资源管理器管理，进程退出后依然存在）；
//    - 段头 + 段内分配器复用 yyshm 公共实现；
//    - 区域大小必须与 typed path 实际大小一致（由 ProviderConfig.segment_size
//      指定，attach 端从段头读回校验）；
//    - 如需 non-cacheable（DMA 一致性），把 cache_ops 交给 ProviderConfig。
//
// 仅做编译性检查（QNX aarch64 交叉编译）；typed-mem 的实际行为依赖
// BSP 的 /dev/mem 布局与权限，运行时验证见 docs/03-custom-and-build.md。
// ======================================================================

#include "../common/platform_factories.h"

#if defined( __QNX__ )

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#include "yyshm/allocator.h"
#include "yyshm/fd_channel.h"
#include "yyshm/refcount.h"

namespace yyshm {
namespace {

std::string make_name( const std::string& prefix )
{
    static std::atomic<std::uint64_t> counter { 0 };
    std::ostringstream os;
    os << "/" << prefix << "_" << ::getpid() << "_"
       << counter.fetch_add( 1, std::memory_order_relaxed );
    return os.str();
}

std::uint64_t next_generation()
{
    static std::atomic<std::uint64_t> gen { 1 };
    return gen.fetch_add( 1, std::memory_order_relaxed );
}

/************************************************************************
 * @brief   QnxPosix one-shot 段（与 PosixSegment 同构，协议号不同）
 * **********************************************************************
 * @remarks
 ************************************************************************/
template <Protocol kProto>
class QnxPosixSegment final : public Segment
{
public:
    QnxPosixSegment( std::string name,
                     int fd,
                     void* base,
                     std::size_t size,
                     Descriptor desc )
        : name_( std::move( name ) )
        , fd_( fd )
        , base_( base )
        , size_( size )
        , desc_( desc )
    {
    }

    ~QnxPosixSegment() override { release(); }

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

    [[nodiscard]] Protocol protocol() const override { return kProto; }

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
        auto* h                  = header();
        const std::uint64_t left = h != nullptr ? yyshm::release( h ) : 0;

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
        // 最后一个持有者移除 /dev/shmem 下的名字
        if ( left == 0 && !name_.empty() )
        {
            ::shm_unlink( name_.c_str() );
        }
    }

private:
    [[nodiscard]] ShmHeader* header() const
    {
        return static_cast<ShmHeader*>( base_ );
    }

    std::string name_;
    int fd_           = -1;
    void* base_       = nullptr;
    std::size_t size_ = 0;
    Descriptor desc_;
    std::atomic<bool> released_ { false };
};

/************************************************************************
 * @brief   QnxPosix one-shot Provider
 * **********************************************************************
 * @remarks
 * 每次 allocate 创建一个 /dev/shmem 下的独立段，发布端主动关闭后由
 * 延迟回收线程销毁，与 posix_shm.cpp 的 PosixProvider 行为一致。
 ************************************************************************/
template <Protocol kProto>
class QnxPosixProvider final : public Provider
{
public:
    [[nodiscard]] Protocol protocol() const override { return kProto; }

    [[nodiscard]] bool supports_fd_passing() const override
    {
        return fd_channel_ != nullptr;
    }

    [[nodiscard]] bool supports_name_attach() const override { return true; }

    [[nodiscard]] bool is_pooled() const override { return false; }

    bool init( const ProviderConfig& cfg, std::string* err ) override
    {
        cfg_      = cfg;
        grace_ms_ = cfg.retire_grace_ms < 100 ? 100 : cfg.retire_grace_ms;
        if ( cfg.enable_fd_channel )
        {
            FdChannelOptions opts;
            opts.address = cfg.fd_channel_address;
            // 同一主机可能同时运行 pub/sub，地址必须按进程与协议区分
            opts.uuid = cfg.name_prefix + "-" + protocol_name( kProto ) + "-"
                        + std::to_string( static_cast<long>( ::getpid() ) );
            std::string actual;
            fd_channel_ = FdChannel::create_server( opts, &actual, err );
            if ( !fd_channel_ )
            {
                return false;
            }
            fd_address_ = actual;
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

    ~QnxPosixProvider() override { shutdown(); }

    bool allocate( std::size_t size, Descriptor& desc, void** out_ptr ) override
    {
        if ( size == 0 || size > cfg_.max_chunk )
        {
            return false;
        }

        const std::size_t total = ShmHeader::kHeaderSize + size;
        const std::string name  = make_name( cfg_.name_prefix );

        // QNX：名字映射到 /dev/shmem/<name>，权限模型与 Linux 一致
        const int fd =
            ::shm_open( name.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600 );
        if ( fd < 0 )
        {
            return false;
        }
        if ( ::ftruncate( fd, static_cast<off_t>( total ) ) != 0 )
        {
            ::close( fd );
            ::shm_unlink( name.c_str() );
            return false;
        }

        void* base =
            ::mmap( nullptr, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0 );
        if ( base == MAP_FAILED )
        {
            ::close( fd );
            ::shm_unlink( name.c_str() );
            return false;
        }

        auto* header = static_cast<ShmHeader*>( base );
        init_header( header,
                     kProto,
                     total,
                     next_generation(),
                     name,
                     static_cast<std::uint64_t>( ::getpid() ),
                     static_cast<std::uint64_t>( ::getuid() ) );

        desc = Descriptor {};
        desc.finalize();
        desc.protocol    = static_cast<std::uint32_t>( kProto );
        desc.generation  = header->generation.load( std::memory_order_relaxed );
        desc.offset      = 0;
        desc.length      = size;
        desc.chunk_index = kInvalidChunk;
        desc.owner_pid   = static_cast<std::int32_t>( ::getpid() );
        desc.set_name( name );

        std::hash<std::string> hasher;
        desc.segment_lo = static_cast<std::uint64_t>( hasher( name ) );
        desc.segment_hi = ( static_cast<std::uint64_t>( ::getpid() ) << 32 )
                          ^ desc.generation;

        auto seg = std::make_shared<QnxPosixSegment<kProto>>(
            name, fd, base, total, desc );

        if ( fd_channel_ )
        {
            fd_channel_->register_segment(
                desc.segment_lo, desc.segment_hi, desc.generation, fd );
        }

        {
            std::lock_guard<std::mutex> lk( mutex_ );
            active_[ desc.segment_lo ] = seg;
        }

        *out_ptr = seg->data();
        return true;
    }

    void deallocate( const Descriptor& desc ) override
    {
        std::shared_ptr<QnxPosixSegment<kProto>> seg;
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
        std::shared_ptr<QnxPosixSegment<kProto>> seg;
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

    mutable std::mutex mutex_;
    std::unordered_map<std::uint64_t, std::shared_ptr<QnxPosixSegment<kProto>>>
        active_;

    std::mutex retired_mutex_;
    std::vector<Retired> retired_;

    std::atomic<bool> reaper_stop_ { false };
    std::thread reaper_;
};

/************************************************************************
 * @brief   QnxPosix Attacher — 按名字打开 /dev/shmem 段
 * **********************************************************************
 * @remarks
 ************************************************************************/
template <Protocol kProto>
class QnxPosixAttacher final : public Attacher
{
public:
    [[nodiscard]] Protocol protocol() const override { return kProto; }

    [[nodiscard]] bool can_attach( const Descriptor& desc ) const override
    {
        return desc.protocol_enum() == kProto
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
                *err = "qnx-posix: unsupported descriptor";
            }
            return nullptr;
        }

        const std::string name = desc.name_string();

        const int fd = ::shm_open( name.c_str(), O_RDWR, 0600 );
        if ( fd < 0 )
        {
            if ( err )
            {
                *err = std::string( "qnx-posix: shm_open failed: " )
                       + std::strerror( errno );
            }
            return nullptr;
        }

        struct stat st {};
        if ( ::fstat( fd, &st ) != 0 )
        {
            ::close( fd );
            if ( err )
            {
                *err = "qnx-posix: fstat failed";
            }
            return nullptr;
        }

        const std::size_t total = static_cast<std::size_t>( st.st_size );
        void* base =
            ::mmap( nullptr, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0 );
        if ( base == MAP_FAILED )
        {
            ::close( fd );
            if ( err )
            {
                *err = "qnx-posix: mmap failed";
            }
            return nullptr;
        }

        auto* header = static_cast<ShmHeader*>( base );
        if ( !validate_header( header, kProto, err ) )
        {
            ::munmap( base, total );
            ::close( fd );
            return nullptr;
        }
        if ( opts.verify_generation
             && header->generation.load( std::memory_order_acquire )
                    != desc.generation )
        {
            ::munmap( base, total );
            ::close( fd );
            if ( err )
            {
                *err = "qnx-posix: generation mismatch";
            }
            return nullptr;
        }
        if ( desc.offset + desc.length > data_area_size( *header ) )
        {
            ::munmap( base, total );
            ::close( fd );
            if ( err )
            {
                *err = "qnx-posix: payload out of range";
            }
            return nullptr;
        }
        if ( yyshm::retain( header ) == 0 )
        {
            ::munmap( base, total );
            ::close( fd );
            if ( err )
            {
                *err = "qnx-posix: segment already dead";
            }
            return nullptr;
        }

        return std::make_shared<QnxPosixSegment<kProto>>(
            name, fd, base, total, desc );
    }
};

/************************************************************************
 * @brief   Typed memory 区域共享状态
 * **********************************************************************
 * @remarks
 * 一个 typed path 对应一个区域；发布端持有一份映射，attach 端每个
 * Segment 各自 open + mmap（offset=0 指向同一物理内存）。
 ************************************************************************/
struct TypedRegion
{
    int fd            = -1;
    void* base        = nullptr;
    std::size_t size  = 0;
    ShmHeader* header = nullptr;
};

/************************************************************************
 * @brief   QNX typed memory 段
 * **********************************************************************
 * @remarks
 * 每个段持有独立的区域映射（RegionState），release 时先归还段头
 * 引用计数，再解除映射并关闭 fd。typed object 本身不删除。
 ************************************************************************/
class QnxTypedMemSegment final : public Segment
{
public:
    QnxTypedMemSegment( Descriptor desc, std::shared_ptr<TypedRegion> region )
        : desc_( desc )
        , region_( std::move( region ) )
    {
    }

    ~QnxTypedMemSegment() override { release(); }

    [[nodiscard]] const Descriptor& descriptor() const override
    {
        return desc_;
    }

    [[nodiscard]] void* base() override { return region_->base; }

    [[nodiscard]] const void* base() const override { return region_->base; }

    [[nodiscard]] void* data() override
    {
        return static_cast<std::uint8_t*>( region_->base )
               + ShmHeader::kHeaderSize + desc_.offset;
    }

    [[nodiscard]] const void* data() const override
    {
        return static_cast<const std::uint8_t*>( region_->base )
               + ShmHeader::kHeaderSize + desc_.offset;
    }

    [[nodiscard]] std::size_t size() const override
    {
        return static_cast<std::size_t>( desc_.length );
    }

    [[nodiscard]] std::size_t segment_size() const override
    {
        return region_->size;
    }

    [[nodiscard]] bool writable() const override { return true; }

    [[nodiscard]] Protocol protocol() const override
    {
        return Protocol::QnxTypedMem;
    }

    [[nodiscard]] std::uint64_t generation() const override
    {
        return desc_.generation;
    }

    void retain() override
    {
        if ( region_->header != nullptr )
        {
            yyshm::retain( region_->header );
        }
    }

    [[nodiscard]] std::uint64_t refcount() const override
    {
        if ( region_->header != nullptr )
        {
            return region_->header->refcount.load( std::memory_order_acquire );
        }
        return 0;
    }

    void release() override
    {
        if ( released_.exchange( true ) )
        {
            return;
        }
        if ( region_->header != nullptr )
        {
            yyshm::release( region_->header );
        }
        if ( region_->base != nullptr )
        {
            ::munmap( region_->base, region_->size );
            region_->base = nullptr;
        }
        if ( region_->fd >= 0 )
        {
            ::close( region_->fd );
            region_->fd = -1;
        }
        // typed object 是 BSP 管理的持久资源，不 unlink
    }

private:
    Descriptor desc_;
    std::shared_ptr<TypedRegion> region_;
    std::atomic<bool> released_ { false };
};

/************************************************************************
 * @brief   QNX typed memory Provider
 * **********************************************************************
 * @remarks
 * init 时打开 ProviderConfig.device 指定的 typed path 并映射整个区域
 * （segment_size 必须与区域实际大小一致），段内 chunk 由公共分配器
 * 管理；deallocate 走延迟回收，给对端 attach 留窗口。
 ************************************************************************/
class QnxTypedMemProvider final : public Provider
{
public:
    [[nodiscard]] Protocol protocol() const override
    {
        return Protocol::QnxTypedMem;
    }

    // MAP_PHYS 映射不依赖 fd 语义：对端用同一 typed path + offset 0
    // 即可映射同一块物理内存，无需 fd 传递。
    [[nodiscard]] bool supports_fd_passing() const override { return false; }

    [[nodiscard]] bool supports_name_attach() const override { return true; }

    [[nodiscard]] bool is_pooled() const override { return true; }

    bool init( const ProviderConfig& cfg, std::string* err ) override
    {
        cfg_ = cfg;

        // typed path 必须显式指定（如 /dev/mem/ram/contig-64M）
        if ( cfg_.device.empty() )
        {
            if ( err )
            {
                *err = "qnx-typed: ProviderConfig.device is empty";
            }
            return false;
        }
        if ( cfg_.segment_size == 0 )
        {
            if ( err )
            {
                *err = "qnx-typed: segment_size is zero";
            }
            return false;
        }

        region_     = std::make_shared<TypedRegion>();
        region_->fd = ::posix_typed_mem_open(
            cfg_.device.c_str(), O_RDWR, POSIX_TYPED_MEM_ALLOCATE_CONTIG );
        if ( region_->fd < 0 )
        {
            if ( err )
            {
                *err = std::string( "qnx-typed: posix_typed_mem_open(" )
                       + cfg_.device + ") failed: " + std::strerror( errno );
            }
            region_.reset();
            return false;
        }

        // MAP_PHYS + offset 0：固定 contig 区域物理地址确定
        region_->base = ::mmap( nullptr,
                                cfg_.segment_size,
                                PROT_READ | PROT_WRITE,
                                MAP_SHARED | MAP_PHYS,
                                region_->fd,
                                0 );
        if ( region_->base == MAP_FAILED )
        {
            if ( err )
            {
                *err = std::string( "qnx-typed: mmap MAP_PHYS failed: " )
                       + std::strerror( errno );
            }
            ::close( region_->fd );
            region_.reset();
            return false;
        }
        region_->size = cfg_.segment_size;

        auto* header = static_cast<ShmHeader*>( region_->base );
        init_header( header,
                     Protocol::QnxTypedMem,
                     cfg_.segment_size,
                     next_generation(),
                     cfg_.device,
                     static_cast<std::uint64_t>( ::getpid() ),
                     static_cast<std::uint64_t>( ::getuid() ) );
        region_->header = header;

        allocator_ = make_allocator( cfg_.allocator );
        if ( !allocator_->init( header,
                                static_cast<std::uint8_t*>( region_->base )
                                    + ShmHeader::kHeaderSize,
                                cfg_.segment_size - ShmHeader::kHeaderSize ) )
        {
            if ( err )
            {
                *err = "qnx-typed: allocator init failed";
            }
            shutdown();
            return false;
        }

        grace_ms_ = cfg_.retire_grace_ms < 100 ? 100 : cfg_.retire_grace_ms;
        reaper_stop_.store( false, std::memory_order_release );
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

    ~QnxTypedMemProvider() override { shutdown(); }

    bool allocate( std::size_t size, Descriptor& desc, void** out_ptr ) override
    {
        if ( size == 0 || size > cfg_.max_chunk )
        {
            return false;
        }
        const AllocResult r = allocator_->allocate( size, cfg_.alignment );
        if ( !r.ok )
        {
            return false;
        }

        desc = Descriptor {};
        desc.finalize();
        desc.protocol = static_cast<std::uint32_t>( Protocol::QnxTypedMem );
        desc.generation =
            region_->header->generation.load( std::memory_order_relaxed );
        desc.offset      = r.offset;
        desc.length      = r.capacity;
        desc.chunk_index = r.chunk_index;
        desc.owner_pid   = static_cast<std::int32_t>( ::getpid() );
        desc.set_name( cfg_.device );  // attach 端按 typed path 打开

        std::hash<std::string> hasher;
        desc.segment_lo = static_cast<std::uint64_t>( hasher( cfg_.device ) );
        desc.segment_hi = ( static_cast<std::uint64_t>( ::getpid() ) << 32 )
                          ^ desc.generation;

        *out_ptr = static_cast<std::uint8_t*>( region_->base )
                   + ShmHeader::kHeaderSize + r.offset;
        return true;
    }

    void deallocate( const Descriptor& desc ) override
    {
        std::lock_guard<std::mutex> lk( retired_mutex_ );
        retired_.push_back( { desc.offset,
                              desc.chunk_index,
                              std::chrono::steady_clock::now()
                                  + std::chrono::milliseconds( grace_ms_ ) } );
    }

    [[nodiscard]] std::size_t available() const override
    {
        return allocator_ ? allocator_->available() : 0;
    }

    void shutdown() override
    {
        reaper_stop_.store( true, std::memory_order_release );
        if ( reaper_.joinable() )
        {
            reaper_.join();
        }
        {
            std::lock_guard<std::mutex> lk( retired_mutex_ );
            retired_.clear();
        }
        allocator_.reset();
        if ( region_ )
        {
            if ( region_->base != nullptr )
            {
                ::munmap( region_->base, region_->size );
                region_->base = nullptr;
            }
            if ( region_->fd >= 0 )
            {
                ::close( region_->fd );
                region_->fd = -1;
            }
            region_.reset();
        }
    }

    [[nodiscard]] const ProviderConfig& config() const override { return cfg_; }

private:
    struct RetiredChunk
    {
        std::uint64_t offset;
        std::uint32_t chunk_index;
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
            allocator_->deallocate( it->offset, it->chunk_index );
            it = retired_.erase( it );
        }
    }

    ProviderConfig cfg_;
    std::shared_ptr<TypedRegion> region_;
    std::unique_ptr<Allocator> allocator_;
    std::uint32_t grace_ms_ = 1000;

    std::mutex retired_mutex_;
    std::vector<RetiredChunk> retired_;

    std::atomic<bool> reaper_stop_ { false };
    std::thread reaper_;
};

/************************************************************************
 * @brief   QNX typed memory Attacher
 * **********************************************************************
 * @remarks
 * 按描述符里的 typed path 打开并 mmap(offset=0)，映射到与发布端相同
 * 的物理内存；先映射一个页读段头，再按段头记录的完整大小重新映射。
 ************************************************************************/
class QnxTypedMemAttacher final : public Attacher
{
public:
    [[nodiscard]] Protocol protocol() const override
    {
        return Protocol::QnxTypedMem;
    }

    [[nodiscard]] bool can_attach( const Descriptor& desc ) const override
    {
        return desc.protocol_enum() == Protocol::QnxTypedMem
               && desc.has( desc_flags::kNameValid );
    }

    SegmentPtr attach( const Descriptor& desc,
                       const AttachOptions& opts,
                       std::string* err ) override
    {
        (void)opts;  // typed mem 不走 fd 通道
        if ( !can_attach( desc ) )
        {
            if ( err )
            {
                *err = "qnx-typed: unsupported descriptor";
            }
            return nullptr;
        }

        const std::string path = desc.name_string();
        auto region            = std::make_shared<TypedRegion>();

        region->fd = ::posix_typed_mem_open(
            path.c_str(), O_RDWR, POSIX_TYPED_MEM_ALLOCATE_CONTIG );
        if ( region->fd < 0 )
        {
            if ( err )
            {
                *err = std::string( "qnx-typed: open(" ) + path
                       + ") failed: " + std::strerror( errno );
            }
            return nullptr;
        }

        // 第一遍只映射段头，读取真实区域大小
        region->base = ::mmap( nullptr,
                               ShmHeader::kHeaderSize,
                               PROT_READ | PROT_WRITE,
                               MAP_SHARED | MAP_PHYS,
                               region->fd,
                               0 );
        if ( region->base == MAP_FAILED )
        {
            ::close( region->fd );
            if ( err )
            {
                *err = "qnx-typed: header mmap failed";
            }
            return nullptr;
        }

        auto* header = static_cast<ShmHeader*>( region->base );
        if ( !validate_header( header, Protocol::QnxTypedMem, err ) )
        {
            ::munmap( region->base, ShmHeader::kHeaderSize );
            ::close( region->fd );
            return nullptr;
        }

        const std::size_t total =
            static_cast<std::size_t>( header->segment_size );
        ::munmap( region->base, ShmHeader::kHeaderSize );
        region->base = nullptr;

        // 第二遍按完整大小映射（offset 0 → 同一物理内存）
        region->base = ::mmap( nullptr,
                               total,
                               PROT_READ | PROT_WRITE,
                               MAP_SHARED | MAP_PHYS,
                               region->fd,
                               0 );
        if ( region->base == MAP_FAILED )
        {
            ::close( region->fd );
            if ( err )
            {
                *err = "qnx-typed: full mmap failed";
            }
            return nullptr;
        }
        region->size   = total;
        region->header = static_cast<ShmHeader*>( region->base );

        if ( opts.verify_generation
             && region->header->generation.load( std::memory_order_acquire )
                    != desc.generation )
        {
            ::munmap( region->base, total );
            ::close( region->fd );
            if ( err )
            {
                *err = "qnx-typed: generation mismatch";
            }
            return nullptr;
        }
        if ( desc.offset + desc.length > data_area_size( *region->header ) )
        {
            ::munmap( region->base, total );
            ::close( region->fd );
            if ( err )
            {
                *err = "qnx-typed: payload out of range";
            }
            return nullptr;
        }
        if ( yyshm::retain( region->header ) == 0 )
        {
            ::munmap( region->base, total );
            ::close( region->fd );
            if ( err )
            {
                *err = "qnx-typed: segment already dead";
            }
            return nullptr;
        }

        return std::make_shared<QnxTypedMemSegment>( desc,
                                                     std::move( region ) );
    }
};

}  // namespace

ProviderPtr make_qnx_posix_provider()
{
    return std::make_shared<QnxPosixProvider<Protocol::QnxPosix>>();
}

AttacherPtr make_qnx_posix_attacher()
{
    return std::make_shared<QnxPosixAttacher<Protocol::QnxPosix>>();
}

ProviderPtr make_qnx_typed_provider()
{
    return std::make_shared<QnxTypedMemProvider>();
}

AttacherPtr make_qnx_typed_attacher()
{
    return std::make_shared<QnxTypedMemAttacher>();
}

}  // namespace yyshm

#endif  // __QNX__
