/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   单条消息对应的 slot 视图
 * @file    pool_shm.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <new>
#include <unistd.h>

#if defined( _WIN32 )
#include <windows.h>
#endif

#include "yyshm/pool.h"

namespace {

/************************************************************************
 * @brief   探测进程是否仍存活
 * @param   pid 目标进程 ID
 * @return  true 表示进程还在运行
 * **********************************************************************
 * @remarks POSIX 用 kill(pid, 0)，EPERM 也代表进程存在；Windows 没有
 *          kill，改用 OpenProcess + GetExitCodeProcess(STILL_ACTIVE)。
 ************************************************************************/
bool processAlive( std::int32_t pid )
{
    if ( pid <= 0 )
    {
        return false;
    }
#if defined( _WIN32 )
    const HANDLE h = ::OpenProcess(
        PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>( pid ) );
    if ( h == nullptr )
    {
        return false;  // 打不开：进程已退出或无权限
    }
    DWORD code       = 0;
    const bool alive = ::GetExitCodeProcess( h, &code ) != 0
                       && code == STILL_ACTIVE;
    ::CloseHandle( h );
    return alive;
#else
    return ::kill( static_cast<pid_t>( pid ), 0 ) == 0 || errno == EPERM;
#endif
}

}  // namespace

namespace yyshm {
namespace {

/************************************************************************
 * @brief   单条消息对应的 slot 视图
 * **********************************************************************
 * @remarks
 ************************************************************************/
class SlotSegment final : public Segment
{
public:
    SlotSegment( SegmentPtr mapping,
                 PoolHeader* header,
                 std::uint8_t* pool_data,
                 Descriptor desc,
                 std::int32_t holder_pid )
        : mapping_( std::move( mapping ) )
        , header_( header )
        , pool_data_( pool_data )
        , desc_( desc )
        , slot_( &header->slots[ desc.chunk_index ] )
        , holders_( &header->holders[ desc.chunk_index ] )
        , holder_pid_( holder_pid )
    {
    }

    ~SlotSegment() override { release(); }

    [[nodiscard]] const Descriptor& descriptor() const override
    {
        return desc_;
    }

    [[nodiscard]] void* base() override { return mapping_->base(); }

    [[nodiscard]] const void* base() const override { return mapping_->base(); }

    [[nodiscard]] void* data() override { return pool_data_ + desc_.offset; }

    [[nodiscard]] const void* data() const override
    {
        return pool_data_ + desc_.offset;
    }

    [[nodiscard]] std::size_t size() const override
    {
        return static_cast<std::size_t>( desc_.length );
    }

    [[nodiscard]] std::size_t segmentSize() const override
    {
        return static_cast<std::size_t>( header_->slot_size );
    }

    [[nodiscard]] bool writable() const override { return true; }

    [[nodiscard]] Protocol protocol() const override
    {
        return desc_.protocolEnum();
    }

    [[nodiscard]] std::uint64_t generation() const override
    {
        return desc_.chunk_generation;
    }

    void retain() override { retainSlot(); }

    void release() override
    {
        if ( released_.exchange( true ) )
        {
            return;
        }
        // Deregister our PID from holders (best-effort; reaper handles missed
        // ones)
        if ( holder_pid_ > 0 )
        {
            holders_->deregisterPid( holder_pid_ );
        }
        releaseSlot();
    }

    [[nodiscard]] std::uint64_t refcount() const override
    {
        return slot_->refcount.load( std::memory_order_acquire );
    }

private:
    void retainSlot()
    {
        std::uint32_t cur = slot_->refcount.load( std::memory_order_acquire );
        while ( cur > 0 )
        {
            if ( slot_->refcount.compare_exchange_weak(
                     cur,
                     cur + 1,
                     std::memory_order_acq_rel,
                     std::memory_order_acquire ) )
            {
                // Register another holder entry for this PID (retain = extra
                // reference)
                if ( holder_pid_ > 0 )
                {
                    holders_->registerPid( holder_pid_ );
                }
                return;
            }
        }
    }

