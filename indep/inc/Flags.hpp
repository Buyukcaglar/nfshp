#ifndef NFSHP2_FLAGS_HPP
#define NFSHP2_FLAGS_HPP
#include <stdint.h>

/* One native representation of the actual Config.cpp launch cells. The
 * prefix is retained for existing AI/pursuit/frontend borrowers. These are
 * distinct source globals from the live RaceParameters configuration. */
typedef struct ApplicationLaunchOptions {
    int32_t skipFrontend;
    float timeUntilCopsAppear;
    int32_t forcedOpponentModel;
    uint8_t startupCameraView;
    int32_t startupPlayerCars;
    int32_t startupAICars;
    int32_t startupLaps;
    int32_t startupRaceType;
    int32_t startupMaxCops;
    int32_t startupTickets;
    int32_t startupRoadBlocks;
    int32_t startupHelicopter;
    int32_t startupBeACop;
    float startupTrafficDensity;
    float startupOncomingTraffic;
    int32_t startupDifficulty;
    int32_t startupJumpCamera;
    int32_t startupZoneCamera;
    int32_t startupPlayerModel[2];
    int32_t startupPlayerSkin[2];
    int32_t allCarsAvailable;
    int32_t tunePreRaceSequence;
    int32_t demoTrackDirection;
    float beginDemoSeconds;
    float demoDurationSeconds;
    int32_t debugCamerasEnabled;
    int32_t engineSoundEnabled;
    int32_t musicEnabled;
    int32_t skipMovies;
    int32_t joyEventLoggingEnabled;
    // Config.obj bVersionE3, PAL32FE38; distinct from demo launcher state.
    int32_t bVersionE3;
} ApplicationLaunchOptions;

#ifdef __cplusplus
class DemoDiscManager;
extern "C" {
#endif
extern ApplicationLaunchOptions applicationLaunchOptions;
// Fatal source errors share the native crash reporter, never a live log.
void hp2NativeRecordFailure(const char* reason);

/* The original Main.cpp cell, separate from launch defaults and the current
 * race's selectedScenario. LoadConfig is its actual file/replay producer. */
typedef struct ApplicationBootState {
    int32_t trackSelectedInConfigFile;
} ApplicationBootState;
extern ApplicationBootState applicationBootState;
#ifdef __cplusplus
}

#include "Joylog.hpp"
#include <cstdint>
#include <chrono>
#include <array>
#include <filesystem>
#include <memory>
#include <exception>
#include <optional>
#include <string>
#include <vector>
#include "CarDriver.hpp"
#include "NativeRenderSettings.hpp"
JoylogConfigItems applicationJoylogConfigBindings();
// Explicit PC test switches requested for inspecting the original game.
// These are process options, not saved FRED progress or Joylog config cells.
extern bool applicationDebugToolsEnabled;
// Independent native UI preference; never enables the source debug menu.
extern bool applicationShowFrameRate;
extern bool applicationUnlockAllForTesting;
extern bool applicationDebugExitRequested;
extern int32_t applicationScreenPrintf; // Config DoScreenPrintf, PAL32FED8.
extern float applicationPreviousCpuFrameRate;
extern float applicationPreviousGpuFrameRate;
extern bool applicationGpuTimingAvailable;
// Native diagnostic observations, never simulation or source-clock inputs.
// FPS counts accepted presentation requests over complete application time;
// CPU/GPU work durations are separate quantities, not reciprocal frame rates.
struct ApplicationFrameTiming {
    double framesPerSecond{},frameMilliseconds{},cpuMilliseconds{},gpuMilliseconds{};
    std::uint64_t presentedFrames{},cpuSamples{},gpuSamples{};
    bool frameRateAvailable{},cpuTimeAvailable{},gpuTimeAvailable{};
};
extern ApplicationFrameTiming applicationFrameTiming;
void applicationConfigureTesting(bool debugTools,bool unlockAll);
void applicationSeedRandomNumber(ReplayIntegerLog& log);
void applicationLoadConfig(const std::filesystem::path& filename,ReplayIntegerLog& log);

struct WorldSimulation;
namespace hp2::frontend {struct FlailerScreenList;struct ApplicationFrontendFlow;}
// Main.cpp's separate checksum cadence cell (released GP-5AC0). Clock,
// RNG, world and frontend state remain borrowed from their actual owners.
struct ApplicationChecksumState {uint32_t calls{};};
void applicationVerifyJoylogChecksum(ApplicationChecksumState& state,ReplayIntegerLog& log,
    WorldSimulation* simulation,const hp2::frontend::FlailerScreenList* screens,
    const hp2::frontend::ApplicationFrontendFlow& flow);

