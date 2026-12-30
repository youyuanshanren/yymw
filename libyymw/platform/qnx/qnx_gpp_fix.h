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
 * QNX 7.1 SDP + GNU libstdc++ (gcc_ntoaarch64le_gpp variant) compat fix.
 *
 * Problem: QNX <yvals.h> (included via QNX <stddef.h>) defines
 *   #define _C2 1   (0 if not 2's complement)
 * This is a Dinkum-library compat macro, but GCC 8 libstdc++ uses _C2 as
 * a template parameter name in stl_map.h / stl_multimap.h, breaking
 * <map>/<multimap> parsing (expected a type, got '1').
 *
 * Fix: expand <yvals.h> first (it has its own include guard, so it is
 * not redefined), then #undef _C2. Afterwards _C2 is no longer a macro
 * in the translation unit.
 *
 * Forced in via the -include option (see the QNX branch of the project's
 * CMakeLists).
 * ====================================================================== */

#ifndef _YVALS
#include <yvals.h>
#endif

#undef _C2
