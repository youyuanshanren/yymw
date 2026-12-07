/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   分块发布者
 * @file    chunked.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once

// =============================================================================
// yymw/chunked.h — 大帧分块传输（应用层分片）
//
// 为什么需要这层：
//   zenoh-pico 的接收端重组缓冲由编译期常量 Z_FRAG_MAX_SIZE 决定（默认 4096，
//   本项目已调到 1 MiB）。这个缓冲是「一次性 malloc
//   的连续块」，超限即整条丢弃。 雷达点云单帧可能几 MB ~ 几十
//   MB，靠调大这个值会带来大块连续内存与 malloc
//   失败风险，因此更稳的做法是：发布端把一帧切成多个小消息， 接收端按 frame_id
//   重组。
//
// 两条使用路径（块格式完全相同，接收端无需区分）：
//   1. 显式路径：ChunkedPublisher / ChunkedSubscriber（可自定义 chunk_size、
//      进度回调、在途帧上限等）
//   2. 自动路径：Config.chunked.enabled（默认开）时，Publisher::publish()
//      对超过 chunked.threshold 的拷贝消息自动分块，Subscriber 自动重组，
//      对业务完全透明（解决 zenoh-pico Z_BATCH_UNICAST_SIZE=2048 下
//      大消息拷贝静默丢失的问题）
//
// 设计要点：
//   - 分块大小：显式路径默认 256 KiB；自动路径默认 1400 B（适配 pico 的
//     2048 batch 上限，48 头 + 1400 + zenoh 帧开销 < 2048）
//   - 每个分块消息 = 48 字节定长头 + 分块数据；头部含 offset，支持变长分块
//   - 接收端按 frame_id 维护重组状态，收齐后一次性回调完整连续缓冲
//   - 内存保护：在途帧数上限 + 总缓冲字节上限 + 超时丢弃，避免慢消费者打爆内存
//   - 不完整帧按「整帧丢弃」处理（点云缺块无意义），并计数
//   - 线程安全：接收回调在 zenoh 会话线程，内部用 mutex 保护状态
//   - 纯头文件、C++17 可用（主工程按 C++17 编译）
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
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include "yymw/chunk_reassembler.h"
#include "yymw/message.h"
#include "yymw/middleware.h"
#include "yymw/publisher.h"
#include "yymw/subscriber.h"

namespace yymw {

// ---------------------------------------------------------------------------
// chunked::Header / chunked::is_chunk_header / ChunkReassembler 定义于
// chunk_reassembler.h（本头文件与 subscriber.h 共享，避免循环包含）
// ---------------------------------------------------------------------------

struct ChunkPublisherOptions
{
    // 单个分块的数据大小。显式路径默认 256 KiB（接收端 Z_FRAG_MAX_SIZE
    // 当前 1 MiB，留足协议开销余量）；自动路径使用 Config.chunked.chunk_size
    // （默认 1400，适配 pico 的 2048 batch 上限）。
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
    std::size_t max_frame_bytes = 512ull << 20;  // 512 MiB
    // 每收到 N 个分块回调一次进度（帧内累计块数）；0 = 关闭
    std::uint32_t progress_every_chunks = 0;
    // 或距上次进度超过 N 毫秒回调一次；0 = 关闭
    std::uint32_t progress_every_ms = 0;
};

/************************************************************************
 * @brief   分块发布者
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 包装一个普通 Publisher：把任意大小的帧切成 chunk_size 的分块依次发布。
 * 不改变 topic，接收端用 ChunkedSubscriber 解析（或依赖 mw 自动重组）。
 ************************************************************************/
class ChunkedPublisher
{
public:
    /************************************************************************
     * @brief   构造分块发布者并包装指定的 Publisher
     * @param   pub 被包装的普通 Publisher
     * @param   opt 分块发布配置选项
     * **********************************************************************
     * @remarks
     * 会将 chunk_size 限制在 64 B 至 (1 MiB - 64 KiB) 之间，并将帧号初始化为 1
     ************************************************************************/
    explicit ChunkedPublisher(
        Publisher& pub,
        const ChunkPublisherOptions& opt = ChunkPublisherOptions() )
        : pub_( pub )
        , opt_( opt )
    {
        // 下限放宽到 64 B：pico 的 Z_BATCH_UNICAST_SIZE=2048 下，分块必须
        // 足够小（48 头 + chunk + zenoh 帧开销 < 2048）才能单条 put 可靠发出；
        // 旧实现强制抬到 4096 反而导致 pico→pico 整帧丢失。
        if ( opt_.chunk_size < 64 )
        {
            opt_.chunk_size = 64;
        }
        // 上限兜底：chunk + 协议头 + keyexpr 必须小于接收端 zenoh-pico 的
        // Z_FRAG_MAX_SIZE（当前 1 MiB）。留 64 KiB 余量，避免贴边失败。
        if ( opt_.chunk_size > ( 1u << 20 ) - ( 64u << 10 ) )
        {
            opt_.chunk_size = ( 1u << 20 ) - ( 64u << 10 );
        }
        next_frame_id_.store( 1, std::memory_order_relaxed );
    }

