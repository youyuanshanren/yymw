// 全局注册表损坏自愈回归（fix_plan C1~C9）：
//   1) 预损坏文件（全零标准尺寸 / 超大尺寸 / 截断 / 0 字节 / 坏 magic/version/
//      slot_count/slot_size）→ open 必须原地修复成功，且 inode 不变（不 unlink
//      换段，杜绝注册表分裂）；
//   2) 运行期仅清零头部 32B → 心跳线程原地重写头部、保留槽位，新节点可挂接并
//      看到原节点主题；
//   3) 运行期整体清零 → 自身槽位丢失，tick 重新认领并触发主题重放回调，重放后
//      新节点重新可见；
//   4) 多线程并发冷启动同一段 → flock 串行化，全部成功且互相可见；
//   5) Android 上 Options.segment_dir 显式目录生效（API 路径配置）。
//
// 仅 POSIX（Linux/Android）：Windows 命名映射无持久文件损坏语义，已在 CMake
// 从 WIN32 列表移除。
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include <fcntl.h>

#include "catch.hpp"

#include "frame_codec.h"
#include "shm_global_registry.h"

using namespace yymw::core;

namespace {

constexpr std::uint32_t kNodes = 8;

std::string uniqueSeg()
{
    static std::atomic<int> seq { 0 };
    return "yymw_corrupt_"
           + std::to_string( static_cast<long>( ::getpid() ) ) + "_"
           + std::to_string( seq.fetch_add( 1 ) );
}

// 测试段的后备文件路径：Android 为普通文件 /data/local/tmp/<seg>（或
// YYMW_REGISTRY_DIR）；Linux 经 shm_open 映射为 /dev/shm/<seg>。
std::string backingPath( const std::string& seg )
{
#if defined( __ANDROID__ )
    const char* env = std::getenv( "YYMW_REGISTRY_DIR" );
    std::string base =
        ( env != nullptr && env[ 0 ] != '\0' ) ? env : "/data/local/tmp";
    while ( base.size() > 1 && base.back() == '/' )
    {
        base.pop_back();
    }
    return base + "/" + seg;
#else
    return "/dev/shm/" + seg;
#endif
}

void removeBacking( const std::string& path )
{
    ::unlink( path.c_str() );
}

std::uint64_t inodeOf( const std::string& path )
{
    struct stat st {};
    if ( ::stat( path.c_str(), &st ) != 0 )
    {
        return 0;
    }
    return static_cast<std::uint64_t>( st.st_ino );
}

std::uint64_t fileSize( const std::string& path )
{
    struct stat st {};
    if ( ::stat( path.c_str(), &st ) != 0 )
    {
        return 0;
    }
    return static_cast<std::uint64_t>( st.st_size );
}

void writeBytes( const std::string& path,
                 const std::vector<unsigned char>& buf,
                 bool trunc = true )
{
    const int flags = O_CREAT | O_WRONLY | ( trunc ? O_TRUNC : 0 );
    int fd = ::open( path.c_str(), flags, 0666 );
    REQUIRE( fd >= 0 );
    std::size_t off = 0;
    while ( off < buf.size() )
    {
        const ssize_t w =
            ::write( fd, buf.data() + off, buf.size() - off );
        REQUIRE( w > 0 );
        off += static_cast<std::size_t>( w );
    }
    ::fchmod( fd, 0666 );
    ::close( fd );
}

void writeZeros( const std::string& path, std::size_t n )
{
    writeBytes( path, std::vector<unsigned char>( n, 0 ) );
}

// 运行期破坏：在已被后台 tick 线程 mmap 的文件上原地写零。禁止 O_TRUNC——
// 缩容会让其他线程访问 EOF 之外的 MAP_SHARED 页触发 SIGBUS。
void zeroRange( const std::string& path, off_t off, std::size_t n )
{
    int fd = ::open( path.c_str(), O_WRONLY );
    REQUIRE( fd >= 0 );
    std::vector<unsigned char> zeros( n, 0 );
    std::size_t done = 0;
    while ( done < n )
    {
        const ssize_t w = ::pwrite(
            fd, zeros.data() + done, n - done, off + static_cast<off_t>( done ) );
        REQUIRE( w > 0 );
        done += static_cast<std::size_t>( w );
    }
    ::close( fd );
}

// 按小端主机序向文件指定偏移写一个 uint32（测试仅在 little-endian 的
// x86_64/arm64 平台运行）。
void patchU32( const std::string& path, off_t off, std::uint32_t v )
{
    int fd = ::open( path.c_str(), O_WRONLY );
    REQUIRE( fd >= 0 );
    REQUIRE( ::pwrite( fd, &v, sizeof( v ), off )
             == static_cast<ssize_t>( sizeof( v ) ) );
    ::close( fd );
}

LocalNodeReg makeSelf( const std::string& id,
                       const std::string& name,
                       std::uint16_t port )
{
    LocalNodeReg self;
    self.node_id   = id;
    self.name      = name;
    self.host_id   = "host-corrupt";
    self.caps      = kCapShm;
    self.ctrl_port = port;
    return self;
}

ShmGlobalRegistry::Options makeOpt( const std::string& seg )
{
    ShmGlobalRegistry::Options opt;
    opt.segment_name   = seg;
    opt.max_nodes      = kNodes;
    opt.heartbeat_ms   = 100;
    opt.dead_ms        = 300;
    return opt;
}

bool waitUntil( int tries, int sleep_ms, const std::function<bool()>& fn )
{
    for ( int i = 0; i < tries; ++i )
    {
        if ( fn() )
        {
            return true;
        }
        std::this_thread::sleep_for(
            std::chrono::milliseconds( sleep_ms ) );
    }
    return fn();
}

}  // namespace

