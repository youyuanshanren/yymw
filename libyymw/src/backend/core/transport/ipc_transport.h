/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   IPC 传输（DESIGN §6.2）：AF_UNIX
 * 数据报，同机进程间低开销通道。帧经数据报
 * @file    ipc_transport.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once
// IPC 传输（DESIGN §6.2）：AF_UNIX 数据报，同机进程间低开销通道。帧经数据报
// 分块器切 ≤MTU 后发送，接收端重组；身份取数据报头 src
// uuid（node_id=uuid_hex）。 对端以 socket 路径寻址，由上层登记（add_peer）。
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

class IpcTransport : public ITransport
{
public:
    using FrameSink = std::function<void( const std::string& node_id, Frame& )>;

    explicit IpcTransport( NodeContext& ctx );
    ~IpcTransport() override;

    void set_frame_sink( FrameSink s );

    /// 绑定到指定路径（空=系统自动分配临时路径，回填 bound_path）。
    bool open( const std::string& path, std::string* bound_path );

    void add_peer( const std::string& node_id, const std::string& path );
    void remove_peer( const std::string& node_id );
    [[nodiscard]] std::string bound_path() const;

    bool send_to_node( const std::string& node_id,
                       const std::string& bytes ) override;

    TransportKind kind() const override { return TransportKind::Ipc; }

    // AF_UNIX 本机数据报不丢包；对端接收缓冲满时 sendto 报错，按发送失败处理
    // （上层计丢帧/回退 TCP），因此视为可靠通道。
    bool is_reliable() const override { return true; }

    void shutdown() override;

    [[nodiscard]] std::uint64_t sent_frames() const
    {
        return sent_frames_.load();
    }

    [[nodiscard]] std::uint64_t recv_frames() const
    {
        return recv_frames_.load();
    }

private:
    void recv_loop();

    NodeContext& ctx_;
    int fd_ = -1;
    std::string bound_path_;
    mutable std::mutex path_m_;
    std::atomic<bool> stop_ { false };
    std::thread recv_thread_;

    FrameSink sink_;
    DatagramSplitter splitter_;
    DatagramReassembler reassembler_;

    mutable std::mutex m_;
    std::unordered_map<std::string, std::string> peers_;  // node_id → 路径

    std::atomic<std::uint64_t> sent_frames_ { 0 };
    std::atomic<std::uint64_t> recv_frames_ { 0 };
};

}  // namespace core
}  // namespace yymw
