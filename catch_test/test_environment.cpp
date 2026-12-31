// 环境变量权威清单与 applyEnvironment 单测
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

#include "catch.hpp"

#include "yymw/config.h"
#include "yymw/environment.h"

namespace {

void setEnv( const char* name, const char* value )
{
#if defined( _WIN32 )
    _putenv_s( name, value != nullptr ? value : "" );
#else
    if ( value != nullptr )
    {
        ::setenv( name, value, 1 );
    }
    else
    {
        ::unsetenv( name );
    }
#endif
}

struct EnvGuard
{
    std::vector<std::pair<std::string, std::string>> saved;
    std::vector<std::string> absent;

    explicit EnvGuard( const std::vector<const char*>& names )
    {
        for ( const char* n : names )
        {
            const char* v = std::getenv( n );
            if ( v != nullptr )
            {
                saved.emplace_back( n, v );
            }
            else
            {
                absent.emplace_back( n );
            }
        }
    }

    ~EnvGuard()
    {
        for ( const auto& kv : saved )
        {
            setEnv( kv.first.c_str(), kv.second.c_str() );
        }
        for ( const auto& n : absent )
        {
            setEnv( n.c_str(), nullptr );
        }
    }
};

const std::vector<const char*>& allNames()
{
    static const std::vector<const char*> names = {
        "YYMW_LOG",
        "YYMW_HOST_ID",
        "YYMW_REGISTRY_DIR",
        "YYMW_IPC_DIR",
        "YYMW_ENABLE_QNX_TYPED_MEM",
        "YYMW_QNX_TYPED_MEM_PATH",
    };
    return names;
}

void clearEnv()
{
    for ( const char* n : allNames() )
    {
        setEnv( n, nullptr );
    }
}

}  // namespace

TEST_CASE( "environment: metadata table complete and unique" )
{
    const auto& vars = yymw::environmentVariables();
    REQUIRE( vars.size() == 6 );
    std::vector<std::string> names;
    for ( const auto& v : vars )
    {
        REQUIRE( v.name != nullptr );
        REQUIRE( v.config_path != nullptr );
        REQUIRE( v.type != nullptr );
        REQUIRE( v.default_value != nullptr );
        REQUIRE( v.platforms != nullptr );
        REQUIRE( v.scope != nullptr );
        REQUIRE( v.precedence != nullptr );
        REQUIRE( v.description != nullptr );
        REQUIRE( std::string( v.config_path ).size() > 0 );
        REQUIRE( std::string( v.precedence ).size() > 0 );
        REQUIRE( std::string( v.description ).size() > 0 );
        names.emplace_back( v.name );
    }
    for ( size_t i = 0; i < names.size(); ++i )
    {
        for ( size_t j = i + 1; j < names.size(); ++j )
        {
            CHECK( names[ i ] != names[ j ] );
        }
    }
}

