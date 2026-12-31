/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   POSIX shm_open 全局注册表在 Linux/QNX 可用；Android（bionic 无
 *           shm_open/
 * @file    shm_global_registry.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "shm_global_registry.h"

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "common.h"
#include "frame_codec.h"  // kCapShm

#include "../../pal/pal_time.h"

#if !defined( _WIN32 )
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
// flock 串行化创建/修复：Linux(glibc)/Android(bionic) 提供；QNX 7.1 的
// sys/file.h 无 flock/LOCK_EX（其锁语义走 fcntl 记录锁），故 QNX 编译期
// 退化为无锁模式（仍有完整五重校验 + 同 inode 原地修复兜底）。
#if defined( __linux__ ) || defined( __ANDROID__ )
#include <sys/file.h>
#define YYMW_REG_HAVE_FLOCK 1
#else
#define YYMW_REG_HAVE_FLOCK 0
#endif
#else
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

// POSIX shm_open 全局注册表在 Linux/QNX 可用；Android（bionic 无 shm_open/
// shm_unlink）用普通文件 + mmap 等价实现（DESIGN §7.5 / 旧 yymw 安卓实践）；
// Windows 用 CreateFileMappingA / OpenFileMappingA + MapViewOfFile 等价实现。
#define YYMW_POSIX_REG 1
#if defined( _WIN32 )
#define YYMW_WIN32_REG 1
#endif

