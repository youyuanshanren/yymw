# yymw

[English](README.en.md) | [中文](README.md)

Cross-platform (Linux / Android / QNX / Windows) communication middleware **mainline implementation**: fully self-developed `core` backend, zero third-party transport dependencies.

## Creation Motivation

yymw was born from a thorough review of existing communication middleware — benchmarked against zenoh, yet its flaws are equally apparent:

- **zenoh-c** (written in Rust): cross-platform cross-compilation is highly inconvenient; the Rust toolchain poses a steep barrier on embedded / QNX / Android cross-compilation pipelines, with long cycles.
- **zenoh-pico** (written in C): no shared memory (`Z_FEATURE_SHARED_MEMORY` missing), cannot zero-copy large data; `Z_BATCH_UNICAST_SIZE = 2048`, ≥4 KB copy messages silently dropped; `z_open` failure pollutes in-process state, cannot cleanly retry; no auto-chunking/reassembly.
- **QNX patch issues**: zenoh officially does not support QNX, requires self-maintained patches with no community response.
- **Android issues**: zenoh-pico's shared memory / ashmem adaptation on Android is incomplete.

Other candidate solutions have equally critical flaws:

| Option           | Flaws                                                                                                            |
| ---------------- | ---------------------------------------------------------------------------------------------------------------- |
| **nng**    | No shared memory, no auto-chunking, no auto-discovery                                                            |
| **zeromq** | No shared memory, no auto-discovery, open-source license (LGPL) unfriendly to commercial closed-source           |
| **DDS**    | Deployment complexity too high (DCPS config, discovery protocol, QoS matrix), overkill for lightweight scenarios |

Therefore yymw chose a fully self-developed `core` backend, absorbing the strengths of each while avoiding their weaknesses:

- **Borrowed zenoh wildcard subscription mechanism**: `*` matches one level, `**/#` matches any level (including zero), subscribers auto-connect by topic pattern with zero config.
- **Shared memory fd transfer**: `FdChannel` (AF_UNIX + SCM_RIGHTS) passes fd across processes, same-machine large frames zero-copy.
- **Shared memory pool**: `ShmPool` resident large segment + fixed slot free stack, fd passed once, slot address stable for lifetime, `std::vector` / `cv::Mat` member capacity preserved across frames.
- **Custom shared memory interface**: `Provider` / `Attacher` plugin architecture, supports POSIX shm, ashmem, dmabuf, QNX typed memory, vendor custom segments; fd-less scenarios (physical address / event only) can also plug in.
- **Auto-chunking and reassembly**: auto-chunks beyond MTU (UDP single chunk ≤ 1400 B), receiver dedups by `(source_node, msg_id)`, reliable semantics = "connection-internal reliable + receiver dedup".
- **Zero-config auto-discovery**: local global registry segment + UDP beacon v2 + static unicast peer fallback, cross-machine topic-match connect, auto-reconnect after process crash; `discovery.scope=local` disables all cross-device beaconing entirely, with cross-device data relayed through the router chain (`router.peers` static interconnect).
- **Backend selection**: compile-time single choice `YYMW_TRANSPORT=core` (default and only legal value); no zenoh / nng linkage, no `3rdpart/` in the repo. `IBackendManager` retained as an external transport plugin extension point.
- **Control plane**: unified `Middleware / Publisher / Subscriber / RpcClient / RpcServer` public API; internal `NodeContext → TopicRegistry → Router → ITransport` layering, transport threads never execute business callbacks directly, all dispatched to a callback thread pool.
- **Transport plane**: TCP (reliable), UDP / multicast / broadcast (BestEffort), UDS same-machine data channel (`net.ipc_mode=uds`, default); WebSocket is a design-time optional extension, not currently implemented.
- **Data plane**: same-machine large frames use self-developed shared memory (`ShmPool` / `ShmRing` / `RefCount` + `FdChannel`), same-machine small frames or SHM-less subscribers use UDS; remote follows QoS over TCP / UDP / multicast. A single message can simultaneously hit local SHM and remote network subscribers (same-machine zero-copy + remote single-send, verified by `fanout_demo`).
- **Discovery**: local global registry segment (zero-config same-machine topic auto-connect) + UDP beacon v2 / static unicast peer (cross-machine topic-match connect, auto-reconnect after process crash); with `discovery.scope=local` no beacon is started — same-machine discovery uses the registry, and all cross-device traffic goes through the router chain (DESIGN §9.5/§18.7).
- **Engineering**: built-in mini JSON parser (zero-dependency global config), ACL three-dimension five-enforcement-point, per-topic `TopicStats`, self-developed `FrameCodec` (explicit little-endian serialization) + large-frame auto-chunking.
- **In-process typed bus**: `LocalBus` / `TypedPublisher<T, Codec>` provide zero-copy `std::shared_ptr<const T>` fanout within a process (wildcards, per-subscription strand ordering, bounded queues, frame pool). For large data when same-system SHM subscribers exist, it automatically uses `ShmFanout`: local typed subscribers receive a zero-copy view into the same SHM payload as remote peers; small data defaults to shared smart pointers, and cross-process/cross-device subscribers encode only once.
- **Error codes**: global `ErrorCode` (stable numeric ID, segmented by module) + name/text description mapping, `ErrorInfo` carrier and direct log-stream output; `RpcStatus` / `FdStatus` bridgeable to unified error codes.

