// Two-player network races: lobby and input lockstep (NetPlay.hpp).
//
// Datagram: "HP2N" | version | type | session (4) | body; integers big-endian.
//   Beacon  host -> broadcast, twice a second while hosting: build tag, name.
//   Join    client -> host: build tag, name. Repeated until Welcome.
//   Welcome host -> client: input delay, setup blob. Repeated until Ready.
//   Ready   client -> host: keepalive with the client's info (car, settings), as Join has.
//   RaceSetup host -> client: race id + the finished race; repeated until RaceAck.
//   Ping/Pong: round trip, both ways, whole session.
//   Input   both ways during a race, every tick: ack (all of the other's steps below it are
//           here), first step, count, per step: event count + events (4 bytes each), then
//           the recent sim.check hashes. Every unacknowledged step is resent until acknowledged.
//   Quit    either way: the other machine left.
#include "indep/inc/NetPlay.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>

namespace hp2::net {
namespace {
constexpr std::uint8_t kVersion=1;
// Machines must run the same simulation: bump when a change alters race results.
constexpr char kBuildTag[24]="nfshp2-lockstep-1";
enum Type : std::uint8_t { Beacon=1, JoinRequest=2, Welcome=3, ReadyMessage=4, Ping=5, Pong=6, Input=7, Quit=8,
    RaceSetup=9, RaceAck=10 };
constexpr std::uint32_t kLostMs=10000;     // no datagram from the other machine for this long: lost
constexpr std::uint32_t kGameExpiryMs=3000;
constexpr int kMaxPacket=1200;

std::uint32_t NowMs()
{
    using namespace std::chrono;
    return static_cast<std::uint32_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

struct Writer {
    std::uint8_t data[kMaxPacket];int size=0;bool overflow=false;
    void U8(std::uint32_t v) { if (size<kMaxPacket) data[size++]=static_cast<std::uint8_t>(v); else overflow=true; }
    void U16(std::uint32_t v) { U8(v>>8);U8(v); }
    void U32(std::uint32_t v) { U16(v>>16);U16(v); }
    void Bytes(const void* p,int n) { for (int i=0;i<n;++i) U8(static_cast<const std::uint8_t*>(p)[i]); }
    void Text(const std::string& s,int n) { for (int i=0;i<n;++i) U8(i<static_cast<int>(s.size())?static_cast<std::uint8_t>(s[i]):0u); }
};
struct Reader {
    const std::uint8_t* data;int size;int at=0;bool bad=false;
    std::uint32_t U8() { if (at<size) return data[at++]; bad=true;return 0; }
    std::uint32_t U16() { const auto h=U8();return (h<<8)|U8(); }
    std::uint32_t U32() { const auto h=U16();return (h<<16)|U16(); }
    std::string Text(int n) { std::string s;for (int i=0;i<n;++i) {const char c=static_cast<char>(U8());if (c) s+=c;} return s; }
};

struct State {
    Phase phase=Phase::Idle;
    int seat=0;
    std::uint32_t session=0;
    std::string name,peerName; // peerName: the other machine's player (host: from its join; client: from the game list)
    Address peer{};bool havePeer=false;
    std::vector<std::uint8_t> setup;
    std::vector<LobbyGame> games;
    std::uint32_t delay=3;
    // lastLobbyMs: the periodic lobby messages (beacon, join, ready) keep their own clock. On the
    // send clock, pings and pongs every 250 ms could hold off the client's ready message, the
    // only carrier of its car, forever (the host then raced alone: Windows client, 2026-12-04).
    std::uint32_t lastSendMs=0,lastHeardMs=0,lastPingMs=0,rttMs=0,lastLobbyMs=0;
    bool peerReady=false;
    // Lockstep.
    std::uint32_t step=0;                  // next step to run
    std::map<std::uint32_t,std::vector<std::uint32_t>> local,remote;
    std::uint32_t remoteComplete=0;        // every remote step below this is known
    std::uint32_t peerAck=0;               // the other machine has every local step below this
    std::uint32_t stalls=0;
    std::deque<std::pair<std::uint32_t,std::uint32_t>> localChecks; // loop, hash
    std::map<std::uint32_t,std::uint32_t> remoteChecks;
    bool desyncReported=false;
    bool raceRequested=false;
    std::uint32_t lastStatusMs=0;
    std::vector<std::uint8_t> localInfo,peerInfo;
    std::uint32_t raceId=0,lastSetupMs=0;   // host: current race; client: last race taken
    bool setupAcked=true,launchPending=false;
} state;

LogFunction logFunction=nullptr;
void Log(const char* event,const char* detail) { if (logFunction) logFunction(event,detail); }

void Begin(Writer& w,Type type) { w.Bytes("HP2N",4);w.U8(kVersion);w.U8(type);w.U32(state.session); }
void SendTo(const Address* to,const Writer& w) { if (!w.overflow) (void)SocketSend(to,w.data,w.size); state.lastSendMs=NowMs(); }
void SendPeer(const Writer& w) { if (state.havePeer) SendTo(&state.peer,w); }

std::uint32_t DelayFor(std::uint32_t rtt)
{
    // Half the round trip in 1/60 s steps, plus two steps of margin; LAN gives 3.
    return std::clamp<std::uint32_t>((rtt+33u)/34u+2u,3u,15u);
}

void SendInput()
{
    Writer w;Begin(w,Input);
    w.U32(state.remoteComplete);
    const std::uint32_t first=state.peerAck;
    const std::uint32_t end=state.step+state.delay;
    w.U32(first);
    const int countAt=w.size;w.U16(0);
    std::uint32_t count=0;
    for (std::uint32_t s=first;s<end;++s) {
        const auto found=state.local.find(s);
        static const std::vector<std::uint32_t> none;
        const auto& events=found!=state.local.end()?found->second:none;
        if (w.size+1+4*static_cast<int>(events.size())+16*8+8>kMaxPacket) break;
        w.U8(static_cast<std::uint32_t>(events.size()));
        for (const auto e:events) w.U32(e);
        ++count;
    }
    w.data[countAt]=static_cast<std::uint8_t>(count>>8);w.data[countAt+1]=static_cast<std::uint8_t>(count);
    w.U8(static_cast<std::uint32_t>(state.localChecks.size()));
    for (const auto& [loop,hash]:state.localChecks) {w.U32(loop);w.U32(hash);}
    SendPeer(w);
}

void CompareChecks()
{
    if (state.desyncReported) return;
    for (const auto& [loop,hash]:state.localChecks) {
        const auto found=state.remoteChecks.find(loop);
        if (found==state.remoteChecks.end() || found->second==hash) continue;
        char detail[96];
        std::snprintf(detail,sizeof(detail),"loop=%u local=%08x remote=%08x step=%u",loop,hash,found->second,state.step);
        Log("net.desync",detail);state.desyncReported=true;return;
    }
}

void ReceiveInput(Reader& r)
{
    const auto ack=r.U32();
    const auto first=r.U32();
    const auto count=r.U16();
    std::vector<std::vector<std::uint32_t>> steps(count);
    for (auto& events:steps) {
        const auto n=r.U8();
        for (std::uint32_t i=0;i<n;++i) events.push_back(r.U32());
    }
    const auto checks=r.U8();
    for (std::uint32_t i=0;i<checks && !r.bad;++i) {const auto loop=r.U32();state.remoteChecks[loop]=r.U32();}
    if (r.bad) return;
    state.peerAck=std::max(state.peerAck,ack);
    for (std::uint32_t i=0;i<count;++i)
        if (first+i>=state.remoteComplete) state.remote.emplace(first+i,std::move(steps[i]));
    while (state.remote.count(state.remoteComplete)) ++state.remoteComplete;
    // Local steps the other machine has: no longer needed.
    while (!state.local.empty() && state.local.begin()->first<state.peerAck && state.local.begin()->first<state.step)
        state.local.erase(state.local.begin());
    while (state.remoteChecks.size()>32) state.remoteChecks.erase(state.remoteChecks.begin());
    CompareChecks();
}

void Handle(const Address& from,const std::uint8_t* data,int size)
{
    if (size<10 || std::memcmp(data,"HP2N",4)!=0 || data[4]!=kVersion) return;
    Reader r{data+10,size-10};
    const auto type=static_cast<Type>(data[5]);
    const std::uint32_t session=(std::uint32_t(data[6])<<24)|(std::uint32_t(data[7])<<16)|(std::uint32_t(data[8])<<8)|data[9];
    const auto now=NowMs();
    // A client that joined by address learns the session from the host's Welcome.
    if (state.phase==Phase::Joining && type==Welcome && state.havePeer && from.ip==state.peer.ip &&
        from.port==state.peer.port && state.session==0) state.session=session;
    const bool fromPeer=state.havePeer && from.ip==state.peer.ip && from.port==state.peer.port && session==state.session;
    if (fromPeer) state.lastHeardMs=now;
    char detail[128];
    switch (type) {
    case Beacon: {
        if (state.phase!=Phase::Searching) return;
        const auto tag=r.Text(24);const auto name=r.Text(16);
        if (r.bad || tag!=kBuildTag) return;
        auto found=std::find_if(state.games.begin(),state.games.end(),[&](const LobbyGame& g){
            return g.address.ip==from.ip && g.address.port==from.port;});
        if (found==state.games.end()) {
            state.games.push_back({from,name,session,now});
            std::snprintf(detail,sizeof(detail),"host=%s name=%s",FormatAddress(from).c_str(),name.c_str());
            Log("net.found",detail);
        } else {found->name=name;found->session=session;found->seenMs=now;}
        return;
    }
    case JoinRequest: {
        if (state.phase!=Phase::Hosting && state.phase!=Phase::Ready) return;
        const auto tag=r.Text(24);const auto name=r.Text(16);
        // A client that joins by address does not know the session yet: zero.
        if (r.bad || (session!=state.session && session!=0)) return;
        if (tag!=kBuildTag) {
            std::snprintf(detail,sizeof(detail),"from=%s build=%s",FormatAddress(from).c_str(),tag.c_str());
            Log("net.refused",detail);return;
        }
        if (state.havePeer && !fromPeer) return; // two players only
        if (const auto bytes=r.U16();!r.bad && r.at+static_cast<int>(bytes)<=r.size)
            state.peerInfo.assign(r.data+r.at,r.data+r.at+bytes);
        if (!state.havePeer) {
            state.peer=from;state.havePeer=true;state.lastHeardMs=now;state.peerName=name;
            std::snprintf(detail,sizeof(detail),"client=%s name=%s",FormatAddress(from).c_str(),name.c_str());
            Log("net.joined",detail);
        }
        Writer w;Begin(w,Welcome);w.U8(state.delay);w.U16(static_cast<std::uint32_t>(state.setup.size()));
        w.Bytes(state.setup.data(),static_cast<int>(state.setup.size()));SendPeer(w);
        return;
    }
    case Welcome: {
        if (state.phase!=Phase::Joining || !fromPeer) return;
        const auto delay=r.U8();const auto setupSize=r.U16();
        if (r.bad || r.at+static_cast<int>(setupSize)>r.size) return;
        state.delay=delay;state.setup.assign(r.data+r.at,r.data+r.at+setupSize);
        state.phase=Phase::Ready;
        std::snprintf(detail,sizeof(detail),"host=%s delay=%u setup_bytes=%u",FormatAddress(from).c_str(),delay,setupSize);
        Log("net.welcome",detail);
        Writer w;Begin(w,ReadyMessage);SendPeer(w);
        return;
    }
    case ReadyMessage:
        if (!fromPeer) return;
        if (const auto bytes=r.U16();!r.bad && r.at+static_cast<int>(bytes)<=r.size)
            state.peerInfo.assign(r.data+r.at,r.data+r.at+bytes);
        if (!state.peerReady) {state.peerReady=true;Log("net.ready","client has the setup");}
        if (state.phase==Phase::Hosting) state.phase=Phase::Ready;
        return;
    case Ping: {
        if (!fromPeer) return;
        Writer w;Begin(w,Pong);w.U32(r.U32());SendPeer(w);
        return;
    }
    case Pong: {
        if (!fromPeer) return;
        const auto sent=r.U32();
        if (r.bad) return;
        const auto rtt=now-sent;
        state.rttMs=state.rttMs?(state.rttMs*7u+rtt)/8u:rtt;
        // The host decides the delay before the race; the client takes the host's.
        if (state.seat==0 && state.phase!=Phase::Racing) state.delay=DelayFor(state.rttMs);
        return;
    }
    case Input:
        if (fromPeer && state.phase==Phase::Racing) ReceiveInput(r);
        return;
    case RaceSetup: {
        if (!fromPeer || state.seat!=1) return;
        const auto id=r.U32();const auto bytes=r.U16();
        if (r.bad || r.at+static_cast<int>(bytes)>r.size) return;
        if (id!=state.raceId && state.phase==Phase::Ready) {
            state.raceId=id;state.setup.assign(r.data+r.at,r.data+r.at+bytes);state.launchPending=true;
            std::snprintf(detail,sizeof(detail),"race=%u bytes=%u",id,bytes);Log("net.race_setup",detail);
        }
        if (id==state.raceId) {Writer w;Begin(w,RaceAck);w.U32(id);SendPeer(w);}
        return;
    }
    case RaceAck:
        if (fromPeer && state.seat==0 && r.U32()==state.raceId && !r.bad) state.setupAcked=true;
        return;
    case Quit:
        if (!fromPeer) return;
        Log("net.quit","the other machine left");
        if (state.phase==Phase::Racing) state.phase=Phase::Lost;
        else {state.phase=Phase::Idle;state.havePeer=false;}
        return;
    }
}
} // namespace

void SetLog(LogFunction log) { logFunction=log;SetSocketLog(log); }
void Report(const char* event,const char* detail) { Log(event,detail); }

const char* PhaseName(Phase phase)
{
    switch (phase) {
    case Phase::Idle: return "idle";case Phase::Hosting: return "hosting";case Phase::Searching: return "searching";
    case Phase::Joining: return "joining";case Phase::Ready: return "ready";case Phase::Racing: return "racing";
    case Phase::Lost: return "lost";
    }
    return "?";
}

void Host(const std::string& name,const std::vector<std::uint8_t>& setup)
{
    if (!SocketOpen()) return;
    Leave();
    state.phase=Phase::Hosting;state.seat=0;state.name=name;state.setup=setup;
    state.session=((NowMs()*2654435761u)^(static_cast<std::uint32_t>(SocketPort())<<16))|1u;
    Log("net.host",name.c_str());
}

void Search()
{
    if (!SocketOpen()) return;
    Leave();
    state.phase=Phase::Searching;state.games.clear();
}

void Join(const Address& hostAddress,const std::string& name)
{
    if (!SocketOpen()) return;
    const Address host=hostAddress; // may point into the game list that Leave clears
    std::uint32_t session=0;std::string hostName;
    for (const auto& game:state.games)
        if (game.address.ip==host.ip && game.address.port==host.port) {session=game.session;hostName=game.name;}
    Leave();
    state.phase=Phase::Joining;state.seat=1;state.name=name;state.peer=host;state.havePeer=true;state.peerName=hostName;
    state.session=session;state.lastHeardMs=NowMs();
    Log("net.join",FormatAddress(host).c_str());
}

const std::vector<LobbyGame>& Games() { return state.games; }
const std::string& PeerName() { return state.peerName; }

void Leave()
{
    if (state.havePeer) {Writer w;Begin(w,Quit);for (int i=0;i<3;++i) SendPeer(w);}
    auto info=std::move(state.localInfo);
    state=State{};state.localInfo=std::move(info);
}

Phase CurrentPhase() { return state.phase; }
int Seat() { return state.seat; }
const std::vector<std::uint8_t>& Setup() { return state.setup; }
std::uint32_t InputDelay() { return state.delay; }
std::uint32_t RoundTripMs() { return state.rttMs; }
std::uint32_t Step() { return state.step; }
std::uint32_t StallSteps() { return state.stalls; }

void Poll()
{
    if (state.phase==Phase::Idle) return;
    std::uint8_t buffer[2048];Address from{};
    for (int count=0;count<256;++count) {
        const int size=SocketReceive(buffer,sizeof(buffer),from);
        if (size<0) break;
        Handle(from,buffer,size);
    }
    const auto now=NowMs();
    char detail[96];
    switch (state.phase) {
    case Phase::Hosting: case Phase::Ready:
        if (state.seat==0 && now-state.lastLobbyMs>=500u) {
            state.lastLobbyMs=now;
            Writer w;Begin(w,Beacon);w.Text(kBuildTag,24);w.Text(state.name,16);SendTo(nullptr,w);
        }
        if (state.seat==1 && now-state.lastLobbyMs>=250u) {
            state.lastLobbyMs=now;
            Writer w;Begin(w,ReadyMessage);w.U16(static_cast<std::uint32_t>(state.localInfo.size()));
            w.Bytes(state.localInfo.data(),static_cast<int>(state.localInfo.size()));SendPeer(w);
        }
        if (state.seat==0 && !state.setupAcked && now-state.lastSetupMs>=100u) {
            state.lastSetupMs=now;
            Writer w;Begin(w,RaceSetup);w.U32(state.raceId);w.U16(static_cast<std::uint32_t>(state.setup.size()));
            w.Bytes(state.setup.data(),static_cast<int>(state.setup.size()));SendPeer(w);
        }
        break;
    case Phase::Searching:
        state.games.erase(std::remove_if(state.games.begin(),state.games.end(),
            [now](const LobbyGame& g){return now-g.seenMs>kGameExpiryMs;}),state.games.end());
        break;
    case Phase::Joining:
        if (now-state.lastLobbyMs>=250u) {
            state.lastLobbyMs=now;
            Writer w;Begin(w,JoinRequest);w.Text(kBuildTag,24);w.Text(state.name,16);
            w.U16(static_cast<std::uint32_t>(state.localInfo.size()));
            w.Bytes(state.localInfo.data(),static_cast<int>(state.localInfo.size()));SendPeer(w);
        }
        break;
    case Phase::Racing:
        if (now-state.lastStatusMs>=5000u) {
            state.lastStatusMs=now;
            std::snprintf(detail,sizeof(detail),"step=%u remote_complete=%u peer_ack=%u stalls=%u rtt_ms=%u local=%u",
                state.step,state.remoteComplete,state.peerAck,state.stalls,state.rttMs,static_cast<unsigned>(state.local.size()));
            Log("net.status",detail);
        }
        SendInput();
        if (state.seat==0 && !state.setupAcked && now-state.lastSetupMs>=100u) {
            state.lastSetupMs=now;
            Writer w;Begin(w,RaceSetup);w.U32(state.raceId);w.U16(static_cast<std::uint32_t>(state.setup.size()));
            w.Bytes(state.setup.data(),static_cast<int>(state.setup.size()));SendPeer(w);
        }
        break;
    default: break;
    }
    if (state.havePeer && state.phase!=Phase::Lost && now-state.lastPingMs>=250u) {
        state.lastPingMs=now;Writer w;Begin(w,Ping);w.U32(now);SendPeer(w);
    }
    // A join keeps trying until it is answered or cancelled; a known partner times out.
    if (state.havePeer && state.phase!=Phase::Lost && state.phase!=Phase::Idle && state.phase!=Phase::Joining &&
        now-state.lastHeardMs>kLostMs) {
        std::snprintf(detail,sizeof(detail),"phase=%s silent_ms=%u step=%u",PhaseName(state.phase),now-state.lastHeardMs,state.step);
        Log("net.lost",detail);
        if (state.phase==Phase::Racing) state.phase=Phase::Lost;
        else {state.phase=Phase::Idle;state.havePeer=false;}
    }
}

void RequestRace() { if (state.phase==Phase::Ready) state.raceRequested=true; }
bool RaceRequested() { return state.raceRequested && state.phase==Phase::Ready; }

std::uint32_t RaceSeed()
{
    if (!RaceRequested() && !InRace()) return 0;
    std::uint32_t hash=2166136261u;
    for (const auto byte:state.setup) hash=(hash^byte)*16777619u;
    return hash|1u;
}

void BeginRace()
{
    if (state.phase!=Phase::Ready || !state.raceRequested) return;
    state.raceRequested=false;
    state.phase=Phase::Racing;state.step=0;state.local.clear();state.remote.clear();
    state.remoteComplete=0;state.peerAck=0;state.stalls=0;state.localChecks.clear();state.remoteChecks.clear();
    state.desyncReported=false;
    // The first steps have no events from either seat: nobody can have sent them in time.
    for (std::uint32_t s=0;s<state.delay;++s) {state.local[s];state.remote[s];}
    state.remoteComplete=state.delay;
    char detail[64];std::snprintf(detail,sizeof(detail),"seat=%d delay=%u rtt_ms=%u",state.seat,state.delay,state.rttMs);
    Log("net.race",detail);
}

void EndRace()
{
    if (state.phase!=Phase::Racing && state.phase!=Phase::Lost) return;
    char detail[64];std::snprintf(detail,sizeof(detail),"steps=%u stalls=%u",state.step,state.stalls);
    Log("net.race_end",detail);
    // Back to the lobby with the same partner; a lost partner ends the session.
    if (state.phase==Phase::Lost) {state=State{};return;}
    state.phase=Phase::Ready;state.local.clear();state.remote.clear();
}

bool Racing() { return state.phase==Phase::Racing; }

void SetLocalInfo(const std::vector<std::uint8_t>& info) { state.localInfo=info; }
const std::vector<std::uint8_t>& PeerInfo() { return state.peerInfo; }

void SendRaceSetup(const std::vector<std::uint8_t>& setup)
{
    if (state.phase!=Phase::Ready || state.seat!=0) return;
    state.setup=setup;++state.raceId;state.setupAcked=false;state.lastSetupMs=0;
    RequestRace();
}

bool TakeRaceSetup(std::vector<std::uint8_t>& setup)
{
    if (!state.launchPending || state.phase!=Phase::Ready) return false;
    state.launchPending=false;setup=state.setup;
    RequestRace();
    return true;
}
bool InRace() { return state.phase==Phase::Racing || state.phase==Phase::Lost; }

bool StepKnown() { return state.phase!=Phase::Racing || state.step<state.remoteComplete; }

bool StepReady()
{
    if (state.phase!=Phase::Racing) return true;
    if (state.step<state.remoteComplete) return true;
    ++state.stalls;
    return false;
}

void ExchangeStep(std::vector<std::uint32_t>& events)
{
    if (state.phase!=Phase::Racing && state.phase!=Phase::Lost) return;
    const auto seatPort=static_cast<std::uint32_t>(state.seat);
    auto& mine=state.local[state.step+state.delay];
    mine.clear();
    for (const auto e:events) if ((e>>16)==0) mine.push_back((e&0xffffu)|(seatPort<<16));
    std::vector<std::uint32_t> remote;
    if (const auto found=state.remote.find(state.step);found!=state.remote.end()) remote=found->second;
    const auto& own=state.local[state.step];
    events.clear();
    const auto& first=state.seat==0?own:remote;
    const auto& second=state.seat==0?remote:own;
    events.insert(events.end(),first.begin(),first.end());
    events.insert(events.end(),second.begin(),second.end());
    state.remote.erase(state.remote.begin(),state.remote.upper_bound(state.step));
    ++state.step;
    if (state.phase==Phase::Racing) SendInput();
}

void RecordCheck(std::uint32_t loop,std::uint32_t hash)
{
    if (state.phase!=Phase::Racing) return;
    state.localChecks.emplace_back(loop,hash);
    while (state.localChecks.size()>8) state.localChecks.pop_front();
    CompareChecks();
}

} // namespace hp2::net
