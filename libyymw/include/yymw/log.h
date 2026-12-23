/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   yymw 统一日志：分级输出 + 外部回调拦截
 * @file    log.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-23
 * **********************************************************************
 * @remarks
 * - 日志级别：Fatal / Critical / Error / Warning / Notice / Info /
 *   Debug / Trace（与 debug_simple.h 对齐），None 关闭全部。
 * - 默认输出到 stderr，格式为：
 *   [2026-12-23 21:02:35:947][yymw][F][1012389][main.cpp:5][func]:msg
 * - 外部可通过 setLogSink 设置回调，拿到结构化字段后归一化到自己
 *   的日志系统；回调存在时默认 stderr 输出自动关闭（避免重复）。
 * - 编译期总开关：定义 YYMW_DISABLE_LOG 后所有日志宏展开为空语句，
 *   Release 构建零开销。
 * - 线程安全：setLogLevel / setLogSink 运行时可调。
 ************************************************************************/
#pragma once

#include "yymw/export.h"

#include <cstdarg>
#include <cstring>
#include <functional>
#include <string>

namespace yymw {

/************************************************************************
 * @brief   日志级别枚举
 * **********************************************************************
 * @remarks
 * 数值越大越详细；setLogLevel 设为某级后，低于该级别的日志不输出。
 ************************************************************************/
enum class LogLevel
{
    None     = 0,  ///< 关闭全部日志
    Fatal,         ///< 致命错误，程序无法继续
    Critical,      ///< 严重错误，模块可能不可用
    Error,         ///< 错误，本次操作失败但不影响整体
    Warning,       ///< 警告，异常但可继续运行
    Notice,        ///< 重要事件（状态变化）
    Info,          ///< 一般信息
    Debug,         ///< 调试信息
    Trace,         ///< 最详细跟踪
};

/************************************************************************
 * @brief   日志回调签名
 * @param   level 日志级别
 * @param   file  源文件名（__FILE__ 基名）
 * @param   line  源行号
 * @param   func  函数名
 * @param   msg   格式化后的日志正文
 * **********************************************************************
 * @remarks
 * 回调存在时默认 stderr 输出关闭，全部日志由回调接管；
 * 传 nullptr 可恢复默认 stderr 输出。
 ************************************************************************/
using LogSink = std::function<void( LogLevel level,
                                     const char* file,
                                     int line,
                                     const char* func,
                                     const std::string& msg )>;

/************************************************************************
 * @brief   设置日志输出级别
 * @param   level 目标级别
 * **********************************************************************
 * @remarks
 * 运行时可调，立即生效。默认级别为 Info。
 ************************************************************************/
YYMW_API void setLogLevel( LogLevel level );

/************************************************************************
 * @brief   获取当前日志输出级别
 * @return  当前日志级别
 ************************************************************************/
YYMW_API LogLevel logLevel();

/************************************************************************
 * @brief   设置外部日志回调
 * @param   sink 回调函数，传 nullptr 恢复默认 stderr 输出
 * **********************************************************************
 * @remarks
 * 设置回调后默认 stderr 输出自动关闭；回调内不得再调用日志宏
 * （否则无限递归）。
 ************************************************************************/
YYMW_API void setLogSink( LogSink sink );

/************************************************************************
 * @brief   日志级别转单字符标识（F/C/E/W/N/I/D/T）
 * @param   level 日志级别
 * @return  单字符标识字符串（静态存储）
 ************************************************************************/
YYMW_API const char* logLevelChar( LogLevel level );

/************************************************************************
 * @brief   内部分派函数（宏调用，用户一般不直接调）
 * @param   level 日志级别
 * @param   file  源文件名
 * @param   line  源行号
 * @param   func  函数名
 * @param   fmt   printf 风格格式串
 * @param   ...   可变参数
 * **********************************************************************
 * @remarks
 * 内部完成级别过滤、vsnprintf 拼装、默认 stderr 输出或回调分派。
 ************************************************************************/
YYMW_API void logDispatch( LogLevel level,
                             const char* file,
                             int line,
                             const char* func,
                             const char* fmt,
                             ... );

}  // namespace yymw

// ======================================================================
// 日志宏：编译期开关 + 运行时级别过滤
// ======================================================================
#ifdef YYMW_DISABLE_LOG
  #define YYMW_LOG_FATAL(...)    ((void)0)
  #define YYMW_LOG_CRITICAL(...) ((void)0)
  #define YYMW_LOG_ERROR(...)    ((void)0)
  #define YYMW_LOG_WARNING(...)  ((void)0)
  #define YYMW_LOG_NOTICE(...)   ((void)0)
  #define YYMW_LOG_INFO(...)     ((void)0)
  #define YYMW_LOG_DEBUG(...)    ((void)0)
  #define YYMW_LOG_TRACE(...)    ((void)0)
#else
  /// 提取 __FILE__ 基名（运行时 strrchr，零编译开销）
  #define YYMW_FILE_BASE_ \
      ( strrchr( __FILE__, '/' ) ? strrchr( __FILE__, '/' ) + 1 : __FILE__ )

  #define YYMW_LOG_FATAL( ... )          \
      ::yymw::logDispatch( ::yymw::LogLevel::Fatal,    YYMW_FILE_BASE_, __LINE__, __func__, __VA_ARGS__ )
  #define YYMW_LOG_CRITICAL( ... )       \
      ::yymw::logDispatch( ::yymw::LogLevel::Critical, YYMW_FILE_BASE_, __LINE__, __func__, __VA_ARGS__ )
  #define YYMW_LOG_ERROR( ... )          \
      ::yymw::logDispatch( ::yymw::LogLevel::Error,    YYMW_FILE_BASE_, __LINE__, __func__, __VA_ARGS__ )
  #define YYMW_LOG_WARNING( ... )         \
      ::yymw::logDispatch( ::yymw::LogLevel::Warning,  YYMW_FILE_BASE_, __LINE__, __func__, __VA_ARGS__ )
  #define YYMW_LOG_NOTICE( ... )          \
      ::yymw::logDispatch( ::yymw::LogLevel::Notice,   YYMW_FILE_BASE_, __LINE__, __func__, __VA_ARGS__ )
  #define YYMW_LOG_INFO( ... )            \
      ::yymw::logDispatch( ::yymw::LogLevel::Info,     YYMW_FILE_BASE_, __LINE__, __func__, __VA_ARGS__ )
  #define YYMW_LOG_DEBUG( ... )          \
      ::yymw::logDispatch( ::yymw::LogLevel::Debug,    YYMW_FILE_BASE_, __LINE__, __func__, __VA_ARGS__ )
  #define YYMW_LOG_TRACE( ... )          \
      ::yymw::logDispatch( ::yymw::LogLevel::Trace,    YYMW_FILE_BASE_, __LINE__, __func__, __VA_ARGS__ )
#endif
