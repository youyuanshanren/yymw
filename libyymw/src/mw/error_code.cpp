/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   yymw 实现：error_code.cpp
 * @file    error_code.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "yymw/error_code.h"

#include <string>

#include "yymw/rpc_result.h"
#include "yyshm/fd_channel.h"

namespace yymw {
namespace {

struct Entry
{
    ErrorCode code;
    const char* name;
    const char* message;
};

constexpr Entry kEntries[] = {
    { ErrorCode::Ok,                       "Ok",                    "成功"                        },

    // 通用
    { ErrorCode::InvalidArgument,          "InvalidArgument",       "参数无效"                    },
    { ErrorCode::InvalidState,             "InvalidState",          "对象状态不允许该操作"        },
    { ErrorCode::NotInitialized,           "NotInitialized",        "对象尚未初始化"              },
    { ErrorCode::AlreadyInitialized,
     "AlreadyInitialized",                                          "对象已初始化，重复初始化"    },
    { ErrorCode::NotFound,                 "NotFound",              "未找到目标对象"              },
    { ErrorCode::AlreadyExists,            "AlreadyExists",         "目标对象已存在"              },
    { ErrorCode::PermissionDenied,         "PermissionDenied",      "权限不足"                    },
    { ErrorCode::Timeout,                  "Timeout",               "操作超时"                    },
    { ErrorCode::WouldBlock,               "WouldBlock",            "资源暂不可用"                },
    { ErrorCode::OutOfMemory,              "OutOfMemory",           "内存不足"                    },
    { ErrorCode::BufferTooSmall,           "BufferTooSmall",        "缓冲区容量不足"              },
    { ErrorCode::MessageTooLarge,          "MessageTooLarge",       "消息超过允许的最大长度"      },
    { ErrorCode::OperationCancelled,       "OperationCancelled",    "操作已取消"                  },
    { ErrorCode::Unsupported,              "Unsupported",           "不支持的操作或配置"          },
    { ErrorCode::InternalError,            "InternalError",         "内部错误"                    },

    // 配置
    { ErrorCode::ConfigParseError,         "ConfigParseError",      "配置文件解析失败"            },
    { ErrorCode::ConfigFileNotFound,
     "ConfigFileNotFound",                                          "配置文件不存在或无法打开"    },
    { ErrorCode::ConfigInvalidValue,       "ConfigInvalidValue",    "配置项取值非法"              },
    { ErrorCode::ConfigUnknownField,       "ConfigUnknownField",    "配置项名称未知"              },

    // 传输
    { ErrorCode::TransportError,           "TransportError",        "传输层通用错误"              },
    { ErrorCode::TransportConnectFailed,
     "TransportConnectFailed",                                      "建立连接失败"                },
    { ErrorCode::TransportDisconnected,    "TransportDisconnected", "连接已断开"                  },
    { ErrorCode::TransportSendFailed,      "TransportSendFailed",   "发送数据失败"                },
    { ErrorCode::TransportRecvFailed,      "TransportRecvFailed",   "接收数据失败"                },
    { ErrorCode::TransportAddressInvalid,
     "TransportAddressInvalid",                                     "端点地址格式非法"            },
    { ErrorCode::TransportNoRoute,
     "TransportNoRoute",                                            "无可用路由或网络不可达"      },
    { ErrorCode::TransportFrameInvalid,
     "TransportFrameInvalid",                                       "收到非法帧或帧长度异常"      },
    { ErrorCode::TransportLinkDown,
     "TransportLinkDown",                                           "本机网络链路断开（网线/网卡）" },
    { ErrorCode::TransportHeartbeatTimeout,
     "TransportHeartbeatTimeout",                                   "对端心跳超时，判定掉线"      },

    // 发现
    { ErrorCode::DiscoveryError,           "DiscoveryError",        "发现模块通用错误"            },
    { ErrorCode::DiscoveryPeerNotFound,
     "DiscoveryPeerNotFound",                                       "未发现目标节点"              },
    { ErrorCode::DiscoveryLeaseExpired,
     "DiscoveryLeaseExpired",                                       "对端租约超时，判定掉线"      },
    { ErrorCode::DiscoveryNoMatch,
     "DiscoveryNoMatch",                                            "没有主题或 key 匹配的订阅者" },
    { ErrorCode::RegistryUnavailable,
     "RegistryUnavailable",                                         "本机全局注册表打开失败"      },
    { ErrorCode::RegistryPermissionDenied,
     "RegistryPermissionDenied",                                    "注册表路径权限不足"          },
    { ErrorCode::RegistryNoSpace,
     "RegistryNoSpace",                                             "注册表空间或槽位不足"        },
    { ErrorCode::BootstrapEndpointConflict,
     "BootstrapEndpointConflict",                                   "fallback 引导端点被非本协议进程占用" },

    // 共享内存
    { ErrorCode::ShmError,                 "ShmError",              "共享内存模块通用错误"        },
    { ErrorCode::ShmAllocFailed,           "ShmAllocFailed",        "共享内存分配失败"            },
    { ErrorCode::ShmAttachFailed,          "ShmAttachFailed",       "附加共享内存段失败"          },
    { ErrorCode::ShmMapFailed,             "ShmMapFailed",          "共享内存映射失败"            },
    { ErrorCode::ShmRefcountCorrupt,
     "ShmRefcountCorrupt",                                          "共享内存引用计数异常"        },
    { ErrorCode::ShmSegmentFull,           "ShmSegmentFull",        "共享内存段或池已写满"        },
    { ErrorCode::ShmFdPassDenied,          "ShmFdPassDenied",       "fd 传递被拒绝"               },
    { ErrorCode::ShmFdNotFound,            "ShmFdNotFound",         "请求的共享内存 fd 未注册"    },

    // RPC
    { ErrorCode::RpcError,                 "RpcError",              "RPC 通用错误"                },
    { ErrorCode::RpcTimeout,               "RpcTimeout",            "RPC 调用超时"                },
    { ErrorCode::RpcNoService,             "RpcNoService",          "未找到 RPC 服务"             },
    { ErrorCode::RpcPeerError,             "RpcPeerError",          "对端返回错误"                },
    { ErrorCode::RpcCancelled,             "RpcCancelled",          "RPC 调用已取消"              },

    // ACL
    { ErrorCode::AclError,                 "AclError",              "ACL 模块通用错误"            },
    { ErrorCode::AclDenied,                "AclDenied",             "被访问控制策略拒绝"          },

    // 分块/重组
    { ErrorCode::ChunkError,               "ChunkError",            "分块模块通用错误"            },
    { ErrorCode::ChunkReassembleTimeout,
     "ChunkReassembleTimeout",                                      "大帧重组超时"                },
    { ErrorCode::ChunkInvalidFrame,
     "ChunkInvalidFrame",                                           "分块帧头部或校验非法"        },

    // 中间件
    { ErrorCode::MiddlewareError,          "MiddlewareError",       "中间件通用错误"              },
    { ErrorCode::MiddlewareShutdownFailed,
     "MiddlewareShutdownFailed",                                    "关停时资源未正常释放"        },
    { ErrorCode::TopicNotFound,            "TopicNotFound",         "主题不存在或未注册"          },
};

const Entry* findEntry( ErrorCode code ) noexcept
{
    for ( const Entry& e : kEntries )
    {
        if ( e.code == code )
        {
            return &e;
        }
    }
    return nullptr;
}

}  // namespace

const char* errorName( ErrorCode code ) noexcept
{
    const Entry* e = findEntry( code );
    return e ? e->name : "Unknown";
}

const char* errorMessage( ErrorCode code ) noexcept
{
    const Entry* e = findEntry( code );
    return e ? e->message : "未知错误";
}

bool isKnownError( ErrorCode code ) noexcept
{
    return findEntry( code ) != nullptr;
}

std::string formatError( ErrorCode code, const std::string& detail )
{
    std::string out;
    out.reserve( 64 + detail.size() );
    out += '[';
    out += std::to_string( static_cast<std::uint32_t>( code ) );
    out += ' ';
    out += errorName( code );
    out += "] ";
    out += errorMessage( code );
    if ( !detail.empty() )
    {
        out += ": ";
        out += detail;
    }
    return out;
}

ErrorCode toErrorCode( RpcStatus status ) noexcept
{
    switch ( status )
    {
        case RpcStatus::Ok :
            return ErrorCode::Ok;
        case RpcStatus::Timeout :
            return ErrorCode::RpcTimeout;
        case RpcStatus::NoService :
            return ErrorCode::RpcNoService;
        case RpcStatus::PeerError :
            return ErrorCode::RpcPeerError;
        case RpcStatus::TransportError :
            return ErrorCode::TransportError;
        case RpcStatus::Cancelled :
            return ErrorCode::RpcCancelled;
    }
    return ErrorCode::RpcError;
}

ErrorCode toErrorCode( yyshm::FdStatus status ) noexcept
{
    switch ( status )
    {
        case yyshm::FdStatus::Ok :
            return ErrorCode::Ok;
        case yyshm::FdStatus::NotFound :
            return ErrorCode::ShmFdNotFound;
        case yyshm::FdStatus::Timeout :
            return ErrorCode::Timeout;
        case yyshm::FdStatus::Denied :
            return ErrorCode::ShmFdPassDenied;
        case yyshm::FdStatus::BadRequest :
            return ErrorCode::InvalidArgument;
        case yyshm::FdStatus::IoError :
            return ErrorCode::ShmError;
    }
    return ErrorCode::ShmError;
}

}  // namespace yymw
