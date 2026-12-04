// =============================================================================
// yyshm_pool_demo — yyshm 共享内存子库原语（DESIGN §7）：
//   Registry::bootstrap 平台协议选择 → PooledProvider 池化分配 → 跨进程
//   attach 引用计数（fork 子进程）→ 子进程被 SIGKILL 后 reaper 依据
//   pid 存活探测强收引用 → slot 复用。
//   Linux 用 POSIX shm；Android 用 Ashmem(memfd) + FdChannel 传 fd。
// =============================================================================
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <unistd.h>
#include <sys/wait.h>

#include "yyshm/attacher.h"
#include "yyshm/pool.h"
#include "yyshm/provider.h"
#include "yyshm/registry.h"

using namespace yyshm;
using namespace std::chrono_literals;

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "CHECK failed: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                                     \
        }                                                                                 \
    } while (0)

int main()
{
#ifdef __ANDROID__
    // Android（bionic）无 shm_open：Registry::bootstrap 只注册 Ashmem(memfd)
    // provider；fd 经 FdChannel 传递，语义一致。
    const Protocol kProto = Protocol::Ashmem;
#else
    const Protocol kProto = Protocol::Posix;
#endif

    ProviderConfig raw_cfg;
    raw_cfg.protocol = kProto;
    raw_cfg.segment_size = 32ull << 20;
    raw_cfg.max_chunk = 32ull << 20;
    raw_cfg.name_prefix = "yymw_pool_demo";

    std::string err;
    CHECK(Registry::instance().bootstrap(raw_cfg, &err));
    auto raw_provider = Registry::instance().provider_shared(kProto);
    auto raw_attacher = Registry::instance().attacher_shared(kProto);
    CHECK(raw_provider && raw_attacher);

    // ---- 池化包装：1MB slot × 4 ----
    ProviderConfig pool_cfg = raw_cfg;
    pool_cfg.pooled = true;
    pool_cfg.pool_slot_size = 1u << 20;
    pool_cfg.pool_slot_count = 4;
    pool_cfg.pool_wait_ms = 500;
    pool_cfg.pool_retire_grace_ms = 100;
    auto pooled_provider = std::make_shared<PooledProvider>(raw_provider);
    CHECK(pooled_provider->init(pool_cfg, &err));
    auto pooled_attacher = std::make_shared<PooledAttacher>(raw_attacher);

    // ---- 分配 slot：占满 4 个后第 5 个等待超时失败（池容量语义）----
    Descriptor slots[4];
    void* ptrs[4] = {nullptr, nullptr, nullptr, nullptr};
    for (int i = 0; i < 4; ++i) {
        CHECK(pooled_provider->allocate(4096, slots[i], &ptrs[i]));
        CHECK(ptrs[i] != nullptr);
    }
    std::memset(ptrs[0], 0x5A, 4096);
    Descriptor d_full;
    void* p_full = nullptr;
    CHECK(!pooled_provider->allocate(4096, d_full, &p_full));  // 池满 → 失败
    const Descriptor d0 = slots[0];  // 留作后续 attach/强收验证
    for (int i = 1; i < 4; ++i) {
        pooled_provider->deallocate(slots[i]);
    }

    // ---- fork 子进程 attach → refcount 增加 → SIGKILL → reaper 强收 ----
    pid_t child = ::fork();
    if (child == 0) {
        AttachOptions opts;
        std::string ce;
        auto seg = pooled_attacher->attach(d0, opts, &ce);
        if (!seg) {
            _exit(2);
        }
        std::printf("[child] attached pid=%d refcount=%llu\n", (int)getpid(),
                    (unsigned long long)seg->refcount());
        std::fflush(stdout);
        for (;;) {
            ::pause();
        }
    }
    CHECK(child > 0);
    std::this_thread::sleep_for(200ms);

    AttachOptions opts;
    auto parent_seg = pooled_attacher->attach(d0, opts, &err);
    CHECK(parent_seg != nullptr);
    std::uint64_t rc_before = parent_seg->refcount();
    CHECK(rc_before >= 2);  // producer + child + parent
    std::printf("[parent] refcount before kill=%llu\n", (unsigned long long)rc_before);

    ::kill(child, SIGKILL);
    int status = 0;
    ::waitpid(child, &status, 0);
    std::this_thread::sleep_for(600ms);  // 等 reaper 扫描（kill(pid,0) → ESRCH → 强收）

    std::uint64_t rc_after = parent_seg->refcount();
    std::printf("[parent] refcount after reap=%llu (expected %llu)\n",
                (unsigned long long)rc_after, (unsigned long long)(rc_before - 1));
    CHECK(rc_after == rc_before - 1);  // 崩溃读者的引用被强收（DESIGN §7.4）

    // ---- 归还 → 复用：slot 释放后可再分配 ----
    parent_seg.reset();
    pooled_provider->deallocate(d0);
    std::this_thread::sleep_for(200ms);
    Descriptor d2;
    void* p2 = nullptr;
    CHECK(pooled_provider->allocate(4096, d2, &p2));
    CHECK(p2 != nullptr);
    pooled_provider->deallocate(d2);
    pooled_provider->shutdown();
    Registry::instance().clear();

    std::printf("yyshm_pool_demo: PASS\n");
    return 0;
}
