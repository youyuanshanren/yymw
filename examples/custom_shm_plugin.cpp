// ======================================================================
// 第三方共享内存注入示例（可运行）
//
// 场景：同一 SoC 上 Android 与 Linux 通过厂商共享内存通信，只有物理
//       地址与门铃，没有 fd、没有可互见的文件系统。
//
// 注入方式（与传输层注入 IBackendManager 同一套思路）：
//   1. 实现 yyshm::Provider（分配端）与 yyshm::Attacher（映射端）；
//   2. 填入 Config::shm.custom_provider / custom_attacher；
//   3. yymw 强制走 External 路径并优先使用注入的实现。
//
// 对端进程（另一个 OS）不注入 provider，只需注册 Attacher，并在
// 配置里写 "protocols": ["custom:0x10001"]（custom:<协议编号>）。
//
// 本示例为了让代码可直接运行，用进程内 malloc 模拟厂商分配器；
// 真实厂商实现替换为 ioctl/mmap/门铃即可。
//
// 实现要点：
//   1. protocol 使用 CustomBase 之后的编号；
//   2. 描述符 flags 置 AddressValid | CrossOs | NoRefcount；
//   3. address 放物理地址（示例中为进程内地址），event_id 放门铃编号；
//   4. 非一致性互连需提供 CacheOps，跨核通知需提供 EventNotifier。
// ======================================================================

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

#include "yymw/middleware.h"
#include "yymw/publisher.h"
#include "yyshm/attacher.h"
#include "yyshm/registry.h"
#include "yyshm/segment.h"

namespace {

constexpr std::uint32_t kVendorProtocol = 0x10001;

/************************************************************************
 * @brief 分配端 — 模拟厂商共享内存分配器
 ************************************************************************/
class VendorProvider final : public yyshm::Provider
{
public:
    [[nodiscard]] yyshm::Protocol protocol() const override
    {
        return static_cast<yyshm::Protocol>(kVendorProtocol);
    }

    [[nodiscard]] bool supports_fd_passing() const override { return false; }

    [[nodiscard]] bool supports_name_attach() const override { return false; }

    [[nodiscard]] bool is_pooled() const override { return false; }

    bool init(const yyshm::ProviderConfig& cfg, std::string* err) override
    {
        cfg_ = cfg;
        if (err != nullptr) {
            err->clear();
        }
        // 真实实现：ioctl(cfg.device, VENDOR_ALLOC) / mmap / 门铃注册
        return true;
    }

    bool allocate(std::size_t size, yyshm::Descriptor& desc, void** out_ptr) override
    {
        // 真实实现：向厂商驱动申请一段物理连续内存并返回物理地址
        void* ptr = std::malloc(size);
        if (ptr == nullptr) {
            return false;
        }

        desc = yyshm::Descriptor{};
        desc.finalize();
        desc.protocol = kVendorProtocol;
        desc.flags = yyshm::desc_flags::kAddressValid | yyshm::desc_flags::kCrossOs |
                     yyshm::desc_flags::kNoRefcount;
        desc.address = reinterpret_cast<std::uint64_t>(ptr);  // 真实实现为物理地址
        desc.event_id = next_event_id_++;
        desc.offset = 0;
        desc.length = size;
        desc.generation = ++generation_;
        *out_ptr = ptr;

        std::lock_guard<std::mutex> lk(mutex_);
        live_[desc.address] = ptr;
        return true;
    }

    void deallocate(const yyshm::Descriptor& desc) override
    {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = live_.find(desc.address);
        if (it != live_.end()) {
            std::free(it->second);
            live_.erase(it);
        }
    }

    [[nodiscard]] std::size_t available() const override { return cfg_.segment_size; }

    void shutdown() override
    {
        std::lock_guard<std::mutex> lk(mutex_);
        for (auto& kv : live_) {
            std::free(kv.second);
        }
        live_.clear();
    }

    [[nodiscard]] const yyshm::ProviderConfig& config() const override { return cfg_; }

private:
    yyshm::ProviderConfig cfg_;
    std::uint64_t generation_ = 0;
    std::uint64_t next_event_id_ = 1;
    mutable std::mutex mutex_;
    std::unordered_map<std::uint64_t, void*> live_;
};

/************************************************************************
 * @brief 已映射段 — 进程内模拟
 *
 * 真实跨 OS 实现里 attach() 是按 desc.address 做厂商地址映射。
 ************************************************************************/
class VendorSegment final : public yyshm::Segment
{
public:
    VendorSegment(yyshm::Descriptor desc, void* base)
        : desc_(desc), base_(base)
    {
    }

