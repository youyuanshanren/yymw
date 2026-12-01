#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "yyshm/attacher.h"
#include "yyshm/provider.h"
#include "yymw/export.h"
#include "yymw/types.h"

namespace yymw {

/************************************************************************
 * @brief 共享内存配置
 ************************************************************************/
struct YYMW_API ShmConfig
{
    ShmMode mode = ShmMode::Auto;

    /// 小于该字节数直接拷贝，不分配共享内存
    std::size_t threshold = 4096;

    /// 单段大小与单块上限
    /// max_chunk 默认 32 MiB：覆盖 1080p/4K YUYV（含 stride padding）；
    /// 8K 或单帧 100 MB 需显式调大（例如 128 MiB）。
    std::size_t segment_size = 64ull << 20;
    std::size_t max_chunk = 32ull << 20;
    std::size_t alignment = 64;

    /// External 模式下是否额外发一份普通字节副本，保证非 SHM 订阅者也能收到
    bool fallback_copy = true;

    /// 是否允许接收端零拷贝持有段
    bool zero_copy_receive = true;

    /// 是否允许 Native 模式（Linux + zenohc）；关闭后即使平台支持也走 External
    bool allow_native = true;

    /// 允许的协议，按优先级排列；空 = 平台默认（posix/qnx-posix/ashmem）
    std::vector<std::string> protocols;

    /// 第三方定制共享内存设备节点（Custom Provider 使用）
    std::string device;

    /// fd 通道地址；空 = 自动生成
    std::string fd_channel;

    /// fd 请求超时
    std::uint32_t fd_timeout_ms = 1000;

    /// 段名/通道名前缀
    std::string name_prefix = "yymw";

    /// 注入自定义共享内存实现（厂商内置机制，如单芯片多系统平台的
    /// 跨系统共享内存）：非空时强制走 External 路径并优先使用；
    /// custom_attacher 必须同时提供（对端 attach 用）
    yyshm::ProviderPtr custom_provider;   // std::shared_ptr<Provider>
    yyshm::AttacherPtr custom_attacher;

    /// msg_id 去重窗口大小
    std::size_t dedup_window = 1024;

    /// 段延迟回收时间（给订阅端 attach 留出的窗口，毫秒）
    std::uint32_t retire_grace_ms = 3000;

    // ------------------------------------------------------------------
    // External 模式的分配方式
    // ------------------------------------------------------------------
    ShmAllocMode alloc_mode = ShmAllocMode::OneShot;

    /// Pooled 模式下每个 slot 的大小；0 表示按首帧大小自动设置
    std::size_t pool_slot_size = 8ull << 20;
    std::size_t pool_slot_count = 8;

    /// 池满时等待空闲 slot 的最长时间
    std::uint32_t pool_wait_ms = 1000;

    /// 池化 slot 延迟回收（给订阅端 attach 留窗口，通常 100~500 ms）
    std::uint32_t pool_retire_grace_ms = 200;
};

/************************************************************************
 * @brief 通用配置
 ************************************************************************/
struct YYMW_API Config
{
    /// Zenoh JSON5 配置文件；存在时优先于默认配置
    std::string config_file;

    /// 显式连接端点，如 "tcp/192.168.42.1:7447"
    std::string connect_endpoint;

    /// 监听端点，如 "tcp/0.0.0.0:7447"
    std::string listen_endpoint;

    /// 节点唯一标识；为空时自动生成
    std::string uuid;

    Reliability reliability = Reliability::Reliable;

    /// pico 下是否强制 peer 模式（默认 client，需要 connect/listen 才能互联）
    bool peer_mode = false;

    /// 组播 scouting 使用的网卡（可选）
    std::string multicast_interface;

    /// RPC 端点（仅自定义传输层后端使用，如 zmq REQ/REP；空 = 后端默认端口）
    /// zenoh 后端用 key expression 表示 service，忽略这两个字段。
    std::string rpc_listen_endpoint;
    std::string rpc_connect_endpoint;

    ShmConfig shm;

    static Config create_default() { return {}; }
};

}  // namespace yymw
