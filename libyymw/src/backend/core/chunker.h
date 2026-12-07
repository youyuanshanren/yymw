/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   数据报分块（DESIGN §5.6）：不可靠通道（UDP/组播/广播）把大帧切成
 * 不超过 MTU 的数据报，接收端按 (src, frame_id) 重组
 * @file    chunker.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 自带超时/内存/chunk_count 防御。与 mw 层的 chunked.h 协议独立：
 * 本层在传输内部对"已编码帧"再分片，上层（Router/CoreBackend）无感知。
 * 数据报线格式（小端）：
 *   magic u16 | ver u8 | src uuid[16] | frame_id u32 | index u16 | count u16
 *   | payload_len u32 | crc32 u32 | payload
 ************************************************************************/

#pragma once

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

/************************************************************************
 * @brief   数据报发送端：把一帧字节切成若干数据报
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 每个数据报不超过 max_datagram 字节
 ************************************************************************/
class DatagramSplitter
{
public:
    /************************************************************************
     * @brief   构造数据报切分器
     * @param   max_datagram 单个数据报的最大字节数，默认 1400
     * **********************************************************************
     * @remarks
     * 不大于数据报头大小时自动抬高到 kDgramHeaderSize + 1
     ************************************************************************/
    explicit DatagramSplitter( std::size_t max_datagram = 1400 )
        : max_datagram_( max_datagram > kDgramHeaderSize
                             ? max_datagram
                             : kDgramHeaderSize + 1 )
    {
    }

    /************************************************************************
     * @brief   把一帧字节切分为若干数据报
     * @param   src_uuid_hex 发送者 UUID 的十六进制字符串
     * @param   frame_bytes 完整帧字节序列
     * @return  返回按序发送的数据报列表
     * **********************************************************************
     * @remarks
     ************************************************************************/
    std::vector<std::string> split( const std::string& src_uuid_hex,
                                    const std::string& frame_bytes );

    /************************************************************************
     * @brief   获取单个数据报的最大字节数
     * @return  返回最大字节数配置值
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] std::uint32_t max_datagram() const
    {
        return static_cast<std::uint32_t>( max_datagram_ );
    }

private:
    std::size_t max_datagram_;
    std::uint32_t next_frame_id_ = 1;
};

/************************************************************************
 * @brief   数据报接收端：喂入数据报，收齐一帧后重组还原
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 按 (src, frame_id) 聚合分片，自带超时、内存与 chunk_count 上限防御
 ************************************************************************/
class DatagramReassembler
{
public:
    /************************************************************************
     * @brief   重组器配置项
     * @date    2026-12-07
     * **********************************************************************
     * @remarks
     ************************************************************************/
    struct Options
    {
        std::uint32_t timeout_ms = 3000;
        std::size_t max_inflight = 64;
        std::size_t max_bytes    = 128ull << 20;  // 128 MiB 在途上限
        std::uint16_t max_chunks = 4096;  // chunk_count 上限（防恶意头）
    };

    /************************************************************************
     * @brief   构造数据报重组器，使用默认配置
     * **********************************************************************
     * @remarks
     ************************************************************************/
    DatagramReassembler() = default;

    /************************************************************************
     * @brief   构造数据报重组器
     * @param   opt 重组配置项
     * **********************************************************************
     * @remarks
     ************************************************************************/
    explicit DatagramReassembler( Options opt )
        : opt_( opt )
    {
    }

    /************************************************************************
     * @brief   喂入一个数据报，参与帧重组
     * @param   data 数据报数据指针
     * @param   len 数据报字节长度
     * @param   out 成功重组出一帧时回填的完整帧字节
     * @return  1 表示成功重组出一帧（out 已填充）；0 表示需要更多数据；-1 表示数据报非法或已被丢弃
     * **********************************************************************
     * @remarks
     ************************************************************************/
    int feed( const char* data, std::size_t len, std::string& out );

    /************************************************************************
     * @brief   清理超时的未完成帧
     * **********************************************************************
     * @remarks
     * 机会式触发，也可周期性调用
     ************************************************************************/
    void purge_expired();

    /************************************************************************
     * @brief   获取当前在途（部分收到）的帧数
     * @return  返回在途帧数
     * **********************************************************************
     * @remarks
     * 供测试与统计使用
     ************************************************************************/
    [[nodiscard]] std::size_t inflight() const { return inflight_.size(); }

    /************************************************************************
     * @brief   获取最近一次 feed 解析出的发送者 UUID（hex）
     * @return  返回发送者 UUID 十六进制字符串的常量引用
     * **********************************************************************
     * @remarks
     * 供传输层映射 node_id
     ************************************************************************/
    [[nodiscard]] const std::string& last_src() const { return last_src_; }

    /************************************************************************
     * @brief   获取累计成功重组的帧数
     * @return  返回累计帧数
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] std::uint64_t reassembled() const { return reassembled_; }

    /************************************************************************
     * @brief   获取累计丢弃的帧数
     * @return  返回累计帧数
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] std::uint64_t dropped_frames() const
    {
        return dropped_frames_;
    }

    /************************************************************************
     * @brief   获取累计收到的重复分片数
     * @return  返回累计分片数
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] std::uint64_t duplicate_chunks() const
    {
        return duplicate_chunks_;
    }

    /************************************************************************
     * @brief   获取累计非法数据报数
     * @return  返回累计数据报数
     * **********************************************************************
     * @remarks
     ************************************************************************/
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

    /************************************************************************
     * @brief   丢弃指定帧的在途分片
     * @param   k 帧标识（发送者与帧号）
     * @param   it 指向待丢弃在途帧的迭代器
     * **********************************************************************
     * @remarks
     ************************************************************************/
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
