#pragma once

// =============================================================================
// yymw/chunked.h — 大帧分块传输（应用层分片）
//
// 为什么需要这层：
//   zenoh-pico 的接收端重组缓冲由编译期常量 Z_FRAG_MAX_SIZE 决定（默认 4096，
//   本项目已调到 1 MiB）。这个缓冲是「一次性 malloc 的连续块」，超限即整条丢弃。
//   雷达点云单帧可能几 MB ~ 几十 MB，靠调大这个值会带来大块连续内存与
//   malloc 失败风险，因此更稳的做法是：发布端把一帧切成多个小消息，
//   接收端按 frame_id 重组。
//
// 设计要点：
//   - 分块大小默认 256 KiB，远小于 1 MiB 的 Z_FRAG_MAX_SIZE，留足协议开销余量；
//   - 每个分块消息 = 48 字节定长头 + 分块数据；头部含 offset，支持变长分块；
//   - 接收端按 frame_id 维护重组状态，收齐后一次性回调完整连续缓冲；
//   - 内存保护：在途帧数上限 + 总缓冲字节上限 + 超时丢弃，避免慢消费者打爆内存；
//   - 不完整帧按「整帧丢弃」处理（点云缺块无意义），并计数；
//   - 线程安全：接收回调在 zenoh 会话线程，内部用 mutex 保护状态；
//   - 纯头文件、C++17 可用（主工程按 C++17 编译）。
//
// 典型用法：
//   // 发布
//   auto pub = mw.create_publisher("radar/points");
//   yymw::ChunkedPublisher cp(*pub);
//   cp.publish(frame.data(), frame.size());      // 任意大小，内部自动切块
//
//   // 订阅
//   yymw::ChunkedSubscriber cs(mw, "radar/points",
//       [](uint64_t frame_id, const void* data, std::size_t size) {
//           // data 在回调期间有效；回调返回后即释放
//       });
// =============================================================================

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "yymw/message.h"
#include "yymw/middleware.h"
#include "yymw/publisher.h"
#include "yymw/subscriber.h"

namespace yymw {

namespace chunked {

// 分块协议头。固定 48 字节，小端；跨架构不依赖结构体对齐差异：
// 使用 #pragma pack(1) + static_assert(sizeof == 48)。
#pragma pack(push, 1)
struct Header
{
    uint32_t magic;        // 'Z','C','K','1' = 0x314B435A
    uint16_t version;      // 1
    uint16_t header_size;  // sizeof(Header)
    uint64_t frame_id;     // 帧序号，发布端单调递增
    uint32_t chunk_count;  // 本帧分块总数
    uint32_t chunk_index;  // 当前分块下标 [0, chunk_count)
    uint64_t total_size;   // 整帧字节数
    uint64_t offset;       // 当前分块在整帧中的偏移
    uint32_t payload_size; // 当前分块数据字节数
    uint32_t flags;        // bit0: 最后一个分块
};
#pragma pack(pop)

static_assert(sizeof(Header) == 48, "chunked::Header 必须是 48 字节");

constexpr uint32_t kMagic       = 0x314B435Au;  // "ZCK1"
constexpr uint16_t kVersion     = 1;
constexpr uint32_t kFlagLast    = 1u << 0;

}  // namespace chunked

// ---------------------------------------------------------------------------
// 注意：Options 必须定义在类外（命名空间级）。GCC 不允许在外部类的成员函数
// 默认参数里使用「带默认成员初始化器的内嵌类型」——会报
// "default member initializer required before the end of its enclosing class"。
// ---------------------------------------------------------------------------

struct ChunkPublisherOptions
{
    // 单个分块的数据大小。必须明显小于接收端 zenoh-pico 的
    // Z_FRAG_MAX_SIZE（当前 1 MiB），给 keyexpr/协议头留余量。
    std::size_t chunk_size = 256u << 10;  // 256 KiB
    // 是否在分块之间让出 CPU（高频点云可设 false）
    bool yield_between_chunks = false;
    // 每发送 N 个分块回调一次进度；0 = 关闭
    std::uint32_t progress_every_chunks = 0;
};

struct ChunkSubscriberOptions
{
    // 单帧最长等待时间；超时未收齐则整帧丢弃
    std::uint32_t timeout_ms = 2000;
    // 同时在途（部分收到）的帧数上限
    std::size_t max_inflight_frames = 4;
    // 所有在途帧缓冲总字节上限
    std::size_t max_buffered_bytes = 256ull << 20;  // 256 MiB
    // 单帧最大字节数（安全阀，防止异常头导致巨量分配）
    std::size_t max_frame_bytes = 512ull << 20;     // 512 MiB
    // 每收到 N 个分块回调一次进度；0 = 关闭
    std::uint32_t progress_every_chunks = 0;
    // 或者距上次进度超过 N 毫秒回调一次；0 = 关闭
    std::uint32_t progress_every_ms = 0;
};

/************************************************************************
 * @brief 分块发布者
 *
 * 包装一个普通 Publisher：把任意大小的帧切成 chunk_size 的分块依次发布。
 * 不改变 topic，接收端用 ChunkedSubscriber 解析。
 ************************************************************************/
class ChunkedPublisher
{
public:
    explicit ChunkedPublisher(
        Publisher& pub,
        const ChunkPublisherOptions& opt = ChunkPublisherOptions() )
        : pub_( pub ), opt_( opt )
    {
        if ( opt_.chunk_size < 4096 )
        {
            opt_.chunk_size = 4096;
        }
        // 上限兜底：chunk + 协议头 + keyexpr 必须小于 pico 的
        // Z_FRAG_MAX_SIZE（当前 1 MiB）。留 64 KiB 余量，避免贴边失败。
        if ( opt_.chunk_size > ( 1u << 20 ) - ( 64u << 10 ) )
        {
            opt_.chunk_size = ( 1u << 20 ) - ( 64u << 10 );
        }
        next_frame_id_.store( 1, std::memory_order_relaxed );
    }