> The mainline is this implementation. The final state of third-party zenoh / nng backends is preserved in the `backend-thirdparty` branch as historical archive, no longer evolving with the mainline.

### Platform Support Status

| Platform          | SHM / Local Plane                                              | Network Plane                                                         | Notes                                                       |
| ----------------- | -------------------------------------------------------------- | --------------------------------------------------------------------- | ----------------------------------------------------------- |
| Linux x86_64      | Verified (POSIX shm + fd channel, pooling, crash reclaim)      | Verified (TCP / UDP / UDS / multicast beacon)                         | 32/32 ctest + 12 self-checking demos all green              |
| Android arm64     | Verified (ashmem/memfd + fd passing, UDS abstract namespace)   | Verified (PC ↔ board RNDIS cross-machine send/receive and reconnect) | 20/20 tests + 11/11 demos all PASS; ctest must run on board |
| QNX 7.1 aarch64le | Code ready (GCC 8.3 downgraded to C++17 + dedicated toolchain) | Code ready                                                            | Target-machine dual-process joint debugging not completed   |
| Windows x86_64 (mingw cross) | Verified (CreateFileMappingA named mapping + PooledProvider/Attacher, zero-config auto-discovery + SHM fanout zero-copy) | Verified (TCP / UDP / multicast / discovery / UDP-loopback IPC / router relay / history) | **Win10 on-device regression 31/31 all green** |

> This directory only contains design and implementation; does not modify `../middleware` or `../yytools`. The POSIX/SysV implementation in `yytools/libyytools/src/share_memory.cpp` serves as platform-layer reference; its "create/open + mmap + crash signal cleanup" semantics are absorbed into `yyshm`'s POSIX provider.

---

## 1. Why the mainline switched to a fully self-developed backend

| Fact                                                                                             | Impact                                                                                                          |
| ------------------------------------------------------------------------------------------------ | --------------------------------------------------------------------------------------------------------------- |
| zenoh-pico has no `Z_FEATURE_SHARED_MEMORY`                                                    | Cannot use `zenoh::ShmProvider` / `ZShmMut`; large data must go through self-developed segment + descriptor |
| zenoh-pico `Z_BATCH_UNICAST_SIZE = 2048`, ≥4 KB copy messages silently dropped                | Transport must "auto-chunk beyond MTU + explicit error/counting", no silent frame-drop path                     |
| zenoh-pico `z_open` failure pollutes in-process state                                          | Connection failure must be cleanly retryable, connection object leaves no global residual state                 |
| nng has no auto-fragmentation, PUSH drain drops tail frames, no auto-discovery                   | Chunking, `flush(timeout_ms)` and discovery layer must be first-class citizens                                |
| Same SoC Android + Linux / QNX custom shared memory often has no fd, only physical address/event | Need fd-less `Provider` / `Attacher` plugins, cannot bind to a single transport's SHM mechanism             |
| Multicast unstable on USB RNDIS / automotive network, dual NIC easily routes wrong card          | Discovery must support static unicast peer fallback and explicit NIC binding                                    |

Therefore the mainline converges to a single self-developed `core`: pub-sub, RPC, transport, shared memory and discovery implemented with OS socket / shm / thread primitives; third-party transports can only be injected externally via `IBackendManager`, no second backend maintained in-repo.

---

## 2. Directory Structure

