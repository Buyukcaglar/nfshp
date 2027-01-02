#include <exception>
#include "Flags.hpp"
#include "bware/inc/bWare.hpp"
#include "DemoDisc.hpp"
#include "bware/inc/bMath.hpp"
#include "bware/inc/bWare.hpp"
#include "bware/inc/bChunk.hpp"
#include "bware/inc/bFile.hpp"
#include "indep/inc/AcidFX.hpp"
#include "indep/inc/CarInfo.hpp"
#include "indep/inc/CameraCoordinator.hpp"
#include "indep/inc/Ecstasy.hpp"
#include "indep/inc/eEnvMap.hpp"
#include "indep/inc/FlailerDB.hpp"
#include "indep/inc/FMenus.hpp"
#include "indep/inc/GameFlow.hpp"
#include "indep/inc/World.hpp"
#include "bware/inc/bWare.hpp"
#include <fstream>
#include <stdexcept>
#include <string>
#include "indep/inc/Fred.hpp"
#include "FMenus.hpp"
#include "indep/inc/Language.hpp"
#include "indep/inc/DemoModeReplay.hpp"
#include "indep/inc/CarLoader.hpp"
#include "indep/inc/RealDriver.hpp"
#include "indep/inc/AICarController.hpp"
#include "indep/inc/CarMover.hpp"
#include "indep/inc/MellowMover.hpp"
#include "indep/inc/TrafficDriver.hpp"
#include "indep/inc/AIPlan.hpp"
#include "indep/inc/Player.hpp"
#include "indep/inc/Collision.hpp"
#include "indep/inc/Smokeable.hpp"
#include "indep/inc/Sound3dSample.hpp"
#include "indep/inc/SpeechNoise.hpp"
#include "indep/inc/WeatherMan.hpp"
#include "indep/inc/EasterEggs.hpp"

#include "indep/inc/eMath.hpp"
#include "indep/src/MoviePlayer/MV3Codec.h"
#include "indep/src/speech/mgr.hpp"
#include "bsound/include/bSound.h"
#include "bsound/include/bJukebox.h"
#include "indep/inc/CameraMover.hpp"
#include "indep/inc/CarDriver.hpp"
#include "indep/inc/AnimatedDriver.hpp"
#include <array>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <thread>
#include "indep/inc/NativeProfile.hpp"
#include "indep/inc/NetPlay.hpp"
#include "indep/src/net/Online.hpp"
#include "indep/inc/NetRace.hpp"
#include "indep/inc/NativePerfTrace.hpp"
#include "indep/inc/FrameRetireBarrier.hpp"

// Native terminal lifetime API in the proven weatherman.cpp definition path.
// WeatherMan.hpp retains its inherited scope; no new header identity is claimed.
extern "C" WeatherManResult weatherManUnbindClock(const GameTime* clock);
namespace hp2 { void InitDisplaySystem(const GameResources& files,GameTime& clock); }

ApplicationBootState applicationBootState={-1};
ApplicationFrameTiming applicationFrameTiming{};
float applicationPreviousCpuFrameRate=0.0f;
float applicationPreviousGpuFrameRate=0.0f;
bool applicationGpuTimingAvailable=false;

// PAL12EE30..12EE94; same process vector RNG. vectorRandomSeed performs
// its actual initial bound1 draw; assigning a seed directly would differ.
void applicationSeedRandomNumber(ReplayIntegerLog& log)
{
    if (!log.clock || (log.replaying && !log.stream))
        throw std::invalid_argument("Application seed has no canonical clock/Joylog binding");
    uint32_t seed;
    if (log.replaying)seed=replayIntegerLogRead(&log,32,0);
    else {
        seed=hp2NativeTickerSource()+UINT32_C(0x12345678);
        replayIntegerLogWrite(&log,seed,32,0);
    }
    (void)vectorRandomSeed(seed,&vectorDefaultRandomState);
}

// PAL12EDA0..12EE2C. The PC file adapter accepts a readable track override and
// read-only legacy config.bin. Its one selected word and Joylog order are
// unchanged; malformed input fails before the original cell is published.
void applicationLoadConfig(const std::filesystem::path& filename,ReplayIntegerLog& log)
{
    if (!log.clock || (log.replaying && !log.stream))
        throw std::invalid_argument("Application config has no canonical clock/Joylog binding");
    if (log.replaying) {
        applicationBootState.trackSelectedInConfigFile=static_cast<int32_t>(replayIntegerLogRead(&log,32,0));
        return;
    }
    const auto selected=hp2::loadNativeTrackConfiguration(filename);
    applicationBootState.trackSelectedInConfigFile=selected;
    replayIntegerLogWrite(&log,static_cast<uint32_t>(selected),32,0);
}

// Complete PAL12F190..12F374. The total checksum word is consumed without a
// comparison in the release. Every sixteenth call additionally compares the
// five components; bBreak is adapted to a descriptive native failure.
void applicationVerifyJoylogChecksum(ApplicationChecksumState& state,ReplayIntegerLog& log,
    WorldSimulation* simulation,const hp2::frontend::FlailerScreenList* screens,
    const hp2::frontend::ApplicationFrontendFlow& flow)
{
    hp2::Require(log.clock,"Application checksum has no canonical game clock");
    uint16_t world=0,screen=0;
    if (simulation) {
        hp2::Require(simulation->world && simulation->replay && simulation->clock==log.clock,
            "Application checksum world has no canonical clock/replay bindings");
        world=worldCalculateDebugChecksum(simulation->world,static_cast<uint32_t>(log.clock->worldTimer),
            simulation->replay->checksumContribution);
    }
    if (screens && screens->active) {
        hp2::Require(screens->active->screen,"Active source screen node has no first screen");
        screen=static_cast<uint16_t>(screens->active->screen->screenId);
    }
    const uint16_t random=static_cast<uint16_t>(vectorDefaultRandomState);
    const uint16_t loop=static_cast<uint16_t>(log.clock->realLoopCounter);
    const uint16_t flowState=static_cast<uint16_t>(flow.currentState);
    const uint16_t total=static_cast<uint16_t>(world+loop+random+screen+flowState);
    if (log.replaying)(void)replayIntegerLogRead(&log,16,3);
    else replayIntegerLogWrite(&log,total,16,3);
    if ((state.calls++&15u)!=0)return;
    const uint16_t components[]={world,screen,random,flowState,loop};
    // Source re-reads the live replaying flag here: consuming the total may
    // have closed the stream at its end. Do not retain a stale mode snapshot.
    if (log.replaying) {
        unsigned differences=0;
        for (const auto value:components)
            differences+=value!=replayIntegerLogRead(&log,16,3);
        if (differences)throw std::runtime_error("Original application Joylog checksum mismatch");
    } else {
        for (const auto value:components)replayIntegerLogWrite(&log,value,16,3);
    }
}

namespace hp2 {

struct ApplicationResourceRuntime::Storage {
    FileIoRuntime io;
    QueuedFileService queued;
    struct AnimationRoot {
        CarReplayAnimationRegistry registry{};
        AnimationRoot() {carReplayAnimationRegistryInitialize(&registry);}
    } animations;
    EditorMarkerResources models{};
    std::unique_ptr<CarViewCameraResources,decltype(&carViewCameraResourcesDispose)> cameras;
    AcidFXRuntime fx;
    ChopperEffectData effectsRoot;
    frontend::FlailerResources flailer;
    ResourceRegistry registry;
    ResourceGlobalBindings global;
    ResourceLoader loader;
    const DemoDiscManager* demo=nullptr;

    Storage(const GameResources& files,const CarCinematicServices& views,ReplayIntegerLog& log,CarInfoAvailability availability)
        :queued(files,io,log),cameras(carViewCameraResourcesCreate(),carViewCameraResourcesDispose),fx(views),
         effectsRoot(std::vector<std::uint8_t>{}),flailer(models),
         registry(models,animations.registry,effectsRoot,flailer),global{fx,availability},loader(files,registry,queued)
    {
        if (!cameras)throw std::bad_alloc();
        Require(availability==CarInfoAvailability::FullGame || availability==CarInfoAvailability::DemoDisc,
            "Application resources require an actual content-policy owner");
    }
};

ApplicationResourceRuntime::ApplicationResourceRuntime(const GameResources& files,
    const CarCinematicServices& cameras,ReplayIntegerLog& log,CarInfoAvailability availability)
    :storage_(std::make_unique<Storage>(files,cameras,log,availability)) {}

ApplicationResourceRuntime::ApplicationResourceRuntime(const GameResources& files,
    const CarCinematicServices& cameras,ReplayIntegerLog& log,const DemoDiscManager& demo)
    :ApplicationResourceRuntime(files,cameras,log,demo.Availability())
{
    storage_->demo=&demo;
}

ApplicationResourceRuntime::~ApplicationResourceRuntime()=default;
ResourceRegistry& ApplicationResourceRuntime::Registry() noexcept {return storage_->registry;}
ResourceLoader& ApplicationResourceRuntime::Loader() noexcept {return storage_->loader;}
QueuedFileService& ApplicationResourceRuntime::QueuedFiles() noexcept {return storage_->queued;}
FileIoRuntime& ApplicationResourceRuntime::FileIo() noexcept {return storage_->io;}
AcidFXRuntime& ApplicationResourceRuntime::FX() noexcept {return storage_->fx;}
CarViewCameraResources& ApplicationResourceRuntime::CameraResources() noexcept {return *storage_->cameras;}
ResourceFileBindings ApplicationResourceRuntime::GlobalFileBindings() const
{
    if (storage_->demo)storage_->global.availability=storage_->demo->Availability();
    ResourceFileBindings bindings;
    bindings.kind=ResourceFileKind::Global;bindings.global=&storage_->global;
    return bindings;
}

} // namespace hp2