    void releaseSlot()
    {
        std::uint32_t cur = slot_->refcount.load( std::memory_order_acquire );
        while ( cur > 0 )
        {
            if ( slot_->refcount.compare_exchange_weak(
                     cur,
                     cur - 1,
                     std::memory_order_acq_rel,
                     std::memory_order_acquire ) )
            {
                if ( cur == 1 )
                {
                    slot_->length.store( 0, std::memory_order_release );
                    slot_->state.store( 0, std::memory_order_release );
                }
                return;
            }
        }
    }

    SegmentPtr mapping_;
    PoolHeader* header_      = nullptr;
    std::uint8_t* pool_data_ = nullptr;
    Descriptor desc_;
    SlotMeta* slot_          = nullptr;
    SlotHolders* holders_    = nullptr;
    std::int32_t holder_pid_ = 0;
    std::atomic<bool> released_ { false };
};

}  // namespace

// ======================================================================
// PoolHeader helpers
// ======================================================================

bool initPoolHeader( PoolHeader* header,
                       std::size_t slot_size,
                       std::uint32_t slot_count,
                       std::string* err )
{
    if ( header == nullptr || slot_size == 0 || slot_count == 0
         || slot_count > kMaxPoolSlots )
    {
        if ( err )
        {
            *err = "pool: invalid layout";
        }
        return false;
    }

    new ( header ) PoolHeader();
    header->magic       = PoolHeader::kMagic;
    header->version     = PoolHeader::kVersion;
    header->header_size = static_cast<std::uint16_t>( sizeof( PoolHeader ) );
    header->slot_size   = slot_size;
    header->slot_count  = slot_count;

    for ( std::uint32_t i = 0; i < slot_count; ++i )
    {
        header->slots[ i ].refcount.store( 0, std::memory_order_relaxed );
        header->slots[ i ].state.store( 0, std::memory_order_relaxed );
        header->slots[ i ].generation.store( 0, std::memory_order_relaxed );
        header->slots[ i ].length.store( 0, std::memory_order_relaxed );
        header->holders[ i ].reset();
    }
    return true;
}

bool validatePoolHeader( const PoolHeader* header, std::string* err )
{
    if ( header == nullptr )
    {
        if ( err )
        {
            *err = "pool: null header";
        }
        return false;
    }
    if ( header->magic != PoolHeader::kMagic
         || header->version != PoolHeader::kVersion
         || header->header_size != sizeof( PoolHeader )
         || header->slot_size == 0 || header->slot_count == 0
         || header->slot_count > kMaxPoolSlots )
    {
        if ( err )
        {
            *err = "pool: bad header";
        }
        return false;
    }
    return true;
}

// ======================================================================
// PooledProvider
// ======================================================================

PooledProvider::PooledProvider( ProviderPtr inner )
    : inner_( std::move( inner ) )
{
}

PooledProvider::~PooledProvider()
{
    shutdown();
}

Protocol PooledProvider::protocol() const
{
    return inner_ ? inner_->protocol() : Protocol::Invalid;
}

bool PooledProvider::supportsFdPassing() const
{
    return inner_ && inner_->supportsFdPassing();
}

bool PooledProvider::supportsNameAttach() const
{
    return inner_ && inner_->supportsNameAttach();
}

bool PooledProvider::init( const ProviderConfig& cfg, std::string* err )
{
    cfg_ = cfg;
    if ( cfg_.pool_slot_count == 0 || cfg_.pool_slot_count > kMaxPoolSlots )
    {
        if ( err )
        {
            *err = "pool: invalid slot configuration";
        }
        return false;
    }
    // pool_slot_size == 0 允许：首次 allocate 时按帧大小自动决定
    return true;
}

void PooledProvider::startReaper()
{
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
                std::this_thread::sleep_for( std::chrono::milliseconds( 50 ) );
                collect();
                reapDeadHolders();
            }
        } );
}

