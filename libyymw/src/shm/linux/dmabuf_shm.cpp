/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   dma-heap / dmabuf 段
 * @file    dmabuf_shm.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "../common/platform_factories.h"

// dma-heap 是 Linux 内核标准机制，Android（Linux 内核）同样可用；
// QNX / Windows 无 dma-heap，本实现不参与构建。
#if !defined( _WIN32 ) && !defined( __QNX__ )

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <string>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#include "yyshm/fd_channel.h"
#include "yyshm/refcount.h"

namespace yyshm {
namespace {

// dma-heap uapi：手写常量，避开 glibc/bionic 头文件差异
// （对应内核 include/uapi/linux/dma-heap.h）
struct dma_heap_allocation_data
{
    std::uint64_t len;
    std::uint32_t fd;
    std::uint32_t fd_flags;
    std::uint64_t heap_flags;
};

#define DMA_HEAP_IOCTL_ALLOC _IOWR( 'H', 0x0, dma_heap_allocation_data )

/// dma-heap 默认堆节点；部分设备需改用厂商堆（如 qcom,display）
static constexpr const char* kDefaultDmaHeapPath = "/dev/dma_heap/system";

std::uint64_t next_generation()
{
    static std::atomic<std::uint64_t> gen { 1 };
    return gen.fetch_add( 1, std::memory_order_relaxed );
}

/************************************************************************
 * @brief   dma-heap / dmabuf 段
 * **********************************************************************
 * @remarks
 * 与 ashmem 段同构：fd 是唯一的跨进程标识，随最后一个持有者关闭由
 * 内核回收，release() 只做 munmap + close。
 * 段持有原生 dmabuf fd，调用方可取 native_fd() 直接交
 * Vulkan/EGL/V4L2/DSP 做零拷贝。
 ************************************************************************/
class DmabufSegment final : public Segment
{
public:
    DmabufSegment( int fd, void* base, std::size_t size, Descriptor desc )
        : fd_( fd )
        , base_( base )
        , size_( size )
        , desc_( desc )
    {
    }

    ~DmabufSegment() override { release(); }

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
        return Protocol::Dmabuf;
    }

    [[nodiscard]] std::uint64_t generation() const override
    {
        return desc_.generation;
    }

