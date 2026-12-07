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
    bool allow_name             = true;  ///< 允许 shm_open(name)
    bool allow_fd               = true;  ///< 允许 fd 通道
    bool read_only              = false;
    bool verify_generation      = true;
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
    /************************************************************************
     * @brief   销毁 Attacher 对象
     * **********************************************************************
     * @remarks
     ************************************************************************/
    virtual ~Attacher() = default;

    /************************************************************************
     * @brief   返回该映射端实现的共享内存协议
     * @return  该映射端对应的 Protocol 协议
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] virtual Protocol protocol() const = 0;

    /************************************************************************
     * @brief   快速判断是否认识该描述符（协议 + 标志位）
     * @param   desc 待判断的共享内存描述符
     * @return  true 表示可以映射该描述符，false 表示不支持
     * **********************************************************************
     * @remarks
     ************************************************************************/
    [[nodiscard]] virtual bool can_attach( const Descriptor& desc ) const = 0;

    /************************************************************************
     * @brief   按描述符和选项映射并校验共享内存段
     * @param   desc 共享内存描述符
     * @param   opts 映射选项
     * @param   err 可选的错误信息输出指针
     * @return  成功返回已持有一次引用的 Segment 指针，失败返回 nullptr
     * **********************************************************************
     * @remarks
     * 映射并校验；失败返回 nullptr，err 可选
     * 成功后返回的 Segment 已持有一次引用计数，由 SegmentPtr 析构自动 release
     ************************************************************************/
    virtual SegmentPtr attach( const Descriptor& desc,
                               const AttachOptions& opts,
                               std::string* err ) = 0;
};

using AttacherPtr = std::shared_ptr<Attacher>;

}  // namespace yyshm