bool PooledProvider::ensurePool( std::size_t size_hint, std::string* err )
{
    std::lock_guard<std::mutex> lk( pool_mutex_ );
    if ( pool_ready_ )
    {
        return true;
    }
    if ( !inner_ )
    {
        if ( err )
        {
            *err = "pool: no inner provider";
        }
        return false;
    }

    // slot 大小：显式配置优先；0 = 按首帧大小向上取整（64B 对齐）
    std::size_t slot_size = cfg_.pool_slot_size;
    if ( slot_size == 0 )
    {
        slot_size = ( size_hint + 63u ) & ~static_cast<std::size_t>( 63u );
        if ( slot_size == 0 )
        {
            slot_size = 64;
        }
    }

    const auto slot_count = static_cast<std::uint32_t>( cfg_.pool_slot_count );
    const std::size_t total = poolTotalSize( slot_size, slot_count );

    // 内层 one-shot provider 一次性分配整个池，受其 max_chunk 约束
    if ( total > inner_->config().max_chunk )
    {
        if ( err )
        {
            *err = "pool: inner maxChunk("
                   + std::to_string( inner_->config().max_chunk )
                   + ") too small for pool total " + std::to_string( total )
                   + " (slot_size=" + std::to_string( slot_size )
                   + " x slot_count=" + std::to_string( slot_count )
                   + "); raise segment/max_chunk";
        }
        return false;
    }

    Descriptor desc;
    void* ptr = nullptr;
    if ( !inner_->allocate( total, desc, &ptr ) || ptr == nullptr )
    {
        if ( err )
        {
            *err = "pool: inner allocate failed";
        }
        return false;
    }
    if ( !initPoolHeader(
             static_cast<PoolHeader*>( ptr ), slot_size, slot_count, err ) )
    {
        inner_->deallocate( desc );
        return false;
    }

    pool_desc_  = desc;
    header_     = static_cast<PoolHeader*>( ptr );
    pool_data_  = static_cast<std::uint8_t*>( ptr ) + sizeof( PoolHeader );
    pool_size_  = total;
    pool_ready_ = true;
    startReaper();
    return true;
}

int PooledProvider::acquireSlot()
{
    if ( header_ == nullptr || header_->slot_count == 0 )
    {
        return -1;
    }

    const auto deadline = std::chrono::steady_clock::now()
                          + std::chrono::milliseconds( cfg_.pool_wait_ms );
    for ( ;; )
    {
        for ( std::uint32_t i = 0; i < header_->slot_count; ++i )
        {
            std::uint32_t expected = 0;
            if ( header_->slots[ i ].refcount.compare_exchange_strong(
                     expected,
                     1,
                     std::memory_order_acq_rel,
                     std::memory_order_acquire ) )
            {
                header_->slots[ i ].state.store( 1, std::memory_order_release );
                // Reset holders for new generation (clear stale PIDs from
                // previous use)
                header_->holders[ i ].reset();
                return static_cast<int>( i );
            }
        }

        if ( cfg_.pool_wait_ms == 0
             || std::chrono::steady_clock::now() >= deadline )
        {
            return -1;
        }
        std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
    }
}

bool PooledProvider::allocate( std::size_t size,
                               Descriptor& desc,
                               void** out_ptr )
{
    if ( size == 0 || out_ptr == nullptr )
    {
        return false;
    }
    if ( !ensurePool( size, nullptr ) || header_ == nullptr )
    {
        return false;
    }
    if ( size > header_->slot_size )
    {
        return false;
    }

    const int slot = acquireSlot();
    if ( slot < 0 )
    {
        return false;
    }

    auto& meta = header_->slots[ slot ];
    const std::uint64_t generation =
        meta.generation.fetch_add( 1, std::memory_order_acq_rel ) + 1;
    meta.length.store( size, std::memory_order_release );
    meta.state.store( 1, std::memory_order_release );

    desc             = pool_desc_;
    desc.offset      = static_cast<std::uint64_t>( slot ) * header_->slot_size;
    desc.length      = size;
    desc.chunk_index = static_cast<std::uint32_t>( slot );
    desc.chunk_generation = generation;

    *out_ptr = pool_data_ + desc.offset;
    return true;
}

void PooledProvider::collect()
{
    if ( header_ == nullptr )
    {
        return;
    }

    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lk( retired_mutex_ );
    for ( auto it = retired_.begin(); it != retired_.end(); )
    {
        if ( it->due > now )
        {
            ++it;
            continue;
        }

        auto& meta = header_->slots[ it->slot ];
        if ( meta.generation.load( std::memory_order_acquire )
             == it->generation )
        {
            std::uint32_t cur = meta.refcount.load( std::memory_order_acquire );
            while ( cur > 0 )
            {
                if ( meta.refcount.compare_exchange_weak(
                         cur,
                         cur - 1,
                         std::memory_order_acq_rel,
                         std::memory_order_acquire ) )
                {
                    if ( cur == 1 )
                    {
                        meta.length.store( 0, std::memory_order_release );
                        meta.state.store( 0, std::memory_order_release );
                    }
                    break;
                }
            }
        }
        it = retired_.erase( it );
    }
}

