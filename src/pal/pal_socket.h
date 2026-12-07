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

namespace yymw {
namespace pal {

// ---- 通用 ----
void close_fd(int& fd);
bool set_nonblock(int fd, bool on);

// ---- TCP ----
// 监听；port=0 时随机绑定，actual_port 回填。返回 fd 或 -1。
int tcp_listen(const std::string& bind_ip, std::uint16_t port, std::uint16_t* actual_port);
// accept，timeout_ms<0 阻塞；成功返回连接 fd 并回填 peer_ip/port，超时/失败返回 -1。
int tcp_accept(int lfd, std::string& peer_ip, std::uint16_t& peer_port, int timeout_ms);
// 带超时连接，成功返回 fd，失败 -1。
int tcp_connect(const std::string& ip, std::uint16_t port, int timeout_ms);
// 可靠发送全部字节；失败返回 false。
bool send_all(int fd, const void* buf, std::size_t len);
// 读取到 acc 尾部；返回 1=有数据，0=超时(fd 仍开)，-1=错误/对端关闭。
int recv_some(int fd, std::string& acc, int timeout_ms);

// ---- UDP ----
// 打开数据报 socket 并 bind 到 port（0=随机）；reuse 设 SO_REUSEADDR。
int udp_open(const std::string& bind_ip, std::uint16_t port, bool reuse, std::uint16_t* actual);
bool udp_sendto(int fd, const std::string& ip, std::uint16_t port, const void* buf, std::size_t len);
// 收一个数据报；返回字节数，0=超时，-1=错误。回填 from ip/port。
int udp_recvfrom(int fd, void* buf, std::size_t buflen, std::string& ip, std::uint16_t& port,
                 int timeout_ms);
// 加入组播组（含 IP_MULTICAST_IF 绑卡）；返回 fd 或 -1。
int udp_join_multicast(std::uint16_t port, const std::string& group, const std::string& itf_ip,
                       std::uint16_t* actual);
// 设置组播发送网卡与回环（供已存在的发送 socket 使用）。
bool udp_set_multicast_out(int fd, const std::string& itf_ip, bool loop);
// 开启 SO_BROADCAST。
bool udp_enable_broadcast(int fd);
// 设置接收缓冲。
bool set_recv_buffer(int fd, std::uint32_t bytes);
bool set_send_buffer(int fd, std::uint32_t bytes);
// 设置 TCP_NODELAY。
bool set_tcp_nodelay(int fd);

// ---- IPC（AF_UNIX 数据报，同机可靠小消息；DESIGN §6.2）----
// 绑定一个 AF_UNIX SOCK_DGRAM 到 path（先 unlink 残留）；返回 fd 或 -1。
int ipc_bind(const std::string& path);
// 绑定到系统分配的抽象/临时路径，回填 actual_path；返回 fd 或 -1。
int ipc_bind_auto(std::string& actual_path);
bool ipc_sendto(int fd, const std::string& path, const void* buf, std::size_t len);
// 收一个数据报；返回字节数，0=超时，-1=错误。回填 from path（可能为空）。
int ipc_recvfrom(int fd, void* buf, std::size_t buflen, std::string& from_path, int timeout_ms);

}  // namespace pal
}  // namespace yymw
