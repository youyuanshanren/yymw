// 全局错误码与文字描述单测：数值稳定、描述完整、未知值兜底、局部状态码桥接。
#include <cstdint>
#include <sstream>
#include <string>
#include <unordered_set>

#include "catch.hpp"

#include "yymw/error_code.h"
#include "yymw/rpc_result.h"
#include "yyshm/fd_channel.h"

using yymw::ErrorCode;

TEST_CASE( "error code: success code and stable segment values" )
{
    CHECK( static_cast<std::uint32_t>( ErrorCode::Ok ) == 0 );
    CHECK( std::string( yymw::errorName( ErrorCode::Ok ) ) == "Ok" );
    CHECK( std::string( yymw::errorMessage( ErrorCode::Ok ) ) == "成功" );
    CHECK( yymw::isKnownError( ErrorCode::Ok ) );
    CHECK( yymw::formatError( ErrorCode::Ok ) == "[0 Ok] 成功" );

    // 分段数值固定，避免后续调整破坏日志契约
    CHECK( static_cast<std::uint32_t>( ErrorCode::InvalidArgument ) == 1001 );
    CHECK( static_cast<std::uint32_t>( ErrorCode::ConfigParseError ) == 2001 );
    CHECK( static_cast<std::uint32_t>( ErrorCode::TransportConnectFailed ) == 3002 );
    CHECK( static_cast<std::uint32_t>( ErrorCode::DiscoveryLeaseExpired ) == 4003 );
    CHECK( static_cast<std::uint32_t>( ErrorCode::ShmAttachFailed ) == 5003 );
    CHECK( static_cast<std::uint32_t>( ErrorCode::RpcTimeout ) == 6002 );
    CHECK( static_cast<std::uint32_t>( ErrorCode::AclDenied ) == 7002 );
    CHECK( static_cast<std::uint32_t>( ErrorCode::ChunkReassembleTimeout ) == 8002 );
    CHECK( static_cast<std::uint32_t>( ErrorCode::TopicNotFound ) == 9003 );
    CHECK( static_cast<std::uint32_t>( ErrorCode::Unknown ) == 9999 );
}

TEST_CASE( "error code: every enumerated code has name/desc and unique id" )
{
    constexpr ErrorCode kAll[] = {
        ErrorCode::InvalidArgument,       ErrorCode::InvalidState,
        ErrorCode::NotInitialized,        ErrorCode::AlreadyInitialized,
        ErrorCode::NotFound,              ErrorCode::AlreadyExists,
        ErrorCode::PermissionDenied,      ErrorCode::Timeout,
        ErrorCode::WouldBlock,            ErrorCode::OutOfMemory,
        ErrorCode::BufferTooSmall,        ErrorCode::MessageTooLarge,
        ErrorCode::OperationCancelled,    ErrorCode::Unsupported,
        ErrorCode::InternalError,         ErrorCode::ConfigParseError,
        ErrorCode::ConfigFileNotFound,    ErrorCode::ConfigInvalidValue,
        ErrorCode::ConfigUnknownField,    ErrorCode::TransportError,
        ErrorCode::TransportConnectFailed, ErrorCode::TransportDisconnected,
        ErrorCode::TransportSendFailed,   ErrorCode::TransportRecvFailed,
        ErrorCode::TransportAddressInvalid, ErrorCode::TransportNoRoute,
        ErrorCode::TransportFrameInvalid, ErrorCode::TransportLinkDown,
        ErrorCode::TransportHeartbeatTimeout, ErrorCode::DiscoveryError,
        ErrorCode::DiscoveryPeerNotFound, ErrorCode::DiscoveryLeaseExpired,
        ErrorCode::DiscoveryNoMatch,      ErrorCode::RegistryUnavailable,
        ErrorCode::RegistryPermissionDenied, ErrorCode::RegistryNoSpace,
        ErrorCode::BootstrapEndpointConflict, ErrorCode::ShmError,
        ErrorCode::ShmAllocFailed,        ErrorCode::ShmAttachFailed,
        ErrorCode::ShmMapFailed,          ErrorCode::ShmRefcountCorrupt,
        ErrorCode::ShmSegmentFull,        ErrorCode::ShmFdPassDenied,
        ErrorCode::ShmFdNotFound,         ErrorCode::RpcError,
        ErrorCode::RpcTimeout,            ErrorCode::RpcNoService,
        ErrorCode::RpcPeerError,          ErrorCode::RpcCancelled,
        ErrorCode::AclError,              ErrorCode::AclDenied,
        ErrorCode::ChunkError,            ErrorCode::ChunkReassembleTimeout,
        ErrorCode::ChunkInvalidFrame,     ErrorCode::MiddlewareError,
        ErrorCode::MiddlewareShutdownFailed, ErrorCode::TopicNotFound,
    };
    std::unordered_set<std::uint32_t> ids;
    ids.insert( static_cast<std::uint32_t>( ErrorCode::Ok ) );
    for ( ErrorCode code : kAll )
    {
        CHECK( yymw::isKnownError( code ) );
        CHECK( std::string( yymw::errorName( code ) ) != "Unknown" );
        CHECK( std::string( yymw::errorMessage( code ) ) != "未知错误" );
        CHECK( ids.insert( static_cast<std::uint32_t>( code ) ).second );
    }
}