struct CarCinematicServices;
struct CarViewCameraResources;
namespace hp2 {
class GameResources;
class ResourceRegistry;
class ResourceLoader;
class QueuedFileService;
class FileIoRuntime;
class AcidFXRuntime;
enum class CarInfoAvailability;
struct ResourceFileBindings;

// Native lifetime arrangement for the source application's shared resource
// services. Cameras and physical I/O are required actual application owners.
// Construction initializes empty list/pool owners, not loaded game content;
// LoadGlobalChunks/World/CarFactory remain real separate game procedures.
class ApplicationResourceRuntime final {
public:
    ApplicationResourceRuntime(const GameResources& files,const CarCinematicServices& cameras,ReplayIntegerLog& log,
        CarInfoAvailability availability);
    ApplicationResourceRuntime(const GameResources& files,const CarCinematicServices& cameras,ReplayIntegerLog& log,
        const DemoDiscManager& demo);
    ~ApplicationResourceRuntime();
    ApplicationResourceRuntime(const ApplicationResourceRuntime&)=delete;
    ApplicationResourceRuntime& operator=(const ApplicationResourceRuntime&)=delete;
    ResourceRegistry& Registry() noexcept;
    ResourceLoader& Loader() noexcept;
    QueuedFileService& QueuedFiles() noexcept;
    FileIoRuntime& FileIo() noexcept;
    AcidFXRuntime& FX() noexcept;
    CarViewCameraResources& CameraResources() noexcept;
    ResourceFileBindings GlobalFileBindings() const;
private:
    struct Storage;
    std::unique_ptr<Storage> storage_;
};
}

