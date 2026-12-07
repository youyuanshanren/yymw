/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   fd 传递通道（AF_UNIX + SOCK_SEQPACKET + SCM_RIGHTS）
 * @file    fd_channel.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "yyshm/descriptor.h"

namespace yyshm {

struct FdChannelOptions
{
    /// 空字符串 = 自动生成：
    ///   Linux/Android: 抽象命名空间 "\0yymw-fd-<uuid>"
    ///   QNX:           "/tmp/yymw-fd-<uuid>.sock"
    std::string address;
    std::string uuid;

    int max_fds = 4;
    int backlog = 64;
    std::uint32_t timeout_ms = 1000;
    bool verify_peer = true;  ///< SO_PEERCRED 校验 uid
};

/// 请求/响应状态
enum class FdStatus : std::uint32_t {
    Ok = 0,
    NotFound = 1,
    Timeout = 2,
    Denied = 3,
    BadRequest = 4,
    IoError = 5,
};

struct FdRequest
{
    static constexpr std::uint32_t kMagic = 0x5A464451u;  // "ZFDQ"
    static constexpr std::uint16_t kVersion = 1;
    static constexpr std::uint16_t kOpGetFd = 1;

    std::uint32_t magic = kMagic;
    std::uint16_t version = kVersion;
    std::uint16_t op = kOpGetFd;
    std::uint64_t segment_lo = 0;
    std::uint64_t segment_hi = 0;
    std::uint64_t generation = 0;
};

struct FdResponse
{
    std::uint32_t status = static_cast<std::uint32_t>(FdStatus::IoError);
    std::uint32_t fd_count = 0;
};

/************************************************************************
 * @brief   fd 传递通道（AF_UNIX + SOCK_SEQPACKET + SCM_RIGHTS）
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 每个进程一个服务端；发布端把共享内存 fd 注册到服务端，
 * 订阅端按 (segment_id, generation) 请求 fd。
 * Android 上 ashmem 名字不可跨进程寻址，必须走该通道。
 * QNX 若无 SCM_RIGHTS 支持，可仅使用 name attach。
 ************************************************************************/
class FdChannel
{
public:
    using Ptr = std::unique_ptr<FdChannel>;

    static Ptr create_server(const FdChannelOptions& opts, std::string* actual_address,
                             std::string* err);

    /// 向对端请求 fd；成功返回 fd（调用者负责 close），失败返回 -1
    static int request_fd(const std::string& address, const Descriptor& desc,
                          std::uint32_t timeout_ms, std::string* err);

    virtual ~FdChannel() = default;

    [[nodiscard]] virtual const std::string& address() const = 0;

    /// 注册一个可被对端请求的段 fd（只记录，不接管 fd 生命周期）
    virtual bool register_segment(std::uint64_t segment_lo, std::uint64_t segment_hi,
                                  std::uint64_t generation, int fd) = 0;

    virtual void unregister_segment(std::uint64_t segment_lo, std::uint64_t segment_hi,
                                    std::uint64_t generation) = 0;

    /// 停止监听并关闭所有 fd
    virtual void stop() = 0;

    /// 最近一次错误
    [[nodiscard]] virtual const std::string& last_error() const = 0;
};

}  // namespace yyshm