```
yymw/
├── README.md                     # This file: overview and decisions
├── CMakeLists.txt                # Top-level build entry; YYMW_TRANSPORT=core compile-time single choice
├── LICENSE
├── docs/
│   ├── 设计文档.md               # Middleware design: goals/architecture/API/transport/SHM/RPC/discovery/ACL/pitfalls/class list/central router (§18)/in-process typed bus (§5.7)/logging & version API (§4.7)
│   ├── 进程内类型化总线设计.md   # In-process typed message bus design and implementation record (§14)
│   ├── 已实现功能.md             # Implemented feature list (incl. yymw-router / fixed relay / history replay / in-process typed bus / PubScope / logging & version)
│   ├── 待实现功能.md             # Future roadmap: OPT-02~05 status, registry follow-ups and milestones
│   ├── 缺陷与问题记录.md         # Bug/defect log: symptoms, causes, fixes, known issues and troubleshooting notes
│   ├── archive/                  # Pending review proposals (registry-unavailable fix)
│   └── doxygen/                  # Doxygen configuration
├── libyymw/                      # Library core (source + public headers)
│   ├── include/
│   │   ├── yymw/                 # Unified communication layer (public API, compatible with existing yymw headers)
│   │   │   ├── middleware.h      #   Middleware / MiddlewareFactory
│   │   │   ├── publisher.h / subscriber.h
│   │   │   ├── typed_bus.h / typed_publisher.h / frame_pool.h # In-process typed bus and frame pool
│   │   │   ├── message.h / shm_buffer.h
│   │   │   ├── rpc_client.h / rpc_server.h / rpc_result.h
│   │   │   ├── error_code.h      #   Global error codes, text descriptions, RpcStatus/FdStatus bridging
│   │   │   ├── config.h / qos.h / acl.h / endpoint.h / stats.h
│   │   │   ├── backend.h         #   Transport plugin interface (extension point, default backend is core)
│   │   │   ├── global_registry.h #   Local global node table read-only traversal
│   │   │   ├── chunked.h / chunk_reassembler.h
│   │   │   └── types.h / platform.h / export.h / environment.h
│   │   └── yyshm/                # Shared memory abstraction layer: protocol / descriptor / envelope /
│   │                             # segment / provider / attacher / registry / pool /
│   │                             # refcount / allocator / fd_channel / event_notifier / cache_ops
│   └── src/
│       ├── mw/                   # Application layer implementation: middleware / error_code / environment / endpoint /
│       │                         # publisher / subscriber / typed_bus / message / shm_buffer / rpc_*
│       ├── backend/core/         # Self-developed backend (mainline)
│       │   ├── core_backend.cpp/.h   #   Backend assembly: routing, networking, ACL, RPC, stats
│       │   ├── node_context.*        #   uuid / host_id / lifecycle
│       │   ├── topic_matcher.* / topic_registry.* # zenoh-style wildcard matching and subscription table
│       │   ├── router.* / qos_scheduler.* / peer_send_queue.* / dedup_window.h
│       │   ├── chunker.* / frame_codec.* / callback_executor.*
│       │   ├── discovery_manager.*   #   beacon v2, lease, static peer
│       │   ├── shm_plane.* / shm_global_registry.* # Local data plane and global registry
│       │   ├── acl_engine.* / rpc_dispatcher.* / common.*
│       │   └── transport/
│       │       ├── itransport.h
│       │       ├── tcp_transport.*   #     Length-prefixed frame + persistent reconnect
│       │       ├── datagram_transport.* #   UDP unicast / multicast / broadcast
│       │       └── ipc_transport.*   #     UDS same-machine data channel
│       ├── shm/                  # Shared memory implementation (layered by platform)
│       │   ├── common/           #   descriptor / registry / allocator / pool_shm
│       │   ├── posix/fd_channel.cpp  #   AF_UNIX + SCM_RIGHTS
│       │   ├── linux/            #   posix_shm / dmabuf_shm
│       │   ├── android/ashmem_shm.cpp
│       │   ├── qnx/qnx_shm.cpp
│       │   ├── windows/win_shm.cpp
│       │   └── custom/           #   Vendor custom Provider/Attacher slots
│       └── pal/                  # Platform adaptation: pal_socket / pal_time (other primitives conditionally compiled per platform)
├── demo/                         # 17 self-checking demos, each prints PASS/FAIL and returns exit code
│   ├── hello_pubsub.cpp          #   Basic API, wildcards, Message metadata, stats
│   ├── net_pubsub_demo.cpp / comm_demo.cpp / big_frame_demo.cpp
│   ├── qos_demo.cpp / chunked_demo.cpp / shm_demo.cpp / yyshm_pool_demo.cpp
│   ├── rpc_demo.cpp / config_demo.cpp / acl_demo.cpp
│   ├── discovery_demo.cpp / registry_demo.cpp
│   ├── fanout_demo.cpp           #   Same-machine SHM + remote TCP multi-send
│   ├── router_video_demo.cpp     #   router single-entry fanout / history replay value demo (router|pub|sub|joiner)
│   ├── bridge_demo.cpp           #   Cross-subnet bridging: Linux router bridges Android and Windows (router|pub|sub)
│   └── reconnect_demo.cpp        #   Cross-machine zero-config connect by key + crash-restart reconnect
├── apps/
│   └── yymw-router/              # Central router daemon process (DESIGN §18; YYMW_BUILD_ROUTER default ON)
├── bridge/                       # Cross-subnet bridging configs and notes (Linux bridges Android and Windows)
├── catch_test/                   # Catch2 test targets (unit + local/cross-machine e2e, incl. test_inproc_bus)
├── scripts/
│   ├── package.sh                #   Three-platform prebuilt package packaging entry
│   ├── test.sh                   #   Test build/run entry (supports building a single test target)
│   └── pkg/                      #   Integration package CMakeLists / README / USAGE / yymwConfig
├── cmake/                        # QNX toolchain, QNX build patches, find_package templates
├── build-pkg/ / dist/            # Packaging intermediates and dist/yymw integration package
└── .clang-format / .gitignore
```

---

## 3. Public API Quick Start