    /************************************************************************
     * @brief   发送进度回调（可选）
     * @date    2026-12-07
     * **********************************************************************
     * @remarks
     * publish() 是阻塞的，大帧期间没有日志会让人误以为卡死。
     * 设置本回调后，每发送 progress_every_chunks 个分块回调一次。
     ************************************************************************/
    using ProgressHandler = std::function<void( std::uint64_t frame_id,
                                                std::uint32_t sent_chunks,
                                                std::uint32_t total_chunks,
                                                std::uint64_t sent_bytes,
                                                std::uint64_t total_size )>;

    /************************************************************************
     * @brief   设置发送进度回调函数
     * @param   h 进度回调函数
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void set_progress_handler( ProgressHandler h )
    {
        progress_ = std::move( h );
    }

    /************************************************************************
     * @brief   发布一整帧（任意大小），内部按 chunk_size 分块
     * @param   data 待发布数据指针
     * @param   size 数据字节数
     * @return  所有分块是否都已成功提交给 Publisher（true
     * 表示全部提交成功；false 表示失败）
     * **********************************************************************
     * @remarks
     * 已是分块头的消息不再二次分块，直接透传给 Publisher
     * 返回 true 只代表本地提交成功，不保证对端一定收齐（best effort）
     * 接收端收不齐会整帧丢弃并计数
     * 每发送 progress_every_chunks 个分块触发一次进度回调
     ************************************************************************/
    bool publish( const void* data, std::size_t size )
    {
        if ( data == nullptr || size == 0 )
        {
            return false;
        }

        // 已是分块头的消息不再二次分块（避免嵌套）
        if ( chunked::is_chunk_header( data, size ) )
        {
            return pub_.publish( data, size );
        }

        const std::size_t chunk_size  = opt_.chunk_size;
        const std::size_t chunk_count = ( size + chunk_size - 1 ) / chunk_size;
        if ( chunk_count == 0 || chunk_count > 0xFFFFFFFFull )
        {
            return false;
        }

        // 整帧 -> 分块。frame_id 单调递增，接收端据此区分帧。
        const uint64_t frame_id =
            next_frame_id_.fetch_add( 1, std::memory_order_relaxed ) + 1;

        const auto* base = static_cast<const uint8_t*>( data );
        for ( std::size_t i = 0; i < chunk_count; ++i )
        {
            const std::size_t offset = i * chunk_size;
            const std::size_t len    = std::min( chunk_size, size - offset );

            const std::size_t total = sizeof( chunked::Header ) + len;
            ShmBuffer buf           = pub_.borrow( total );
            if ( !buf.valid() || buf.size() < total )
            {
                ++failed_chunks_;
                return false;
            }

            chunked::Header h {};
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
                         base + offset,
                         len );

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

    /************************************************************************
     * @brief   发布一整个字符串帧
     * @param   data 待发布的字符串数据
     * @return  所有分块是否都已成功提交给 Publisher（true 表示成功；false
     * 表示失败）
     * **********************************************************************
     * @remarks
     ************************************************************************/
    bool publish( const std::string& data )
    {
        return publish( data.data(), data.size() );
    }

    /************************************************************************
     * @brief   获取最近一次 publish 使用的 frame_id
     * @return  最近一次发布使用的帧号
     * **********************************************************************
     * @remarks
     * 用于和接收端 ACK 对齐
     ************************************************************************/
    std::uint64_t last_frame_id() const
    {
        return next_frame_id_.load( std::memory_order_relaxed ) - 1;
    }

    // ---- 统计 ----

    /************************************************************************
     * @brief   获取已成功发布的完整帧数
     * @return  已发布的帧数量
     * **********************************************************************
     * @remarks
     ************************************************************************/
    std::uint64_t published_frames() const { return published_frames_; }

    /************************************************************************
     * @brief   获取已发布的分块数
     * @return  已发布的分块数量
     * **********************************************************************
     * @remarks
     ************************************************************************/
    std::uint64_t published_chunks() const { return published_chunks_; }

    /************************************************************************
     * @brief   获取已发布的字节总数
     * @return  已发布的字节总数
     * **********************************************************************
     * @remarks
     ************************************************************************/
    std::uint64_t published_bytes() const { return published_bytes_.load(); }

    /************************************************************************
     * @brief   获取发布失败的分块数
     * @return  发布失败的分块数量
     * **********************************************************************
     * @remarks
     ************************************************************************/
    std::uint64_t failed_chunks() const { return failed_chunks_; }

    /************************************************************************
     * @brief   获取当前分块大小
     * @return  当前分块大小（字节）
     * **********************************************************************
     * @remarks
     ************************************************************************/
    std::size_t chunk_size() const { return opt_.chunk_size; }

private:
    Publisher& pub_;
    ChunkPublisherOptions opt_;
    ProgressHandler progress_;
    std::atomic<uint64_t> next_frame_id_ { 1 };
    std::atomic<uint64_t> published_frames_ { 0 };
    std::atomic<uint64_t> published_chunks_ { 0 };
    std::atomic<uint64_t> published_bytes_ { 0 };
    std::atomic<uint64_t> failed_chunks_ { 0 };
};

/************************************************************************
 * @brief   分块订阅者（显式路径）
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 订阅 topic，把分块消息按 frame_id 重组；收齐后回调完整帧。
 * 不完整/超时/超内存的帧整帧丢弃，并计数。
 * 兼容说明：mw 自动重组开启时（Config.chunked.enabled，默认开），
 * 本类收到的已是重组后的完整帧（无块头），直接透传给 handler
 * （frame_id 保留）；自动重组关闭时本类自行重组分块。
 * 两种模式下业务代码都不用改。
 ************************************************************************/
class ChunkedSubscriber
{
public:
    // frame_id：发布端单调帧号；data/size：完整一帧，仅在回调期间有效
    using FrameHandler = std::function<
        void( uint64_t frame_id, const void* data, std::size_t size )>;

