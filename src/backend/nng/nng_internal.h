#pragma once
// =============================================================================
// yymw nng backend — internal helpers (endpoint conversion + wire framing).
// Not part of the public yymw API; only used by the nng backend translation
// units. Kept header-only so the backend can be a single .cpp.
// =============================================================================

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include <unistd.h>

namespace yymw {
namespace nng_be {

// ---- little-endian primitives (deterministic across x86_64 / arm64) --------
inline void put32(std::vector<std::uint8_t>& b, std::uint32_t v) {
    b.push_back(v & 0xff);
    b.push_back((v >> 8) & 0xff);
    b.push_back((v >> 16) & 0xff);
    b.push_back((v >> 24) & 0xff);
}
inline void put64(std::vector<std::uint8_t>& b, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) b.push_back((v >> (8 * i)) & 0xff);
}
inline std::uint32_t rd32(const std::uint8_t* p) {
    return (std::uint32_t)p[0] | ((std::uint32_t)p[1] << 8) | ((std::uint32_t)p[2] << 16) |
           ((std::uint32_t)p[3] << 24);
}
inline std::uint64_t rd64(const std::uint8_t* p) {
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= (std::uint64_t)p[i] << (8 * i);
    return v;
}

// Wire frame (message body): [u32 topic_len][topic][u64 seq][payload...]
// The topic travels on the wire so one PUB socket can fan out many topics and
// each per-topic subscriber demuxes. Payload is passed through untouched, so
// the middleware layer's chunk-header detection still works on it.
inline std::vector<std::uint8_t> frame(const std::string& topic, std::uint64_t seq,
                                       const void* data, std::size_t n) {
    std::vector<std::uint8_t> b;
    b.reserve(4 + topic.size() + 8 + n);
    put32(b, static_cast<std::uint32_t>(topic.size()));
    for (char c : topic) b.push_back(static_cast<std::uint8_t>(c));
    put64(b, seq);
    const auto* p = static_cast<const std::uint8_t*>(data);
    b.insert(b.end(), p, p + n);
    return b;
}

inline bool unframe(const std::uint8_t* msg, std::size_t len, std::string& topic,
                    std::uint64_t& seq, const std::uint8_t*& payload, std::size_t& plen) {
    if (len < 12) return false;
    std::size_t off = 0;
    std::uint32_t tl = rd32(msg + off);
    off += 4;
    if (off + tl > len) return false;
    topic.assign(reinterpret_cast<const char*>(msg + off), tl);
    off += tl;
    if (off + 8 > len) return false;
    seq = rd64(msg + off);
    off += 8;
    payload = msg + off;
    plen = len - off;
    return true;
}

// ---- length-prefixed strings -----------------------------------------------------
inline void put_str(std::vector<std::uint8_t>& b, const std::string& s)
{
    put32(b, static_cast<std::uint32_t>(s.size()));
    b.insert(b.end(), s.begin(), s.end());
}
inline bool rd_str(const std::uint8_t* msg, std::size_t len, std::size_t& off, std::string& out)
{
    if (off + 4 > len) return false;
    std::uint32_t n = rd32(msg + off);
    off += 4;
    if (off + n > len) return false;
    out.assign(reinterpret_cast<const char*>(msg + off), n);
    off += n;
    return true;
}

// ---- discovery beacon payload (carried in a frame on topic kBeaconTopic) ----------
// [node_id][host_id][pub_endpoint][metadata]  (each length-prefixed)
constexpr const char* kBeaconTopic = "yymw/beacon";

inline std::vector<std::uint8_t> encode_beacon(const std::string& node_id, const std::string& host_id,
                                               const std::string& pub_ep, const std::string& metadata)
{
    std::vector<std::uint8_t> b;
    put_str(b, node_id);
    put_str(b, host_id);
    put_str(b, pub_ep);
    put_str(b, metadata);
    return b;
}

struct Beacon
{
    std::string node_id, host_id, pub_ep, metadata;
};

inline bool decode_beacon(const std::uint8_t* msg, std::size_t len, Beacon& out)
{
    std::size_t off = 0;
    return rd_str(msg, len, off, out.node_id) && rd_str(msg, len, off, out.host_id) &&
           rd_str(msg, len, off, out.pub_ep) && rd_str(msg, len, off, out.metadata) && off == len;
}

// Shared-memory domain id: processes on the same kernel share it, so equal host_id
// is the authoritative "can use shm" test (not IP, not transport scheme).
// Order: $YYMW_HOST_ID -> /proc/sys/kernel/random/boot_id -> /etc/machine-id -> hostname.
inline std::string detect_host_id()
{
    std::FILE* f = nullptr;
    if (const char* env = std::getenv("YYMW_HOST_ID")) {
        if (*env) return env;
    }
    for (const char* path : {"/proc/sys/kernel/random/boot_id", "/etc/machine-id"}) {
        if ((f = std::fopen(path, "r")) != nullptr) {
            char buf[128] = {0};
            std::size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
            std::fclose(f);
            while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) --n;
            if (n > 0) return std::string(buf, n);
        }
    }
    char host[256] = {0};
    if (gethostname(host, sizeof(host) - 1) != 0) return "unknown-host";
    return host;
}

// Convert a zenoh-style endpoint ("tcp/host:port", "ipc/path") to an nng URL
// ("tcp://host:port", "ipc:///path"). Already-nng URLs pass through unchanged.
inline std::string to_nng_url(const std::string& ep) {
    if (ep.empty()) return {};
    if (ep.find("://") != std::string::npos) return ep;  // already nng-style
    auto slash = ep.find('/');
    std::string scheme = (slash == std::string::npos) ? ep : ep.substr(0, slash);
    std::string rest = (slash == std::string::npos) ? std::string() : ep.substr(slash + 1);
    if (scheme == "tcp") return "tcp://" + rest;
    if (scheme == "ipc") {
        if (!rest.empty() && rest.front() != '/') return "ipc:///" + rest;
        return "ipc://" + rest;
    }
    return ep;  // unknown: hand back as-is and let nng report the error
}

}  // namespace nng_be
}  // namespace yymw