```cpp
#include "yymw/middleware.h"

yymw::Config cfg = yymw::Config::createDefault();
cfg.node_name = "camera-front";
cfg.net.interfaces = {"192.168.42.1"};              // Dual NIC must explicitly specify
cfg.discovery.unicast_peers = {"192.168.42.129:7400"}; // Fallback when multicast unavailable

auto mw = std::make_unique<yymw::Middleware>();
if (!mw->initialize(cfg)) { return 1; }             // backendName() == "core"

// Subscriptions support zenoh-style wildcards: * one level, **/# any level (including zero)
auto sub = mw->createSubscriber("vehicle/camera/#", [](const yymw::Message& m) {
    // m.topic() / m.seq() / m.transport() / m.data() / m.size()
});
auto pub = mw->createPublisher("vehicle/camera/front/yuv");
pub->publish("hello");

// Zero-copy send: borrow shared memory block when threshold reached and SHM available, else heap buffer fallback
auto buf = pub->borrow(1920 * 1080 * 3);
// ... fill buf.data() ...
pub->publish(std::move(buf));

// In-process typed bus: zero-copy shared_ptr fanout; does not require successful initialize
struct Detection { int x, y; int score; };
auto typedSub = mw->subscribe<Detection>("algo/det", [](const std::shared_ptr<const Detection>& d) {
    // Shares the same object with the publisher; wildcard algo/* matches actual topics
});
auto typedPub = mw->createLocalPublisher<Detection>("algo/det"); // Local only: no encoding, no backend
typedPub->publish(std::make_shared<Detection>(Detection{1, 2, 95}));

// For cross-process/cross-device: supply a Codec (e.g. TrivialCodec<Detection> or custom encode/decode/SHM codec)
// With same-system SHM subscribers it automatically selects ShmFanout: local typed subscribers share the SHM view
// Remote typed subscription: mw->subscribe<T, Codec>(pattern, handler, yymw::SourceMask::All, codec)

mw->flush(1000);
auto st = mw->stats();                              // NodeStats, includes st.topics per-topic metrics
for (const auto& t : st.topics) {
    // t.topic / t.published / t.received / t.dropped / t.dedup_dropped
}

// Shutdown order: components first, then Middleware
sub->shutdown();
pub->shutdown();
mw->shutdown();
```

The library's public configuration API is struct-only: construct/modify `yymw::Config` and call `mw->initialize(cfg)`. JSON config file parsing is owned by the `apps/yymw-router` process via its bundled yypack parser (never enters `libyymw` artifacts or installed headers). Environment variables are applied uniformly through `yymw/environment.h` (`environmentVariables()` / `applyEnvironment(cfg, EnvApplyMode::FillMissing)`). `IBackendManager` can still be injected externally (`Middleware(std::unique_ptr<IBackendManager>)`), but the mainline does not bundle zenoh / nng implementations.

### Error Handling

`yymw/error_code.h` defines global `ErrorCode` (`std::uint32_t` numeric ID, immutable after release): `0` success; `1000~1999` generic, `2000~2999` config, `3000~3999` transport, `4000~4999` discovery, `5000~5999` shared memory, `6000~6999` RPC, `7000~7999` ACL, `8000~8999` chunking/reassembly, `9000~9999` middleware, `9999` unknown. Unregistered values are uniformly treated as `Unknown`.

```cpp
#include "yymw/error_code.h"

auto code = yymw::ErrorCode::ShmAttachFailed;
yymw::error_name(code);               // "ShmAttachFailed"
yymw::error_message(code);            // "Failed to attach shared memory segment"
yymw::format_error(code, "seg=42");   // "[5003 ShmAttachFailed] Failed to attach shared memory segment: seg=42"
// Log stream can output directly: os << code;

yymw::ErrorInfo err{code, "seg=42"};  // Can be saved and printed uniformly: err.message()
auto rpc_code = yymw::to_error_code(yymw::RpcStatus::Timeout); // ErrorCode::RpcTimeout
// RpcResult can also be accessed directly: result.error_code() / result.message()
```

---

## 4. Key Design Decisions

1. **Compile-time backend single choice**`YYMW_TRANSPORT=core` is the only legal value; passing any other value errors at CMake configure time. No runtime "multi-backend switching", avoiding semantic divergence between two sets.
2. **Layering and thread constraints**Core layer does not directly depend on platform socket APIs, uniformly via `pal::*` and `ITransport`; transport threads only send/receive, business callbacks go to callback thread pool, per-subscriber ordering preserved.
3. **Router only faces logical subscribers**`Publisher::publish` → `Router::route` generates a `DeliveryPlan` per subscriber: same-machine SHM / UDS, remote TCP / UDP / multicast; same-machine subscribers already on SHM do not receive network copies, avoiding double delivery.
4. **Discovery is a first-class citizen**Local relies on global registry segment to get node and topic table at startup; cross-machine relies on beacon v2 (topic inline + periodic resend) + stateless MatchPlanner to connect by key, smaller uuid initiates. No central directory copy / gossip / LWW, lease table only judges death. `discovery.scope=local` narrows discovery to the local machine and delegates all cross-device traffic to the router chain (DESIGN §9.5/§18.7).
5. **Zero-config is default, static config can override**When `registry.auto_connect=true` (default), same-machine topic match directly connects to `127.0.0.1:ctrl_port`; cross-machine with no endpoint relies on beacon auto-connect. Fixed topology can be locked with `listen_endpoint` / `connect_endpoint` / `unicast_peers` / ACL; deployments where business nodes must not participate in cross-device discovery use `discovery.scope=local` + `router.peers` (router chain, DESIGN §9.5/§18.7).
6. **Explicit wire format + chunking + dedup**All frames explicitly little-endian serialized, no bare structs on the wire; auto-chunking beyond threshold (UDP single chunk ≤ 1400 B), receiver dedups by `(source_node, msg_id)`, reliable semantics is "connection-internal reliable + dedup", exactly-once not promised.
7. **ACL and metrics built-in**Node name / IP-CIDR / topic three dimensions, deny first; enforced at discovery, connection, subscription, publication, RPC five points, same-machine SHM path also passes ACL. `TopicStats` per-topic stats published / received / dropped / dedup_dropped.
8. **Ordered shutdown**
   Stop components and data plane first, then callback pool and discovery; `flush(timeout_ms)` drains reliable queue, `shutdown()` is idempotent and `Middleware` destructor retains backend before destruction, avoiding callbacks accessing destroyed objects.
