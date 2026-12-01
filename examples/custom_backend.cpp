// ======================================================================
// 自定义传输后端注入示例（可运行）
//
// 传输层默认是 zenoh；厂商/项目可用自有协议（zmq / nng / 共享内存
// 环形队列 / 厂商私有总线……）实现 IBackendManager 及其四个组件
// 接口，然后注入 Middleware —— yymw 上层（Publisher/Subscriber/
// RpcServer/RpcClient）完全不用改。
//
// 本示例实现一个进程内回环传输（publish 直接投递给本进程的
// subscriber，RPC 直接调用本地 handler），演示最小适配层写法。
//
// 与共享内存注入（examples/custom_shm_plugin.cpp）可以自由组合：
//   - 默认 zenoh + 注入 SHM
//   - 注入传输 + 默认 SHM / 注入 SHM
// ======================================================================

#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "yymw/backend.h"
#include "yymw/message.h"
#include "yymw/middleware.h"
#include "yymw/publisher.h"
#include "yymw/rpc_client.h"
#include "yymw/rpc_server.h"
#include "yymw/shm_buffer.h"
#include "yymw/subscriber.h"

namespace {

// ----------------------------------------------------------------------
// 回环状态：由 LoopbackBackend 持有，组件后端共享访问
// ----------------------------------------------------------------------
struct LoopbackState
{
    std::mutex mutex;
    std::unordered_map<std::string, std::vector<yymw::Subscriber::MessageHandler>> topics;
    std::unordered_map<std::string, std::uint64_t> received_counts;
    std::unordered_map<std::string, std::function<std::string(const std::string&)>> services;
};

class LoopbackPublisher final : public yymw::IPublisherBackend
{
public:
    explicit LoopbackPublisher(std::shared_ptr<LoopbackState> state, std::string topic)
        : state_(std::move(state)), topic_(std::move(topic))
    {
    }

    bool publish(const void* data, std::size_t size) override
    {
        auto msg = yymw::Message::make_copy(data, size, topic_, ++seq_);
        deliver(msg);
        return true;
    }

    bool publish(yymw::ShmBuffer&& buffer) override
    {
        auto msg = yymw::Message::make_copy(buffer.data(), buffer.size(), topic_, ++seq_);
        buffer.release();
        deliver(msg);
        return true;
    }

    // 本示例不实现 SHM；返回 false 时 Publisher 自动回退堆缓冲
    bool allocate_shm(std::size_t, yymw::ShmBuffer&, std::string*) override { return false; }

    [[nodiscard]] std::size_t shm_threshold() const override { return SIZE_MAX; }
    void shutdown() override {}
    [[nodiscard]] std::uint64_t published_count() const override
    {
        return published_;
    }
    [[nodiscard]] std::uint64_t shm_published_count() const override { return 0; }
    [[nodiscard]] std::uint64_t alloc_failures() const override { return 0; }

private:
    void deliver(const yymw::Message& msg)
    {
        std::lock_guard<std::mutex> lk(state_->mutex);
        auto it = state_->topics.find(topic_);
        if (it != state_->topics.end()) {
            auto& counters = state_->received_counts[topic_];
            for (auto& handler : it->second) {
                handler(msg);
                ++counters;
            }
        }
        ++published_;
    }

    std::shared_ptr<LoopbackState> state_;
    std::string topic_;
    std::uint64_t seq_ = 0;
    std::uint64_t published_ = 0;
};

class LoopbackSubscriber final : public yymw::ISubscriberBackend
{
public:
    LoopbackSubscriber(std::shared_ptr<LoopbackState> state, std::string topic,
                       yymw::Subscriber::MessageHandler handler)
        : state_(std::move(state)), topic_(std::move(topic))
    {
        std::lock_guard<std::mutex> lk(state_->mutex);
        state_->topics[topic_].push_back(std::move(handler));
    }

    void shutdown() override
    {
        std::lock_guard<std::mutex> lk(state_->mutex);
        state_->topics.erase(topic_);
    }

    [[nodiscard]] std::uint64_t received_count() const override
    {
        std::lock_guard<std::mutex> lk(state_->mutex);
        auto it = state_->received_counts.find(topic_);
        return it != state_->received_counts.end() ? it->second : 0;
    }
    [[nodiscard]] std::uint64_t shm_received_count() const override { return 0; }
    [[nodiscard]] std::uint64_t attach_failures() const override { return 0; }
    [[nodiscard]] std::uint64_t duplicate_dropped() const override { return 0; }

private:
    std::shared_ptr<LoopbackState> state_;
    std::string topic_;
};

class LoopbackRpcServer final : public yymw::IRpcServerBackend
{
public:
    LoopbackRpcServer(std::shared_ptr<LoopbackState> state, std::string service,
                      std::function<std::string(const std::string&)> handler)
        : state_(std::move(state)), service_(std::move(service))
    {
        std::lock_guard<std::mutex> lk(state_->mutex);
        state_->services[service_] = std::move(handler);
    }

