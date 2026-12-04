// UDP datagrams for network races (NetPlay.hpp): Winsock 2, BSD sockets, PS3 (PSL1GHT libnet) and
// PS Vita (SceNet). Adapted from the NFSSE port's src/host/common/lan.c.
#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  ifdef _MSC_VER
#    pragma comment(lib,"ws2_32.lib")
#  endif
using NetSocket=SOCKET;
#  define HP2_BAD_SOCKET INVALID_SOCKET
#  define hp2CloseSocket closesocket
#elif defined(__vita__)
#  include <psp2/net/net.h>
#  include <psp2/net/netctl.h>
#  include <psp2/sysmodule.h>
using NetSocket=int;
#  define HP2_BAD_SOCKET (-1)
#  define hp2CloseSocket sceNetSocketClose
#elif defined(__PPU__)
// PSL1GHT's sockaddr has a flexible array member, which -Wpedantic rejects in C++.
#  pragma GCC diagnostic push
#  pragma GCC diagnostic ignored "-Wpedantic"
#  include <net/net.h>
#  include <net/socket.h>
#  include <netinet/in.h>
#  include <arpa/inet.h>
#  pragma GCC diagnostic pop
using NetSocket=int;
#  define HP2_BAD_SOCKET (-1)
#  define hp2CloseSocket netClose
#else
#  include <sys/socket.h>
#  include <netinet/in.h>
#  include <arpa/inet.h>
#  include <fcntl.h>
#  include <unistd.h>
using NetSocket=int;
#  define HP2_BAD_SOCKET (-1)
#  define hp2CloseSocket close
#endif
#include "indep/inc/NetPlay.hpp"
#include "indep/src/net/Online.hpp"
#include <cstdio>
#include <cstring>