9. **Typed in-process bus and per-subscriber delivery plan**
   `LocalBus` is independent of transport backends and lazily created per `Middleware`. Payloads default to `std::shared_ptr<const T>`, zero-copy fanned out to multiple local thread subscribers. On publish it combines local typed subscriber counts with backend `ByteInterest` to select `ShmFanout` (when same-system SHM peers exist, local typed subscribers also receive a zero-copy view into the same SHM payload), `LocalShared` (shared smart pointer + single encode on byte side), or `RemoteOnly` (no local typed subscribers: encode once and send). See `docs/进程内类型化总线设计.md` for details and trade-offs.

---

## 5. Shared Memory and Same-Machine Multi-Send

| Path            | Trigger                                                                                    | Behavior                                                                                                  |
| --------------- | ------------------------------------------------------------------------------------------ | --------------------------------------------------------------------------------------------------------- |
| SHM             | Same machine, same `host_id`, peer declares SHM capability, message ≥ `shm.threshold` | Write shared ring once, all same-machine readers share the same slot (refcount = reader count)            |
| UDS             | Same machine small frame, or peer without SHM capability                                   | `net.ipc_mode="uds"` (default) via Unix domain socket; `"tcp"` / `"off"` falls back to TCP loopback |
| UDP / multicast | Remote and QoS = BestEffort                                                                | Unicast; same-group multiple subscribers send multicast once                                              |
| TCP             | Remote and QoS = Reliable                                                                  | Each Peer has independent send queue and write thread, scheduled by priority                              |

- Two segment types have separate responsibilities: **global registry segment** small and stable (node table, topic summary, heartbeat), **data segment pool** large and high-frequency; merging them would let the registry be dragged by data flow and coarse-grained cleanup on anomalies.
- Data ring organized by publisher, slot header contains `state / seq / payload_len / refcount / timestamp`; writer sets refcount first then sets Ready with release semantics, reader starts from `latest_seq + 1` and filters topics locally.
- Pooling: `ShmPool` resident large segment + fixed slot free stack, fd passed once; `generation` prevents late readers from reading reused slots, `retire_grace_ms` gives attach a window.
- Crash fallback: registry heartbeat + `pid` liveness probe (including startup time to prevent pid reuse) + timeout reclaim; pure RAII cannot cover process crashes, this trio is mandatory not optional.
- Cross-uid scenario (root service ↔ APK): `FdChannel` uses `SO_PEERCRED` to verify uid, requires explicit `allow_any_peer_uid`; Android uses abstract namespace UDS (`"@"` prefix) to avoid directory permission issues.
- The in-process typed bus reuses the existing SHM segment pool: under `ShmFanout`, `shmBufferView()` builds a read-only `ShmBuffer` view from `Message`, kept alive by the `SegmentPtr` refcount; local typed subscribers and same-machine remote peers share the same payload without a second copy.

---

## 6. Auto-Discovery and Zero-Config Connect

| Channel                 | Scope         | Purpose                                                                                                         |
| ----------------------- | ------------- | --------------------------------------------------------------------------------------------------------------- |
| Global registry segment | Same machine  | Get all local nodes and topics at startup, directly handshake to build data plane                               |
| UDP beacon v2           | Same subnet   | Periodically advertise node_id / host_id / endpoints / capabilities / topic summary and version, lease eviction |
| Static unicast peer     | Any reachable | Fallback for multicast-unavailable links (RNDIS / cross-subnet) or fixed topology                               |
| Router chain (scope=local) | Cross-device | With `discovery.scope=local` no beacon is started; same-machine discovery uses the registry, and all cross-device data is relayed via the router chain with static `router.peers` interconnect (DESIGN §9.5/§18.7) |

