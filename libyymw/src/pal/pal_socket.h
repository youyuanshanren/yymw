/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   PAL socket 封装：BSD socket + poll（Linux/Android/QNX 同构）。
 * @file    pal_socket.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once
// PAL socket 封装：BSD socket + poll（Linux/Android/QNX 同构）。
// Windows 本轮不实现（DESIGN §10 允许后置）。
#include <cstdint>
#include <string>
#include <vector>

namespace yymw {
namespace pal {

// ---- 通用 ----
/************************************************************************
 * @brief   停止 fd
 * @param   fd
 * **********************************************************************
 * @remarks
 ************************************************************************/
void close_fd( int& fd );
/************************************************************************
 * @brief   设置 nonblock
 * @param   fd
 * @param   on
 * @return  true
 * @return  false
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool set_nonblock( int fd, bool on );

// ---- TCP ----
// 监听；port=0 时随机绑定，actual_port 回填。返回 fd 或 -1。
/************************************************************************
 * @brief   tcp listen
 * @param   bind_ip
 * @param   port
 * @param   actual_port
 * @return  int
 * **********************************************************************
 * @remarks
 ************************************************************************/
int tcp_listen( const std::string& bind_ip,
                std::uint16_t port,
                std::uint16_t* actual_port );
// accept，timeout_ms<0 阻塞；成功返回连接 fd 并回填 peer_ip/port，超时/失败返回
// -1。
/************************************************************************
 * @brief   tcp accept
 * @param   lfd
 * @param   peer_ip
 * @param   peer_port
 * @param   timeout_ms
 * @return  int
 * **********************************************************************
 * @remarks
 ************************************************************************/
int tcp_accept( int lfd,
                std::string& peer_ip,
                std::uint16_t& peer_port,
                int timeout_ms );
// 带超时连接，成功返回 fd，失败 -1。
/************************************************************************
 * @brief   tcp connect
 * @param   ip
 * @param   port
 * @param   timeout_ms
 * @return  int
 * **********************************************************************
 * @remarks
 ************************************************************************/
int tcp_connect( const std::string& ip, std::uint16_t port, int timeout_ms );
// 可靠发送全部字节；失败返回 false。
/************************************************************************
 * @brief   send all
 * @param   fd
 * @param   buf
 * @param   len
 * @return  true
 * @return  false
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool send_all( int fd, const void* buf, std::size_t len );
// 读取到 acc 尾部；返回 1=有数据，0=超时(fd 仍开)，-1=错误/对端关闭。
/************************************************************************
 * @brief   recv some
 * @param   fd
 * @param   acc
 * @param   timeout_ms
 * @return  int
 * **********************************************************************
 * @remarks
 ************************************************************************/
int recv_some( int fd, std::string& acc, int timeout_ms );

// ---- UDP ----
// 打开数据报 socket 并 bind 到 port（0=随机）；reuse 设 SO_REUSEADDR。
/************************************************************************
 * @brief   udp open
 * @param   bind_ip
 * @param   port
 * @param   reuse
 * @param   actual
 * @return  int
 * **********************************************************************
 * @remarks
 ************************************************************************/
int udp_open( const std::string& bind_ip,
              std::uint16_t port,
              bool reuse,
              std::uint16_t* actual );
/************************************************************************
 * @brief   udp sendto
 * @param   fd
 * @param   ip
 * @param   port
 * @param   buf
 * @param   len
 * @return  true
 * @return  false
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool udp_sendto( int fd,
                 const std::string& ip,
                 std::uint16_t port,
                 const void* buf,
                 std::size_t len );
// 收一个数据报；返回字节数，0=超时，-1=错误。回填 from ip/port。
/************************************************************************
 * @brief   udp recvfrom
 * @param   fd
 * @param   buf
 * @param   buflen
 * @param   ip
 * @param   port
 * @param   timeout_ms
 * @return  int
 * **********************************************************************
 * @remarks
 ************************************************************************/
int udp_recvfrom( int fd,
                  void* buf,
                  std::size_t buflen,
                  std::string& ip,
                  std::uint16_t& port,
                  int timeout_ms );
// 加入组播组（含 IP_MULTICAST_IF 绑卡）；返回 fd 或 -1。
/************************************************************************
 * @brief   udp join multicast
 * @param   port
 * @param   group
 * @param   itf_ip
 * @param   actual
 * @return  int
 * **********************************************************************
 * @remarks
 ************************************************************************/
int udp_join_multicast( std::uint16_t port,
                        const std::string& group,
                        const std::string& itf_ip,
                        std::uint16_t* actual );
// 设置组播发送网卡与回环（供已存在的发送 socket 使用）。
/************************************************************************
 * @brief   udp set multicast out
 * @param   fd
 * @param   itf_ip
 * @param   loop
 * @return  true
 * @return  false
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool udp_set_multicast_out( int fd, const std::string& itf_ip, bool loop );
// 开启 SO_BROADCAST。
/************************************************************************
 * @brief   udp enable broadcast
 * @param   fd
 * @return  true
 * @return  false
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool udp_enable_broadcast( int fd );
// 设置接收缓冲。
/************************************************************************
 * @brief   设置 recv buffer
 * @param   fd
 * @param   bytes
 * @return  true
 * @return  false
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool set_recv_buffer( int fd, std::uint32_t bytes );
/************************************************************************
 * @brief   设置 send buffer
 * @param   fd
 * @param   bytes
 * @return  true
 * @return  false
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool set_send_buffer( int fd, std::uint32_t bytes );
// 设置 TCP_NODELAY。
/************************************************************************
 * @brief   设置 tcp nodelay
 * @param   fd
 * @return  true
 * @return  false
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool set_tcp_nodelay( int fd );
/************************************************************************
 * @brief   send_all 带错误码输出：失败时 *err（可为 nullptr）写入 errno
 * @param   fd
 * @param   buf
 * @param   len
 * @param   err
 * @return  true 表示成功；false 表示失败
 * **********************************************************************
 * @remarks
 * 链路错误映射（DESIGN LINK_MONITOR §4.3 路径 C）依据 errno 判定断线原因。
 ************************************************************************/
bool send_all( int fd, const void* buf, std::size_t len, int* err );
/************************************************************************
 * @brief   启用 TCP keepalive：idle_s 秒空闲后以 intvl_s 秒间隔探 cnt_s 次
 * @param   fd
 * @param   idle_s
 * @param   intvl_s
 * @param   cnt_s
 * @return  true 表示成功；false 表示失败（平台不支持 TCP_KEEP* 也返回 false）
 * **********************************************************************
 * @remarks
 * 内核级快速判死（DESIGN LINK_MONITOR §4.3 路径 A）：全部探测失败后
 * send/recv 以 ETIMEDOUT 报错，拔线场景秒级感知。
 ************************************************************************/
bool set_tcp_keepalive( int fd, int idle_s, int intvl_s, int cnt_s );

// ---- 网络链路状态（链路监控，DESIGN LINK_MONITOR §4.1）----

/// 单网卡状态快照（getifaddrs 聚合）。
struct IfaceState
{
    std::string name;     ///< 网卡名（"eth0"）
    std::string ipv4;     ///< 首个 IPv4 地址；空 = 无地址
    bool up = false;      ///< IFF_UP（接口被启用）
    bool running = false; ///< IFF_RUNNING（链路协商成功，网线插着）
    bool loopback = false; ///< 回环接口
};
/************************************************************************
 * @brief   枚举网卡状态（Linux/Android/QNX 用 getifaddrs；Windows 返回 false）
 * @param   out
 * @return  true 表示成功；false 表示失败
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool list_iface_states( std::vector<IfaceState>& out );
/************************************************************************
 * @brief   查询 IPv4 默认路由（/proc/net/route；QNX 无该文件返回 false）
 * @param   iface
 * @param   gateway
 * @return  true 表示存在默认路由；false 表示无或平台不支持
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool default_route( std::string& iface, std::string& gateway );

// ---- IPC（AF_UNIX 数据报，同机可靠小消息；DESIGN §6.2）----
// 绑定一个 AF_UNIX SOCK_DGRAM 到 path（先 unlink 残留）；返回 fd 或 -1。
/************************************************************************
 * @brief   ipc bind
 * @param   path
 * @return  int
 * **********************************************************************
 * @remarks
 ************************************************************************/
int ipc_bind( const std::string& path );
// 绑定到系统分配的抽象/临时路径，回填 actual_path；返回 fd 或 -1。
/************************************************************************
 * @brief   ipc bind auto
 * @param   actual_path
 * @return  int
 * **********************************************************************
 * @remarks
 ************************************************************************/
int ipc_bind_auto( std::string& actual_path );
/************************************************************************
 * @brief   ipc sendto
 * @param   fd
 * @param   path
 * @param   buf
 * @param   len
 * @return  true
 * @return  false
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool ipc_sendto( int fd,
                 const std::string& path,
                 const void* buf,
                 std::size_t len );
// 收一个数据报；返回字节数，0=超时，-1=错误。回填 from path（可能为空）。
/************************************************************************
 * @brief   ipc recvfrom
 * @param   fd
 * @param   buf
 * @param   buflen
 * @param   from_path
 * @param   timeout_ms
 * @return  int
 * **********************************************************************
 * @remarks
 ************************************************************************/
int ipc_recvfrom( int fd,
                  void* buf,
                  std::size_t buflen,
                  std::string& from_path,
                  int timeout_ms );

}  // namespace pal
}  // namespace yymw
