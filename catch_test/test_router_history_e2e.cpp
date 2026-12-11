// yymw-router 历史回看 e2e（DESIGN §18.4，ROADMAP OPT-05 验收项）：
//   - router 按 history.patterns 镜像订阅，上游 publisher 多送一份备份；
//   - 迟加入节点经 yymw.router.QueryHistory RPC 索要历史（紧凑二进制帧，
//     语义映射 zenoh selector：时间窗 / before_seq / limit / last）；
//   - "先订阅、再以首实时 seq 为界索历史"合并不重不漏；
//   - 回放条目保留原始 (src_uuid, seq)；ListBacklog 概览正确。
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "catch.hpp"

#include "backend/core/common.h"
#include "backend/core/core_backend.h"
#include "yymw/message.h"
#include "yymw/middleware.h"
#include "yymw/publisher.h"
#include "yymw/rpc_client.h"
#include "yymw/subscriber.h"

using namespace std::chrono_literals;
namespace core = yymw::core;

namespace {

struct Collector
{
    std::mutex m;
    std::condition_variable cv;
    std::vector<std::string> got;
    std::vector<std::uint64_t> seqs;

    void operator()(const yymw::Message& msg)
    {
        std::string s(static_cast<const char*>(msg.data()), msg.size());
        std::lock_guard<std::mutex> lk(m);
        got.push_back(std::move(s));
        seqs.push_back(msg.seq());
        cv.notify_all();
    }

    bool wait_for(std::size_t n, int timeout_ms)
    {
        std::unique_lock<std::mutex> lk(m);
        return cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                           [&] { return got.size() >= n; });
    }
};

bool wait_until(const std::function<bool()>& pred, int timeout_ms)
{
    auto t0 = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(timeout_ms)) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(10ms);
    }
    return pred();
}

yymw::Config makeNode(const char* name, std::uint16_t beacon_port,
                       const std::vector<std::string>& peers)
{
    yymw::Config c = yymw::Config::createDefault();
    c.node_name = name;
    c.net.ipc_mode = "tcp";
    c.registry.enabled = false;
    c.registry.auto_connect = false;
    c.listen_endpoint = "tcp/127.0.0.1:0";
    c.discovery.enabled = true;
    c.discovery.mcast_group = "0.0.0.0";
    c.discovery.mcast_port = beacon_port;
    c.discovery.beacon_ms = 100;
    c.discovery.lease_ms = 800;
    c.discovery.unicast_peers = peers;
    return c;
}

std::vector<std::string> allPeers(std::initializer_list<std::uint16_t> ports)
{
    std::vector<std::string> out;
    for (auto p : ports)
        out.push_back("127.0.0.1:" + std::to_string(p));
    return out;
}

// ---- QueryHistory 线格式（与 core_backend.cpp router 内建服务一致）----
std::string buildQuery(const std::string& topic, std::uint64_t before_seq,
                       bool last_only)
{
    std::string req;
    core::putU16le(req, static_cast<std::uint16_t>(topic.size()));
    req += topic;
    core::putU64le(req, 0);            // start_ms
    core::putU64le(req, 0);            // stop_ms
    core::putU64le(req, before_seq);   // before_seq
    core::putU32le(req, 0);            // limit
    req.push_back(last_only ? '\x01' : '\x00');
    core::putU64le(req, 0);            // max_bytes
    return req;
}

struct ParsedEntry
{
    std::string src_uuid;
    std::uint64_t seq = 0;
    std::string payload;
};

bool parseReply(const std::string& rep, bool& truncated,
                std::vector<ParsedEntry>& out)
{
    if (rep.size() < 5)
        return false;
    truncated = rep[0] != 0;
    std::size_t off = 1;
    std::uint32_t count = core::getU32le(rep.data() + off);
    off += 4;
    for (std::uint32_t i = 0; i < count; ++i)
    {
        if (off + 2 > rep.size())
            return false;
        std::uint16_t n = core::getU16le(rep.data() + off);
        off += 2;
        if (off + n > rep.size())
            return false;
        ParsedEntry e;
        e.src_uuid.assign(rep.data() + off, n);
        off += n;
        if (off + 8 + 8 + 4 > rep.size())
            return false;
        e.seq = core::getU64le(rep.data() + off);
        off += 8;
        std::uint64_t ts = core::getU64le(rep.data() + off);  // ts 不校验值
        (void)ts;
        off += 8;
        std::uint32_t len = core::getU32le(rep.data() + off);
        off += 4;
        if (off + len > rep.size())
            return false;
        e.payload.assign(rep.data() + off, len);
        off += len;
        out.push_back(std::move(e));
    }
    return true;
}

}  // namespace