- Topic changes use incremental `SUB/UNSUB/PUB_ADVERTISE`; `SVC_ADVERTISE` brings RPC service names into advertisement (server → pub, client → sub).
- Static `connect_endpoint` is a persistent reconnect target: on disconnect backoff redial, after reconnect auto-replay subscriptions and RPC services; ACL-rejected closed connections are not redialed.
- Bidirectional confirmation: the party that discovers first must not stop sending beacon; lease timeout and FIN/RST respectively judge `lease_timeout` / `disconnect`.
- Multi-NIC: beacon sends one copy per configured NIC, multicast send/receive explicitly binds `IP_MULTICAST_IF`, avoiding "local works, remote doesn't".
- Cross-device all-through-router (`discovery.scope=local` + `router.peers`): business nodes get zero cross-device configuration and zero cross-device direct-connection paths (attack surface shrinks to the ports exposed by the router only); the router chain reconnects persistently and converges automatically, at the cost of cross-device availability being bound to the chain and latency growing with chain depth. Deployment form: one router per device.
- Test convention: `registry.auto_connect` is on by default, shared registry segment causes parallel ctest to falsely connect on topic collision; e2e tests must explicitly set `false`, and use independent `segment_name` and exclusive topic prefix.

---

## 7. Config Quick Reference

`libyymw` accepts `yymw::Config` structs only; the `yymw-router` process parses config files with its bundled yypack JSON macros (supports `//` and `/* */` comments, missing fields keep preset values, unknown keys ignored, invalid enums keep previous values, section/field errors warn and are isolated). Runtime environment variables share one entry point in `yymw/environment.h` (6 library variables: `YYMW_LOG`, `YYMW_HOST_ID`, `YYMW_REGISTRY_DIR`, `YYMW_IPC_DIR`, `YYMW_ENABLE_QNX_TYPED_MEM`, `YYMW_QNX_TYPED_MEM_PATH`); default `FillMissing` precedence: explicit C++/JSON value > env var > compiled default/OS probe.

```jsonc
{
  "node": { "name": "camera-front", "host_id": "" },
  "net": {
    "interfaces": ["192.168.42.1"],
    "tcp_listen": "0.0.0.0:7447",
    "ipc_mode": "uds",
    "ipc_rcvbuf_bytes": 4194304
  },
  "discovery": {
    "enabled": true,
    "scope": "all",
    "mcast_group": "239.255.42.1", "mcast_port": 7400,
    "unicast_peers": ["192.168.42.129:7400"]
  },
  "node_role": { "system_id": "", "router": false },
  "router": {
    "enabled": false, "advertise": true, "control_services": true,
    "peers": []
  },
  "relay": { "enabled": true, "fanout": "shm", "direct_fallback": true },
  "registry": {
    "enabled": true, "segment_name": "yymw_registry",
    "heartbeat_ms": 1000, "dead_ms": 3000, "auto_connect": true
  },
  "shm": {
    "mode": "auto", "threshold": 4096,
    "alloc_mode": "pooled", "pool_slot_size": 8388608, "pool_slot_count": 8,
    "fallback_copy": true, "allow_any_peer_uid": false
  },
  "chunked": { "enabled": true, "threshold": 2048, "chunk_size": 1400 },
  "qos": {
    "default": { "reliability": "reliable", "history": "keep_last", "depth": 64 },
    "topics": [
      { "pattern": "vehicle/camera/**", "reliability": "best_effort", "transport": "mcast" },
      { "pattern": "vehicle/control/#", "reliability": "reliable", "priority": 9 }
    ]
  },
  "acl": {
    "allow_nodes": ["camera-*", "display-*"],
    "deny_nodes": [], "allow_cidrs": ["192.168.42.0/24"],
    "deny_topics": ["secret/**"], "allow_topics": []
  },
  "rpc": { "default_timeout_ms": 10000 },
  "inproc": {
    "enabled": true, "workers": 1, "queue_capacity": 1024,
    "overflow": "drop_oldest", "pool_capacity": 0, "enable_frame_pool": true
  }
}
```

Minimal deployment for cross-device all-through-router (device B router; device A similar with `peers` pointing to the peer; business nodes only need the same `discovery.scope`, no cross-device parameters at all):

```jsonc
{
  "node": { "name": "yymw-router", "uuid": "", "host_id": "" },
  "net": { "tcp_listen": "0.0.0.0:7447" },
  "node_role": { "router": true, "system_id": "dev-b" },
  "discovery": { "scope": "local" },
  "router": { "enabled": true, "peers": ["192.168.42.1:7447"] },
  "relay": { "enabled": true, "fanout": "shm" }
}
```

Endpoint format: `tcp/192.168.42.1:7447`, `udp/...`, `mcast/239.255.0.1:7400@if=eth0`, `shm/domain0`, `ipc//tmp/xx.sock`.

---

## 8. Documentation Index

