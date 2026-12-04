#pragma once
// =============================================================================
// 自动发现与组网（DESIGN §9.1）。
//
// UDP beacon 通道：每个节点周期性在组播组（可选）+ 静态单播 peer 列表上通告
// 自身信息（uuid/host_id/控制面 TCP 端点/能力位/metadata）。收端维护带租约的节点
// 表：新发现 → on_discovered（上层据此发起 TCP 连接握手）；超过 lease_ms 未再见
// → on_lost(lease_timeout)。双向确认：先发现对方的一方不停止发 beacon（§13.4）。
//
// 仅用 BSD datagram socket（PAL）；Windows 本轮不实现。命名一律 yymw。
// =============================================================================
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "node_context.h"

namespace yymw {
namespace core {

/// 发现到的对端节点（beacon 载荷 + 来源地址）。
struct DiscoveredNode
{
    std::string uuid_hex;
    std::string name;
    std::string host_id;
    std::string ctrl_ip;   // beacon 来源 IP（发起 TCP 连接的目标）
    std::uint16_t ctrl_port = 0;  // 对端 TCP 控制面监听端口
    std::uint16_t udp_port = 0;   // 对端 UDP 数据报端口
    std::uint32_t caps = 0;
    std::uint64_t last_seen_ms = 0;
    std::string metadata;
};

struct DiscoveryOptions
{
    bool enabled = false;
    std::string mcast_group = "239.255.42.1";
    std::uint16_t mcast_port = 7400;
    std::uint32_t beacon_ms = 500;
    std::uint32_t lease_ms = 2000;
    std::string iface;                 // 组播绑定的本机网卡 IP（可空）
    std::vector<std::string> unicast_peers;  // "ip:port" 静态兜底（组播不可用链路）
};

class DiscoveryManager
{
public:
    using DiscoveredCb = std::function<void(const DiscoveredNode&)>;
    using LostCb = std::function<void(const std::string& uuid_hex, const std::string& reason)>;

    explicit DiscoveryManager(NodeContext& ctx);
    ~DiscoveryManager();

    DiscoveryManager(const DiscoveryManager&) = delete;
    DiscoveryManager& operator=(const DiscoveryManager&) = delete;

    void set_callbacks(DiscoveredCb on_disc, LostCb on_lost)
    {
        on_disc_ = std::move(on_disc);
        on_lost_ = std::move(on_lost);
    }

    /// 更新本节点通告的 metadata（下一 beacon 生效）。DESIGN §11 update_discovery_metadata。
    void set_self_metadata(std::string m)
    {
        std::lock_guard<std::mutex> lk(meta_m_);
        self_meta_ = std::move(m);
    }

    /// 打开 socket 并启动发送/接收线程。opt.enabled=false 或 socket 失败 → 返回 false。
    bool start(const DiscoveryOptions& opt);
    /// 停止（发一条 leave beacon，join 线程）。
    void stop();

    [[nodiscard]] bool running() const { return run_.load(); }

    /// 当前节点表快照（排除自身）。
    std::vector<DiscoveredNode> snapshot();

    // ---- beacon 编解码（显式小端，独立于数据帧；magic "YMD"）----
    static std::string encode_beacon(const std::string& uuid_hex, const std::string& name,
                                     const std::string& host_id, std::uint16_t ctrl_port,
                                     std::uint16_t udp_port, std::uint32_t caps,
                                     const std::string& metadata, bool leave);
    struct Beacon
    {
        std::string uuid_hex;
        std::string name;
        std::string host_id;
        std::uint16_t ctrl_port = 0;
        std::uint16_t udp_port = 0;
        std::uint32_t caps = 0;
        bool leave = false;
        std::string metadata;
    };
    static bool decode_beacon(const char* data, std::size_t len, Beacon& out);

private:
    void send_loop();
    void recv_loop();
    void handle_beacon(const Beacon& b, const std::string& from_ip);

    NodeContext& ctx_;
    DiscoveryOptions opt_;
    int fd_ = -1;
    std::uint16_t bound_port_ = 0;

    std::atomic<bool> run_{false};
    std::thread send_th_, recv_th_;

    DiscoveredCb on_disc_;
    LostCb on_lost_;

    std::mutex meta_m_;
    std::string self_meta_;

    std::mutex tbl_m_;
    std::unordered_map<std::string, DiscoveredNode> table_;  // uuid_hex → node
};

}  // namespace core
}  // namespace yymw