/************************************************************************
 * @brief   扫描所有 slot 的 holders，对已死进程代理释放引用
 * **********************************************************************
 * @remarks
 * 每 50ms 由 reaper 线程调用。对每个非空 holder PID：
 *   kill(pid, 0) == 0      → 进程存在，跳过
 *   kill(pid, 0) == EPERM  → 进程存在（不同 uid），跳过
 *   kill(pid, 0) == ESRCH  → 进程已死，代理 release
 * 代理 release 操作：
 *   1. force_remove_pid 清除该 PID 的所有出现
 *   2. 对每个清除的条目，CAS refcount -1
 *   3. 若 refcount 归零，slot 标记 free
 ************************************************************************/
void PooledProvider::reapDeadHolders()
{
    if ( header_ == nullptr )
    {
        return;
    }

    for ( std::uint32_t s = 0; s < header_->slot_count; ++s )
    {
        auto& holders = header_->holders[ s ];
        auto& meta    = header_->slots[ s ];

        // Skip free slots entirely
        if ( meta.state.load( std::memory_order_acquire ) == 0 )
        {
            continue;
        }

        // Collect unique dead PIDs for this slot
        std::int32_t dead_pids[ SlotHolders::kMaxHolders ];
        std::uint32_t dead_count = 0;

        for ( std::uint32_t h = 0; h < SlotHolders::kMaxHolders; ++h )
        {
            std::int32_t pid =
                holders.pids[ h ].load( std::memory_order_acquire );
            if ( pid == SlotHolders::kEmpty || pid == 0 )
            {
                continue;
            }
            // Check if this PID is already marked dead in our list
            bool already_dead = false;
            for ( std::uint32_t d = 0; d < dead_count; ++d )
            {
                if ( dead_pids[ d ] == pid )
                {
                    already_dead = true;
                    break;
                }
            }
            if ( already_dead )
            {
                continue;
            }
            // Probe the process
            if ( !processAlive( pid ) )
            {
                dead_pids[ dead_count++ ] = pid;
            }
        }

        if ( dead_count == 0 )
        {
            continue;
        }

        // For each dead PID, remove all its entries and decrement refcount
        // accordingly
        for ( std::uint32_t d = 0; d < dead_count; ++d )
        {
            std::uint32_t removed = holders.forceRemovePid( dead_pids[ d ] );
            for ( std::uint32_t r = 0; r < removed; ++r )
            {
                std::uint32_t cur =
                    meta.refcount.load( std::memory_order_acquire );
                while ( cur > 0 )
                {
                    if ( meta.refcount.compare_exchange_weak(
                             cur,
                             cur - 1,
                             std::memory_order_acq_rel,
                             std::memory_order_acquire ) )
                    {
                        if ( cur == 1 )
                        {
                            meta.length.store( 0, std::memory_order_release );
                            meta.state.store( 0, std::memory_order_release );
                        }
                        break;
                    }
                }
            }
        }
    }
}

void PooledProvider::deallocate( const Descriptor& desc )
{
    if ( header_ == nullptr || desc.chunk_index >= header_->slot_count )
    {
        return;
    }

    {
        std::lock_guard<std::mutex> lk( retired_mutex_ );
        retired_.push_back( { desc.chunk_index,
                              desc.chunk_generation,
                              std::chrono::steady_clock::now()
                                  + std::chrono::milliseconds(
                                      cfg_.pool_retire_grace_ms < 10
                                          ? 10
                                          : cfg_.pool_retire_grace_ms ) } );
    }
    collect();
}

std::size_t PooledProvider::available() const
{
    if ( header_ == nullptr )
    {
        return cfg_.pool_slot_size * cfg_.pool_slot_count;
    }
    std::size_t free_slots = 0;
    for ( std::uint32_t i = 0; i < header_->slot_count; ++i )
    {
        if ( header_->slots[ i ].refcount.load( std::memory_order_acquire )
             == 0 )
        {
            ++free_slots;
        }
    }
    return free_slots * static_cast<std::size_t>( header_->slot_size );
}

