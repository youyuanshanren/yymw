/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   yymw 单元测试：版本与构建信息（Version/BuildInfo）
 * @file    test_version.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-30
 * **********************************************************************
 * @remarks
 *   覆盖：语义版本分段、git 短码格式、__DATE__/__TIME__ 时间戳、
 *   单行版本标记、versionBanner 一致性、logVersion 经 LogSink 回调。
 * ************************************************************************/

#include <catch.hpp>

#include <string>
#include <vector>

#include "yymw/log.h"
#include "yymw/version.h"

using namespace yymw;

namespace {

bool allDigits( const std::string& s )
{
    if ( s.empty() )
    {
        return false;
    }
    for ( char c : s )
    {
        if ( c < '0' || c > '9' )
        {
            return false;
        }
    }
    return true;
}

}  // namespace

TEST_CASE( "语义版本号与分段 API 一致", "[version]" )
{
    const std::string v = version();
    REQUIRE( !v.empty() );

    const size_t dot1 = v.find( '.' );
    const size_t dot2 = ( dot1 == std::string::npos )
                            ? std::string::npos
                            : v.find( '.', dot1 + 1 );
    REQUIRE( dot1 != std::string::npos );
    REQUIRE( dot2 != std::string::npos );
    REQUIRE( v.find( '.', dot2 + 1 ) == std::string::npos );

    const std::string major = v.substr( 0, dot1 );
    const std::string minor = v.substr( dot1 + 1, dot2 - dot1 - 1 );
    const std::string patch = v.substr( dot2 + 1 );
    REQUIRE( allDigits( major ) );
    REQUIRE( allDigits( minor ) );
    REQUIRE( allDigits( patch ) );

    REQUIRE( versionMajor() == std::stoi( major ) );
    REQUIRE( versionMinor() == std::stoi( minor ) );
    REQUIRE( versionPatch() == std::stoi( patch ) );
}

TEST_CASE( "git 提交短码格式合法", "[version]" )
{
    const std::string g = gitCommit();
    REQUIRE( !g.empty() );

    if ( g == "unknown" )
    {
        SUCCEED( "非 git 构建环境，gitCommit 退化 unknown" );
        return;
    }

    std::string hash = g;
    const size_t suffix = hash.find( "-dirty" );
    if ( suffix != std::string::npos )
    {
        REQUIRE( suffix == hash.size() - 6 );
        hash = hash.substr( 0, suffix );
    }

    REQUIRE( hash.size() >= 4 );
    REQUIRE( hash.size() <= 40 );
    for ( char c : hash )
    {
        const bool hex = ( c >= '0' && c <= '9' ) ||
                         ( c >= 'a' && c <= 'f' );
        REQUIRE( hex );
    }
}

TEST_CASE( "编译时间戳符合 __DATE__ __TIME__ 布局", "[version]" )
{
    const std::string ts = buildTimestamp();
    REQUIRE( ts.size() == 20 );
    REQUIRE( ts[ 3 ] == ' ' );
    REQUIRE( ts[ 6 ] == ' ' );
    REQUIRE( ts[ 11 ] == ' ' );
    REQUIRE( ts[ 14 ] == ':' );
    REQUIRE( ts[ 17 ] == ':' );
}

TEST_CASE( "buildString 包含全部版本要素且 banner 一致", "[version]" )
{
    const std::string full = buildString();
    REQUIRE( !full.empty() );
    REQUIRE( full.find( "[yymw]" ) != std::string::npos );
    REQUIRE( full.find( version() ) != std::string::npos );
    REQUIRE( full.find( gitCommit() ) != std::string::npos );
    REQUIRE( full.find( buildTimestamp() ) != std::string::npos );
    REQUIRE( full.find( "build=" ) != std::string::npos );

    REQUIRE( versionBanner() == full );
}

TEST_CASE( "logVersion 经 LogSink 回调输出版本标记", "[version]" )
{
    setLogSink( nullptr );
    setLogLevel( LogLevel::Info );

    struct Captured
    {
        LogLevel    level;
        std::string msg;
    };
    std::vector<Captured> captured;
    setLogSink( [ & ]( LogLevel lvl, const char*, int, const char*,
                       const std::string& msg ) {
        captured.push_back( { lvl, msg } );
    } );

    logVersion();

    REQUIRE( captured.size() == 1 );
    REQUIRE( captured[ 0 ].level == LogLevel::Info );
    REQUIRE( captured[ 0 ].msg.find( buildString() ) != std::string::npos );

    setLogSink( nullptr );
    setLogLevel( LogLevel::Info );
}
