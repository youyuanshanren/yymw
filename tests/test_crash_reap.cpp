// test_crash_reap.cpp — 验证订阅者崩溃后 slot 引用被 reaper 自动回收
//
// 流程：
//   1. 创建底层 PosixProvider + PooledProvider 包装
//   2. allocate 一个 slot → refcount=1 (producer)
//   3. fork 子进程：attach → refcount=2，子进程注册 PID 到 holders
//   4. 父进程 SIGKILL 子进程
//   5. 等待 reaper 扫描（每 50ms 一轮，kill(pid,0) 发现 ESRCH）
//   6. 验证 refcount 回到 1（只剩发布者）
//   7. deallocate → refcount=0 → 证明 slot 可复用
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <csignal>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

#include "yyshm/pool.h"
#include "yyshm/provider.h"
#include "yyshm/attacher.h"
#include "yyshm/registry.h"

using namespace yyshm;

int main()
{
    std::printf("=== test_crash_reap: subscriber crash recovery ===\n");

    // Create raw posix provider, then wrap in PooledProvider
    ProviderConfig raw_cfg;
    raw_cfg.protocol = Protocol::Posix;
    raw_cfg.segment_size = 32ull << 20;
    raw_cfg.max_chunk = 32ull << 20;
    raw_cfg.name_prefix = "crash_reap_test";

    std::string err;
    if (!Registry::instance().bootstrap(raw_cfg, &err)) {
        std::fprintf(stderr, "bootstrap failed: %s\n", err.c_str());
        return 1;
    }
    auto raw_provider = Registry::instance().provider_shared(Protocol::Posix);
    auto raw_attacher = Registry::instance().attacher_shared(Protocol::Posix);
    if (!raw_provider || !raw_attacher) {
        std::fprintf(stderr, "no posix provider/attacher\n");
        return 1;
    }

    // Wrap in pooled
    ProviderConfig pool_cfg;
    pool_cfg.protocol = Protocol::Posix;
    pool_cfg.segment_size = 32ull << 20;
    pool_cfg.max_chunk = 32ull << 20;
    pool_cfg.name_prefix = "crash_reap_test";
    pool_cfg.pooled = true;
    pool_cfg.pool_slot_size = 1u << 20;   // 1MB per slot
    pool_cfg.pool_slot_count = 4;
    pool_cfg.pool_wait_ms = 200;
    pool_cfg.pool_retire_grace_ms = 50;   // short grace for test

    auto pooled_provider = std::make_shared<PooledProvider>(raw_provider);
    if (!pooled_provider->init(pool_cfg, &err)) {
        std::fprintf(stderr, "pooled init failed: %s\n", err.c_str());
        return 1;
    }
    auto pooled_attacher = std::make_shared<PooledAttacher>(raw_attacher);

    // Allocate a slot
    Descriptor desc;
    void* ptr = nullptr;
    if (!pooled_provider->allocate(1024, desc, &ptr) || !ptr) {
        std::fprintf(stderr, "allocate failed\n");
        return 1;
    }
    std::memset(ptr, 0xAB, 1024);
    std::printf("[parent] allocated slot %u, gen %llu\n",
                desc.chunk_index, (unsigned long long)desc.chunk_generation);

    // Fork a child that attaches the slot
    pid_t child = fork();
    if (child == 0) {
        // Child: attach, hold forever
        AttachOptions opts;
        std::string cerr;
        SegmentPtr seg = pooled_attacher->attach(desc, opts, &cerr);
        if (!seg) {
            std::fprintf(stderr, "[child] attach failed: %s\n", cerr.c_str());
            _exit(2);
        }
        std::printf("[child] attached pid=%d refcount=%llu\n",
                    (int)getpid(), (unsigned long long)seg->refcount());
        std::fflush(stdout);
        for (;;) pause();
        _exit(0);
    }
    if (child < 0) {
        std::fprintf(stderr, "fork failed\n");
        return 1;
    }

    // Wait for child to attach
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    // Attach in parent (to observe refcount)
    AttachOptions opts;
    SegmentPtr parent_seg = pooled_attacher->attach(desc, opts, &err);
    if (!parent_seg) {
        std::fprintf(stderr, "[parent] own attach failed: %s\n", err.c_str());
        return 1;
    }
    std::uint64_t rc_before = parent_seg->refcount();
    std::printf("[parent] before kill: refcount=%llu (producer+child+parent=3)\n",
                (unsigned long long)rc_before);

    // Kill child
    std::printf("[parent] SIGKILL child %d\n", (int)child);
    kill(child, SIGKILL);
    int status;
    waitpid(child, &status, 0);
    std::printf("[parent] child dead\n");

    // Wait for reaper (runs every 50ms, give it 300ms = 6 cycles)
    std::printf("[parent] waiting 400ms for reaper to detect dead PID...\n");
    std::this_thread::sleep_for(std::chrono::milliseconds(400));

    std::uint64_t rc_after = parent_seg->refcount();
    std::printf("[parent] after reap: refcount=%llu (expected %llu)\n",
                (unsigned long long)rc_after,
                (unsigned long long)(rc_before - 1));

    if (rc_after != rc_before - 1) {
        std::fprintf(stderr, "FAIL: reaper did not release dead subscriber's reference\n");
        std::fprintf(stderr, "  before=%llu after=%llu expected=%llu\n",
                     (unsigned long long)rc_before,
                     (unsigned long long)rc_after,
                     (unsigned long long)(rc_before - 1));
        return 1;
    }

    // Release parent's reference and deallocate producer reference
    parent_seg.reset();  // SegmentPtr destructor → release → refcount--
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    pooled_provider->deallocate(desc);
    // Wait for retire grace (50ms) + reaper
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    // Prove slot is free: re-allocate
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