#include "bsound/include/bSample.h"
struct bSound;
struct GameTime;
namespace hp2 {
class EcstasyFrame;
struct EcstasyVulkanFrameStatistics;
namespace frontend {struct FrontendPlayerManager;struct ApplicationFrontendFlow;}
// Native process paths and command-line overrides. This is platform input,
// not a second owner of the original Config.cpp or saved FRED settings.
struct NativeProcessLaunch {
    std::filesystem::path dataSource;
    std::filesystem::path profileDirectory;
    std::filesystem::path configuration;
    std::optional<int32_t> width,height;
    bool archiveData{},fullscreen{},vsync{true},changeDisplay{},showHelp{};
    bool debugTools{},unlockAll{};
    bool fullscreenSpecified{},vsyncSpecified{},debugSpecified{},unlockSpecified{};
    bool skipConfigurator{},configureOnly{},profileSpecified{},configurationSpecified{};
    std::optional<std::int32_t> textureFilter,antialiasing,anisotropy;
    std::optional<bool> skipMovies,showFps;
};
std::filesystem::path nativeExecutablePath();
NativeProcessLaunch resolveNativeProcessLaunch(const std::filesystem::path& executable,
    const std::filesystem::path& workingDirectory,
    const std::vector<std::filesystem::path>& arguments);
// Launcher preferences are a PC adapter. This file is separate from the
// original config.bin replay cells and from earned FRED progress.
enum class NativeTextureFilter {Authored,Bilinear,Trilinear,Anisotropic};
enum class NativeAntialiasing {Off,Fxaa,Msaa2,Msaa4,Msaa8,SmaaHigh,SmaaUltra};
struct NativeGameplayOptions {
    bool racerNitro{},trafficVehicles{},disableCatchUp{},cockpitView{};
    bool restoreCutTraffic{},randomNfsEditionOpponents{},strongerOpponents{};
    bool restoredCarContent{}; // Four added cars and the individually requested restored paints.
};
extern NativeGameplayOptions applicationNativeGameplay;
struct NativePcSettings {
    std::int32_t width{1280},height{720};
    bool fullscreen{},vsync{true};
    std::pair<int,int> fullscreenSize{}; // Zero selects the monitor's desktop mode.
    std::string monitorDevice;
    std::string videoAdapter;
    std::int32_t frameLimit{}; // Zero leaves native presentation uncapped.
    std::int32_t renderScale{}; // Zero uses the window's native pixel extent.
    bool sharpScaling{};
    std::pair<int,int> raceAspect{}; // Zero uses the display's aspect ratio.
    std::int32_t masterVolume{100};
    NativeTextureFilter textureFilter{NativeTextureFilter::Trilinear};
    NativeAntialiasing antialiasing{NativeAntialiasing::Off};
    std::int32_t anisotropy{16};
    NativeRenderSettings render{};
    NativeGameplayOptions gameplay{};
    platform::NativeInputSettings input{};
    bool debugTools{},unlockAll{},skipMovies{};
    bool showFps{false};
};
void validateNativePcSettings(const NativePcSettings& settings);
std::pair<int,int> nativeFitAspect(std::pair<int,int> extent,std::pair<int,int> ratio) noexcept;
std::vector<std::pair<int,int>> nativeAspectChoices(const std::vector<std::pair<int,int>>& modes);
inline constexpr char NativeSettingsFilename[]="settings.ini";
inline constexpr char NativeTrackOverrideFilename[]="track-override.ini";
NativePcSettings loadNativePcSettings(const std::filesystem::path& file);
void saveNativeInputSettings(const std::filesystem::path& file,const platform::NativeInputSettings& settings);
void saveNativePcSettings(const std::filesystem::path& file,const NativePcSettings& settings);
void applyNativeProcessOverrides(NativePcSettings& settings,const NativeProcessLaunch& launch);
// Readable PC transport for the original four-byte track-selection input.
// Replay serialization continues to use the source word and ordering.
std::int32_t loadNativeTrackConfiguration(const std::filesystem::path& file);
void saveNativeTrackConfiguration(const std::filesystem::path& file,std::int32_t track);
void migrateNativeLaunchFiles(const NativeProcessLaunch& launch,const std::filesystem::path& executable);
// Native content/service clock for legacy movie/input counter consumers.
// Its50/59.94 conversion never paces the PC simulation or presentation.
// QPC observations and physical GPU/display completions remain distinct.
class NativeRefreshClock final {
public:
    std::uint64_t Observe(std::uint64_t monotonicQpc,std::uint64_t qpcFrequency,
        std::int32_t videoMode);
    std::uint64_t QpcUntilNextRefresh() const;
    static bool Advanced(std::uint32_t before,std::uint32_t current) noexcept;
private:
    std::uint64_t lastQpc_{},frequency_{},remainder_{};
    bool initialized_{},ntsc_{};
};
// Complete-frame observations use a monotonic host clock and a half-second
// window. Only distinct accepted presents enter the numerator; offscreen
// submissions and failed/out-of-date presents cannot manufacture display FPS.
// Frame ms is elapsed/present count from the same window, not CPU+GPU time.
std::array<char,48> nativeFrameRateCaption() noexcept;

class NativeFrameTiming final {
public:
    using Clock=std::chrono::steady_clock;
    void Reset(Clock::time_point now) noexcept;
    bool Observe(Clock::time_point now,const EcstasyVulkanFrameStatistics* renderer,
        double updateMilliseconds) noexcept;
    const ApplicationFrameTiming& Read() const noexcept {return published_;}
private:
    Clock::time_point windowStart_{},lastObservation_{};
    std::uint64_t presentedFrames_{},cpuSamples_{},gpuSamples_{},lastSubmission_{},lastGpuSubmission_{};
    double cpuMilliseconds_{},gpuMilliseconds_{};
    bool initialized_{},hasPresentationTarget_{};
    ApplicationFrameTiming published_{};
};
// Native logical-update deadlines are independent of presentation and of
// the content/service VBlank counters. A60-quanta step is exactly1/60s.
// Fractional nanoseconds carry across steps; a delayed host retains its debt.
class NativeSimulationClock final {
public:
    using Clock=std::chrono::steady_clock;
    void Reset(Clock::time_point now) noexcept;
    bool UpdateDue(Clock::time_point now) const noexcept;
    // The 1/60 s intervals due at `now`, 1..maximum (one step that covers them all).
    std::uint32_t IntervalsDue(Clock::time_point now,std::uint32_t maximum) const noexcept;
    void CompleteStep(std::uint32_t elapsedQuanta=60);
    // Drops logical time older than maximumLag (a host too slow to ever catch up).
    // Returns true when time was dropped.
    bool LimitLag(Clock::time_point now,Clock::duration maximumLag) noexcept;
    Clock::time_point Deadline() const noexcept {return deadline_;}
private:
    Clock::time_point deadline_{};
    std::uint32_t remainder_{};
    bool initialized_{};
};
// Optional PC presentation limit. It never changes logical-update deadlines.
// Keep the original cadence through short delays and skip missed intervals.
class NativePresentationClock final {
public:
    using Clock=std::chrono::steady_clock;
    void SetLimit(std::int32_t framesPerSecond);
    void Reset(Clock::time_point now) noexcept;
    bool Due(Clock::time_point now) const noexcept;
    void Presented(Clock::time_point started) noexcept;
    Clock::time_point Deadline() const noexcept;
    std::int32_t Limit() const noexcept {return limit_;}
private:
    Clock::time_point deadline_{};
    std::uint32_t remainder_{};
    std::int32_t limit_{};
};
// Physical platform capabilities only. All game state and scheduling stay
// in Main.cpp's one application owner. The device owns the uploaded frame
// data and protects its in-flight resources with Vulkan fences.
#ifdef _WIN32
int runNativeWindowsApplication(int argc,const wchar_t* const* argv);
#endif
enum class NativeMenuTextKey : char { Left=1,Right,Home,End,Delete };
// The player's Graphics choice on hosts that offer one (PS3: Options > Display > Graphics).
// Quality keeps the full picture; Performance trades parts of it for frame rate, never the
// output resolution.
enum class NativeGraphicsMode : std::uint8_t { Quality,Performance };
class NativeApplicationHost {
public:
    virtual ~NativeApplicationHost()=default;
    virtual bool PollEvents()=0;
    // One monotonic physical clock drives deadlines and measured FPS. Tests
    // may supply controlled observations without publishing GPU completions.
    virtual NativeFrameTiming::Clock::time_point FrameTime() const noexcept {
        return NativeFrameTiming::Clock::now();
    }
    // Changes only when a physical window resumes from minimization. Long
    // active frames remain measured; they are never discarded by a dt cap.
    virtual std::uint64_t PresentationTimingEpoch() const noexcept {return 0;}
    // Hosts whose logical updates can take longer than real time set a limit on
    // how far the simulation may fall behind; zero keeps the whole debt.
    virtual NativeFrameTiming::Clock::duration MaximumSimulationLag() const noexcept {return {};}
    // The longest logical step, in 1/60 s. 1: always 1/60 s, and a late frame catches up with
    // several steps. 3: as the PS2, one step a picture, as long as the picture took, within
    // 1/60..3/60 s (gameTimePrepareRealTimestep, the NTSC limits): beyond that the game slows
    // down. Network races, Joylogs and restored replays keep their own steps.
    virtual std::uint32_t MaximumStepIntervals() const noexcept {return 1;}
    // The movie player and other legacy consumers read the two video-blank
    // counters (graphicsVBlankCount, platformVideoBlankCount). The Windows host
    // publishes them from its window clock. Hosts that return true here let the
    // runtime publish them each tick from FrameTime() at the game's 50/59.94 Hz.
    virtual bool RuntimePublishesVideoBlanks() const noexcept {return false;}
    virtual bool PresentationDue(NativeFrameTiming::Clock::time_point) const noexcept {return true;}
    virtual NativeFrameTiming::Clock::time_point PresentationDeadline() const noexcept {
        return NativeFrameTiming::Clock::time_point::max();
    }
    virtual void WaitUntil(NativeFrameTiming::Clock::time_point) {}
    // Optional physical session journal. Simulation-only hosts have no log
    // device; this callback never changes game state or replay decisions.
    virtual void RecordSessionEvent(const char*,const char*) noexcept {}

