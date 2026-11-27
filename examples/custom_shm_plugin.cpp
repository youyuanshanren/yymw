// ======================================================================
// 第三方共享内存插件示例（骨架）
//
// 场景：同一 SoC 上 Android 与 Linux 通过厂商共享内存通信，只有物理
//       地址与门铃，没有 fd、没有可互见的文件系统。
//
// 实现要点：
//   1. protocol 使用 CustomBase 之后的编号；
//   2. 描述符 flags 置 AddressValid | CrossOs | NoRefcount；
//   3. address 放物理地址，event_id 放门铃编号；
//   4. 提供 CacheOps（非一致性互连）与 EventNotifier（门铃）。
// ======================================================================

#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>

#include "yyshm/registry.h"

namespace {

constexpr std::uint32_t kVendorProtocol = 0x10001;

class VendorProvider final : public yyshm::Provider
{
public:
    [[nodiscard]] yyshm::Protocol protocol() const override
    {
        return static_cast<yyshm::Protocol>( kVendorProtocol );
    }
    [[nodiscard]] bool supports_fd_passing() const override { return false; }
    [[nodiscard]] bool supports_name_attach() const override { return false; }
    [[nodiscard]] bool is_pooled() const override { return false; }

    bool init( const yyshm::ProviderConfig& cfg, std::string* ) override
    {
        cfg_ = cfg;
        return !cfg.device.empty();
    }

    bool allocate( std::size_t size,
                   yyshm::Descriptor& desc,
                   void** out_ptr ) override
    {
        // TODO: ioctl(cfg_.device, VENDOR_ALLOC, &size) 取得物理地址
        //       mmap /dev/mem 或厂商 mmap 接口
        (void)size;
        (void)out_ptr;
        desc = yyshm::Descriptor{};
        desc.finalize();
        desc.protocol = kVendorProtocol;
        desc.flags    = yyshm::desc_flags::kAddressValid
                     | yyshm::desc_flags::kCrossOs
                     | yyshm::desc_flags::kNoRefcount;
        return false;  // 待厂商驱动接入
    }

    void deallocate( const yyshm::Descriptor& ) override {}

    [[nodiscard]] std::size_t available() const override { return 0; }
    void shutdown() override {}

    [[nodiscard]] const yyshm::ProviderConfig& config() const override
    {
        return cfg_;
    }

private:
    yyshm::ProviderConfig cfg_;
};

class VendorAttacher final : public yyshm::Attacher
{
public:
    [[nodiscard]] yyshm::Protocol protocol() const override
    {
        return static_cast<yyshm::Protocol>( kVendorProtocol );
    }

    [[nodiscard]] bool can_attach( const yyshm::Descriptor& desc ) const override
    {
        return desc.protocol == kVendorProtocol
               && desc.has( yyshm::desc_flags::kAddressValid );
    }

    yyshm::SegmentPtr attach( const yyshm::Descriptor&,
                             const yyshm::AttachOptions&,
                             std::string* err ) override
    {
        if ( err ) { *err = "vendor: driver not connected"; }
        return nullptr;
    }
};

}  // namespace

int main()
{
    auto& registry = yyshm::Registry::instance();
    registry.register_provider( std::make_shared<VendorProvider>() );
    registry.register_attacher( std::make_shared<VendorAttacher>() );

    std::printf( "vendor shm plugin registered, protocols=%zu\n",
                 registry.protocols().size() );
    return 0;
}
