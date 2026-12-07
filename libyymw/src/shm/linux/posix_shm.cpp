/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   POSIX shm 段
 * @file    posix_shm.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "../common/platform_factories.h"

#if !defined( _WIN32 )

#include <algorithm>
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
 * @brief   POSIX shm 段
 * **********************************************************************
 * @remarks
 ************************************************************************/
class PosixSegment final : public Segment
{
public:
    PosixSegment( std::string name,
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

    ~PosixSegment() override { release(); }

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

    [[nodiscard]] Protocol protocol() const override { return Protocol::Posix; }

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
        // 最后一个持有者移除名字；已 attach 的映射不受影响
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
 * @brief   POSIX Provider（one-shot 段，按需创建）
 * **********************************************************************
 * @remarks
 ************************************************************************/
class PosixProvider final : public Provider
{
public:
    [[nodiscard]] Protocol protocol() const override { return Protocol::Posix; }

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
            opts.uuid = cfg.name_prefix + "-posix-"
                        + std::to_string( static_cast<long>( ::getpid() ) );
            // 同 uid 才可 attach（默认）；跨 uid 需 provider 显式放开
            opts.verify_peer = !cfg.allow_any_peer_uid;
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

    ~PosixProvider() override { shutdown(); }

    bool allocate( std::size_t size, Descriptor& desc, void** out_ptr ) override
    {
        if ( size == 0 || size > cfg_.max_chunk )
        {
            return false;
        }

        const std::size_t total = ShmHeader::kHeaderSize + size;
        const std::string name  = make_name( cfg_.name_prefix );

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
                     Protocol::Posix,
                     total,
                     next_generation(),
                     name,
                     static_cast<std::uint64_t>( ::getpid() ),
                     static_cast<std::uint64_t>( ::getuid() ) );

        desc = Descriptor {};
        desc.finalize();
        desc.protocol    = static_cast<std::uint32_t>( Protocol::Posix );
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

        auto seg =
            std::make_shared<PosixSegment>( name, fd, base, total, desc );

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
        std::shared_ptr<PosixSegment> seg;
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
        std::shared_ptr<PosixSegment> seg;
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
    std::unordered_map<std::uint64_t, std::shared_ptr<PosixSegment>> active_;

    std::mutex retired_mutex_;
    std::vector<Retired> retired_;

    std::atomic<bool> reaper_stop_ { false };
    std::thread reaper_;
};

/************************************************************************
 * @brief   POSIX Attacher
 * **********************************************************************
 * @remarks
 ************************************************************************/
class PosixAttacher final : public Attacher
{
public:
    [[nodiscard]] Protocol protocol() const override { return Protocol::Posix; }

    [[nodiscard]] bool can_attach( const Descriptor& desc ) const override
    {
        return desc.protocol_enum() == Protocol::Posix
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
                *err = "posix: unsupported descriptor";
            }
            return nullptr;
        }

        int fd = -1;
        if ( opts.allow_name )
        {
            fd = ::shm_open( desc.name, O_RDWR, 0600 );
        }
        if ( fd < 0 && opts.allow_fd && !opts.fd_channel_address.empty() )
        {
            fd = FdChannel::request_fd(
                opts.fd_channel_address, desc, opts.fd_timeout_ms, err );
        }
        if ( fd < 0 )
        {
            if ( err && err->empty() )
            {
                *err = std::string( "posix: shm_open failed: " )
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
                *err = "posix: fstat failed";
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
                *err = "posix: mmap failed";
            }
            return nullptr;
        }

        auto* header = static_cast<ShmHeader*>( base );
        if ( !validate_header( header, Protocol::Posix, err ) )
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
                *err = "posix: generation mismatch";
            }
            return nullptr;
        }
        if ( desc.offset + desc.length > data_area_size( *header ) )
        {
            ::munmap( base, total );
            ::close( fd );
            if ( err )
            {
                *err = "posix: payload out of range";
            }
            return nullptr;
        }
        if ( yyshm::retain( header ) == 0 )
        {
            ::munmap( base, total );
            ::close( fd );
            if ( err )
            {
                *err = "posix: segment already dead";
            }
            return nullptr;
        }

        return std::make_shared<PosixSegment>(
            desc.name_string(), fd, base, total, desc );
    }
};

}  // namespace

ProviderPtr make_posix_provider()
{
    return std::make_shared<PosixProvider>();
}

AttacherPtr make_posix_attacher()
{
    return std::make_shared<PosixAttacher>();
}

}  // namespace yyshm

#endif  // !_WIN32
