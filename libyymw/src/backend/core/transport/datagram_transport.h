/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   数据报传输（DESIGN §6.2）：UDP 单播 / 组播 /
 * 广播统一实现。不可靠通道，
 * @file    datagram_transport.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once
// 数据报传输（DESIGN §6.2）：UDP 单播 / 组播 / 广播统一实现。不可靠通道，
// 大帧在传输内部经 DatagramSplitter 切成 ≤MTU 数据报，接收端
// DatagramReassembler 重组；帧身份取数据报头内嵌 src uuid（node_id =
// uuid_hex），无需 HELLO 即可识别。 单播需上层显式登记对端地址（add_peer）——M2
// 由 TCP HELLO 通告 udp 端点获得，M4 发现完善。
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

#include "itransport.h"

#include "../chunker.h"
#include "../node_context.h"

namespace yymw {
namespace core {

class DatagramTransport : public ITransport
{
public:
    enum class Mode
    {
        Udp,        // 单播
        Multicast,  // 组播
        Broadcast,  // 广播
    };

    using FrameSink = std::function<void( const std::string& node_id, Frame& )>;

    DatagramTransport( NodeContext& ctx, Mode mode );
    ~DatagramTransport() override;

    void set_frame_sink( FrameSink s );

    /// 单播/广播：bind 接收端口（port=0 随机，actual 回填）。
    bool open_bind( const std::string& bind_ip,
                    std::uint16_t port,
                    std::uint16_t* actual );
    /// 组播：加入 group 并绑网卡 itf（收发同一 socket）。
    bool open_multicast( std::uint16_t port,
                         const std::string& group,
                         const std::string& itf,
                         std::uint16_t* actual );

    /// 组播/广播发送目标（单播忽略）。
    void set_send_target( const std::string& ip, std::uint16_t port );
    /// 单播：登记/移除对端地址。
    void add_peer( const std::string& node_id,
                   const std::string& ip,
                   std::uint16_t port );
    void remove_peer( const std::string& node_id );

    bool send_to_node( const std::string& node_id,
                       const std::string& bytes ) override;
    TransportKind kind() const override;

    bool is_reliable() const override { return false; }

    void shutdown() override;

    [[nodiscard]] std::uint16_t bound_port() const { return bound_port_; }

    [[nodiscard]] std::uint64_t sent_frames() const
    {
        return sent_frames_.load();
    }

    [[nodiscard]] std::uint64_t recv_frames() const
    {
        return recv_frames_.load();
    }

    [[nodiscard]] std::uint64_t dropped_frames() const
    {
        return reassembler_.dropped_frames();
    }

    [[nodiscard]] std::uint64_t malformed() const
    {
        return reassembler_.malformed();
    }

private:
    void recv_loop();

    NodeContext& ctx_;
    Mode mode_;
    int fd_                   = -1;
    std::uint16_t bound_port_ = 0;
    std::atomic<bool> stop_ { false };
    std::thread recv_thread_;

    FrameSink sink_;
    DatagramSplitter splitter_;
    DatagramReassembler reassembler_;

    struct Addr
    {
        std::string ip;
        std::uint16_t port = 0;
    };

    mutable std::mutex m_;
    std::unordered_map<std::string, Addr> peers_;  // node_id → 地址（单播）
    Addr send_target_;                             // 组播/广播目标

    std::atomic<std::uint64_t> sent_frames_ { 0 };
    std::atomic<std::uint64_t> recv_frames_ { 0 };
};

}  // namespace core
}  // namespace yymw
