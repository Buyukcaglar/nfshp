#pragma once
// Two-player network races: one human per machine, input lockstep (docs/PORTING_PLAN.md, Phase 5).
//
// Every machine simulates the whole race. Each logical step, a machine's own pad events (the
// 19-bit port<<16|code values the joylog and replays record) go to the other machine; a step
// runs only when both seats' events for it are known, and both machines apply them in seat
// order. Local events are scheduled a few steps ahead (the input delay) so that the other
// machine usually has them in time. Nothing else is exchanged during a race except the
// sim.check hashes, which find a desynchronised race.
//
// The transport is one UDP socket (net/socket.cpp): Winsock, BSD sockets, PS3 libnet, Vita SceNet.
#include <cstdint>
#include <string>
#include <vector>

namespace hp2::net {

struct Address { std::uint32_t ip{}; std::uint16_t port{}; }; // host byte order

// UDP datagrams on the first free port of kPort..kPort+kPorts-1 (two copies on one computer).
constexpr std::uint16_t kPort=25330;
constexpr int kPorts=4;
bool SocketOpen();                 // true: ready (later calls return at once)
void SocketClose();
bool SocketSend(const Address* to,const void* data,int size); // to==nullptr: broadcast
int SocketReceive(void* data,int max,Address& from);          // bytes, or -1: nothing waiting
std::uint16_t SocketPort();
// Extra addresses that receive every broadcast ("a.b.c.d,..."): networks that drop broadcasts.
void SetBroadcastPeers(const char* list);
std::string FormatAddress(const Address& address);
using LogFunction=void(*)(const char* event,const char* detail);
void SetSocketLog(LogFunction log); // SetLog sets it too
bool ParseAddress(const char* text,Address& address);

void SetLog(LogFunction log);
void Report(const char* event,const char* detail); // through the SetLog function

enum class Phase { Idle, Hosting, Searching, Joining, Ready, Racing, Lost };
struct LobbyGame { Address address; std::string name; std::uint32_t session{}; std::uint32_t seenMs{}; };

// Lobby. The host announces a game; a client joins it and receives the host's race setup
// (an opaque blob the frontend builds and reads back). Ready: both sides have the setup.
void Host(const std::string& name,const std::vector<std::uint8_t>& setup);
void Search();
void Join(const Address& host,const std::string& name);
const std::vector<LobbyGame>& Games();
const std::string& PeerName();     // the other machine's player name, when known
void Leave();                      // back to Idle, tells the other machine
void Poll();                       // every application tick: receive, resend, time out
Phase CurrentPhase();
int Seat();                        // 0 host, 1 client
const std::vector<std::uint8_t>& Setup();
std::uint32_t InputDelay();        // steps
std::uint32_t RoundTripMs();
const char* PhaseName(Phase phase);
// The client's own part of the race (its car and settings, built by the frontend): sent with
// its join and keepalive messages; the host reads the latest copy.
void SetLocalInfo(const std::vector<std::uint8_t>& info);
const std::vector<std::uint8_t>& PeerInfo();
// Host: the finished race (frontend blob), sent until the client has it; also RequestRace.
void SendRaceSetup(const std::vector<std::uint8_t>& setup);
// Client: a race setup from the host that has not been launched yet (once; RequestRace).
bool TakeRaceSetup(std::vector<std::uint8_t>& setup);

// Race lockstep.
void RequestRace();                // the frontend starts the network race: BeginRace when its world exists
bool RaceRequested();
// Network race: the same nonzero seed on both machines (a hash of the race setup), else 0.
std::uint32_t RaceSeed();
void BeginRace();                  // both machines call this at the same logical point
void EndRace();
bool Racing();                     // lockstep active (Racing, not Lost)
bool InRace();                     // between BeginRace and EndRace (Racing or Lost)
bool StepReady();                  // the next step's events are known for both seats
bool StepKnown();                  // the same, without counting a stall
// The step's local events in (port 0; other local ports are dropped), both seats' events out.
void ExchangeStep(std::vector<std::uint32_t>& events);
void RecordCheck(std::uint32_t loop,std::uint32_t hash);
std::uint32_t Step();
std::uint32_t StallSteps();        // ticks a due step waited for the other machine

} // namespace hp2::net
