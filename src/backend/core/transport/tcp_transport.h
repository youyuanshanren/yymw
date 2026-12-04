#pragma once
// TCP 传输（DESIGN §6.2）：server/client 网格连接，握手交换节点身份，
// 每连接一个读线程（先消费本地累积缓冲，§13.5），写侧按连接加锁 send_all。
// 身份解析/去重在传输层内部完成，上层只见 node_id。
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "../node_context.h"
#include "itransport.h"

namespace yymw {
namespace core {

class TcpTransport : public ITransport
{
public:
    using FrameSink = std::function<void(const std::string& node_id, Frame&)>;
    // name：对端 HELLO 通告的节点名（ACL 节点维度校验用；outbound 未握手时为空）
    using PeerUp =
        std::function<void(const std::string& node_id, const std::string& name,
                           const std::string& host_id, std::uint32_t caps,
                           const std::string& endpoint, const std::string& remote_ip,
                           const std::string& udp_endpoint, const std::string& ipc_endpoint)>;
    using PeerDown = std::function<void(const std::string& node_id)>;

    explicit TcpTransport(NodeContext& ctx);
    ~TcpTransport() override;

    void set_handlers(FrameSink sink, PeerUp up, PeerDown down);

    bool start_listen(const std::string& bind_ip, std::uint16_t port, std::uint16_t* actual);
    /// 异步连接目标（带后台重试），非阻塞返回。
    void connect(const std::string& ip, std::uint16_t port);
    [[nodiscard]] std::vector<std::string> connected_nodes() const;

    bool send_to_node(const std::string& node_id, const std::string& bytes) override;
    TransportKind kind() const override { return TransportKind::Tcp; }
    bool is_reliable() const override { return true; }
    void shutdown() override;

    /// 主动断开与指定节点的连接（ACL 连接层拒绝，DESIGN §12）。
    void close_node(const std::string& node_id);

    [[nodiscard]] std::uint64_t sent_frames() const { return tcp_sent_.load(); }
    [[nodiscard]] std::uint64_t recv_frames() const { return tcp_recv_.load(); }
    [[nodiscard]] std::uint16_t listen_port() const { return listen_port_; }

private:
    struct Peer
    {
        int fd = -1;
        std::mutex send_m;
        std::string node_id;
        std::string name;       // 对端节点名（HELLO 通告）
        std::string host_id;
        std::string remote_ip;  // 该连接的对端 IP（用于 UDP 通告端点兜底解析）
        std::string udp_endpoint;  // 对端 HELLO 通告的 UDP 端点（"udp/ip:port"）
        std::string ipc_endpoint;  // 对端 HELLO 通告的 UDS 端点（"ipc/<路径>"）
        std::uint32_t caps = 0;
        bool hello_sent = false;
        std::atomic<bool> alive{false};
        bool counted = false;  // 是否已登记到 node 映射（避免重复 on_peer_up）
    };

    void accept_loop();
    void reader_loop(std::shared_ptr<Peer> p);
    bool send_frame(std::shared_ptr<Peer>& p, const Frame& f);
    void on_established(std::shared_ptr<Peer> p);
    void drop_peer(const std::shared_ptr<Peer>& p);
    void add_thread(std::thread t);

    NodeContext& ctx_;
    std::atomic<bool> stop_{false};

    int listen_fd_ = -1;
    std::thread accept_thread_;
    std::uint16_t listen_port_ = 0;

    std::atomic<std::uint64_t> tcp_sent_{0};
    std::atomic<std::uint64_t> tcp_recv_{0};

    mutable std::mutex peers_m_;
    std::unordered_map<std::string, std::shared_ptr<Peer>> by_node_;
    std::vector<std::shared_ptr<Peer>> all_peers_;

    // 后台线程（accept / reader / connect）集中持有并 join（DESIGN §13.1）
    std::mutex threads_m_;
    std::vector<std::thread> threads_;

    FrameSink sink_;
    PeerUp up_;
    PeerDown down_;
};

}  // namespace core
}  // namespace yymw
