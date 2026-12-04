#pragma once
// Non-blocking TCP client connections (tcp.cpp) for the online lobby's TLS link. Addresses and
// ports in host byte order. SocketOpen (NetPlay.hpp) must have brought the network up.
#include <cstdint>

namespace hp2::net {
constexpr int kTcpAgain=-2;                            // would block: try again later
int TcpConnect(std::uint32_t ip,std::uint16_t port);   // a connecting handle, or -1
int TcpConnected(int handle);                          // 1 connected, 0 not yet, -1 failed
int TcpSend(int handle,const void* data,int size);     // bytes, kTcpAgain or -1
int TcpReceive(int handle,void* data,int size);        // bytes (0: closed), kTcpAgain or -1
void TcpClose(int handle);
bool Resolve(const char* name,std::uint32_t& ip);      // dotted address or host name
} // namespace hp2::net
