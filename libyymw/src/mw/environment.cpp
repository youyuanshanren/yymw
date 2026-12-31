/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   yymw 运行时环境变量权威清单与统一应用入口实现
 * @file    environment.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-31
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "yymw/environment.h"

#include <cstdlib>

namespace yymw {
namespace {

constexpr const char* kPrecedence =
    "C++/JSON 显式值 > 环境变量 > 编译默认/OS 探测";

/************************************************************************
 * @brief   环境变量表唯一数据源（X-macro，避免清单与实现漂移）
 ************************************************************************/
#define YYMW_ENV_TABLE( X )                                                    \
    X( YYMW_LOG,                                                               \
       "log.level",                                                            \
       "int(0..N)",                                                            \
       "未设置/空串=Error；0=None；1=Warning；2=Info；>=3=Debug",              \
       "ALL",                                                                  \
       "library",                                                              \
       kPrecedence,                                                            \
       "日志级别；未设置/空串默认 Error，显式 0 全关；common.h 早期引导保留" ) \
    X( YYMW_HOST_ID,                                                           \
       "discovery.host_id",                                                    \
       "string",                                                               \
       "空=自动（boot_id/machine-id/MachineGuid/随机）",                        \
       "ALL",                                                                  \
       "library",                                                              \
       "discovery.host_id > YYMW_HOST_ID > OS 探测",                           \
       "共享内存域 ID；空配置时由 resolveHostId 按 OS 兜底链确定" )            \
    X( YYMW_REGISTRY_DIR,                                                      \
       "registry.segment_dir",                                                 \
       "path",                                                                 \
       "/data/local/tmp（Android）",                                           \
       "Android",                                                              \
       "library",                                                              \
       "registry.segment_dir > YYMW_REGISTRY_DIR > /data/local/tmp",           \
       "全局注册表段文件目录；仅 Android 普通文件实现生效，其它 POSIX 走 shm_open" ) \
    X( YYMW_IPC_DIR,                                                           \
       "net.ipc_dir",                                                          \
       "path",                                                                 \
       "/tmp（QNX/文件路径平台）",                                             \
       "QNX,POSIX",                                                            \
       "library",                                                              \
       "net.ipc_path > net.ipc_dir > YYMW_IPC_DIR > 平台默认",                 \
       "UDS 绑定目录；Linux/Android 自动绑定抽象命名空间套接字时忽略" )        \
    X( YYMW_ENABLE_QNX_TYPED_MEM,                                              \
       "shm.qnx_typed_memory.enabled",                                         \
       "bool",                                                                 \
       "false",                                                                \
       "QNX",                                                                  \
       "library",                                                              \
       "shm.qnx_typed_memory.enabled > YYMW_ENABLE_QNX_TYPED_MEM",             \
       "是否注册 QNX typed memory provider；需编译开启 YYMW_HAS_QNX_TYPED_SHM" ) \
    X( YYMW_QNX_TYPED_MEM_PATH,                                                \
       "shm.qnx_typed_memory.device_path",                                     \
       "path",                                                                 \
       "/dev/mem/ram/contig-64M",                                              \
       "QNX",                                                                  \
       "library",                                                              \
       "shm.qnx_typed_memory.device_path > YYMW_QNX_TYPED_MEM_PATH > 默认路径", \
       "QNX typed memory 设备节点路径" )

/************************************************************************
 * @brief   把 YYMW_LOG 文本映射为日志级别枚举
 ************************************************************************/
LogLevel parseLogEnv( const char* raw )
{
    if ( raw == nullptr || raw[ 0 ] == '\0' )
    {
        return LogLevel::Error;  // 未设置/空串：错误默认可见
    }
    const int v = std::atoi( raw );
    if ( v <= 0 )
    {
        return LogLevel::None;  // 显式 0：全关
    }
    if ( v >= 3 )
    {
        return LogLevel::Debug;
    }
    if ( v == 2 )
    {
        return LogLevel::Info;
    }
    return LogLevel::Warning;
}

const char* getNonEmptyEnv( const char* name )
{
    const char* e = std::getenv( name );
    return ( e != nullptr && e[ 0 ] != '\0' ) ? e : nullptr;
}

}  // namespace

const std::vector<EnvironmentVariableInfo>& environmentVariables()
{
    static const std::vector<EnvironmentVariableInfo> kTable = {
#define YYMW_ENV_ROW( name, path, type, def, platforms, scope, prec, desc ) \
    EnvironmentVariableInfo { #name, path, type, def, platforms, scope, prec, desc },
        YYMW_ENV_TABLE( YYMW_ENV_ROW )
#undef YYMW_ENV_ROW
    };
    return kTable;
}

bool applyEnvironment( Config& cfg,
                       EnvApplyMode mode,
                       std::vector<std::string>* warnings )
{
    const bool overrideMode = ( mode == EnvApplyMode::Override );

    // ---- YYMW_LOG ----
    {
        const char* raw = std::getenv( "YYMW_LOG" );
        if ( raw != nullptr && raw[ 0 ] != '\0' )
        {
            char* end = nullptr;
            (void)std::strtol( raw, &end, 10 );
            if ( end == raw || ( end != nullptr && *end != '\0' ) )
            {
                if ( warnings != nullptr )
                {
                    warnings->push_back( std::string( "YYMW_LOG 非法值 '" ) + raw
                                         + "'，按 atoi 语义处理" );
                }
            }
        }
        if ( overrideMode || !cfg.log.has_level )
        {
            cfg.log.level     = parseLogEnv( raw );
            cfg.log.has_level = true;
        }
    }

    // ---- YYMW_HOST_ID ----
    if ( const char* e = getNonEmptyEnv( "YYMW_HOST_ID" ) )
    {
        if ( overrideMode || cfg.discovery.host_id.empty() )
        {
            cfg.discovery.host_id = e;
        }
    }

    // ---- YYMW_REGISTRY_DIR ----
    if ( const char* e = getNonEmptyEnv( "YYMW_REGISTRY_DIR" ) )
    {
        if ( overrideMode || cfg.registry.segment_dir.empty() )
        {
            cfg.registry.segment_dir = e;
        }
    }

    // ---- YYMW_IPC_DIR ----
    if ( const char* e = getNonEmptyEnv( "YYMW_IPC_DIR" ) )
    {
        if ( overrideMode || cfg.net.ipc_dir.empty() )
        {
            cfg.net.ipc_dir = e;
        }
    }

    // ---- YYMW_ENABLE_QNX_TYPED_MEM ----
    if ( const char* e = std::getenv( "YYMW_ENABLE_QNX_TYPED_MEM" ) )
    {
        if ( e[ 0 ] != '\0' )
        {
            const bool enabled = ( e[ 0 ] != '0' );
            if ( overrideMode || ( enabled && !cfg.shm.qnx_typed_memory.enabled ) )
            {
                cfg.shm.qnx_typed_memory.enabled = enabled;
            }
        }
    }

    // ---- YYMW_QNX_TYPED_MEM_PATH ----
    if ( const char* e = getNonEmptyEnv( "YYMW_QNX_TYPED_MEM_PATH" ) )
    {
        if ( overrideMode || cfg.shm.qnx_typed_memory.device_path.empty() )
        {
            cfg.shm.qnx_typed_memory.device_path = e;
        }
    }

    (void)warnings;
    return true;
}

}  // namespace yymw