    /************************************************************************
     * @brief   接收进度回调（可选）
     * @date    2026-12-07
     * **********************************************************************
     * @remarks
     * 大帧要几十秒才能收齐，期间没有任何回调会让人误判为卡死。
     * 设置后按 progress_every_chunks 触发（累计分块计数）。
     ************************************************************************/
    using ProgressHandler = std::function<void( uint64_t frame_id,
                                                uint32_t got_chunks,
                                                uint32_t total_chunks,
                                                uint64_t got_bytes,
                                                uint64_t total_size )>;

    /************************************************************************
     * @brief   设置接收进度回调函数
     * @param   h 进度回调函数
     * **********************************************************************
     * @remarks
     ************************************************************************/
    void set_progress_handler( ProgressHandler h )
    {
        progress_ = std::move( h );
    }

    /************************************************************************
     * @brief   构造分块订阅者并订阅指定 topic
     * @param   mw 中间件实例
     * @param   topic 订阅的 topic 名称
     * @param   handler 完整帧接收回调函数
     * @param   opt 分块订阅配置选项
     * **********************************************************************
     * @remarks
     * 自动重组开启时收到的是已重组的完整帧，直接透传给 handler
     * 关闭时由内部重组机自行重组分块
     * 两种模式下业务代码无需改动
     ************************************************************************/
    ChunkedSubscriber(
        Middleware& mw,
        const std::string& topic,
        FrameHandler handler,
        const ChunkSubscriberOptions& opt = ChunkSubscriberOptions() )
        : handler_( std::move( handler ) )
        , opt_( opt )
        , reassembler_( reassembler_options( opt ) )
    {
        reassembler_.set_handler(
            [ this ]( uint64_t frame_id,
                      const void* data,
                      std::size_t size,
                      const std::string& )
            {
                if ( handler_ )
                {
                    handler_( frame_id, data, size );
                }
            } );
        reassembler_.set_progress_handler(
            [ this ]( uint64_t frame_id,
                      uint32_t got,
                      uint32_t total,
                      uint64_t bytes,
                      uint64_t total_bytes )
            {
                if ( progress_ )
                {
                    progress_( frame_id, got, total, bytes, total_bytes );
                }
            } );
        sub_ = mw.create_subscriber(
            topic, [ this ]( const Message& msg ) { on_message( msg ); } );
    }