TEST_CASE( "registry corruption: all-zero standard segment repaired in place" )
{
    const std::string seg  = uniqueSeg();
    const std::string path = backingPath( seg );
    removeBacking( path );

    const std::size_t want = ShmGlobalRegistry::segmentBytesFor( kNodes );
    writeZeros( path, want );
    const std::uint64_t ino_before = inodeOf( path );
    REQUIRE( ino_before != 0 );

    ShmGlobalRegistry reg;
    CHECK( reg.open( makeOpt( seg ), makeSelf( "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
                                               "A", 7101 ) ) );
    CHECK( reg.active() );
    CHECK( reg.repairCount() >= 1 );
    CHECK( reg.slotCount() == kNodes );
    CHECK( inodeOf( path ) == ino_before );  // 未 unlink/换 inode
    CHECK( fileSize( path ) >= want );

    reg.close();
    CHECK( inodeOf( path ) == ino_before );  // close 也不删除段
    removeBacking( path );
}

TEST_CASE( "registry corruption: oversized zero segment is never shrunk" )
{
    const std::string seg  = uniqueSeg();
    const std::string path = backingPath( seg );
    removeBacking( path );

    const std::size_t want = ShmGlobalRegistry::segmentBytesFor( kNodes );
    const std::size_t big  = want + 4096;  // 模拟现场 1130496 > 1103904
    writeZeros( path, big );
    const std::uint64_t ino_before = inodeOf( path );

    ShmGlobalRegistry reg;
    CHECK( reg.open( makeOpt( seg ), makeSelf( "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
                                               "B", 7102 ) ) );
    CHECK( reg.active() );
    CHECK( reg.repairCount() >= 1 );
    CHECK( reg.mappedSize() == want );       // 按校验后的 need 映射
    CHECK( fileSize( path ) == big );       // 只增不缩，文件保持原大小
    CHECK( inodeOf( path ) == ino_before );

    reg.close();
    removeBacking( path );
}

TEST_CASE( "registry corruption: truncated and zero-byte files recover" )
{
    const std::string seg  = uniqueSeg();
    const std::string path = backingPath( seg );
    removeBacking( path );

    SECTION( "truncated to 100 bytes" )
    {
        writeZeros( path, 100 );
        const std::uint64_t ino_before = inodeOf( path );

        ShmGlobalRegistry reg;
        CHECK( reg.open( makeOpt( seg ),
                         makeSelf( "cccccccccccccccccccccccccccccccc",
                                   "C", 7103 ) ) );
        CHECK( reg.active() );
        CHECK( reg.repairCount() >= 1 );
        CHECK( inodeOf( path ) == ino_before );
        CHECK( fileSize( path )
               >= ShmGlobalRegistry::segmentBytesFor( kNodes ) );
        reg.close();
    }

    SECTION( "zero-byte file" )
    {
        writeZeros( path, 0 );
        const std::uint64_t ino_before = inodeOf( path );

        ShmGlobalRegistry reg;
        CHECK( reg.open( makeOpt( seg ),
                         makeSelf( "dddddddddddddddddddddddddddddddd",
                                   "D", 7104 ) ) );
        CHECK( reg.active() );
        CHECK( reg.repairCount() >= 1 );
        CHECK( inodeOf( path ) == ino_before );
        CHECK( fileSize( path )
               >= ShmGlobalRegistry::segmentBytesFor( kNodes ) );
        reg.close();
    }

    removeBacking( path );
}