    [[nodiscard]] const yyshm::Descriptor& descriptor() const override { return desc_; }
    [[nodiscard]] void* base() override { return base_; }
    [[nodiscard]] const void* base() const override { return base_; }
    [[nodiscard]] void* data() override { return static_cast<char*>(base_) + desc_.offset; }
    [[nodiscard]] const void* data() const override
    {
        return static_cast<const char*>(base_) + desc_.offset;
    }
    [[nodiscard]] std::size_t size() const override { return desc_.length; }
    [[nodiscard]] std::size_t segment_size() const override { return desc_.length; }
    [[nodiscard]] bool writable() const override { return !desc_.has(yyshm::desc_flags::kReadOnly); }
    [[nodiscard]] yyshm::Protocol protocol() const override { return desc_.protocol_enum(); }
    [[nodiscard]] std::uint64_t generation() const override { return desc_.generation; }
    [[nodiscard]] int native_fd() const override { return -1; }
    void retain() override {}
    void release() override {}
    [[nodiscard]] std::uint64_t refcount() const override { return 1; }

private:
    yyshm::Descriptor desc_;
    void* base_;
};

/************************************************************************
 * @brief 映射端 — 对端进程必须有对应实现
 ************************************************************************/
class VendorAttacher final : public yyshm::Attacher
{
public:
    [[nodiscard]] yyshm::Protocol protocol() const override
    {
        return static_cast<yyshm::Protocol>(kVendorProtocol);
    }

    [[nodiscard]] bool can_attach(const yyshm::Descriptor& desc) const override
    {
        return desc.protocol == kVendorProtocol && desc.has(yyshm::desc_flags::kAddressValid);
    }

    yyshm::SegmentPtr attach(const yyshm::Descriptor& desc, const yyshm::AttachOptions&,
                             std::string* err) override
    {
        if (!can_attach(desc) || desc.address == 0) {
            if (err != nullptr) {
                *err = "vendor: descriptor is not a valid vendor segment";
            }
            return nullptr;
        }
        // 真实实现：按物理地址建立厂商映射（mmap / ioremap）
        void* base = reinterpret_cast<void*>(static_cast<std::uintptr_t>(desc.address));
        return std::make_shared<VendorSegment>(desc, base);
    }
};

}  // namespace

int main(int argc, char** argv)
{
    // 1. 构造厂商共享内存实现
    auto provider = std::make_shared<VendorProvider>();
    auto attacher = std::make_shared<VendorAttacher>();

    // 2. 注入配置：非空即强制 External 路径并优先使用
    yymw::Config cfg = yymw::Config::create_default();
    cfg.uuid = "vendor-shm-demo";
    cfg.peer_mode = true;
    // zenoh-pico（Android 等）peer 模式无端点时组播 scout 可能失败，
    // 默认监听 loopback；跨设备部署传对端端点：yymw_custom_plugin tcp/192.168.x.x:7447
    if (argc > 1) {
        cfg.connect_endpoint = argv[1];
    } else {
        cfg.listen_endpoint = "tcp/127.0.0.1:17500";
    }
    cfg.shm.mode = yymw::ShmMode::External;
    cfg.shm.custom_provider = provider;
    cfg.shm.custom_attacher = attacher;
    cfg.shm.threshold = 1024;

    // 3. 默认 zenoh 传输 + 注入的厂商共享内存
    yymw::Middleware mw;
    if (!mw.initialize(cfg)) {
        std::fprintf(stderr, "initialize failed\n");
        return 1;
    }

    std::printf("backend=%s shm=%s\n", mw.backend_name(),
                yymw::shm_mode_name(mw.effective_shm_mode()));

    auto pub = mw.create_publisher("demo/vendor-shm");
    if (!pub) {
        return 1;
    }

    // 4. borrow() 达到 threshold 时会调用注入的 VendorProvider::allocate
    const std::size_t kSize = 1u << 20;
    for (int i = 0; i < 10; ++i) {
        auto buffer = pub->borrow(kSize);
        std::memset(buffer.data(), 'A' + (i % 26), buffer.size());
        pub->publish(std::move(buffer));
        std::printf("frame %d: shm=%s protocol=vendor(0x%x)\n", i,
                    pub->shm_published_count() > 0 ? "yes" : "no", kVendorProtocol);
    }

    std::printf("published=%llu shm=%llu alloc_fail=%llu\n",
                static_cast<unsigned long long>(pub->published_count()),
                static_cast<unsigned long long>(pub->shm_published_count()),
                static_cast<unsigned long long>(pub->alloc_failures()));

    pub->shutdown();
    mw.shutdown();
    return 0;
}
