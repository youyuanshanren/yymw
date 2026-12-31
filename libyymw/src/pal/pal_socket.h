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
// Windows：TCP（Winsock2）+ UDP/组播/广播（Winsock2）+ 网卡枚举/默认路由
// （iphlpapi：GetAdaptersAddresses / GetBestInterfaceEx）均已实现；
// AF_UNIX IPC 在 Windows 无对应机制，以 UDP 回环（127.0.0.1）等价实现：
// 地址编码为 "127.0.0.1:<port>"，语义与 AF_UNIX SOCK_DGRAM 一致。
#include <cstdint>
#include <string>
#include <vector>

namespace yymw {
namespace pal {

// ---- 通用 ----

/************************************************************************
 * @brief   关闭 socket fd 并将其置为 -1
 * @param   fd 待关闭的 fd 引用，关闭后被置为 -1
 * **********************************************************************
 * @remarks
 ************************************************************************/
void closeFd( int& fd );

/************************************************************************
 * @brief   双向 shutdown 连接（唤醒对端与本地阻塞收发；不 close）
 * @param   fd socket fd
 * **********************************************************************
 * @remarks
 ************************************************************************/
void shutdownFd( int fd );

/************************************************************************
 * @brief   取最近一次网络调用错误码（POSIX 为 errno；Windows 为 WSAGetLastError）
 * @return  平台错误码
 * **********************************************************************
 * @remarks
 ************************************************************************/
int lastNetError();

/************************************************************************
 * @brief   取 socket 挂起错误码（非阻塞 connect 完成检测用）
 * @param   fd socket fd
 * @param   err 回填挂起错误码（0 表示连接成功且无错误）
 * @return  true 表示读取成功；false 表示读取失败（err 回填平台错误码）
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool socketError( int fd, int* err );

/************************************************************************
 * @brief   Windows Winsock2 惰性初始化（其余平台恒为 true）
 * @return  true 表示成功；false 表示失败
 * **********************************************************************
 * @remarks
 * pal_socket/pal_poller 的 Windows 分支入口调用；幂等。
 ************************************************************************/
bool ensureWinsock();

/************************************************************************
 * @brief   设置 socket 为非阻塞或阻塞模式
 * @param   fd socket fd
 * @param   on true 表示设为非阻塞；false 表示恢复阻塞
 * @return  true 表示成功；false 表示失败
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool setNonblock( int fd, bool on );

// ---- TCP ----

/************************************************************************
 * @brief   创建 TCP 监听 socket 并绑定到 bind_ip:port
 * @param   bind_ip 绑定的本机 IP 地址
 * @param   port 绑定端口，0 表示由系统随机分配
 * @param   actual_port 回填实际绑定的端口
 * @param   err_out 可选，失败时回填平台错误码（errno/WSAGetLastError）
 * @param   exclusive 可选，Windows 下为 true 时用 SO_EXCLUSIVEADDRUSE，
 *          保证端口已被占用时 bind 返回冲突错误（Loopback Directory 选举）
 * @return  返回监听 socket fd；失败返回 -1
 * **********************************************************************
 * @remarks
 ************************************************************************/
int tcpListen( const std::string& bind_ip,
                std::uint16_t port,
                std::uint16_t* actual_port,
                int* err_out = nullptr,
                bool exclusive = false );

/************************************************************************
 * @brief   在监听 socket 上接受一个 TCP 连接
 * @param   lfd 监听 socket fd
 * @param   peer_ip 回填对端 IP 地址
 * @param   peer_port 回填对端端口
 * @param   timeout_ms 超时毫秒数，小于 0 表示阻塞等待
 * @return  成功返回连接 fd；超时或失败返回 -1
 * **********************************************************************
 * @remarks
 ************************************************************************/
int tcpAccept( int lfd,
                std::string& peer_ip,
                std::uint16_t& peer_port,
                int timeout_ms );

/************************************************************************
 * @brief   带超时地发起 TCP 连接
 * @param   ip 对端 IP 地址
 * @param   port 对端端口
 * @param   timeout_ms 连接超时毫秒数
 * @return  成功返回连接 fd；失败返回 -1
 * **********************************************************************
 * @remarks
 ************************************************************************/
int tcpConnect( const std::string& ip, std::uint16_t port, int timeout_ms );

/************************************************************************
 * @brief   非阻塞发起 TCP 连接（事件循环用：EINPROGRESS 由 EPOLLOUT 完成）
 * @param   ip 对端 IP 地址
 * @param   port 对端端口
 * @return  返回非阻塞 socket fd（connect 进行中）；失败返回 -1
 * **********************************************************************
 * @remarks
 * 创建非阻塞 socket 并发起 connect：返回 fd 表示已发起（含 EINPROGRESS），
 * 完成与否经后续 poller 的 kPollOut + SO_ERROR 判定；立即错误或参数非法
 * 返回 -1（fd 已关闭）。
 ************************************************************************/
int tcpStartConnect( const std::string& ip, std::uint16_t port );

/************************************************************************
 * @brief   非阻塞 accept 一次（事件循环用，监听 fd 已非阻塞）
 * @param   lfd 监听 socket fd
 * @param   peer_ip 回填对端 IP 地址
 * @param   peer_port 回填对端端口
 * @return  成功返回连接 fd；无待接受连接（EAGAIN）或失败返回 -1
 * **********************************************************************
 * @remarks
 ************************************************************************/
int tcpAcceptOnce( int lfd, std::string& peer_ip, std::uint16_t& peer_port );

/************************************************************************
 * @brief   可靠发送全部字节，循环处理部分写直至发完
 * @param   fd socket fd
 * @param   buf 待发送数据缓冲区
 * @param   len 待发送字节数
 * @return  true 表示全部发送成功；false 表示失败
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool sendAll( int fd, const void* buf, std::size_t len );

/************************************************************************
 * @brief   接收一次数据并追加到 acc 尾部
 * @param   fd socket fd
 * @param   acc 接收数据追加的目标字符串
 * @param   timeout_ms 超时毫秒数
 * @return  1 表示有数据；0 表示超时（fd 仍开启）；-1 表示错误或对端关闭
 * **********************************************************************
 * @remarks
 ************************************************************************/
int recvSome( int fd, std::string& acc, int timeout_ms );

/************************************************************************
 * @brief   非阻塞收一次（事件循环用，fd 已非阻塞）
 * @param   fd socket fd
 * @param   acc 接收数据追加的目标字符串
 * @return  1 表示有数据（已追加 acc）；0 表示暂无数据（EAGAIN）；
 *          -1 表示错误或对端关闭
 * **********************************************************************
 * @remarks
 ************************************************************************/
int recvSomeNonblock( int fd, std::string& acc );

/************************************************************************
 * @brief   非阻塞单次写（事件循环输出缓冲 flush 用）
 * @param   fd socket fd
 * @param   buf 待发送数据缓冲区
 * @param   len 待发送字节数
 * @param   sent 回填本次实际写出字节数（失败时为 0）
 * @param   err 回填失败时的平台错误码，可为 nullptr
 * @return  true 表示本次调用写出成功（部分写返回 true，sent < len）；
 *          false 表示失败（含 EAGAIN/EWOULDBLOCK——调用方据此等待可写）
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool sendOnce( int fd,
                const void* buf,
                std::size_t len,
                std::size_t* sent,
                int* err );

// ---- UDP ----

/************************************************************************
 * @brief   打开 UDP 数据报 socket 并绑定到 bind_ip:port
 * @param   bind_ip 绑定的本机 IP 地址
 * @param   port 绑定端口，0 表示由系统随机分配
 * @param   reuse 是否设置 SO_REUSEADDR 端口复用
 * @param   actual 回填实际绑定的端口
 * @return  返回 socket fd；失败返回 -1
 * **********************************************************************
 * @remarks
 ************************************************************************/
int udpOpen( const std::string& bind_ip,
              std::uint16_t port,
              bool reuse,
              std::uint16_t* actual );

/************************************************************************
 * @brief   向指定 ip:port 发送一个 UDP 数据报
 * @param   fd socket fd
 * @param   ip 目标 IP 地址
 * @param   port 目标端口
 * @param   buf 待发送数据缓冲区
 * @param   len 待发送字节数
 * @return  true 表示成功；false 表示失败
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool udpSendto( int fd,
                 const std::string& ip,
                 std::uint16_t port,
                 const void* buf,
                 std::size_t len );

/************************************************************************
 * @brief   接收一个 UDP 数据报
 * @param   fd socket fd
 * @param   buf 接收缓冲区
 * @param   buflen 接收缓冲区大小
 * @param   ip 回填发送方 IP 地址
 * @param   port 回填发送方端口
 * @param   timeout_ms 超时毫秒数
 * @return  返回接收字节数；0 表示超时；-1 表示错误
 * **********************************************************************
 * @remarks
 ************************************************************************/
int udpRecvfrom( int fd,
                  void* buf,
                  std::size_t buflen,
                  std::string& ip,
                  std::uint16_t& port,
                  int timeout_ms );

/************************************************************************
 * @brief   打开 socket 并加入组播组（含 IP_MULTICAST_IF 绑定网卡）
 * @param   port 绑定端口
 * @param   group 组播组地址
 * @param   itf_ip 使用的本机网卡 IP 地址
 * @param   actual 回填实际绑定的端口
 * @return  返回 socket fd；失败返回 -1
 * **********************************************************************
 * @remarks
 ************************************************************************/
int udpJoinMulticast( std::uint16_t port,
                        const std::string& group,
                        const std::string& itf_ip,
                        std::uint16_t* actual );

/************************************************************************
 * @brief   设置组播发送网卡与回环（供已存在的发送 socket 使用）
 * @param   fd socket fd
 * @param   itf_ip 组播发送使用的本机网卡 IP 地址
 * @param   loop 是否开启组播回环
 * @return  true 表示成功；false 表示失败
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool udpSetMulticastOut( int fd, const std::string& itf_ip, bool loop );

/************************************************************************
 * @brief   开启 SO_BROADCAST 广播选项
 * @param   fd socket fd
 * @return  true 表示成功；false 表示失败
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool udpEnableBroadcast( int fd );

/************************************************************************
 * @brief   设置 socket 接收缓冲区大小
 * @param   fd socket fd
 * @param   bytes 缓冲区大小（字节）
 * @return  true 表示成功；false 表示失败
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool setRecvBuffer( int fd, std::uint32_t bytes );

/************************************************************************
 * @brief   设置 socket 发送缓冲区大小
 * @param   fd socket fd
 * @param   bytes 缓冲区大小（字节）
 * @return  true 表示成功；false 表示失败
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool setSendBuffer( int fd, std::uint32_t bytes );

/************************************************************************
 * @brief   开启 TCP_NODELAY，禁用 Nagle 算法
 * @param   fd socket fd
 * @return  true 表示成功；false 表示失败
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool setTcpNodelay( int fd );

/************************************************************************
 * @brief   可靠发送全部字节，失败时输出错误码
 * @param   fd socket fd
 * @param   buf 待发送数据缓冲区
 * @param   len 待发送字节数
 * @param   err 回填失败时的 errno，可为 nullptr
 * @return  true 表示成功；false 表示失败
 * **********************************************************************
 * @remarks
 * 链路错误映射（DESIGN LINK_MONITOR §4.3 路径 C）依据 errno 判定断线原因。
 ************************************************************************/
bool sendAll( int fd, const void* buf, std::size_t len, int* err );

/************************************************************************
 * @brief   启用 TCP keepalive：idle_s 秒空闲后以 intvl_s 秒间隔探 cnt_s 次
 * @param   fd socket fd
 * @param   idle_s 空闲多少秒后开始探测
 * @param   intvl_s 探测间隔秒数
 * @param   cnt_s 探测次数
 * @return  true 表示成功；false 表示失败（平台不支持 TCP_KEEP* 也返回 false）
 * **********************************************************************
 * @remarks
 * 内核级快速判死（DESIGN LINK_MONITOR §4.3 路径 A）：全部探测失败后
 * send/recv 以 ETIMEDOUT 报错，拔线场景秒级感知。
 ************************************************************************/
bool setTcpKeepalive( int fd, int idle_s, int intvl_s, int cnt_s );

// ---- 网络链路状态（链路监控，DESIGN LINK_MONITOR §4.1）----

/************************************************************************
 * @brief   单网卡状态快照（getifaddrs 聚合）
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/
struct IfaceState
{
    std::string name;     ///< 网卡名（"eth0"）
    std::string ipv4;     ///< 首个 IPv4 地址；空 = 无地址
    bool up = false;      ///< IFF_UP（接口被启用）
    bool running = false; ///< IFF_RUNNING（链路协商成功，网线插着）
    bool loopback = false; ///< 回环接口
};

/************************************************************************
 * @brief   枚举网卡状态（Linux/Android/QNX 用 getifaddrs；
 *          Windows 用 GetAdaptersAddresses）
 * @param   out 回填各网卡状态快照列表
 * @return  true 表示成功；false 表示失败
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool listIfaceStates( std::vector<IfaceState>& out );

/************************************************************************
 * @brief   查询 IPv4 默认路由（Linux/Android：/proc/net/route；
 *          Windows：GetBestInterfaceEx(0.0.0.0)；QNX 无该文件返回 false）
 * @param   iface 回填默认路由网卡名
 * @param   gateway 回填默认网关地址
 * @return  true 表示存在默认路由；false 表示无或平台不支持
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool defaultRoute( std::string& iface, std::string& gateway );

// ---- IPC（AF_UNIX 数据报，同机可靠小消息；DESIGN §6.2）----
// Windows 无 AF_UNIX 机制：以下 4 个函数以 UDP 回环等价实现，path 参数
// 编码为 "127.0.0.1:<port>"（ipcBindAuto 绑定临时端口后回填实际地址）。

/************************************************************************
 * @brief   绑定 IPC 数据报 socket 到指定端点
 * @param   path Linux/Android/QNX 为 AF_UNIX 路径（绑定前先 unlink 清理
 *          残留）；Windows 为 UDP 回环地址 "127.0.0.1:<port>"
 * @return  返回 socket fd；失败返回 -1
 * **********************************************************************
 * @remarks
 ************************************************************************/
int ipcBind( const std::string& path );

/************************************************************************
 * @brief   绑定到系统自动分配的端点
 * @param   actual_path 回填实际绑定的端点（Linux/Android/QNX 为抽象/临时
 *          路径；Windows 为 "127.0.0.1:<临时端口>"）
 * @return  返回 socket fd；失败返回 -1
 * **********************************************************************
 * @remarks
 ************************************************************************/
int ipcBindAuto( std::string& actual_path );

/************************************************************************
 * @brief   设置 UDS 绑定目录覆盖（来自 Config.net.ipc_dir）
 * @param   dir 目录；空表示回退 YYMW_IPC_DIR/平台默认
 * **********************************************************************
 * @remarks
 * 仅 QNX/其它文件路径平台生效；Linux/Android 抽象命名空间套接字忽略目录。
 ************************************************************************/
void setIpcDir( const std::string& dir );

/************************************************************************
 * @brief   向指定端点发送一个数据报
 * @param   fd socket fd
 * @param   path 目标端点（语义同 ipcBind 的 path）
 * @param   buf 待发送数据缓冲区
 * @param   len 待发送字节数
 * @return  true 表示成功；false 表示失败
 * **********************************************************************
 * @remarks
 ************************************************************************/
bool ipcSendto( int fd,
                 const std::string& path,
                 const void* buf,
                 std::size_t len );

/************************************************************************
 * @brief   接收一个数据报
 * @param   fd socket fd
 * @param   buf 接收缓冲区
 * @param   buflen 接收缓冲区大小
 * @param   from_path 回填发送方端点（可能为空）
 * @param   timeout_ms 超时毫秒数
 * @return  返回接收字节数；0 表示超时；-1 表示错误
 * **********************************************************************
 * @remarks
 ************************************************************************/
int ipcRecvfrom( int fd,
                  void* buf,
                  std::size_t buflen,
                  std::string& from_path,
                  int timeout_ms );

/************************************************************************
 * @brief   清理上一次进程非正常退出残留的 AF_UNIX socket 文件
 * @remarks
 * 扫描 YYMW_IPC_DIR → /tmp → cwd → YYMW_REGISTRY_DIR 四个目录，匹配
 * yymw_ipc_<pid>_<seq> / yymw-fd-*.sock 命名模式；kill(pid, 0) 判定
 * 进程存活，不存活则 unlink。std::call_once 保证每个进程只执行一次；
 * Windows 平台无 AF_UNIX 机制，空实现。
 ************************************************************************/
void cleanupOrphanSockFiles();

}  // namespace pal
}  // namespace yymw