TEST_CASE( "environment: FillMissing fills empty fields, Override overrides" )
{
    EnvGuard guard( allNames() );
    clearEnv();

    setEnv( "YYMW_LOG", "2" );
    setEnv( "YYMW_HOST_ID", "env-host" );
    setEnv( "YYMW_REGISTRY_DIR", "/env/reg" );
    setEnv( "YYMW_IPC_DIR", "/env/ipc" );
    setEnv( "YYMW_ENABLE_QNX_TYPED_MEM", "1" );
    setEnv( "YYMW_QNX_TYPED_MEM_PATH", "/env/typed" );

    yymw::Config cfg = yymw::Config::createDefault();
    std::vector<std::string> warnings;
    CHECK( yymw::applyEnvironment( cfg, yymw::EnvApplyMode::FillMissing, &warnings ) );
    CHECK( cfg.log.has_level );
    CHECK( cfg.log.level == yymw::LogLevel::Info );
    CHECK( cfg.discovery.host_id == "env-host" );
    CHECK( cfg.registry.segment_dir == "/env/reg" );
    CHECK( cfg.net.ipc_dir == "/env/ipc" );
    CHECK( cfg.shm.qnx_typed_memory.enabled );
    CHECK( cfg.shm.qnx_typed_memory.device_path == "/env/typed" );

    // FillMissing 不覆盖已有值
    yymw::Config preset = yymw::Config::createDefault();
    preset.log.has_level = true;
    preset.log.level     = yymw::LogLevel::Debug;
    preset.discovery.host_id = "explicit-host";
    preset.registry.segment_dir = "/explicit/reg";
    preset.net.ipc_dir = "/explicit/ipc";
    preset.shm.qnx_typed_memory.enabled = false;
    preset.shm.qnx_typed_memory.device_path = "/explicit/typed";
    CHECK( yymw::applyEnvironment( preset, yymw::EnvApplyMode::FillMissing ) );
    CHECK( preset.log.level == yymw::LogLevel::Debug );
    CHECK( preset.discovery.host_id == "explicit-host" );
    CHECK( preset.registry.segment_dir == "/explicit/reg" );
    CHECK( preset.net.ipc_dir == "/explicit/ipc" );
    // bool 默认 false：FillMissing 下环境变量可开启（无法区分显式 false）
    CHECK( preset.shm.qnx_typed_memory.enabled );
    CHECK( preset.shm.qnx_typed_memory.device_path == "/explicit/typed" );

    // Override 覆盖
    CHECK( yymw::applyEnvironment( preset, yymw::EnvApplyMode::Override ) );
    CHECK( preset.log.level == yymw::LogLevel::Info );
    CHECK( preset.discovery.host_id == "env-host" );
    CHECK( preset.registry.segment_dir == "/env/reg" );
    CHECK( preset.net.ipc_dir == "/env/ipc" );
    CHECK( preset.shm.qnx_typed_memory.enabled );
    CHECK( preset.shm.qnx_typed_memory.device_path == "/env/typed" );
}

TEST_CASE( "environment: YYMW_LOG unset/empty/0/1/2/3 mapping" )
{
    EnvGuard guard( allNames() );
    clearEnv();

    auto applyLog = []( const char* value ) -> yymw::LogLevel
    {
        setEnv( "YYMW_LOG", value );
        yymw::Config cfg = yymw::Config::createDefault();
        CHECK( yymw::applyEnvironment( cfg, yymw::EnvApplyMode::Override ) );
        CHECK( cfg.log.has_level );
        return cfg.log.level;
    };

    CHECK( applyLog( nullptr ) == yymw::LogLevel::Error );
    CHECK( applyLog( "" ) == yymw::LogLevel::Error );
    CHECK( applyLog( "0" ) == yymw::LogLevel::None );
    CHECK( applyLog( "1" ) == yymw::LogLevel::Warning );
    CHECK( applyLog( "2" ) == yymw::LogLevel::Info );
    CHECK( applyLog( "3" ) == yymw::LogLevel::Debug );
    CHECK( applyLog( "9" ) == yymw::LogLevel::Debug );
}

TEST_CASE( "environment: YYMW_REGISTRY_DIR FillMissing precedence" )
{
    EnvGuard guard( allNames() );
    clearEnv();
    setEnv( "YYMW_REGISTRY_DIR", "/env/registry" );

    yymw::Config cfg = yymw::Config::createDefault();
    CHECK( cfg.registry.segment_dir.empty() );
    CHECK( yymw::applyEnvironment( cfg, yymw::EnvApplyMode::FillMissing ) );
    CHECK( cfg.registry.segment_dir == "/env/registry" );

    yymw::Config explicitCfg = yymw::Config::createDefault();
    explicitCfg.registry.segment_dir = "/explicit/registry";
    CHECK( yymw::applyEnvironment( explicitCfg, yymw::EnvApplyMode::FillMissing ) );
    CHECK( explicitCfg.registry.segment_dir == "/explicit/registry" );
}
