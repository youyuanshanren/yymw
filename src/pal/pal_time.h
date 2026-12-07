/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   PAL 时间原语：一律使用单调时钟（DESIGN §10，禁止墙钟做超时/租约）。
 * @file    pal_time.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once
// PAL 时间原语：一律使用单调时钟（DESIGN §10，禁止墙钟做超时/租约）。
#include <cstdint>

namespace yymw {
namespace pal {

/// 单调时钟毫秒（进程/系统启动以来）
std::uint64_t now_ms();
/// 单调时钟微秒
std::uint64_t now_us();
/// 睡眠指定毫秒（被信号打断也会尽量补睡）
void sleep_ms(std::uint32_t ms);

}  // namespace pal
}  // namespace yymw
