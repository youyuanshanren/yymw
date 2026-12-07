/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   本机全局注册表（DESIGN §9.2）。
 * @file    shm_global_registry.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once
// =============================================================================
// 本机全局注册表（DESIGN §9.2）。
//
// 全系统唯一的 POSIX 共享内存段：固定头部 + 定长节点槽数组。每个进程启动登记一
// 槽（uuid/pid/进程启动时间/host_id/能力/控制面端点），心跳线程周期刷新
// last_heartbeat。任何进程扫表即得全部存活本机节点，无需网络往返即可完成本机握手。
//
// 异常终止清理（必须）：周期扫描，`now-last_heartbeat>dead_ms` 且 pid 不存活
// （starttime 不符防 pid 复用）→ 置 Dead 回收槽位并通知。
//
// 段锁用 pthread 进程共享 + robust mutex（持有者崩溃可恢复）。容量满 → 调用方
// 退化到纯网络发现（注册表只作加速层，非正确性依赖）。仅 POSIX 平台启用。
// =============================================================================
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "yymw/global_registry.h"

namespace yymw {
namespace core {

/// 写入/更新一个本机节点槽所需的信息。
struct LocalNodeReg
{
    std::string node_id;  // uuid hex
    std::string name;
    std::string host_id;
    std::uint64_t pid        = 0;
    std::uint64_t start_time = 0;  // /proc/<pid>/stat starttime（防 pid 复用）
    std::uint32_t caps       = 0;
    std::uint16_t ctrl_port  = 0;
    std::uint16_t udp_port   = 0;
};

class ShmGlobalRegistry
{
public:
    ShmGlobalRegistry();
    ~ShmGlobalRegistry();

    ShmGlobalRegistry( const ShmGlobalRegistry& )            = delete;
    ShmGlobalRegistry& operator=( const ShmGlobalRegistry& ) = delete;

    struct Options
    {
        std::string segment_name   = "yymw_registry";
        std::uint32_t max_nodes    = 256;
        std::uint32_t heartbeat_ms = 500;
        std::uint32_t dead_ms      = 2000;
    };

    /// 打开/创建注册表段并登记 self。成功返回 true。平台不支持/容量满/权限失败
    /// → false。
    bool open( const Options& opt, const LocalNodeReg& self );
    /// 注销自身槽位并停止后台线程，解除映射。
    void close();

    [[nodiscard]] bool active() const { return mapped_ != nullptr; }

    /// 后台回收线程判死某节点时回调（每 node_id 一次）。在关闭前设置。
    using DeadCb = std::function<void( const std::string& node_id )>;

    void set_dead_callback( DeadCb cb ) { dead_cb_ = std::move( cb ); }

    /// 遍历当前存活本机节点（排除自身）。
    std::vector<LocalNodeInfo> list_alive() const;

    /// 更新本节点槽内的发布/订阅主题集合（零配置同机 topic 自动建连的数据源，
    /// DESIGN_OPT §3.0 加速视图）。更新期间本槽短暂置 Init，读者无撕裂读。
    void update_topics( const std::vector<std::string>& pubs,
                        const std::vector<std::string>& subs );

    /// 主动触发一次心跳 + 死节点回收（测试可显式调用，不等后台线程）。
    /// 返回本轮被回收（判死）的 node_id 列表。
    std::vector<std::string> tick();

private:
    void run();  // 后台线程主体：周期 tick()

    void* mapped_         = nullptr;
    std::size_t map_size_ = 0;
    int fd_               = -1;
    std::string seg_name_;
    int my_slot_                = -1;
    std::uint32_t slot_count_   = 0;
    std::uint32_t heartbeat_ms_ = 500;
    std::uint32_t dead_ms_      = 2000;

    std::atomic<bool> stop_ { false };
    std::thread thr_;
    DeadCb dead_cb_;
};

}  // namespace core
}  // namespace yymw