namespace yymw {
namespace core {
namespace {

std::string describeErr( const char* what,
                         int err,
                         const std::string& path )
{
    std::string s = what;
    if ( !path.empty() )
    {
        s += " path=";
        s += path;
    }
    if ( err != 0 )
    {
        s += " errno=";
        s += std::to_string( err );
        s += "(";
        s += std::strerror( err );
        s += ")";
    }
    return s;
}

// 释放创建/修复临界区的跨进程排他锁（QNX 等无 flock 平台为空操作）。
void regUnlockFd( int fd )
{
#if YYMW_REG_HAVE_FLOCK
    if ( fd >= 0 )
    {
        ::flock( fd, LOCK_UN );
    }
#else
    (void)fd;
#endif
}

// 段路径/名字解析（三级优先级）：
//   1) segment_name 为绝对路径（'/' 开头）→ 直接使用（Android 历史兼容）；
//   2) Android：Options.segment_dir > YYMW_REGISTRY_DIR > /data/local/tmp，
//      拼接 <dir>/<name>；
//   3) 非 Android POSIX：走 shm_open 名字（'/name'），目录参数不适用。
std::string resolveSegmentName( const std::string& name,
                                const std::string& explicit_dir )
{
    if ( !name.empty() && name[ 0 ] == '/' )
    {
        return name;
    }
    const std::string leaf = name.empty() ? std::string( "yymw_registry" )
                                          : name;
#if defined( __ANDROID__ )
    std::string base;
    if ( !explicit_dir.empty() )
    {
        base = explicit_dir;
    }
    else if ( const char* env = ::getenv( "YYMW_REGISTRY_DIR" );
              env != nullptr && env[ 0 ] != '\0' )
    {
        base = env;
    }
    else
    {
        base = "/data/local/tmp";
    }
    while ( base.size() > 1 && base.back() == '/' )
    {
        base.pop_back();
    }
    return base + "/" + leaf;
#else
    (void)explicit_dir;
    return "/" + leaf;
#endif
}

#if YYMW_POSIX_REG

constexpr std::uint32_t kRegMagic =
    0x594D5247;  // "YMRG"（yymw registry，非 "yyn"）
// v2：槽内新增 pub/sub 主题 blob（零配置同机 topic 自动建连，DESIGN_OPT
// §3.0）。 版本不符 →
// 拆除旧段重建（旧进程持旧映射继续运行并退化到网络发现，不混读）。
constexpr std::uint32_t kRegVersion = 2;

// 每槽主题 blob 容量：'\0' 分隔字符串序列（具体 topic / 订阅
// pattern）。超容截断。
constexpr std::size_t kTopicBlobBytes = 2048;

// 头部 slot_count 硬上界：防御脏头部给出超大值导致循环/映射越界。
constexpr std::uint32_t kRegMaxSlots = 4096;
// magic==0（创建中或全零损坏）时等待创建者写头的最长时间与轮询间隔。
constexpr std::uint32_t kRegOpenWaitMs = 500;
constexpr std::uint32_t kRegPollMs     = 20;

enum SlotState : std::uint32_t
{
    kFree    = 0,
    kInit    = 1,
    kAlive   = 2,
    kLeaving = 3,
};

// 段头部：固定布局，创建者初始化后除计数外不再变更。
struct SegHeader
{
    std::uint32_t magic       = 0;
    std::uint32_t version     = 0;
    std::uint32_t slot_count  = 0;
    std::uint32_t slot_size   = 0;
    std::uint64_t generation  = 0;
    std::uint64_t creator_pid = 0;
};

// 定长节点槽。state/last_heartbeat 用无锁原子（x86-64 lock-free），其余字段在
// state 置 Alive（release）前写入，读者仅在 state==Alive（acquire）时读取。
// 主题 blob 更新采用 Alive→Init→写→Alive 的状态瞬断协议，保证读者无撕裂读。
struct alignas( 8 ) RegSlot
{
    std::atomic<std::uint32_t> state;
    std::uint32_t pad0;
    std::atomic<std::uint64_t> last_heartbeat;
    std::atomic<std::uint32_t> topics_version;  // 主题集合版本（每次更新 +1）
    std::uint32_t pad1;
    std::uint64_t pid;
    std::uint64_t start_time;  // /proc/<pid>/stat starttime（防 pid 复用）
    std::uint32_t caps;
    std::uint16_t ctrl_port;
    std::uint16_t udp_port;
    std::uint16_t pub_count;  // pub_blob 内条目数
    std::uint16_t sub_count;  // sub_blob 内条目数
    char node_id[ 33 ];       // 32 hex + null
    char host_id[ 64 ];
    char name[ 64 ];
    char pub_blob[ kTopicBlobBytes ];  // 具体发布 topic，'\0' 分隔
    char sub_blob[ kTopicBlobBytes ];  // 订阅 pattern，'\0' 分隔
};

static_assert( std::atomic<std::uint32_t>::is_always_lock_free,
               "registry needs lock-free atomics" );
static_assert( std::atomic<std::uint64_t>::is_always_lock_free,
               "registry needs lock-free atomics" );

std::size_t alignUp( std::size_t v, std::size_t a )
{
    return ( v + a - 1 ) / a * a;
}

std::size_t headerArea()
{
    return alignUp( sizeof( SegHeader ), 8 );
}

char* slotArea( void* base )
{
    return static_cast<char*>( base ) + headerArea();
}

RegSlot* slotAt( void* base, std::uint32_t i )
{
    return reinterpret_cast<RegSlot*>( slotArea( base ) ) + i;
}

// 指定槽数下段的标准字节数。
std::size_t segmentBytesForSlots( std::uint32_t n )
{
    return headerArea() + static_cast<std::size_t>( n ) * sizeof( RegSlot );
}

// 运行期循环上界钳制：slot_count_ 为打开时校验快照；再按实际映射容量兜底，
// 防止运行期头部被改写后按脏 slot_count 越界寻址。
std::uint32_t boundedSlotCount( std::uint32_t cached, std::size_t map_size )
{
    const std::size_t cap =
        map_size > headerArea()
            ? ( map_size - headerArea() ) / sizeof( RegSlot )
            : 0;
    return cached < cap ? cached : static_cast<std::uint32_t>( cap );
}

// 段探测结论。
enum class SegProbeState
{
    kOk,         ///< 头部合法、布局自洽、文件长度足够
    kCreating,   ///< magic==0：创建者尚未写头或段被全零清零，需等待/串行
    kOldVersion, ///< magic 合法但 version 不符（布局版本遗留）
    kCorrupt,    ///< 结构性损坏（magic/slot_size/slot_count/长度任一不符）
};

struct SegProbe
{
    SegProbeState state       = SegProbeState::kCorrupt;
    std::uint32_t slot_count  = 0;
    std::size_t   need_bytes  = 0;
    std::string   detail;
};

// 五重校验：magic / version / slot_size / slot_count 范围 / 文件长度。
// 头部先 memcpy 到本地副本再判字段，避免共享内存被并发改写时多次读不一致；
// magic 用 acquire 读，与写者的 release 发布配对：见到合法 magic 即保证
// version/slot_count/slot_size 等字段已可见。
SegProbe probeHeader( const void* base, std::size_t file_size )
{
    SegProbe p;
    if ( base == nullptr || file_size < headerArea() )
    {
        p.detail = "segment smaller than headerArea size="
                   + std::to_string( file_size );
        return p;
    }
    const auto* sh = static_cast<const SegHeader*>( base );
    const std::uint32_t magic =
        __atomic_load_n( &sh->magic, __ATOMIC_ACQUIRE );
    if ( magic == 0 )
    {
        p.state  = SegProbeState::kCreating;
        p.detail = "magic=0（创建中或全零损坏）";
        return p;
    }
    SegHeader h;
    std::memcpy( &h, base, sizeof( h ) );
    if ( magic != kRegMagic )
    {
        p.detail = "magic mismatch magic=0x" + [ & ]
        {
            char buf[ 16 ];
            std::snprintf( buf, sizeof( buf ), "%08x", magic );
            return std::string( buf );
        }();
        return p;
    }
    if ( h.version != kRegVersion )
    {
        p.state      = SegProbeState::kOldVersion;
        p.slot_count = h.slot_count;
        p.detail     = "version mismatch version="
                       + std::to_string( h.version )
                       + " expect=" + std::to_string( kRegVersion );
        return p;
    }
    if ( h.slot_size != sizeof( RegSlot ) )
    {
        p.detail = "slot_size mismatch slot_size="
                   + std::to_string( h.slot_size )
                   + " expect=" + std::to_string( sizeof( RegSlot ) );
        return p;
    }
    if ( h.slot_count == 0 || h.slot_count > kRegMaxSlots )
    {
        p.detail = "slot_count out of range slot_count="
                   + std::to_string( h.slot_count );
        return p;
    }
    p.slot_count = h.slot_count;
    p.need_bytes = segmentBytesForSlots( h.slot_count );
    if ( file_size < p.need_bytes )
    {
        p.detail = "segment truncated file_size="
                   + std::to_string( file_size )
                   + " need=" + std::to_string( p.need_bytes );
        return p;
    }
    p.state = SegProbeState::kOk;
    return p;
}

// 初始化/原地重建头部：调用方须已 memset 整个映射区为 0。布局字段先写，
// magic 最后以 release 发布，保证读者要么看到 magic=0（等待），要么看到
// 完整自洽的头。
void publishHeader( void* base,
                    std::uint32_t slot_count,
                    std::uint64_t generation,
                    std::uint64_t creator_pid )
{
    auto* h        = static_cast<SegHeader*>( base );
    h->version     = kRegVersion;
    h->slot_count  = slot_count;
    h->slot_size   = static_cast<std::uint32_t>( sizeof( RegSlot ) );
    h->generation  = generation;
    h->creator_pid = creator_pid;
    std::atomic_thread_fence( std::memory_order_release );
    __atomic_store_n( &h->magic, kRegMagic, __ATOMIC_RELEASE );
}

void copyStr( char* dst, std::size_t cap, const std::string& src )
{
    std::size_t n = src.size() < cap - 1 ? src.size() : cap - 1;
    std::memcpy( dst, src.data(), n );
    dst[ n ] = '\0';
}

void resetSlot( RegSlot& s )
{
    s.last_heartbeat.store( 0, std::memory_order_relaxed );
    s.topics_version.store( 0, std::memory_order_relaxed );
    s.pid           = 0;
    s.start_time    = 0;
    s.caps          = 0;
    s.ctrl_port     = 0;
    s.udp_port      = 0;
    s.pub_count     = 0;
    s.sub_count     = 0;
    s.node_id[ 0 ]  = '\0';
    s.host_id[ 0 ]  = '\0';
    s.name[ 0 ]     = '\0';
    s.pub_blob[ 0 ] = '\0';
    s.sub_blob[ 0 ] = '\0';
}

// '\0' 分隔字符串序列 → vector（最多 count 条，防御脏数据）。
// cap 为 blob 定长容量：每条都在 [p, blob+cap) 内用 memchr 找终结符，
// 找不到 NUL / 越过容量立即停止，杜绝损坏 blob 导致的越界读。
void parseBlob( const char* blob,
                 std::size_t cap,
                 std::uint16_t count,
                 std::vector<std::string>& out )
{
    out.clear();
    if ( blob == nullptr || cap == 0 || count == 0 )
    {
        return;
    }
    const char* end = blob + cap;
    const char* p   = blob;
    for ( std::uint16_t i = 0; i < count; ++i )
    {
        if ( p >= end )
        {
            break;
        }
        const void* nul =
            std::memchr( p, '\0', static_cast<std::size_t>( end - p ) );
        if ( nul == nullptr )
        {
            break;  // 无终结符的损坏 blob，停止解析
        }
        const auto* q = static_cast<const char*>( nul );
        out.emplace_back( p, static_cast<std::size_t>( q - p ) );
        p = q + 1;
    }
}

// 定长 char 数组 → 字符串（带上限，杜绝裸指针构造越界读）。
std::string readFixedStr( const char* p, std::size_t cap )
{
    if ( p == nullptr || cap == 0 )
    {
        return {};
    }
    return std::string( p, ::strnlen( p, cap ) );
}

// vector → '\0' 分隔 blob（容量截断，条目超长/超容丢弃）。返回实际条目数。
std::uint16_t buildBlob( const std::vector<std::string>& items,
                          char* blob,
                          std::size_t cap )
{
    std::size_t off = 0;
    std::uint16_t n = 0;
    for ( auto& s : items )
    {
        if ( s.empty() || off + s.size() + 1 > cap )
        {
            break;  // 剩余条目放不下（含 '\0'）→ 截断
        }
        std::memcpy( blob + off, s.data(), s.size() );
        off += s.size();
        blob[ off++ ] = '\0';
        ++n;
    }
    if ( off < cap )
    {
        blob[ off ] = '\0';  // 终结符（防御性，解析按 count 走）
    }
    return n;
}

// 读取 /proc/<pid>/stat 的 starttime（第 22 字段，')' 后 token 索引 19）。
bool readStarttime( std::uint64_t pid, std::uint64_t& out )
{
#if defined( _WIN32 )
    // Windows：无 /proc，返回 0（start_time=0 的进程在 processAlive 内
    // 靠 OpenProcess 单独判定存活；跨会话 pid 复用概率远低于 Linux 容器，
    // 实际风险可忽略）
    (void)pid;
    out = 0;
    return true;
#else
    char path[ 64 ];
    std::snprintf( path,
                   sizeof( path ),
                   "/proc/%llu/stat",
                   static_cast<unsigned long long>( pid ) );
    FILE* f = std::fopen( path, "rb" );
    if ( !f )
    {
        return false;
    }
    char buf[ 4096 ];
    std::size_t n = std::fread( buf, 1, sizeof( buf ) - 1, f );
    std::fclose( f );
    if ( n == 0 )
    {
        return false;
    }
    buf[ n ] = '\0';
    char* p  = std::strrchr( buf, ')' );
    if ( !p )
    {
        return false;
    }
    ++p;  // 指向 state 字段
    // token 0 = state(field3)；starttime = field22 → token 19
    std::uint32_t idx = 0;
    while ( *p == ' ' )
    {
        ++p;
    }
    while ( *p )
    {
        if ( idx == 19 )
        {
            out = std::strtoull( p, nullptr, 10 );
            return true;
        }
        while ( *p && *p != ' ' )
        {
            ++p;
        }
        while ( *p == ' ' )
        {
            ++p;
        }
        ++idx;
    }
    return false;
#endif
}

// 进程存活判定：pid 存在且 starttime 与登记值一致（防 pid 复用）。
bool processAlive( std::uint64_t pid, std::uint64_t expected_start )
{
    if ( pid == 0 )
    {
        return false;
    }
#if defined( _WIN32 )
    HANDLE h = ::OpenProcess( PROCESS_QUERY_LIMITED_INFORMATION,
                               FALSE,
                               static_cast<DWORD>( pid ) );
    if ( !h )
    {
        return false;  // 进程不存在
    }
    DWORD ec = 0;
    ::GetExitCodeProcess( h, &ec );
    ::CloseHandle( h );
    if ( ec != STILL_ACTIVE )
    {
        return false;  // 已退出
    }
    (void)expected_start;  // Windows 上 start_time 始终为 0，跳过校验
    return true;
#else
    int r = ::kill( static_cast<pid_t>( pid ), 0 );
    if ( r != 0 && errno == ESRCH )
    {
        return false;  // 进程不存在
    }
    // r==0 或 EPERM（存在但非本用户）→ 进一步校验 starttime
    std::uint64_t st = 0;
    if ( !readStarttime( pid, st ) )
    {
        return false;  // /proc 读不到 → 视为已消失
    }
    return st == expected_start;
#endif
}

std::uint64_t selfStarttime()
{
    std::uint64_t st = 0;
#if defined( _WIN32 )
    (void)st;  // Windows 上始终为 0
#else
    readStarttime( static_cast<std::uint64_t>( ::getpid() ), st );
#endif
    return st;
}

// 获取 Windows 进程 ID
std::uint64_t getSelfPid()
{
#if defined( _WIN32 )
    return static_cast<std::uint64_t>( ::GetCurrentProcessId() );
#else
    return static_cast<std::uint64_t>( ::getpid() );
#endif
}

// 占用一个 Free 槽：CAS Free→Init → 填信息 → Alive。返回槽索引，满则 -1。
int claimSlot( void* base,
                std::uint32_t n,
                const LocalNodeReg& self,
                std::uint64_t now )
{
    for ( std::uint32_t i = 0; i < n; ++i )
    {
        RegSlot& s           = *slotAt( base, i );
        std::uint32_t expect = kFree;
        if ( s.state.compare_exchange_strong(
                 expect, kInit, std::memory_order_acq_rel ) )
        {
            copyStr( s.node_id, sizeof( s.node_id ), self.node_id );
            copyStr( s.host_id, sizeof( s.host_id ), self.host_id );
            copyStr( s.name, sizeof( s.name ), self.name );
            s.pid           = self.pid;
            s.start_time    = self.start_time;
            s.caps          = self.caps;
            s.ctrl_port     = self.ctrl_port;
            s.udp_port      = self.udp_port;
            s.pub_count     = 0;
            s.sub_count     = 0;
            s.pub_blob[ 0 ] = '\0';
            s.sub_blob[ 0 ] = '\0';
            s.topics_version.store( 0, std::memory_order_relaxed );
            s.last_heartbeat.store( now, std::memory_order_release );
            s.state.store( kAlive, std::memory_order_release );
            return static_cast<int>( i );
        }
    }
    return -1;
}

// 同 inode 原地重建损坏段（POSIX/Android）：不 unlink、不换 inode（避免仍
// 映射旧 inode 的进程与新进程注册表分裂），只依赖文件自身写权限（0666 即
// 可，无需目录写权限）；长度只增不缩（缩容会让旧映射访问越界页触发 SIGBUS）。
// 调用方须持有该 fd 的 flock(LOCK_EX)（或接受无锁退化）。返回 true 表示
// 段现在可重新探测/挂接（可能复检时发现已被他进程修好）。
#if !defined( _WIN32 )
bool repairSegmentInPlace( int fd,
                           const std::string& path,
                           std::uint32_t slot_count,
                           std::string& why )
{
    struct stat st {};
    if ( ::fstat( fd, &st ) != 0 )
    {
        why = describeErr( "repair fstat failed", errno, path );
        return false;
    }
    const std::size_t cur = static_cast<std::size_t>( st.st_size );
    const std::size_t want = segmentBytesForSlots( slot_count );
    const std::size_t new_len = cur < want ? want : cur;  // 只增不缩
    if ( cur < want && ::ftruncate( fd, static_cast<off_t>( want ) ) != 0 )
    {
        why = describeErr( "repair ftruncate failed", errno, path );
        return false;
    }
    void* p = ::mmap(
        nullptr, new_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0 );
    if ( p == MAP_FAILED )
    {
        why = describeErr( "repair mmap failed", errno, path );
        return false;
    }
    // 复检：持锁期间合作进程不会并发修复；这里主要兜底外部非合作写入。
    const SegProbe again = probeHeader( p, new_len );
    if ( again.state == SegProbeState::kOk )
    {
        ::munmap( p, new_len );
        return true;
    }
    std::memset( p, 0, new_len );
    publishHeader( p, slot_count, pal::nowMs(), getSelfPid() );
    // 头部落盘：失败不致命（MAP_SHARED 对同机进程立即可见），但需留痕。
    if ( ::msync( p, headerArea(), MS_SYNC ) != 0 )
    {
        why = describeErr( "repair msync failed", errno, path );
    }
    ::munmap( p, new_len );
#if defined( __ANDROID__ )
    ::fsync( fd );  // 防掉电后"长度已持久、头部仍为零"
#endif
    return true;
}
#endif  // !_WIN32

#endif  // YYMW_POSIX_REG

}  // namespace

ShmGlobalRegistry::ShmGlobalRegistry() = default;

ShmGlobalRegistry::~ShmGlobalRegistry()
{
    close();
}

bool ShmGlobalRegistry::open( const Options& opt, const LocalNodeReg& self )
{
    if ( mapped_.load( std::memory_order_acquire ) != nullptr )
    {
        return true;  // 已打开
    }
    last_error_.clear();
    seg_name_ = resolveSegmentName( opt.segment_name, opt.segment_dir );
    slot_count_   = opt.max_nodes ? opt.max_nodes : 256u;
    heartbeat_ms_ = opt.heartbeat_ms ? opt.heartbeat_ms : 500u;
    dead_ms_      = opt.dead_ms ? opt.dead_ms : 2000u;

    const std::size_t want = segmentBytesForSlots( slot_count_ );
    void* base             = nullptr;

#if defined( _WIN32 )
    // Windows：CreateFileMappingA + Local\ 前缀会话内命名映射。损坏时直接在
    // 映射对象内原地重写（映射对象随最后句柄销毁，无跨重启持久文件问题）。
    const std::string map_name = "Local\\yymw_" + seg_name_;
    HANDLE hMapping = ::CreateFileMappingA( INVALID_HANDLE_VALUE,
                                            nullptr,
                                            PAGE_READWRITE,
                                            0,
                                            static_cast<DWORD>( want ),
                                            map_name.c_str() );
    if ( !hMapping )
    {
        last_error_ = describeErr( "CreateFileMappingA failed",
                                  static_cast<int>( ::GetLastError() ),
                                  map_name );
        return false;
    }
    base = ::MapViewOfFile(
        hMapping, FILE_MAP_ALL_ACCESS, 0, 0, want );
    if ( !base )
    {
        last_error_ = describeErr( "MapViewOfFile failed",
                                  static_cast<int>( ::GetLastError() ),
                                  map_name );
        ::CloseHandle( hMapping );
        return false;
    }
    map_size_ = want;
    {
        const bool created = ( ::GetLastError() != ERROR_ALREADY_EXISTS );
        const SegProbe probe = probeHeader( base, map_size_ );
        if ( created || probe.state != SegProbeState::kOk )
        {
            std::memset( base, 0, map_size_ );
            publishHeader( base,
                           slot_count_,
                           pal::nowMs(),
                           static_cast<std::uint64_t>(
                               ::GetCurrentProcessId() ) );
        }
        else
        {
            slot_count_ = probe.slot_count;
        }
    }
    handle_ = hMapping;
#else  // POSIX (Linux/QNX/Android)
    int fd = -1;
    bool we_created = false;
#ifdef __ANDROID__
    // O_EXCL 先尝试独占创建：成功者即合法创建者，持锁后直接初始化头部；
    // EEXIST 则打开既有段走校验/修复。O_NOFOLLOW 防 /data/local/tmp 预置
    // 符号链接重定向；O_CLOEXEC 避免 fd 泄漏给子进程。
    fd = ::open( seg_name_.c_str(),
                 O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC | O_NOFOLLOW,
                 0666 );
    if ( fd >= 0 )
    {
        we_created = true;
    }
    else if ( errno == EEXIST )
    {
        fd = ::open( seg_name_.c_str(),
                     O_RDWR | O_CLOEXEC | O_NOFOLLOW );
    }
#else
    fd = ::shm_open(
        seg_name_.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0666 );
    if ( fd >= 0 )
    {
        we_created = true;
    }
    else if ( errno == EEXIST )
    {
        fd = ::shm_open( seg_name_.c_str(), O_RDWR | O_CLOEXEC, 0666 );
    }
#endif
    if ( fd < 0 )
    {
        last_error_ = describeErr(
            "open/create registry failed", errno, seg_name_ );
        return false;
    }
    // 显式放宽权限，避免受进程 umask 压缩导致跨 uid 进程无法打开；
    // 属主非自己时 EPERM 可忽略（既有 0666 文件本身已可读写）。
    if ( ::fchmod( fd, 0666 ) != 0 && errno != EPERM )
    {
        YYMW_CORE_LOG( 1,
                       "registry: fchmod 0666 失败（%s）path=%s",
                       std::strerror( errno ),
                       seg_name_.c_str() );
    }

    // 跨进程串行化创建/校验/修复，消除并发"判损坏 → 清零/重建"竞态。
    // flock 基于 open file description，进程死亡内核自动释放；QNX 等无 flock
    // 平台或运行期锁失败时退化为无锁（仍有完整校验与同 inode 原地修复兜底）。
    bool flock_held = false;
#if YYMW_REG_HAVE_FLOCK
    flock_held = ( ::flock( fd, LOCK_EX ) == 0 );
    if ( !flock_held )
    {
        const int fe = errno;
        YYMW_CORE_LOG( 1,
                       "registry: flock 排他锁失败（%s），退化为无锁校验/修复 "
                       "path=%s",
                       std::strerror( fe ),
                       seg_name_.c_str() );
    }
#else
    YYMW_CORE_LOG( 2,
                   "registry: 本平台无 flock，使用无锁校验/原地修复 path=%s",
                   seg_name_.c_str() );
#endif

    bool attached = false;
    std::string last_probe_detail;

    // 本进程 O_EXCL 新建的段：持排他锁，不存在并发创建者，直接格式化并
    // 发布头部（magic 最后写），不走损坏等待/修复计数。
    if ( we_created )
    {
        if ( ::ftruncate( fd, static_cast<off_t>( want ) ) != 0 )
        {
            last_error_ = describeErr(
                "creator ftruncate failed", errno, seg_name_ );
            regUnlockFd( fd );
            ::close( fd );
            return false;
        }
        void* nb = ::mmap( nullptr,
                           want,
                           PROT_READ | PROT_WRITE,
                           MAP_SHARED,
                           fd,
                           0 );
        if ( nb == MAP_FAILED )
        {
            last_error_ =
                describeErr( "creator mmap failed", errno, seg_name_ );
            regUnlockFd( fd );
            ::close( fd );
            return false;
        }
        std::memset( nb, 0, want );
        publishHeader( nb, slot_count_, pal::nowMs(), getSelfPid() );
        if ( ::msync( nb, headerArea(), MS_SYNC ) != 0 )
        {
            YYMW_CORE_LOG( 1,
                           "registry: 创建者 msync 头部失败（%s）path=%s",
                           std::strerror( errno ),
                           seg_name_.c_str() );
        }
#if defined( __ANDROID__ )
        ::fsync( fd );
#endif
        base       = nb;
        map_size_  = want;
        generation_ = pal::nowMs();
        attached   = true;
    }

    for ( int round = 0; round < 3 && !attached; ++round )
    {
        struct stat st {};
        if ( ::fstat( fd, &st ) != 0 )
        {
            last_error_ = describeErr( "fstat failed", errno, seg_name_ );
            regUnlockFd( fd );
            ::close( fd );
            return false;
        }
        std::size_t file_len = static_cast<std::size_t>( st.st_size );

        // 0 字节/极短文件：先扩容到 want（只增），否则连头部都无法探测。
        if ( file_len < headerArea() )
        {
            if ( ::ftruncate( fd, static_cast<off_t>( want ) ) != 0 )
            {
                last_error_ = describeErr(
                    "ftruncate grow failed", errno, seg_name_ );
                regUnlockFd( fd );
                ::close( fd );
                return false;
            }
            file_len = want;
        }

        // 仅映射头部做安全探测（不按脏 slot_count 全映射，杜绝越界）。
        void* hp = ::mmap( nullptr,
                           headerArea(),
                           PROT_READ | PROT_WRITE,
                           MAP_SHARED,
                           fd,
                           0 );
        if ( hp == MAP_FAILED )
        {
            last_error_ =
                describeErr( "probe mmap failed", errno, seg_name_ );
            regUnlockFd( fd );
            ::close( fd );
            return false;
        }
        SegProbe probe = probeHeader( hp, file_len );
        ::munmap( hp, headerArea() );

        // magic==0：可能是合作创建者刚建文件、头尚未写完。仅在未取得 flock
        // 的退化模式下等待窗口轮询；持 flock 时合作创建者不可能处于写头中途
        // （创建者持同一排他锁完成发布），直接落入原地修复即可，避免每个全新
        // 段/零文件白等 500ms。任何情况下都禁止立即 unlink（会与仍映射旧
        // inode 的进程分裂）。
        if ( probe.state == SegProbeState::kCreating && round == 0
             && !flock_held )
        {
            for ( std::uint32_t waited = 0;
                  waited < kRegOpenWaitMs
                  && probe.state == SegProbeState::kCreating;
                  waited += kRegPollMs )
            {
                pal::sleepMs( kRegPollMs );
                if ( ::fstat( fd, &st ) != 0 )
                {
                    break;
                }
                file_len = static_cast<std::size_t>( st.st_size );
                if ( file_len < headerArea() )
                {
                    continue;
                }
                hp = ::mmap( nullptr,
                              headerArea(),
                              PROT_READ | PROT_WRITE,
                              MAP_SHARED,
                              fd,
                              0 );
                if ( hp == MAP_FAILED )
                {
                    break;
                }
                probe = probeHeader( hp, file_len );
                ::munmap( hp, headerArea() );
            }
        }

        if ( probe.state == SegProbeState::kOk )
        {
            slot_count_ = probe.slot_count;
            map_size_   = probe.need_bytes;
            base        = ::mmap( nullptr,
                           map_size_,
                           PROT_READ | PROT_WRITE,
                           MAP_SHARED,
                           fd,
                           0 );
            if ( base == MAP_FAILED )
            {
                last_error_ = describeErr(
                    "registry mmap failed", errno, seg_name_ );
                map_size_ = 0;
                regUnlockFd( fd );
                ::close( fd );
                return false;
            }
            // 映射后复检（防探测后外部非合作写入破坏头部）。
            const SegProbe again = probeHeader( base, map_size_ );
            if ( again.state == SegProbeState::kOk )
            {
                const auto* h = static_cast<const SegHeader*>( base );
                generation_   = h->generation;
                attached      = true;
                break;
            }
            last_probe_detail = again.detail;
            ::munmap( base, map_size_ );
            base      = nullptr;
            map_size_ = 0;
            probe     = again;  // 落入下方原地修复
        }
        else
        {
            last_probe_detail = probe.detail;
        }

        // 损坏 / 版本不符 / 创建等待超时：同 inode 原地重建（不 unlink、
        // 不依赖目录写权限、不更换 inode）。
        std::string repair_why;
        if ( !repairSegmentInPlace(
                 fd, seg_name_, slot_count_, repair_why ) )
        {
            last_error_ = describeErr(
                              "segment corrupt and repair failed",
                              errno,
                              seg_name_ )
                          + " detail=" + last_probe_detail
                          + " repair=" + repair_why;
            regUnlockFd( fd );
            ::close( fd );
            return false;
        }
        ++repairs_;
        const std::string repair_note =
            repair_why.empty() ? std::string() : ( " (" + repair_why + ")" );
        YYMW_CORE_LOG( 1,
                       "registry: 段异常已原地修复（inode 不变）path=%s "
                       "reason=%s%s",
                       seg_name_.c_str(),
                       last_probe_detail.c_str(),
                       repair_note.c_str() );
        // 回循环顶部重新探测并挂接。
    }

    if ( !attached || base == nullptr )
    {
        last_error_ =
            describeErr(
                "registry open failed after repair rounds", 0, seg_name_ )
            + " detail=" + last_probe_detail;
        regUnlockFd( fd );
        ::close( fd );
        return false;
    }

    regUnlockFd( fd );  // 创建/修复临界区结束；fd_ 保留供 close 回收
    fd_ = fd;
#endif  // POSIX

    mapped_.store( base, std::memory_order_release );

    LocalNodeReg me = self;
    if ( me.pid == 0 )
    {
        me.pid = getSelfPid();
    }
    if ( me.start_time == 0 )
    {
        me.start_time = selfStarttime();
    }
    self_ = me;

    my_slot_ = claimSlot( base, slot_count_, me, pal::nowMs() );
    if ( my_slot_ < 0 )
    {
        last_error_ = describeErr(
            "registry slots exhausted", 0, seg_name_ );
        close();
        return false;
    }

    stop_.store( false );
    thr_ = std::thread( &ShmGlobalRegistry::run, this );
    return true;
}

std::size_t ShmGlobalRegistry::segmentBytesFor( std::uint32_t max_nodes )
{
    return segmentBytesForSlots( max_nodes ? max_nodes : 256u );
}

void ShmGlobalRegistry::close()
{
    if ( thr_.joinable() )
    {
        stop_.store( true );
        thr_.join();
    }
    void* base = mapped_.exchange( nullptr, std::memory_order_acq_rel );
    if ( base == nullptr )
    {
        return;
    }
    // 循环上界用打开时校验快照并按映射容量钳制，不读运行期共享头部，
    // 避免头部被写坏后越界。
    const std::uint32_t n = boundedSlotCount( slot_count_, map_size_ );
    if ( my_slot_ >= 0 && static_cast<std::uint32_t>( my_slot_ ) < n )
    {
        RegSlot& s = *slotAt( base, static_cast<std::uint32_t>( my_slot_ ) );
        s.state.store( kLeaving, std::memory_order_release );
        resetSlot( s );
        s.state.store( kFree, std::memory_order_release );
    }
#if defined( _WIN32 )
    ::UnmapViewOfFile( base );
    if ( handle_ )
    {
        ::CloseHandle( handle_ );
        handle_ = nullptr;
    }
#else
    ::munmap( base, map_size_ );
    if ( fd_ >= 0 )
    {
        ::close( fd_ );
        fd_ = -1;
    }
    // 不删除共享段：任意进程退出都 unlink 会让仍在运行的进程与新进程
    // 映射到不同 inode（注册表分裂，同机自动建连永久失效）。退出仅释放
    // 自身槽位；崩溃残留槽位由心跳超时 + processAlive() 回收复用。
#endif
    map_size_ = 0;
    my_slot_  = -1;
}

std::vector<LocalNodeInfo> ShmGlobalRegistry::listAlive() const
{
    std::vector<LocalNodeInfo> out;
#if YYMW_POSIX_REG
    void* base = mapped_.load( std::memory_order_acquire );
    if ( base == nullptr )
    {
        return out;
    }
    const std::uint32_t n = boundedSlotCount( slot_count_, map_size_ );
    for ( std::uint32_t i = 0; i < n; ++i )
    {
        if ( static_cast<int>( i ) == my_slot_ )
        {
            continue;  // 排除自身
        }
        RegSlot& s = *slotAt( base, i );
        if ( s.state.load( std::memory_order_acquire ) != kAlive )
        {
            continue;
        }
        LocalNodeInfo node;
        node.node_id = readFixedStr( s.node_id, sizeof( s.node_id ) );
        node.name    = readFixedStr( s.name, sizeof( s.name ) );
        node.pid     = s.pid;
        node.host_id = readFixedStr( s.host_id, sizeof( s.host_id ) );
        node.last_heartbeat_ms =
            s.last_heartbeat.load( std::memory_order_acquire );
        node.caps      = s.caps;
        node.has_shm   = ( s.caps & kCapShm ) != 0;
        node.ctrl_port = s.ctrl_port;
        parseBlob(
            s.pub_blob, sizeof( s.pub_blob ), s.pub_count, node.publish_topics );
        parseBlob(
            s.sub_blob, sizeof( s.sub_blob ), s.sub_count, node.subscribe_topics );
        out.push_back( std::move( node ) );
    }
#endif
    return out;
}

void ShmGlobalRegistry::updateTopics( const std::vector<std::string>& pubs,
                                       const std::vector<std::string>& subs )
{
#if YYMW_POSIX_REG
    void* base = mapped_.load( std::memory_order_acquire );
    if ( base == nullptr || my_slot_ < 0 )
    {
        return;
    }
    const std::uint32_t n = boundedSlotCount( slot_count_, map_size_ );
    if ( static_cast<std::uint32_t>( my_slot_ ) >= n )
    {
        return;  // 槽位已失效，等待 tick 重新认领后由主题重放回调补写
    }
    RegSlot& s = *slotAt( base, static_cast<std::uint32_t>( my_slot_ ) );
    // Alive→Init→写→Alive 状态瞬断协议：读者只在 state==Alive 时读，无撕裂读。
    // 心跳线程只写 last_heartbeat，与本更新无冲突。
    std::uint32_t expect = kAlive;
    if ( !s.state.compare_exchange_strong(
             expect, kInit, std::memory_order_acq_rel ) )
    {
        return;  // 非存活态（正在回收/关闭/自愈重认领）→ 放弃本次更新
    }
    s.pub_count = buildBlob( pubs, s.pub_blob, sizeof( s.pub_blob ) );
    s.sub_count = buildBlob( subs, s.sub_blob, sizeof( s.sub_blob ) );
    s.topics_version.fetch_add( 1, std::memory_order_acq_rel );
    s.state.store( kAlive, std::memory_order_release );
#else
    (void)pubs;
    (void)subs;
#endif
}

std::vector<std::string> ShmGlobalRegistry::tick()
{
    std::vector<std::string> reaped;
#if YYMW_POSIX_REG
    void* base = mapped_.load( std::memory_order_acquire );
    if ( base == nullptr )
    {
        return reaped;
    }
    auto* h                 = static_cast<SegHeader*>( base );
    const std::uint64_t now = pal::nowMs();
    const std::uint32_t n   = boundedSlotCount( slot_count_, map_size_ );

    // ---- 头部运行期损坏自愈：只重写头部 32B，保留槽位区 ----
    // 外部 dd 清零头部/写坏 magic 时，已映射进程仍可用缓存的 slot_count_
    // 继续寻址；但若不修复头部，新进程 open 会失败。这里原地重发布头部，
    // generation 沿用打开时缓存值（所有合作节点打开时读到的是同一值），
    // 避免仅头部损坏引发全员重复认领。
    if ( probeHeader( base, map_size_ ).state != SegProbeState::kOk )
    {
        publishHeader( base, n, generation_, self_.pid );
#if !defined( _WIN32 )
        ::msync( base, headerArea(), MS_SYNC );
#endif
        ++repairs_;
        YYMW_CORE_LOG( 1,
                       "registry: 运行期检测到头部损坏，已原地重写头部（保留槽位）"
                       " path=%s（累计 %llu 次）",
                       seg_name_.c_str(),
                       static_cast<unsigned long long>( repairs_ ) );
    }

    // ---- 自身槽位健康检查：槽位被清零/回收才重新认领并触发主题重放 ----
    // 注意不能仅凭 generation 变化认领：头部原地修复会重写 generation 字段，
    // 而槽位可能完好；重复认领将留下 Alive 幽灵槽（pid 存活时死节点回收不会
    // 清除它）。唯一可靠信号是"我的槽位不再是 Alive"。
    bool slot_alive = false;
    if ( my_slot_ >= 0 && static_cast<std::uint32_t>( my_slot_ ) < n )
    {
        const RegSlot& self_s =
            *slotAt( base, static_cast<std::uint32_t>( my_slot_ ) );
        slot_alive =
            ( self_s.state.load( std::memory_order_acquire ) == kAlive );
    }
    if ( !slot_alive )
    {
        // 段被整体清零/自身槽位丢失：在当前映射上重新认领 Free 槽（CAS，
        // 不抢他人槽），并回调上层重放全部主题，否则本节点对全员隐身
        // （pub/sub 计数为 0，自动匹配永远失败）。
        const int new_slot = claimSlot( base, n, self_, now );
        if ( new_slot >= 0 )
        {
            my_slot_    = new_slot;
            generation_ = __atomic_load_n( &h->generation, __ATOMIC_ACQUIRE );
            ++reclaims_;
            YYMW_CORE_LOG( 1,
                           "registry: 检测到自身槽位丢失，已重新认领 slot=%d "
                           "path=%s（累计 %llu 次）",
                           my_slot_,
                           seg_name_.c_str(),
                           static_cast<unsigned long long>( reclaims_ ) );
            if ( retopics_cb_ )
            {
                retopics_cb_();  // → CoreBackend::syncRegistryTopics()
            }
        }
    }
    else
    {
        // 槽位完好：采纳头部当前代际（头部可能刚被本进程或他进程修复）。
        generation_ = __atomic_load_n( &h->generation, __ATOMIC_ACQUIRE );
    }

    if ( my_slot_ >= 0 && static_cast<std::uint32_t>( my_slot_ ) < n )
    {
        slotAt( base, static_cast<std::uint32_t>( my_slot_ ) )
            ->last_heartbeat.store( now, std::memory_order_release );
    }
    for ( std::uint32_t i = 0; i < n; ++i )
    {
        if ( static_cast<int>( i ) == my_slot_ )
        {
            continue;
        }
        RegSlot& s = *slotAt( base, i );
        if ( s.state.load( std::memory_order_acquire ) != kAlive )
        {
            continue;
        }
        const std::uint64_t hb =
            s.last_heartbeat.load( std::memory_order_acquire );
        if ( now - hb <= dead_ms_ )
        {
            continue;  // 心跳尚在有效期内
        }
        if ( processAlive( s.pid, s.start_time ) )
        {
            continue;  // pid 存活且 starttime 相符 → 不误杀（进程可能被暂停）
        }
        // 心跳超时 + pid 不存活/starttime 不符 → 判死，CAS Alive→Free
        // 认领回收。
        std::uint32_t expect = kAlive;
        if ( s.state.compare_exchange_strong(
                 expect, kFree, std::memory_order_acq_rel ) )
        {
            reaped.emplace_back( readFixedStr( s.node_id,
                                               sizeof( s.node_id ) ) );
            resetSlot( s );
        }
    }
#endif
    return reaped;
}

void ShmGlobalRegistry::run()
{
#if YYMW_POSIX_REG
    const std::uint32_t period = heartbeat_ms_ ? heartbeat_ms_ : 500u;
    while ( !stop_.load() )
    {
        for ( std::uint32_t s = 0; s < period && !stop_.load(); s += 20 )
        {
            pal::sleepMs( 20 );
        }
        if ( stop_.load() )
        {
            break;
        }
        auto reaped = tick();
        if ( dead_cb_ )
        {
            for ( auto& id : reaped )
            {
                dead_cb_( id );
            }
        }
    }
#endif
}

}  // namespace core
}  // namespace yymw