    /************************************************************************
     * @brief   析构分块订阅者并关闭订阅
     * **********************************************************************
     * @remarks
     ************************************************************************/
    ~ChunkedSubscriber() { shutdown(); }

    /************************************************************************
     * @brief   禁用拷贝构造
     * **********************************************************************
     * @remarks
     ************************************************************************/
    ChunkedSubscriber( const ChunkedSubscriber& )            = delete;
    ChunkedSubscriber& operator=( const ChunkedSubscriber& ) = delete;

    /************************************************************************
     * @brief   禁用移动构造
     * **********************************************************************
     * @remarks
     ************************************************************************/
    ChunkedSubscriber( ChunkedSubscriber&& )            = delete;
    ChunkedSubscriber& operator=( ChunkedSubscriber&& ) = delete;

    /************************************************************************
     * @brief   关闭订阅并释放 Subscriber 资源
     * **********************************************************************
     * @remarks
     * 可重复调用，内部通过判空保证幂等
     ************************************************************************/
    void shutdown()
    {
        if ( sub_ )
        {
            sub_->shutdown();
            sub_.reset();
        }
    }

    /************************************************************************
     * @brief   判断订阅是否已初始化
     * @return  订阅是否已初始化（true 表示已初始化；false 表示未初始化）
     * **********************************************************************
     * @remarks
     ************************************************************************/
    bool is_initialized() const { return sub_ && sub_->is_initialized(); }

    /************************************************************************
     * @brief   主动清理超时帧
     * **********************************************************************
     * @remarks
     * 接收回调里已做机会式清理；流量很低时可周期性调用（例如 1s
     * 一次）以及时回收
     ************************************************************************/
    void purge_expired() { reassembler_.purge_expired(); }

    // ---- 统计 ----

    /************************************************************************
     * @brief   获取已重组接收的完整帧数
     * @return  已接收的完整帧数量
     * **********************************************************************
     * @remarks
     ************************************************************************/
    std::uint64_t received_frames() const
    {
        return reassembler_.received_frames();
    }