TEST_CASE( "registry corruption: bad header fields trigger repair" )
{
    const std::string seg  = uniqueSeg();
    const std::string path = backingPath( seg );
    removeBacking( path );

    // 先用合法实例创建标准段，再逐字段破坏（偏移对应 SegHeader 布局：
    // magic@0 u32, version@4 u32, slot_count@8 u32, slot_size@12 u32）。
    {
        ShmGlobalRegistry base;
        REQUIRE( base.open( makeOpt( seg ),
                            makeSelf( "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee",
                                      "E", 7105 ) ) );
        base.close();
    }
    const std::uint64_t ino_before = inodeOf( path );

    SECTION( "bad magic" )
    {
        patchU32( path, 0, 0x12345678u );
        ShmGlobalRegistry reg;
        CHECK( reg.open( makeOpt( seg ),
                         makeSelf( "11111111111111111111111111111111",
                                   "E2", 7106 ) ) );
        CHECK( reg.active() );
        CHECK( reg.repairCount() >= 1 );
        CHECK( reg.slotCount() == kNodes );
        reg.close();
    }

    SECTION( "unsupported version" )
    {
        patchU32( path, 4, 999u );
        ShmGlobalRegistry reg;
        CHECK( reg.open( makeOpt( seg ),
                         makeSelf( "22222222222222222222222222222222",
                                   "E3", 7107 ) ) );
        CHECK( reg.active() );
        CHECK( reg.repairCount() >= 1 );
        reg.close();
    }

    SECTION( "slot_count out of range" )
    {
        patchU32( path, 8, 65535u );
        ShmGlobalRegistry reg;
        CHECK( reg.open( makeOpt( seg ),
                         makeSelf( "33333333333333333333333333333333",
                                   "E4", 7108 ) ) );
        CHECK( reg.active() );
        CHECK( reg.repairCount() >= 1 );
        CHECK( reg.slotCount() == kNodes );
        reg.close();
    }

    SECTION( "slot_size mismatch" )
    {
        patchU32( path, 12, 1u );
        ShmGlobalRegistry reg;
        CHECK( reg.open( makeOpt( seg ),
                         makeSelf( "44444444444444444444444444444444",
                                   "E5", 7109 ) ) );
        CHECK( reg.active() );
        CHECK( reg.repairCount() >= 1 );
        reg.close();
    }

    CHECK( inodeOf( path ) == ino_before );
    removeBacking( path );
}

TEST_CASE( "registry corruption: runtime header zero preserves slots" )
{
    const std::string seg  = uniqueSeg();
    const std::string path = backingPath( seg );
    removeBacking( path );

    ShmGlobalRegistry regA;
    REQUIRE( regA.open( makeOpt( seg ),
                        makeSelf( "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
                                  "RT-A", 7110 ) ) );
    regA.updateTopics( { "rt/header/pub" }, { "rt/header/sub" } );

    // 仅清零头部 32B（不触碰槽位区），模拟外部工具破坏 magic。
    zeroRange( path, 0, 32 );

    // 心跳线程（100ms）应在数轮内原地重写头部。
    REQUIRE( waitUntil( 50, 100, [ & ] {
        return regA.repairCount() >= 1;
    } ) );

    // 新节点此时必须能打开同一段，并看到 A 保留完好的槽位与主题。
    ShmGlobalRegistry regB;
    REQUIRE( regB.open( makeOpt( seg ),
                        makeSelf( "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
                                  "RT-B", 7111 ) ) );
    bool see_a = waitUntil( 50, 100, [ & ] {
        for ( const auto& n : regB.listAlive() )
        {
            if ( n.name == "RT-A" )
            {
                for ( const auto& t : n.publish_topics )
                {
                    if ( t == "rt/header/pub" )
                    {
                        return true;
                    }
                }
            }
        }
        return false;
    } );
    CHECK( see_a );

    regB.close();
    regA.close();
    removeBacking( path );
}

