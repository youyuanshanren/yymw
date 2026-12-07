/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   传输层接口（DESIGN §6.1）。M1 仅 TcpTransport
 * 实现；UDP/组播/广播/IPC 于 M2 接入。
 * @file    itransport.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once
// 传输层接口（DESIGN §6.1）。M1 仅 TcpTransport 实现；UDP/组播/广播/IPC 于 M2
// 接入。
#include <cstdint>
#include <functional>
#include <string>

#include "../frame_codec.h"
#include "yymw/types.h"

namespace yymw {
namespace core {

// 每类传输一个实现，实例由 TransportManager 管理。
class ITransport
{
public:
    virtual ~ITransport() = default;

    [[nodiscard]] virtual TransportKind kind() const = 0;
    [[nodiscard]] virtual bool is_reliable() const   = 0;

    /// 向已建立连接的对端节点发送一帧（帧 = 编解码后的字节）。
    virtual bool send_to_node( const std::string& node_id,
                               const std::string& bytes ) = 0;

    virtual void shutdown() = 0;
};

}  // namespace core
}  // namespace yymw
