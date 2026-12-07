/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   统一消息视图
 * @file    message.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

#include "yymw/export.h"
#include "yyshm/descriptor.h"
#include "yyshm/segment.h"

namespace yymw {

/************************************************************************
 * @brief   统一消息视图
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 三种来源：
 *   1. 普通字节拷贝（is_shm() == false, descriptor() == nullptr）
 *   2. Native SHM（zenoh-c）：segment() 持有 zenoh 释放后的段引用
 *   3. External SHM：segment() 持有自研段，descriptor() 有效
 * Message 可拷贝（内部 shared_ptr），拷贝后共享同一底层缓冲；
 * 底层段在最后一个 Message/Segment 引用释放时归还。
 ************************************************************************/
class YYMW_API Message
{
public:
    Message();
    ~Message();

    Message(const Message&);
    Message& operator=(const Message&);
    Message(Message&&) noexcept;
    Message& operator=(Message&&) noexcept;

    /// 载荷起始地址
    [[nodiscard]] const void* data() const;

    /// 载荷长度
    [[nodiscard]] std::size_t size() const;

    /// 是否来自共享内存
    [[nodiscard]] bool is_shm() const;

    /// 发布者 key（topic）
    [[nodiscard]] const std::string& sender() const;

    /// External 模式下的描述符；拷贝/Native 模式返回 nullptr
    [[nodiscard]] const yyshm::Descriptor* descriptor() const;

    /// 底层段；拷贝模式返回空
    [[nodiscard]] yyshm::SegmentPtr segment() const;

    /// 发布者序号（用于去重与诊断）
    [[nodiscard]] std::uint64_t msg_id() const;

    // ------------------------------------------------------------------
    // 扩展元数据（DESIGN §4.5；通配符订阅时 topic() 尤为重要）
    // ------------------------------------------------------------------

    /// 实际主题名
    [[nodiscard]] const std::string& topic() const;

    /// 源节点 uuid
    [[nodiscard]] const std::string& source_node() const;

    /// 实际到达通道（诊断用：tcp/udp/mcast/shm/...）
    [[nodiscard]] const std::string& transport() const;

    /// 发布者单调递增序号
    [[nodiscard]] std::uint64_t seq() const;

    /// 是否有效
    [[nodiscard]] bool valid() const;

    // ------------------------------------------------------------------
    // 构造入口（内部使用）
    // ------------------------------------------------------------------

    static Message make_copy(const void* data, std::size_t size, std::string sender,
                             std::uint64_t msg_id = 0, std::string topic = {},
                             std::string source_node = {}, std::string transport = {},
                             std::uint64_t seq = 0);

    static Message make_shm(yyshm::SegmentPtr segment, std::size_t offset, std::size_t length,
                            std::string sender, std::uint64_t msg_id = 0, bool native = false,
                            std::string topic = {}, std::string source_node = {},
                            std::string transport = {}, std::uint64_t seq = 0);

    static Message make_invalid();

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

using MessageCallback = void (*)(const Message&);

}  // namespace yymw
