// M4 全局注册表异常清理 e2e（DESIGN §9.2/§13.6）：
//   父进程创建/登记 → fork 子进程登记同段另一槽 → 父进程扫表见子 → SIGKILL 子进程
//   （waitpid 收尸使 pid 彻底消失）→ 超过 dead_ms 后 tick() 依据"心跳超时 + pid 不存活
//   (+starttime 防复用)"回收子槽 → list_alive 不再含子。
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>
#include <sys/wait.h>
#include <unistd.h>

#include "frame_codec.h"
#include "shm_global_registry.h"

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "CHECK failed: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                                     \
        }                                                                                 \
    } while (0)

using namespace yymw::core;

static const char* kNodeA = "11111111111111111111111111111111";
static const char* kNodeB = "22222222222222222222222222222222";

int main()
{
    std::printf("=== test_registry_crash: abnormal-exit slot reclaim ===\n");

    // 每次运行唯一段名（含父 pid），避免历史残留；父 close 末位退出时 unlink。
    std::string seg = "yymw_reg_crash_" + std::to_string(static_cast<long>(::getpid()));

    ShmGlobalRegistry::Options opt;
    opt.segment_name = seg;
    opt.max_nodes = 8;
    opt.heartbeat_ms = 100;
    opt.dead_ms = 300;

    LocalNodeReg selfA;
    selfA.node_id = kNodeA;
    selfA.name = "A";
    selfA.host_id = "host-local";
    selfA.caps = kCapShm;
    selfA.ctrl_port = 7001;
    ShmGlobalRegistry regA;
    CHECK(regA.open(opt, selfA));
    CHECK(regA.active());

    pid_t child = ::fork();
    if (child == 0) {
        // 子进程：在同一段登记另一槽（open 在 fork 之后 → 记录子 pid/starttime），随后阻塞等死。
        LocalNodeReg selfB;
        selfB.node_id = kNodeB;
        selfB.name = "B";
        selfB.host_id = "host-local";
        selfB.caps = kCapShm;
        selfB.ctrl_port = 7002;
        ShmGlobalRegistry regB;
        if (!regB.open(opt, selfB)) {
            _exit(2);
        }
        for (;;) {
            ::pause();
        }
        _exit(0);
    }
    CHECK(child > 0);

    // 等子进程登记可见
    bool seen = false;
    std::string seen_name;
    std::uint64_t seen_pid = 0;
    bool seen_shm = false;
    for (int i = 0; i < 150 && !seen; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        for (auto& n : regA.list_alive()) {
            if (n.node_id == kNodeB) {
                seen = true;
                seen_name = n.name;
                seen_pid = n.pid;
                seen_shm = n.has_shm;
            }
        }
    }
    CHECK(seen);
    CHECK(seen_name == "B");
    CHECK(seen_pid == static_cast<std::uint64_t>(child));
    CHECK(seen_shm);
    std::printf("[parent] child registered node B pid=%llu\n",
                static_cast<unsigned long long>(seen_pid));

    // SIGKILL + waitpid 收尸 → pid 彻底消失（否则僵尸态会让 kill(pid,0) 仍返回 0）。
    std::printf("[parent] SIGKILL child %d\n", static_cast<int>(child));
    ::kill(child, SIGKILL);
    int status = 0;
    ::waitpid(child, &status, 0);

    // 超过 dead_ms 后回收：手动 tick 与后台线程均可认领，轮询直到 list_alive 不再含子。
    bool reaped_seen = false;
    bool gone = false;
    for (int i = 0; i < 200 && !gone; ++i) {
        auto reaped = regA.tick();
        for (auto& id : reaped) {
            if (id == kNodeB) {
                reaped_seen = true;
            }
        }
        gone = true;
        for (auto& n : regA.list_alive()) {
            if (n.node_id == kNodeB) {
                gone = false;
            }
        }
        if (!gone) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
    CHECK(gone);  // 崩溃节点的槽已被回收
    std::printf("[parent] node B reaped via tick=%d\n", reaped_seen ? 1 : 0);

    // 回收后仍可正常登记新节点（槽位被释放复用）：重开一个实例登记第三个节点。
    {
        ShmGlobalRegistry regC;
        LocalNodeReg selfC;
        selfC.node_id = "33333333333333333333333333333333";
        selfC.name = "C";
        selfC.host_id = "host-local";
        selfC.caps = 0;
        CHECK(regC.open(opt, selfC));
        regC.close();
    }

    regA.close();
    std::printf("\n=== test_registry_crash: PASS ===\n");
    return 0;
}