    /********************************************************************
     * @brief 发送进度回调（可选）
     *
     * publish() 是阻塞的，大帧期间没有日志会让人误以为卡死。
     * 设置本回调后，每发送 progress_every_chunks 个分块回调一次。
     ********************************************************************/
    using ProgressHandler = std::function<void(
        std::uint64_t frame_id,
        std::uint32_t sent_chunks,
        std::uint32_t total_chunks,
        std::uint64_t sent_bytes,
        std::uint64_t total_size )>;

    void set_progress_handler( ProgressHandler h )
    {
        progress_ = std::move( h );
    }

    /********************************************************************
     * @brief 发布一整帧（任意大小）
     * @return true 表示所有分块都已成功提交给 Publisher
     *
     * 注意：返回 true 只代表本地提交成功，不保证对端一定收齐（best effort）。
     * 接收端收不齐会整帧丢弃并计数。
     ********************************************************************/
    bool publish( const void* data, std::size_t size )
    {
        if ( data == nullptr || size == 0 )
        {
            return false;
        }

        const std::size_t chunk_size = opt_.chunk_size;
        const std::size_t chunk_count =
            ( size + chunk_size - 1 ) / chunk_size;
        if ( chunk_count == 0 || chunk_count > 0xFFFFFFFFull )
        {
            return false;
        }

        // 整帧 -> 分块。frame_id 单调递增，接收端据此区分帧。
        const uint64_t frame_id =
            next_frame_id_.fetch_add( 1, std::memory_order_relaxed );

        const auto* base = static_cast<const uint8_t*>( data );
        for ( std::size_t i = 0; i < chunk_count; ++i )
        {
            const std::size_t offset = i * chunk_size;
            const std::size_t len    = std::min( chunk_size, size - offset );

            const std::size_t total = sizeof( chunked::Header ) + len;
            ShmBuffer buf = pub_.borrow( total );
            if ( !buf.valid() || buf.size() < total )
            {
                ++failed_chunks_;
                return false;
            }

            chunked::Header h{};
            h.magic        = chunked::kMagic;
            h.version      = chunked::kVersion;
            h.header_size  = static_cast<uint16_t>( sizeof( chunked::Header ) );
            h.frame_id     = frame_id;
            h.chunk_count  = static_cast<uint32_t>( chunk_count );
            h.chunk_index  = static_cast<uint32_t>( i );
            h.total_size   = static_cast<uint64_t>( size );
            h.offset       = static_cast<uint64_t>( offset );
            h.payload_size = static_cast<uint32_t>( len );
            h.flags        = ( i + 1 == chunk_count ) ? chunked::kFlagLast : 0u;

            std::memcpy( buf.data(), &h, sizeof( h ) );
            std::memcpy( static_cast<uint8_t*>( buf.data() ) + sizeof( h ),
                         base + offset, len );

            if ( !pub_.publish( std::move( buf ) ) )
            {
                ++failed_chunks_;
                return false;
            }
            ++published_chunks_;

            if ( progress_ && opt_.progress_every_chunks > 0
                 && ( ( i + 1 ) % opt_.progress_every_chunks == 0
                      || i + 1 == chunk_count ) )
            {
                progress_( frame_id,
                           static_cast<std::uint32_t>( i + 1 ),
                           static_cast<std::uint32_t>( chunk_count ),
                           static_cast<std::uint64_t>( offset + len ),
                           static_cast<std::uint64_t>( size ) );
            }

            if ( opt_.yield_between_chunks )
            {
                std::this_thread::yield();
            }
        }

        ++published_frames_;
        published_bytes_.fetch_add( size, std::memory_order_relaxed );
        return true;
    }