    // Legacy optional host hook. The native PC application does not call it;
    // logical updates use NativeSimulationClock and output uses the backend.
    virtual bool WaitForSourceRefresh(std::uint32_t frameStart);
    // Physical events are sampled once at the logical step's deadline. Extra
    // presentations never consume input or advance held-button repeat timers.
    virtual void BeginInputStep(NativeFrameTiming::Clock::time_point) {}
    // menu[port]: that port's player is not driving (menus, or finished in a split-screen race the
    // other player is still driving). split: two players own the two ports.
    virtual void SetMenuInput(std::array<bool,2>,bool,bool) noexcept {}
    // A menu in which each player works with their own pad (FlailerScreenConfig::separatePlayers).
    // For hosts that otherwise let any pad be port 0 in the menus.
    virtual void SetSeparatePads(bool) noexcept {}
    virtual bool ReadMenuPointer(float&,float&,bool&,int&) noexcept {return false;}
    virtual void SetMenuPointer(bool) noexcept {}
    virtual void SetReplayInput(bool) noexcept {}
    virtual bool MenuPointerHeld() const noexcept {return false;}
    virtual std::pair<int,int> MenuMonitorSize() const noexcept {return {16384,16384};}
    virtual std::vector<std::pair<int,int>> MenuDisplayModes() const {return {};}
    virtual void SetRacePresentation(bool) {}
    virtual platform::NativePromptDevice PromptDevice() const noexcept {return platform::NativePromptDevice::Original;}
    virtual platform::NativePromptDevice GamepadPromptDevice(std::int32_t) const noexcept
    {return platform::NativePromptDevice::Original;}
    virtual bool HasDualSense(std::int32_t) const noexcept {return false;}
    virtual void SetDrivingTriggers(std::int32_t,std::uint32_t,std::uint32_t) noexcept {}
    virtual const NativePcSettings* PcSettings() const noexcept {return nullptr;}
    virtual bool SavePcSettings(const NativePcSettings&,std::string&) {return false;}
    virtual bool HasGraphicsMode() const noexcept {return false;}
    virtual NativeGraphicsMode GraphicsMode() const noexcept {return NativeGraphicsMode::Quality;}
    virtual void SetGraphicsMode(NativeGraphicsMode) {} // applies at once and is kept for the next start
    // The TV's shape on hosts that offer the choice (PS3: Options > Display > Screen), kept likewise.
    virtual bool HasScreenShape() const noexcept {return false;}
    virtual bool FourThreeScreen() const noexcept {return false;}
    virtual void SetFourThreeScreen(bool) {}
    virtual void PreviewDualSenseVolume(std::int32_t,std::optional<std::int32_t>) noexcept {}
    virtual void PreviewMasterVolume(std::optional<std::int32_t>) noexcept {}
    virtual std::string InputDeviceName(std::int32_t) const {return {};}
    virtual void BeginBindingCapture(std::int32_t) noexcept {}
    virtual std::uint16_t CapturedKey() const noexcept {return 0;}
    virtual void SetMenuTextInput(bool) noexcept {}
    virtual std::string TakeMenuTextInput() {return {};}
    virtual int32_t ReadInput(int32_t port,JoystickControls& destination)=0;
    virtual void SetRumble(int32_t port,uint8_t small,uint8_t large)=0;
    virtual void SubmitFrame(EcstasyFrame& frame)=0;
    // A host may return from SubmitFrame before its renderer has retired the frame (the Vita's
    // overlap switch): the game's next logical step then runs while the renderer still reads
    // the frame. The runtime calls SettleSubmittedFrame before it touches the frame, captures
    // again, services resource loads or changes the game flow's state.
    virtual bool SubmitRetiresLater() const noexcept {return false;}
    virtual void SettleSubmittedFrame() {}
    // A host whose renderer reads EcstasyFrame::DrawOrder() (the shared draw list) lets Seal
    // leave the commands where they were captured instead of moving them into draw order.
    virtual bool ConsumesDrawOrder() const noexcept {return false;}
    // An unchanged source scene may reuse owned native preparation. Success
    // means a new complete GPU render/submission, not reuse of a final image.
    // Hosts without this capability retain the ordinary capture path.
    virtual bool TrySubmitPreparedFrame() {return false;}
    virtual void InvalidatePreparedFrame() noexcept {}
    // Physical renderer observations only. CPU-only hosts expose no GPU
    // duration; the application must not substitute submit wall time.
    virtual bool ReadRenderStatistics(EcstasyVulkanFrameStatistics&) const noexcept {return false;}
    virtual WorldAudioResult OpenAudio(bSound& sound)=0;
    virtual WorldAudioResult PumpAudio(bSound& sound)=0;
    virtual WorldAudioResult CloseAudio(bSound& sound)=0;
    virtual int Width() const=0;
    virtual int Height() const=0;
    virtual std::size_t AvailableMemory() const=0;
    virtual void ApplyDisplaySettings(int32_t width,int32_t height,bool fullscreen,bool vsync)=0;
};
// Native process lifetime for the individually matched Main.cpp startup
// and frame graph. Construction creates no race or authored resource. A
// missing final file or service remains an exception, never a fallback.
class ApplicationRuntime final {
public:
    ApplicationRuntime(GameResources& files,NativeApplicationHost& host,
        const std::filesystem::path& profileDirectory,
        const std::filesystem::path& legacyProfileDirectory={});
    ~ApplicationRuntime();
    ApplicationRuntime(const ApplicationRuntime&)=delete;
    ApplicationRuntime& operator=(const ApplicationRuntime&)=delete;
    void Initialize(const std::filesystem::path& configFile={});
    bool Tick();
    void SetDisplayOptions(int32_t width,int32_t height,bool fullscreen,bool vsync);
    void Shutdown();
    EcstasyFrame& Frame() noexcept;
    bSound& Audio() noexcept;
    const GameTime& Clock() const noexcept;
    const frontend::FrontendPlayerManager& Frontend() const;
    const frontend::ApplicationFrontendFlow& Flow() const noexcept;
private:
    std::exception_ptr ShutdownNoThrow() noexcept;
    struct Storage;
    std::unique_ptr<Storage> storage_;
};
}
#endif
#endif
