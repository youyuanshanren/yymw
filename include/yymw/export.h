#pragma once

#include "yymw/platform.h"

// ======================================================================
// 符号导出宏（跨平台）
//
// Windows：__declspec(dllexport/dllimport)
//   静态库（YYMW_STATIC_LIB）不需要 declspec，否则 MSVC 会告警 C4273；
// GCC/Clang：visibility("default")
// ======================================================================
#if defined(YYMW_STATIC_LIB)
#    define YYMW_API
#elif YYMW_PLATFORM_WINDOWS
#    if defined(YYMW_BUILDING_LIBRARY)
#        define YYMW_API __declspec(dllexport)
#    else
#        define YYMW_API __declspec(dllimport)
#    endif
#else
#    define YYMW_API __attribute__((visibility("default")))
#endif
