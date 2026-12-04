// 端点解析单测（DESIGN §3.3）：tcp/udp/mcast/bcast/ipc/shm/ws + 网卡 + 非法。
#include <cstdio>
#include <string>

#include "yymw/endpoint.h"

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "CHECK failed: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                                     \
        }                                                                                 \
    } while (0)

using yymw::Endpoint;
using yymw::TransportKind;

int main()
{
    // ---- TCP ----
    {
        Endpoint e = Endpoint::parse("tcp/192.168.42.1:7447");
        CHECK(e.ok());
        CHECK(e.kind == TransportKind::Tcp);
        CHECK(e.host == "192.168.42.1");
        CHECK(e.port == 7447);
        CHECK(e.to_string() == "tcp/192.168.42.1:7447");
    }

    // ---- UDP ----
    {
        Endpoint e = Endpoint::parse("udp/10.0.0.5:7448");
        CHECK(e.kind == TransportKind::Udp);
        CHECK(e.host == "10.0.0.5");
        CHECK(e.port == 7448);
    }

    // ---- 组播 + 网卡（@if= 与 |iface= 两种写法）----
    {
        Endpoint e = Endpoint::parse("mcast/239.255.0.1:7400@if=eth0");
        CHECK(e.kind == TransportKind::Multicast);
        CHECK(e.host == "239.255.0.1");
        CHECK(e.port == 7400);
        CHECK(e.iface == "eth0");
        Endpoint e2 = Endpoint::parse("mcast/239.255.0.1:7400|iface=eth1");
        CHECK(e2.kind == TransportKind::Multicast);
        CHECK(e2.iface == "eth1");
        CHECK(e2.to_string() == "mcast/239.255.0.1:7400@if=eth1");
    }

    // ---- 广播 ----
    {
        Endpoint e = Endpoint::parse("bcast/192.168.42.255:7400");
        CHECK(e.kind == TransportKind::Broadcast);
        CHECK(e.port == 7400);
    }

    // ---- IPC（路径以 / 开头，紧跟 ipc/）----
    {
        Endpoint e = Endpoint::parse("ipc//tmp/yymw.sock");
        CHECK(e.kind == TransportKind::Ipc);
        CHECK(e.path == "/tmp/yymw.sock");
        CHECK(e.to_string() == "ipc//tmp/yymw.sock");
    }

    // ---- SHM 域名 ----
    {
        Endpoint e = Endpoint::parse("shm/domain0");
        CHECK(e.kind == TransportKind::Shm);
        CHECK(e.host == "domain0");
        CHECK(e.to_string() == "shm/domain0");
    }

    // ---- WebSocket ----
    {
        Endpoint e = Endpoint::parse("ws/127.0.0.1:8080");
        CHECK(e.kind == TransportKind::WebSocket);
        CHECK(e.port == 8080);
    }

    // ---- scheme 大小写不敏感 ----
    {
        Endpoint e = Endpoint::parse("TCP/1.2.3.4:5");
        CHECK(e.kind == TransportKind::Tcp);
    }

    // ---- 非法 ----
    {
        CHECK(!Endpoint::parse("garbage").ok());          // 无 scheme
        CHECK(!Endpoint::parse("foo/1.2.3.4:5").ok());    // 未知 scheme
        CHECK(!Endpoint::parse("tcp/1.2.3.4:99999").ok());// 端口越界
        CHECK(!Endpoint::parse("ipc/").ok());             // ipc 空路径
        CHECK(!Endpoint::parse("shm/").ok());             // shm 空域名
    }

    std::printf("test_endpoint: OK\n");
    return 0;
}