    /************************************************************************
     * @brief   获取已接收的分块数
     * @return  已接收的分块数量
     * **********************************************************************
     * @remarks
     ************************************************************************/
    std::uint64_t received_chunks() const
    {
        return reassembler_.received_chunks();
    }

    /************************************************************************
     * @brief   获取已接收帧的字节总数
     * @return  已接收帧的总字节数
     * **********************************************************************
     * @remarks
     ************************************************************************/
    std::uint64_t received_bytes() const
    {
        return reassembler_.received_bytes();
    }

    /************************************************************************
     * @brief   获取被丢弃的帧数
     * @return  被丢弃的帧数量
     * **********************************************************************
     * @remarks
     ************************************************************************/
    std::uint64_t dropped_frames() const
    {
        return reassembler_.dropped_frames();
    }

    /************************************************************************
     * @brief   获取被丢弃的分块数
     * @return  被丢弃的分块数量
     * **********************************************************************
     * @remarks
     ************************************************************************/
    std::uint64_t dropped_chunks() const
    {
        return reassembler_.dropped_chunks();
    }

    /************************************************************************
     * @brief   获取重复分块数
     * @return  检测到的重复分块数量
     * **********************************************************************
     * @remarks
     ************************************************************************/
    std::uint64_t duplicate_chunks() const
    {
        return reassembler_.duplicate_chunks();
    }

    /************************************************************************
     * @brief   获取格式错误的分块数
     * @return  头部信息不一致的分块数量
     * **********************************************************************
     * @remarks
     ************************************************************************/
    std::uint64_t malformed_chunks() const
    {
        return reassembler_.malformed_chunks();
    }

    /************************************************************************
     * @brief   获取当前在途（尚未收齐）的帧数
     * @return  当前在途帧数量
     * **********************************************************************
     * @remarks
     ************************************************************************/
    std::size_t inflight_frames() const
    {
        return reassembler_.inflight_frames();
    }

private:
    /************************************************************************
     * @brief   处理收到的一条消息，进行重组或直接回调
     * @param   msg 收到的消息
     * **********************************************************************
     * @remarks
     * 非分块消息（含自动重组后的完整帧）直接回调 handler，frame_id 传 0
     * 分块消息交给内部重组机 feed 处理
     ************************************************************************/
    void on_message( const Message& msg )
    {
        const auto* raw = static_cast<const uint8_t*>( msg.data() );
        const auto size = msg.size();

        // 自动重组开启时（默认），mw 层已把块重组为完整帧透传到这里；
        // 非块消息（完整帧 / 普通小消息）直接回调。
        if ( raw == nullptr || size < sizeof( chunked::Header )
             || !chunked::is_chunk_header( raw, size ) )
        {
            if ( handler_ )
            {
                handler_( 0, raw, size );
            }
            return;
        }

        // 显式路径（自动重组关闭时）：自行重组；进度与完成回调由重组机内部触发
        reassembler_.feed( raw, size, msg.sender() );
    }

    /************************************************************************
     * @brief   将订阅配置转换为重组机配置
     * @param   o 分块订阅配置选项
     * @return  对应的 ChunkReassembler 配置选项
     * **********************************************************************
     * @remarks
     ************************************************************************/
    static ChunkReassembler::Options reassembler_options(
        const ChunkSubscriberOptions& o )
    {
        ChunkReassembler::Options r;
        r.timeout_ms            = o.timeout_ms;
        r.max_inflight_frames   = o.max_inflight_frames;
        r.max_buffered_bytes    = o.max_buffered_bytes;
        r.max_frame_bytes       = o.max_frame_bytes;
        r.progress_every_chunks = o.progress_every_chunks;
        r.progress_every_ms     = o.progress_every_ms;
        return r;
    }

private:
    std::unique_ptr<Subscriber> sub_;
    FrameHandler handler_;
    ProgressHandler progress_;
    ChunkSubscriberOptions opt_;
    ChunkReassembler reassembler_;
};

}  // namespace yymw
