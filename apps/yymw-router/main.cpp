/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   yymw-router — 类 zenoh router 的中心节点进程（DESIGN §18）
 * @file    main.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-11
 * **********************************************************************
 * @remarks
 * 不是新的协议栈：一个默认开启全部中心能力的 yymw 常驻节点。
 *   - 固定 relay（node_role.router && relay.enabled）：跨系统大数据单 TCP
 *     入口 + 本系统扇出，(src_uuid, seq) 透传；
 *   - 历史回看（history.patterns）：内存环形缓存 + yymw.router.QueryHistory
 *     查询（zenoh storage 插件 "Subscriber+Queryable" 的内建化，不落盘）；
 *   - 控制面：yymw.ctrl.ListNodes / ListTopics / GetStats。
 * 能力全部由配置文件驱动（DESIGN §18.6），进程身份固定为 router：
 *   - node_role.router / router.enabled：进程存在即为此目的，配置无法关闭；
 *   - router.advertise（默认 true）：false = 不通告 kCapRouter caps，业务
 *     节点视其为普通节点，全量直连（等价无 router 部署形态）；
 *   - router.control_services（默认 true）：false = 不注册 yymw.ctrl.* /
 *     yymw.router.* RPC；
 *   - relay.enabled（默认 true）：false = 不做聚合订阅与扇出，数据全直连；
 *   - history.patterns（默认空）：不做任何镜像订阅（零备份开销），仅对
 *     显式列出的 pattern 备份；分块消息（大帧）不入历史；
 *   - 无 router 部署（或本进程 advertise=false）：业务节点 relay.direct_
 *     fallback（默认 true）保持原有自动直连组网，行为与引入 router 前一致。
 * 用法：
 *   yymw-router --config /etc/yymw/router.json        # daemon
 *   yymw-router --once   --config router.json         # 前台单实例调试
 *   yymw-router --stats  [--config router.json]       # 查询运行中 router
 *   yymw-router --nodes  [--config router.json]
 *   yymw-router --topics [--config router.json]
 *   yymw-router --backlog [topic] [--config router.json]
 *   yymw-router -v | --version                        # 版本/commit/编译时间
 *   yymw-router -a | --about                          # 进程与库信息
 *   yymw-router -h | --help                           # 帮助
 ************************************************************************/

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "router_config.h"
#include "yymw/config.h"
#include "yymw/environment.h"
#include "yymw/middleware.h"
#include "yymw/rpc_client.h"
#include "yymw/version.h"