TEST_CASE( "router history e2e: backup + late-joiner query, no dup no loss" )
{
    // ---- R（router + history）与 P（sysA publisher）先组建链路 ----
    yymw::Config cr = makeNode("rh-R", 47730, allPeers({47731, 47732, 47733}));
    cr.node_role.router = true;
    cr.router.enabled = true;
    cr.router.control_services = true;
    cr.history.patterns = { "video/**" };
    cr.history.depth = 64;
    cr.history.ttl_ms = 0;   // 不按时间淘汰（测试期不过期）
    auto beR = std::make_unique<yymw::CoreBackend>(cr);
    yymw::CoreBackend* rr = beR.get();
    yymw::Middleware R(std::move(beR));
    CHECK(R.initialize(cr));
    CHECK(R.enableDiscovery("role=router", nullptr, nullptr));

    yymw::Config cp = makeNode("rh-P", 47731, allPeers({47730, 47732, 47733}));
    cp.node_role.system_id = "sysA";
    auto beP = std::make_unique<yymw::CoreBackend>(cp);
    yymw::CoreBackend* rp = beP.get();
    yymw::Middleware P(std::move(beP));
    CHECK(P.initialize(cp));
    CHECK(P.enableDiscovery("", nullptr, nullptr));
    auto pub = P.createPublisher("video/raw");
    CHECK(pub != nullptr);

    // router 镜像订阅送达 P（多送一份备份数据的订阅链路建立）
    CHECK(wait_until([&] { return rp->hasRemoteSubscriber("video/raw"); }, 8000));

    const int OLD = 10;
    for (int i = 0; i < OLD; ++i) {
        CHECK(pub->publish("old-" + std::to_string(i)));
    }

    // ---- C（查询节点）：ListBacklog 就绪后 QueryHistory 拉取全部历史 ----
    yymw::Config cc = makeNode("rh-C", 47732, allPeers({47730, 47731, 47733}));
    yymw::Middleware C(std::make_unique<yymw::CoreBackend>(cc));
    // 直接持有 backend 指针不便：经 hasService 等待服务目录（Middleware API）
    CHECK(C.initialize(cc));
    CHECK(C.enableDiscovery("", nullptr, nullptr));
    auto backlogClient = C.createRpcClient("yymw.router.ListBacklog");
    REQUIRE(backlogClient != nullptr);
    CHECK(backlogClient->waitForService(8000));
    CHECK(wait_until([&] {
        auto r = backlogClient->call("video/raw", 3000);
        return r.find("count=" + std::to_string(OLD)) != std::string::npos;
    }, 8000));

    auto histClient = C.createRpcClient("yymw.router.QueryHistory");
    REQUIRE(histClient != nullptr);
    CHECK(histClient->waitForService(8000));
    {
        bool truncated = false;
        std::vector<ParsedEntry> entries;
        auto rep = histClient->call(buildQuery("video/raw", 0, false), 5000);
        REQUIRE(parseReply(rep, truncated, entries));
        REQUIRE(entries.size() == static_cast<std::size_t>(OLD));
        CHECK_FALSE(truncated);
        for (int i = 0; i < OLD; ++i) {
            CHECK(entries[static_cast<std::size_t>(i)].payload ==
                  "old-" + std::to_string(i));
            CHECK(entries[static_cast<std::size_t>(i)].seq ==
                  static_cast<std::uint64_t>(i + 1));
        }
        // src_uuid 透传为 P 的原始 uuid
        CHECK(entries.front().src_uuid == rp->stats().node_id);

        // last_only → 仅最新一条（old-9）
        auto repLast = histClient->call(buildQuery("video/raw", 0, true), 5000);
        std::vector<ParsedEntry> eLast;
        bool tr2 = false;
        REQUIRE(parseReply(repLast, tr2, eLast));
        REQUIRE(eLast.size() == 1);
        CHECK(eLast[0].payload == "old-" + std::to_string(OLD - 1));
    }

    // ---- S（迟加入订阅者）：先订阅收实时，再以首实时 seq 为界索历史 ----
    Collector live;
    yymw::Config csl = makeNode("rh-S", 47733, allPeers({47730, 47731, 47732}));
    yymw::Middleware S(std::make_unique<yymw::CoreBackend>(csl));
    CHECK(S.initialize(csl));
    CHECK(S.enableDiscovery("", nullptr, nullptr));
    auto sub = S.createSubscriber("video/raw", std::ref(live));
    CHECK(sub != nullptr);
    // S 的 SUB 经 router 聚合到 P（单入口路径生效）
    CHECK(wait_until([&] {
        return rr->hasRemoteSubscriber("video/raw");
    }, 8000));

    const int NEW = 10;
    for (int i = 0; i < NEW; ++i) {
        CHECK(pub->publish("new-" + std::to_string(i)));
    }
    REQUIRE(live.wait_for(static_cast<std::size_t>(NEW), 5000));

    std::uint64_t firstLiveSeq = 0;
    {
        std::lock_guard<std::mutex> lk(live.m);
        firstLiveSeq = live.seqs.front();
    }
    CHECK(firstLiveSeq == static_cast<std::uint64_t>(OLD + 1));

    // before_seq=首实时 seq → 仅历史 10 条，与实时流无重叠；并集 = 20 条唯一
    auto repB = histClient->call(buildQuery("video/raw", firstLiveSeq, false), 5000);
    std::vector<ParsedEntry> eB;
    bool trB = false;
    REQUIRE(parseReply(repB, trB, eB));
    REQUIRE(eB.size() == static_cast<std::size_t>(OLD));
    std::set<std::string> merged;
    for (auto& e : eB)
        merged.insert(e.payload);
    {
        std::lock_guard<std::mutex> lk(live.m);
        for (auto& s : live.got)
            merged.insert(s);
    }
    CHECK(merged.size() == static_cast<std::size_t>(OLD + NEW));
    CHECK(merged.count("old-0") == 1);
    CHECK(merged.count("new-" + std::to_string(NEW - 1)) == 1);

    // 历史镜像备份不向 S 重复投递：每帧恰一次
    {
        std::lock_guard<std::mutex> lk(live.m);
        for (auto& s : live.got) {
            CHECK(std::count(live.got.begin(), live.got.end(), s) == 1);
        }
    }

    // ---- 大帧（自动分块）不入历史：分块碎片在 HistoryStore 拦截 ----
    // 发布 8KB 大帧（> chunked.threshold 2048 → 发布端切 6 块），实时链路
    // 正常投递（S 收到重组帧），历史缓存不出现任何碎片。
    const std::string bigFrame( 8192, 'V' );
    CHECK( pub->publish( bigFrame ) );
    // S 实时流此前已收 NEW 条（OLD 条只进历史不投递 S），再加大帧 1 条
    REQUIRE( live.wait_for( static_cast<std::size_t>( NEW ) + 1, 5000 ) );
    {
        std::lock_guard<std::mutex> lk( live.m );
        CHECK( live.got.back().size() == bigFrame.size() );  // 重组后整帧
    }
    // 碎片全部到达 router（镜像订阅链路），但被 put 拦截：条目数仍为 20
    auto statsClient = C.createRpcClient( "yymw.ctrl.GetStats" );
    REQUIRE( statsClient != nullptr );
    CHECK( statsClient->waitForService( 8000 ) );
    CHECK( wait_until( [&] {
        auto r = statsClient->call( "", 3000 );
        return r.find( "history_chunked_skipped=6" ) != std::string::npos;
    }, 8000 ) );
    CHECK( wait_until( [&] {
        auto r = backlogClient->call( "video/raw", 3000 );
        return r.find( "count=" + std::to_string( OLD + NEW ) )
                   != std::string::npos;
    }, 3000 ) );
    auto repNoBig = histClient->call( buildQuery( "video/raw", 0, false ), 5000 );
    std::vector<ParsedEntry> eNoBig;
    bool trNoBig = false;
    REQUIRE( parseReply( repNoBig, trNoBig, eNoBig ) );
    REQUIRE( eNoBig.size() == static_cast<std::size_t>( OLD + NEW ) );
    for ( auto& e : eNoBig )
    {
        CHECK( e.payload.size() < bigFrame.size() );  // 无大帧整包/碎片
    }

    S.shutdown();
    C.shutdown();
    R.shutdown();
    P.shutdown();
}