    void shutdown() override
    {
        std::lock_guard<std::mutex> lk(state_->mutex);
        state_->services.erase(service_);
    }

private:
    std::shared_ptr<LoopbackState> state_;
    std::string service_;
};

class LoopbackRpcClient final : public yymw::IRpcClientBackend
{
public:
    LoopbackRpcClient(std::shared_ptr<LoopbackState> state, std::string service)
        : state_(std::move(state)), service_(std::move(service))
    {
    }

    std::string call(const std::string& request, std::uint64_t /*timeout_ms*/) override
    {
        std::lock_guard<std::mutex> lk(state_->mutex);
        auto it = state_->services.find(service_);
        return it != state_->services.end() ? it->second(request) : std::string();
    }

    void call_async(const std::string& request,
                    std::function<void(const std::string&)> reply,
                    std::uint64_t timeout_ms = 10000) override
    {
        reply(call(request, timeout_ms));
    }

    void shutdown() override {}

private:
    std::shared_ptr<LoopbackState> state_;
    std::string service_;
};

// ----------------------------------------------------------------------
// 传输后端本体
// ----------------------------------------------------------------------
class LoopbackBackend final : public yymw::IBackendManager
{
public:
    bool initialize() override
    {
        state_ = std::make_shared<LoopbackState>();
        initialized_ = true;
        return true;
    }

    void shutdown() override
    {
        std::lock_guard<std::mutex> lk(state_->mutex);
        state_->topics.clear();
        state_->services.clear();
        initialized_ = false;
    }

    [[nodiscard]] bool is_initialized() const override { return initialized_; }
    [[nodiscard]] const yymw::Config& get_config() const override { return config_; }

    [[nodiscard]] const char* backend_name() const override { return "loopback"; }

    // 回环传输不涉及 SHM
    [[nodiscard]] yymw::ShmMode effective_shm_mode() const override
    {
        return yymw::ShmMode::Disabled;
    }
    [[nodiscard]] yyshm::ShmCapability shm_capability() const override { return {}; }
    [[nodiscard]] yyshm::Provider* shm_provider() override { return nullptr; }

    std::unique_ptr<yymw::IPublisherBackend> create_publisher(const std::string& topic) override
    {
        return std::make_unique<LoopbackPublisher>(state_, topic);
    }

    std::unique_ptr<yymw::ISubscriberBackend> create_subscriber(
        const std::string& topic, yymw::Subscriber::MessageHandler handler) override
    {
        return std::make_unique<LoopbackSubscriber>(state_, topic, std::move(handler));
    }

    std::unique_ptr<yymw::IRpcServerBackend> create_rpc_server(
        const std::string& service,
        std::function<std::string(const std::string&)> handler) override
    {
        return std::make_unique<LoopbackRpcServer>(state_, service, std::move(handler));
    }

    std::unique_ptr<yymw::IRpcClientBackend> create_rpc_client(const std::string& service) override
    {
        return std::make_unique<LoopbackRpcClient>(state_, service);
    }

private:
    yymw::Config config_;
    std::shared_ptr<LoopbackState> state_;
    bool initialized_ = false;
};

}  // namespace

int main()
{
    // 注入自定义传输后端：所有权由 Middleware 接管
    yymw::Middleware mw(std::make_unique<LoopbackBackend>());

    if (!mw.initialize(yymw::Config::create_default())) {
        std::fprintf(stderr, "initialize failed\n");
        return 1;
    }
    std::printf("backend=%s\n", mw.backend_name());

    std::uint64_t received = 0;
    auto sub = mw.create_subscriber("demo/loopback",
                                    [&received](const yymw::Message& msg) {
                                        ++received;
                                        std::printf("recv: %.*s\n", static_cast<int>(msg.size()),
                                                    static_cast<const char*>(msg.data()));
                                    });
    auto pub = mw.create_publisher("demo/loopback");

    pub->publish("hello", 5);
    pub->publish(std::string("loopback"));

    auto server = mw.create_rpc_server("echo", [](const std::string& req) {
        return "echo: " + req;
    });
    auto client = mw.create_rpc_client("echo");
    std::printf("rpc: %s\n", client->call("ping").c_str());

    std::printf("received=%llu published=%llu\n",
                static_cast<unsigned long long>(received),
                static_cast<unsigned long long>(pub->published_count()));

    pub->shutdown();
    sub->shutdown();
    server->shutdown();
    client->shutdown();
    mw.shutdown();
    return 0;
}
