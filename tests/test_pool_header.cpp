#include <atomic>
#include <cstdio>
#include <csignal>
#include <new>
#include <string>
#include <unistd.h>

#include "yyshm/pool.h"

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "CHECK failed: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                                     \
        }                                                                                 \
    } while (0)

int main()
{
    alignas(64) unsigned char storage[sizeof(yyshm::PoolHeader)];
    auto* header = reinterpret_cast<yyshm::PoolHeader*>(storage);
    std::string err;

    CHECK(yyshm::init_pool_header(header, 1u << 20, 8, &err));
    CHECK(yyshm::validate_pool_header(header, &err));
    CHECK(header->slot_count == 8);
    CHECK(header->slot_size == (1u << 20));
    CHECK(header->version == 2);  // v2: holders
    CHECK(header->slots[0].refcount.load() == 0);
    CHECK(header->slots[7].length.load() == 0);

    // holders 初始化为 -1
    for (std::uint32_t i = 0; i < 8; ++i) {
        for (std::uint32_t j = 0; j < yyshm::SlotHolders::kMaxHolders; ++j) {
            CHECK(header->holders[i].pids[j].load() == yyshm::SlotHolders::kEmpty);
        }
    }

    // slot CAS 0 -> 1 只能成功一次
    std::uint32_t expected = 0;
    CHECK(header->slots[0].refcount.compare_exchange_strong(expected, 1));
    expected = 0;
    CHECK(!header->slots[0].refcount.compare_exchange_strong(expected, 1));
    header->slots[0].refcount.store(0);

    CHECK(!yyshm::init_pool_header(header, 0, 8, &err));
    CHECK(!yyshm::init_pool_header(header, 1u << 20, 0, &err));
    CHECK(!yyshm::init_pool_header(header, 1u << 20, yyshm::kMaxPoolSlots + 1, &err));

    // ==================================================================
    // SlotHolders: register / deregister / force_remove
    // ==================================================================
    CHECK(yyshm::init_pool_header(header, 1u << 20, 8, &err));
    auto& h0 = header->holders[0];

    // register PID 100
    int idx = h0.register_pid(100);
    CHECK(idx >= 0);
    CHECK(h0.pids[idx].load() == 100);

    // register PID 200
    int idx2 = h0.register_pid(200);
    CHECK(idx2 >= 0 && idx2 != idx);
    CHECK(h0.pids[idx2].load() == 200);

    // same PID can appear multiple times (retain scenario)
    int idx3 = h0.register_pid(100);
    CHECK(idx3 >= 0);

    // deregister 100 (removes first occurrence)
    CHECK(h0.deregister_pid(100));
    // deregister 100 again (removes second occurrence)
    CHECK(h0.deregister_pid(100));
    // no more 100s
    CHECK(!h0.deregister_pid(100));

    // deregister 200
    CHECK(h0.deregister_pid(200));
    CHECK(!h0.deregister_pid(200));

    // force_remove_pid: register same PID 3 times then force remove all
    h0.register_pid(300);
    h0.register_pid(300);
    h0.register_pid(300);
    CHECK(h0.force_remove_pid(300) == 3);
    // verify all cleared
    for (std::uint32_t j = 0; j < yyshm::SlotHolders::kMaxHolders; ++j) {
        CHECK(h0.pids[j].load() == yyshm::SlotHolders::kEmpty);
    }

    // ==================================================================
    // Crash recovery simulation:
    //   1. slot refcount=1 (producer)
    //   2. fake "subscriber" PID 999999 attaches → refcount=2, holder registered
    //   3. PID 999999 doesn't exist → kill() returns ESRCH
    //   4. reaper should detect and release
    // ==================================================================
    CHECK(yyshm::init_pool_header(header, 1u << 20, 4, &err));
    header->slots[0].refcount.store(2);  // producer + fake subscriber
    header->slots[0].state.store(1);
    header->slots[0].generation.store(42);
    header->slots[0].length.store(1024);
    header->holders[0].register_pid(999999);  // fake dead PID

    // Verify kill() says ESRCH for this PID
    int rv = kill(static_cast<pid_t>(999999), 0);
    CHECK(rv != 0 && errno == ESRCH);

    // Simulate what reap_dead_holders does:
    std::int32_t pid = header->holders[0].pids[0].load();
    CHECK(pid == 999999);
    std::uint32_t removed = header->holders[0].force_remove_pid(pid);
    CHECK(removed == 1);
    // Decrement refcount (simulating release for dead PID)
    std::uint32_t cur = header->slots[0].refcount.load();
    CHECK(cur == 2);
    header->slots[0].refcount.store(cur - 1);
    CHECK(header->slots[0].refcount.load() == 1);  // only producer remains

    // ==================================================================
    // PoolHeader size sanity (holders adds ~4KB for 64 slots)
    // ==================================================================
    constexpr auto hdr_sz = sizeof(yyshm::PoolHeader);
    // SlotHolders = 16 * 4 = 64 bytes per slot, 64 slots = 4096 extra
    // Previous PoolHeader was ~1560; new should be ~5656
    CHECK(hdr_sz > 4096);
    CHECK(hdr_sz < 8192);

    std::printf("test_pool_header: PASS (v2 with holders, sizeof(PoolHeader)=%zu)\n", hdr_sz);
    return 0;
}

#undef CHECK
