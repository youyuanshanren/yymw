#include "discovery_manager.h"

#include <cstring>
#include <vector>

#include "../../pal/pal_socket.h"
#include "../../pal/pal_time.h"
#include "common.h"

namespace yymw {
namespace core {
namespace {

// beacon magic "YMD" + version + kind。显式小端序列化（禁止裸结构体上线）。
constexpr std::uint8_t kBeaconMagic[3] = {'Y', 'M', 'D'};
constexpr std::uint8_t kBeaconVersion = 1;

void put_u8(std::string& s, std::uint8_t v) { s.push_back(static_cast<char>(v)); }
void put_str(std::string& s, const std::string& v)
{
    put_u16le(s, static_cast<std::uint16_t>(v.size()));
    s.append(v);
}

bool is_multicast_group(const std::string& g)
{
    // 224.0.0.0 ~ 239.255.255.255
    int a = 0, b = 0, c = 0, d = 0;
    if (std::sscanf(g.c_str(), "%d.%d.%d.%d", &a, &b, &c, &d) != 4) {
        return false;
    }
    return a >= 224 && a <= 239;
}

}  // namespace

DiscoveryManager::DiscoveryManager(NodeContext& ctx)
    : ctx_(ctx)
{
}

DiscoveryManager::~DiscoveryManager()
{
    stop();
}

std::string DiscoveryManager::encode_beacon(const std::string& uuid_hex, const std::string& name,
                                            const std::string& host_id, std::uint16_t ctrl_port,
                                            std::uint16_t udp_port, std::uint32_t caps,
                                            const std::string& metadata, bool leave)
{
    std::string s;
    s.append(reinterpret_cast<const char*>(kBeaconMagic), 3);
    put_u8(s, kBeaconVersion);
    put_u8(s, leave ? 1 : 0);
    put_str(s, uuid_hex);
    put_str(s, name);
    put_str(s, host_id);
    put_u16le(s, ctrl_port);
    put_u16le(s, udp_port);
    put_u32le(s, caps);
    put_str(s, metadata);
    return s;
}

bool DiscoveryManager::decode_beacon(const char* data, std::size_t len, Beacon& out)
{
    if (len < 5 || std::memcmp(data, kBeaconMagic, 3) != 0) {
        return false;
    }
    std::size_t o = 3;
    if (static_cast<std::uint8_t>(data[o]) != kBeaconVersion) {
        return false;  // 版本不符，忽略
    }
    o += 1;
    out.leave = (static_cast<std::uint8_t>(data[o]) == 1);
    o += 1;
    auto rd_str = [&](std::string& dst) -> bool {
        if (o + 2 > len) {
            return false;
        }
        std::uint16_t n = get_u16le(data + o);
        o += 2;
        if (o + n > len) {
            return false;
        }
        dst.assign(data + o, n);
        o += n;
        return true;
    };
    if (!rd_str(out.uuid_hex) || !rd_str(out.name) || !rd_str(out.host_id)) {
        return false;
    }
    if (o + 8 > len) {
        return false;
    }
    out.ctrl_port = get_u16le(data + o);
    o += 2;
    out.udp_port = get_u16le(data + o);
    o += 2;
    out.caps = get_u32le(data + o);
    o += 4;
    if (!rd_str(out.metadata)) {
        return false;
    }
    return true;
}

bool DiscoveryManager::start(const DiscoveryOptions& opt)
{
    if (run_.load() || !opt.enabled) {
        return false;
    }
    opt_ = opt;

    const bool mcast = is_multicast_group(opt_.mcast_group);
    std::uint16_t got = 0;
    int fd = -1;
    if (mcast) {
        fd = pal::udp_join_multicast(opt_.mcast_port, opt_.mcast_group, opt_.iface, &got);
        if (fd >= 0 && !opt_.iface.empty()) {
            pal::udp_set_multicast_out(fd, opt_.iface, true);  // 同机测试可见组播回环
        }
        if (fd < 0) {
            // 组播不可用（无组播路由）→ 退回单播 socket，仅靠 unicast_peers 发现
            fd = pal::udp_open("0.0.0.0", opt_.mcast_port, true, &got);
        }
    } else {
        fd = pal::udp_open("0.0.0.0", opt_.mcast_port, true, &got);
    }
    if (fd < 0) {
        YYMW_CORE_LOG(1, "discovery: socket bind port %u failed", opt_.mcast_port);
        return false;
    }
    pal::set_recv_buffer(fd, 256u << 10);
    fd_ = fd;
    bound_port_ = got;
    run_.store(true);
    recv_th_ = std::thread(&DiscoveryManager::recv_loop, this);
    send_th_ = std::thread(&DiscoveryManager::send_loop, this);
    return true;
}

void DiscoveryManager::stop()
{
    if (!run_.exchange(false)) {
        if (fd_ >= 0) {
            pal::close_fd(fd_);
        }
        return;
    }
    // 尽力发一条 leave beacon（对端可提前判死）
    std::string meta;
    {
        std::lock_guard<std::mutex> lk(meta_m_);
        meta = self_meta_;
    }
    std::string bytes =
        encode_beacon(ctx_.uuid_hex, ctx_.name, ctx_.host_id, ctx_.tcp_port, ctx_.udp_port,
                      ctx_.caps, meta, true);
    if (is_multicast_group(opt_.mcast_group)) {
        pal::udp_sendto(fd_, opt_.mcast_group, opt_.mcast_port, bytes.data(), bytes.size());
    }
    for (auto& p : opt_.unicast_peers) {
        std::size_t c = p.rfind(':');
        if (c == std::string::npos) {
            continue;
        }
        std::uint16_t pp = static_cast<std::uint16_t>(std::strtol(p.c_str() + c + 1, nullptr, 10));
        pal::udp_sendto(fd_, p.substr(0, c), pp, bytes.data(), bytes.size());
    }
    if (send_th_.joinable()) {
        send_th_.join();
    }
    if (recv_th_.joinable()) {
        recv_th_.join();
    }
    if (fd_ >= 0) {
        pal::close_fd(fd_);
    }
}

void DiscoveryManager::send_loop()
{
    const auto tick = opt_.beacon_ms == 0 ? 500u : opt_.beacon_ms;
    // 首拍立即发一次，加速迟加入者互相发现
    for (std::uint32_t i = 0; run_.load(); ++i) {
        std::string meta;
        {
            std::lock_guard<std::mutex> lk(meta_m_);
            meta = self_meta_;
        }
        std::string bytes = encode_beacon(ctx_.uuid_hex, ctx_.name, ctx_.host_id, ctx_.tcp_port,
                                          ctx_.udp_port, ctx_.caps, meta, false);
        if (is_multicast_group(opt_.mcast_group)) {
            // 双向确认：持续发 beacon，不因已发现对端而停（§13.4）
            pal::udp_sendto(fd_, opt_.mcast_group, opt_.mcast_port, bytes.data(), bytes.size());
        }
        for (auto& p : opt_.unicast_peers) {
            std::size_t c = p.rfind(':');
            if (c == std::string::npos) {
                continue;
            }
            std::uint16_t pp =
                static_cast<std::uint16_t>(std::strtol(p.c_str() + c + 1, nullptr, 10));
            pal::udp_sendto(fd_, p.substr(0, c), pp, bytes.data(), bytes.size());
        }

        // 租约淘汰：超过 lease_ms 未再见的节点判静默掉线（§9.1）
        const std::uint64_t now = pal::now_ms();
        std::vector<std::string> expired;
        {
            std::lock_guard<std::mutex> lk(tbl_m_);
            for (auto& kv : table_) {
                if (now - kv.second.last_seen_ms > opt_.lease_ms) {
                    expired.push_back(kv.first);
                }
            }
            for (auto& k : expired) {
                table_.erase(k);
            }
        }
        if (on_lost_) {
            for (auto& k : expired) {
                on_lost_(k, "lease_timeout");
            }
        }

        // 分片睡眠，快速响应 stop
        for (std::uint32_t s = 0; s < tick && run_.load(); s += 20) {
            pal::sleep_ms(20);
        }
        (void)i;
    }
}

void DiscoveryManager::recv_loop()
{
    std::vector<char> buf(2048);
    while (run_.load()) {
        std::string ip;
        std::uint16_t port = 0;
        int n = pal::udp_recvfrom(fd_, buf.data(), buf.size(), ip, port, 100);
        if (n <= 0) {
            continue;  // 超时或错误（错误由 recvfrom 内部处理，这里继续轮询 run_）
        }
        Beacon b;
        if (!decode_beacon(buf.data(), static_cast<std::size_t>(n), b)) {
            continue;
        }
        handle_beacon(b, ip);
    }
}

void DiscoveryManager::handle_beacon(const Beacon& b, const std::string& from_ip)
{
    if (b.uuid_hex.empty() || b.uuid_hex == ctx_.uuid_hex) {
        return;  // 忽略自身 beacon
    }
    bool is_new = false;
    bool is_leave = false;
    DiscoveredNode node;
    {
        std::lock_guard<std::mutex> lk(tbl_m_);
        auto it = table_.find(b.uuid_hex);
        if (b.leave) {
            if (it != table_.end()) {
                node = it->second;
                table_.erase(it);
                is_leave = true;
            }
        } else {
            if (it == table_.end()) {
                is_new = true;
                node = DiscoveredNode{};
                node.uuid_hex = b.uuid_hex;
            } else {
                node = it->second;
            }
            node.name = b.name;
            node.host_id = b.host_id;
            node.ctrl_port = b.ctrl_port;
            node.udp_port = b.udp_port;
            node.caps = b.caps;
            node.metadata = b.metadata;
            node.last_seen_ms = pal::now_ms();
            // 优先记录可达来源 IP（组播包来源即对端网卡地址）
            if (node.ctrl_ip.empty() || node.ctrl_ip != from_ip) {
                node.ctrl_ip = from_ip;
            }
            table_[b.uuid_hex] = node;
        }
    }
    if (is_leave) {
        if (on_lost_) {
            on_lost_(b.uuid_hex, "leave");
        }
    } else if (is_new && on_disc_) {
        on_disc_(node);
    }
}

std::vector<DiscoveredNode> DiscoveryManager::snapshot()
{
    std::vector<DiscoveredNode> out;
    std::lock_guard<std::mutex> lk(tbl_m_);
    out.reserve(table_.size());
    for (auto& kv : table_) {
        if (kv.first == ctx_.uuid_hex) {
            continue;
        }
        out.push_back(kv.second);
    }
    return out;
}

}  // namespace core
}  // namespace yymw
