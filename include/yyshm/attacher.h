/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   映射端接口 — 每种共享内存协议一个实现
 * @file    attacher.h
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
#include "yyshm/segment.h"

namespace yyshm {

struct AttachOptions
{
    bool allow_name = true;  ///< 允许 shm_open(name)
    bool allow_fd = true;    ///< 允许 fd 通道
    bool read_only = false;
    bool verify_generation = true;
    std::uint32_t fd_timeout_ms = 1000;

    /// 若描述符未携带 fd 通道地址，使用该地址
    std::string fd_channel_address;
};

/************************************************************************
 * @brief   映射端接口 — 每种共享内存协议一个实现
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * attach() 成功后返回的 Segment 已持有一次引用计数，
 * 由 SegmentPtr 析构自动 release。
 ************************************************************************/
class Attacher
{
public:
    virtual ~Attacher() = default;

    [[nodiscard]] virtual Protocol protocol() const = 0;

    /// 快速判断是否认识该描述符（协议 + 标志位）
    [[nodiscard]] virtual bool can_attach(const Descriptor& desc) const = 0;

    /// 映射并校验；失败返回 nullptr，err 可选
    virtual SegmentPtr attach(const Descriptor& desc, const AttachOptions& opts,
                              std::string* err) = 0;
};

using AttacherPtr = std::shared_ptr<Attacher>;

}  // namespace yyshm
