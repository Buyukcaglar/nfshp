// Frontend side of network races (NetRace.hpp).
#include "indep/inc/NetRace.hpp"
#include "indep/inc/NetPlay.hpp"
#include "indep/inc/Fred.hpp"
#include "indep/inc/GameFlow.hpp"
#include "indep/inc/EventTree.hpp"
#include "indep/inc/CarDriver.hpp"
#include "indep/inc/Flags.hpp"
#include "indep/inc/CarInfo.hpp"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>

namespace hp2::frontend {
namespace {
constexpr std::uint32_t kSetupMagic=0x48503252u;  // "HP2R"
constexpr std::uint32_t kClientMagic=0x48503243u; // "HP2C"
constexpr std::int32_t kClientRideType=3;          // the client's single-challenge car

// One description of each record, used to write and to read.
class Archive {
public:
    explicit Archive(std::vector<std::uint8_t>* out):out_(out) {}
    Archive(const std::vector<std::uint8_t>& in):in_(&in) {}
    bool Reading() const { return in_!=nullptr; }
    bool Good() const { return good_ && (!in_ || at_<=in_->size()); }
    bool Finished() const { return Good() && (!in_ || at_==in_->size()); }
    void U32(std::uint32_t& v)
    {
        if (out_) {for (int s=24;s>=0;s-=8) out_->push_back(static_cast<std::uint8_t>(v>>s));return;}
        if (at_+4>in_->size()) {good_=false;v=0;return;}
        v=0;for (int i=0;i<4;++i) v=(v<<8)|(*in_)[at_++];
    }
    void I32(std::int32_t& v) { std::uint32_t u;std::memcpy(&u,&v,4);U32(u);std::memcpy(&v,&u,4); }
    void F32(float& v) { std::uint32_t u;std::memcpy(&u,&v,4);U32(u);std::memcpy(&v,&u,4); }
    void U8(std::uint8_t& v)
    {
        if (out_) {out_->push_back(v);return;}
        if (at_+1>in_->size()) {good_=false;v=0;return;}
        v=(*in_)[at_++];
    }
    void I8(std::int8_t& v) { std::uint8_t u;std::memcpy(&u,&v,1);U8(u);std::memcpy(&v,&u,1); }
    void Chars(char* text,std::size_t capacity)
    {
        std::uint32_t length=0;
        if (out_) while (length+1<capacity && text[length]) ++length;
        U32(length);
        if (Reading() && length>=capacity) {good_=false;return;}
        for (std::uint32_t i=0;i<length;++i) {std::uint8_t c=out_?static_cast<std::uint8_t>(text[i]):0;U8(c);if (Reading()) text[i]=static_cast<char>(c);}
        if (Reading() && good_) text[length]=0;
    }
private:
    std::vector<std::uint8_t>* out_{};
    const std::vector<std::uint8_t>* in_{};
    std::size_t at_=0;
    bool good_=true;
};

void Transfer(Archive& a,CarAppearanceSelection& ride)
{
    a.I32(ride.modelCode);a.I8(ride.skinNumber);a.I8(ride.dashboardTextures);a.U8(ride.variant);a.U8(ride.reserved);
}

void Transfer(Archive& a,PlayerSettings& p)
{
    a.I8(p.alternateCamera);a.I8(p.splitTimeMode);a.I32(p.cameraSpring);a.I32(p.lookback);a.U32(p.hudFlags);
    a.I32(p.hudHotkey);a.I32(p.scoring);a.I8(p.inputProfile);a.U8(p.authoredOption);a.I8(p.initialVehicleMode);
    a.I8(p.gearInputMode);a.I8(p.cameraView);a.U8(p.authoredTimeDisplayOption);
    a.Chars(p.playerName,sizeof(p.playerName));a.I32(p.bestTotalTimeTicks);a.I32(p.bestLapTimeTicks);
}

void Transfer(Archive& a,GlobalDisplaySettings& d)
{
    a.I8(d.leaderboardMode);a.U8(d.authoredOption0);a.U8(d.languageDependentOption);a.I8(d.singleViewTrackMapMode);
    a.I8(d.splitViewTrackMapMode);a.I8(d.pursuitTrackMapMode);a.U8(d.authoredOption6);a.U8(d.authoredOption7);
}

void Transfer(Archive& a,NativeGameplayOptions& g)
{
    std::uint32_t bits=(g.racerNitro?1u:0u)|(g.trafficVehicles?2u:0u)|(g.disableCatchUp?4u:0u)|(g.cockpitView?8u:0u)|
        (g.restoreCutTraffic?16u:0u)|(g.randomNfsEditionOpponents?32u:0u)|(g.strongerOpponents?64u:0u)|
        (g.restoredCarContent?128u:0u);
    a.U32(bits);
    if (a.Reading()) {
        g.racerNitro=bits&1u;g.trafficVehicles=bits&2u;g.disableCatchUp=bits&4u;g.cockpitView=bits&8u;
        g.restoreCutTraffic=bits&16u;g.randomNfsEditionOpponents=bits&32u;g.strongerOpponents=bits&64u;
        g.restoredCarContent=bits&128u;
    }
}

void Transfer(Archive& a,RaceDriverInfo& d)
{
    a.I8(d.eliminated);a.I8(d.driverNumber);a.I32(d.driverClass);Transfer(a,d.appearance);
    a.I8(d.characterIndex);a.I8(d.behaviorProfile);a.I8(d.startingPosition);
}

void Transfer(Archive& a,RaceParameters& r)
{
    a.I32(r.selectedScenario);a.I32(r.reverse);a.I32(r.raceKind);a.I32(r.pointToPoint);a.I32(r.totalLaps);
    a.I32(r.mode);a.I32(r.opponentCount);a.I32(r.specialPursuit);a.I32(r.timeLimitTicks);a.I32(r.relativePaceEnabled);
    a.F32(r.playerPaceContribution[0]);a.F32(r.playerPaceContribution[1]);
    a.F32(r.trafficDensity);a.F32(r.opposingTrafficProbability);
    a.I32(r.fastSpeedTrapSpawns);a.I32(r.resetPursuitTimerAfterPullover);a.I32(r.pulloverLimit);
    a.I32(r.authoredTrackOptionFirst);a.I32(r.authoredTrackOptionSecond);
    a.I32(r.pulloversEnabled);a.I32(r.roadBlocksEnabled);a.I32(r.authoredPursuitOption268);a.I32(r.authoredPursuitOption26C);
    a.I32(r.chopperEnabled);a.I32(r.initialRoadBlockRequests);a.I32(r.initialChopperRequests);a.I32(r.pursuitDifficulty);
    a.I32(r.eventSelected);a.I32(r.policeDriverCount);a.I32(r.opponentVehicleClass);
    a.I32(r.authoredRaceOption4C);a.I32(r.authoredRaceOption40);a.I32(r.authoredRaceOption44);a.I32(r.authoredRaceOption48);
    a.I8(r.playerStartingPositions[0]);a.I8(r.playerStartingPositions[1]);
    a.U32(r.eventRandomSeed);a.Chars(r.eventDescription,sizeof(r.eventDescription));
    a.I32(r.opponentDifficulty);a.I32(r.demoReplay);a.I32(r.authoredRaceOption254);a.I32(r.eventGame);
    a.I32(r.unlockedRewardCarCount);
    a.I32(r.driverCount);
    if (a.Reading() && (r.driverCount<0 || r.driverCount>RACE_DRIVER_LIMIT)) {r.driverCount=0;std::uint32_t bad=0;a.U32(bad);return;}
    for (std::int32_t i=0;i<r.driverCount;++i) Transfer(a,r.drivers[i]);
}

bool Allowed(const FrontendPlayerManager& frontend)
{
    // One race at a time: quick race and the single-race challenge modes (no knockouts,
    // tournaments or campaign events, which carry progress from race to race).
    return frontend.gameType==2 || frontend.gameType==3 || frontend.gameType==6 || frontend.gameType==7;
}

struct Borrowed {
    bool active=false,host=false;
    std::int32_t playerCount=1;
    FrontendRideInfo ride{};
    PlayerSettings settings{};
    NativeGameplayOptions gameplay{};
} borrowed;
} // namespace

std::vector<std::uint8_t> NetRaceClientInfo(const FrontendPlayerManager& frontend)
{
    std::vector<std::uint8_t> out;
    if (!frontend.players[0]) return out;
    Archive a(&out);
    std::uint32_t magic=kClientMagic;a.U32(magic);
    auto ride=frontend.players[0]->selectedRides[kClientRideType].appearance;Transfer(a,ride);
    auto settings=frontend.players[0]->settings;Transfer(a,settings);
    return out;
}

bool NetRaceHostBegin(FrontendPlayerManager& frontend,const FrontendRaceSetupBindings& bindings)
{
    if (net::CurrentPhase()!=net::Phase::Ready || net::Seat()!=0) return false;
    // A host with a joined machine that still races alone says why (net.solo).
    char why[96];
    if (!Allowed(frontend) || !frontend.players[1] || !bindings.parameters) {
        std::snprintf(why,sizeof(why),"game_type=%d second_player=%d (quick race and single challenges only)",
            static_cast<int>(frontend.gameType),frontend.players[1]?1:0);
        net::Report("net.solo",why);return false;
    }
    const auto& info=net::PeerInfo();
    Archive a(info);
    std::uint32_t magic=0;a.U32(magic);
    CarAppearanceSelection ride{};Transfer(a,ride);
    PlayerSettings settings{};Transfer(a,settings);
    if (!a.Finished() || magic!=kClientMagic || !bindings.cars ||
        ride.modelCode<0 || static_cast<std::size_t>(ride.modelCode)>=bindings.cars->Count()) {
        std::snprintf(why,sizeof(why),"client info unreadable: bytes=%u magic=%08x car=%d",
            static_cast<unsigned>(info.size()),static_cast<unsigned>(magic),static_cast<int>(ride.modelCode));
        net::Report("net.solo",why);return false;
    }
    auto& seat=*frontend.players[1];
    borrowed=Borrowed{};borrowed.active=true;borrowed.host=true;borrowed.playerCount=frontend.playerCount;
    borrowed.ride=seat.selectedRides[static_cast<std::size_t>(frontend.gameType)];borrowed.settings=seat.settings;
    seat.selectedRides[static_cast<std::size_t>(frontend.gameType)].appearance=ride;seat.settings=settings;
    auto& race=*bindings.parameters;
    frontend.playerCount=2;race.mode=2;
    if (race.opponentCount>6) race.opponentCount=6;
    race.playerStartingPositions[0]=static_cast<std::int8_t>(race.opponentCount+1);
    race.playerStartingPositions[1]=static_cast<std::int8_t>(race.opponentCount+2);
    return true;
}

void NetRaceHostSend(FrontendPlayerManager& frontend,const FrontendRaceSetupBindings& bindings)
{
    if (!borrowed.active || !borrowed.host) return;
    std::vector<std::uint8_t> out;
    Archive a(&out);
    std::uint32_t magic=kSetupMagic;a.U32(magic);
    a.I32(frontend.gameType);
    auto gameplay=applicationNativeGameplay;Transfer(a,gameplay);
    Transfer(a,*bindings.parameters);
    Transfer(a,bindings.runtimeSettings->players[0]);Transfer(a,bindings.runtimeSettings->players[1]);
    Transfer(a,bindings.runtimeSettings->display);
    net::SendRaceSetup(out);
    // The race has copied seat 1's car and settings; the host's second profile gets its own back.
    auto& seat=*frontend.players[1];
    seat.selectedRides[static_cast<std::size_t>(frontend.gameType)]=borrowed.ride;seat.settings=borrowed.settings;
}

bool NetRaceClientLaunch(FrontendPlayerManager& frontend,const FrontendRaceSetupBindings& bindings,
    const std::vector<std::uint8_t>& setup)
{
    if (!bindings.parameters || !bindings.parameters->drivers || !bindings.runtimeSettings || !bindings.flow ||
        !bindings.characters || !bindings.currentEvent) return false;
    auto race=*bindings.parameters;
    std::array<RaceDriverInfo,RACE_DRIVER_LIMIT> drivers{};
    race.drivers=drivers.data();
    RaceRuntimeSettings runtime=*bindings.runtimeSettings;
    NativeGameplayOptions gameplay{};
    std::int32_t gameType=0;
    Archive a(setup);
    std::uint32_t magic=0;a.U32(magic);
    a.I32(gameType);Transfer(a,gameplay);Transfer(a,race);
    Transfer(a,runtime.players[0]);Transfer(a,runtime.players[1]);Transfer(a,runtime.display);
    if (!a.Finished() || magic!=kSetupMagic || race.mode!=2) return false;
    for (std::int32_t i=0;i<race.driverCount;++i)
        drivers[static_cast<std::size_t>(i)].character=drivers[static_cast<std::size_t>(i)].characterIndex!=-1 ?
            carDriverCharacterAt(bindings.characters,drivers[static_cast<std::size_t>(i)].characterIndex):nullptr;
    borrowed=Borrowed{};borrowed.active=true;borrowed.host=false;
    borrowed.playerCount=frontend.playerCount;borrowed.gameplay=applicationNativeGameplay;
    // Commit into the same owners the game holds pointers to.
    auto* liveDrivers=bindings.parameters->drivers;auto* liveRuntime=bindings.parameters->runtimeSettings;
    std::copy(drivers.begin(),drivers.end(),liveDrivers);
    *bindings.runtimeSettings=runtime;
    race.drivers=liveDrivers;race.runtimeSettings=liveRuntime;
    *bindings.parameters=race;
    applicationNativeGameplay=gameplay;
    frontend.gameType=gameType;frontend.playerCount=2;
    bindings.currentEvent->playerCount=2;
    ChangeGameFlow(*bindings.flow,bindings.flow->currentState==3 ? 2 : 4,0);
    frontend.raceAborted=0;
    return true;
}

void NetRaceEnded(FrontendPlayerManager& frontend)
{
    if (!borrowed.active) return;
    frontend.playerCount=borrowed.playerCount;
    if (!borrowed.host) applicationNativeGameplay=borrowed.gameplay;
    borrowed=Borrowed{};
}
} // namespace hp2::frontend