TEST_CASE( "error code: unknown value fallback and contextual formatting" )
{
    // 未登记数值统一兜底
    const auto bogus = static_cast<ErrorCode>( 12345 );
    CHECK( !yymw::isKnownError( bogus ) );
    CHECK( std::string( yymw::errorName( bogus ) ) == "Unknown" );
    CHECK( std::string( yymw::errorMessage( bogus ) ) == "未知错误" );
    CHECK( yymw::formatError( bogus ) == "[12345 Unknown] 未知错误" );

    // 带上下文的格式化
    CHECK( yymw::formatError( ErrorCode::Timeout, "wait 3s" ) ==
           "[1008 Timeout] 操作超时: wait 3s" );
}

TEST_CASE( "error code: error carrier and status bridging" )
{
    // 错误载体
    yymw::ErrorInfo info;
    CHECK( info.ok() );
    CHECK( info.message() == "[0 Ok] 成功" );
    info.code = ErrorCode::ShmAllocFailed;
    info.detail = "segment=64MiB";
    CHECK( !info.ok() );
    CHECK( info.message() == "[5002 ShmAllocFailed] 共享内存分配失败: segment=64MiB" );

    // RpcStatus / RpcResult 桥接
    CHECK( yymw::toErrorCode( yymw::RpcStatus::Ok ) == ErrorCode::Ok );
    CHECK( yymw::toErrorCode( yymw::RpcStatus::Timeout ) == ErrorCode::RpcTimeout );
    CHECK( yymw::toErrorCode( yymw::RpcStatus::TransportError ) == ErrorCode::TransportError );
    yymw::RpcResult rpc( yymw::RpcStatus::Timeout, "", "deadline exceeded" );
    CHECK( rpc.errorCode() == ErrorCode::RpcTimeout );
    CHECK( rpc.message() == "[6002 RpcTimeout] RPC 调用超时: deadline exceeded" );

    // FdStatus 桥接
    CHECK( yymw::toErrorCode( yyshm::FdStatus::Ok ) == ErrorCode::Ok );
    CHECK( yymw::toErrorCode( yyshm::FdStatus::NotFound ) == ErrorCode::ShmFdNotFound );
    CHECK( yymw::toErrorCode( yyshm::FdStatus::Denied ) == ErrorCode::ShmFdPassDenied );
    CHECK( yymw::toErrorCode( yyshm::FdStatus::BadRequest ) == ErrorCode::InvalidArgument );

    // 日志流直接打印
    std::ostringstream os;
    os << ErrorCode::Timeout;
    CHECK( os.str() == "[1008 Timeout] 操作超时" );
}
