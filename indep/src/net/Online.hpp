#pragma once
// Online play through the nfs3.xyz lobby (wss://nfs3.xyz/net), the NFS3 port's design
// (src/online/online.c): one WebSocket puts this machine in a room and relays binary packets
// between the room's members. Network races ride on it unchanged: while online, the datagrams of
// NetPlay.hpp go through the relay (socket.cpp) instead of UDP. A member's 6-byte room id is its
// Address (ip = first 4 bytes, port = last 2); a broadcast goes to every member of the room.
//
// Rooms admit only members of the same build tag, so players of this port meet each other.
#include "indep/inc/NetPlay.hpp"
#include <string>

namespace hp2::net {
struct OnlineSettings {
    std::string room="auto";        // auto: this port's shared room (opened when nobody has it); or a room code
    std::string name;               // shown in the lobby (default "<platform> player")
    std::string password;           // for a locked room
    std::string server="nfs3.xyz";
};
void OnlineStart(const OnlineSettings& settings); // connects in the background (Poll drives it)
void OnlineStop();                  // leaves the lobby: network races go back to the local network
bool OnlineActive();                // started: the relay replaces UDP, even while connecting
bool OnlineUp();                    // in a room now
int OnlineMembers();                // other members of the room
bool OnlineConnecting();            // started and not in a room yet
void OnlinePump();                  // keep the link going (SocketReceive calls it)
bool OnlineSend(const Address* to,const void* data,int size); // to==nullptr: every member
int OnlineReceive(void* data,int max,Address& from);          // bytes, or -1: nothing waiting
} // namespace hp2::net