    bool publish( const std::string& data )
    {
        return publish( data.data(), data.size() );
    }

    /// 最近一次 publish 使用的 frame_id（用于和接收端 ACK 对齐）
    std::uint64_t last_frame_id() const
    {
        return next_frame_id_.load( std::memory_order_relaxed ) - 1;
    }

    // ---- 统计 ----
    std::uint64_t published_frames() const { return published_frames_.load(); }
    std::uint64_t published_chunks() const { return published_chunks_.load(); }
    std::uint64_t published_bytes()  const { return published_bytes_.load(); }
    std::uint64_t failed_chunks()    const { return failed_chunks_.load(); }
    std::size_t   chunk_size()       const { return opt_.chunk_size; }

private:
    Publisher&             pub_;
    ChunkPublisherOptions  opt_;
    ProgressHandler        progress_;
    std::atomic<uint64_t>  next_frame_id_{ 1 };
    std::atomic<uint64_t>  published_frames_{ 0 };
    std::atomic<uint64_t>  published_chunks_{ 0 };
    std::atomic<uint64_t>  published_bytes_{ 0 };
    std::atomic<uint64_t>  failed_chunks_{ 0 };
};

/************************************************************************
 * @brief 分块订阅者
 *
 * 订阅 topic，把分块消息按 frame_id 重组；收齐后回调完整帧。
 * 不完整/超时/超内存的帧整帧丢弃，并计数。
 ************************************************************************/
class ChunkedSubscriber
{
public:
    // frame_id：发布端单调帧号；data/size：完整一帧，仅在回调期间有效
    using FrameHandler =
        std::function<void( uint64_t frame_id, const void* data, std::size_t size )>;

    /********************************************************************
     * @brief 接收进度回调（可选）
     *
     * 大帧要几十秒才能收齐，期间没有任何回调会让人误判为卡死。
     * 设置后按 progress_every_chunks / progress_every_ms 触发。
     ********************************************************************/
    using ProgressHandler = std::function<void(
        std::uint64_t frame_id,
        std::uint32_t got_chunks,
        std::uint32_t total_chunks,
        std::uint64_t got_bytes,
        std::uint64_t total_size )>;

    void set_progress_handler( ProgressHandler h )
    {
        progress_ = std::move( h );
    }

    ChunkedSubscriber( Middleware& mw,
                       const std::string& topic,
                       FrameHandler handler,
                       const ChunkSubscriberOptions& opt = ChunkSubscriberOptions() )
        : handler_( std::move( handler ) ), opt_( opt )
    {
        sub_ = mw.create_subscriber(
            topic,
            [this]( const Message& msg ) { on_message( msg ); } );
    }

    ~ChunkedSubscriber() { shutdown(); }

    ChunkedSubscriber( const ChunkedSubscriber& )            = delete;
    ChunkedSubscriber& operator=( const ChunkedSubscriber& ) = delete;

    void shutdown()
    {
        if ( sub_ )
        {
            sub_->shutdown();
            sub_.reset();
        }
        std::lock_guard<std::mutex> lk( mutex_ );
        frames_.clear();
        buffered_bytes_ = 0;
    }

    bool is_initialized() const { return sub_ && sub_->is_initialized(); }

    /********************************************************************
     * @brief 主动清理超时帧
     *
     * 接收回调里已经会做机会式清理；如果流量很低、希望及时回收，
     * 可由调用方周期性调用（例如 1s 一次）。
     ********************************************************************/
    void purge_expired()
    {
        std::lock_guard<std::mutex> lk( mutex_ );
        purge_expired_locked( std::chrono::steady_clock::now() );
    }

    // ---- 统计 ----
    std::uint64_t received_frames()      const { return received_frames_.load(); }
    std::uint64_t received_chunks()      const { return received_chunks_.load(); }
    std::uint64_t received_bytes()       const { return received_bytes_.load(); }
    std::uint64_t dropped_frames()       const { return dropped_frames_.load(); }
    std::uint64_t dropped_chunks()       const { return dropped_chunks_.load(); }
    std::uint64_t duplicate_chunks()     const { return duplicate_chunks_.load(); }
    std::uint64_t malformed_chunks()     const { return malformed_chunks_.load(); }
    std::size_t   inflight_frames()      const
    {
        std::lock_guard<std::mutex> lk( mutex_ );
        return frames_.size();
    }

private:
    struct FrameState
    {
        std::vector<uint8_t> buffer;
        std::vector<uint8_t> seen;      // 每块 1 字节标记，简单可靠
        std::uint32_t        got = 0;
        std::uint32_t        chunk_count = 0;
        std::uint64_t        total_size = 0;
        std::uint64_t        received_bytes = 0;
        std::chrono::steady_clock::time_point first_seen;
        std::chrono::steady_clock::time_point last_progress;
    };

