#pragma once
// Frontend side of network races (NetPlay.hpp): which race the two machines run.
//
// The host picks the mode, the track and its own car in the normal one-player menus. When a
// client is connected, StartRace turns that race into a two-player race: seat 1 gets the
// client's car (its last single-challenge choice) and its settings. The finished race (every
// RaceParameters field, the drivers, both seats' settings, the gameplay options) goes to the
// client, which starts the same race from its menus. Integers travel big-endian, floats as bits.
#include <cstdint>
#include <vector>

namespace hp2::frontend {
struct FrontendPlayerManager;
struct FrontendRaceSetupBindings;

// Client: its car and settings, for net::SetLocalInfo.
std::vector<std::uint8_t> NetRaceClientInfo(const FrontendPlayerManager& frontend);
// Host, at the start of StartRace: true when this becomes a network race (seat 1 borrowed).
bool NetRaceHostBegin(FrontendPlayerManager& frontend,const FrontendRaceSetupBindings& bindings);
// Host, at the end of StartRace: send the finished race, give seat 1's profile back.
void NetRaceHostSend(FrontendPlayerManager& frontend,const FrontendRaceSetupBindings& bindings);
// Client: start the host's race. False: the setup could not be read.
bool NetRaceClientLaunch(FrontendPlayerManager& frontend,const FrontendRaceSetupBindings& bindings,
    const std::vector<std::uint8_t>& setup);
// Both, when the network race's world is gone: restore what the race borrowed.
void NetRaceEnded(FrontendPlayerManager& frontend);
} // namespace hp2::frontend
