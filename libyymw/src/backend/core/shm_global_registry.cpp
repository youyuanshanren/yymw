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
#endif

// POSIX shm_open 全局注册表在 Linux/QNX 可用；Android（bionic 无 shm_open/
// shm_unlink）用普通文件 + mmap 等价实现（DESIGN §7.5 / 旧 yymw 安卓实践）：
// 段文件落在 YYMW_REGISTRY_DIR（默认 /data/local/tmp，可按部署覆盖），
// 跨进程按路径 open/mmap，语义与 shm_open 一致。
#if !defined( _WIN32 )
#define YYMW_POSIX_REG 1
#else
#define YYMW_POSIX_REG 0
#endif

#ifdef __ANDROID__
#include <cstdlib>

// 段文件路径：名字以 '/' 开头 → 直接作绝对路径；否则 <dir>/<name>。
static std::string registry_segment_path( const std::string& name )
{
    if ( !name.empty() && name[ 0 ] == '/' )
    {
        return name;
    }
    const char* dir = ::getenv( "YYMW_REGISTRY_DIR" );
    std::string base =
        ( dir != nullptr && dir[ 0 ] != '\0' ) ? dir : "/data/local/tmp";
    if ( !base.empty() && base.back() == '/' )
    {
        base.pop_back();
    }
    return base + "/" + ( name.empty() ? "yymw_registry" : name );
}
#endif

