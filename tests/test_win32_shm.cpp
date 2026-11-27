// ======================================================================
// Win32 共享内存 provider/attacher 冒烟测试
//
// 覆盖：bootstrap 注册 → allocate → 按描述符 attach → 数据一致性 →
//       引用计数 → deallocate 延迟回收 → shutdown。
// 仅 Windows 构建（tests/CMakeLists.txt 里按 WIN32 过滤）。
// ======================================================================
#include <cstdio>
#include <cstring>
#include <string>

#include "yymw/platform.h"

#if !YYMW_PLATFORM_WINDOWS

int main()
{
    std::printf("test_win32_shm: skipped (not windows)\n");
    return 0;
}

#else

#    include "yyshm/protocol.h"
#    include "yyshm/registry.h"

#    define CHECK(cond)                                                                           \
        do {                                                                                      \
            if (!(cond)) {                                                                        \
                std::fprintf(stderr, "CHECK failed: %s:%d: %s (%s)\n", __FILE__, __LINE__, #cond, \
                             err.c_str());                                                        \
                return 1;                                                                         \
            }                                                                                     \
        } while (0)

int main()
{
    std::string err;
    auto& registry = yyshm::Registry::instance();

    yyshm::ProviderConfig cfg;
    CHECK(registry.bootstrap(cfg, &err));
    CHECK(registry.supports(yyshm::Protocol::Win32));
    CHECK(!registry.protocols().empty());

    auto* provider = registry.provider(yyshm::Protocol::Win32);
    auto* attacher = registry.attacher(yyshm::Protocol::Win32);
    CHECK(provider != nullptr);
    CHECK(attacher != nullptr);
    CHECK(provider->supports_name_attach());
    CHECK(!provider->supports_fd_passing());

    constexpr std::size_t kSize = 1u << 20;

    yyshm::Descriptor desc;
    void* payload = nullptr;
    CHECK(provider->allocate(kSize, desc, &payload));
    CHECK(payload != nullptr);
    CHECK(desc.protocol_enum() == yyshm::Protocol::Win32);
    CHECK(desc.has(yyshm::desc_flags::kNameValid));

    std::memset(payload, 0x5A, kSize);

    // ---- 按名字 attach（跨进程序走的就是这条路径）----
    yyshm::AttachOptions opts;
    yyshm::SegmentPtr seg = attacher->attach(desc, opts, &err);
    CHECK(seg != nullptr);
    CHECK(seg->protocol() == yyshm::Protocol::Win32);
    CHECK(seg->size() == kSize);
    CHECK(seg->segment_size() >= kSize + yyshm::ShmHeader::kHeaderSize);
    CHECK(seg->refcount() == 2);

    const auto* view = static_cast<const std::uint8_t*>(seg->data());
    CHECK(view[0] == 0x5A);
    CHECK(view[kSize - 1] == 0x5A);
    CHECK(std::memcmp(view, payload, kSize) == 0);

    // ---- 释放映射端，创建端仍可写 ----
    seg.reset();

    std::memset(payload, 0xA5, 64);
    CHECK(static_cast<std::uint8_t*>(payload)[0] == 0xA5);

    provider->deallocate(desc);
    provider->shutdown();
    registry.clear();

    std::printf("test_win32_shm: PASS\n");
    return 0;
}

#    undef CHECK

#endif  // YYMW_PLATFORM_WINDOWS
