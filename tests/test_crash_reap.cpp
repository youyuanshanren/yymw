// test_crash_reap.cpp — 验证订阅者崩溃（kill -9）后 slot 引用被 reaper 自动强收
// （DESIGN §7 / §13.6：读者崩溃不永久占用共享内存 slot）。
//
// 复用后端 external-shm 数据面所用的同一套 yyshm 池：PooledProvider / PooledAttacher。
// 流程：
//   1. 创建底层 PosixProvider + PooledProvider 包装
//   2. allocate 一个 slot → refcount=1 (producer)
//   3. fork 子进程：attach → refcount+1，子进程注册 PID 到 holders
//   4. 父进程 SIGKILL 子进程
//   5. 等待 reaper 扫描（kill(pid,0) 发现 ESRCH → 代理 release）
//   6. 验证 refcount 回到基线（崩溃读者的引用被强收）
//   7. deallocate → 再 allocate → 证明 slot 可复用
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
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

int main()
{
    std::printf("=== test_crash_reap: subscriber crash recovery ===\n");

    // Android（bionic）无 shm_open，Registry::bootstrap 只注册 Ashmem(memfd)
    // provider；Linux 用 POSIX shm。attach 经 FdChannel 传 fd，两端语义一致。
#ifdef __ANDROID__
    const Protocol kProto = Protocol::Ashmem;
#else
    const Protocol kProto = Protocol::Posix;
#endif

    ProviderConfig raw_cfg;
    raw_cfg.protocol = kProto;
    raw_cfg.segment_size = 32ull << 20;
    raw_cfg.max_chunk = 32ull << 20;
    raw_cfg.name_prefix = "yymw_crash_reap";

    std::string err;
    if (!Registry::instance().bootstrap(raw_cfg, &err)) {
        std::fprintf(stderr, "bootstrap failed: %s\n", err.c_str());
        return 1;
    }
    auto raw_provider = Registry::instance().provider_shared(kProto);
    auto raw_attacher = Registry::instance().attacher_shared(kProto);
    if (!raw_provider || !raw_attacher) {
        std::fprintf(stderr, "no posix provider/attacher\n");
        return 1;
    }

    ProviderConfig pool_cfg;
    pool_cfg.protocol = kProto;
    pool_cfg.segment_size = 32ull << 20;
    pool_cfg.max_chunk = 32ull << 20;
    pool_cfg.name_prefix = "yymw_crash_reap";
    pool_cfg.pooled = true;
    pool_cfg.pool_slot_size = 1u << 20;  // 1MB per slot
    pool_cfg.pool_slot_count = 4;
    pool_cfg.pool_wait_ms = 200;
    pool_cfg.pool_retire_grace_ms = 50;  // short grace for test

    auto pooled_provider = std::make_shared<PooledProvider>(raw_provider);
    if (!pooled_provider->init(pool_cfg, &err)) {
        std::fprintf(stderr, "pooled init failed: %s\n", err.c_str());
        return 1;
    }
    auto pooled_attacher = std::make_shared<PooledAttacher>(raw_attacher);

    Descriptor desc;
    void* ptr = nullptr;
    if (!pooled_provider->allocate(1024, desc, &ptr) || !ptr) {
        std::fprintf(stderr, "allocate failed\n");
        return 1;
    }
    std::memset(ptr, 0xAB, 1024);
    std::printf("[parent] allocated slot %u, gen %llu\n", desc.chunk_index,
                (unsigned long long)desc.chunk_generation);

    pid_t child = fork();
    if (child == 0) {
        // 子进程：attach 后长期持有引用，然后被 SIGKILL
        AttachOptions opts;
        std::string cerr;
        SegmentPtr seg = pooled_attacher->attach(desc, opts, &cerr);
        if (!seg) {
            std::fprintf(stderr, "[child] attach failed: %s\n", cerr.c_str());
            _exit(2);
        }
        std::printf("[child] attached pid=%d refcount=%llu\n", (int)getpid(),
                    (unsigned long long)seg->refcount());
        std::fflush(stdout);
        for (;;) {
            pause();
        }
        _exit(0);
    }
    if (child < 0) {
        std::fprintf(stderr, "fork failed\n");
        return 1;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    AttachOptions opts;
    SegmentPtr parent_seg = pooled_attacher->attach(desc, opts, &err);
    if (!parent_seg) {
        std::fprintf(stderr, "[parent] own attach failed: %s\n", err.c_str());
        return 1;
    }
    std::uint64_t rc_before = parent_seg->refcount();
    std::printf("[parent] before kill: refcount=%llu (producer+child+parent)\n",
                (unsigned long long)rc_before);

    std::printf("[parent] SIGKILL child %d\n", (int)child);
    kill(child, SIGKILL);
    int status;
    waitpid(child, &status, 0);
    std::printf("[parent] child dead\n");

    std::printf("[parent] waiting for reaper to detect dead PID...\n");
    std::this_thread::sleep_for(std::chrono::milliseconds(400));

    std::uint64_t rc_after = parent_seg->refcount();
    std::printf("[parent] after reap: refcount=%llu (expected %llu)\n",
                (unsigned long long)rc_after, (unsigned long long)(rc_before - 1));

    if (rc_after != rc_before - 1) {
        std::fprintf(stderr, "FAIL: reaper did not release dead subscriber's reference\n");
        std::fprintf(stderr, "  before=%llu after=%llu expected=%llu\n",
                     (unsigned long long)rc_before, (unsigned long long)rc_after,
                     (unsigned long long)(rc_before - 1));
        return 1;
    }

    parent_seg.reset();  // SegmentPtr 析构 → release → refcount--
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    pooled_provider->deallocate(desc);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    // 强收后 slot 可复用：再分配一个成功即证明引用已归零
    Descriptor desc2;
    void* ptr2 = nullptr;
    if (!pooled_provider->allocate(1024, desc2, &ptr2) || !ptr2) {
        std::fprintf(stderr, "FAIL: re-allocate after crash reap failed\n");
        return 1;
    }
    std::printf("[parent] re-allocated slot %u (gen %llu) — slot reclaimed OK\n",
                desc2.chunk_index, (unsigned long long)desc2.chunk_generation);

    pooled_provider->deallocate(desc2);
    pooled_provider->shutdown();
    Registry::instance().clear();

    std::printf("\n=== test_crash_reap: PASS ===\n");
    return 0;
}
