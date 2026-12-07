/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   全库唯一的平台判断入口。业务代码只使用 YYMW_PLATFORM_*，不要直接写
 * @file    platform.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once

// ======================================================================
// 平台识别宏
//
// 全库唯一的平台判断入口。业务代码只使用 YYMW_PLATFORM_*，不要直接写
// _WIN32 / __ANDROID__ / __QNX__，便于交叉编译时统一调整。
//
// 可用宏：
//   YYMW_PLATFORM_WINDOWS   1 = Windows（MSVC / MinGW / Cygwin）
//   YYMW_PLATFORM_LINUX     1 = Linux 桌面/服务器（非 Android）
//   YYMW_PLATFORM_ANDROID   1 = Android（__ANDROID__ 优先于 __linux__）
//   YYMW_PLATFORM_QNX       1 = QNX 7.x
//   YYMW_PLATFORM_APPLE     1 = macOS / iOS
//   YYMW_PLATFORM_UNKNOWN   1 = 其它
//
//   YYMW_PLATFORM_POSIX     1 = 具备 POSIX 语义（shm_open / AF_UNIX /
//                               pthread），即 Linux / Android / QNX / Apple
//   YYMW_PLATFORM_NAME      平台名（日志、能力上报用）
//   YYMW_SHM_PLATFORM_NAME  默认共享内存协议名（win32 / posix / qnx-posix）
//
// 交叉编译若编译器预定义不可靠，可直接在命令行指定（跳过自动探测）：
//   -DYYMW_PLATFORM_LINUX=1 / -DYYMW_PLATFORM_WINDOWS=1 / ...
// ======================================================================

// ---- 主平台判定（顺序敏感：Android 先于 Linux，Cygwin 归 Windows）----
#if !defined(YYMW_PLATFORM_WINDOWS) && !defined(YYMW_PLATFORM_LINUX) && \
    !defined(YYMW_PLATFORM_ANDROID) && !defined(YYMW_PLATFORM_QNX) &&   \
    !defined(YYMW_PLATFORM_APPLE) && !defined(YYMW_PLATFORM_UNKNOWN)
#    if defined(_WIN32) || defined(__CYGWIN__)
#        define YYMW_PLATFORM_WINDOWS 1
#    elif defined(__ANDROID__)
#        define YYMW_PLATFORM_ANDROID 1
#    elif defined(__QNX__) || defined(__QNXNTO__)
#        define YYMW_PLATFORM_QNX 1
#    elif defined(__APPLE__)
#        define YYMW_PLATFORM_APPLE 1
#    elif defined(__linux__)
#        define YYMW_PLATFORM_LINUX 1
#    else
#        define YYMW_PLATFORM_UNKNOWN 1
#    endif
#endif

// ---- 缺省补 0，保证 #if YYMW_PLATFORM_XXX 始终可求值 ----
#ifndef YYMW_PLATFORM_WINDOWS
#    define YYMW_PLATFORM_WINDOWS 0
#endif
#ifndef YYMW_PLATFORM_LINUX
#    define YYMW_PLATFORM_LINUX 0
#endif
#ifndef YYMW_PLATFORM_ANDROID
#    define YYMW_PLATFORM_ANDROID 0
#endif
#ifndef YYMW_PLATFORM_QNX
#    define YYMW_PLATFORM_QNX 0
#endif
#ifndef YYMW_PLATFORM_APPLE
#    define YYMW_PLATFORM_APPLE 0
#endif
#ifndef YYMW_PLATFORM_UNKNOWN
#    define YYMW_PLATFORM_UNKNOWN 0
#endif

// ---- 派生平台属性 ----
#if YYMW_PLATFORM_LINUX || YYMW_PLATFORM_ANDROID || YYMW_PLATFORM_QNX || YYMW_PLATFORM_APPLE
#    define YYMW_PLATFORM_POSIX 1
#else
#    define YYMW_PLATFORM_POSIX 0
#endif

// ---- 平台名 ----
#if YYMW_PLATFORM_WINDOWS
#    define YYMW_PLATFORM_NAME "windows"
#    define YYMW_SHM_PLATFORM_NAME "win32"
#elif YYMW_PLATFORM_ANDROID
#    define YYMW_PLATFORM_NAME "android"
#    define YYMW_SHM_PLATFORM_NAME "ashmem"
#elif YYMW_PLATFORM_QNX
#    define YYMW_PLATFORM_NAME "qnx"
#    define YYMW_SHM_PLATFORM_NAME "qnx-posix"
#elif YYMW_PLATFORM_APPLE
#    define YYMW_PLATFORM_NAME "apple"
#    define YYMW_SHM_PLATFORM_NAME "posix"
#elif YYMW_PLATFORM_LINUX
#    define YYMW_PLATFORM_NAME "linux"
#    define YYMW_SHM_PLATFORM_NAME "posix"
#else
#    define YYMW_PLATFORM_NAME "unknown"
#    define YYMW_SHM_PLATFORM_NAME "invalid"
#endif
