// Non-blocking TCP client connections for the online lobby (Online.hpp, via tls.cpp): Winsock 2,
// BSD sockets (Linux; the Vita through newlib) and the PS3 (PSL1GHT libnet). Adapted from the NFS3
// port's src/platform/net_bsd.c. The network itself is brought up by SocketOpen (socket.cpp).
#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  define HP2_LAST_ERROR() WSAGetLastError()
#  define HP2_WOULD_BLOCK(e) ((e)==WSAEWOULDBLOCK || (e)==WSAEINPROGRESS || (e)==WSAEALREADY)
#  define hp2TcpClose closesocket
#else
#  if defined(__PPU__)
#    pragma GCC diagnostic push
#    pragma GCC diagnostic ignored "-Wpedantic"
#    include <net/net.h>
#    include <net/socket.h>
#    include <net/netdb.h>
#    include <net/poll.h>
#    include <netinet/in.h>
#    include <arpa/inet.h>
#    pragma GCC diagnostic pop
#    define hp2TcpClose netClose
#  else
#    include <sys/socket.h>
#    include <netinet/in.h>
#    include <netinet/tcp.h>
#    include <arpa/inet.h>
#    include <netdb.h>
#    include <poll.h>
#    include <fcntl.h>
#    include <unistd.h>
#    define hp2TcpClose close
#  endif
#  include <cerrno>
#  define HP2_LAST_ERROR() errno
#  define HP2_WOULD_BLOCK(e) ((e)==EAGAIN || (e)==EWOULDBLOCK || (e)==EINPROGRESS || (e)==EALREADY)
#endif
#ifndef TCP_NODELAY
#  define TCP_NODELAY 1 // PSL1GHT has no netinet/tcp.h; the value is the BSD one
#endif
#include "indep/src/net/Tcp.hpp"
#include <cstring>

namespace hp2::net {
namespace {
sockaddr_in Endpoint(std::uint32_t ip,std::uint16_t port)
{
    sockaddr_in address{};
    address.sin_family=AF_INET;address.sin_port=htons(port);address.sin_addr.s_addr=htonl(ip);
    return address;
}
// Readiness now, without waiting: 1 ready, 0 not yet, -1 failed.
int Ready(int handle,bool write)
{
#if defined(_WIN32)
    fd_set set,errors;FD_ZERO(&set);FD_ZERO(&errors);
    FD_SET(static_cast<SOCKET>(handle),&set);FD_SET(static_cast<SOCKET>(handle),&errors);
    timeval zero{};
    const int result=select(0,write?nullptr:&set,write?&set:nullptr,&errors,&zero);
    if (result<0 || FD_ISSET(static_cast<SOCKET>(handle),&errors)) return -1;
    return result>0?1:0;
#else
    pollfd entry{};entry.fd=handle;entry.events=static_cast<short>(write?POLLOUT:POLLIN);
    const int result=poll(&entry,1,0);
    if (result<0 || (entry.revents&(POLLERR|POLLNVAL))) return -1;
    if (result==0) return 0;
    return (entry.revents&(write?POLLOUT:(POLLIN|POLLHUP)))?1:0;
#endif
}
} // namespace

int TcpConnect(std::uint32_t ip,std::uint16_t port)
{
#if defined(_WIN32)
    const SOCKET made=socket(AF_INET,SOCK_STREAM,IPPROTO_TCP);
    if (made==INVALID_SOCKET) return -1;
    const int handle=static_cast<int>(made);
    u_long nonBlocking=1;ioctlsocket(made,FIONBIO,&nonBlocking);
#else
    const int handle=socket(AF_INET,SOCK_STREAM,0);
    if (handle<0) return -1;
#  if defined(__PPU__)
    int nonBlocking=1;setsockopt(handle,SOL_SOCKET,SO_NBIO,&nonBlocking,sizeof(nonBlocking));
#  else
    fcntl(handle,F_SETFL,fcntl(handle,F_GETFL,0)|O_NONBLOCK);
#  endif
#endif
    int one=1;
    setsockopt(handle,IPPROTO_TCP,TCP_NODELAY,reinterpret_cast<const char*>(&one),sizeof(one));
    auto address=Endpoint(ip,port);
    if (connect(handle,reinterpret_cast<sockaddr*>(&address),sizeof(address))!=0 && !HP2_WOULD_BLOCK(HP2_LAST_ERROR())) {
        hp2TcpClose(handle);return -1;
    }
    return handle;
}

int TcpConnected(int handle)
{
    const int ready=Ready(handle,true);
    if (ready<=0) return ready;
    int error=0;
#if defined(_WIN32)
    int length=sizeof(error);
#else
    socklen_t length=sizeof(error);
#endif
    if (getsockopt(handle,SOL_SOCKET,SO_ERROR,reinterpret_cast<char*>(&error),&length)!=0 || error!=0) return -1;
    return 1;
}

int TcpSend(int handle,const void* data,int size)
{
    const int result=static_cast<int>(send(handle,static_cast<const char*>(data),size,0));
    if (result>=0) return result;
    return HP2_WOULD_BLOCK(HP2_LAST_ERROR())?kTcpAgain:-1;
}

int TcpReceive(int handle,void* data,int size)
{
    const int result=static_cast<int>(recv(handle,static_cast<char*>(data),size,0));
    if (result>=0) return result;
    return HP2_WOULD_BLOCK(HP2_LAST_ERROR())?kTcpAgain:-1;
}

void TcpClose(int handle) { if (handle>=0) hp2TcpClose(handle); }

bool Resolve(const char* name,std::uint32_t& ip)
{
    in_addr address{};
#if defined(_WIN32)
    if (inet_pton(AF_INET,name,&address)==1) {ip=ntohl(address.s_addr);return true;}
#else
    if (inet_aton(name,&address)) {ip=ntohl(address.s_addr);return true;}
#endif
#if defined(_WIN32) || (!defined(__PPU__) && !defined(__vita__))
    addrinfo hints{};hints.ai_family=AF_INET;hints.ai_socktype=SOCK_STREAM;
    addrinfo* found=nullptr;
    if (getaddrinfo(name,nullptr,&hints,&found)!=0 || !found) return false;
    ip=ntohl(reinterpret_cast<const sockaddr_in*>(found->ai_addr)->sin_addr.s_addr);
    freeaddrinfo(found);
    return true;
#else
    const hostent* host=gethostbyname(name);
    if (!host || host->h_length!=4 || !host->h_addr_list[0]) return false;
    std::memcpy(&address,host->h_addr_list[0],4);
    ip=ntohl(address.s_addr);
    return true;
#endif
}

} // namespace hp2::net
