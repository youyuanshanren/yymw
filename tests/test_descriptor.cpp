#include <cstdio>
#include <string>

#include "yyshm/envelope.h"

#define CHECK( cond )                                                          \
    do                                                                         \
    {                                                                          \
        if ( !( cond ) )                                                       \
        {                                                                      \
            std::fprintf( stderr,                                              \
                          "CHECK failed: %s:%d: %s\n",                         \
                          __FILE__,                                            \
                          __LINE__,                                            \
                          #cond );                                             \
            return 1;                                                          \
        }                                                                      \
    } while ( 0 )

int main()
{
    yyshm::Descriptor desc;
    desc.finalize();
    desc.protocol   = static_cast<std::uint32_t>( yyshm::Protocol::Posix );
    desc.offset     = 0;
    desc.length     = 128;
    desc.generation = 42;
    desc.set_name( "/yymw_test" );

    const auto bytes = yyshm::encode_descriptor(
        desc, yyshm::MsgType::Descriptor, 7 );
    CHECK( bytes.size() == yyshm::kEnvelopeHeaderSize + yyshm::kDescriptorSize );

    yyshm::Descriptor out;
    std::uint64_t    msg_id = 0;
    std::string      err;
    const bool ok = yyshm::decode_descriptor(
        bytes.data(), bytes.size(), out, msg_id, &err );
    CHECK( ok );
    CHECK( msg_id == 7 );
    CHECK( out.length == 128 );
    CHECK( out.generation == 42 );
    CHECK( out.name_string() == "/yymw_test" );

    // 损坏的 magic 必须被拒绝
    auto broken = bytes;
    broken[yyshm::kEnvelopeHeaderSize] = 0x00;
    CHECK( !yyshm::decode_descriptor( broken.data(),
                                     broken.size(),
                                     out,
                                     msg_id,
                                     &err ) );

    std::printf( "test_descriptor: PASS\n" );
    return 0;
}

#undef CHECK
