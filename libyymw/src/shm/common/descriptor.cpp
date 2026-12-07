/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   目标平台均为小端；跨架构场景需在此处做字节序转换。
 * @file    descriptor.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include <cstring>
#include <vector>

#include "yyshm/envelope.h"

namespace yyshm {
namespace {

// 目标平台均为小端；跨架构场景需在此处做字节序转换。
template <typename T>
void append( std::vector<std::uint8_t>& out, const T& value )
{
    const auto* p = reinterpret_cast<const std::uint8_t*>( &value );
    out.insert( out.end(), p, p + sizeof( T ) );
}

}  // namespace

std::vector<std::uint8_t> encode_descriptor( const Descriptor& desc,
                                             MsgType type,
                                             std::uint64_t msg_id )
{
    Descriptor copy = desc;
    copy.finalize();

    EnvelopeHeader header;
    header.type     = type;
    header.flags    = 0;
    header.msg_id   = msg_id;
    header.body_len = static_cast<std::uint32_t>( kDescriptorSize );

    std::vector<std::uint8_t> out;
    out.reserve( kEnvelopeHeaderSize + kDescriptorSize );
    append( out, header );
    append( out, copy );
    return out;
}

std::vector<std::uint8_t> encode_inline( const void* data,
                                         std::size_t size,
                                         std::uint64_t msg_id )
{
    EnvelopeHeader header;
    header.type     = MsgType::InlineCopy;
    header.flags    = 0;
    header.msg_id   = msg_id;
    header.body_len = static_cast<std::uint32_t>( size );

    std::vector<std::uint8_t> out;
    out.reserve( kEnvelopeHeaderSize + size );
    append( out, header );
    if ( data != nullptr && size > 0 )
    {
        const auto* p = static_cast<const std::uint8_t*>( data );
        out.insert( out.end(), p, p + size );
    }
    return out;
}

bool decode_header( const std::uint8_t* data,
                    std::size_t size,
                    EnvelopeHeader& out_header,
                    std::size_t& out_body_offset )
{
    if ( data == nullptr || size < kEnvelopeHeaderSize )
    {
        return false;
    }

    std::memcpy( &out_header, data, kEnvelopeHeaderSize );
    if ( !out_header.valid() )
    {
        return false;
    }
    if ( out_header.body_len > ( size - kEnvelopeHeaderSize ) )
    {
        return false;
    }

    out_body_offset = kEnvelopeHeaderSize;
    return true;
}

bool decode_descriptor( const std::uint8_t* data,
                        std::size_t size,
                        Descriptor& out_desc,
                        std::uint64_t& out_msg_id,
                        std::string* err )
{
    EnvelopeHeader header;
    std::size_t offset = 0;
    if ( !decode_header( data, size, header, offset ) )
    {
        if ( err )
        {
            *err = "envelope: bad header";
        }
        return false;
    }
    if ( header.type != MsgType::Descriptor && header.type != MsgType::Release )
    {
        if ( err )
        {
            *err = "envelope: not a descriptor message";
        }
        return false;
    }
    if ( header.body_len < kDescriptorSize )
    {
        if ( err )
        {
            *err = "envelope: short descriptor body";
        }
        return false;
    }

    std::memcpy( &out_desc, data + offset, kDescriptorSize );
    if ( !out_desc.validate( err ) )
    {
        return false;
    }

    out_msg_id = header.msg_id;
    return true;
}

}  // namespace yyshm