namespace {

std::atomic<bool> g_stop { false };

void onSignal( int )
{
    g_stop.store( true );
}

struct Options
{
    std::string config_file = "router.json";
    enum class Mode
    {
        Daemon,  ///< 常驻 router 节点
        Stats,   ///< 查询 GetStats
        Nodes,   ///< 查询 ListNodes
        Topics,  ///< 查询 ListTopics
        Backlog, ///< 查询 ListBacklog
        Once,    ///< daemon 前台（语义同 Daemon，供调试/脚本）
    } mode = Mode::Daemon;
    std::string backlog_topic;  // Backlog 模式可选过滤
    bool show_help    = false;
    bool show_version = false;
    bool show_about   = false;
};

void usage()
{
    std::printf(
        "usage: yymw-router --config <json> [--once]\n"
        "       yymw-router (--stats|--nodes|--topics) [--config <json>]\n"
        "       yymw-router --backlog [topic] [--config <json>]\n"
        "       yymw-router -v | --version\n"
        "       yymw-router -a | --about\n"
        "       yymw-router -h | --help\n"
        "\n"
        "options:\n"
        "  --config <json>   配置文件路径（默认 router.json）\n"
        "  --once            daemon 前台单实例调试\n"
        "  --stats           查询运行中 router 的 GetStats\n"
        "  --nodes           查询运行中 router 的节点列表\n"
        "  --topics          查询运行中 router 的主题列表\n"
        "  --backlog [topic] 查询历史回看队列\n"
        "  -v, --version     打印版本号、git commit、编译时间\n"
        "  -a, --about       打印进程/库/配置体系说明\n"
        "  -h, --help        打印本帮助\n" );
}

void printVersion()
{
    std::printf( "yymw-router %s\n"
                 "git commit: %s\n"
                 "build time: %s\n",
                 yymw::version(),
                 yymw::gitCommit(),
                 yymw::buildTimestamp() );
}

void printAbout()
{
    std::printf(
        "yymw-router — yymw 中心路由节点进程（DESIGN §18）\n"
        "version: %s\n"
        "git commit: %s\n"
        "build time: %s\n"
        "library: %s\n"
        "capabilities: fixed relay / history replay / control-plane RPC\n"
        "config: libyymw struct Config + router yypack JSON parser + "
        "environment.h\n"
        "usage: yymw-router --config <json> [--once]\n"
        "       yymw-router (--stats|--nodes|--topics|--backlog [topic]) "
        "[--config <json>]\n",
        yymw::version(),
        yymw::gitCommit(),
        yymw::buildTimestamp(),
        yymw::buildString() );
}

bool parseArgs( int argc, char** argv, Options* opt )
{
    for ( int i = 1; i < argc; ++i )
    {
        const std::string a = argv[ i ];
        if ( a == "--config" && i + 1 < argc )
        {
            opt->config_file = argv[ ++i ];
        }
        else if ( a == "--once" )
        {
            opt->mode = Options::Mode::Once;
        }
        else if ( a == "--stats" )
        {
            opt->mode = Options::Mode::Stats;
        }
        else if ( a == "--nodes" )
        {
            opt->mode = Options::Mode::Nodes;
        }
        else if ( a == "--topics" )
        {
            opt->mode = Options::Mode::Topics;
        }
        else if ( a == "--backlog" )
        {
            opt->mode = Options::Mode::Backlog;
            // 允许 `--backlog topic` 与 `--backlog --config ...` 两种写法
            if ( i + 1 < argc && std::strncmp( argv[ i + 1 ], "--", 2 ) != 0 )
            {
                opt->backlog_topic = argv[ ++i ];
            }
        }
        else if ( a == "--help" || a == "-h" )
        {
            opt->show_help = true;
            return true;
        }
        else if ( a == "--version" || a == "-v" )
        {
            opt->show_version = true;
            return true;
        }
        else if ( a == "--about" || a == "-a" )
        {
            opt->show_about = true;
            return true;
        }
        else
        {
            std::fprintf( stderr, "yymw-router: unknown arg '%s'\n", a.c_str() );
            usage();
            return false;
        }
    }
    return true;
}

// daemon 模式：加载配置并固定 router 身份（本进程存在即为此目的）。
// 能力开关全部跟随配置文件（DESIGN §18.6）：relay / history / 控制面 /
// caps 通告，不做任何强制开启，避免默认全量镜像订阅的性能损失。
int runDaemon( const Options& opt )
{
    yymw::Config cfg;
    std::string err;
    if ( !loadRouterConfigFile( opt.config_file, cfg, &err ) )
    {
        std::fprintf( stderr,
                      "yymw-router: config '%s' not loaded (%s); using defaults\n",
                      opt.config_file.c_str(),
                      err.c_str() );
    }
    std::vector<std::string> env_warnings;
    yymw::applyEnvironment( cfg, yymw::EnvApplyMode::FillMissing, &env_warnings );
    for ( const auto& w : env_warnings )
    {
        std::fprintf( stderr, "yymw-router: env warning: %s\n", w.c_str() );
    }
    // 进程身份：存在即 router（配置无法关闭；其余能力见下方配置项）
    cfg.node_role.router = true;
    cfg.router.enabled   = true;
    if ( cfg.node_name.empty() )
    {
        cfg.node_name = "yymw-router";
    }
    // router 必须可被连接：确保有监听（0 端口自动分配，经 HELLO/beacon 通告）
    if ( cfg.net.tcp_listen.empty() && cfg.listen_endpoint.empty() )
    {
        cfg.net.tcp_listen = "0.0.0.0:7447";
    }

    yymw::Middleware mw;
    if ( !mw.initialize( cfg ) )
    {
        std::fprintf( stderr, "yymw-router: middleware initialize failed\n" );
        return 1;
    }
    if ( !mw.enableDiscovery( "role=yymw-router", nullptr, nullptr ) )
    {
        std::fprintf( stderr, "yymw-router: enableDiscovery failed\n" );
    }
    std::printf( "yymw-router started: node=%s listen=%s\n"
                 "  advertise=%d relay=%d control=%d history=%zu pattern(s)\n",
                 mw.stats().node_id.c_str(),
                 cfg.net.tcp_listen.c_str(),
                 cfg.router.advertise ? 1 : 0,
                 cfg.relay.enabled ? 1 : 0,
                 cfg.router.control_services ? 1 : 0,
                 cfg.history.patterns.size() );
    if ( cfg.history.patterns.empty() )
    {
        std::printf( "  (history.patterns empty: no mirror subscription, "
                     "zero backup overhead)\n" );
    }

    std::signal( SIGINT, onSignal );
    std::signal( SIGTERM, onSignal );
    while ( !g_stop.load() )
    {
        std::this_thread::sleep_for( std::chrono::milliseconds( 100 ) );
    }
    std::printf( "yymw-router: shutting down...\n" );
    mw.shutdown();
    return 0;
}

// client 模式：临时节点经发现连到 router，调用控制/历史服务并打印。
int runQuery( const Options& opt )
{
    const char* service = "yymw.ctrl.GetStats";
    std::string request;
    switch ( opt.mode )
    {
        case Options::Mode::Stats:  service = "yymw.ctrl.GetStats";   break;
        case Options::Mode::Nodes:  service = "yymw.ctrl.ListNodes";  break;
        case Options::Mode::Topics: service = "yymw.ctrl.ListTopics"; break;
        case Options::Mode::Backlog :
        {
            service = "yymw.router.ListBacklog";
            request = opt.backlog_topic;
            break;
        }
        default :
            return 2;
    }

    yymw::Config cfg;
    std::string err;
    if ( !loadRouterConfigFile( opt.config_file, cfg, &err ) )
    {
        // 查询模式允许无配置文件（仅借 discovery 参数）
        cfg = yymw::Config::createDefault();
    }
    std::vector<std::string> env_warnings;
    yymw::applyEnvironment( cfg, yymw::EnvApplyMode::FillMissing, &env_warnings );
    cfg.node_name        = "yymw-router-ctl";
    cfg.node_role.router = false;
    cfg.router.enabled   = false;

    yymw::Middleware mw;
    if ( !mw.initialize( cfg ) )
    {
        std::fprintf( stderr, "yymw-router --stats: initialize failed\n" );
        return 1;
    }
    mw.enableDiscovery( std::string(), nullptr, nullptr );

    auto client = mw.createRpcClient( service );
    if ( !client )
    {
        std::fprintf( stderr, "yymw-router --stats: createRpcClient failed\n" );
        mw.shutdown();
        return 1;
    }
    if ( !client->waitForService( 5000 ) )
    {
        std::fprintf( stderr,
                      "yymw-router --stats: no running router found "
                      "(service '%s' not advertised within 5s)\n",
                      service );
        mw.shutdown();
        return 1;
    }
    const std::string reply = client->call( request, 5000 );
    std::fputs( reply.c_str(), stdout );
    if ( !reply.empty() && reply.back() != '\n' )
    {
        std::putchar( '\n' );
    }
    mw.shutdown();
    return 0;
}

}  // namespace

int main( int argc, char** argv )
{
    Options opt;
    if ( !parseArgs( argc, argv, &opt ) )
    {
        return 2;
    }
    if ( opt.show_help )
    {
        usage();
        return 0;
    }
    if ( opt.show_version )
    {
        printVersion();
        return 0;
    }
    if ( opt.show_about )
    {
        printAbout();
        return 0;
    }
    switch ( opt.mode )
    {
        case Options::Mode::Stats :
        case Options::Mode::Nodes :
        case Options::Mode::Topics :
        case Options::Mode::Backlog :
            return runQuery( opt );
        case Options::Mode::Once :
        case Options::Mode::Daemon :
        default :
            return runDaemon( opt );
    }
}
