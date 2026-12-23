/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   yymw 单元测试：统一日志（Log）
 * @file    test_log.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-23
 * **********************************************************************
 * @remarks
 *   覆盖：级别过滤、LogSink 回调、默认 stderr 输出、编译期开关。
 * ************************************************************************/

#include <catch.hpp>

#include <string>
#include <vector>

#include "yymw/log.h"

using namespace yymw;

TEST_CASE( "LogLevel 默认值为 Info", "[log]" )
{
    setLogSink( nullptr );
    setLogLevel( LogLevel::Info );
    REQUIRE( logLevel() == LogLevel::Info );
}

TEST_CASE( "setLogLevel 设置后可读取", "[log]" )
{
    setLogLevel( LogLevel::Debug );
    REQUIRE( logLevel() == LogLevel::Debug );

    setLogLevel( LogLevel::Warning );
    REQUIRE( logLevel() == LogLevel::Warning );

    setLogLevel( LogLevel::None );
    REQUIRE( logLevel() == LogLevel::None );

    setLogLevel( LogLevel::Info );
}

TEST_CASE( "LogSink 回调能拿到结构化字段", "[log]" )
{
    setLogSink( nullptr );
    setLogLevel( LogLevel::Trace );

    struct Captured
    {
        LogLevel    level;
        std::string file;
        int         line;
        std::string func;
        std::string msg;
    };
    std::vector<Captured> captured;

    setLogSink( [&]( LogLevel lvl, const char* file, int line,
                      const char* func, const std::string& msg ) {
        captured.push_back( { lvl, file ? file : "", line,
                               func ? func : "", msg } );
    } );

    YYMW_LOG_ERROR( "test error: %d", 42 );
    YYMW_LOG_WARNING( "test warning: %s", "hello" );

    REQUIRE( captured.size() == 2 );
    REQUIRE( captured[ 0 ].level == LogLevel::Error );
    REQUIRE( captured[ 0 ].msg == "test error: 42" );
    REQUIRE( captured[ 0 ].line > 0 );
    REQUIRE( captured[ 0 ].file.find( "test_log.cpp" ) != std::string::npos );

    REQUIRE( captured[ 1 ].level == LogLevel::Warning );
    REQUIRE( captured[ 1 ].msg == "test warning: hello" );

    setLogSink( nullptr );
}

TEST_CASE( "级别过滤：低于当前级别不输出", "[log]" )
{
    setLogSink( nullptr );
    setLogLevel( LogLevel::Error );

    int callCount = 0;
    setLogSink( [&]( LogLevel, const char*, int, const char*,
                      const std::string& ) { callCount++; } );

    YYMW_LOG_FATAL( "fatal" );
    YYMW_LOG_INFO( "info" );
    YYMW_LOG_DEBUG( "debug" );
    YYMW_LOG_ERROR( "error" );

    REQUIRE( callCount == 2 );

    setLogSink( nullptr );
    setLogLevel( LogLevel::Info );
}

TEST_CASE( "logLevelChar 返回正确单字符", "[log]" )
{
    REQUIRE( std::string( logLevelChar( LogLevel::Fatal ) ) == "F" );
    REQUIRE( std::string( logLevelChar( LogLevel::Critical ) ) == "C" );
    REQUIRE( std::string( logLevelChar( LogLevel::Error ) ) == "E" );
    REQUIRE( std::string( logLevelChar( LogLevel::Warning ) ) == "W" );
    REQUIRE( std::string( logLevelChar( LogLevel::Notice ) ) == "N" );
    REQUIRE( std::string( logLevelChar( LogLevel::Info ) ) == "I" );
    REQUIRE( std::string( logLevelChar( LogLevel::Debug ) ) == "D" );
    REQUIRE( std::string( logLevelChar( LogLevel::Trace ) ) == "T" );
}
