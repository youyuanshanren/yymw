/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   数据报分块（DESIGN §5.6）：不可靠通道（UDP/组播/广播）必须把大帧切成
 * @file    chunker.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once
// 数据报分块（DESIGN §5.6）：不可靠通道（UDP/组播/广播）必须把大帧切成
// ≤MTU 的数据报，接收端按 (src, frame_id) 重组。自带超时/内存/chunk_count
// 防御。 与 mw 层的 chunked.h 协议独立：本层在传输内部对"已编码帧"再分片，
// 上层（Router/CoreBackend）无感知。
//
// 数据报线格式（小端）：
//   magic u16 | ver u8 | src uuid[16] | frame_id u32 | index u16 | count u16
//   | payload_len u32 | crc32 u32 | payload
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace yymw {
namespace core {

constexpr std::uint16_t kDgramMagic  = 0x5944;  // "YD"
constexpr std::uint8_t kDgramVersion = 1;
// magic u16(2) + ver u8(1) + src uuid(16) + frame_id u32(4) + index u16(2)
//   + count u16(2) + payload_len u32(4) + crc32 u32(4) = 35
constexpr std::size_t kDgramHeaderSize = 35;

// 发送侧：把一帧字节切成若干数据报（每个 ≤ max_datagram）。
class DatagramSplitter
{
public:
    explicit DatagramSplitter( std::size_t max_datagram = 1400 )
        : max_datagram_( max_datagram > kDgramHeaderSize
                             ? max_datagram
                             : kDgramHeaderSize + 1 )
    {
    }

    std::vector<std::string> split( const std::string& src_uuid_hex,
                                    const std::string& frame_bytes );

    [[nodiscard]] std::uint32_t max_datagram() const
    {
        return static_cast<std::uint32_t>( max_datagram_ );
    }

private:
    std::size_t max_datagram_;
    std::uint32_t next_frame_id_ = 1;
};

// 接收侧：喂入数据报，收齐一帧时回填 out 并返回 true。
class DatagramReassembler
{
public:
    struct Options
    {
        std::uint32_t timeout_ms = 3000;
        std::size_t max_inflight = 64;
        std::size_t max_bytes    = 128ull << 20;  // 128 MiB 在途上限
        std::uint16_t max_chunks = 4096;  // chunk_count 上限（防恶意头）
    };

    DatagramReassembler() = default;

    explicit DatagramReassembler( Options opt )
        : opt_( opt )
    {
    }

    /// 返回 1=成功重组出一帧（out 填充），0=需更多数据，-1=数据报非法/被丢弃。
    int feed( const char* data, std::size_t len, std::string& out );
    /// 清理超时半帧（机会式 + 周期调用）。
    void purge_expired();

    /// 当前在途（部分收到）帧数（供测试/统计）。
    [[nodiscard]] std::size_t inflight() const { return inflight_.size(); }

    /// 最近一次 feed 解析出的发送者 src uuid（hex）；供传输层映射 node_id。
    [[nodiscard]] const std::string& last_src() const { return last_src_; }

    [[nodiscard]] std::uint64_t reassembled() const { return reassembled_; }

    [[nodiscard]] std::uint64_t dropped_frames() const
    {
        return dropped_frames_;
    }

    [[nodiscard]] std::uint64_t duplicate_chunks() const
    {
        return duplicate_chunks_;
    }

    [[nodiscard]] std::uint64_t malformed() const { return malformed_; }

private:
    struct Partial
    {
        std::uint16_t count     = 0;
        std::uint64_t total_len = 0;
        std::uint64_t first_ms  = 0;
        std::uint64_t last_ms   = 0;
        std::vector<std::string> parts;  // 按 index 保存各块 payload
        std::vector<bool> got;
        std::uint32_t received = 0;
    };

    struct Key
    {
        std::string src;
        std::uint32_t frame_id = 0;

        bool operator==( const Key& o ) const
        {
            return src == o.src && frame_id == o.frame_id;
        }
    };

    struct KeyHash
    {
        std::size_t operator()( const Key& k ) const
        {
            return std::hash<std::string>()( k.src )
                   ^ ( static_cast<std::size_t>( k.frame_id ) * 0x9e3779b1u );
        }
    };

    void drop_partial( const Key& k,
                       std::unordered_map<Key, Partial, KeyHash>::iterator it );

    Options opt_;
    std::unordered_map<Key, Partial, KeyHash> inflight_;
    std::string last_src_;  // 最近一次合法数据报的 src uuid(hex)
    std::size_t buffered_bytes_     = 0;
    std::uint64_t reassembled_      = 0;
    std::uint64_t dropped_frames_   = 0;
    std::uint64_t duplicate_chunks_ = 0;
    std::uint64_t malformed_        = 0;
};

}  // namespace core
}  // namespace yymw