    [[nodiscard]] int native_fd() const override { return fd_; }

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

/************************************************************************
 * @brief   dma-heap / dmabuf 分配端
 * **********************************************************************
 * @remarks
 * 两种形态：
 *  1) allocate()：从 dma-heap 堆节点分配 dmabuf（Linux 通用）；
 *  2) allocate_from_fd()：接管外部创建的 dmabuf / gralloc
 *     （AHardwareBuffer）native fd —— Android gralloc 句柄透传，
 *     需要 ProviderConfig.accept_external_fd 开启。
 * fd 经 FdChannel 透传给对端，对端 fstat 取大小后 mmap。
 ************************************************************************/
class DmabufProvider final : public Provider
{
public:
    [[nodiscard]] Protocol protocol() const override
    {
        return Protocol::Dmabuf;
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
        opts.uuid    = cfg.name_prefix + "-dmabuf-"
                       + std::to_string( static_cast<long>( ::getpid() ) );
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

    ~DmabufProvider() override { shutdown(); }

    bool allocate( std::size_t size, Descriptor& desc, void** out_ptr ) override
    {
        if ( size == 0 || size > cfg_.max_chunk )
        {
            return false;
        }

        const std::size_t total = ShmHeader::kHeaderSize + size;

        // 打开 dma-heap 堆节点并分配 dmabuf
        const std::string heap_path = cfg_.dma_heap_path.empty()
                                          ? kDefaultDmaHeapPath
                                          : cfg_.dma_heap_path;
        const int heap_fd = ::open( heap_path.c_str(), O_RDWR | O_CLOEXEC );
        if ( heap_fd < 0 )
        {
            return false;
        }

        dma_heap_allocation_data alloc {};
        alloc.len        = total;
        alloc.fd         = 0;
        alloc.fd_flags   = O_RDWR;
        alloc.heap_flags = 0;
        if ( ::ioctl( heap_fd, DMA_HEAP_IOCTL_ALLOC, &alloc ) != 0 )
        {
            ::close( heap_fd );
            return false;
        }
        ::close( heap_fd );

        const int fd = static_cast<int>( alloc.fd );
        if ( fd < 0 )
        {
            return false;
        }

        // fstat 校验：dma-heap 的 st_size 即分配长度，对端靠它 mmap
        struct stat st {};
        if ( ::fstat( fd, &st ) != 0 || st.st_size < 0
             || static_cast<std::size_t>( st.st_size ) < total )
        {
            ::close( fd );
            return false;
        }
        const std::size_t mapped = static_cast<std::size_t>( st.st_size );

        void* base = ::mmap(
            nullptr, mapped, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0 );
        if ( base == MAP_FAILED )
        {
            ::close( fd );
            return false;
        }

        auto* header = static_cast<ShmHeader*>( base );
        init_header( header,
                     Protocol::Dmabuf,
                     mapped,
                     next_generation(),
                     cfg_.name_prefix + "_dmabuf_"
                         + std::to_string( static_cast<long>( ::getpid() ) ),
                     static_cast<std::uint64_t>( ::getpid() ),
                     0 );

        desc = Descriptor {};
        desc.finalize();
        desc.protocol    = static_cast<std::uint32_t>( Protocol::Dmabuf );
        desc.flags       = desc_flags::kFdRequired;
        desc.generation  = header->generation.load( std::memory_order_relaxed );
        desc.offset      = 0;
        desc.length      = size;
        desc.chunk_index = kInvalidChunk;
        desc.owner_pid   = static_cast<std::int32_t>( ::getpid() );
        // dmabuf 无跨进程名字，把 fd 通道地址放在 name 里带给订阅端
        desc.set_name( fd_address_ );
        desc.segment_lo = static_cast<std::uint64_t>( fd );
        desc.segment_hi = static_cast<std::uint64_t>( ::getpid() ) << 32;

        auto seg = std::make_shared<DmabufSegment>( fd, base, mapped, desc );
        fd_channel_->register_segment(
            desc.segment_lo, desc.segment_hi, desc.generation, fd );

        {
            std::lock_guard<std::mutex> lk( mutex_ );
            active_[ desc.segment_lo ] = seg;
        }

        *out_ptr = seg->data();
        return true;
    }

    bool allocate_from_fd( int fd,
                           std::size_t size,
                           Descriptor& desc,
                           void** out_ptr ) override
    {
        if ( !cfg_.accept_external_fd || fd < 0 || size == 0
             || size > cfg_.max_chunk )
        {
            return false;
        }

        struct stat st {};
        if ( ::fstat( fd, &st ) != 0 || st.st_size < 0
             || static_cast<std::size_t>( st.st_size )
                    < ShmHeader::kHeaderSize + size )
        {
            return false;
        }
        const std::size_t total = static_cast<std::size_t>( st.st_size );

        void* base =
            ::mmap( nullptr, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0 );
        if ( base == MAP_FAILED )
        {
            return false;
        }

        auto* header = static_cast<ShmHeader*>( base );
        init_header( header,
                     Protocol::Dmabuf,
                     total,
                     next_generation(),
                     cfg_.name_prefix + "_dmabuf_ext_"
                         + std::to_string( static_cast<long>( ::getpid() ) ),
                     static_cast<std::uint64_t>( ::getpid() ),
                     0 );

        desc = Descriptor {};
        desc.finalize();
        desc.protocol    = static_cast<std::uint32_t>( Protocol::Dmabuf );
        desc.flags       = desc_flags::kFdRequired;
        desc.generation  = header->generation.load( std::memory_order_relaxed );
        desc.offset      = 0;
        desc.length      = size;
        desc.chunk_index = kInvalidChunk;
        desc.owner_pid   = static_cast<std::int32_t>( ::getpid() );
        desc.set_name( fd_address_ );
        desc.segment_lo = static_cast<std::uint64_t>( fd );
        desc.segment_hi = static_cast<std::uint64_t>( ::getpid() ) << 32;

        auto seg = std::make_shared<DmabufSegment>( fd, base, total, desc );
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
        std::shared_ptr<DmabufSegment> seg;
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
        std::shared_ptr<DmabufSegment> seg;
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
    std::unordered_map<std::uint64_t, std::shared_ptr<DmabufSegment>> active_;
    std::vector<Retired> retired_;
    std::mutex retired_mutex_;

    std::atomic<bool> reaper_stop_ { false };
    std::thread reaper_;
};

class DmabufAttacher final : public Attacher
{
public:
    [[nodiscard]] Protocol protocol() const override
    {
        return Protocol::Dmabuf;
    }

    [[nodiscard]] bool can_attach( const Descriptor& desc ) const override
    {
        return desc.protocol_enum() == Protocol::Dmabuf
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
                *err = "dmabuf: unsupported descriptor";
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
                *err = "dmabuf: fd channel required";
            }
            return nullptr;
        }

        const int fd =
            FdChannel::request_fd( address, desc, opts.fd_timeout_ms, err );
        if ( fd < 0 )
        {
            return nullptr;
        }

        // dmabuf 以 fstat 的 st_size 为准（dma-heap 分配长度即映射长度）
        struct stat st {};
        if ( ::fstat( fd, &st ) != 0 || st.st_size <= 0 )
        {
            ::close( fd );
            if ( err )
            {
                *err = "dmabuf: bad segment size";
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
                *err = "dmabuf: mmap failed";
            }
            return nullptr;
        }

        auto* header = static_cast<ShmHeader*>( base );
        if ( !validate_header( header, Protocol::Dmabuf, err )
             || desc.offset + desc.length > data_area_size( *header )
             || yyshm::retain( header ) == 0 )
        {
            ::munmap( base, total );
            ::close( fd );
            return nullptr;
        }

        return std::make_shared<DmabufSegment>( fd, base, total, desc );
    }
};

}  // namespace

ProviderPtr make_dmabuf_provider()
{
    return std::make_shared<DmabufProvider>();
}

AttacherPtr make_dmabuf_attacher()
{
    return std::make_shared<DmabufAttacher>();
}

}  // namespace yyshm

#endif  // !_WIN32 && !__QNX__
