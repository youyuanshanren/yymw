/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   分块重组机（发布端分块与接收端重组共用的协议实现）
 * @file    chunk_reassembler.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once

// =============================================================================
// yymw/chunk_reassembler.h — 分块协议头与重组机（无 yymw 依赖，供
// chunked.h 与 subscriber.h 共同包含，避免循环包含）
// =============================================================================

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace yymw {
namespace chunked {

// 分块协议头。固定 48 字节，小端；跨架构不依赖结构体对齐差异：
// 使用 #pragma pack(1) + static_assert(sizeof == 48)。
#pragma pack( push, 1 )

struct Header
{
    uint32_t magic;         // 'Z','C','K','1' = 0x314B435A
    uint16_t version;       // 1
    uint16_t header_size;   // sizeof(Header)
    uint64_t frame_id;      // 帧序号，发布端单调递增
    uint32_t chunk_count;   // 本帧分块总数
    uint32_t chunk_index;   // 当前分块下标 [0, chunk_count)
    uint64_t total_size;    // 整帧字节数
    uint64_t offset;        // 当前分块在整帧中的偏移
    uint32_t payload_size;  // 当前分块数据字节数
    uint32_t flags;         // bit0: 最后一个分块
};

#pragma pack( pop )

static_assert( sizeof( Header ) == 48, "chunked::Header 必须是 48 字节" );

constexpr uint32_t kMagic    = 0x314B435Au;  // "ZCK1"
constexpr uint16_t kVersion  = 1;
constexpr uint32_t kFlagLast = 1u << 0;

/************************************************************************
 * @brief   严格校验一条消息是否为有效的分块头
 * @param   data 待校验的消息数据指针
 * @param   size 消息字节数
 * @return  是否为有效的分块头（true 表示有效；false 表示无效）
 * **********************************************************************
 * @remarks
 * 含结构一致性检查，防止业务数据前 4 字节恰好等于 magic 时被误判
 ************************************************************************/
inline bool is_chunk_header( const void* data, std::size_t size )
{
    if ( data == nullptr || size < sizeof( Header ) )
    {
        return false;
    }
    Header h {};
    std::memcpy( &h, data, sizeof( h ) );
    if ( h.magic != kMagic || h.version != kVersion
         || h.header_size != sizeof( Header ) || h.chunk_count == 0
         || h.chunk_index >= h.chunk_count || h.total_size == 0
         || h.payload_size > size - sizeof( Header ) || h.offset > h.total_size
         || h.offset + h.payload_size > h.total_size )
    {
        return false;
    }
    return true;
}

}  // namespace chunked

/************************************************************************
 * @brief   分块重组机（发布端分块与接收端重组共用的协议实现）
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * mw::Subscriber 自动重组与 ChunkedSubscriber 共用本类；
 * 也可被第三方直接复用。线程安全（回调在调用方线程）。
 ************************************************************************/
class ChunkReassembler
{
public:
    struct Options
    {
        /// 单帧最长等待时间；超时未收齐则整帧丢弃
        std::uint32_t timeout_ms = 2000;
        /// 同时在途（部分收到）的帧数上限
        std::size_t max_inflight_frames = 4;
        /// 所有在途帧缓冲总字节上限
        std::size_t max_buffered_bytes = 256ull << 20;  // 256 MiB
        /// 单帧最大字节数（安全阀，防止异常头导致巨量分配）
        std::size_t max_frame_bytes = 512ull << 20;  // 512 MiB
        // ---- 进度回调（可选）----
        /// 每收到 N 个分块回调一次进度；0 = 关闭
        std::uint32_t progress_every_chunks = 0;
        /// 或距上次进度超过 N 毫秒回调一次；0 = 关闭
        std::uint32_t progress_every_ms = 0;
    };

    /// 帧完成回调：frame_id + 完整帧数据（仅回调期间有效）+ 首块 sender
    using FrameHandler = std::function<void( uint64_t frame_id,
                                             const void* data,
                                             std::size_t size,
                                             const std::string& sender )>;

    /// 进度回调：帧内累计进度
    using ProgressHandler = std::function<void( uint64_t frame_id,
                                                uint32_t got_chunks,
                                                uint32_t total_chunks,
                                                uint64_t got_bytes,
                                                uint64_t total_bytes )>;

    /************************************************************************
     * @brief   使用默认配置构造分块重组机
     * **********************************************************************
     * @remarks
     ************************************************************************/
    ChunkReassembler() = default;

    /************************************************************************
     * @brief   使用指定配置构造分块重组机
     * @param   opt 重组机配置选项
     * **********************************************************************
     * @remarks
     ************************************************************************/
    explicit ChunkReassembler( const Options& opt )
        : opt_( opt )
    {
    }

    /************************************************************************
     * @brief   设置帧完成回调函数
     * @param   h 帧完成回调函数
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void set_handler( FrameHandler h ) { handler_ = std::move( h ); }

    /************************************************************************
     * @brief   设置帧内进度回调函数
     * @param   h 进度回调函数
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void set_progress_handler( ProgressHandler h )
    {
        progress_ = std::move( h );
    }

    /************************************************************************
     * @brief   投喂一条消息，是有效分块则消费并参与重组
     * @param   data 消息数据指针
     * @param   size 消息字节数
     * @param   sender 消息发送方标识
     * @return  消息是否被作为有效分块消费（true 表示已消费；false 表示非分块
     *           由调用方自行透传）
     * **********************************************************************
     * @remarks
     * 头部一致性检查失败、重复分块、超大帧等情况会被丢弃并计入相应统计
     * 收齐一帧后触发帧完成回调；满足进度条件时触发进度回调
     ************************************************************************/
    bool feed( const void* data, std::size_t size, const std::string& sender )
    {
        if ( !chunked::is_chunk_header( data, size ) )
        {
            return false;
        }

        const auto* raw = static_cast<const uint8_t*>( data );
        chunked::Header h {};
        std::memcpy( &h, raw, sizeof( h ) );

        const auto now = std::chrono::steady_clock::now();

        std::vector<uint8_t> completed;  // 收齐后移出，避免持锁回调
        std::string frame_sender;
        bool has_progress            = false;
        std::uint32_t pg_got         = 0;
        std::uint32_t pg_total       = 0;
        std::uint64_t pg_bytes       = 0;
        std::uint64_t pg_total_bytes = 0;

        {
            std::lock_guard<std::mutex> lk( mutex_ );
            purge_expired_locked( now );

            if ( h.total_size > opt_.max_frame_bytes )
            {
                ++dropped_frames_;
                return true;
            }

            auto it = frames_.find( h.frame_id );
            if ( it == frames_.end() )
            {
                // 新帧：先保证在途数量与总内存不超限
                while ( !frames_.empty()
                        && ( frames_.size() >= opt_.max_inflight_frames
                             || buffered_bytes_ + h.total_size
                                    > opt_.max_buffered_bytes ) )
                {
                    evict_oldest_locked();
                }

                FrameState st;
                st.buffer.assign( h.total_size, 0 );
                st.seen.assign( h.chunk_count, 0 );
                st.chunk_count   = h.chunk_count;
                st.total_size    = h.total_size;
                st.sender        = sender;
                st.first_seen    = now;
                st.last_progress = now;
                buffered_bytes_ += h.total_size;
                it = frames_.emplace( h.frame_id, std::move( st ) ).first;
            }
            FrameState& st = it->second;

            // 头部一致性检查：同一帧的所有分块必须声明相同的 count/total
            if ( st.chunk_count != h.chunk_count
                 || st.total_size != h.total_size )
            {
                ++malformed_chunks_;
                return true;
            }

            ++received_chunks_;

            if ( st.seen[ h.chunk_index ] != 0 )
            {
                ++duplicate_chunks_;
                return true;
            }
            st.seen[ h.chunk_index ] = 1;
            ++st.got;
            st.received_bytes += h.payload_size;

            std::memcpy( st.buffer.data() + h.offset,
                         raw + sizeof( chunked::Header ),
                         h.payload_size );

            // 帧内进度回调（累计 got/total/bytes）
            if ( progress_
                 && ( st.got == 1
                      || ( opt_.progress_every_chunks > 0
                           && st.got % opt_.progress_every_chunks == 0 )
                      || ( opt_.progress_every_ms > 0
                           && now - st.last_progress
                                  >= std::chrono::milliseconds(
                                      opt_.progress_every_ms ) ) ) )
            {
                st.last_progress = now;
                has_progress     = true;
                pg_got           = st.got;
                pg_total         = st.chunk_count;
                pg_bytes         = st.received_bytes;
                pg_total_bytes   = st.total_size;
            }

            if ( st.got == st.chunk_count )
            {
                completed    = std::move( st.buffer );
                frame_sender = st.sender;
                buffered_bytes_ -= st.total_size;
                frames_.erase( it );
            }
        }

        if ( has_progress )
        {
            progress_( h.frame_id, pg_got, pg_total, pg_bytes, pg_total_bytes );
        }
        if ( !completed.empty() )
        {
            ++received_frames_;
            received_bytes_.fetch_add( completed.size(),
                                       std::memory_order_relaxed );
            if ( handler_ )
            {
                handler_( h.frame_id,
                          completed.data(),
                          completed.size(),
                          frame_sender );
            }
        }
        return true;
    }

    /************************************************************************
     * @brief   主动清理超时的在途帧
     * **********************************************************************
     * @remarks
     * 低频流量时由调用方周期性触发
     ************************************************************************/
    void purge_expired()
    {
        std::lock_guard<std::mutex> lk( mutex_ );
        purge_expired_locked( std::chrono::steady_clock::now() );
    }

    // ---- 统计 ----

    /************************************************************************
     * @brief   获取已成功重组接收的完整帧数
     * @return  已接收的完整帧数量
     * **********************************************************************
     * @remarks
     ************************************************************************/
    std::uint64_t received_frames() const { return received_frames_; }

    /************************************************************************
     * @brief   获取已接收的分块数
     * @return  已接收的分块数量
     * **********************************************************************
     * @remarks
     ************************************************************************/
    std::uint64_t received_chunks() const { return received_chunks_; }

    /************************************************************************
     * @brief   获取已接收帧的字节总数
     * @return  已接收帧的总字节数
     * **********************************************************************
     * @remarks
     ************************************************************************/
    std::uint64_t received_bytes() const { return received_bytes_.load(); }

    /************************************************************************
     * @brief   获取被丢弃的帧数
     * @return  被丢弃的帧数量
     * **********************************************************************
     * @remarks
     ************************************************************************/
    std::uint64_t dropped_frames() const { return dropped_frames_; }

    /************************************************************************
     * @brief   获取被丢弃的分块数
     * @return  被丢弃的分块数量
     * **********************************************************************
     * @remarks
     ************************************************************************/
    std::uint64_t dropped_chunks() const { return dropped_chunks_; }

    /************************************************************************
     * @brief   获取重复分块数
     * @return  检测到的重复分块数量
     * **********************************************************************
     * @remarks
     ************************************************************************/
    std::uint64_t duplicate_chunks() const { return duplicate_chunks_; }

    /************************************************************************
     * @brief   获取格式错误的分块数
     * @return  头部信息不一致的分块数量
     * **********************************************************************
     * @remarks
     ************************************************************************/
    std::uint64_t malformed_chunks() const { return malformed_chunks_; }

    /************************************************************************
     * @brief   获取当前在途（尚未收齐）的帧数
     * @return  当前在途帧数量
     * **********************************************************************
     * @remarks
     ************************************************************************/
    std::size_t inflight_frames() const
    {
        std::lock_guard<std::mutex> lk( mutex_ );
        return frames_.size();
    }

private:
    struct FrameState
    {
        std::vector<uint8_t> buffer;
        std::vector<uint8_t> seen;  // 每块 1 字节标记，简单可靠
        std::uint32_t got            = 0;
        std::uint32_t chunk_count    = 0;
        std::uint64_t total_size     = 0;
        std::uint64_t received_bytes = 0;
        std::string sender;
        std::chrono::steady_clock::time_point first_seen;
        std::chrono::steady_clock::time_point last_progress;
    };

    /************************************************************************
     * @brief   清理超过等待时限的在途帧（调用方需持有互斥锁）
     * @param   now 当前时间点
     * **********************************************************************
     * @remarks
     * 每个超时帧会被丢弃并计入 dropped_frames，同时释放其缓冲字节
     ************************************************************************/
    void purge_expired_locked( std::chrono::steady_clock::time_point now )
    {
        const auto timeout = std::chrono::milliseconds( opt_.timeout_ms );
        for ( auto it = frames_.begin(); it != frames_.end(); )
        {
            if ( now - it->second.first_seen > timeout )
            {
                ++dropped_frames_;
                buffered_bytes_ -= it->second.total_size;
                it = frames_.erase( it );
            }
            else
            {
                ++it;
            }
        }
    }

    /************************************************************************
     * @brief   淘汰 frame_id 最小的在途帧以释放缓冲（调用方需持有互斥锁）
     * **********************************************************************
     * @remarks
     * 被淘汰帧计入 dropped_frames 并释放其缓冲字节；无在途帧时不做任何操作
     ************************************************************************/
    void evict_oldest_locked()
    {
        if ( frames_.empty() )
        {
            return;
        }
        auto oldest = frames_.begin();
        for ( auto it = frames_.begin(); it != frames_.end(); ++it )
        {
            if ( it->first < oldest->first )
            {
                oldest = it;
            }
        }
        ++dropped_frames_;
        buffered_bytes_ -= oldest->second.total_size;
        frames_.erase( oldest );
    }

    Options opt_;
    FrameHandler handler_;
    ProgressHandler progress_;
    mutable std::mutex mutex_;
    std::map<uint64_t, FrameState> frames_;  // 按 frame_id 有序，便于淘汰最旧
    std::size_t buffered_bytes_ = 0;

    std::atomic<uint64_t> received_frames_ { 0 };
    std::atomic<uint64_t> received_chunks_ { 0 };
    std::atomic<uint64_t> received_bytes_ { 0 };
    std::atomic<uint64_t> dropped_frames_ { 0 };
    std::atomic<uint64_t> dropped_chunks_ { 0 };
    std::atomic<uint64_t> duplicate_chunks_ { 0 };
    std::atomic<uint64_t> malformed_chunks_ { 0 };
};

}  // namespace yymw