| Document                                                                    | Content                                                                                                                                                                                                        |
| --------------------------------------------------------------------------- | -------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| [`docs/设计文档.md`](docs/设计文档.md)                                     | Design baseline and hard constraints: goals/non-goals, overall architecture, public headers, pub-sub, transport, SHM, RPC, discovery, PAL, global config, ACL, pitfall list, class list, test plan, milestones, central router yymw-router (§18), in-process typed bus (§5.7), logging & version API (§4.7) |
| [`docs/进程内类型化总线设计.md`](docs/进程内类型化总线设计.md)             | In-process typed message bus design: LocalBus / TypedPublisher / Codec / ShmFanout / APIs and implementation record (§14) |
| [`docs/已实现功能.md`](docs/已实现功能.md)                                 | Currently implemented feature list (incl. yymw-router / fixed relay single-entry fanout / HistoryStore history replay / in-process typed bus / PubScope / logging & version API) |
| [`docs/待实现功能.md`](docs/待实现功能.md)                                 | Future roadmap: OPT-02~05 status, standalone feature plans, registry follow-ups and risks |
| [`docs/缺陷与问题记录.md`](docs/缺陷与问题记录.md)                         | Bug/defect log: symptoms, causes, fixes, known unresolved issues and troubleshooting notes |
| [`docs/archive/`](docs/archive/)                                           | Archived pending-review proposals (registry-unavailable fix & registryless interconnect) |
| [`scripts/pkg/USAGE.md`](scripts/pkg/USAGE.md)                             | `scripts/package.sh` produced `dist/yymw` integration package usage guide (headers, static/dynamic libs, `find_package(yymw)`)                                                                           |

---

## 9. Relationship with Existing Projects

- `middleware/libmw`: follows the `Middleware / Publisher / Subscriber / RpcServer / RpcClient` layering and PIMPL style; `yymw` does not depend on or modify that directory.
- `yytools/libyytools/src/share_memory.cpp`: POSIX/SysV create, `mmap`, signal cleanup logic serves as reference for `yyshm::PosixProvider`; does not directly link yytools.
- `backend-thirdparty` branch: final state of third-party zenoh / nng backends, archive and comparison only, not merged into mainline.
- Prebuilt packages: `scripts/package.sh` produces `dist/yymw/{include,lib/<platform>,cmake/yymw}`, with `MANIFEST.txt` containing source commit and sha256; downstream integrates via `find_package(yymw)`.

---

## 10. Build, Test and Verification Records

### Linux

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
      -DYYMW_BUILD_EXAMPLES=ON -DYYMW_BUILD_TESTS=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
```

27 test targets are independent; when only caring about a specific module, no need to rebuild everything:

```bash
./scripts/test.sh --list          # List all test targets
./scripts/test.sh acl             # Prefix match, only build and run test_acl / test_acl_runtime
./scripts/test.sh -j8 qos rpc     # Multiple modules
./scripts/test.sh                 # Full build + full ctest
```

> Catch2 uses "single-point implementation body expansion + precompiled header reuse": `CATCH_CONFIG_MAIN` is only defined in `catch_test/catch_main.cpp`, `catch.hpp` is precompiled once by `CatchPch` for targets to `REUSE_FROM`. Never re-`#define CATCH_CONFIG_MAIN` in test source files — that makes the macro set of that TU inconsistent with the PCH, GCC silently discards the PCH and falls back to full parsing (single TU degrades from ~2 s to ~21 s).

Self-checking demos (located in `build/output/bin` after build):

```bash
./hello_pubsub            # Basic API / wildcards / stats
./fanout_demo pub         # Open another terminal: ./fanout_demo local, ./fanout_demo remote
./reconnect_demo pc dev 47001 192.168.42.129:47002 45   # Cross-machine zero-config connect + crash reconnect
```

### Cross-subnet Bridging (Linux bridges Android and Windows)

Scenario: a Linux host with two NICs — USB RNDIS (`192.168.42.1`) ↔ Android, LAN (`10.75.50.193`) ↔
Windows. Android and Windows are on different subnets and cannot talk directly. Run a
`yymw-router` (router role + fixed relay) on Linux; Android / Windows each run one business node,
connecting to the Linux router via a static `connect_endpoint`. The router relays across systems
by `system_id` difference: Android pub → router → Windows sub, Windows pub → router → Android sub.

Three roles (one per host):

```bash
# 1) Linux: start the router (daemon, listens on 0.0.0.0 reachable from both NICs)
./build/output/bin/bridge_demo router --listen tcp/0.0.0.0:7447

# 2) Windows: subscriber (via LAN to Linux)
ssh win10 "bridge_demo.exe sub --connect tcp/10.75.50.193:7447 --expect 10 --tag win"

# 3) Android: publisher (via RNDIS to Linux)
adb shell "/data/local/tmp/bridge_demo pub --connect tcp/192.168.42.1:7447 --count 10 --tag android"
```

Reverse direction (Windows publishes, Android subscribes) just swaps `pub`/`sub` and `--tag`.
You can also use `bridge/*.json` configs + `yymw-router --config` (`router_linux.json` /
`node_android.json` / `node_win.json`); all three sides disable SHM / registry / discovery and
use pure TCP static connections.

Special cases and constraints:

- **Star topology** (Android / Windows both connect directly to the Linux router), not a router
  chain; route depth = 1, cross-subnet latency is a single hop. Listening on `0.0.0.0` lets both
  NICs connect in.
- **Business nodes need zero cross-device config**: each only needs one `connect_endpoint` to the
  Linux router, with discovery / registry / SHM disabled (`discovery.enabled=false`,
  `registry.enabled=false`, `shm.mode=disabled`) — deterministic, no multicast dependency.
- **Cross-system always copies**: `relay.fanout="copy"` (no SHM across hosts); large frames go
  over TCP streaming + length prefix, no chunking. Same-machine segments can enable SHM
  zero-copy; cross-subnet segments still copy over TCP.