void PooledProvider::shutdown()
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

    std::lock_guard<std::mutex> lk( pool_mutex_ );
    if ( pool_ready_ && inner_ )
    {
        inner_->deallocate( pool_desc_ );
    }
    pool_ready_ = false;
    header_     = nullptr;
    pool_data_  = nullptr;
    pool_size_  = 0;
}

// ======================================================================
// PooledAttacher
// ======================================================================

PooledAttacher::PooledAttacher( AttacherPtr inner )
    : inner_( std::move( inner ) )
{
}

PooledAttacher::~PooledAttacher()
{
    std::lock_guard<std::mutex> lk( mutex_ );
    cache_.clear();
}

Protocol PooledAttacher::protocol() const
{
    return inner_ ? inner_->protocol() : Protocol::Invalid;
}

bool PooledAttacher::canAttach( const Descriptor& desc ) const
{
    return inner_ && inner_->canAttach( desc );
}

SegmentPtr PooledAttacher::attach( const Descriptor& desc,
                                   const AttachOptions& opts,
                                   std::string* err )
{
    if ( !inner_ || !inner_->canAttach( desc ) )
    {
        if ( err )
        {
            *err = "pool: unsupported descriptor";
        }
        return nullptr;
    }

    std::lock_guard<std::mutex> lk( mutex_ );
    const auto key =
        std::make_tuple( desc.segment_lo, desc.segment_hi, desc.generation );

    auto it = cache_.find( key );
    if ( it == cache_.end() )
    {
        SegmentPtr mapping = inner_->attach( desc, opts, err );
        if ( !mapping )
        {
            return nullptr;
        }

        auto* inner_header = static_cast<ShmHeader*>( mapping->base() );
        if ( inner_header == nullptr
             || !validateHeader( inner_header, desc.protocolEnum(), err ) )
        {
            return nullptr;
        }

        auto* pool_header = reinterpret_cast<PoolHeader*>(
            static_cast<std::uint8_t*>( mapping->base() )
            + inner_header->header_size );
        if ( !validatePoolHeader( pool_header, err ) )
        {
            return nullptr;
        }

        PoolMapping pm;
        pm.mapping   = std::move( mapping );
        pm.header    = pool_header;
        pm.pool_data = reinterpret_cast<std::uint8_t*>( pool_header )
                       + sizeof( PoolHeader );
        it           = cache_.emplace( key, std::move( pm ) ).first;
    }

    PoolMapping& pm = it->second;
    auto* header    = pm.header;

    if ( desc.chunk_index >= header->slot_count )
    {
        if ( err )
        {
            *err = "pool: slot index out of range";
        }
        return nullptr;
    }
    if ( desc.length == 0 || desc.length > header->slot_size )
    {
        if ( err )
        {
            *err = "pool: bad slot length";
        }
        return nullptr;
    }
    if ( desc.offset
         != static_cast<std::uint64_t>( desc.chunk_index ) * header->slot_size )
    {
        if ( err )
        {
            *err = "pool: bad slot offset";
        }
        return nullptr;
    }

    auto& meta = header->slots[ desc.chunk_index ];
    if ( meta.generation.load( std::memory_order_acquire )
             != desc.chunk_generation
         || meta.length.load( std::memory_order_acquire ) != desc.length )
    {
        if ( err )
        {
            *err = "pool: slot generation mismatch";
        }
        return nullptr;
    }

    std::uint32_t cur = meta.refcount.load( std::memory_order_acquire );
    while ( cur > 0 )
    {
        if ( meta.refcount.compare_exchange_weak( cur,
                                                  cur + 1,
                                                  std::memory_order_acq_rel,
                                                  std::memory_order_acquire ) )
        {
            // Register our PID in the holder list (for crash recovery by
            // publisher reaper)
            const std::int32_t my_pid = static_cast<std::int32_t>( ::getpid() );
            header->holders[ desc.chunk_index ].registerPid( my_pid );
            return std::make_shared<SlotSegment>(
                pm.mapping, header, pm.pool_data, desc, my_pid );
        }
    }

    if ( err )
    {
        *err = "pool: slot already released";
    }
    return nullptr;
}

}  // namespace yyshm