namespace yymw {
namespace core {
namespace {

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

std::size_t align_up( std::size_t v, std::size_t a )
{
    return ( v + a - 1 ) / a * a;
}

std::size_t header_area()
{
    return align_up( sizeof( SegHeader ), 8 );
}

char* slot_area( void* base )
{
    return static_cast<char*>( base ) + header_area();
}

RegSlot* slot_at( void* base, std::uint32_t i )
{
    return reinterpret_cast<RegSlot*>( slot_area( base ) ) + i;
}

void copy_str( char* dst, std::size_t cap, const std::string& src )
{
    std::size_t n = src.size() < cap - 1 ? src.size() : cap - 1;
    std::memcpy( dst, src.data(), n );
    dst[ n ] = '\0';
}

void reset_slot( RegSlot& s )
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
void parse_blob( const char* blob,
                 std::uint16_t count,
                 std::vector<std::string>& out )
{
    out.clear();
    if ( blob == nullptr || count == 0 )
    {
        return;
    }
    const char* p = blob;
    for ( std::uint16_t i = 0; i < count && *p != '\0'; ++i )
    {
        out.emplace_back( p );
        p += out.back().size() + 1;
    }
}

// vector → '\0' 分隔 blob（容量截断，条目超长/超容丢弃）。返回实际条目数。
std::uint16_t build_blob( const std::vector<std::string>& items,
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
bool read_starttime( std::uint64_t pid, std::uint64_t& out )
{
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
}

// 进程存活判定：pid 存在且 starttime 与登记值一致（防 pid 复用）。
bool process_alive( std::uint64_t pid, std::uint64_t expected_start )
{
    if ( pid == 0 )
    {
        return false;
    }
    int r = ::kill( static_cast<pid_t>( pid ), 0 );
    if ( r != 0 && errno == ESRCH )
    {
        return false;  // 进程不存在
    }
    // r==0 或 EPERM（存在但非本用户）→ 进一步校验 starttime
    std::uint64_t st = 0;
    if ( !read_starttime( pid, st ) )
    {
        return false;  // /proc 读不到 → 视为已消失
    }
    return st == expected_start;
}

std::uint64_t self_starttime()
{
    std::uint64_t st = 0;
    read_starttime( static_cast<std::uint64_t>( ::getpid() ), st );
    return st;
}

// 占用一个 Free 槽：CAS Free→Init → 填信息 → Alive。返回槽索引，满则 -1。
int claim_slot( void* base,
                std::uint32_t n,
                const LocalNodeReg& self,
                std::uint64_t now )
{
    for ( std::uint32_t i = 0; i < n; ++i )
    {
        RegSlot& s           = *slot_at( base, i );
        std::uint32_t expect = kFree;
        if ( s.state.compare_exchange_strong(
                 expect, kInit, std::memory_order_acq_rel ) )
        {
            copy_str( s.node_id, sizeof( s.node_id ), self.node_id );
            copy_str( s.host_id, sizeof( s.host_id ), self.host_id );
            copy_str( s.name, sizeof( s.name ), self.name );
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

#endif  // !_WIN32

}  // namespace

ShmGlobalRegistry::ShmGlobalRegistry() = default;

ShmGlobalRegistry::~ShmGlobalRegistry()
{
    close();
}

bool ShmGlobalRegistry::open( const Options& opt, const LocalNodeReg& self )
{
#if !YYMW_POSIX_REG
    (void)opt;
    (void)self;
    return false;  // Windows/Android 不实现全局注册表 → 退化到网络发现
#else
    if ( mapped_ )
    {
        return true;  // 已打开
    }
    seg_name_ = opt.segment_name;
#ifdef __ANDROID__
    // Android：普通文件路径（见文件头注释）；seg_name_ 存放完整路径供 close
    // 回收。
    seg_name_ = registry_segment_path( seg_name_ );
#else
    if ( seg_name_.empty() || seg_name_[ 0 ] != '/' )
    {
        seg_name_ = "/" + seg_name_;
    }
#endif
    slot_count_   = opt.max_nodes ? opt.max_nodes : 256u;
    heartbeat_ms_ = opt.heartbeat_ms ? opt.heartbeat_ms : 500u;
    dead_ms_      = opt.dead_ms ? opt.dead_ms : 2000u;

    const std::size_t want =
        header_area()
        + static_cast<std::size_t>( slot_count_ ) * sizeof( RegSlot );
    bool created = false;
    int fd       = -1;
    void* base   = nullptr;

    // 两阶段获取：旧版本段残留 → 拆除重建一次（DESIGN_OPT §3.0 generation
    // 重建）。 旧进程持旧映射继续运行并退化到网络发现，不与新布局段混读。
    for ( int attempt = 0; attempt < 2; ++attempt )
    {
        created = false;
#ifdef __ANDROID__
        fd = ::open( seg_name_.c_str(), O_CREAT | O_EXCL | O_RDWR, 0666 );
#else
        fd = ::shm_open( seg_name_.c_str(), O_CREAT | O_EXCL | O_RDWR, 0666 );
#endif
        if ( fd >= 0 )
        {
            created = true;
            if ( ::ftruncate( fd, static_cast<off_t>( want ) ) != 0 )
            {
                ::close( fd );
#ifdef __ANDROID__
                ::unlink( seg_name_.c_str() );
#else
                ::shm_unlink( seg_name_.c_str() );
#endif
                return false;
            }
        }
        else if ( errno == EEXIST )
        {
#ifdef __ANDROID__
            fd = ::open( seg_name_.c_str(), O_RDWR );
#else
            fd = ::shm_open( seg_name_.c_str(), O_RDWR, 0666 );
#endif
        }
        if ( fd < 0 )
        {
            return false;
        }

        struct stat st {};
        if ( ::fstat( fd, &st ) != 0
             || static_cast<std::size_t>( st.st_size ) < header_area() )
        {
            ::close( fd );
            if ( created )
            {
#ifdef __ANDROID__
                ::unlink( seg_name_.c_str() );
#else
                ::shm_unlink( seg_name_.c_str() );
#endif
            }
            return false;
        }
        map_size_ = static_cast<std::size_t>( st.st_size );
        base      = ::mmap(
            nullptr, map_size_, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0 );
        if ( base == MAP_FAILED )
        {
            ::close( fd );
            if ( created )
            {
#ifdef __ANDROID__
                ::unlink( seg_name_.c_str() );
#else
                ::shm_unlink( seg_name_.c_str() );
#endif
            }
            return false;
        }

        auto* h = static_cast<SegHeader*>( base );
        if ( created )
        {
            std::memset( base, 0, map_size_ );
            h->magic       = kRegMagic;
            h->version     = kRegVersion;
            h->slot_count  = slot_count_;
            h->slot_size   = sizeof( RegSlot );
            h->generation  = pal::now_ms();
            h->creator_pid = static_cast<std::uint64_t>( ::getpid() );
            break;
        }
        if ( h->magic == kRegMagic && h->version == kRegVersion )
        {
            slot_count_ = h->slot_count;
            break;
        }
        // 版本不符 → 第一轮：拆除旧段重建；第二轮仍不符 →
        // 放弃（退化网络发现）。
        ::munmap( base, map_size_ );
        map_size_ = 0;
        ::close( fd );
        fd = -1;
        if ( attempt == 1 )
        {
            return false;
        }
#ifdef __ANDROID__
        ::unlink( seg_name_.c_str() );
#else
        ::shm_unlink( seg_name_.c_str() );
#endif
    }

    fd_     = fd;
    mapped_ = base;

    LocalNodeReg me = self;
    if ( me.pid == 0 )
    {
        me.pid = static_cast<std::uint64_t>( ::getpid() );
    }
    if ( me.start_time == 0 )
    {
        me.start_time = self_starttime();
    }
    my_slot_ = claim_slot( base, slot_count_, me, pal::now_ms() );
    if ( my_slot_ < 0 )
    {
        // 容量满 → 关闭并退化到网络发现（§9.2 运行规则 7）。
        close();
        return false;
    }

    stop_.store( false );
    thr_ = std::thread( &ShmGlobalRegistry::run, this );
    return true;
#endif
}

void ShmGlobalRegistry::close()
{
#if YYMW_POSIX_REG
    if ( thr_.joinable() )
    {
        stop_.store( true );
        thr_.join();
    }
    if ( !mapped_ )
    {
        return;
    }
    void* base            = mapped_;
    auto* h               = static_cast<SegHeader*>( base );
    const std::uint32_t n = h->slot_count;
    if ( my_slot_ >= 0 && static_cast<std::uint32_t>( my_slot_ ) < n )
    {
        RegSlot& s = *slot_at( base, static_cast<std::uint32_t>( my_slot_ ) );
        s.state.store( kLeaving, std::memory_order_release );
        reset_slot( s );
        s.state.store( kFree, std::memory_order_release );
    }
    // 最后一个存活/初始化节点退出 → 回收段（尽力而为，非正确性依赖）。
    bool any_alive = false;
    for ( std::uint32_t i = 0; i < n; ++i )
    {
        std::uint32_t st =
            slot_at( base, i )->state.load( std::memory_order_acquire );
        if ( st == kAlive || st == kInit )
        {
            any_alive = true;
            break;
        }
    }
    ::munmap( base, map_size_ );
    mapped_   = nullptr;
    map_size_ = 0;
    my_slot_  = -1;
    if ( fd_ >= 0 )
    {
        ::close( fd_ );
        fd_ = -1;
    }
    if ( !any_alive && !seg_name_.empty() )
    {
#ifdef __ANDROID__
        ::unlink( seg_name_.c_str() );
#else
        ::shm_unlink( seg_name_.c_str() );
#endif
    }
#endif
}

std::vector<LocalNodeInfo> ShmGlobalRegistry::list_alive() const
{
    std::vector<LocalNodeInfo> out;
#if YYMW_POSIX_REG
    if ( !mapped_ )
    {
        return out;
    }
    void* base = mapped_;
    auto* h    = static_cast<SegHeader*>( base );
    for ( std::uint32_t i = 0; i < h->slot_count; ++i )
    {
        if ( static_cast<int>( i ) == my_slot_ )
        {
            continue;  // 排除自身
        }
        RegSlot& s = *slot_at( base, i );
        if ( s.state.load( std::memory_order_acquire ) != kAlive )
        {
            continue;
        }
        LocalNodeInfo n;
        n.node_id = std::string( s.node_id );
        n.name    = std::string( s.name );
        n.pid     = s.pid;
        n.host_id = std::string( s.host_id );
        n.last_heartbeat_ms =
            s.last_heartbeat.load( std::memory_order_acquire );
        n.has_shm   = ( s.caps & kCapShm ) != 0;
        n.ctrl_port = s.ctrl_port;
        parse_blob( s.pub_blob, s.pub_count, n.publish_topics );
        parse_blob( s.sub_blob, s.sub_count, n.subscribe_topics );
        out.push_back( std::move( n ) );
    }
#endif
    return out;
}

void ShmGlobalRegistry::update_topics( const std::vector<std::string>& pubs,
                                       const std::vector<std::string>& subs )
{
#if YYMW_POSIX_REG
    if ( !mapped_ || my_slot_ < 0 )
    {
        return;
    }
    void* base = mapped_;
    RegSlot& s = *slot_at( base, static_cast<std::uint32_t>( my_slot_ ) );
    // Alive→Init→写→Alive 状态瞬断协议：读者只在 state==Alive 时读，无撕裂读。
    // 心跳线程只写 last_heartbeat，与本更新无冲突。
    std::uint32_t expect = kAlive;
    if ( !s.state.compare_exchange_strong(
             expect, kInit, std::memory_order_acq_rel ) )
    {
        return;  // 非存活态（正在回收/关闭）→ 放弃本次更新
    }
    s.pub_count = build_blob( pubs, s.pub_blob, sizeof( s.pub_blob ) );
    s.sub_count = build_blob( subs, s.sub_blob, sizeof( s.sub_blob ) );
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
    if ( !mapped_ )
    {
        return reaped;
    }
    void* base              = mapped_;
    auto* h                 = static_cast<SegHeader*>( base );
    const std::uint64_t now = pal::now_ms();
    if ( my_slot_ >= 0
         && static_cast<std::uint32_t>( my_slot_ ) < h->slot_count )
    {
        slot_at( base, static_cast<std::uint32_t>( my_slot_ ) )
            ->last_heartbeat.store( now, std::memory_order_release );
    }
    for ( std::uint32_t i = 0; i < h->slot_count; ++i )
    {
        if ( static_cast<int>( i ) == my_slot_ )
        {
            continue;
        }
        RegSlot& s = *slot_at( base, i );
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
        if ( process_alive( s.pid, s.start_time ) )
        {
            continue;  // pid 存活且 starttime 相符 → 不误杀（进程可能被暂停）
        }
        // 心跳超时 + pid 不存活/starttime 不符 → 判死，CAS Alive→Free
        // 认领回收。
        std::uint32_t expect = kAlive;
        if ( s.state.compare_exchange_strong(
                 expect, kFree, std::memory_order_acq_rel ) )
        {
            reaped.emplace_back( s.node_id );
            reset_slot( s );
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
            pal::sleep_ms( 20 );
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