namespace hp2 {
namespace {
// The released process owns one input service. This C-ABI trampoline keeps
// a lifetime borrow only; no second controller packet or game state exists.
NativeApplicationHost* applicationHost{};
int32_t ReadApplicationInput(int32_t port,JoystickControls* destination)
{
    Require(applicationHost,"Physical input outside application lifetime");
    Require(destination,"Physical input has no native destination");
    return applicationHost->ReadInput(port,*destination);
}
void RequireAudio(WorldAudioResult result,const char* operation,const bSound* sound=nullptr)
{
    if(result==WORLD_AUDIO_OK)return;
    auto message=std::string(operation)+" failed, audio result="+std::to_string(static_cast<int>(result));
    if(sound) {
        const auto cause=sound->FailureDescription();
        if(!cause.empty())message+="; "+cause;
    }
    throw std::runtime_error(message);
}
}

struct ApplicationRuntime::Storage {
    platform::NativeDurationStatistics sourceUpdateTiming,presentationTiming;
    double deferredPresentationCpuMilliseconds{},deferredCaptureMilliseconds{},deferredSealMilliseconds{};
    bool pendingFrameResources{};
    std::uint64_t deferredLogicalUpdates{},deferredSceneCaptures{};
    NativeFrameTiming frameTiming;
    NativeSimulationClock simulationClock;
    bool pendingClockAdvance{},pendingLegacyRealClock{},sourceJoylogTiming{};
    // The submitted frame may still be read by the host's renderer (SubmitRetiresLater).
    bool retirePending{};
    // The texture animation step held back while the renderer reads the frame (the step's
    // animated views are what the frame borrows); applied as the frame settles, with the clock
    // values of the step that scheduled it. Nothing in the logical step reads these views.
    bool deferredAnimations{};
    std::int32_t deferredAnimationWorldFrames{},deferredAnimationRealFrames{};
    std::uint32_t scheduledStepQuanta{60};
    bool longSteps{}; // the last step could take several 1/60 s (MaximumStepIntervals)
    float replayStepSeconds{1.0f/60.0f};
    std::uint64_t presentationTimingEpoch{};
    bool frameTimingStarted{};
    std::chrono::steady_clock::time_point renderTimingWindowStart{std::chrono::steady_clock::now()};
    std::uint64_t renderTimedFrames{},gpuTimedFrames{},lastCompletedGpuFrame{};
    double renderUpdateMs{},renderCaptureMs{},renderSealMs{},renderGatherMs{},renderFenceMs{},renderSubmitMs{},renderPresentMs{},renderGpuMs{};
    std::uint64_t renderLogicalUpdates{},renderSceneCaptures{},renderPreparedFrames{};
    GameResources& files;NativeApplicationHost& host;
    std::filesystem::path profileDirectory,legacyProfileDirectory;
    GameTime clock{};ReplayIntegerLog joylog{};ApplicationChecksumState checksum{};
    std::int32_t lastSimCheckLoop{-1}; // sim.check: the last world loop logged
    std::uint32_t lastPreRaceKey{0xffffffffu}; // camera.prerace: the last cut logged
    std::size_t netInfoBytes=~std::size_t{0}; // last net.client_info size
    bool netAutoJoin{};                // HP2_NET=join: join the first game found
    std::uint32_t netInfoTicks{};      // client: refresh its car/settings for the host
    NativeRefreshClock videoBlanks;
    DemoDiscManager& demo{TheDemoDiscManager};
    CarCinematicServices cameras{};
    std::array<CarCinematicView,4> views{};
    std::array<EcstasyRenderTarget,15> targets{};
    std::unique_ptr<EnvironmentMap> environmentMap;
    std::unique_ptr<ApplicationResourceRuntime> resources;
    ResourceFile* global{};
    std::unique_ptr<frontend::TrackInfoResources> tracks;
    frontend::LanguageManager language;
    frontend::FrontendPlayerManager profilesOwner;
    // Immutable launch preference wins over an older asynchronously loaded
    // profile's PC display extension. FRED remains the live display owner.
    std::optional<frontend::NativeDisplaySettings> launchDisplay;
    std::array<frontend::FrontendPlayerInfo,2> profiles{};
    std::unique_ptr<frontend::HighScoreTable> highScores;
    RaceParameters parameters{};RaceRuntimeSettings runtime{};
    std::array<RaceDriverInfo,RACE_DRIVER_LIMIT> drivers{};
    frontend::RaceEvent event;
    frontend::DemoModeReplay demoReplay;
    frontend::ApplicationFrontendFlow flow;
    frontend::FrontendRaceSetupBindings setup{};
    std::unique_ptr<TexturePack> dynamicTextures,hudTextures,carTextures,additionalCarTextures;
    std::unique_ptr<LightMaterialResources> additionalCarMaterials;
    std::unique_ptr<TrackRouteEditorResources> additionalPaintGeometry;
    CarTextureNamingPolicy carNaming;PositionMarkerRegistry positionMarkers{};
    GameInputRouter input{};std::array<GameInputRegistration,256> registrations{};
    std::array<std::uint8_t,2> netLocalPadTypes{{255,255}}; // pad types outside a network race (BeginRace)
    JoystickSystem samples{};RealDriverTuning driverTuning{};
    WorldAudioRequestQueue audioQueue{};std::array<WorldAudioRequest,4096> audioRequests{};
    bSound sound;CarSoundBindings soundBindings{};
    frontend::SoundVolumeSettings volumes;
    frontend::FlailerSoundClock soundClock{0,4000.0f};frontend::FlailerSoundState uiSound;
    WorldAudioMessages speechMessages{};WorldStreamAudio speechStream{};
    Sound3dSampleRegistry positionalSamples;WorldImpactAudio impactAudio{};WorldAudioEffects impactEffects{};
    frontend::FlailerUiState ui;frontend::FlailerRenderManager renderer;
    frontend::FlailerScreenList screens;
    std::unique_ptr<frontend::FlailerHelpMenu> help;
    std::unique_ptr<frontend::FlailerGlobalBackgroundAnimation> background;
    std::array<std::unique_ptr<frontend::FlailerPopup>,2> popups;
    std::unique_ptr<frontend::FlailerLoadingScreenAnimation> loadingAnimation;
    std::vector<std::unique_ptr<frontend::FlailerScreenStorage>> screenStorage;
    FlailerFrontendInput frontendInput{};frontend::FrontendDemoMode demoMode;
    frontend::MainMenuScreenServices menus{};frontend::FrontendStartupServices startup{};
    frontend::SelectCarScreenServices carSelection{};frontend::SelectTrackScreenServices trackSelection{};frontend::FrontendFrame frontendFrame;
    std::unique_ptr<movie::MoviePlayer> movie;
    std::unique_ptr<frontend::GameFlowFrontendResources> frontendPhase;
    std::unique_ptr<frontend::GameFlowTrackResources> trackPhase;
    std::unique_ptr<frontend::MemcardScreens> memcards;
    frontend::GameFlowBindings flowBindings{};
    std::unique_ptr<EcstasyFrame> frame{std::make_unique<EcstasyFrame>()};
    int32_t skipStartSequence{},alternateSkin{};
    // PAL1BE910 requests the same bStartGlare consumed by StuffSunGlare.
    // The application's Sun owner retains its original textures and clock.
    int32_t impactPresentationMode{1};
    size_t replayAvailableBytes{};
    bool initialized{},inputBound{},audioBound{},audioOpened{},speechBound{},menusBound{},mainMenuBound{},languageInitialized{};
    bool speechNoiseBound{},soundScapeBound{},jukeboxBound{};
    bool shutdownStarted{},shutdownComplete{};
    // Extra presentations may borrow the backend's immutable prepared scene
    // only while every source input remains unchanged. Logical state changes,
    // resource publication and independently updated overlays invalidate it.
    bool preparedSceneValid{},preparedShowFrameRate{},preparedDebugCaptionPresent{};
    GameSession* preparedSession{};
    std::uint64_t preparedResourceRevision{};
    std::array<char,48> preparedFrameRateCaption{};
    std::string preparedDebugCaption;
    std::exception_ptr shutdownFailure;
    void RecordCleanupFailure(const char* operation,std::exception_ptr failure) noexcept
    {
        if(!failure)return;
        if(!shutdownFailure)shutdownFailure=failure;
        char detail[768]{};
        try {std::rethrow_exception(failure);}
        catch(const std::exception& error) {
            std::snprintf(detail,sizeof(detail),"%s: %s",operation,error.what());
        } catch(...) {
            std::snprintf(detail,sizeof(detail),"%s: non-standard exception",operation);
        }
        host.RecordSessionEvent("shutdown.failure",detail);
    }
    template<class F> void Retire(const char* operation,F&& action) noexcept
    {
        try {action();}catch(...) {RecordCleanupFailure(operation,std::current_exception());}
    }
    template<class F> void RetireAudio(const char* operation,F&& action) noexcept
    {
        Retire(operation,[&] {
            auto result=action();
            for(unsigned retry=0;result==WORLD_AUDIO_CAPACITY && retry<4;++retry) {
                RequireAudio(sound.CancelDeviceRequestsAfterClose(),"Terminal audio cancellation",&sound);
                result=action();
            }
            RequireAudio(result,operation,&sound);
        });
    }
    template<class F> void RetireSpeech(const char* operation,F&& action) noexcept
    {
        Retire(operation,[&] {
            auto result=action();
            for(unsigned retry=0;(result==WORLD_STREAM_AUDIO_BUSY || result==WORLD_STREAM_AUDIO_CAPACITY) && retry<4;++retry) {
                RequireAudio(sound.CancelDeviceRequestsAfterClose(),"Terminal speech cancellation",&sound);
                result=action();
            }
            Require(result==WORLD_STREAM_AUDIO_OK,operation);
        });
    }
    std::array<int32_t,7> journalState{{INT32_MIN,INT32_MIN,INT32_MIN,INT32_MIN,INT32_MIN,INT32_MIN,INT32_MIN}};
    uint32_t journalSummaryTicks{};
    std::uint32_t perfRaceEpoch{}; // trace identity only; never part of simulation/replay state
    void RecordLifecycle(WorldSimulation* simulation,GameSession* session)
    {
        const auto* first=parameters.drivers && parameters.driverCount>0?parameters.drivers:nullptr;
        const auto* active=screens.active?screens.active->screen:nullptr;
        const std::array<int32_t,7> state{{active?active->screenId:-1,session?session->state:-1,
            parameters.selectedScenario,parameters.mode,parameters.driverCount,
            first?first->appearance.modelCode:-1,first?first->appearance.skinNumber:-1}};
        char detail[640]{};
        if(state!=journalState) {
            journalState=state;
            std::snprintf(detail,sizeof(detail),"screen=%08x race_state=%d scenario=%d mode=%d drivers=%d player_model=%d skin=%d demo=%d loop=%d",
                static_cast<unsigned>(state[0]),state[1],state[2],state[3],state[4],state[5],state[6],demoReplay.active,
                clock.worldLoopCounter);
            host.RecordSessionEvent("application.state",detail);
        }
        const auto ticks=static_cast<uint32_t>(clock.realTimer);
        if(!simulation || !simulation->world || ticks-journalSummaryTicks<20000u)return;
        journalSummaryTicks=ticks;
        const auto& world=*simulation->world;const auto* car=world.totalCars>0?world.carTable[0]:nullptr;
        const auto* movement=car?static_cast<const CarMovement*>(car->movement):nullptr;
        const auto* vehicle=movement?movement->bindings.state:nullptr;
        const auto* replay=simulation->replay?simulation->replay->manager:nullptr;
        const auto* driver=car?static_cast<const CarDriver*>(car->controller):nullptr;
        std::snprintf(detail,sizeof(detail),"world_loop=%d timer=%d scenario=%d cars=%d player_model=%d mover=%d driver=%d "
            "position=(%.3f,%.3f,%.3f) speed=%.3f restoring=%d recording=%d exhausted=%d desynchronized=%d "
            "source_sync_policy=%d source_samples=%u source_mismatches=%u first_source_mismatch_loop=%d "
            "application_fps=%.2f frame_ms=%.3f cpu_ms=%.3f gpu_ms=%.3f gpu_available=%d "
            "catch_up=%d disable_catch_up_pref=%d opponent_difficulty=%d stronger_opponents=%d",
            clock.worldLoopCounter,clock.worldTimer,parameters.selectedScenario,world.totalCars,state[5],movement?movement->mode:-1,
            driver?static_cast<int>(driver->kind):-1,static_cast<double>(car?car->position[0]:0.0f),static_cast<double>(car?car->position[1]:0.0f),
            static_cast<double>(car?car->position[2]:0.0f),static_cast<double>(vehicle?vehicle->speed:0.0f),
            replay?replay->restoring:0,replay?replay->recording:0,replay?replay->exhausted:0,replay?replay->desynchronized:0,
            replay?static_cast<int>(replay->synchronizationPolicy):0,
            static_cast<unsigned>(replay?replay->sourceReferenceSamples:0),
            static_cast<unsigned>(replay?replay->sourceReferenceMismatchCount:0),
            replay?replay->firstSourceReferenceMismatchLoop:-1,
            applicationFrameTiming.framesPerSecond,applicationFrameTiming.frameMilliseconds,
            applicationFrameTiming.cpuMilliseconds,applicationFrameTiming.gpuMilliseconds,
            applicationFrameTiming.gpuTimeAvailable?1:0,parameters.relativePaceEnabled,
            applicationNativeGameplay.disableCatchUp?1:0,parameters.opponentDifficulty,
            applicationNativeGameplay.strongerOpponents?1:0);
        if(demoReplay.active)demoReplay.RecordSessionEvent("demo.status",nullptr,detail);
        else host.RecordSessionEvent("gameplay.status",detail);
        if(const auto* players=trackPhase->Players();players && players->count>1)
            for(int32_t i=0;i<players->count;++i)if(const auto* player=players->players[i]) {
                const auto* own=player->car?player->car->bindings.state:nullptr;
                std::snprintf(detail,sizeof(detail),"player=%d port=%d speed=%.1f input_mode=%d finished=%d race_state=%d",
                    player->movement.seat+1,player->movement.controllerPort,static_cast<double>(own?own->speed:0.0f),
                    player->inputMode,player->drivingLocked,session?session->state:-1);
                host.RecordSessionEvent("gameplay.player",detail);
            }
        {
            // Diagnostics: per collision step since the last record (shapes in the space,
            // active ones, searched ones, captured participants, pairs before and after the
            // obsolete ones go, contact responses, live impacts).
            CollisionStepCounters counters{};
            collisionTakeStepCounters(&counters);
            if(counters.steps) {
                const auto per=[&](uint64_t value) {return static_cast<double>(value)/static_cast<double>(counters.steps);};
                std::snprintf(detail,sizeof(detail),"world_loop=%d steps=%llu shapes=%.1f active=%.1f dirty=%.1f "
                    "captured=%.1f objects=%.1f simulating=%.2f split=%.2f modes=%.1f/%.1f/%.1f/%.1f/%.1f/%.1f/%.1f/%.1f "
                    "pairs_before=%.1f pairs=%.1f responses=%.2f impacts=%.1f",
                    clock.worldLoopCounter,static_cast<unsigned long long>(counters.steps),per(counters.shapes),
                    per(counters.activeShapes),per(counters.dirtyShapes),per(counters.captured),per(counters.capturedObjects),
                    per(counters.simulatingObjects),per(counters.splitCaptures),
                    per(counters.carModes[0]),per(counters.carModes[1]),per(counters.carModes[2]),per(counters.carModes[3]),
                    per(counters.carModes[4]),per(counters.carModes[5]),per(counters.carModes[6]),per(counters.carModes[7]),
                    per(counters.pairsBefore),per(counters.pairs),per(counters.iterations),per(counters.impacts));
                host.RecordSessionEvent("gameplay.collision",detail);
            }
        }
        if(!demoReplay.active) {
            // One periodic record from the actual World/Car/Driver owners.
            // Runtime evidence separates a wrong Catch Up preference from an
            // excessive road-speed target or physical performance multiplier.
            std::int32_t opponents=0,fullThrottleTransitions=0,fastestIndex=-1;
            float fastestSpeed=-1.0f,fastestTarget=0.0f,fastestScale=1.0f;
            float fastestLimit=0.0f,playerSpeed=0.0f;
            std::int32_t fastestMode=-1,fastestDelay=0;
            for(std::int32_t index=0;index<world.totalCars;++index) {
                auto* candidate=world.carTable[index];
                if(!candidate)continue;
                const auto* candidateMovement=candidate->Movement();
                if(!candidateMovement || !candidateMovement->bindings.state)continue;
                if(candidateMovement->bindings.player) {
                    playerSpeed=std::max(playerSpeed,candidateMovement->bindings.state->speed);
                    continue;
                }
                const auto* candidateDriver=candidate->Driver();
                if(!candidateDriver || candidateDriver->kind!=CAR_DRIVER_AI || !candidateDriver->owner.ai)continue;
                ++opponents;
                const auto& opponentAI=candidateDriver->owner.ai->base;
                const float target=candidateDriver->owner.ai->input.targetSpeed;
                if(target>=99999.0f)++fullThrottleTransitions;
                const float speed=candidateMovement->bindings.state->speed;
                if(speed>fastestSpeed) {
                    fastestSpeed=speed;fastestTarget=target;
                    fastestScale=candidateMovement->bindings.state->performanceScale;
                    fastestLimit=candidateMovement->bindings.info ?
                        candidateMovement->bindings.info->forwardSpeedLimit:0.0f;
                    fastestMode=candidateMovement->mode;
                    fastestDelay=opponentAI.connectionDelayTicks;fastestIndex=index;
                }
            }
            std::snprintf(detail,sizeof(detail),
                "world_loop=%d catch_up=%d disabled=%d opponents=%d player_kmh=%.1f "
                "fastest_slot=%d fastest_kmh=%.1f fastest_target_mps=%.2f "
                "fastest_perf=%.4f fastest_limit_mph=%.1f fastest_mover=%d "
                "fastest_connection_ticks=%d unbounded_targets=%d",
                clock.worldLoopCounter,parameters.relativePaceEnabled,
                applicationNativeGameplay.disableCatchUp?1:0,opponents,
                static_cast<double>(playerSpeed*3.6f),fastestIndex,
                static_cast<double>(std::max(0.0f,fastestSpeed)*3.6f),
                static_cast<double>(fastestTarget),static_cast<double>(fastestScale),
                static_cast<double>(fastestLimit),fastestMode,fastestDelay,fullThrottleTransitions);
            host.RecordSessionEvent("gameplay.ai_pacing",detail);
            // All race opponents, not only whichever car happens to be
            // fastest at this sample. A mode transition can otherwise
            // disguise a BeltMover velocity discontinuity as a MellowMover
            // motor problem. This instrumentation is read-only.
            for(std::int32_t index=0;index<world.totalCars;++index) {
                Car* other=world.carTable[index];
                if(!other)continue;
                const CarMovement* mover=other->Movement();
                const CarDriver* otherDriver=other->Driver();
                if(!mover||!mover->bindings.state||!mover->bindings.controls||
                   mover->bindings.player||!otherDriver||otherDriver->kind!=CAR_DRIVER_AI||
                   !otherDriver->owner.ai)continue;
                const auto& vehicleState=*mover->bindings.state;
                const auto& controls=*mover->bindings.controls;
                const auto& ai=otherDriver->owner.ai->base;
                const float beltParameter=mover->mode==6 && mover->belt ? mover->belt->parameterScale:0.0f;
                const float beltMotion=mover->mode==6 && mover->belt ? mover->belt->velocityParameter:0.0f;
                const float beltAcceleration=mover->mode==6 && mover->belt ? mover->belt->accelerationParameter:0.0f;
                const int beltPoints=mover->mode==6 && mover->belt ? mover->belt->path.count:0;
                const float bodyLimit=mover->mode==4 && mover->mellow && mover->mellow->body ?
                    mover->mellow->body->forwardSpeedLimit:0.0f;
                const float bodyScale=mover->mode==4 && mover->mellow && mover->mellow->body ?
                    mover->mellow->body->speedLimitScale:0.0f;
                const auto* owner=mover->bindings.owner;
                const auto* motion=mover->bindings.ownerMotion;
                const auto* shape=motion && motion->collision ? motion->collision->shape : nullptr;
                const auto* impact=shape && shape->contactCount>0 && simulation->collisions ?
                    collisionShapeContactAt(simulation->collisions,shape,0) : nullptr;
                const auto* pair=impact ? impact->pair : nullptr;
                const auto* counterpart=pair ?
                    (pair->first->shape==shape ? pair->second : pair->first) : nullptr;
                const auto* collider=counterpart ? counterpart->shape : nullptr;
                const auto* polygon=counterpart ? counterpart->polygon : nullptr;
                const auto& aiInput=otherDriver->owner.ai->input;
                std::snprintf(detail,sizeof(detail),
                    "world_loop=%d slot=%d mode=%d action=%d kmh=%.2f forward_mps=%.3f target_mps=%.3f "
                    "performance=%.4f gas=%.4f brake=%.4f handbrake=%.4f contacts=%d%d%d%d "
                    "velocity=(%.3f,%.3f,%.3f) path_points=%d path_length=%.3f "
                    "belt_param_scale=%.5f belt_velocity_param=%.5f belt_accel_param=%.5f "
                    "body_limit_mph=%.1f body_limit_scale=%.4f connection_ticks=%d "
                    "profile=%d position=(%.2f,%.2f,%.2f) gear=%d steering=%d "
                    "impact_count=%d last_recovery_ticks=%d target_xy=(%.2f,%.2f) "
                    "first_impact_kind=%d first_impact_id=%d first_impact_xy=(%.2f,%.2f) terrain_material=%d terrain_flags=%u",
                    clock.worldLoopCounter,index,mover->mode,ai.action?ai.action->kind:-1,
                    static_cast<double>(vehicleState.speed*3.6f),static_cast<double>(vehicleState.forwardSpeed),
                    static_cast<double>(aiInput.targetSpeed),
                    static_cast<double>(vehicleState.performanceScale),
                    static_cast<double>(controls.throttle),static_cast<double>(controls.brake),
                    static_cast<double>(controls.handbrake),
                    vehicleState.wheelContact[0]!=0,vehicleState.wheelContact[1]!=0,
                    vehicleState.wheelContact[2]!=0,vehicleState.wheelContact[3]!=0,
                    static_cast<double>(vehicleState.velocity[0]),static_cast<double>(vehicleState.velocity[1]),
                    static_cast<double>(vehicleState.velocity[2]),beltPoints,
                    static_cast<double>(aiInput.command.length),
                    static_cast<double>(beltParameter),static_cast<double>(beltMotion),
                    static_cast<double>(beltAcceleration),static_cast<double>(bodyLimit),
                    static_cast<double>(bodyScale),ai.connectionDelayTicks,
                    owner && owner->driverInfo ? static_cast<int>(owner->driverInfo->behaviorProfile) : -1,
                    static_cast<double>(vehicleState.position[0]),static_cast<double>(vehicleState.position[1]),
                    static_cast<double>(vehicleState.position[2]),vehicleState.gear,
                    static_cast<int>(static_cast<std::int16_t>(controls.steeringAngle)),
                    shape ? static_cast<int>(shape->contactCount) : 0,ai.lastRecoveryActionTicks,
                    static_cast<double>(aiInput.targetPoint[0]),static_cast<double>(aiInput.targetPoint[1]),
                    collider ? static_cast<int>(collider->kind) : -1,collider ? static_cast<int>(collider->id) : -1,
                    static_cast<double>(impact ? impact->point[0] : 0.0f),
                    static_cast<double>(impact ? impact->point[1] : 0.0f),
                    polygon ? static_cast<int>(polygon->materialIndex) : -1,
                    polygon ? static_cast<unsigned>(polygon->flags) : 0u);
                host.RecordSessionEvent("gameplay.ai_vehicle",detail);
            }
        }
        if(resources) {
            // PAL afxInit has one particle/group pool for world and frame
            // effects. Sum both owners before judging capacity, otherwise
            // a seemingly empty instance may hide shared-pool exhaustion.
            auto& fx=resources->FX();
            const auto& worldFX=fx.Particles();
            const auto& frameFX=fx.FrameParticles();
            const auto& requests=fx.Emitters();
            const auto particles=std::uint64_t(worldFX.particleCount)+frameFX.particleCount;
            const auto groups=std::uint64_t(worldFX.groupCount)+frameFX.groupCount;
            std::snprintf(detail,sizeof(detail),
                "world_loop=%d particles=%llu/%zu groups=%llu/%zu "
                "emitters_world=%u emitters_frame=%u active_requests=%zu "
                "dropped_particles_world=%llu dropped_particles_frame=%llu "
                "dropped_groups_world=%llu dropped_groups_frame=%llu "
                "dropped_requests=%zu dropped_auto_emitters=%zu dropped_frame_emitters=%llu "
                "outside_interest_world=%llu outside_interest_frame=%llu",
                clock.worldLoopCounter,
                static_cast<unsigned long long>(particles),worldFX.particleCapacity,
                static_cast<unsigned long long>(groups),worldFX.groupCapacity,
                worldFX.emitterCount,frameFX.emitterCount,requests.requestCount,
                static_cast<unsigned long long>(worldFX.droppedParticles),
                static_cast<unsigned long long>(frameFX.droppedParticles),
                static_cast<unsigned long long>(worldFX.droppedGroups),
                static_cast<unsigned long long>(frameFX.droppedGroups),
                requests.droppedRequests,
                requests.droppedAutoEmitters,
                static_cast<unsigned long long>(fx.FrameEmitterDrops()),
                static_cast<unsigned long long>(worldFX.outOfInterestEmissions),
                static_cast<unsigned long long>(frameFX.outOfInterestEmissions));
            host.RecordSessionEvent("gameplay.fx_pools",detail);
            if(worldFX.droppedParticles || worldFX.droppedGroups ||
               frameFX.droppedParticles || frameFX.droppedGroups) {
                std::snprintf(detail,sizeof(detail),
                    "world_loop=%d world_particle=%08x/%d world_group=%08x/%d "
                    "frame_particle=%08x/%d frame_group=%08x/%d",
                    clock.worldLoopCounter,worldFX.lastDroppedParticleEffect,worldFX.lastDroppedParticleCar,
                    worldFX.lastDroppedGroupEffect,worldFX.lastDroppedGroupCar,
                    frameFX.lastDroppedParticleEffect,frameFX.lastDroppedParticleCar,
                    frameFX.lastDroppedGroupEffect,frameFX.lastDroppedGroupCar);
                host.RecordSessionEvent("gameplay.fx_last_capacity_drop",detail);
            }
        }
        // A bounded observation of the actual owners makes a live AI failure
        // distinguishable from authored input playback and device starvation.
        // It never refreshes a road, services a voice or changes a controller.
        const auto* speech=worldSpeechGetInstance();
        const auto* voice=speechStream.voice.instance;
        std::snprintf(detail,sizeof(detail),"world_loop=%d enabled=%d speech_enabled=%d queued=%u retained=%u "
            "speech_state=%d events=%u voice_playing=%d voice_paused=%d voice_muted=%d voice_volume=%.5f category6=%.5f",
            clock.worldLoopCounter,carSoundGlobals.policy.audioSystemEnabled,soundDriverState.speechEnabled,
            static_cast<unsigned>(audioQueue.count),static_cast<unsigned>(audioQueue.retainedCount),speechStream.state,
            static_cast<unsigned>(speech?speech->queue.count:0),voice?voice->playing:0,voice?voice->paused:0,
            voice?voice->muted:0,static_cast<double>(voice?voice->volume:0.0f),
            static_cast<double>(sound.GetCategoryVolume(6)));
        host.RecordSessionEvent("audio.status",detail);
        if(session && (session->state==RC_STATE_AI_DEMO || demoReplay.active)) {
            const auto* observed=car;
            const auto* players=trackPhase->Players();
            if(players && players->count && players->players[0] && players->players[0]->car)
                observed=players->players[0]->car->bindings.owner;
            const auto* observedDriver=observed?static_cast<const CarDriver*>(observed->controller):nullptr;
            const auto* motion=observed?static_cast<const CarMovement*>(observed->movement):nullptr;
            const auto* ai=observedDriver && observedDriver->kind==CAR_DRIVER_AI?observedDriver->owner.ai:nullptr;
            const auto* road=ai?ai->base.currentRoad:nullptr;
            const auto* action=ai?ai->base.action:nullptr;
            std::snprintf(detail,sizeof(detail),"world_loop=%d path=%s recording=%d driver=%d kind=%d "
                "mover=%d action=%d action_status=%d road_group=%d lane=%d path_points=%d target_speed=%.3f progress=%.6f",
                clock.worldLoopCounter,demoReplay.active?"authored_input":"live_ai",demoReplay.selectedRecording,
                observed?observed->driverNumber:-1,observedDriver?static_cast<int>(observedDriver->kind):-1,motion?motion->mode:-1,
                action?action->kind:-1,action?static_cast<int>(action->status):-1,
                road && road->group?road->group->id:-1,road?road->lane:-1,ai?ai->input.command.count:0,
                static_cast<double>(ai?ai->input.targetSpeed:0.0f),
                static_cast<double>(motion?motion->routeLocation.progress:0.0f));
            host.RecordSessionEvent("demo.driver",detail);
        }
    }
    void AudioResult(WorldAudioResult result,const char* operation)
    {
        if(result==WORLD_AUDIO_NO_OUTPUT_DEVICE && audioOpened) {
            // PumpWindowsDevice has joined the failed device while all its
            // buffers still live. MoviePlayer and game sound borrow this
            // session flag and stop producing audio without stopping time.
            carSoundGlobals.policy.audioSystemEnabled=0;
            audioOpened=false;
            audioQueue.result=WORLD_AUDIO_OK;
            host.RecordSessionEvent("audio.output.unavailable",
                "Playback endpoint was disconnected; continuing without sound for this session");
            return;
        }
        if(result!=WORLD_AUDIO_OK) {
            char detail[256]{};std::snprintf(detail,sizeof(detail),"operation=%s result=%d",operation,static_cast<int>(result));
            host.RecordSessionEvent("audio.failure",detail);
        }
        RequireAudio(result,operation,&sound);
    }
    void RefreshNativeDisplayGeometry()
    {
        const auto width=host.Width(),height=host.Height();
        Require(width>0 && height>0,"Native render extent is unavailable");
        cameras.projection.nativeSourceVideoMode=gameTimeGetVideoMode(&clock);
        const int reflectionScale=nativeRenderSettings().reflections==2?2:1;
        for(std::size_t index=8;index<targets.size();++index) {
            const int size=(index==14?256:64)*reflectionScale;
            const bool changed=targets[index].width!=size || targets[index].height!=size;
            if(changed) {
                targets[index].width=targets[index].height=size;
                ecstasyViewsApplyMode(&cameras);
            }
        }
        if(targets[0].width==width && targets[0].height==height && cameras.projection.horizontalResolution==width)return;
        for(std::size_t index=0;index<8;++index) {targets[index].width=width;targets[index].height=height;}
        cameras.projection.horizontalResolution=width;
        // The source view switch sets player/split/rear subrectangles. The
        // six cubemap faces and mapped environment image keep authored sizes.
        ecstasyViewsApplyMode(&cameras);
    }
    Storage(GameResources& source,NativeApplicationHost& physical,const std::filesystem::path& directory,
        const std::filesystem::path& legacyDirectory)
        :files(source),host(physical),profileDirectory(directory),legacyProfileDirectory(legacyDirectory)
    {
        gameTimeInitialize(&clock);gameTimeUseNativeTiming(&clock);joylog.clock=&clock;cameras.clock=&clock;
        parameters.drivers=drivers.data();parameters.runtimeSettings=&runtime;
        profilesOwner.players={{&profiles[0],&profiles[1]}};
    }
    void DrainFiles()
    {
        auto& loader=resources->Loader();
        for(;;) {
            bool pending=!loader.IsResourceLoadingComplete() || loader.HasPendingFileReads();
            for(const auto* pack:texturePackRegistry.packs)pending=pending || pack->HasPendingReads();
            if(!pending)break;
            // The real queued reads remain owned and serviced here. Windows
            // messages must also be dispatched during this startup wait so
            // moving/closing the already shown HWND is not deferred until
            // every resource and texture transfer finishes.
            if(!host.PollEvents())throw std::runtime_error("Application was closed during resource loading");
            texturePackRegistry.ServiceReads();loader.ServiceResourceLoading();
            if(audioOpened)AudioResult(host.PumpAudio(sound),"Physical audio during resource load");
            std::this_thread::yield();
        }
        // No pending read remains; preserve the original retained-failure
        // checks without entering another wait that starves the message pump.
        for(auto* pack:texturePackRegistry.packs)pack->WaitForReads();
    }
    void RegisterScreen(frontend::FlailerScreenConfig& configuration)
    {
        for(const auto& stored:screenStorage)
            Require(std::strcmp(stored->Node().configuration->name,configuration.name)!=0,"Duplicate source screen registration");
        auto owner=std::make_unique<frontend::FlailerScreenStorage>(ui,configuration);
        auto& node=owner->Node();node.previous=screens.root.previous;node.next=&screens.root;
        screens.root.previous->next=&node;screens.root.previous=&node;screenStorage.push_back(std::move(owner));
    }
    void BindMenus()
    {
        using namespace frontend;
        screens.ui=&ui;screens.root.previous=screens.root.next=&screens.root;
        help=std::make_unique<FlailerHelpMenu>(ui);screens.help=help.get();
        background=std::make_unique<FlailerGlobalBackgroundAnimation>(ui);screens.background=background.get();
        for(size_t i=0;i<popups.size();++i) {
            popups[i]=std::make_unique<FlailerPopup>(ui);screens.popups[i]=popups[i].get();
        }
        frontendInput={&input,&screens};screens.input=&frontendInput;screens.soundBindings=&soundBindings;
        demoMode.screens=&screens;demoMode.frontend=&profilesOwner;demoMode.raceSetup=&setup;
        demoMode.demoDisc=&demo;demoMode.files=&files;
        menus={&ui,&screens,&profilesOwner,&setup,&soundBindings,&demoMode};
        menus.host=&host;
        startup={&menus,&joylog,dynamicTextures.get()};
        menusBound=true;
        BindFrontendStartup(startup);
        BindCreditsScreens(startup);
        const auto nativeDirectory=profileDirectory.u8string();
        const auto legacyDirectory=legacyProfileDirectory.u8string();
        memcards=std::make_unique<MemcardScreens>(profilesOwner,nativeDirectory.empty()?nullptr:nativeDirectory.c_str(),
            legacyDirectory.empty()?nullptr:legacyDirectory.c_str());
        BindMemcardScreens(*memcards,menus);
        if(host.PcSettings()) {
            menus.pcHost=&host;
            menus.profiles=memcards.get();
            menus.applyPcDisplay=[this](const NativePcSettings& settings) {
                InvalidatePreparedScene();
                host.ApplyDisplaySettings(settings.width,settings.height,settings.fullscreen,settings.vsync);
                profilesOwner.nativeDisplay={settings.width,settings.height,settings.fullscreen,settings.vsync};
                launchDisplay=profilesOwner.nativeDisplay;
                RefreshNativeDisplayGeometry();
            };
            for(auto& configuration:NativeOptionsScreenConfigurations())RegisterScreen(configuration);
        }
        for(auto& configuration:NetworkScreenConfigurations())RegisterScreen(configuration);
        trackSelection.ui=&ui;trackSelection.screens=&screens;trackSelection.frontend=&profilesOwner;
        trackSelection.tracks=tracks.get();trackSelection.resources=&files;trackSelection.raceSetup=&setup;
        trackSelection.cameras=&cameras;trackSelection.frame=&frontendFrame;BindTrackSelectScreen(trackSelection);
        carSelection={&menus,&cameras,&resources->Registry(),&carNaming,&positionMarkers,nullptr,&frontendFrame,&resources->FX()};
        resources->FX().BindGameFlow(flow.currentState);
        BindSelectCarScreen(carSelection);
        BindCampaignScreen(carSelection);
        FlailerScreenConfig* configurations[]={&fNewMainMenuScreen,&fCopsOnModeSelectScreen,
            &fCopsOffModeSelecttScreen,&fOptions,&fNameEntry,&fTitleScreen,&fMumboJumboScreen,&TrackSelectScreenConfiguration(),
            &fPreRaceBlurbScreen,&fPreRace2PBeACopScreen,&fPreRaceStatsScreen,&fPreRaceLetterboxScreen,
            &fPauseMenuScreen,&fPauseDisplayScreen,&fPauseOptionsScreen,&fPauseControlsScreen,&fPauseAudioScreen,
            &fPauseRaceObjectiveScreen,&fPauseRaceObjective2PScreen,&fPauseDebugMenu,&CampaignScreenConfiguration()};
        for(auto* configuration:configurations)RegisterScreen(*configuration);
        for(auto& configuration:EndGameScreenConfigurations())RegisterScreen(configuration);
        for(auto& configuration:MemcardScreenConfigurations())RegisterScreen(configuration);
        for(auto& configuration:LanguageScreenConfigurations())RegisterScreen(configuration);
        for(auto& configuration:CreditsScreenConfigurations())RegisterScreen(configuration);
        for(auto& configuration:AudioDisplayScreenConfigurations())RegisterScreen(configuration);
        for(auto& configuration:CustomizeHUDScreenConfigurations())RegisterScreen(configuration);
        for(auto& configuration:DisplayCalibrationScreenConfigurations())RegisterScreen(configuration);
        for(auto& configuration:RaceSetupScreenConfigurations())RegisterScreen(configuration);
        for(auto& configuration:JoystickScreenConfigurations())RegisterScreen(configuration);
        for(auto& configuration:SelectCarScreenConfigurations())RegisterScreen(configuration);
        screens.mainScreen=fNewMainMenuScreen.name;
        loadingAnimation=std::make_unique<FlailerLoadingScreenAnimation>(ui,flow,profilesOwner,demo,0xd0131dd1u);
        screens.loadingAnimation=loadingAnimation.get();menusBound=true;
    }
    WorldSimulation* Simulation() noexcept
    {
        auto* simulation=trackPhase?trackPhase->Simulation():nullptr;
        return simulation && simulation->world?simulation:nullptr;
    }
    GameSession* Session() noexcept {return trackPhase?trackPhase->Session():nullptr;}
    bool PreparedSceneResourcesStable() noexcept
    {
        auto* session=Session();
        if(!flow.inGameFlag || !session || !resources)return false;
        // The pause menu and its backdrop still advance on each logical tick.
        // Between ticks their captured draw commands can be presented again.
        switch(session->state) {
        case RC_STATE_RACE_IN_PROGRESS:case RC_STATE_PAUSE:
        case RC_STATE_CAMERA_FLYBY:case RC_STATE_PRE_RACE:
        case RC_STATE_INSTANT_REPLAY:case RC_STATE_AUTO_REPLAY:
        case RC_STATE_POST_RACE:case RC_STATE_AI_DEMO:case RC_STATE_REPLAY_DEMO:break;
        default:return false;
        }
        const auto& loader=resources->Loader();
        if(!loader.IsResourceLoadingComplete() || loader.HasPendingFileReads())return false;
        for(const auto* pack:texturePackRegistry.packs)if(pack->HasPendingReads())return false;
        return true;
    }
    // The renderer has retired the submitted frame: it, and what it borrows, are the game's again.
    void SettleFrame()
    {
        if(!retirePending)return;
        retirePending=false;
        HP2_STAGE(51);HP2_PROFILE(hp2::kProfilePresent);
        host.SettleSubmittedFrame();
        frame->CompleteRetiredStrips();
        if(deferredAnimations) {
            deferredAnimations=false;
            texturePackRegistry.UpdateAnimations(resources->Registry().Models(),deferredAnimationWorldFrames,
                deferredAnimationRealFrames);
        }
    }
    // A frame still with the renderer is submitted, never Ready.
    bool FrameReady() const noexcept {return !retirePending && frame->State()==EcstasyFrame::Phase::Ready;}
    void InvalidatePreparedScene() noexcept
    {
        if(frame && FrameReady())frame->CancelBeforeSubmit();
        preparedSceneValid=false;host.InvalidatePreparedFrame();
    }
    void ServiceFrameResources(std::uint64_t perfFrame)
    {
        // With nothing loading the service changes nothing the renderer reads (a race).
        if(retirePending && !PreparedSceneResourcesStable())SettleFrame();
        HP2_PROFILE(hp2::kProfileResources);
        if(perfFrame && perf::Enabled())perf::Record(perf::Lane::Game,perf::Event::ResourcesBegin,perfFrame);
        pendingFrameResources=false;
        HP2_STAGE(475);
        texturePackRegistry.ServiceReads();
        HP2_STAGE(476);
        resources->Loader().ServiceResourceLoading();
        HP2_STAGE(477);
        replayAvailableBytes=host.AvailableMemory();
        if(perfFrame && perf::Enabled())perf::Record(perf::Lane::Game,perf::Event::ResourcesEnd,perfFrame);
    }
    void RememberPreparedScene()
    {
        preparedSceneValid=PreparedSceneResourcesStable();
        if(!preparedSceneValid)return;
        preparedSession=Session();preparedResourceRevision=resources->Registry().Models().bindingRevision;
        preparedShowFrameRate=applicationShowFrameRate;preparedFrameRateCaption=nativeFrameRateCaption();
        const auto* caption=applicationDebugToolsEnabled?joystickNativeDebugCaption():nullptr;
        preparedDebugCaptionPresent=caption!=nullptr;preparedDebugCaption=caption?caption:"";
    }
    bool PreparedSceneUnchanged() noexcept
    {
        if(!preparedSceneValid || !PreparedSceneResourcesStable() || preparedSession!=Session() ||
           preparedResourceRevision!=resources->Registry().Models().bindingRevision ||
           preparedShowFrameRate!=applicationShowFrameRate || preparedFrameRateCaption!=nativeFrameRateCaption())return false;
        const auto* caption=applicationDebugToolsEnabled?joystickNativeDebugCaption():nullptr;
        return preparedDebugCaptionPresent==(caption!=nullptr) && preparedDebugCaption==(caption?caption:"");
    }
    void ServiceFlow()
    {
        // FRONTB ResourceFile owns its bank; each field here is a borrow.
        setup.events=profilesOwner.boundEventResources;trackSelection.events=profilesOwner.boundEventResources;
        // Screen registration precedes FRONTB loading. Bind the main-menu
        // callbacks only after that real event owner is published, before
        // ServiceGameFlow can activate the loaded frontend. The binding
        // keeps process-lifetime services; subsequent banks refresh the
        // borrowed pointers above when the frontend is loaded again.
        if(setup.events && !mainMenuBound) {
            HP2_STAGE(480);
            frontend::BindMainMenuScreen(menus);mainMenuBound=true;
        }
        HP2_STAGE(481);
        const auto result=frontend::ServiceGameFlow(flow,flowBindings);
        HP2_STAGE(482);
        if(result.status!=frontend::GameFlowServiceStatus::Complete &&
           result.status!=frontend::GameFlowServiceStatus::PendingRenderCompletion)
            throw std::runtime_error("Original GameFlow failed at "+std::to_string(result.sourceFunction)+
                ", state="+std::to_string(result.state));
        setup.events=profilesOwner.boundEventResources;trackSelection.events=profilesOwner.boundEventResources;
    }
    void GenerateInput(ReplayManager* replay)
    {
        auto* session=Session();
        const bool replayPointer=session && session->state==RC_STATE_INSTANT_REPLAY && !screens.active;
        const bool menuPointer=frontend::CanUseFrontendPointer(screens);
        host.SetMenuPointer(menuPointer || replayPointer);
        const auto* players=session?trackPhase->Players():nullptr;
        // Each port follows its own player: one who has finished (input mode 6) must not take the
        // other one's driving controls away. A lone player's state counts for both ports.
        const auto menuFor=[&](const CarFramePlayerState* player) {
            return replayPointer || screens.active || !player || player->inputMode==0 || player->inputMode==1 || player->inputMode==6;
        };
        std::array<bool,2> menu{};
        for(std::size_t port=0;port<2;++port) {
            // Network race: this machine's pad is port 0 and plays its own seat.
            const auto number=hp2::net::InRace() && hp2::net::Seat()==1?1-port:port;
            const auto* player=players?players->playersByNumber[number]:nullptr;
            menu[port]=menuFor(player || !players?player:players->playersByNumber[0]);
        }
        const bool pause=session && session->state==RC_STATE_PAUSE && !screens.IsAnyPopupActive();
        host.SetMenuInput(menu,pause,ui.twoPlayerScreenMode!=0 || (players && players->count>1));
        host.SetSeparatePads(screens.active && screens.active->configuration && screens.active->configuration->separatePlayers);
        host.SetReplayInput(replayPointer);
        host.BeginInputStep(simulationClock.Deadline());
        if(ui.resources)ui.resources->SetPromptDevice(host.PromptDevice());
        Require(joystickGenerateEvents(input,samples,joylog,replay,clock,demo)==GAME_INPUT_OK,
            "Source joystick scanner/typed callback dispatch failed");
        for(std::int32_t port=0;port<2;++port)if(host.HasDualSense(port)) {
            const auto* seat=players && port<players->count?players->players[port]:nullptr;
            const bool driving=!menu[static_cast<std::size_t>(port)] && !pause && !replayPointer && !joylog.replaying &&
                (!replay || !replay->restoring) && seat && seat->driver && seat->driver->kind==CAR_DRIVER_REAL;
            const auto pedalButton=[&](int32_t direct,int32_t pressure) {
                if(!driving)return 0u;
                const auto button=joystickGetButtonChar(&input,port,direct);
                return button?button:joystickGetButtonChar(&input,port,pressure);
            };
            host.SetDrivingTriggers(port,pedalButton(0x71,0x72),pedalButton(0x74,0x75));
        }
        float x{},y{};bool click=false;int wheel=0;
        if((menuPointer || replayPointer) && !joylog.replaying && host.ReadMenuPointer(x,y,click,wheel)) {
            if(menuPointer && frontend::CanUseFrontendPointer(screens))
                screens.HandlePointer(x,y,click,wheel,host.MenuPointerHeld());
            else if(replayPointer && !screens.active)raceCoordinatorReplayPointer(*session,x,y,click,host.MenuPointerHeld());
        }
    }
};

namespace {const GameTime* drawClock=nullptr;} // rng.draw (test runs)
ApplicationRuntime::ApplicationRuntime(GameResources& files,NativeApplicationHost& host,
    const std::filesystem::path& profileDirectory,const std::filesystem::path& legacyProfileDirectory)
    :storage_(std::make_unique<Storage>(files,host,profileDirectory,legacyProfileDirectory))
{
    Require(!applicationHost,"Only one source application process may own input");applicationHost=&host;
    // Test switch (NativeProfile.hpp): HP2_AUTOPILOT lets the AI drive the player's car.
    if(std::getenv("HP2_AUTOPILOT"))hp2::testAutopilot.store(true,std::memory_order_relaxed);
    if(const char* seconds=std::getenv("HP2_FINISH_AFTER"))
        hp2::testFinishAfter.store(static_cast<std::uint32_t>(std::strtoul(seconds,nullptr,0)),std::memory_order_relaxed);
    hp2::net::SetLog([](const char* event,const char* detail) {
        if(applicationHost)applicationHost->RecordSessionEvent(event,detail);
    });
    // Network race session (NetPlay.hpp), until the menus have one: HP2_NET=host[:NAME] |
    // join (the first game found) | join:A.B.C.D[:PORT]. HP2_NET_PEERS: extra broadcast addresses.
    if(const char* peers=std::getenv("HP2_NET_PEERS"))hp2::net::SetBroadcastPeers(peers);
    // Online (Online.hpp): HP2_ONLINE=auto (this port's shared room) or a room code puts the session
    // on the nfs3.xyz relay instead of the local network; HP2_ONLINE_NAME, _PASSWORD, _SERVER.
    if(const char* room=std::getenv("HP2_ONLINE"); room && std::getenv("HP2_NET")) {
        hp2::net::OnlineSettings online;online.room=room;
        if(const char* v=std::getenv("HP2_ONLINE_NAME"))online.name=v;
        if(const char* v=std::getenv("HP2_ONLINE_PASSWORD"))online.password=v;
        if(const char* v=std::getenv("HP2_ONLINE_SERVER"))online.server=v;
        hp2::net::OnlineStart(online);
    }
    if(const char* mode=std::getenv("HP2_NET")) {
        const std::string value=mode;
        if(value.rfind("host",0)==0)hp2::net::Host(value.size()>5?value.substr(5):"NFSHP2",{});
        else if(value.rfind("join",0)==0) {
            hp2::net::Address address{};
            if(value.size()>5 && hp2::net::ParseAddress(value.c_str()+5,address))hp2::net::Join(address,"NFSHP2");
            else {hp2::net::Search();storage_->netAutoJoin=true;}
        }
    }
    if(const char* seed=std::getenv("HP2_RACE_SEED"))
        hp2::testRaceSeed.store(static_cast<std::uint32_t>(std::strtoul(seed,nullptr,0)),std::memory_order_relaxed);
    // Seeded test runs: every draw from the shared random state between world loops kDrawTraceFrom
    // and kDrawTraceTo is logged with its caller (rng.draw; base is vectorDefaultRandomBounded's
    // address, for position-independent builds; addr2line maps it), to find a draw one platform
    // makes and another does not. Off (-1); runs 142-143 used 3000..5200 (pursuit speech).
    drawClock=&storage_->clock;
    { // Floating-point environment (determinism): are denormals kept or flushed to zero?
        volatile float tiny=1.0e-38f;volatile float scaled=tiny*0.001f;volatile float sum=scaled+scaled;
        // Square roots must be IEEE correctly rounded (PS3: src/host/ps3/ps3_math.c). 0.0011 is a value
        // newlib's Newton-step sqrtf rounds wrongly; 2 and 1e-3 (double) for reference.
        volatile float rootIn=0.0011f;volatile double rootInD=1.0e-3;
        const float root=std::sqrt(static_cast<float>(rootIn)),two=std::sqrt(2.0f);const double rootD=std::sqrt(static_cast<double>(rootInD));
        std::uint32_t rootBits,twoBits;std::uint64_t rootDBits;
        std::memcpy(&rootBits,&root,4);std::memcpy(&twoBits,&two,4);std::memcpy(&rootDBits,&rootD,8);
        char line[160];std::snprintf(line,sizeof(line),"denormal=%g kept=%d sum=%g sqrtf=%08x,%08x sqrt=%016llx",static_cast<double>(scaled),
            scaled!=0.0f ? 1:0,static_cast<double>(sum),static_cast<unsigned>(rootBits),static_cast<unsigned>(twoBits),
            static_cast<unsigned long long>(rootDBits));
        host.RecordSessionEvent("fp.env",line);
    }
    vectorDefaultRandomObserver=[](const void* caller) {
        if(!applicationHost || !drawClock || !hp2::testRaceSeed.load(std::memory_order_relaxed))return;
        const auto loop=drawClock->worldLoopCounter;
        constexpr std::int32_t kDrawTraceFrom=-1,kDrawTraceTo=-1;
        if(loop<kDrawTraceFrom || loop>kDrawTraceTo)return;
        char line[120];
        std::snprintf(line,sizeof(line),"loop=%d caller=%p base=%p",loop,caller,
            reinterpret_cast<const void*>(&vectorDefaultRandomBounded));
        applicationHost->RecordSessionEvent("rng.draw",line);
    };
}
ApplicationRuntime::~ApplicationRuntime()
{
    (void)ShutdownNoThrow();
    if(hp2::frameRetireBarrierContext==storage_.get()) {
        hp2::frameRetireBarrier=nullptr;hp2::frameRetireBarrierContext=nullptr;
    }
    if(applicationHost==&storage_->host)applicationHost=nullptr;
    vectorDefaultRandomObserver=nullptr;drawClock=nullptr;
}
EcstasyFrame& ApplicationRuntime::Frame() noexcept {return *storage_->frame;}
bSound& ApplicationRuntime::Audio() noexcept {return storage_->sound;}
const GameTime& ApplicationRuntime::Clock() const noexcept {return storage_->clock;}
const frontend::FrontendPlayerManager& ApplicationRuntime::Frontend() const {return storage_->profilesOwner;}
const frontend::ApplicationFrontendFlow& ApplicationRuntime::Flow() const noexcept {return storage_->flow;}
void ApplicationRuntime::SetDisplayOptions(int32_t width,int32_t height,bool fullscreen,bool vsync)
{
    auto& s=*storage_;Require(s.initialized,"Display settings precede profile initialization");
    Require(width>0 && height>0,"Display extent must be positive");
    s.InvalidatePreparedScene();
    s.host.ApplyDisplaySettings(width,height,fullscreen,vsync);
    s.profilesOwner.nativeDisplay={width,height,fullscreen,vsync};
    s.launchDisplay=s.profilesOwner.nativeDisplay;s.RefreshNativeDisplayGeometry();
}

void ApplicationRuntime::Initialize(const std::filesystem::path& configFile)
{
    using namespace frontend;auto& s=*storage_;
    Require(!s.shutdownStarted && !s.initialized && !s.resources,"Application initialization cannot replace live or retired owners");
    Require(s.host.Width()>0 && s.host.Height()>0,"Application has no actual display extent");
    // InitializeEverything12EE98. Native allocation/thread/window setup is
    // supplied by host. All game services retain their actual dependencies.
    s.demo.Init(s.clock,applicationLaunchOptions,DemoDiscConfiguration{});
    s.demoReplay.BindSessionHost(&s.host);
    applicationSeedRandomNumber(s.joylog);
    applicationLoadConfig(configFile.empty()?s.profileDirectory/NativeTrackOverrideFilename:configFile,s.joylog);
    eMathInit();
    InitStomper();
    InitDisplaySystem(s.files,s.clock);
    for(auto& view:s.cameras.screens)ecstasyViewInitialize(&view);
    for(auto& view:s.views)carCinematicViewInitialize(&s.cameras,&view);
    for(size_t i=0;i<s.targets.size();++i) {
        auto& target=s.targets[i];target.id=static_cast<int32_t>(i);target.enabled=1;
        target.width=s.host.Width();target.height=s.host.Height();
        target.horizontalScale=target.verticalScale=target.fieldOfViewScale=1.0f;
        if(i>=8) {
            // PAL SetScreenBuffers: six 64-square faces and the mapped
            // 256-square environment image retain their authored extents.
            target.width=target.height=i==14?256:64;target.format=0x32;
            target.opaqueOnly=i==14?0:1;
        }
    }
    ecstasyViewsBind(&s.cameras,s.views.data(),s.targets.data());
    s.environmentMap=std::make_unique<EnvironmentMap>(s.cameras,s.targets.data(),s.targets.size());
    ecstasyViewProjectionInitialize(&s.cameras.projection,s.host.Width());
    s.cameras.projection.nativeAspectCorrection=1;
    s.cameras.projection.nativeSourceVideoMode=gameTimeGetVideoMode(&s.clock);
    s.resources=std::make_unique<ApplicationResourceRuntime>(s.files,s.cameras,s.joylog,s.demo);
    auto& loader=s.resources->Loader();auto& registry=s.resources->Registry();
    gameInputRouterInitialize(&s.input,s.registrations.data(),s.registrations.size());
    joystickInitialize(&s.samples,&ReadApplicationInput);s.inputBound=true;
    Require(joystickInitializeTypeMonitoring(&s.input)==GAME_INPUT_OK,"Joystick monitor registration failed");
    easterEggs.input=&s.input;realDriverTuningInitialize(&s.driverTuning);positionMarkersInitialize(&s.positionMarkers);
    // Final LoadGlobalChunks1682D0 paths and flags. Missing files remain
    // physical failures; no generated bundle or alternate file is injected.
    loader.LoadResourceFile("GLOBAL/GLOBALA.BUN",0,6,s.resources->GlobalFileBindings());
    s.global=loader.LoadResourceFile("GLOBAL/GLOBALB.LZC",0,9,s.resources->GlobalFileBindings());
    s.global->ChangeFilenameForHotChunking("GLOBAL/GLOBALB.BUN");s.DrainFiles();
    const auto& global=s.global->Resources();
    Require(global.cars && global.track && global.characters && global.driverBehavior,
        "GLOBALB did not publish its original catalogues");
    s.tracks=std::make_unique<TrackInfoResources>(*global.track);
    s.language.Init(s.files);s.languageInitialized=true;
    s.dynamicTextures=std::make_unique<TexturePack>(texturePackRegistry,s.files,registry.Models(),"DynTextures","GLOBAL/DYNTEX.BIN");
    Require(s.dynamicTextures->LoadTextureTableFromFile("GLOBAL/DYNTEX.BIN"),"Missing final resource GLOBAL/DYNTEX.BIN");
    s.hudTextures=std::make_unique<TexturePack>(texturePackRegistry,s.files,registry.Models(),"HudTextures","GLOBAL/HUDTEX.BIN");
    Require(s.hudTextures->LoadTextureTableFromFile("GLOBAL/HUDTEX.BIN"),"Missing final resource GLOBAL/HUDTEX.BIN");
    const auto extraCarsDirectory=nativeExecutablePath().parent_path()/"Extras"/"Restored";
    if(std::filesystem::is_regular_file(extraCarsDirectory/"CATALOG.BIN")) {
        s.files.MountAdditionalCars(extraCarsDirectory);
        global.cars->LoadAdditionalCars(s.files.Load("EXTR/CATALOG.BIN"));
        if(applicationNativeGameplay.restoredCarContent) {
            s.additionalCarMaterials=std::make_unique<LightMaterialResources>(s.files.Load("EXTR/MATERIALS.BIN"),registry.Models());
            s.additionalCarTextures=std::make_unique<TexturePack>(texturePackRegistry,registry.Models(),
                s.files.Load("EXTR/TEXTURES.BIN"),0);
            s.additionalPaintGeometry=std::make_unique<TrackRouteEditorResources>(
                s.files.Load("EXTR/GEOMETRY/LAMBOCOP_W.BUN"),&registry.Models());
        }
    }
    s.carTextures=std::make_unique<TexturePack>(texturePackRegistry,s.files,registry.Models(),"CarTextures","CARS/TEXTURES.BIN");
    Require(s.carTextures->LoadTextureTableFromFile("CARS/TEXTURES.BIN"),"Missing final resource CARS/TEXTURES.BIN");
    worldAudioInitialize(&s.audioQueue,nullptr,0,s.audioRequests.data(),s.audioRequests.size());
    s.AudioResult(s.sound.Bind(s.audioQueue,s.files,carSoundGlobals.policy.audioSystemEnabled),"bSound binding");s.audioBound=true;
    s.soundBindings.audio=&s.audioQueue;s.soundBindings.globals=&carSoundGlobals;s.soundBindings.engineGlobals=&carEngineSoundGlobals;
    s.soundBindings.cars=global.cars;s.soundBindings.clock=&s.clock;s.soundBindings.files=&s.files;
    s.soundBindings.manager=&s.sound.Mixer();s.soundBindings.volumes=&s.volumes;
    s.soundBindings.spatial={nullptr,&s.cameras,&s.clock,&carSoundGlobals.speedOfSound,&carSoundGlobals.multiplayerAzimuth};
    s.soundBindings.physicalProgressOwner=&s;
    s.soundBindings.servicePhysicalAudio=[](void* context)->WorldAudioResult {
        auto& owner=*static_cast<Storage*>(context);
        if(!owner.audioOpened)return carSoundGlobals.policy.audioSystemEnabled ? WORLD_AUDIO_INVALID_BINDING:WORLD_AUDIO_OK;
        if(!owner.host.PollEvents())return WORLD_AUDIO_BACKEND_FAILURE;
        const auto result=owner.host.PumpAudio(owner.sound);
        owner.AudioResult(result,"Physical sound source progress");
        return WORLD_AUDIO_OK;
    };
    s.AudioResult(s.sound.BindSoundClient(&s.soundBindings),"Sound source callback binding");
    s.uiSound.audio=&s.audioQueue;s.uiSound.enabled=&carSoundGlobals.policy.audioSystemEnabled;
    s.uiSound.clock=&s.soundClock;s.uiSound.manager=&s.sound.Mixer();s.uiSound.volumes=&s.volumes;
    worldAudioMessagesInitialize(&s.speechMessages);
    Require(worldStreamAudioBind(s.speechStream,s.speechMessages,s.sound,s.files,s.clock,carSoundGlobals,soundDriverState)==WORLD_STREAM_AUDIO_OK,
        "Original SED/speech binding failed");s.speechBound=true;
    auto* speech=worldSpeechGetInstance();Require(speech && speech->noise,"Original speech owner allocation failed");
    speech->messages=&s.speechMessages;speech->streamedAudio=&s.speechStream;
    s.AudioResult(speech->noise->Bind(&s.audioQueue,&worldAudioRuntime),"Speech noise binding");s.speechNoiseBound=true;
    if(carSoundGlobals.policy.audioSystemEnabled) {
        s.AudioResult(s.sound.Initialize(),"Sound driver initialization");
        const auto opened=s.host.OpenAudio(s.sound);
        if(opened==WORLD_AUDIO_NO_OUTPUT_DEVICE) {
            // The host has joined/released the failed device and rejected
            // its INITIALIZE request. Retire that owner before rebinding
            // the same queue for the game's existing no-sound path.
            s.host.RecordSessionEvent("audio.output.unavailable",
                "No active playback endpoint; continuing without sound for this session");
            s.AudioResult(s.sound.Shutdown(),"Unavailable sound device retirement");
            worldAudioInitialize(&s.audioQueue,nullptr,0,s.audioRequests.data(),s.audioRequests.size());
            carSoundGlobals.policy.audioSystemEnabled=0;
            s.AudioResult(s.sound.Bind(s.audioQueue,s.files,carSoundGlobals.policy.audioSystemEnabled),"Disabled sound binding");
            s.AudioResult(s.sound.BindSoundClient(&s.soundBindings),"Disabled sound callback binding");
        } else {
            s.AudioResult(opened,"Physical Windows audio device");s.audioOpened=true;
        }
    }
    if(s.audioOpened) {
        s.AudioResult(s.sound.SetPath("sound\\"),"Source audio bank path");
        s.AudioResult(soundLoadRegion(s.soundBindings,"common"),"Source common sound bank");
        while(!soundDriverState.commonRegionLoaded) {
            s.AudioResult(s.host.PumpAudio(s.sound),"Physical common bank read");
            s.AudioResult(s.sound.Update(),"Common bank source completion");
            if(!s.host.PollEvents())throw std::runtime_error("Application was closed during sound initialization");
            std::this_thread::yield();
        }
        s.AudioResult(soundJukeboxPlayer.Bind(s.sound,s.files),"Original jukebox binding");s.jukeboxBound=true;
        if(applicationLaunchOptions.musicEnabled)
            s.AudioResult(soundJukeboxPlayer.LoadCartridge(s.demo.ActivationWord()?
                "SOUND/JukeboxMDemoDisk.JBC":"SOUND/JukeboxM.JBC",false),"Original music cartridge");
        sound::SetVolumeDefaults(s.uiSound,s.demo);
        s.AudioResult(s.host.PumpAudio(s.sound),"Physical mixer initialization");
    }
    s.language.Bind({s.profilesOwner,s.flow,*s.dynamicTextures,loader,registry.Flailer(),s.speechStream,
        &s,[](void* context) {
            auto& owner=*static_cast<Storage*>(context);
            if(owner.audioOpened)
                owner.AudioResult(owner.host.PumpAudio(owner.sound),"Physical localized speech retirement");
            // Pump consumes the retained STOP itself. Do not run another
            // source Update/region completion while inside a flow teardown.
            std::this_thread::yield();
        }});
    // Final LoadLanguageInfo100808 tail100818 calls SetLanguage(0).
    s.language.SetLanguage(0);
    // PAL LoadGlobalChunks1683DC..16847C loads the initial dynamic image
    // after language selection, then services its real queued pixel reads.
    // English language0 itself does not request this texture.
    const uint32_t initialTexture=s.demo.ActivationWord() ? hashString("FIRSTLEGAL"):0xab0e817du;
    if(s.demo.ActivationWord() || !s.dynamicTextures->GetLoadedTexture(initialTexture))
        s.dynamicTextures->LoadTexturesFromFile(&initialTexture,1);
    s.DrainFiles();
    s.highScores=std::make_unique<HighScoreTable>(*s.tracks,s.profilesOwner);s.profilesOwner.highScores=s.highScores.get();
    for(auto& profile:s.profiles){profile.cars=global.cars;profile.language=&s.language;}
    s.setup.parameters=&s.parameters;s.setup.cars=global.cars;s.setup.language=&s.language;
    s.setup.tracks=s.tracks.get();s.setup.characters=&global.characters->Catalogue();
    s.setup.behavior=&global.driverBehavior->Settings();s.setup.applicationOptions=&applicationLaunchOptions;
    s.setup.demoDisc=&applicationLaunchOptions.bVersionE3;
    s.setup.currentEvent=&s.event;s.setup.runtimeSettings=&s.runtime;s.setup.demoReplay=&s.demoReplay;s.setup.flow=&s.flow;
    s.profilesOwner.InitWithDefaults(s.setup);
    frontend::InitializeDisplayCalibration(s.profilesOwner,s.clock);
    if(carSoundGlobals.policy.audioSystemEnabled)s.profilesOwner.CaptureAudioOptions(s.soundBindings,true);
    s.ui.resources=&registry.Flailer();s.ui.sound=&s.uiSound;s.ui.render=&s.renderer;
    s.ui.language=&s.language;s.ui.clock=&s.clock;s.ui.flow=&s.flow;
    // The native backend uses the original CPU RGBA branch. The decoder
    // and Flailer consumer must borrow the same source flag, not separate
    // zero/one defaults that publish pixels but suppress their bitmap.
    s.renderer.bitmapComposite.enabled=0;
    s.movie=std::make_unique<movie::MoviePlayer>(s.files,s.resources->FileIo(),registry,s.clock,
        carSoundGlobals.policy.audioSystemEnabled,s.renderer.bitmapComposite.enabled,&s.audioQueue);s.ui.movie=s.movie.get();
    s.renderer.bitmapComposite.movie=s.movie.get();
    // PAL InitFlailerMenuSystem1696C0 calls InitGlobalMenuSound16DED8
    // before the screen-list constructor; Common is now fully published.
    frontend::InitGlobalMenuSound(s.uiSound,s.soundBindings);
    s.BindMenus();
    s.frontendPhase=std::make_unique<GameFlowFrontendResources>(loader,s.startup,applicationLaunchOptions);
    ResourceFileBindings trackBinding;trackBinding.parameters=&s.parameters;trackBinding.sound=&s.soundBindings;
    trackBinding.cameras=&s.resources->CameraResources();trackBinding.particles=&s.resources->FX().Particles();
    s.trackPhase=std::make_unique<GameFlowTrackResources>(loader,*global.cars,*s.hudTextures,trackBinding);
    s.impactEffects={&s.audioQueue,&worldAudioRuntime.randomState,&carSoundGlobals.policy.audioSystemEnabled};
    s.AudioResult(worldImpactAudioBind(&s.impactAudio,&s.impactEffects),"World impact audio binding");
    s.replayAvailableBytes=s.host.AvailableMemory();
    GameFlowTrackProcessBindings process{s.resources.get(),s.global,&s.clock,&applicationLaunchOptions,&s.input,
        &s.cameras,&s.carNaming,&s.positionMarkers,&s.driverTuning,&s.positionalSamples,&s.impactAudio,
        &s.skipStartSequence,&s.alternateSkin,&s.replayAvailableBytes,
        &s.impactPresentationMode,&s.resources->Registry().Sun().Glare().start};
    s.trackPhase->BindProcessResources(process);s.soundBindings.spatial.players=s.trackPhase->Players();
    s.AudioResult(s.positionalSamples.Bind(&s.audioQueue,s.soundBindings.spatial,&carSoundGlobals.policy.audioSystemEnabled),
        "Shared positional audio binding");
    s.AudioResult(soundScapeBindServices(s.soundBindings),"Process soundscape binding");s.soundScapeBound=true;
    s.flowBindings={&s.clock,&s.demo,s.dynamicTextures.get(),&s.ui,s.frontendPhase.get(),s.trackPhase.get(),s.frame.get()};
    carLoader.Bind(loader,*global.cars,*s.carTextures,s.language,s.carNaming,s.positionMarkers,nullptr);
    Require(!applicationLaunchOptions.skipFrontend,"StartSkipFEGame requires its original FRED producer");
    ChangeGameFlow(s.flow,1,0);s.initialized=true;
}

// Console bring-up: the last frame stage reached (HP2_STAGE), reported by the host's watchdog.
#if defined(__PPU__) || defined(__vita__)
std::atomic<int> hp2MainStage{0},hp2StageDetail{0},hp2RenderDetail{0};
std::atomic<std::uintptr_t> hp2StackLow{0};
#endif

bool ApplicationRuntime::Tick()
{
    using namespace frontend;auto& s=*storage_;Require(s.initialized,"Application frame precedes initialization");
    HP2_PROFILE(hp2::kProfileTick);
    const bool perfTrace=perf::Enabled();
    const std::uint64_t perfFrame=perfTrace?perf::GameFrame():0;
    // Keep the ticket through retirement: the host advances GameFrame at submission.
    // Outcomes: 0 unwound/incomplete, 1 exit, 2 idle wait, 3 deferred debt,
    // 4 deferred presentation, 5 prepared-frame reuse, 6 normal submission.
    struct PerfTickEnd {
        bool enabled;
        std::uint64_t frame;
        std::uint32_t updates{},captures{},outcome{};
        ~PerfTickEnd() noexcept {
            if(enabled)perf::Record(perf::Lane::Game,perf::Event::TickEnd,frame,updates,captures,outcome);
        }
    } perfTick{perfTrace,perfFrame};
    if(perfTrace)perf::Record(perf::Lane::Game,perf::Event::TickBegin,perfFrame,
        static_cast<std::uint32_t>(s.clock.worldLoopCounter),static_cast<std::uint32_t>(s.clock.realTimer),
        static_cast<std::uint32_t>(s.clock.worldTimer));
    const auto tickStarted=s.host.FrameTime();
    if(s.host.RuntimePublishesVideoBlanks()) {
        const auto nanoseconds=std::chrono::duration_cast<std::chrono::nanoseconds>(
            tickStarted.time_since_epoch()).count();
        const auto blanks=s.videoBlanks.Observe(static_cast<std::uint64_t>(nanoseconds),1000000000u,
            gameTimeGetVideoMode(&s.clock));
        for(std::uint64_t i=0;i<blanks;++i) {graphicsNotifyPresentationComplete();platformNotifyVideoBlank();}
    }
    if(!s.frameTimingStarted) {
        s.frameTiming.Reset(tickStarted);s.simulationClock.Reset(tickStarted);
        applicationFrameTiming={};s.frameTimingStarted=true;
        s.presentationTimingEpoch=s.host.PresentationTimingEpoch();s.renderTimingWindowStart=tickStarted;
        if(perfTrace)perf::Record(perf::Lane::Game,perf::Event::SimulationClockReset,perfFrame,0,s.perfRaceEpoch);
    }
    if(!s.host.PollEvents() || s.demo.ExitRequested() || applicationDebugExitRequested) {
        perfTick.outcome=1;return false;
    }
    hp2::net::Poll();
    if(s.netAutoJoin && hp2::net::CurrentPhase()==hp2::net::Phase::Searching && !hp2::net::Games().empty()) {
        s.netAutoJoin=false;hp2::net::Join(hp2::net::Games().front().address,"NFSHP2");
    }
    if(hp2::net::Seat()==1 && (hp2::net::CurrentPhase()==hp2::net::Phase::Joining ||
        hp2::net::CurrentPhase()==hp2::net::Phase::Ready) && s.netInfoTicks++%30==0) {
        auto info=frontend::NetRaceClientInfo(s.profilesOwner);
        if(info.size()!=s.netInfoBytes) { // net.client_info: what the host will read (0: no player yet)
            s.netInfoBytes=info.size();char detail[48];
            std::snprintf(detail,sizeof(detail),"bytes=%u",static_cast<unsigned>(info.size()));
            s.host.RecordSessionEvent("net.client_info",detail);
        }
        hp2::net::SetLocalInfo(info);
    }
    if(s.presentationTimingEpoch!=s.host.PresentationTimingEpoch()) {
        s.presentationTimingEpoch=s.host.PresentationTimingEpoch();
        const auto resumed=s.host.FrameTime();
        s.InvalidatePreparedScene();
        s.frameTiming.Reset(resumed);s.simulationClock.Reset(resumed);applicationFrameTiming={};
        if(perfTrace)perf::Record(perf::Lane::Game,perf::Event::SimulationClockReset,perfFrame,1,s.perfRaceEpoch);
    }
    auto observed=s.host.FrameTime();
    // A host that cannot run logical steps at real-time speed would otherwise
    // only catch up and never present; it gives up the time beyond its limit.
    // One step a picture (MaximumStepIntervals): the debt kept is what that one step can cover.
    // Benchmark mode (race.py --bench): the next step is always due and never late.
    const bool evenStep=s.longSteps && hp2::TestActive(hp2::kTestEvenStep);
    // The last step's choice: the clock still stands on that step here (pendingClockAdvance),
    // so the replay timeline cannot be asked yet.
    auto maximumLag=s.host.MaximumSimulationLag();
    if(s.longSteps)maximumLag=std::chrono::duration_cast<NativeFrameTiming::Clock::duration>(
        std::chrono::microseconds(s.host.MaximumStepIntervals()*16667u-1000u));
    s.simulationClock.LimitLag(observed,maximumLag);
    // Network race: a due step waits for the other machine's events for it (NetPlay.hpp).
    const bool stepWaiting=s.simulationClock.UpdateDue(observed) && !hp2::net::StepReady();
    const bool updateDue=s.simulationClock.UpdateDue(observed) && !stepWaiting;
    if(updateDue && s.FrameReady())s.InvalidatePreparedScene();
    const bool captureReady=s.FrameReady();
    if(!captureReady && s.pendingFrameResources)s.ServiceFrameResources(perfFrame);
    if(!updateDue && !s.host.PresentationDue(observed)) {
        s.host.WaitUntil(stepWaiting?std::min(observed+std::chrono::milliseconds(1),s.host.PresentationDeadline()):
            std::min(s.simulationClock.Deadline(),s.host.PresentationDeadline()));
        perfTick.outcome=2;
        return true;
    }
    bool reusedPreparation=false;
    if(!captureReady && !updateDue && s.PreparedSceneUnchanged()) {
        s.SettleFrame();
        platform::ScopedNativeDuration measure(s.presentationTiming);
        reusedPreparation=s.host.TrySubmitPreparedFrame();
        // Preserve the display owner's counter for this real render. It is
        // independent of logical time, input sampling and GPU completion.
        if(reusedPreparation)++s.cameras.renderFrameCounter;
    }
    const auto sourceBefore=s.sourceUpdateTiming.totalNanoseconds;
    platform::ScopedNativeDuration sourceMeasure(s.sourceUpdateTiming);
    bool advancedPresentation=false;
    std::uint32_t updates=0,captures=0;
    double captureMilliseconds=0.0,sealMilliseconds=0.0;
    if(!captureReady && !reusedPreparation)for(;;) {
        HP2_STAGE(460);
        advancedPresentation=s.simulationClock.UpdateDue(observed) && hp2::net::StepReady();
        if(advancedPresentation) {
            if(perfTrace)perf::Record(perf::Lane::Game,perf::Event::SimulationStepBegin,perfFrame,
                static_cast<std::uint32_t>(s.clock.worldLoopCounter),static_cast<std::uint32_t>(s.clock.realTimer),
                static_cast<std::uint32_t>(s.clock.worldTimer));
            s.InvalidatePreparedScene();
            HP2_STAGE(461);
            // The previous logical frame stayed unchanged while additional
            // presentations borrowed it. Retire its post-draw mutations once.
            if(s.pendingClockAdvance) {
                HP2_STAGE_DETAIL_SCOPE(4320); // the frame particles' step (sampler marks 43xx inside it)
                Require(worldParticlesAdvance(&s.resources->FX().FrameParticles(),s.clock.realTimeElapsed)==WORLD_SERVICES_OK,
                    "FrameEffects lost its logical update owner");
                if(s.retirePending) {
                    s.deferredAnimations=true;
                    s.deferredAnimationWorldFrames=s.clock.worldTimeFrames;s.deferredAnimationRealFrames=s.clock.realTimeFrames;
                } else {
                    texturePackRegistry.UpdateAnimations(s.resources->Registry().Models(),s.clock.worldTimeFrames,s.clock.realTimeFrames);
                }
                if(s.pendingLegacyRealClock)gameTimeAdvanceRealTime(&s.clock);
                else gameTimeAdvanceNativeRealTime(&s.clock);
                gameTimeAdvanceNativeWorldTime(&s.clock);
                s.pendingClockAdvance=false;
            }
            HP2_STAGE(462);
            if(s.memcards)s.memcards->Service();
            HP2_STAGE(463);
            if(s.launchDisplay)s.profilesOwner.nativeDisplay=*s.launchDisplay;
            const auto& display=s.profilesOwner.nativeDisplay;
            s.host.ApplyDisplaySettings(display.width,display.height,display.fullscreen,display.vsync);
            s.RefreshNativeDisplayGeometry();
            if(s.language.currentLanguage!=s.profilesOwner.currentLanguage)s.language.SetLanguage(s.profilesOwner.currentLanguage);
            const auto* previousSimulation=s.Simulation();
            const bool previouslyInGame=s.flow.inGameFlag!=0;
            HP2_STAGE(464);
            // Network race client: the host's race starts from whichever menu is showing.
            if(hp2::net::Seat()==1 && hp2::net::CurrentPhase()==hp2::net::Phase::Ready && s.screens.active &&
               !previousSimulation && !s.Session() && !s.flow.inGameFlag && s.flow.requestedState==s.flow.currentState) {
                std::vector<std::uint8_t> raceSetup;
                if(hp2::net::TakeRaceSetup(raceSetup) && !frontend::NetRaceClientLaunch(s.profilesOwner,s.setup,raceSetup)) {
                    s.host.RecordSessionEvent("net.race_setup","unreadable: left the session");
                    hp2::net::Leave();
                }
            }
            if(perfTrace)perf::Record(perf::Lane::Game,perf::Event::FlowServiceBegin,perfFrame,
                static_cast<std::uint32_t>(s.flow.currentState),s.flow.inGameFlag?1u:0u,1);
            if(s.flow.requestedState!=s.flow.currentState)s.SettleFrame(); // a state change may retire resources
            s.ServiceFlow();
            if(perfTrace)perf::Record(perf::Lane::Game,perf::Event::FlowServiceEnd,perfFrame,
                static_cast<std::uint32_t>(s.flow.currentState),s.flow.inGameFlag?1u:0u,1);
            HP2_STAGE(465);
            s.host.SetRacePresentation(s.flow.inGameFlag!=0);
            s.RefreshNativeDisplayGeometry();
            if(auto* session=s.Session()) {
                Require(raceCoordinatorExecuteQueuedMessages(session)!=0,"RaceCoordinator queued-message dispatch failed");
                (void)raceCoordinatorCheckForDemoDiscTimeout(session);
                Require(session->result==RC_RESULT_OK,"RaceCoordinator demo timeout failed");
                Require(raceCoordinatorSendMessage(session,3,0)!=0,"RaceCoordinator frame message failed");
            }
            HP2_STAGE(466);
            if(perfTrace)perf::Record(perf::Lane::Game,perf::Event::FlowServiceBegin,perfFrame,
                static_cast<std::uint32_t>(s.flow.currentState),s.flow.inGameFlag?1u:0u,2);
            if(s.flow.requestedState!=s.flow.currentState)s.SettleFrame(); // a state change may retire resources
            s.ServiceFlow();
            if(perfTrace)perf::Record(perf::Lane::Game,perf::Event::FlowServiceEnd,perfFrame,
                static_cast<std::uint32_t>(s.flow.currentState),s.flow.inGameFlag?1u:0u,2);
            HP2_STAGE(467);
            auto* simulation=s.Simulation();auto* session=s.Session();
            if(simulation!=previousSimulation || previouslyInGame!=(s.flow.inGameFlag!=0)) {
                // Loading/retirement is an explicit lifecycle boundary. Its
                // elapsed service time must not become catch-up movement in
                // a newly created race or skip the first visible countdown.
                observed=s.host.FrameTime();s.simulationClock.Reset(observed);
                s.replayStepSeconds=1.0f/60.0f;
                if(perfTrace) {
                    ++s.perfRaceEpoch;
                    perf::Record(perf::Lane::Game,perf::Event::SceneLifecycle,perfFrame,s.perfRaceEpoch,
                        static_cast<std::uint32_t>(s.flow.currentState),s.flow.inGameFlag?1u:0u);
                    perf::Record(perf::Lane::Game,perf::Event::SimulationClockReset,perfFrame,2,s.perfRaceEpoch);
                }
            }
            // Network race: the lockstep starts with the race world, on both machines at its
            // first step, and ends with it.
            if(simulation!=previousSimulation) {
                if(previousSimulation && hp2::net::InRace()) {
                    hp2::net::EndRace();frontend::NetRaceEnded(s.profilesOwner);
                    for(int32_t port=0;port<2;++port)s.input.monitoredTypes[port]=s.netLocalPadTypes[port];
                }
                if(simulation) {
                    hp2::net::BeginRace();
                    // Each machine knows only its own pad: the other seat's port reads unplugged
                    // (type 255), which refuses Resume in the pause menu and differs between the two
                    // machines. Both ports start as the same connected pad on both; a later change of
                    // either pad is a type event and goes through the lockstep like any other.
                    if(hp2::net::InRace())for(int32_t port=0;port<2;++port) {
                        s.netLocalPadTypes[port]=s.input.monitoredTypes[port];
                        s.input.monitoredTypes[port]=0x73;
                    }
                }
                // Which registrations a pad is read for depends on the seat in a network race.
                for(int32_t port=0;port<2;++port)joystickNotifyNativeInputReset(port);
            }
            s.RecordLifecycle(simulation,session);
            HP2_STAGE(468);
            // PAL12F40C gates the application checksum on the live InGameFlag.
            // World owns the in-race checksum; do not duplicate it or consume a
            // second Joylog channel3 record during the same gameplay frame.
            if(!s.flow.inGameFlag)
                applicationVerifyJoylogChecksum(s.checksum,s.joylog,simulation,&s.screens,s.flow);
            HP2_STAGE(469);
            auto* players=s.trackPhase->Players();carFramePlayerDetermineAllInputMaps(players);
            auto* replay=session && session->bindings && session->bindings->replayOwner?&session->bindings->replayOwner->State():nullptr;
            if(replay)replay->owner->DoFancyJoylogDebugging(s.clock,s.joylog);
            const bool restoringFrame=replay && replay->owner->WillRestoreFrame(s.clock);
            const bool sourceJoylog=s.joylog.stream || s.joylog.replaying || s.joylog.recording;
            s.longSteps=s.host.MaximumStepIntervals()>1 && !restoringFrame && !sourceJoylog && !hp2::net::InRace();
            const auto elapsed=restoringFrame ? s.replayStepSeconds:
                static_cast<float>(!s.longSteps ? 1u:hp2::TestActive(hp2::kTestEvenStep) ? 2u:
                    s.simulationClock.IntervalsDue(observed,s.host.MaximumStepIntervals()))/60.0f;
            if(replay && !restoringFrame) {
                // Joylog has no version marker for a different control law.
                // Restored native/PAL replays use their own captured policy.
                replay->steeringPolicy=sourceJoylog ? REPLAY_STEERING_LEGACY:REPLAY_STEERING_TIME_BASED;
            }
            if(sourceJoylog) {
                // The original Joylog has no native clock-version marker.
                // Keep both of its clock domains on the recorded contract.
                s.clock.nativeTimingEnabled=0;s.clock.worldTimerPolicy=GAME_TIME_TIMER_LEGACY;
            } else if(s.sourceJoylogTiming) {
                const auto worldPolicy=s.clock.worldTimerPolicy;
                gameTimeUseNativeTiming(&s.clock);
                if(restoringFrame)s.clock.worldTimerPolicy=worldPolicy;
            }
            s.sourceJoylogTiming=sourceJoylog;s.pendingLegacyRealClock=sourceJoylog;
            Require((s.pendingLegacyRealClock ? gameTimePrepareRealTimestep(&s.clock,elapsed,&s.joylog):
                gameTimePrepareNativeRealTimestep(&s.clock,elapsed,&s.joylog))!=0,"Native real timestep preparation failed");
            s.scheduledStepQuanta=s.clock.realTimeQuantized>0 ? static_cast<std::uint32_t>(s.clock.realTimeQuantized):60u;
            if(!restoringFrame)s.replayStepSeconds=1.0f/60.0f;
            HP2_STAGE(10);HP2_PROFILE_SWITCH(hp2::kProfileSimulation);
            if(IsGameFlowPaused(session)) {gameTimeSetWorldElapsed(&s.clock,0.0f);s.GenerateInput(replay);}
            else if(!session) {gameTimeSetWorldElapsed(&s.clock,s.clock.realTimeElapsed);s.GenerateInput(nullptr);}
            else {
                Require(simulation && replay && session->bindings && session->bindings->startScreens,
                    "Live coordinator has no canonical World/Replay/screen graph");
                worldUpdatePause(&simulation->world->timing,s.clock.realTimeElapsed);
                if(worldIsPaused(&simulation->world->timing)) {gameTimeSetWorldElapsed(&s.clock,0.0f);s.GenerateInput(replay);}
                else {
                    replay->owner->BeginFrame(s.clock,session->bindings->startScreens->services);
                    if(replay->replayPausedThisFrame) {gameTimeSetWorldElapsed(&s.clock,0.0f);s.GenerateInput(replay);}
                    else {
                        WorldStepOptions options{replay->recording,replay->restoring,0,0,0};
                        WorldStepIO io{replay,
                            [](void* context,int bits,int channel,int32_t* value) {
                                auto& source=*static_cast<ReplayManager*>(context);
                                *value=static_cast<int32_t>(replayManagerRead(&source,static_cast<uint32_t>(bits),static_cast<uint32_t>(channel)));
                                return source.stream && source.stream->result==BIT_STREAM_OK?1:0;},
                            [](void* context,int32_t value,int bits,int channel) {
                                replayManagerWrite(static_cast<ReplayManager*>(context),static_cast<uint32_t>(value),
                                    static_cast<uint32_t>(bits),static_cast<uint32_t>(channel));},
                            [](void*){return hp2NativeTickerSource();},
                            [](void*,uint32_t from,uint32_t to){return platform::tickerMilliseconds(from,to);}};
                        float worldElapsed{},recordedElapsed{};
                        Require(worldGetNativeTimestep(&simulation->world->timing,&s.clock,&options,&io,&worldElapsed,&recordedElapsed)==WORLD_STEP_OK,
                            "Source World timestep/replay stream failed");
                        if(options.replaying && recordedElapsed>0.0f) {
                            s.replayStepSeconds=recordedElapsed;
                            // This is the file's unscaled timestep. Changing the
                            // presentation rate cannot consume its frames faster.
                            s.scheduledStepQuanta=static_cast<std::uint32_t>(gameTimeQuantizeElapsed(recordedElapsed));
                        }
                        gameTimeSetWorldElapsed(&s.clock,worldElapsed);s.GenerateInput(replay);
                        const auto stepResult=worldDoTimestep(simulation,worldElapsed);
                        if(stepResult!=WORLD_SIMULATION_OK) {
                            // Report actual owner results without replacing a failure
                            // with a successful step or attributing a global collision
                            // failure to the last Car visited by the source loops.
                            auto detail=std::string("Original World timestep failed (world=")+
                                std::to_string(static_cast<int>(stepResult));
                            if(const auto* field=simulation->stateFailure.field) {
                                // Read the same failed owner once, before lengthy service
                                // counters. Do not recompute derived state on an error path.
                                const auto index=simulation->stateFailure.car;
                                detail+=", state_phase="+std::string(stepResult==WORLD_SIMULATION_REPLAY_FAILURE?
                                    "before_replay":"after_step");
                                detail+=", state_field="+std::string(field);
                                detail+=", state_element="+std::to_string(simulation->stateFailure.element);
                                detail+=", state_car="+std::to_string(index);
                                detail+=", loop="+std::to_string(s.clock.worldLoopCounter);
                                if(index>=0 && index<simulation->world->totalCars)
                                    if(const auto* car=simulation->world->carTable[index]) {
                                        detail+=", state_driver_number="+std::to_string(car->driverNumber);
                                        if(static_cast<std::size_t>(index)<simulation->frameCount && simulation->drivers)
                                            if(const auto* driver=simulation->drivers[index])
                                                detail+=", state_driver_kind="+std::to_string(static_cast<int>(driver->kind));
                                    }
                            }
                            if(simulation->collisions) {
                                detail+=", collision="+std::to_string(static_cast<int>(simulation->collisions->result));
                                if(const auto* objects=simulation->collisions->objects) {
                                    detail+=", objects_occupied="+std::to_string(objects->occupiedObjects);
                                    detail+=", objects_capacity="+std::to_string(objects->totalObjectCapacity);
                                    detail+=", objects_simulating="+std::to_string(objects->simulatingCount);
                                }
                                if(const auto* impact=simulation->collisions->contactAudio) {
                                    detail+=", impact_audio_registered="+std::to_string(impact->registered);
                                    detail+=", impact_audio_enabled="+std::to_string(
                                        impact->audio && impact->audio->enabled?*impact->audio->enabled:-1);
                                }
                            }
                            if(stepResult==WORLD_SIMULATION_DRIVER_FAILURE || stepResult==WORLD_SIMULATION_MOVEMENT_FAILURE ||
                                stepResult==WORLD_SIMULATION_FRAME_FAILURE) {
                                const auto index=simulation->failedCar;
                                detail+=", car="+std::to_string(index);
                                if(index>=0 && static_cast<std::size_t>(index)<simulation->frameCount && simulation->drivers)
                                    if(const auto* driver=simulation->drivers[index]) {
                                        detail+=", driver_kind="+std::to_string(static_cast<int>(driver->kind));
                                        detail+=", driver_result="+std::to_string(static_cast<int>(driver->result));
                                        const DriverAIBase* base=nullptr;
                                        const AIControls* input=nullptr;
                                        int ownerResult=-1;
                                        if(driver->kind==CAR_DRIVER_AI && driver->owner.ai) {
                                            base=&driver->owner.ai->base;input=&driver->owner.ai->input;
                                            ownerResult=driver->owner.ai->result;
                                        } else if(driver->kind==CAR_DRIVER_TRAFFIC && driver->owner.traffic) {
                                            base=&driver->owner.traffic->base;input=&driver->owner.traffic->input;
                                            ownerResult=driver->owner.traffic->result;
                                        }
                                        if(base) {
                                            // Observe the failing owners directly. Do not refresh a
                                            // route, invoke a controller, or mutate the recorded fault.
                                            detail+=", driver_owner_result="+std::to_string(ownerResult);
                                            detail+=", driver_base_result="+std::to_string(static_cast<int>(base->result));
                                            detail+=", driver_input_result="+std::to_string(input?static_cast<int>(input->result):-1);
                                            detail+=", driver_action_kind="+std::to_string(base->action?base->action->kind:-1);
                                            if(base->currentRoad) {
                                                detail+=", driver_road_group="+std::to_string(base->currentRoad->group?base->currentRoad->group->id:-1);
                                                detail+=", driver_pose_group="+std::to_string(base->currentRoad->recovery.recoveryPose?
                                                    base->currentRoad->recovery.recoveryPose->groupId:-1);
                                            }
                                        }
                                    }
                                if(index>=0 && static_cast<std::size_t>(index)<simulation->frameCount && simulation->frames) {
                                    const auto* failed=simulation->frames[index];
                                    if(failed) {
                                        detail+=", frame="+std::to_string(static_cast<int>(failed->result));
                                        if(failed->movement)detail+=", movement="+
                                            std::to_string(static_cast<int>(failed->movement->result));
                                        if(const auto* player=failed->environment.player) {
                                            detail+=", player_result="+std::to_string(player->result);
                                            detail+=", player_cinematic_state="+std::to_string(player->movement.steeringFeedbackBusy);
                                            if(const auto* registry=player->registry) {
                                                detail+=", driving_line_gate="+(registry->enableVisibleDrivingLine ?
                                                    std::to_string(*registry->enableVisibleDrivingLine):std::string("unbound"));
                                                if(registry->sessionState)detail+=", session_state="+
                                                    std::to_string(*registry->sessionState);
                                            }
                                        }
                                    }
                                }
                            }
                            detail+=")";
                            if(s.demoReplay.active)s.demoReplay.RecordSessionEvent("demo.world_error",nullptr,detail.c_str());
                            throw std::runtime_error(detail);
                        }
                    }
                    replayManagerEndFrame(replay,&s.clock);
                }
            }
            HP2_STAGE(20);HP2_PROFILE_SWITCH(hp2::kProfileMenusCameras);
            s.soundClock.ticks=static_cast<uint32_t>(s.clock.realTimer);
            HP2_STAGE(21);
            MenuSystemTick(&s.screens);
            HP2_STAGE(22);
            s.trackPhase->ServicePresentation(s.flow,s.profilesOwner);
            carFramePlayerUpdateNonGameStateAll(players);
            // PAL12F58C..12F5A8 updates the existing RC+2C ReplayScreen after the
            // Player HUD and before camera movers. Tick is a separate RC message.
            if(session)raceCoordinatorUpdateReplayScreen(*session);
            if(simulation)Require(carViewMoversAdvance(s.trackPhase->ViewMovers(),s.clock.realTimeElapsed)==CAR_VIEW_MOVER_OK,
                "Source camera coordinator update failed");
            // Seeded test runs: each pre-race camera cut, by world loop (the green light waits
            // for the last one; a cross-platform comparison shows where the two part).
            if(session && session->preRaceCamera && hp2::testRaceSeed.load(std::memory_order_relaxed)) {
                const auto& pre=session->preRaceCamera->state.preRace;
                const std::uint32_t key=static_cast<std::uint32_t>(pre.shownCount)<<8|static_cast<std::uint32_t>(pre.finished);
                if(key!=s.lastPreRaceKey) {
                    s.lastPreRaceKey=key;
                    char line[120];
                    std::snprintf(line,sizeof(line),"loop=%d shown=%d car=%d camera=%d finished=%d",
                        s.clock.worldLoopCounter,pre.shownCount,pre.carIndex,pre.cameraIndex,pre.finished);
                    s.host.RecordSessionEvent("camera.prerace",line);
                }
            }
            // UpdateCameraMovers15EF28 advances the top concrete CameraMover of ten
            // views. C++ dispatch targets the actual owner, never a replacement pose.
            for(auto& screen:s.cameras.screens)if(screen.last)
                Require(carCinematicAdvanceOwned(screen.last)==CAR_CINEMATIC_OK,"Active camera mover update failed");
            HP2_STAGE(23);HP2_PROFILE_SWITCH(hp2::kProfileSound);
            s.AudioResult(soundUpdate(s.soundBindings,s.trackPhase->Simulation(),s.speechStream,s.profilesOwner,s.parameters,s.flow,&s.joylog),"Original sound frame");
            HP2_PROFILE_SWITCH(hp2::kProfileAudioPump);
            if(s.audioOpened)s.AudioResult(s.host.PumpAudio(s.sound),"Physical audio frame");
            HP2_STAGE(24);HP2_PROFILE_SWITCH(hp2::kProfileTick);
            joystickUpdatePortRumblers(s.input,s.clock);
            for(int32_t port=0;port<2;++port)if(s.input.pendingMotorDirty[port]) {
                s.host.SetRumble(port,s.input.pendingMotorBytes[port][0],s.input.pendingMotorBytes[port][1]);s.input.pendingMotorDirty[port]=0;
            }
            if(simulation)carCameraShakeAdvance(s.trackPhase->ViewMovers()->environment.shake,s.clock.realTimeElapsed);
            // Temporal driver state belongs to the same logical update as
            // input and cameras. Every visible view samples this prepared
            // pose; extra presentations and culling never advance its clock.
            if(simulation && simulation->world)
                for(std::int32_t index=0;index<simulation->world->totalCars;++index)
                    if(auto* car=simulation->world->carTable[index])
                        if(car->visual)carDriverVisualAdvance(car->visual);
            s.pendingClockAdvance=true;
            HP2_STAGE(25);
            s.simulationClock.CompleteStep(s.longSteps && hp2::TestActive(hp2::kTestEvenStep) ? 1u:s.scheduledStepQuanta);
            // Cross-platform determinism check (test runs with a race seed): once a second of
            // world time, the random states and a byte-order-independent hash of every car.
            // Two platforms racing the same seed must log the same lines. Seeded test runs also log
            // every 10 loops, with every car, over the race's first 10 s (world loops 600..1200,
            // the scripted start is at 600: joystick.cpp), where a cross-platform drift shows first.
            // kSimCheckEveryLoop*: a window logged on every loop, with raw velocity and wheel-spin bits,
            // to find the step where a drift begins (off: -1). Runs 148-149 used 3300..3320 and found
            // newlib's sqrtf (src/host/ps3/ps3_math.c).
            constexpr std::int32_t kSimCheckEveryLoopFrom=-1,kSimCheckEveryLoopTo=-1;
            const bool testEveryLoop=hp2::testRaceSeed.load(std::memory_order_relaxed)!=0 &&
                s.clock.worldLoopCounter>=kSimCheckEveryLoopFrom && s.clock.worldLoopCounter<=kSimCheckEveryLoopTo;
            const bool testFineWindow=testEveryLoop || (hp2::testRaceSeed.load(std::memory_order_relaxed)!=0 &&
                s.clock.worldLoopCounter>=600 && s.clock.worldLoopCounter<=1200);
            if(simulation && simulation->world && (hp2::testRaceSeed.load(std::memory_order_relaxed) || hp2::net::InRace()) &&
               (s.clock.worldLoopCounter%60==0 || (testFineWindow && s.clock.worldLoopCounter%10==0) || testEveryLoop) &&
               s.clock.worldLoopCounter!=s.lastSimCheckLoop) {
                s.lastSimCheckLoop=s.clock.worldLoopCounter;
                const World* world=simulation->world;
                std::uint32_t hash=2166136261u;
                const auto mix=[&hash](std::uint32_t value) {
                    for(int shift=0;shift<32;shift+=8)hash=(hash^((value>>shift)&0xffu))*16777619u;
                };
                mix(static_cast<std::uint32_t>(world->totalCars));
                for(std::int32_t index=0;index<world->totalCars;++index) {
                    const Car* car=world->carTable[index];
                    if(!car) {mix(0xffffffffu);continue;}
                    for(int axis=0;axis<3;++axis) {
                        std::uint32_t bits{};std::memcpy(&bits,&car->position[axis],sizeof(bits));mix(bits);
                    }
                    mix(static_cast<std::uint32_t>(carCalculateDebugChecksum(car)));
                }
                char detail[400];
                std::snprintf(detail,sizeof(detail),"loop=%d world_timer=%d cars=%d rng=%08x sim_rng=%08x cars_hash=%08x",
                    s.clock.worldLoopCounter,s.clock.worldTimer,world->totalCars,
                    static_cast<unsigned>(vectorDefaultRandomState),
                    static_cast<unsigned>(world->simulationRandomState),static_cast<unsigned>(hash));
                s.host.RecordSessionEvent("sim.check",detail);
                hp2::net::RecordCheck(static_cast<std::uint32_t>(s.clock.worldLoopCounter),hash);
                // HP2_SIM_CHECK_CARS (test runs): one line per car too, to find which car differs.
                static const bool perCar=std::getenv("HP2_SIM_CHECK_CARS")!=nullptr;
                if(perCar || testFineWindow)for(std::int32_t index=0;index<world->totalCars;++index)if(const Car* car=world->carTable[index]) {
                    std::uint32_t bits[3]{};std::memcpy(bits,car->position,sizeof(bits));
                    std::snprintf(detail,sizeof(detail),"loop=%d slot=%d driver=%d pos=%.6f,%.6f,%.6f bits=%08x,%08x,%08x sum=%08x",
                        s.clock.worldLoopCounter,index,car->driverNumber,
                        static_cast<double>(car->position[0]),static_cast<double>(car->position[1]),static_cast<double>(car->position[2]),
                        static_cast<unsigned>(bits[0]),static_cast<unsigned>(bits[1]),static_cast<unsigned>(bits[2]),
                        static_cast<unsigned>(carCalculateDebugChecksum(car)));
                    // Every-loop window: hashes of the movement state's groups, to see which differs first.
                    const auto* movement=static_cast<const CarMovement*>(car->movement);
                    if(testFineWindow && movement && movement->bindings.state) {
                        const auto& v=*movement->bindings.state;
                        const auto group=[](const void* data,std::size_t size) { // 32-bit words: byte-order independent
                            std::uint32_t h=2166136261u;const auto* b=static_cast<const unsigned char*>(data);
                            for(std::size_t i=0;i+4<=size;i+=4){std::uint32_t w;std::memcpy(&w,b+i,4);h^=w;h*=16777619u;}
                            return static_cast<unsigned>(h);
                        };
                        const std::size_t used=std::strlen(detail);
                        std::snprintf(detail+used,sizeof(detail)-used,
                            " vel=%08x ori=%08x ang=%08x wspin=%08x wload=%08x susp=%08x slip=%08x",
                            group(v.velocity,sizeof(float)*3),group(v.orientation,sizeof(v.orientation)),
                            group(v.angularVelocity,sizeof(float)*3),group(v.wheelAngularVelocity,sizeof(v.wheelAngularVelocity)),
                            group(v.wheelNormalLoad,sizeof(v.wheelNormalLoad)),group(v.suspensionTravel,sizeof(v.suspensionTravel)),
                            group(v.wheelSlip,sizeof(v.wheelSlip)));
                        if(testEveryLoop) { // raw bits: velocity xyz, wheel spin 0..3
                            std::uint32_t r[7];std::memcpy(r,v.velocity,12);std::memcpy(r+3,v.wheelAngularVelocity,16);
                            const std::size_t at=std::strlen(detail);
                            std::snprintf(detail+at,sizeof(detail)-at," raw=%08x,%08x,%08x|%08x,%08x,%08x,%08x",
                                static_cast<unsigned>(r[0]),static_cast<unsigned>(r[1]),static_cast<unsigned>(r[2]),static_cast<unsigned>(r[3]),
                                static_cast<unsigned>(r[4]),static_cast<unsigned>(r[5]),static_cast<unsigned>(r[6]));
                        }
                    }
                    s.host.RecordSessionEvent("sim.car",detail);
                }
            }
            ++updates;HP2_COUNT(hp2::kCountSteps,1);
            perfTick.updates=updates;
            if(perfTrace) {
                const std::uint32_t context=(s.flow.inGameFlag?1u:0u) |
                    ((simulation && worldIsPaused(&simulation->world->timing))?2u:0u) |
                    (restoringFrame?4u:0u) | ((replay && replay->recording)?8u:0u) |
                    ((replay && replay->replayPausedThisFrame)?16u:0u) | (sourceJoylog?32u:0u) |
                    (s.clock.nativeTimingEnabled?64u:0u) | (s.demoReplay.active?128u:0u);
                perf::Record(perf::Lane::Game,perf::Event::SceneContext,perfFrame,
                    static_cast<std::uint32_t>(s.parameters.selectedScenario),
                    static_cast<std::uint32_t>(session?session->state:-1),context);
                std::uint32_t realElapsed{},worldElapsed{};
                std::memcpy(&realElapsed,&s.clock.realTimeElapsed,sizeof(realElapsed));
                std::memcpy(&worldElapsed,&s.clock.worldTimeElapsed,sizeof(worldElapsed));
                perf::Record(perf::Lane::Game,perf::Event::SimulationStepSchedule,perfFrame,
                    s.scheduledStepQuanta,realElapsed,worldElapsed);
                // Clock advancement is deliberately deferred to the following logical step.
                perf::Record(perf::Lane::Game,perf::Event::SimulationStepEnd,perfFrame,
                    static_cast<std::uint32_t>(s.clock.worldLoopCounter),static_cast<std::uint32_t>(s.clock.realTimer),
                    static_cast<std::uint32_t>(s.clock.worldTimer));
            }
        }
        // The same observed deadline controls both catch-up and submission.
        // A superseded step still runs ordered display-side state changes.
        HP2_STAGE(30);
        // A due step that waits for the other machine's events (network race) is not catching up:
        // otherwise this loop captures again and again without a step and the tick never returns
        // to Poll, which receives those events (host and client both hung, 2026-12-04).
        const bool catchingUp=s.simulationClock.UpdateDue(observed) && !evenStep && hp2::net::StepKnown();
        s.SettleFrame();
        Require(s.frame->State()==EcstasyFrame::Phase::Complete || s.frame->Commands().empty(),"Previous CPU frame capture is still live");
        if(s.frame->State()==EcstasyFrame::Phase::Complete)s.frame->BeginNextFrame();
        else Require(s.frame->State()==EcstasyFrame::Phase::Building && s.frame->Commands().empty(),"Previous CPU frame capture is still live");
        s.flowBindings.renderFrame=s.frame.get();
        EcstasySceneBindings scene{s.cameras,s.ui,s.trackPhase.get(),&s.flow,&s.parameters,&s.flow.currentState,&s.clock,&s.frontendFrame,&s.screens};
        scene.environmentMap=s.environmentMap.get();scene.effects=&s.resources->FX();
        scene.advancePresentation=advancedPresentation;scene.deferPresentationUpdates=true;
        s.RememberPreparedScene();
        const auto* renderSession=s.Session();
        scene.retainPausedScenery=s.preparedSceneValid && renderSession->state==RC_STATE_PAUSE;
        // HP2_TEST_NO_GEOMETRY (test runs): every capture in a race session takes the
        // superseded path. A run compared with a normal one shows whether that path changes
        // any game state; both need the same HP2_RACE_SEED, since the random state behind the
        // quick race's pick is seeded from the clock. The menus keep their normal captures:
        // the comparison is about racing.
        static const bool testNoGeometry=std::getenv("HP2_TEST_NO_GEOMETRY")!=nullptr;
        scene.emitGeometry=!(catchingUp && !hp2::testFullCatchUpCaptures.load(std::memory_order_relaxed)) &&
            !(testNoGeometry && renderSession);
        // PS3 profile (run 79): a superseded capture and its seal in a bucket of their own.
        HP2_PROFILE_SWITCH(hp2::kProfileTick);
        hp2::ProfileSupersededCapture(!scene.emitGeometry);
        const std::uint32_t perfCaptureFlags=(scene.emitGeometry?1u:0u)|(catchingUp?2u:0u);
        if(perfTrace)perf::Record(perf::Lane::Game,perf::Event::CaptureBegin,perfFrame,updates,captures+1,perfCaptureFlags);
        const auto captureStarted=std::chrono::steady_clock::now();
        HP2_STAGE(40);
        if(perfTrace && scene.emitGeometry) {
            const auto* observedSimulation=s.Simulation();
            const auto* observedWorld=observedSimulation?observedSimulation->world:nullptr;
            perf::Record(perf::Lane::Game,perf::Event::SceneWorkload,perfFrame,
                observedWorld?static_cast<std::uint32_t>(observedWorld->totalCars):0,
                hp2::testRaceSeed.load(std::memory_order_relaxed),
                hp2::testAutopilot.load(std::memory_order_relaxed)?1u:0u);
            // A location cue only: world table slot zero is not necessarily the player.
            if(observedWorld && observedWorld->totalCars>0 && observedWorld->carTable[0]) {
                std::uint32_t xyz[3]{};
                std::memcpy(xyz,observedWorld->carTable[0]->position,sizeof(xyz));
                perf::Record(perf::Lane::Game,perf::Event::ScenePosition,perfFrame,xyz[0],xyz[1],xyz[2]);
            }
        }
        EcstasyDisplayFrame(scene,*s.frame);
        if(perfTrace)perf::Record(perf::Lane::Game,perf::Event::CaptureEnd,perfFrame,updates,captures+1,perfCaptureFlags);
        const auto sealStarted=std::chrono::steady_clock::now();
        HP2_STAGE(41);HP2_PROFILE_SWITCH(hp2::kProfileSeal);
        if(perfTrace)perf::Record(perf::Lane::Game,perf::Event::SealBegin,perfFrame,updates,captures+1,perfCaptureFlags);
        s.frame->KeepDrawOrderIndirect(s.host.ConsumesDrawOrder());
        s.frame->Seal();
        if(perfTrace)perf::Record(perf::Lane::Game,perf::Event::SealEnd,perfFrame,updates,captures+1,perfCaptureFlags);
        HP2_STAGE(438);HP2_PROFILE_SWITCH(hp2::kProfileTick);
        hp2::ProfileSupersededCapture(false);
        const auto sealCompleted=std::chrono::steady_clock::now();
        captureMilliseconds+=std::chrono::duration<double,std::milli>(sealStarted-captureStarted).count();
        sealMilliseconds+=std::chrono::duration<double,std::milli>(sealCompleted-sealStarted).count();
        ++captures;HP2_COUNT(hp2::kCountCaptures,1);
        perfTick.captures=captures;
        // Bound work per host call while carrying outstanding logical steps
        // forward. This capture cannot take the submission path below.
        if(catchingUp && updates<8u) {
            HP2_STAGE(470);
            s.InvalidatePreparedScene();
            HP2_STAGE(471);
            s.ServiceFrameResources(perfFrame);
            HP2_STAGE(472);
            continue;
        }
        break;
    }
    sourceMeasure.Finish();
    HP2_STAGE(45);
    const auto capturedUpdateMs=static_cast<double>(s.sourceUpdateTiming.totalNanoseconds-sourceBefore)*1.0e-6;
    const bool simulationBehind=s.simulationClock.UpdateDue(observed) && !evenStep && hp2::net::StepKnown(); // see catchingUp
    if(!reusedPreparation && (simulationBehind || !s.host.PresentationDue(s.host.FrameTime()))) {
        // Keep the sealed scene when the cap is the only reason to wait. A new
        // logical step retires it before advancing any of its resource owners.
        // When behind, drain the logical steps before blocking on the GPU.
        s.deferredPresentationCpuMilliseconds+=capturedUpdateMs;
        s.deferredCaptureMilliseconds+=captureMilliseconds;s.deferredSealMilliseconds+=sealMilliseconds;
        s.deferredLogicalUpdates+=updates;s.deferredSceneCaptures+=captures;
        s.pendingFrameResources=s.pendingFrameResources || advancedPresentation;
        if(simulationBehind) {
            s.InvalidatePreparedScene();
            if(s.pendingFrameResources)s.ServiceFrameResources(perfFrame);
        } else {
            s.host.WaitUntil(std::min(s.simulationClock.Deadline(),s.host.PresentationDeadline()));
        }
        perfTick.outcome=simulationBehind?3u:4u;
        return !s.demo.ExitRequested();
    }
    if(!reusedPreparation) {
        HP2_STAGE(50);HP2_PROFILE_SWITCH(hp2::kProfilePresent);
        s.frame->DeferStripCompletion(s.host.SubmitRetiresLater());
        platform::ScopedNativeDuration measure(s.presentationTiming);s.host.SubmitFrame(*s.frame);
        s.retirePending=s.host.SubmitRetiresLater();
        if(s.retirePending && !hp2::frameRetireBarrier) {
            hp2::frameRetireBarrierContext=&s;
            hp2::frameRetireBarrier=[](void* runtime) {static_cast<ApplicationRuntime::Storage*>(runtime)->SettleFrame();};
        }
        HP2_PROFILE_SWITCH(hp2::kProfileTick);
        hp2::AdvanceAbFrame(); // PS3 A/B (rsx_debug X): the next frame's variant
    }
    // Native timings have separate clock domains. CPU work includes capture,
    // Gather and recording/submission; waiting and presentation are reported
    // separately. GPU time is from the preceding completed Vulkan submission,
    // never the wall time spent by the CPU inside SubmitFrame.
    EcstasyVulkanFrameStatistics renderTiming{};
    const bool hasRenderTiming=s.host.ReadRenderStatistics(renderTiming);
    // Preserve the legacy aggregate, but expose display capture and Seal
    // separately. The residual includes input, simulation, camera/audio,
    // resource service and frame retirement; it is not physics time alone.
    // Canceled/deferred captures belong to the next submitted window too.
    const auto updateMs=capturedUpdateMs+s.deferredPresentationCpuMilliseconds;
    const auto captureMs=captureMilliseconds+s.deferredCaptureMilliseconds;
    const auto sealMs=sealMilliseconds+s.deferredSealMilliseconds;
    const auto logicalUpdates=updates+s.deferredLogicalUpdates;
    const auto sceneCaptures=captures+s.deferredSceneCaptures;
    s.deferredPresentationCpuMilliseconds=0.0;
    s.deferredCaptureMilliseconds=0.0;s.deferredSealMilliseconds=0.0;
    s.deferredLogicalUpdates=0;s.deferredSceneCaptures=0;
    applicationGpuTimingAvailable=hasRenderTiming && renderTiming.gpuTimeAvailable;
    if(s.clock.realTimeFrames>0 && (s.clock.realTimeFrames&8)!=((s.clock.realTimeFrames-1)&8)) {
        const auto rate=[](double milliseconds) {return static_cast<float>(1000.0/std::max(milliseconds,0.001));};
        applicationPreviousCpuFrameRate=rate(updateMs+renderTiming.gatherMilliseconds+renderTiming.recordSubmitMilliseconds);
        applicationPreviousGpuFrameRate=applicationGpuTimingAvailable?rate(renderTiming.gpuMilliseconds):0.0f;
    }
    if(hasRenderTiming) {
        ++s.renderTimedFrames;s.renderUpdateMs+=updateMs;
        s.renderCaptureMs+=captureMs;s.renderSealMs+=sealMs;
        s.renderLogicalUpdates+=logicalUpdates;s.renderSceneCaptures+=sceneCaptures;
        s.renderPreparedFrames+=renderTiming.reusedPreparation?1u:0u;
        s.renderGatherMs+=renderTiming.gatherMilliseconds;s.renderFenceMs+=renderTiming.fenceWaitMilliseconds;
        s.renderSubmitMs+=renderTiming.recordSubmitMilliseconds;s.renderPresentMs+=renderTiming.presentMilliseconds;
        if(renderTiming.gpuTimeAvailable && renderTiming.completedGpuFrame!=s.lastCompletedGpuFrame) {
            ++s.gpuTimedFrames;s.renderGpuMs+=renderTiming.gpuMilliseconds;
            s.lastCompletedGpuFrame=renderTiming.completedGpuFrame;
        }
        const auto timingObserved=s.host.FrameTime();
        if(timingObserved-s.renderTimingWindowStart>=std::chrono::seconds(5)) {
            const auto count=static_cast<double>(s.renderTimedFrames);
            const auto windowMilliseconds=std::chrono::duration<double,std::milli>(timingObserved-s.renderTimingWindowStart).count();
            char detail[768]{};
            std::snprintf(detail,sizeof(detail),
                "frames=%llu cpu_update_ms=%.3f cpu_gather_ms=%.3f cpu_submit_ms=%.3f fence_wait_ms=%.3f present_ms=%.3f gpu_ms=%.3f gpu_samples=%llu gpu_completed_frame=%llu hud_fps=%.2f hud_frame_ms=%.3f "
                "cpu_update_only_ms=%.3f cpu_capture_ms=%.3f cpu_seal_ms=%.3f logical_updates=%llu scene_captures=%llu window_ms=%.3f prepared_frames=%llu",
                static_cast<unsigned long long>(s.renderTimedFrames),s.renderUpdateMs/count,s.renderGatherMs/count,
                s.renderSubmitMs/count,s.renderFenceMs/count,s.renderPresentMs/count,
                s.gpuTimedFrames?s.renderGpuMs/static_cast<double>(s.gpuTimedFrames):0.0,
                static_cast<unsigned long long>(s.gpuTimedFrames),static_cast<unsigned long long>(s.lastCompletedGpuFrame),
                applicationFrameTiming.framesPerSecond,applicationFrameTiming.frameMilliseconds,
                std::max(0.0,s.renderUpdateMs-s.renderCaptureMs-s.renderSealMs)/count,
                s.renderCaptureMs/count,s.renderSealMs/count,
                static_cast<unsigned long long>(s.renderLogicalUpdates),
                static_cast<unsigned long long>(s.renderSceneCaptures),windowMilliseconds,
                static_cast<unsigned long long>(s.renderPreparedFrames));
            s.host.RecordSessionEvent("render.timing_window",detail);
            s.renderTimingWindowStart=timingObserved;s.renderTimedFrames=0;s.gpuTimedFrames=0;
            s.renderUpdateMs=0.0;s.renderCaptureMs=0.0;s.renderSealMs=0.0;
            s.renderLogicalUpdates=0;s.renderSceneCaptures=0;s.renderPreparedFrames=0;
            s.renderGatherMs=0.0;s.renderFenceMs=0.0;
            s.renderSubmitMs=0.0;s.renderPresentMs=0.0;s.renderGpuMs=0.0;
        }
    }

    Require(s.retirePending || s.frame->State()==EcstasyFrame::Phase::Complete,"Physical presenter did not retire the CPU frame capture");
    if(advancedPresentation || s.pendingFrameResources)s.ServiceFrameResources(perfFrame);
    if(s.preparedSceneValid && !s.PreparedSceneUnchanged())s.InvalidatePreparedScene();
    // No PAL/NTSC wait: presentation follows the physical backend/VSync.
    // Observe its complete wall interval, including resource and device waits.
    const auto completed=s.host.FrameTime();
    if(s.presentationTimingEpoch!=s.host.PresentationTimingEpoch()) {
        // Reset only on a physical window-resume epoch, never an active stall.
        s.presentationTimingEpoch=s.host.PresentationTimingEpoch();
        s.InvalidatePreparedScene();
        s.frameTiming.Reset(completed);s.simulationClock.Reset(completed);applicationFrameTiming={};
        if(perfTrace)perf::Record(perf::Lane::Game,perf::Event::SimulationClockReset,perfFrame,3,s.perfRaceEpoch);
    } else if(s.frameTiming.Observe(completed,hasRenderTiming?&renderTiming:nullptr,updateMs)) {
        applicationFrameTiming=s.frameTiming.Read();
    }
    perfTick.outcome=reusedPreparation?5u:6u;
    return !s.demo.ExitRequested();
}

std::exception_ptr ApplicationRuntime::ShutdownNoThrow() noexcept
{
    using namespace frontend;auto& s=*storage_;
    if(s.shutdownComplete || s.shutdownStarted)return s.shutdownFailure;
    s.shutdownStarted=true;
    s.InvalidatePreparedScene();
    s.host.RecordSessionEvent("shutdown.begin","terminal owner retirement");
    if(s.resources) {
        s.resources->Registry().Models().fixupsBlocked=1;
        s.resources->Loader().BeginShutdown();
        carLoader.BeginShutdown(s.resources->Loader());
        for(auto* pack:texturePackRegistry.packs)
            if(&pack->CatalogueRoot()==&s.resources->Registry().Models())pack->BeginShutdown();
    }
    // Close/join the actual consumer while all borrowed buffers still live.
    // Cancellation rejects retained commands; it never manufactures an ACK.
    if(s.audioOpened)s.Retire("Physical audio shutdown",[&] {
        s.AudioResult(s.host.CloseAudio(s.sound),"Physical audio shutdown");s.audioOpened=false;
    });
    if(s.audioBound)s.RetireAudio("Audio request cancellation",[&] {
        return s.sound.CancelDeviceRequestsAfterClose();
    });
    s.Retire("CPU frame cancellation",[&] {
        s.SettleFrame();
        Require(s.frame->State()!=EcstasyFrame::Phase::Submitted,
            "Shutdown precedes retirement of the submitted CPU frame capture");
        if(s.frame->State()!=EcstasyFrame::Phase::Complete)s.frame->CancelBeforeSubmit();
    });
    s.Retire("Pending frontend frame",[&]{s.frontendFrame.Clear();});
    s.Retire("Pending UI submissions",[&]{s.renderer.CompleteSubmissions();});
    s.Retire("Active screen",[&]{if(s.screens.active)s.screens.ChangeToScreen(nullptr,false);});
    s.screens.active=nullptr;
    s.Retire("Input callbacks",[&] {
        while(s.input.count) {
            const auto registration=s.input.registrations[s.input.count-1];
            Require(gameInputUnregister(&s.input,registration.device,registration.event)!=0,
                "Terminal input callback has no registered owner");
        }
    });
    if(s.menusBound) {
        s.Retire("Campaign screen",[]{UnbindCampaignScreen();});
        s.Retire("Memcard screens",[]{UnbindMemcardScreens();});
        s.Retire("Car selection",[]{UnbindSelectCarScreen();});
        s.Retire("Track selection",[]{UnbindTrackSelectScreen();});
        s.Retire("Credits",[]{UnbindCreditsScreens();});
        s.Retire("Frontend startup",[]{UnbindFrontendStartup();});
        s.Retire("Main menu",[]{UnbindMainMenuScreen();});
        s.menusBound=false;s.mainMenuBound=false;
    } else if(s.mainMenuBound) {
        s.Retire("Main menu",[]{UnbindMainMenuScreen();});s.mainMenuBound=false;
    }
    // The authorized profile write joins in the owner destructor. Do not
    // dispatch its queued UI continuation during terminal cleanup.
    s.memcards.reset();
    if(s.movie)s.RecordCleanupFailure("Movie",s.movie->Shutdown());
    // Gameplay borrows these screens/backgrounds. Retire it before deleting
    // their owners, but retain phase fileBindings until all reads are joined.
    if(s.trackPhase)s.RecordCleanupFailure("Track phase",s.trackPhase->Close());
    if(s.frontendPhase)s.RecordCleanupFailure("Frontend phase",s.frontendPhase->Close());
    s.loadingAnimation.reset();s.screens.loadingAnimation=nullptr;
    s.background.reset();s.help.reset();s.screenStorage.clear();
    for(auto& popup:s.popups)popup.reset();
    s.screens.background=nullptr;s.screens.help=nullptr;s.screens.popups.fill(nullptr);
    s.screens.movieTextures={};s.screens.movieFilename.clear();s.screens.overrideHelpItems=nullptr;
    s.screens.root.next=s.screens.root.previous=&s.screens.root;
    if(s.resources) {
        s.Retire("Flailer strips",[&]{s.resources->Registry().Flailer().DeleteAllStrips();});
        s.RecordCleanupFailure("Resource loader",s.resources->Loader().Shutdown());
    }
    s.trackPhase.reset();s.frontendPhase.reset();s.global=nullptr;
    if(s.languageInitialized) {
        if(s.speechBound && s.language.textEnabled)
            s.RetireSpeech("Localized speech cleanup",[&]{return soundUnloadLocalizedSpeech(s.speechStream);});
        s.Retire("Language",[&]{s.language.Close();s.languageInitialized=false;});
    }
    if(s.speechBound) {
        auto* speech=worldSpeechGetInstance();
        speech->messages=nullptr;speech->streamedAudio=nullptr;speech->session=nullptr;
        s.RetireSpeech("Speech process shutdown",[&]{return worldStreamAudioDestroy(&s.speechStream);});
        s.speechBound=false;
    }
    if(s.audioBound) {
        if(s.soundScapeBound)s.RetireAudio("Soundscape",[]{return soundScapeDispose();});
        if(s.jukeboxBound)s.RetireAudio("Music",[&] {
            Require(soundJukeboxPlayer.audio==&s.audioQueue,"Music shutdown lost its actual audio owner");
            return soundJukeboxPlayer.Close();
        });
        s.RetireAudio("Positional sound",[&]{return s.positionalSamples.Close();});
        s.RetireAudio("Sound process",[&]{return s.sound.ShutdownAfterOwnersRetired();});
        s.Retire("Audio completion callbacks",[&] {
            Require((!soundDriverState.completionFlow || soundDriverState.completionFlow==&s.flow) &&
                (!soundDriverState.completionBindings || soundDriverState.completionBindings==&s.flowBindings),
                "Sound shutdown encountered another application's completion owner");
            soundDriverState.completion=SoundRegionCompletion::None;
            soundDriverState.completionFlow=nullptr;soundDriverState.completionBindings=nullptr;
            soundDriverState.commonRegionLoaded=0;soundDriverState.frontendRegionCache=nullptr;
            for(auto& region:soundDriverState.regions)region={};
        });
        s.audioBound=false;
    }
    if(s.soundScapeBound)s.Retire("Weather clock",[&] {
        Require(weatherManUnbindClock(&s.clock)==WEATHER_MAN_OK,
            "Weather clock retirement has a different owner or live regions");s.soundScapeBound=false;
    });
    if(s.jukeboxBound)s.Retire("Music callback",[&] {
        s.AudioResult(soundJukeboxPlayer.UnbindAfterAudioShutdown(s.sound,s.audioQueue),"Music callback shutdown");
        s.jukeboxBound=false;
    });
    if(s.speechNoiseBound)s.Retire("Speech noise callback",[&] {
        auto* speech=worldSpeechGetInstance();Require(speech && speech->noise,"Speech noise owner disappeared");
        s.AudioResult(speech->noise->UnbindAfterAudioShutdown(s.audioQueue),"Speech noise callback shutdown");
        s.speechNoiseBound=false;
    });
    s.renderer.bitmapComposite.movie=nullptr;s.ui.movie=nullptr;
    s.movie.reset();s.environmentMap.reset();
    for(auto* pack:{s.carTextures.get(),s.hudTextures.get(),s.dynamicTextures.get()})
        if(pack)s.RecordCleanupFailure("Texture pack",pack->Shutdown());
    s.additionalPaintGeometry.reset();
    s.carTextures.reset();s.additionalCarTextures.reset();s.hudTextures.reset();s.dynamicTextures.reset();
    s.additionalCarMaterials.reset();
    s.highScores.reset();s.tracks.reset();s.resources.reset();
    if(s.inputBound) {
        s.Retire("Input type monitoring",[&]{joystickCloseTypeMonitoring(&s.input);});
        s.Retire("Input samples",[&]{joystickShutdown(&s.samples);});s.inputBound=false;
    }
    if(easterEggs.input==&s.input)easterEggs.input=nullptr;
    s.Retire("Stomper",[]{CloseStomper();});
    s.initialized=false;s.shutdownComplete=true;
    s.host.RecordSessionEvent("shutdown.end",s.shutdownFailure?"completed with cleanup failure":"complete");
    return s.shutdownFailure;
}

void ApplicationRuntime::Shutdown()
{
    if(auto failure=ShutdownNoThrow())std::rethrow_exception(failure);
}
}
