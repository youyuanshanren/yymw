#pragma once

// ======================================================================
// 符号导出宏（跨平台）
// ======================================================================
#if defined( _WIN32 ) || defined( __CYGWIN__ )
#if defined( YYMW_BUILDING_LIBRARY )
#define YYMW_API __declspec( dllexport )
#else
#define YYMW_API __declspec( dllimport )
#endif
#else
#define YYMW_API __attribute__( ( visibility( "default" ) ) )
#endif