- **Availability depends on the Linux router**: if the router dies, cross-subnet data stops
  (same-machine is unaffected); recovery relies on persistent reconnect of `connect_endpoint`.
- **`system_id` must explicitly differ on the two sides**: Android / Windows nodes each set
  `system_id` (e.g. `android` / `win`); the router judges cross-system relay by it. Defaults to
  `host_id`, which also differs across hosts, but explicit is clearer.

### Prebuilt Packages

```bash
./scripts/package.sh                                   # Default linux-x64
./scripts/package.sh --platform linux-x64 --platform android-arm64 --platform qnx-aarch64
```

Android needs `ANDROID_NDK`, QNX needs `HQX_TOOLCHAIN_PATH`; on Android `ctest` cannot run on host, must `adb push` binaries and run on board.

### Local Verification Conclusions

Environment: Linux x86_64 / GCC 13 / CMake 3.20+; Android arm64-v8a (NDK r27d, device `27a0dc4f01234567`); cross-machine PC `192.168.42.1` ↔ board `rndis0 192.168.42.129`; Windows 10 (mingw i686 cross-compile, static PE32).

| Verification Item                           | Result                                                                                                                                                                                                  |
| ------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Linux ctest                                 | 32/32 all green (multiple consecutive rounds), including fanout / RPC / ACL / registry crash cleanup / topic directory e2e / router relay / router chain (scope=local + peers)                                                                                          |
| Linux demo                                  | 13 self-checking demos all PASS (incl. real-machine bidirectional verification of `bridge_demo` cross-subnet bridging)                                                                                       |
| Android                                     | 20/20 tests + 11/11 demos all PASS                                                                                                                                                                      |
| Cross-machine comprehensive                 | `comm_demo`, 4 MB `big_frame_demo`, `fanout_demo` three-node real-machine all PASS (board pub zero-copy → board local `via=shm` + PC remote `via=tcp`, byte-by-byte verified)                |
| Cross-subnet bridging                       | `bridge_demo` Linux router bridges Android (`192.168.42.129`) and Windows (`10.75.50.208`): Android pub → Windows sub 10/10, Windows pub → Android sub 10/10, bidirectional PASS |
| Zero-config + crash reconnect               | No `connect_endpoint`, only beacon connects by key; `kill -9` board then ~5 s judged offline, restart (new uuid) first beacon auto-rebuilds, PC `recv_peer=34`, board `recv_peer=25`, both PASS |
| Same-machine zero-config topic auto-connect | Registry slot v2 (pub/sub topic inline) + periodic scan match connect, auto-rebuild after node restart                                                                                                  |
| ACL runtime                                 | Discovery / connection / subscription / publication / RPC five points all hooked; covered by `test_acl_runtime` and `acl_demo`                                                                      |
| Per-topic stats                             | `mw.stats().topics` fills published / received / dropped / dedup_dropped                                                                                                                              |
| In-process typed bus                        | `test_inproc_bus` 9 cases / 188 assertions all green: config parse / LocalBus fanout & wildcard / FIFO & reentrancy / overflow & exception / lifetime & frame pool / local typed zero-encode / typed+byte single encode / cross-TCP remote typed subscription / SHM Fanout local view sharing |
| Windows on-device                           | **Win10 regression 31/31 all pass**. SHM data plane ported (CreateFileMappingA named mapping + PooledProvider/Attacher); zero-config auto-discovery + SHM fanout zero-copy fully functional; network plane (TCP/UDP/multicast/discovery/UDS-loopback IPC/router relay/history) also verified |

> QNX code adapted for GCC 8.3 / C++17 and compiles ready, target-machine dual-process joint debugging pending; Windows SHM data plane and global registry now ported (CreateFileMappingA named mapping, cross-process attach by name — no fd passing needed), Win10 on-device 31/31 tests all green.

---

## 11. Known Boundaries and Follow-ups

- **Not implemented**: WebSocket transport (config field retained), forwarder auto-election and failover (OPT-04, on-demand once fixed router form exists), disk-persistent history backend (`IHistoryBackend` reserved). Landed: relay aggregation subscription / single TCP entry fanout, central `yymw-router` daemon, in-memory history replay query (`docs/设计文档.md` §18, `docs/待实现功能.md`); in-process typed bus Phase 1 + Phase 2 core (`docs/进程内类型化总线设计.md` §14; `publishErased/subscribeErased`, `DeliveryPlan` cache, `Frame<T>` zero-allocation handles, §13 auth key deferred).
- **Not promised**: cross-internet NAT traversal, TLS/encryption, disk persistence, exactly-once; reliable semantics is "connection-internal reliable + receiver dedup".
- **Platforms**: QNX real machine pending verification; Windows SHM data plane and global registry fully ported (CreateFileMappingA, cross-process attach by name, Win10 31/31 all pass); Android SHM and registry compiled per `YYMW_SHM_ASHMEM` / `YYMW_SHM_FD_CHANNEL` switches.
- **Concurrency tests**: cases involving same-machine registry must isolate `segment_name` and topic prefix, and explicitly disable `registry.auto_connect`.