namespace hp2::net {
namespace {
NetSocket socketHandle=HP2_BAD_SOCKET;
bool opened=false,failed=false;
std::uint16_t portInUse=0;
std::uint32_t peers[8];
int peerCount=0;
LogFunction logFunction=nullptr;

void Log(const char* event,const char* detail) { if (logFunction) logFunction(event,detail); }

#if defined(__vita__)
bool NetworkUp()
{
    static char pool[256*1024];
    if (sceSysmoduleLoadModule(SCE_SYSMODULE_NET)<0) return false;
    SceNetInitParam parameters;parameters.memory=pool;parameters.size=sizeof(pool);parameters.flags=0;
    const int result=sceNetInit(&parameters);
    if (result<0 && result!=static_cast<int>(0x80410110u)) { // already initialised
        char detail[48];std::snprintf(detail,sizeof(detail),"sceNetInit=%08x",static_cast<unsigned>(result));
        Log("net.socket",detail);return false;
    }
    sceNetCtlInit();
    return true;
}
bool BindPort(std::uint16_t port)
{
    SceNetSockaddrIn address{};
    address.sin_len=sizeof(address);address.sin_family=SCE_NET_AF_INET;address.sin_port=sceNetHtons(port);
    return sceNetBind(socketHandle,reinterpret_cast<SceNetSockaddr*>(&address),sizeof(address))>=0;
}
int RawSend(std::uint32_t ip,std::uint16_t port,const void* data,int size)
{
    SceNetSockaddrIn address{};
    address.sin_len=sizeof(address);address.sin_family=SCE_NET_AF_INET;
    address.sin_port=sceNetHtons(port);address.sin_addr.s_addr=sceNetHtonl(ip);
    return sceNetSendto(socketHandle,data,static_cast<unsigned>(size),0,reinterpret_cast<SceNetSockaddr*>(&address),sizeof(address));
}
int RawReceive(void* data,int max,Address& from)
{
    SceNetSockaddrIn address{};unsigned int length=sizeof(address);
    const int result=sceNetRecvfrom(socketHandle,data,static_cast<unsigned>(max),0,reinterpret_cast<SceNetSockaddr*>(&address),&length);
    if (result<0) return -1;
    from.ip=sceNetNtohl(address.sin_addr.s_addr);from.port=sceNetNtohs(address.sin_port);
    return result;
}
bool MakeSocket()
{
    socketHandle=sceNetSocket("hp2_net",SCE_NET_AF_INET,SCE_NET_SOCK_DGRAM,SCE_NET_IPPROTO_UDP);
    if (socketHandle<0) {socketHandle=HP2_BAD_SOCKET;return false;}
    int one=1,buffer=128*1024;
    sceNetSetsockopt(socketHandle,SCE_NET_SOL_SOCKET,SCE_NET_SO_BROADCAST,&one,sizeof(one));
    sceNetSetsockopt(socketHandle,SCE_NET_SOL_SOCKET,SCE_NET_SO_NBIO,&one,sizeof(one));
    sceNetSetsockopt(socketHandle,SCE_NET_SOL_SOCKET,SCE_NET_SO_RCVBUF,&buffer,sizeof(buffer));
    return true;
}
#else
bool NetworkUp()
{
#  if defined(_WIN32)
    WSADATA data;
    if (WSAStartup(MAKEWORD(2,2),&data)!=0) return false;
#  elif defined(__PPU__)
    const int result=netInitialize();
    if (result<0) {
        char detail[48];std::snprintf(detail,sizeof(detail),"netInitialize=%d",result);
        Log("net.socket",detail);return false;
    }
#  endif
    return true;
}
bool BindPort(std::uint16_t port)
{
    sockaddr_in address{};
    address.sin_family=AF_INET;address.sin_port=htons(port);address.sin_addr.s_addr=htonl(INADDR_ANY);
    return bind(socketHandle,reinterpret_cast<sockaddr*>(&address),sizeof(address))==0;
}
int RawSend(std::uint32_t ip,std::uint16_t port,const void* data,int size)
{
    sockaddr_in address{};
    address.sin_family=AF_INET;address.sin_port=htons(port);address.sin_addr.s_addr=htonl(ip);
    return static_cast<int>(sendto(socketHandle,static_cast<const char*>(data),size,0,
        reinterpret_cast<sockaddr*>(&address),sizeof(address)));
}
int RawReceive(void* data,int max,Address& from)
{
    sockaddr_in address{};
#  if defined(_WIN32)
    int length=sizeof(address);
    int result;
    // A port that answered "unreachable" to an earlier datagram: Winsock reports it on a receive.
    do result=recvfrom(socketHandle,static_cast<char*>(data),max,0,reinterpret_cast<sockaddr*>(&address),&length);
    while (result<0 && WSAGetLastError()==WSAECONNRESET);
#  elif defined(__PPU__)
    socklen_t length=sizeof(address);
    const int result=static_cast<int>(recvfrom(socketHandle,data,static_cast<size_t>(max),0,reinterpret_cast<sockaddr*>(&address),&length));
#  else
    socklen_t length=sizeof(address);
    const int result=static_cast<int>(recvfrom(socketHandle,data,static_cast<size_t>(max),MSG_DONTWAIT,reinterpret_cast<sockaddr*>(&address),&length));
#  endif
    if (result<0) return -1;
    from.ip=ntohl(address.sin_addr.s_addr);from.port=ntohs(address.sin_port);
    return result;
}
bool MakeSocket()
{
    socketHandle=socket(AF_INET,SOCK_DGRAM,IPPROTO_UDP);
    if (socketHandle==HP2_BAD_SOCKET) return false;
    int one=1,buffer=256*1024;
    setsockopt(socketHandle,SOL_SOCKET,SO_BROADCAST,reinterpret_cast<const char*>(&one),sizeof(one));
    setsockopt(socketHandle,SOL_SOCKET,SO_RCVBUF,reinterpret_cast<const char*>(&buffer),sizeof(buffer));
#  if defined(_WIN32)
    u_long nonBlocking=1;ioctlsocket(socketHandle,FIONBIO,&nonBlocking);
    DWORD off=FALSE,returned=0; // SIO_UDP_CONNRESET: no "connection reset" from ICMP port unreachable
    WSAIoctl(socketHandle,_WSAIOW(IOC_VENDOR,12),&off,sizeof(off),nullptr,0,&returned,nullptr,nullptr);
#  elif defined(__PPU__)
    setsockopt(socketHandle,SOL_SOCKET,SO_NBIO,&one,sizeof(one));
#  else
    fcntl(socketHandle,F_SETFL,fcntl(socketHandle,F_GETFL,0)|O_NONBLOCK);
#  endif
    return true;
}
#endif
} // namespace

void SetSocketLog(LogFunction log) { logFunction=log; }
std::uint16_t SocketPort() { return portInUse; }

void SetBroadcastPeers(const char* list)
{
    peerCount=0;
    while (list && *list && peerCount<8) {
        Address address{};
        if (ParseAddress(list,address)) peers[peerCount++]=address.ip;
        const char* comma=std::strchr(list,',');
        list=comma?comma+1:nullptr;
    }
}

bool ParseAddress(const char* text,Address& address)
{
    unsigned a,b,c,d,port=0;
    const int fields=std::sscanf(text,"%u.%u.%u.%u:%u",&a,&b,&c,&d,&port);
    if (fields<4 || a>255 || b>255 || c>255 || d>255 || port>65535) return false;
    address.ip=(a<<24)|(b<<16)|(c<<8)|d;address.port=static_cast<std::uint16_t>(fields==5?port:kPort);
    return true;
}

std::string FormatAddress(const Address& address)
{
    char text[32];
    std::snprintf(text,sizeof(text),"%u.%u.%u.%u:%u",address.ip>>24,(address.ip>>16)&255u,(address.ip>>8)&255u,
        address.ip&255u,static_cast<unsigned>(address.port));
    return text;
}

bool SocketOpen()
{
    if (opened) return true;
    if (failed) return false;
    if (!NetworkUp() || !MakeSocket()) {failed=true;Log("net.socket","no network");return false;}
    for (int index=0;index<kPorts;++index)
        if (BindPort(static_cast<std::uint16_t>(kPort+index))) {portInUse=static_cast<std::uint16_t>(kPort+index);break;}
    if (!portInUse) {
        hp2CloseSocket(socketHandle);socketHandle=HP2_BAD_SOCKET;failed=true;
        Log("net.socket","all ports in use");return false;
    }
    opened=true;
    char detail[32];std::snprintf(detail,sizeof(detail),"udp_port=%u",static_cast<unsigned>(portInUse));
    Log("net.socket",detail);
    return true;
}

void SocketClose()
{
    if (socketHandle!=HP2_BAD_SOCKET) hp2CloseSocket(socketHandle);
    socketHandle=HP2_BAD_SOCKET;opened=false;portInUse=0;
}

bool SocketSend(const Address* to,const void* data,int size)
{
    if (OnlineActive()) return OnlineSend(to,data,size); // online: the lobby's relay, not UDP
    if (socketHandle==HP2_BAD_SOCKET) return false;
    if (to) return RawSend(to->ip,to->port,data,size)==size;
    bool sent=false;
    for (int index=0;index<kPorts;++index) {
        const auto port=static_cast<std::uint16_t>(kPort+index);
        if (RawSend(0xffffffffu,port,data,size)==size) sent=true;
        for (int peer=0;peer<peerCount;++peer) RawSend(peers[peer],port,data,size);
    }
    return sent;
}

int SocketReceive(void* data,int max,Address& from)
{
    if (OnlineActive()) {OnlinePump();return OnlineReceive(data,max,from);}
    if (socketHandle==HP2_BAD_SOCKET) return -1;
    return RawReceive(data,max,from);
}

} // namespace hp2::net
