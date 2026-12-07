/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   平台适配层：pal_time.cpp
 * @file    pal_time.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "pal_time.h"

#include <chrono>
#include <thread>

#if defined( __linux__ ) || defined( __QNX__ ) || defined( __ANDROID__ )
#include <ctime>
#endif

namespace yymw {
namespace pal {

std::uint64_t now_ms()
{
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch() )
            .count() );
}

std::uint64_t now_us()
{
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch() )
            .count() );
}

void sleep_ms( std::uint32_t ms )
{
    std::this_thread::sleep_for( std::chrono::milliseconds( ms ) );
}

}  // namespace pal
}  // namespace yymw
