/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   源码文件：qnx_gpp_fix.h
 * @file    qnx_gpp_fix.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

/* ======================================================================
 * QNX 7.1 SDP + GNU libstdc++（gcc_ntoaarch64le_gpp 变体）兼容补丁。
 *
 * 问题：QNX 的 <yvals.h>（被 QNX 的 <stddef.h> 包含）定义了
 *   #define _C2 1   /* 0 if not 2's complement * /
 * 这是 Dinkum 库的兼容宏，但 GCC 8 的 libstdc++ 在 stl_map.h /
 * stl_multimap.h 中把 _C2 用作模板参数名，导致 <map>/<multimap>
 * 头文件解析失败（"expected a type, got '1'"）。
 *
 * 修复：在所有头文件之前先展开 <yvals.h>（其自身有 include guard，
 * 不会被重复定义），再 #undef _C2。之后编译单元里 _C2 不再是宏。
 *
 * 通过 -include 选项强制注入（见 cmake/yymwOptions.cmake 的 QNX 分支）。
 * ====================================================================== */

#ifndef _YVALS
#include <yvals.h>
#endif

#undef _C2