    bool should_emit_progress( const FrameState& st,
                              std::chrono::steady_clock::time_point now ) const
    {
        if ( !progress_ )
        {
            return false;
        }
        if ( st.got == 1 )
        {
            return true;
        }
        if ( opt_.progress_every_chunks > 0
             && ( st.got % opt_.progress_every_chunks ) == 0 )
        {
            return true;
        }
        if ( opt_.progress_every_ms > 0
             && now - st.last_progress
                    >= std::chrono::milliseconds( opt_.progress_every_ms ) )
        {
            return true;
        }
        return false;
    }

    void on_message( const Message& msg )
    {
        const auto* raw  = static_cast<const uint8_t*>( msg.data() );
        const auto  size = msg.size();
        if ( raw == nullptr || size < sizeof( chunked::Header ) )
        {
            ++malformed_chunks_;
            return;
        }

        chunked::Header h{};
        std::memcpy( &h, raw, sizeof( h ) );
        if ( h.magic != chunked::kMagic
             || h.version != chunked::kVersion
             || h.header_size != sizeof( chunked::Header )
             || h.chunk_count == 0
             || h.chunk_index >= h.chunk_count
             || h.total_size == 0
             || h.payload_size > size - sizeof( chunked::Header )
             || h.offset > h.total_size
             || h.offset + h.payload_size > h.total_size )
        {
            ++malformed_chunks_;
            return;
        }

        const auto now = std::chrono::steady_clock::now();

        std::vector<uint8_t> completed;   // 收齐后移出，避免持锁回调
        std::uint64_t        frame_id = h.frame_id;

        bool          has_progress    = false;
        std::uint32_t pg_got          = 0;
        std::uint32_t pg_total        = 0;
        std::uint64_t pg_bytes        = 0;
        std::uint64_t pg_total_bytes  = 0;

        {
            std::lock_guard<std::mutex> lk( mutex_ );
            purge_expired_locked( now );

            if ( h.total_size > opt_.max_frame_bytes )
            {
                ++dropped_frames_;
                return;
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
                st.chunk_count = h.chunk_count;
                st.total_size  = h.total_size;
                st.first_seen  = now;
                st.last_progress = now;
                buffered_bytes_ += h.total_size;
                it = frames_.emplace( h.frame_id, std::move( st ) ).first;
            }
            FrameState& st = it->second;

            // 头部一致性检查：同一帧的所有分块必须声明相同的 count/total
            if ( st.chunk_count != h.chunk_count || st.total_size != h.total_size )
            {
                ++malformed_chunks_;
                return;
            }

            ++received_chunks_;

            if ( st.seen[h.chunk_index] != 0 )
            {
                ++duplicate_chunks_;
                return;
            }
            st.seen[h.chunk_index] = 1;
            ++st.got;
            st.received_bytes += h.payload_size;

            std::memcpy( st.buffer.data() + h.offset,
                         raw + sizeof( chunked::Header ),
                         h.payload_size );

            if ( st.got == st.chunk_count )
            {
                completed = std::move( st.buffer );
                buffered_bytes_ -= st.total_size;
                frames_.erase( it );
            }
            else if ( should_emit_progress( st, now ) )
            {
                has_progress   = true;
                pg_got         = st.got;
                pg_total       = st.chunk_count;
                pg_bytes       = st.received_bytes;
                pg_total_bytes = st.total_size;
                st.last_progress = now;
            }
        }

        // 锁外回调，避免用户回调里再调用统计/发布造成死锁
        if ( has_progress )
        {
            progress_( frame_id, pg_got, pg_total, pg_bytes, pg_total_bytes );
        }

        if ( completed.empty() )
        {
            return;  // 未收齐，等后续分块
        }

        ++received_frames_;
        received_bytes_.fetch_add( completed.size(), std::memory_order_relaxed );
        if ( handler_ )
        {
            handler_( frame_id, completed.data(), completed.size() );
        }
    }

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

private:
    std::unique_ptr<Subscriber>   sub_;
    FrameHandler                  handler_;
    ProgressHandler               progress_;
    ChunkSubscriberOptions        opt_;

    mutable std::mutex                       mutex_;
    std::map<uint64_t, FrameState>           frames_;   // 按 frame_id 有序，便于淘汰最旧
    std::size_t                              buffered_bytes_ = 0;

    std::atomic<uint64_t> received_frames_{ 0 };
    std::atomic<uint64_t> received_chunks_{ 0 };
    std::atomic<uint64_t> received_bytes_{ 0 };
    std::atomic<uint64_t> dropped_frames_{ 0 };
    std::atomic<uint64_t> dropped_chunks_{ 0 };
    std::atomic<uint64_t> duplicate_chunks_{ 0 };
    std::atomic<uint64_t> malformed_chunks_{ 0 };
};

}  // namespace yymw
