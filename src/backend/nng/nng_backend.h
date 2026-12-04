#pragma once
// =============================================================================
// yymw nng transport backend — injectable IBackendManager implementation.
//
// Mirrors the zenoh backend's public shape (constructor digests Config,
// create_nng_backend factory) but is a fully independent, additive module:
// it does NOT touch any zenoh source. Upper layers (Publisher/Subscriber/
// RpcServer/RpcClient/Middleware) are used unchanged.
//
// Transport model (nng v2.1.0):
//   - Publisher :  one shared nng PUB socket bound to Config.listen_endpoint;
//                  every topic is framed on the wire and fans out to all
//                  connected subscribers.
//   - Subscriber:  per-subscriber nng SUB socket dialing Config.connect_endpoint
//                  (the publisher's listen address); a recv thread demuxes by
//                  topic and invokes the handler.
//   - RpcServer :  nng REP socket bound to Config.rpc_listen_endpoint.
//   - RpcClient :  nng REQ socket dialing Config.rpc_connect_endpoint.
//   - Dialers auto-reconnect (NNG_OPT_RECONNMINT/MAXT); no app-level chunking is
//     required because nng streams large messages natively, but the middleware
//     chunking path still works transparently if Config.chunked.enabled is on.
//
// SHM is intentionally NOT implemented in this first pass: allocate_shm()
// returns false and shm_threshold() reports SIZE_MAX, so Publisher::borrow()
// falls back to heap buffers and publish(ShmBuffer&&) copies-and-sends. The
// shared-memory plane is the next adaptation step.
//
// Discovery / liveness (nng has no scouting, so the backend supplies it):
//   - beacon : a dedicated PUB socket on Config.discovery.listen_endpoint
//              broadcasts {node_id, host_id, data endpoint, metadata} every
//              beacon_ms; a SUB socket dials every Config.discovery.peers entry.
//   - alive  : beacon received for an unknown / expired peer, or its metadata,
//              endpoint or host_id changed  -> on_alive.
//   - dead   : connection-level removal (FIN/RST, via nng_pipe_notify) fires
//              on_dead("disconnect") immediately; a peer silent for lease_ms
//              (frozen host, network black hole, power loss) is reaped by a
//              lease scanner -> on_dead("lease_timeout").
//   - scope  : peer.host_id == my host_id  => "local" (plane "shm"), else
//              "remote" (plane "net"). ipc/inproc transports force "local".
//   - reconnect: dialers auto-reconnect; a pipe ADD_POST triggers an immediate
//              beacon so the peer re-announces without waiting a full period.
// =============================================================================

#include <memory>
#include <string>

#include "yymw/backend.h"

namespace yymw {

class NngBackend final : public IBackendManager
{
public:
    explicit NngBackend(const Config& config);
    ~NngBackend() override;

    NngBackend(const NngBackend&) = delete;
    NngBackend& operator=(const NngBackend&) = delete;

    bool initialize() override;
    void shutdown() override;

    [[nodiscard]] bool is_initialized() const override;
    [[nodiscard]] const Config& get_config() const override;

    [[nodiscard]] const char* backend_name() const override;
    [[nodiscard]] ShmMode effective_shm_mode() const override;
    [[nodiscard]] yyshm::ShmCapability shm_capability() const override;
    [[nodiscard]] yyshm::Provider* shm_provider() override;

    std::unique_ptr<IPublisherBackend> create_publisher(const std::string& topic) override;
    std::unique_ptr<ISubscriberBackend> create_subscriber(
        const std::string& topic, Subscriber::MessageHandler handler) override;
    std::unique_ptr<ISubscriberBackend> create_subscriber(
        const std::string& topic, Subscriber::MessageHandler handler,
        const std::string& connect_endpoint) override;
    std::unique_ptr<IRpcServerBackend> create_rpc_server(
        const std::string& service, std::function<std::string(const std::string&)> handler) override;
    std::unique_ptr<IRpcClientBackend> create_rpc_client(const std::string& service) override;

    bool enable_discovery(const std::string& metadata, PeerAliveHandler on_alive,
                          PeerDeadHandler on_dead) override;
    bool update_discovery_metadata(const std::string& metadata) override;
    void disable_discovery() override;

    // ---- internal access for the component backends ----
    /// Shared PUB socket id (0 if not bound). Reconstructed to nng_socket in the
    /// .cpp so nng.h never leaks into this header.
    [[nodiscard]] int pub_socket() const;

private:
    struct Impl;
    std::unique_ptr<Impl> pimpl_;
};

std::unique_ptr<IBackendManager> create_nng_backend(const Config& config);

}  // namespace yymw