TEST_CASE( "registry corruption: runtime full wipe triggers reclaim+replay" )
{
    const std::string seg  = uniqueSeg();
    const std::string path = backingPath( seg );
    removeBacking( path );

    ShmGlobalRegistry regA;
    REQUIRE( regA.open( makeOpt( seg ),
                        makeSelf( "cccccccccccccccccccccccccccccccc",
                                  "RT-WIPE-A", 7112 ) ) );
    regA.updateTopics( { "rt/wipe/before" }, {} );

    std::atomic<bool> retopics { false };
    regA.setRetopicsCallback( [ & ] { retopics.store( true ); } );

    // 整体原地清零（pwrite，同 inode、不缩容），模拟运行期外部清零。
    const std::size_t total =
        static_cast<std::size_t>( fileSize( path ) );
    REQUIRE( total > 32 );
    zeroRange( path, 0, total );

    // tick 自检发现自身槽位丢失 → 重新认领 + 主题重放回调。
    REQUIRE( waitUntil( 50, 100, [ & ] {
        return regA.reclaimCount() >= 1 && retopics.load();
    } ) );
    // 等待后台 tick 在稳定的全零文件上完成最终认领，并同步再跑一轮收敛，
    // 避免"清零写入途中认领 → 新槽又被后续零覆盖"的竞态。
    std::this_thread::sleep_for( std::chrono::milliseconds( 300 ) );
    regA.tick();

    // 模拟 CoreBackend::syncRegistryTopics 在回调后重放全部主题。
    regA.updateTopics( { "rt/wipe/replayed" }, { "rt/wipe/sub" } );

    ShmGlobalRegistry regB;
    REQUIRE( regB.open( makeOpt( seg ),
                        makeSelf( "dddddddddddddddddddddddddddddddd",
                                  "RT-WIPE-B", 7113 ) ) );
    bool see_replayed = waitUntil( 50, 100, [ & ] {
        for ( const auto& n : regB.listAlive() )
        {
            if ( n.name == "RT-WIPE-A" )
            {
                for ( const auto& t : n.publish_topics )
                {
                    if ( t == "rt/wipe/replayed" )
                    {
                        return true;
                    }
                }
            }
        }
        return false;
    } );
    CHECK( see_replayed );

    regB.close();
    regA.close();
    removeBacking( path );
}

TEST_CASE( "registry corruption: concurrent cold starts stay one segment" )
{
    const std::string seg  = uniqueSeg();
    const std::string path = backingPath( seg );
    removeBacking( path );

    constexpr int kThreads = 8;
    std::vector<std::shared_ptr<ShmGlobalRegistry>> regs;
    std::mutex regs_m;
    std::atomic<int> opened { 0 };
    std::atomic<bool> gate { false };

    std::vector<std::thread> pool;
    for ( int i = 0; i < kThreads; ++i )
    {
        pool.emplace_back( [ &, i ] {
            auto reg = std::make_shared<ShmGlobalRegistry>();
            const std::string id =
                "a00000000000000000000000000000" + std::to_string( i );
            if ( !reg->open( makeOpt( seg ),
                             makeSelf( id,
                                       "COLD-" + std::to_string( i ),
                                       static_cast<std::uint16_t>( 7200 + i ) ) ) )
            {
                return;
            }
            opened.fetch_add( 1 );
            {
                std::lock_guard<std::mutex> lk( regs_m );
                regs.push_back( reg );
            }
            // 等主线程确认互相可见后再统一退出，避免提前 close 干扰计数。
            while ( !gate.load() )
            {
                std::this_thread::sleep_for(
                    std::chrono::milliseconds( 10 ) );
            }
            reg->close();
        } );
    }

    // 8 个节点全部打开（flock 串行化创建/修复，不应有失败）。
    REQUIRE( waitUntil( 100, 50, [ & ] { return opened.load() == kThreads; } ) );

    // 任一存活实例应能看到其余 7 个节点（同一段、无分裂）。
    bool all_visible = waitUntil( 100, 50, [ & ] {
        std::shared_ptr<ShmGlobalRegistry> observer;
        {
            std::lock_guard<std::mutex> lk( regs_m );
            if ( regs.empty() )
            {
                return false;
            }
            observer = regs.front();
        }
        const auto alive = observer->listAlive();
        return alive.size() >= static_cast<std::size_t>( kThreads - 1 );
    } );
    CHECK( all_visible );

    gate.store( true );
    for ( auto& t : pool )
    {
        t.join();
    }
    removeBacking( path );
}

#if defined( __ANDROID__ )
TEST_CASE( "registry corruption: Options.segment_dir is honored on Android" )
{
    const std::string dir =
        "/data/local/tmp/yymw_corrupt_dir_"
        + std::to_string( static_cast<long>( ::getpid() ) );
    ::mkdir( dir.c_str(), 0777 );

    const std::string seg = "seg_api";
    const std::string full = dir + "/" + seg;
    ::unlink( full.c_str() );

    ShmGlobalRegistry::Options opt = makeOpt( seg );
    opt.segment_dir                = dir;
    ShmGlobalRegistry reg;
    REQUIRE( reg.open( opt,
                       makeSelf( "ffffffffffffffffffffffffffffffff",
                                 "DIR-A", 7114 ) ) );
    CHECK( reg.path() == full );
    struct stat st {};
    CHECK( ::stat( full.c_str(), &st ) == 0 );

    reg.close();
    ::unlink( full.c_str() );
    ::rmdir( dir.c_str() );
}
#endif
