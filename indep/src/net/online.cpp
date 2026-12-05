// nfs3.xyz lobby client (Online.hpp), ported from the NFS3 port's src/online/online.c: WebSocket
// (RFC 6455) over TLS over a non-blocking TCP connection; JSON text messages for the lobby, binary
// messages for the relay ([member id 6][packet] each way). Runs on the game thread, from Poll.
#include "indep/src/net/Online.hpp"
#include "indep/src/net/Tcp.hpp"
#include "indep/src/net/Tls.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <vector>

namespace hp2::net {
namespace {
// The build tag rooms are matched on: the lockstep protocol (netplay.cpp kBuildTag) of this port.
constexpr const char* kLobbyBuild="nfshp2-port-1:nfshp2-lockstep-1";
constexpr const char* kAutoRoom="NFSHP2 PS3/Vita/PC port";
constexpr int kMaxMembers=16;
constexpr std::uint32_t kPingMs=2000,kResumeMs=18000; // the lobby keeps our place for 20 s
constexpr std::size_t kMaxQueued=512;

enum class Link { Off, Connecting, Tls, Upgrade, Open, Dead };
enum class Room { None, Listing, Joining, Creating, In };

struct Member { std::uint8_t id[6]; };
struct Packet { Address from; std::vector<std::uint8_t> data; };

struct State {
    bool started=false;
    OnlineSettings settings;
    Link link=Link::Off;
    Room room=Room::None;
    bool triedCreate=false;
    int handle=-1;
    Tls* tls=nullptr;
    std::uint32_t ip=0,linkSinceMs=0,pingMs=0,lostMs=0;
    std::vector<std::uint8_t> in,out;
    std::uint8_t id[6]{};
    std::string token;
    std::vector<Member> members;
    std::deque<Packet> received;
} state;

std::uint32_t NowMs()
{
    return static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
void Log(const char* detail) { Report("online",detail); }
void Logf(const char* format,const char* a,const char* b=nullptr)
{
    char detail[160];std::snprintf(detail,sizeof(detail),format,a,b?b:"");Log(detail);
}

const char* PlatformName()
{
#if defined(__PPU__)
    return "PS3";
#elif defined(__vita__)
    return "Vita";
#else
    return "PC";
#endif
}

Address ToAddress(const std::uint8_t* id)
{
    Address a;
    a.ip=static_cast<std::uint32_t>(id[0])<<24|static_cast<std::uint32_t>(id[1])<<16|static_cast<std::uint32_t>(id[2])<<8|id[3];
    a.port=static_cast<std::uint16_t>(id[4]<<8|id[5]);
    return a;
}
void FromAddress(const Address& a,std::uint8_t* id)
{
    id[0]=static_cast<std::uint8_t>(a.ip>>24);id[1]=static_cast<std::uint8_t>(a.ip>>16);
    id[2]=static_cast<std::uint8_t>(a.ip>>8);id[3]=static_cast<std::uint8_t>(a.ip);
    id[4]=static_cast<std::uint8_t>(a.port>>8);id[5]=static_cast<std::uint8_t>(a.port);
}

// ---- tiny JSON helpers: the lobby's messages are small, flat objects ----
// The string value of "key" at or after p (before end), into out; the position after it, or nullptr.
const char* JsonString(const char* p,const char* end,const char* key,std::string& out)
{
    char pattern[40];std::snprintf(pattern,sizeof(pattern),"\"%s\":\"",key);
    const char* q=std::strstr(p,pattern);
    if (!q || q>=end) return nullptr;
    q+=std::strlen(pattern);
    out.clear();
    while (q<end && *q!='"') {
        if (*q=='\\' && q+1<end) ++q;
        out.push_back(*q++);
    }
    return q;
}
bool JsonInt(const char* p,const char* end,const char* key,int& value)
{
    char pattern[40];std::snprintf(pattern,sizeof(pattern),"\"%s\":",key);
    const char* q=std::strstr(p,pattern);
    if (!q || q>=end) return false;
    value=std::atoi(q+std::strlen(pattern));
    return true;
}
bool JsonFlag(const char* p,const char* end,const char* key)
{
    char pattern[40];std::snprintf(pattern,sizeof(pattern),"\"%s\":true",key);
    const char* q=std::strstr(p,pattern);
    return q && q<end;
}
std::string JsonQuote(const std::string& text)
{
    std::string out="\"";
    for (const unsigned char c:text) {
        if (c=='"' || c=='\\') {out.push_back('\\');out.push_back(static_cast<char>(c));}
        else if (c<32) {char e[8];std::snprintf(e,sizeof(e),"\\u%04x",c);out+=e;}
        else out.push_back(static_cast<char>(c));
    }
    return out+"\"";
}
bool Unhex6(const std::string& text,std::uint8_t* id)
{
    if (text.size()!=12) return false;
    for (int i=0;i<12;++i) {
        const char c=text[static_cast<std::size_t>(i)];
        const int v=c>='0'&&c<='9'?c-'0':c>='a'&&c<='f'?c-'a'+10:c>='A'&&c<='F'?c-'A'+10:-1;
        if (v<0) return false;
        if (i&1) id[i>>1]=static_cast<std::uint8_t>(id[i>>1]|v); else id[i>>1]=static_cast<std::uint8_t>(v<<4);
    }
    return true;
}

// ---- the WebSocket ----
void Flush()
{
    while (!state.out.empty() && state.tls) {
        const int sent=TlsSend(state.tls,state.out.data(),static_cast<int>(state.out.size()));
        if (sent<=0) {if (sent<0) state.link=Link::Dead;return;}
        state.out.erase(state.out.begin(),state.out.begin()+sent);
    }
}
void Queue(const void* data,std::size_t size)
{
    if (state.out.size()+size>(1u<<16)) {Log("send buffer full, dropping");return;}
    const auto* bytes=static_cast<const std::uint8_t*>(data);
    state.out.insert(state.out.end(),bytes,bytes+size);
}
void Frame(int opcode,const void* first,int firstSize,const void* second,int secondSize)
{
    if (state.link!=Link::Open) return;
    const int size=firstSize+secondSize;
    if (size>65535) return;
    std::uint8_t header[8],mask[4];int k=0;
    header[k++]=static_cast<std::uint8_t>(0x80|opcode);
    if (size<126) header[k++]=static_cast<std::uint8_t>(0x80|size);
    else {header[k++]=0x80|126;header[k++]=static_cast<std::uint8_t>(size>>8);header[k++]=static_cast<std::uint8_t>(size);}
    TlsRandom(mask,4);
    std::memcpy(header+k,mask,4);k+=4;
    std::vector<std::uint8_t> payload(static_cast<std::size_t>(size));
    const auto* a=static_cast<const std::uint8_t*>(first);const auto* b=static_cast<const std::uint8_t*>(second);
    for (int i=0;i<firstSize;++i) payload[static_cast<std::size_t>(i)]=static_cast<std::uint8_t>(a[i]^mask[i&3]);
    for (int i=0;i<secondSize;++i) payload[static_cast<std::size_t>(firstSize+i)]=static_cast<std::uint8_t>(b[i]^mask[(firstSize+i)&3]);
    Queue(header,static_cast<std::size_t>(k));Queue(payload.data(),payload.size());
    Flush();
}
void Text(const std::string& text) { Frame(1,text.data(),static_cast<int>(text.size()),nullptr,0); }

// ---- lobby messages ----
void AddMember(const std::uint8_t* id)
{
    if (!std::memcmp(id,state.id,6)) return;
    for (const auto& m:state.members) if (!std::memcmp(m.id,id,6)) return;
    if (static_cast<int>(state.members.size())<kMaxMembers) {Member m;std::memcpy(m.id,id,6);state.members.push_back(m);}
}
void DropMember(const std::uint8_t* id)
{
    for (auto it=state.members.begin();it!=state.members.end();++it)
        if (!std::memcmp(it->id,id,6)) {state.members.erase(it);return;}
}
void SendHello(const std::string& code)
{
    Text("{\"t\":\"hello\",\"room\":"+JsonQuote(code)+",\"name\":"+JsonQuote(state.settings.name)+
        ",\"password\":"+JsonQuote(state.settings.password)+",\"mustExist\":true,\"build\":\""+kLobbyBuild+"\"}");
    state.room=Room::Joining;
    Logf("joining room %s",code.c_str());
}
void SendCreate()
{
    Text(std::string("{\"t\":\"create\",\"room\":{\"name\":\"")+kAutoRoom+"\",\"password\":\"\",\"max\":8,\"listed\":true},\"name\":"+
        JsonQuote(state.settings.name)+",\"build\":\""+kLobbyBuild+"\"}");
    state.room=Room::Creating;state.triedCreate=true;
    Logf("opening the room \"%s\"",kAutoRoom);
}
// Rooms list: join the port's shared room when one is open with space, else open it.
void OnRooms(const char* p,const char* end)
{
    const char* q=p;
    std::string code,name;
    while ((q=JsonString(q,end,"code",code))!=nullptr) {
        const char* next=std::strstr(q,"\"code\":\"");
        const char* stop=next && next<end?next:end;
        int max=8,players=0;
        if (!JsonString(q,stop,"name",name)) continue;
        JsonInt(q,stop,"max",max);
        for (const char* r=std::strstr(q,"\"state\":");r && r<stop;r=std::strstr(r+1,"\"state\":")) ++players;
        if (name==kAutoRoom && !JsonFlag(q,stop,"locked") && players<max) {SendHello(code);return;}
    }
    SendCreate();
}
void OnText(const char* p,int n)
{
    const std::string text(p,static_cast<std::size_t>(n));
    const char* begin=text.c_str();const char* end=begin+text.size();
    std::string type,value;
    std::uint8_t id[6];
    if (!JsonString(begin,end,"t",type)) return;
    if (type=="rooms") {if (state.room==Room::Listing) OnRooms(begin,end);}
    else if (type=="welcome") {
        if (JsonString(begin,end,"id",value) && Unhex6(value,id)) std::memcpy(state.id,id,6);
        if (JsonString(begin,end,"token",value)) state.token=value;
        state.members.clear();
        for (const char* q=std::strstr(begin,"\"peers\":[");q && (q=JsonString(q,end,"id",value))!=nullptr;)
            if (Unhex6(value,id)) AddMember(id);
        JsonString(begin,end,"room",value);
        char detail[96];
        std::snprintf(detail,sizeof(detail),"in room %s as %s, %u other player(s)",value.c_str(),
            FormatAddress(ToAddress(state.id)).c_str(),static_cast<unsigned>(state.members.size()));
        Log(detail);
        state.room=Room::In;
    } else if (type=="join") {
        if (JsonString(begin,end,"id",value) && Unhex6(value,id)) {AddMember(id);Logf("%s joined",FormatAddress(ToAddress(id)).c_str());}
    } else if (type=="leave") {
        if (JsonString(begin,end,"id",value) && Unhex6(value,id)) {DropMember(id);Logf("%s left",FormatAddress(ToAddress(id)).c_str());}
    } else if (type=="ping") {
        int ts=0;JsonInt(begin,end,"ts",ts);
        char reply[64];std::snprintf(reply,sizeof(reply),"{\"t\":\"pong\",\"ts\":%d}",ts);Text(reply);
    } else if (type=="error") {
        JsonString(begin,end,"error",value);
        Logf("lobby refused (%s)",value.c_str());
        if (state.room==Room::Joining && !state.triedCreate && state.settings.room=="auto") SendCreate();
        else if (state.room!=Room::In) state.room=Room::None;
    }
}
void OnBinary(const std::uint8_t* p,int n)
{
    if (n<=6 || state.received.size()>=kMaxQueued) return;
    Packet packet;packet.from=ToAddress(p);packet.data.assign(p+6,p+n);
    state.received.push_back(std::move(packet));
}
// Complete frames in state.in.
void Parse()
{
    for (;;) {
        const auto have=state.in.size();
        if (have<2) return;
        const int opcode=state.in[0]&15;const bool masked=(state.in[1]&0x80)!=0;
        std::uint64_t length=state.in[1]&127;std::size_t header=2;
        if (length==126) {if (have<4) return;length=static_cast<std::uint64_t>(state.in[2])<<8|state.in[3];header=4;}
        else if (length==127) {
            if (have<10) return;
            length=0;for (int i=2;i<10;++i) length=length<<8|state.in[static_cast<std::size_t>(i)];
            header=10;
        }
        if (masked) header+=4;
        if (length>(1u<<16)) {Log("message too large");state.link=Link::Dead;return;}
        if (have<header+length) return;
        std::uint8_t* payload=state.in.data()+header;
        if (masked) for (std::uint64_t i=0;i<length;++i) payload[i]^=state.in[header-4+(i&3)];
        const int size=static_cast<int>(length);
        if (opcode==1) OnText(reinterpret_cast<const char*>(payload),size);
        else if (opcode==2) OnBinary(payload,size);
        else if (opcode==9) Frame(10,payload,size,nullptr,0); // ping: pong
        else if (opcode==8) {state.link=Link::Dead;return;}
        state.in.erase(state.in.begin(),state.in.begin()+static_cast<std::ptrdiff_t>(header+length));
    }
}

// ---- connection ----
void BeginConnect()
{
    if (state.tls) {TlsClose(state.tls);state.tls=nullptr;}
    else if (state.handle>=0) TcpClose(state.handle);
    state.handle=-1;state.in.clear();state.out.clear();
    state.link=Link::Dead;state.linkSinceMs=NowMs(); // also paces the retries after a drop
    if (!SocketOpen()) return; // brings the network up
    if (!state.ip && !Resolve(state.settings.server.c_str(),state.ip)) {Logf("cannot find %s",state.settings.server.c_str());return;}
    state.handle=TcpConnect(state.ip,443);
    if (state.handle<0) {Logf("no connection to %s",state.settings.server.c_str());return;}
    state.link=Link::Connecting;state.linkSinceMs=NowMs();
}

void Advance()
{
    const std::uint32_t now=NowMs();
    switch (state.link) {
    case Link::Connecting: {
        const int result=TcpConnected(state.handle);
        if (result<0 || now-state.linkSinceMs>8000) {Logf("no connection to %s",state.settings.server.c_str());state.link=Link::Dead;break;}
        if (result==1) {
            if (!(state.tls=TlsOpen(state.handle,state.settings.server.c_str()))) {state.link=Link::Dead;break;}
            state.link=Link::Tls;
        }
        break;
    }
    case Link::Tls: {
        const int result=TlsHandshake(state.tls);
        if (result<0 || now-state.linkSinceMs>15000) {state.link=Link::Dead;break;}
        if (result==1) {
            std::uint8_t k[16];TlsRandom(k,16);
            static const char b64[]="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
            char key[25];
            for (int i=0;i<5;++i) { // 15 bytes: 20 characters, then the last byte
                const std::uint32_t v=static_cast<std::uint32_t>(k[3*i])<<16|static_cast<std::uint32_t>(k[3*i+1])<<8|k[3*i+2];
                key[4*i]=b64[v>>18];key[4*i+1]=b64[(v>>12)&63];key[4*i+2]=b64[(v>>6)&63];key[4*i+3]=b64[v&63];
            }
            key[20]=b64[k[15]>>2];key[21]=b64[(k[15]&3)<<4];key[22]='=';key[23]='=';key[24]=0;
            const auto& server=state.settings.server;
            const std::string request="GET /net HTTP/1.1\r\nHost: "+server+"\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                "Sec-WebSocket-Key: "+key+"\r\nSec-WebSocket-Version: 13\r\nOrigin: https://"+server+"\r\n"
                "User-Agent: nfshp2-port\r\n\r\n";
            Queue(request.data(),request.size());Flush();
            state.link=Link::Upgrade;
        }
        break;
    }
    case Link::Upgrade: case Link::Open: {
        Flush();
        std::uint8_t buffer[4096];
        for (;;) {
            if (state.link==Link::Dead) break;
            const int got=TlsReceive(state.tls,buffer,sizeof(buffer));
            if (got==0) break;
            if (got<0) {Log("connection closed");state.link=Link::Dead;break;}
            state.in.insert(state.in.end(),buffer,buffer+got);
            if (state.link==Link::Upgrade) {
                const std::string text(state.in.begin(),state.in.end());
                const auto headerEnd=text.find("\r\n\r\n");
                if (headerEnd==std::string::npos) {if (now-state.linkSinceMs>15000) state.link=Link::Dead;continue;}
                if (text.compare(0,12,"HTTP/1.1 101")!=0) {Logf("lobby answered %s",text.substr(0,40).c_str());state.link=Link::Dead;break;}
                state.in.erase(state.in.begin(),state.in.begin()+static_cast<std::ptrdiff_t>(headerEnd+4));
                state.link=Link::Open;state.pingMs=now;
                if (state.room==Room::In && !state.token.empty()) { // back after a drop: keep our place
                    Text("{\"t\":\"resume\",\"token\":\""+state.token+"\"}");
                    Log("reconnected, resuming");
                } else if (state.settings.room=="auto") {Text("{\"t\":\"list\"}");state.room=Room::Listing;}
                else SendHello(state.settings.room);
            }
            Parse();
            if (state.in.size()>=(1u<<16)) {state.link=Link::Dead;break;}
        }
        if (state.link==Link::Open && now-state.pingMs>=kPingMs) {
            state.pingMs=now;
            char ping[64];std::snprintf(ping,sizeof(ping),"{\"t\":\"ping\",\"ts\":%u}",static_cast<unsigned>(now&0x7fffffffu));
            Text(ping);
        }
        break;
    }
    case Link::Dead:
        if (!state.lostMs) {state.lostMs=now;Log(state.room==Room::In?"link lost, reconnecting":"not connected, retrying");}
        if (state.room==Room::In && now-state.lostMs>kResumeMs) {
            state.room=Room::None;state.members.clear();state.token.clear();Log("gave up resuming: joining afresh");
        }
        if (now-state.linkSinceMs>3000) BeginConnect();
        break;
    case Link::Off: break;
    }
    if (state.link==Link::Open && (state.room==Room::In || state.room==Room::Listing || state.room==Room::Joining ||
        state.room==Room::Creating)) state.lostMs=0;
}
} // namespace

void OnlineStart(const OnlineSettings& settings)
{
    if (state.started) return;
    state.started=true;state.settings=settings;
    if (state.settings.name.empty()) state.settings.name=std::string(PlatformName())+" player";
    if (state.settings.room.empty()) state.settings.room="auto";
    if (state.settings.server.empty()) state.settings.server="nfs3.xyz";
    Logf("connecting to %s, room %s",state.settings.server.c_str(),state.settings.room.c_str());
    BeginConnect();
}
void OnlineStop()
{
    if (!state.started) return;
    if (state.tls) TlsClose(state.tls);
    else if (state.handle>=0) TcpClose(state.handle);
    state=State{};
    Log("left the lobby");
}
bool OnlineActive() { return state.started; }
int OnlineMembers() { return static_cast<int>(state.members.size()); }
bool OnlineConnecting() { return state.started && !(state.link==Link::Open && state.room==Room::In); }
bool OnlineUp() { return state.link==Link::Open && state.room==Room::In; }
void OnlinePump() { if (state.started) Advance(); }

bool OnlineSend(const Address* to,const void* data,int size)
{
    if (!OnlineUp()) return false;
    std::uint8_t id[6];
    if (to) {FromAddress(*to,id);Frame(2,id,6,data,size);return true;}
    for (const auto& m:state.members) Frame(2,m.id,6,data,size);
    return !state.members.empty();
}

int OnlineReceive(void* data,int max,Address& from)
{
    if (state.received.empty()) return -1;
    auto& packet=state.received.front();
    const int size=static_cast<int>(packet.data.size())<max?static_cast<int>(packet.data.size()):max;
    std::memcpy(data,packet.data.data(),static_cast<std::size_t>(size));
    from=packet.from;
    state.received.pop_front();
    return size;
}

} // namespace hp2::net
