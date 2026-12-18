// Console audio device: the Windows XAudio2 device's request handling (bDriverLowPS2.cpp)
// on a software mixer. The owner thread applies the retained request queue to 48 voices;
// the host's output thread calls MixSoftwareDevice for 48 kHz interleaved stereo float.
//
// Behaviour kept from the Windows device: the same voice reservation and identity checks,
// resident bank PCM with authored loops, file/chain/movie streams with three queued
// buffers, the authored attack/release envelope in output time, stream key-off holding
// the last input, pitch as a frequency ratio, NativeVoiceMix gain/pan coefficients, and
// the same observation/readiness callbacks. Not reproduced: the reverb submix (effect
// commands are validated and their state kept, but there is no wet signal) and the
// Windows-only controller speaker route.
#ifndef _WIN32
#include "bsound/include/bSound.h"
#include "bsound/include/NativeEnvelope.hpp"
#include "bsound/include/NativeMixKernel.hpp"
#include "indep/inc/NativeProfile.hpp"
#include "indep/inc/NativePerfTrace.hpp"

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <exception>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#if defined(__PPU__)
#include <sys/mutex.h>
#endif
#include <atomic>
// The mixer's fast path (NativeMixKernel.hpp): on the PS3, where the general path is slow.
// Another build can define HP2_MIX_FAST_PATH=1 to test it.
#if !defined(HP2_MIX_FAST_PATH)
#if defined(__PPU__)
#define HP2_MIX_FAST_PATH 1
#else
#define HP2_MIX_FAST_PATH 0
#endif
#endif

namespace {
uint32_t LittleWord(const uint8_t* bytes,size_t at) noexcept
{
    return uint32_t{bytes[at]} | uint32_t{bytes[at+1]}<<8 | uint32_t{bytes[at+2]}<<16 | uint32_t{bytes[at+3]}<<24;
}
// A stream decode on the pump's thread (perf trace AudioDecode: source 0 music refill chunk,
// 1 music open, 2 sound stream open; encoded bytes; request kind).
struct AudioDecodeTrace {
    uint64_t frame;
    uint32_t source,bytes,kind;
    AudioDecodeTrace(uint32_t source,uint64_t bytes,uint32_t kind) noexcept
        : frame(hp2::perf::GameFrame()),source(source),
          bytes(static_cast<uint32_t>(std::min<uint64_t>(bytes,0xffffffffu))),kind(kind)
    { hp2::perf::Record(hp2::perf::Lane::Game,hp2::perf::Event::AudioDecodeBegin,frame,source,this->bytes,kind); }
    ~AudioDecodeTrace() { hp2::perf::Record(hp2::perf::Lane::Game,hp2::perf::Event::AudioDecodeEnd,frame,source,bytes,kind); }
    AudioDecodeTrace(const AudioDecodeTrace&)=delete;
    AudioDecodeTrace& operator=(const AudioDecodeTrace&)=delete;
};
// Speech chain clips (OPEN_CHAIN/APPEND_CHAIN) read and decoded off the game thread. Each
// clip is read whole from the disc and decoded, 1.5-9 ms; two or three in one pump made the
// 13-20 ms hitches of run 131. The pump captures the clip's immutable file range, the worker
// decodes it, and a later pump applies the PCM; until then the request is Blocked, which
// holds back only the requests of the same voice. A clip so starts a frame or two later.
// The simulation never reads audio state (headless races, with audio off, agree with the
// PS3's), so this changes nothing but the sound.
// One worker for the device's life: on the PS3 a thread or future per clip takes kernel
// objects that PSL1GHT never releases (see FileIoRuntime in bFile.cpp).
class SpeechDecoder {
public:
    struct Job {
        hp2::audio::NativeStreamDecodeRange range;
        hp2::audio::PcmWave pcm;
        std::exception_ptr failure;
        bool done{}; // guarded by SpeechDecoder::mutex_
    };
    SpeechDecoder():worker_([this] {Run();}) {}
    ~SpeechDecoder()
    {
        {std::lock_guard<std::mutex> guard(mutex_);stop_=true;}
        work_.notify_all();
        worker_.join();
    }
    SpeechDecoder(const SpeechDecoder&)=delete;
    SpeechDecoder& operator=(const SpeechDecoder&)=delete;
    // nullptr: no job for this request yet.
    std::shared_ptr<Job> Find(uint64_t sequence)
    {
        const auto found=jobs_.find(sequence);
        return found==jobs_.end()?nullptr:found->second;
    }
    void Start(uint64_t sequence,hp2::audio::NativeStreamDecodeRange range)
    {
        auto job=std::make_shared<Job>();job->range=std::move(range);
        jobs_[sequence]=job;
        {std::lock_guard<std::mutex> guard(mutex_);queue_.push_back(std::move(job));}
        work_.notify_one();
    }
    bool Done(const Job& job)
    {
        std::lock_guard<std::mutex> guard(mutex_);
        return job.done;
    }
    // The request is applied or cancelled: forget its job (a running decode finishes into it).
    void Forget(uint64_t sequence) {jobs_.erase(sequence);}
    // Music (jukebox) chunks: the stream's next chunk, read and decoded on this thread too.
    // Only the job touches the stream until it is done; a voice stopped meanwhile drops its
    // share and the decode finishes into nothing.
    struct MusicJob {
        std::shared_ptr<hp2::audio::NativeJukeboxStream> stream;
        hp2::audio::NativeJukeboxStream::Chunk chunk;
        std::exception_ptr failure;
        bool done{}; // guarded by SpeechDecoder::mutex_
    };
    void StartMusic(std::shared_ptr<MusicJob> job)
    {
        {std::lock_guard<std::mutex> guard(mutex_);music_.push_back(std::move(job));}
        work_.notify_one();
    }
    bool Done(const MusicJob& job)
    {
        std::lock_guard<std::mutex> guard(mutex_);
        return job.done;
    }
private:
    void Run()
    {
        std::unique_lock<std::mutex> lock(mutex_);
        for (;;) {
            work_.wait(lock,[this] {return stop_ || !queue_.empty() || !music_.empty();});
            if (stop_)return;
            if (!music_.empty()) { // first: the music must not run dry, a clip only starts later
                const auto job=std::move(music_.front());music_.pop_front();
                lock.unlock();
                hp2::audio::NativeJukeboxStream::Chunk chunk;std::exception_ptr failure;
                try {chunk=job->stream->Read();}
                catch (...) {failure=std::current_exception();}
                lock.lock();
                job->chunk=std::move(chunk);job->failure=failure;job->done=true;
                continue;
            }
            const auto job=std::move(queue_.front());queue_.pop_front();
            lock.unlock();
            hp2::audio::PcmWave pcm;std::exception_ptr failure;
            try {pcm=hp2::audio::DecodeStreamRangeSnapshot(job->range);}
            catch (...) {failure=std::current_exception();}
            lock.lock();
            job->pcm=std::move(pcm);job->failure=failure;job->done=true;
        }
    }
    std::map<uint64_t,std::shared_ptr<Job>> jobs_; // pump thread only
    std::mutex mutex_;
    std::condition_variable work_;
    std::deque<std::shared_ptr<Job>> queue_;       // guarded by mutex_
    std::deque<std::shared_ptr<MusicJob>> music_;  // guarded by mutex_
    bool stop_{};                                  // guarded by mutex_
    std::thread worker_;                           // last: starts after the fields above
};
// Recently played resident cues, kept decoded. NativeSoundBankCache holds a decoded cue only
// while a voice plays it, so a short sound played again (gear change, skid, hit) was decoded
// again on the game thread each time: every audio pump over 2 ms in run 159 (up to 8.7 ms).
// The most recent cues stay decoded within a byte budget (free memory in a PS3 race is about
// 14 MB); a bank's release drops them all, so nothing outlives its bank.
class RecentCues {
public:
    void Keep(std::shared_ptr<const hp2::audio::PcmWave> pcm)
    {
        if (!pcm) return;
        const auto found=std::find(cues_.begin(),cues_.end(),pcm);
        if (found!=cues_.end()) {cues_.erase(found);cues_.push_back(std::move(pcm));return;}
        const auto bytes=Bytes(*pcm);
        if (bytes>kBudget) return;
        bytes_+=bytes;cues_.push_back(std::move(pcm));
        while (bytes_>kBudget) {bytes_-=Bytes(*cues_.front());cues_.pop_front();}
    }
    void Clear() {cues_.clear();bytes_=0;}
private:
    static constexpr std::size_t kBudget=2u<<20;
    static std::size_t Bytes(const hp2::audio::PcmWave& pcm) {return pcm.samples.size()*sizeof(int16_t);}
    std::deque<std::shared_ptr<const hp2::audio::PcmWave>> cues_; // oldest first
    std::size_t bytes_{};
};
constexpr double kMaximumRatio=1024.0;
// The source cursor of one MixVoice call: Voice::position, and its integer part as an
// integer and as a double, kept by comparisons while the position advances (for the same
// reason: each conversion between the two would be a trip through memory). Every frame
// index and fraction is the one the position itself gives. MixVoice keeps the cursor in
// locals and writes the position back once, since the PPU forwards no store to a later
// load: a voice field stored and read again every frame would stall too. The cursor also
// holds the front buffer's layout (SoftwareDevice::Load), read once per buffer, not per
// frame (its frame count was a 64-bit division by the channel count).
struct SourceCursor {
    double position{};
    size_t index{};
    double base{};
    const int16_t* samples{};
    size_t count{},loopStart{},loopEnd{};
    bool buffered{},loop{},stereo{};
    // The Gaussian interpolation reads the source frames at index-3 .. index. Frames from
    // `floor` on are read from the buffer; the three before it come from `carry` (newest
    // first): the previous buffer's last frames, or after a loop wrap the frames before the
    // loop end, as the SPU2's sample history holds them. Zeros at a key on.
    size_t floor{};
    std::array<std::array<float,2>,3> carry{};
    // Source frame j (signed: j can lie before the buffer) of channel `channel`.
    float Frame(ptrdiff_t j,size_t channel) const noexcept
    {
        if (j>=static_cast<ptrdiff_t>(floor))
            return hp2::audio::kMixSampleScale(samples[stereo ? static_cast<size_t>(j)*2+channel:static_cast<size_t>(j)]);
        const size_t back=static_cast<size_t>(static_cast<ptrdiff_t>(floor)-1-j);
        return back<3 ? carry[back][stereo ? channel:0]:0.0f;
    }
    // The three frames before `end` (exclusive), newest first, as the next carry.
    std::array<std::array<float,2>,3> Before(size_t end) const noexcept
    {
        std::array<std::array<float,2>,3> next{};
        for (size_t back=0;back<3;++back) {
            const ptrdiff_t j=static_cast<ptrdiff_t>(end)-1-static_cast<ptrdiff_t>(back);
            next[back]={Frame(j,0),stereo ? Frame(j,1):Frame(j,0)};
        }
        return next;
    }
    void Sync() noexcept { index=static_cast<size_t>(position);base=static_cast<double>(index); }
    void Advance(double step) noexcept {
        position+=step;
        if (!(position-base<8.0)) { Sync();return; }
        while (position>=base+1.0) { base+=1.0;++index; }
    }
};
// Held by the output thread while it mixes and by Open/Close while the device changes,
// so a mix never runs against a device being destroyed.
std::mutex g_lifetime;
// The device lock. On the PS3 a thread that finds it taken times its wait (profile
// audio_lock: the pump waiting behind a mix, or the mix behind the pump).
#if defined(__PPU__)
// There a std::mutex is an lv2 kernel mutex: a system call to take it and another to release
// it, and the pump takes this lock for every voice it looks at, every logical step. This is a
// lightweight mutex (the firmware's sys_lwmutex): an atomic operation unless another thread
// holds it. rsx_debug m (A/B): each acquisition also takes a std::mutex, the cost of the lock
// before run 72. If the lightweight mutex cannot be created, the std::mutex is the lock.
class DeviceLock {
public:
    DeviceLock()
    {
        sys_lwmutex_attr_t attributes{};
        attributes.attr_protocol=SYS_LWMUTEX_PROTOCOL_PRIO; // as the std::mutex (ps3_pthread.c)
        attributes.attr_recursive=SYS_LWMUTEX_ATTR_NOT_RECURSIVE;
        std::memcpy(attributes.name,"hp2audio",sizeof(attributes.name));
        lightweight_=sysLwMutexCreate(&mutex_,&attributes)==0;
    }
    ~DeviceLock() { if (lightweight_)sysLwMutexDestroy(&mutex_); }
    DeviceLock(const DeviceLock&)=delete;
    DeviceLock& operator=(const DeviceLock&)=delete;
    void lock()
    {
        if (!try_lock()) {
            HP2_PROFILE(hp2::kProfileAudioLock);
            if (lightweight_)sysLwMutexLock(&mutex_,0);
            else kernel_.lock();
            Acquired();
        }
    }
    bool try_lock()
    {
        if (lightweight_ ? sysLwMutexTryLock(&mutex_)!=0:!kernel_.try_lock())return false;
        Acquired();
        return true;
    }
    void unlock()
    {
        if (kernelToo_) { kernelToo_=false;kernel_.unlock(); }
        if (lightweight_)sysLwMutexUnlock(&mutex_);
        else kernel_.unlock();
    }
private:
    // The holder alone reads and writes kernelToo_.
    void Acquired()
    {
        HP2_COUNT(hp2::kCountAudioLocks,1);
        if (lightweight_ && hp2::testAudioKernelLock.load(std::memory_order_relaxed)) {
            kernel_.lock();
            kernelToo_=true;
        }
    }
    sys_lwmutex_t mutex_{};
    bool lightweight_{};
    bool kernelToo_{};
    std::mutex kernel_;
};
#else
class DeviceLock {
public:
    void lock() { mutex_.lock(); }
    bool try_lock() { return mutex_.try_lock(); }
    void unlock() { mutex_.unlock(); }
private:
    std::mutex mutex_;
};
#endif
}

struct bSound::SoftwareDevice {
    // One queued PCM buffer. Resident cues share the bank cache's decoded PCM.
    struct Buffer {
        std::shared_ptr<const hp2::audio::PcmWave> pcm;
        bool loop{};
    };
    struct Voice {
        bool active{};
        WorldAudioVoiceRef sample{};
        uint64_t sequence{};
        const WorldAudioBank* bank{};
        uint32_t rate{};
        hp2::audio::NativeVoiceMix mix{};
        // Mixer state, shared with the output thread under the device lock.
        std::deque<Buffer> queued;
        double position{}; // source frame inside queued.front()
        double step{1.0};  // source frames per output frame
        hp2::audio::NativeEnvelope envelope{};
        std::array<float,2> lastInput{};
        bool holdInput{};
        // The interpolation history between mixes (SourceCursor::floor and carry).
        size_t historyFloor{};
        std::array<std::array<float,2>,3> history{};
        void ResetHistory() noexcept { historyFloor=0;history={}; }
        // Owner-thread stream sources.
        std::shared_ptr<hp2::audio::NativeJukeboxStream> fileStream;
        std::shared_ptr<SpeechDecoder::MusicJob> fileJob; // the next chunk, decoding
        bool fileEnd{};
        const WorldAudioStreamSource* movieSource{};
        hp2::audio::Ps2AdpcmHistory movieHistory{};
        int effectCore{-1};
        bool started{},paused{},muted{},opened{},releaseTail{},releaseAfterTail{};
    };
    struct EffectBus {
        uint16_t volume{};
        int8_t pan{};
        bool enabled{true};
    };
    struct Failure { WorldAudioResult result;int32_t system;std::string reason; };

    bSound& library;
    WorldAudioRequestQueue& queue;
    uint64_t generation;
    std::thread::id thread{std::this_thread::get_id()};
    bool initialized{};
    uint8_t mode{2};
    float masterGain{1.0f};
    uint64_t outputFrames{}; // output clock, advanced by Mix
    std::array<EffectBus,2> effects{};
    std::array<Voice,48> voices{};
    std::map<const WorldAudioBank*,hp2::audio::NativeSoundBankCache> banks;
    hp2::audio::NativeAudioCommandPump commands;
    DeviceLock lock; // guards every Voice mixer field and outputFrames
    hp2::audio::PcmWave* decodedSpeech{}; // set while apply() takes a SpeechDecoder clip
    SpeechDecoder speech;
    RecentCues recentCues;

    explicit SoftwareDevice(bSound& owner):library(owner),queue(*owner.Driver()),generation(queue.generation) {}

    static void required(WorldAudioResult result,const char* reason)
    {
        if (result!=WORLD_AUDIO_OK)throw Failure{result,-1,reason};
    }
    static Failure invalid(const char* reason) { return Failure{WORLD_AUDIO_INVALID_BINDING,-1,reason}; }

    // ------------------------------------------------------------ output thread
    void Mix(float* output,size_t frames) noexcept
    {
        std::memset(output,0,frames*2*sizeof(float));
        std::lock_guard<DeviceLock> guard(lock);
        uint32_t mixed=0;
        for (auto& voice:voices) {
            if (!voice.active || (!voice.started && !voice.releaseTail) || voice.paused)continue;
            MixVoice(voice,output,frames);++mixed;
        }
        for (size_t at=0;at<frames*2;++at) {
            const float scaled=output[at]*masterGain;
            if (!(std::fabs(scaled)<=1.0f))++clipped;
            output[at]=std::clamp(scaled,-1.0f,1.0f);
            const float magnitude=std::fabs(output[at]);
            if (!(magnitude<=peak))peak=magnitude; // a NaN sticks, so it shows in the statistics
        }
        maximumVoices=std::max(maximumVoices,mixed);
        outputFrames+=frames;
    }
    float peak{};             // largest output sample since the last statistics read
    uint64_t clipped{};       // samples beyond full scale before the clamp, since the last read
    uint32_t maximumVoices{}; // most voices mixed in one block since the last read
    // Reads the next source frame (both channels; read false: none) and advances; false at
    // the queue's end. cursor holds position's integer part (SourceCursor); a comparison of
    // that integer with a whole frame count is the comparison of the position itself.
    // Always inlined: as a call its frame and cursor would pass through memory every frame
    // (SourceCursor), and GCC 13 at -O2 keeps it a call.
    __attribute__((always_inline)) bool Fetch(Voice& voice,SourceCursor& cursor,std::array<float,2>& frame,
        bool read) noexcept
    {
        while (cursor.buffered) {
            if (cursor.loop && cursor.index>=cursor.loopEnd) {
                cursor.carry=cursor.Before(cursor.loopEnd);
                cursor.floor=cursor.loopStart;
                const double span=static_cast<double>(cursor.loopEnd-cursor.loopStart);
                cursor.position=cursor.loopStart+std::fmod(cursor.position-static_cast<double>(cursor.loopStart),span);
                cursor.Sync();
            }
            if (cursor.index<cursor.count) {
                if (read) {
                    // The SPU2's 4-tap Gaussian interpolation (NativeMixKernel.hpp), phase from
                    // the top 8 bits of the fraction.
                    const ptrdiff_t index=static_cast<ptrdiff_t>(cursor.index);
                    const auto phase=std::min<uint32_t>(255u,static_cast<uint32_t>((cursor.position-cursor.base)*256.0));
                    const float* w=hp2::audio::kMixGaussian.weight[phase];
                    frame[0]=hp2::audio::MixGauss(cursor.Frame(index-3,0),cursor.Frame(index-2,0),
                        cursor.Frame(index-1,0),cursor.Frame(index,0),w);
                    frame[1]=cursor.stereo ? hp2::audio::MixGauss(cursor.Frame(index-3,1),cursor.Frame(index-2,1),
                        cursor.Frame(index-1,1),cursor.Frame(index,1),w):frame[0];
                }
                cursor.Advance(voice.step);
                return true;
            }
            cursor.carry=cursor.Before(cursor.count);
            cursor.floor=0;
            cursor.position-=static_cast<double>(cursor.count);
            cursor.Sync();
            voice.queued.pop_front();
            Load(voice,cursor);
        }
        return false;
    }
    // The front buffer's layout into the cursor (buffered false: the queue is empty). The
    // queue holds only buffers with the voice's own 1 or 2 channels (submit()).
    static void Load(const Voice& voice,SourceCursor& cursor) noexcept
    {
        cursor.buffered=!voice.queued.empty();
        if (!cursor.buffered)return;
        const auto& buffer=voice.queued.front();
        const auto& pcm=*buffer.pcm;
        cursor.stereo=pcm.channels==2;
        cursor.samples=pcm.samples.data();
        cursor.count=cursor.stereo ? pcm.samples.size()>>1:pcm.samples.size();
        cursor.loop=buffer.loop;
        cursor.loopStart=0;
        cursor.loopEnd=cursor.count;
        if (buffer.loop && pcm.loopEndFrame>pcm.loopStartFrame && pcm.loopEndFrame<=cursor.count) {
            cursor.loopStart=pcm.loopStartFrame;
            cursor.loopEnd=pcm.loopEndFrame;
        }
    }
    void MixVoice(Voice& voice,float* output,size_t frames) noexcept
    {
        const auto& mix=voice.mix;
        const size_t channels=mix.channels==2 ? 2:1;
        constexpr size_t kGainStep=hp2::audio::kMixSpanFrames;
        // The owner thread may have moved the position between two mixes.
        SourceCursor cursor;
        cursor.position=voice.position;
        cursor.Sync();
        Load(voice,cursor);
        cursor.floor=voice.historyFloor;
        cursor.carry=voice.history;
        if (!cursor.buffered || cursor.floor>cursor.index || cursor.floor>=cursor.count) {
            cursor.floor=0;cursor.carry={}; // the owner thread moved the position
        }
        std::array<float,2> last=voice.lastInput;
        const bool hold=voice.holdInput;
        const float leftFrom0=mix.output[0][0],rightFrom0=mix.output[0][1];
        const float leftFrom1=mix.output[1][0],rightFrom1=mix.output[1][1];
#if HP2_MIX_FAST_PATH
        // Whole spans inside the front buffer take the fast path (NativeMixKernel.hpp), which
        // keeps the position in 32.32 fixed point. While `fixed`, the cursor's position, index
        // and base are stale; its buffer fields are not, since no fast span leaves the buffer.
        // rsx_debug o: every span takes the general path, as before run 73. rsx_debug A: the
        // shadow cursor follows the fast spans through the general path (CheckSpan), and each
        // fast run ends with a comparison of the two positions.
        const bool fastPath=!hold && !hp2::testGeneralMixer.load(std::memory_order_relaxed);
        const bool check=fastPath && hp2::testMixerCheck.load(std::memory_order_relaxed);
        const auto fixedStep=static_cast<uint64_t>(static_cast<int64_t>(voice.step*4294967296.0+0.5));
        bool fixed=false;
        uint64_t fixedPosition=0,fastSpans=0,generalSpans=0;
        SourceCursor shadow;
        const auto unfix=[&] {
            cursor.position=static_cast<double>(static_cast<int64_t>(fixedPosition))*(1.0/4294967296.0);
            cursor.Sync();
            fixed=false;
            if (check)RecordWorst(hp2::mixerCheckDriftBits,static_cast<float>(std::fabs(shadow.position-cursor.position)));
        };
#endif
        for (size_t start=0;start<frames;start+=kGainStep) {
            const size_t end=std::min(frames,start+kGainStep);
            voice.envelope.AdvanceTo(outputFrames+start);
            const float from=voice.envelope.Gain();
            voice.envelope.AdvanceTo(outputFrames+end);
            const float to=voice.envelope.Gain();
            const bool silent=voice.envelope.Silent() && from==0.0f;
#if HP2_MIX_FAST_PATH
            if (fastPath && end-start==kGainStep && cursor.buffered && (fixed || cursor.position>=0.0)) {
                const uint64_t position=fixed ? fixedPosition:
                    static_cast<uint64_t>(static_cast<int64_t>(cursor.position*4294967296.0));
                // Every frame's index inside the buffer and short of its loop end; a read
                // also needs the next index there (the general path: haveNext, no wrap).
                const size_t limit=cursor.loop ? cursor.loopEnd:cursor.count;
                const uint64_t lastIndex=(position+(kGainStep-1)*fixedStep)>>32;
                // A read also needs the three frames before the first in the buffer, at or
                // past the floor (the interpolation history).
                if (lastIndex<limit && (silent || (position>>32)>=cursor.floor+3)) {
                    if (!fixed) {
                        fixed=true;
                        if (check)shadow=cursor;
                    }
                    if (!silent) {
                        const hp2::audio::MixSpanGains gains{from,to,leftFrom0,rightFrom0,leftFrom1,rightFrom1};
                        float checked[kGainStep*2]{};
                        float* out=check ? checked:output+start*2;
                        hp2::audio::MixInput tail{};
                        if (cursor.stereo) {
                            if (channels==2)hp2::audio::MixSpan<true,true>(cursor.samples,position,fixedStep,gains,out,tail);
                            else hp2::audio::MixSpan<true,false>(cursor.samples,position,fixedStep,gains,out,tail);
                        } else {
                            if (channels==2)hp2::audio::MixSpan<false,true>(cursor.samples,position,fixedStep,gains,out,tail);
                            else hp2::audio::MixSpan<false,false>(cursor.samples,position,fixedStep,gains,out,tail);
                        }
                        last={tail.channel0,tail.channel1};
                        if (check) {
                            CheckSpan(voice,shadow,checked,from,to,channels,leftFrom0,rightFrom0,leftFrom1,rightFrom1);
                            for (size_t at=0;at<kGainStep*2;++at)output[start*2+at]+=checked[at];
                        }
                    } else if (check) {
                        std::array<float,2> skip{};
                        for (size_t frame=0;frame<kGainStep;++frame)Fetch(voice,shadow,skip,false);
                    }
                    fixedPosition=position+kGainStep*fixedStep;
                    ++fastSpans;
                    continue;
                }
            }
            if (fixed)unfix();
            ++generalSpans;
#endif
            if (silent) {
                // Keep the source cursor moving so a silent voice still drains its buffers.
                std::array<float,2> skip{};
                for (size_t frame=start;frame<end && !hold;++frame)
                    if (!Fetch(voice,cursor,skip,false))break;
                continue;
            }
            // The gain ramps from `from` to `to` over the block: frame k of n gets
            // from+(to-from)*k/n. k counts in a float (exact), and for a whole block (n = 16)
            // the division is the exact multiplication by 1/16; a shorter last block divides.
            const size_t span=end-start;
            const bool wholeBlock=span==kGainStep;
            const float spanValue=wholeBlock ? static_cast<float>(kGainStep):static_cast<float>(span);
            float step=0.0f;
            for (size_t frame=start;frame<end;++frame) {
                std::array<float,2> input{};
                if (!hold) {
                    if (!Fetch(voice,cursor,input,true)) { last={};break; }
                    last=input;
                } else input=last;
                step+=1.0f;
                const float gain=wholeBlock ? from+((to-from)*step)*(1.0f/static_cast<float>(kGainStep))
                                            : from+(to-from)*step/spanValue;
                float left=0.0f,right=0.0f;
                left+=input[0]*leftFrom0;
                right+=input[0]*rightFrom0;
                if (channels==2) {
                    left+=input[1]*leftFrom1;
                    right+=input[1]*rightFrom1;
                }
                output[frame*2]+=left*gain;
                output[frame*2+1]+=right*gain;
            }
        }
#if HP2_MIX_FAST_PATH
        if (fixed)unfix();
        hp2::mixerFastSpans.fetch_add(fastSpans,std::memory_order_relaxed);
        hp2::mixerGeneralSpans.fetch_add(generalSpans,std::memory_order_relaxed);
#endif
        voice.position=cursor.position;
        voice.lastInput=last;
        voice.historyFloor=cursor.floor;
        voice.history=cursor.carry;
    }
#if HP2_MIX_FAST_PATH
    // rsx_debug A: the general path's contributions for one fast span (the general loop
    // above, from the shadow cursor, which this advances) against the fast path's (checked);
    // the largest difference goes to hp2::mixerCheckWorstBits.
    void CheckSpan(Voice& voice,SourceCursor& shadow,const float* checked,float from,float to,size_t channels,
        float leftFrom0,float rightFrom0,float leftFrom1,float rightFrom1) noexcept
    {
        constexpr size_t kGainStep=hp2::audio::kMixSpanFrames;
        float worst=0.0f,step=0.0f;
        for (size_t frame=0;frame<kGainStep;++frame) {
            std::array<float,2> input{};
            if (!Fetch(voice,shadow,input,true)) { // a fast span ends inside the buffer
                worst=HUGE_VALF;
                break;
            }
            step+=1.0f;
            const float gain=from+((to-from)*step)*(1.0f/static_cast<float>(kGainStep));
            float left=input[0]*leftFrom0,right=input[0]*rightFrom0;
            if (channels==2) {
                left+=input[1]*leftFrom1;
                right+=input[1]*rightFrom1;
            }
            worst=std::max(worst,std::max(std::fabs(left*gain-checked[frame*2]),std::fabs(right*gain-checked[frame*2+1])));
        }
        RecordWorst(hp2::mixerCheckWorstBits,worst);
        hp2::mixerCheckedSpans.fetch_add(1,std::memory_order_relaxed);
    }
    // A float that is not negative orders as its bits do.
    static void RecordWorst(std::atomic<uint32_t>& worst,float value) noexcept
    {
        uint32_t bits;
        std::memcpy(&bits,&value,sizeof(bits));
        uint32_t seen=worst.load(std::memory_order_relaxed);
        while (bits>seen && !worst.compare_exchange_weak(seen,bits,std::memory_order_relaxed)) {}
    }
#endif

    // ------------------------------------------------------------ owner thread
    void destroy(Voice& voice)
    {
        std::lock_guard<DeviceLock> guard(lock);
        voice=Voice{};
    }
    Voice* find(const WorldAudioRequest& operation)
    {
        for (auto& voice:voices)
            if (voice.active && voice.sample.instance==operation.instance &&
                voice.sample.generation==operation.instanceGeneration)return &voice;
        return nullptr;
    }
    Voice& requireVoice(const WorldAudioRequest& operation)
    {
        if (auto* voice=find(operation))return *voice;
        throw Failure{WORLD_AUDIO_STALE_REFERENCE,-1,"Command has no matching physical voice"};
    }
    bool usesEffect(const WorldAudioRequest& operation) const
    {
        if (operation.instance && operation.instance->sampleType==1)return false;
        if (!operation.cue || !operation.cue->metadata)return false;
        if (operation.cue->metadataSize!=52)
            throw Failure{WORLD_AUDIO_RESOURCE_FAILURE,-1,"Effect route has no actual52-byte MSH record"};
        return operation.cue->metadata[0x26] || operation.cue->metadata[0x27];
    }
    void create(Voice& voice,const WorldAudioRequest& operation,uint32_t rate,uint16_t channels,bool assign=true)
    {
        if (!initialized || rate<1000 || rate>200000 || (channels!=1 && channels!=2))
            throw invalid("Invalid physical PCM voice format");
        destroy(voice);
        const auto envelope=hp2::audio::CaptureVoiceEnvelope(operation);
        const int core=usesEffect(operation) ? static_cast<int>((&voice-voices.data())/24):-1;
        {
            std::lock_guard<DeviceLock> guard(lock);
            voice.active=true;
            voice.sample={operation.instance,operation.instanceGeneration};
            voice.envelope=hp2::audio::NativeEnvelope(envelope);
            voice.effectCore=core;
            voice.sequence=operation.sequence;voice.bank=operation.bank;
            voice.rate=rate;voice.step=static_cast<double>(rate)/SoftwareOutputRate;
            voice.mix.Initialize(channels,operation.instance && !operation.instance->sampleType,0x3FFF,0,mode);
        }
        if (assign)required(library.Voices().Assign(operation,static_cast<uint16_t>(&voice-voices.data())),
            "Physical voice assignment rejected the retained operation");
    }
    Voice& allocate(const WorldAudioRequest& operation,uint32_t rate,uint16_t channels)
    {
        const size_t id=operation.reservedVoiceId;
        if (id>=voices.size() || operation.reservedVoiceChannels!=channels ||
            channels>voices.size()-id || (channels!=1 && channels!=2))
            throw invalid("PLAY/PRIME has no captured source channel reservation");
        auto& selected=voices[id];
        for (size_t other=0;other<voices.size();++other) {
            auto& held=voices[other];if (!held.active)continue;
            const bool same=other==id && held.sample.instance==operation.instance &&
                held.sample.generation==operation.instanceGeneration;
            if (same)continue;
            if (other<id+channels && id<other+held.mix.channels) {
                if (held.releaseTail && held.releaseAfterTail) { destroy(held);continue; }
                throw Failure{WORLD_AUDIO_STALE_REFERENCE,-1,"Captured source channel is still owned by another physical voice before its ordered STOP"};
            }
        }
        create(selected,operation,rate,channels);
        return selected;
    }
    void setMix(Voice& voice,const std::function<void(hp2::audio::NativeVoiceMix&)>& change)
    {
        // The mixer reads the coefficients; publish them under the lock.
        auto mix=voice.mix;change(mix);
        std::lock_guard<DeviceLock> guard(lock);
        voice.mix=mix;
    }
    void pitch(Voice& voice,uint32_t frequency)
    {
        const double ratio=static_cast<double>(frequency)/static_cast<double>(voice.rate);
        if (!(ratio>=1.0/kMaximumRatio) || ratio>kMaximumRatio)
            throw invalid("Authored sound pitch exceeds device range");
        std::lock_guard<DeviceLock> guard(lock);
        voice.step=static_cast<double>(frequency)/SoftwareOutputRate;
    }
    void submit(Voice& voice,std::shared_ptr<const hp2::audio::PcmWave> pcm,bool loop)
    {
        if (!pcm || pcm->sampleRate!=voice.rate || pcm->channels!=voice.mix.channels || pcm->samples.empty())
            throw Failure{WORLD_AUDIO_RESOURCE_FAILURE,-1,"PCM buffer does not match its retained physical voice"};
        std::lock_guard<DeviceLock> guard(lock);
        voice.queued.push_back({std::move(pcm),loop});
    }
    size_t queuedCount(Voice& voice)
    {
        std::lock_guard<DeviceLock> guard(lock);
        return voice.queued.size();
    }
    static size_t cueOffset(const WorldAudioBank& bank,const WorldAudioCue& cue)
    {
        const uintptr_t begin=reinterpret_cast<uintptr_t>(bank.metadata);
        const uintptr_t address=reinterpret_cast<uintptr_t>(cue.metadata);
        if (!bank.metadata || !cue.metadata || cue.metadataSize!=52 || address<begin ||
            address-begin>bank.metadataSize || bank.metadataSize-(address-begin)<52)
            throw invalid("Cue does not borrow its retained bank metadata");
        return static_cast<size_t>(address-begin);
    }
    void load(const WorldAudioRequest& operation)
    {
        const auto* bank=operation.bank;
        if (!bank || banks.count(bank))throw invalid("Invalid physical bank load");
        banks.emplace(bank,hp2::audio::NativeSoundBankCache(*bank));
        required(library.CompleteRegion(operation,true),"Real bank completion was rejected");
    }
    bool liveFile(const Voice& voice) const noexcept { return voice.fileStream && !voice.fileEnd; }
    void refillFile(Voice& voice)
    {
        // The decoder thread reads and decodes the next chunk while three are queued (about
        // 2 s of music); the pump queues it once done. The mixer only sees finished buffers.
        while (voice.fileStream && !voice.fileEnd) {
            if (voice.fileJob) {
                if (!speech.Done(*voice.fileJob)) {
                    if (!queuedCount(voice))HP2_COUNT(hp2::kCountMusicDry,1);
                    return;
                }
                const auto job=std::move(voice.fileJob);
                if (job->failure)std::rethrow_exception(job->failure);
                voice.fileEnd=job->chunk.last;
                submit(voice,std::make_shared<const hp2::audio::PcmWave>(std::move(job->chunk.pcm)),false);
                continue;
            }
            if (queuedCount(voice)>=3)return;
            voice.fileJob=std::make_shared<SpeechDecoder::MusicJob>();
            voice.fileJob->stream=voice.fileStream;
            speech.StartMusic(voice.fileJob);
            return;
        }
    }
    bool liveMovie(const Voice& voice) const noexcept
    {
        const auto* sample=voice.sample.instance;
        return sample && sample->occupied && !sample->retiring &&
            sample->generation==voice.sample.generation && voice.movieSource &&
            sample->streamSource==voice.movieSource && voice.movieSource->movie;
    }
    void refillMovie(Voice& voice)
    {
        if (!liveMovie(voice))return;
        while (queuedCount(voice)<3) {
            hp2::audio::PcmWave pcm;
            const bool read=[&] {
                HP2_PROFILE(hp2::kProfileAudioDecode);
                return hp2::audio::ReadMoviePcmChunk(*voice.movieSource,voice.movieHistory,pcm);
            }();
            if (!read)break;
            submit(voice,std::make_shared<const hp2::audio::PcmWave>(std::move(pcm)),false);
        }
    }
    bool openMovie(const WorldAudioRequest& operation)
    {
        const auto* source=operation.streamSource;
        if (!source || !source->movie || !operation.instance || operation.instance->sampleType!=3 ||
            operation.instance->streamSource!=source || operation.streamOffset || operation.streamSize!=0x7fffffffu)
            throw invalid("Movie OPEN lost its exact callback source");
        auto* voice=find(operation);
        if (!voice || voice->movieSource!=source) {
            voice=&allocate(operation,source->sampleRate,2);
            voice->movieSource=source;
        }
        refillMovie(*voice);
        if (!queuedCount(*voice))return false;
        voice->opened=true;voice->sequence=operation.sequence;
        return true;
    }
    void observe(const WorldAudioRequest& operation)
    {
        HP2_PROFILE(hp2::kProfileAudioObserve);
        bVoiceStatusSnapshot snapshot{};
        for (uint16_t id=0;id<voices.size();++id) {
            auto& voice=voices[id];if (!voice.active)continue;
            if (voice.releaseTail) {
                bool done;
                {
                    std::lock_guard<DeviceLock> guard(lock);
                    done=voice.queued.empty() || voice.envelope.Silent();
                }
                if (done) {
                    if (voice.releaseAfterTail) { destroy(voice);continue; }
                    std::lock_guard<DeviceLock> guard(lock);
                    voice.queued.clear();voice.position=0;voice.ResetHistory();voice.releaseTail=false;voice.holdInput=false;
                }
                snapshot[id]={voice.sample,voice.sequence,false,false,voice.mix.channels};
                continue;
            }
            refillMovie(voice);refillFile(voice);
            const bool buffered=queuedCount(voice)!=0;
            const bool running=voice.started && (buffered || liveMovie(voice) || liveFile(voice));
            snapshot[id]={voice.sample,voice.sequence,running,voice.opened && buffered,voice.mix.channels};
        }
        required(library.Voices().CompleteUpdate(operation,snapshot),"Matched physical voice observation was rejected");
        for (uint16_t id=0;id<voices.size();++id) {
            auto& voice=voices[id];if (!voice.active)continue;
            const bool buffered=snapshot[id].prebuffered;
            auto* sample=voice.sample.instance;
            if (buffered && voice.opened && sample && sample->occupied && !sample->retiring &&
                sample->generation==voice.sample.generation && !sample->prebuffered &&
                sample->playSequence==voice.sequence) {
                const auto ready=sample->sampleType==1 ?
                    worldAudioSpeechEvent(&queue,voice.sample,voice.sequence,4):
                    worldAudioStreamEvent(&queue,voice.sample,voice.sequence,4);
                required(ready,"Real stream readiness callback failed");
            }
        }
    }
    EffectBus& effectBus(const WorldAudioRequest& operation)
    {
        if (operation.effectCore<0 || operation.effectCore>=static_cast<int32_t>(effects.size()))
            throw invalid("Effect command has no physical core submix");
        return effects[static_cast<size_t>(operation.effectCore)];
    }
    void effectAttribute(const WorldAudioRequest& operation)
    {
        auto& effect=effectBus(operation);
        switch (operation.effectParameter) {
        case 1:
            if (operation.effectPreset!=6)
                throw Failure{WORLD_AUDIO_BACKEND_FAILURE,-1,"Only the game's actual reverb mode6 has a native mapping"};
            effect.enabled=false;return;
        case 2:effect.volume=static_cast<uint16_t>(operation.effectPreset);return;
        case 3: {
            const auto bits=static_cast<uint8_t>(static_cast<uint8_t>(operation.effectPreset)-127u);
            std::memcpy(&effect.pan,&bits,sizeof(bits));return;
        }
        case 4:
        case 5:
            if (operation.effectPreset!=0)
                throw Failure{WORLD_AUDIO_BACKEND_FAILURE,-1,"Nonzero legacy reverb timing has no verified native mapping"};
            return;
        default:throw invalid("Unknown retained effect attribute");
        }
    }
    void keyOn(Voice& voice)
    {
        std::lock_guard<DeviceLock> guard(lock);
        voice.envelope.KeyOn(outputFrames);voice.holdInput=false;voice.lastInput={};voice.ResetHistory();
        voice.started=true;voice.paused=false;voice.releaseTail=false;voice.releaseAfterTail=false;
    }
    void apply(const WorldAudioRequest& operation)
    {
        if (operation.kind==WORLD_AUDIO_INITIALIZE_DEVICE) {
            if (initialized)throw invalid("Device was initialized twice");
            initialized=true;
            return;
        }
        if (!initialized)throw invalid("No software audio endpoint");
        switch (operation.kind) {
        case WORLD_AUDIO_LOAD_REGION:load(operation);return;
        case WORLD_AUDIO_UNLOAD_BANK:
            for (auto& voice:voices)if (voice.active && voice.bank==operation.bank) {
                const auto sample=voice.sample;
                destroy(voice);
                library.Voices().ReleaseSample(sample);
            }
            recentCues.Clear();
            if (banks.erase(operation.bank)!=1)
                throw Failure{WORLD_AUDIO_STALE_REFERENCE,-1,"Unknown physical bank release"};
            return;
        case WORLD_AUDIO_SET_REGION_PATH:
            if (!std::memchr(operation.resourcePath,0,sizeof(operation.resourcePath)))
                throw invalid("Unterminated retained resource path");
            return;
        case WORLD_AUDIO_SET_CHANNEL_VOLUME:
            if (operation.channel<0 || operation.channel>=16 || !std::isfinite(operation.parameterValue))
                throw invalid("Invalid mixer publication barrier");
            return;
        case WORLD_AUDIO_DRIVER_UPDATE:observe(operation);return;
        case WORLD_AUDIO_PRIME: {
            auto* sample=operation.instance;
            if (!sample)throw invalid("Prime has no retained source");
            uint32_t rate=0;uint16_t channels=1;
            if (sample->sampleType) {
                if (!sample->streamSource)throw invalid("Stream prime has no retained format owner");
                rate=sample->streamSource->sampleRate;
                channels=sample->sampleType==3 ? 2:1;
            } else {
                if (!operation.cue || !operation.cue->metadata || operation.cue->metadataSize!=52)
                    throw Failure{WORLD_AUDIO_RESOURCE_FAILURE,-1,"Prime has no actual MSH record"};
                rate=LittleWord(operation.cue->metadata,0x20)>>16;
                channels=static_cast<uint16_t>(hp2::audio::GetChannelNum(operation.cue->metadata[0x21])+1);
            }
            (void)allocate(operation,rate,channels);return;
        }
        case WORLD_AUDIO_PLAY: {
            required(worldAudioValidateVoice(&queue,{operation.instance,operation.instanceGeneration}),
                "Retained PLAY has no live sample owner");
            Voice* voice=find(operation);
            if (!operation.instance->sampleType) {
                const auto bank=banks.find(operation.bank);
                if (bank==banks.end() || !operation.cue)
                    throw Failure{WORLD_AUDIO_RESOURCE_FAILURE,-1,"Sample bank is not physically loaded"};
                const auto at=cueOffset(*operation.bank,*operation.cue);
                auto pcm=[&] {
                    HP2_PROFILE(hp2::kProfileAudioDecode);
                    if (bank->second.Cached(at))return bank->second.Acquire(at);
                    const AudioDecodeTrace trace(3,0,operation.kind); // source 3: resident cue decoded again
                    return bank->second.Acquire(at);
                }();
                recentCues.Keep(pcm);
                voice=&allocate(operation,pcm->sampleRate,pcm->channels);
                submit(*voice,std::move(pcm),hp2::audio::GetLoop(operation.cue->metadata[0x21])!=0);
            } else if (!voice || !voice->opened) {
                throw invalid("Stream PLAY has no actual prebuffered device source");
            }
            setMix(*voice,[&](hp2::audio::NativeVoiceMix& mix) {
                mix.Initialize(mix.channels,!operation.instance->sampleType,operation.sampleVolume,operation.samplePan,mode);
            });
            pitch(*voice,operation.samplePitch);
            keyOn(*voice);
            voice->sequence=operation.sequence;
            required(library.Voices().Assign(operation,static_cast<uint16_t>(voice-voices.data())),
                "PLAY physical operation identity was rejected");
            return;
        }
        case WORLD_AUDIO_OPEN_STREAM:
        case WORLD_AUDIO_APPEND_CHAIN:
        case WORLD_AUDIO_OPEN_CHAIN: {
            const auto* source=operation.streamSource;
            if (!source || source->movie)
                throw Failure{WORLD_AUDIO_RESOURCE_FAILURE,-1,"Movie OPEN must use its retained callback pump"};
            if (operation.kind==WORLD_AUDIO_OPEN_STREAM && operation.instance &&
                operation.instance->completionKind==WORLD_AUDIO_COMPLETION_JUKEBOX) {
                // Music: a bounded file cursor, decoded chunk by chunk on this thread.
                auto prepared=[&] {
                    HP2_PROFILE(hp2::kProfileAudioDecode);
                    const AudioDecodeTrace trace(1,operation.streamSize,operation.kind);
                    return hp2::audio::PrepareJukeboxStream(hp2::audio::CaptureStreamDecodeRange(operation));
                }();
                auto& chunk=prepared.first;
                auto& voice=allocate(operation,chunk.pcm.sampleRate,chunk.pcm.channels);
                voice.fileStream=std::move(prepared.stream);voice.fileJob.reset();voice.fileEnd=chunk.last;
                submit(voice,std::make_shared<const hp2::audio::PcmWave>(std::move(chunk.pcm)),false);
                voice.opened=true;voice.sequence=operation.sequence;
                return;
            }
            auto pcm=[&] {
                if (decodedSpeech)return std::move(*decodedSpeech); // SpeechDecoder
                HP2_PROFILE(hp2::kProfileAudioDecode);
                const AudioDecodeTrace trace(2,operation.streamSize,operation.kind);
                return hp2::audio::DecodeSoundStreamRange(operation);
            }();
            Voice* voice=find(operation);
            const size_t queuedBuffers=voice ? queuedCount(*voice):0;
            const bool append=operation.kind!=WORLD_AUDIO_OPEN_STREAM && voice &&
                !voice->releaseTail && queuedBuffers;
            if (!append && operation.kind==WORLD_AUDIO_APPEND_CHAIN) {
                if (!voice)throw Failure{WORLD_AUDIO_STALE_REFERENCE,-1,"Chain append lost its primed physical voice"};
                const auto sequence=voice->sequence;
                create(*voice,operation,pcm.sampleRate,pcm.channels,false);
                voice->sequence=sequence;
            } else if (!append)voice=&allocate(operation,pcm.sampleRate,pcm.channels);
            if (queuedCount(*voice)>=64)
                throw Failure{WORLD_AUDIO_CAPACITY,-1,"Chain exceeds actual device buffer capacity"};
            submit(*voice,std::make_shared<const hp2::audio::PcmWave>(std::move(pcm)),false);
            if (operation.kind!=WORLD_AUDIO_APPEND_CHAIN) {
                voice->opened=true;voice->sequence=operation.sequence;
                required(library.Voices().Assign(operation,static_cast<uint16_t>(voice-voices.data())),
                    "OPEN physical operation identity was rejected");
            }
            return;
        }
        case WORLD_AUDIO_STOP: {
            auto* voice=find(operation);
            if (!voice) {
                for (const auto& binding:library.Voices().Voices())
                    if (binding.GetSample().instance==operation.instance &&
                        binding.GetSample().generation==operation.instanceGeneration)
                        throw Failure{WORLD_AUDIO_STALE_REFERENCE,-1,"STOP lost a still-bound physical voice"};
                required(library.Voices().CompleteStop(operation),"Matched stopped voice identity was rejected");
                return;
            }
            bool tail;
            {
                std::lock_guard<DeviceLock> guard(lock);
                tail=voice->started && !voice->paused && !voice->queued.empty();
                if (tail) {
                    // Resident voices key off into their authored release; a stream stop
                    // holds its last input through the short rate-0 release.
                    const bool stream=operation.instance->sampleType!=0;
                    voice->envelope.KeyOff(stream);voice->holdInput=stream;
                    voice->releaseTail=true;voice->releaseAfterTail=operation.releaseDeviceVoice!=0;
                } else {
                    voice->queued.clear();voice->position=0;voice->ResetHistory();
                }
                voice->started=false;voice->paused=false;
            }
            voice->opened=false;voice->movieSource=nullptr;voice->movieHistory={};
            voice->fileStream.reset();voice->fileJob.reset();voice->fileEnd=false;
            if (operation.releaseDeviceVoice) {
                if (tail) { std::lock_guard<DeviceLock> guard(lock);voice->sample={}; }
                else destroy(*voice);
            }
            required(library.Voices().CompleteStop(operation),"Matched stopped voice identity was rejected");
            return;
        }
        case WORLD_AUDIO_SET_SAMPLE_VOLUME: {
            auto& voice=requireVoice(operation);
            setMix(voice,[&](hp2::audio::NativeVoiceMix& mix) { mix.SetVolume(operation.sampleVolume,mode); });
            return;
        }
        case WORLD_AUDIO_SET_PITCH_OFFSET:pitch(requireVoice(operation),operation.samplePitch);return;
        case WORLD_AUDIO_SET_CONTROL_CODE: {
            auto& voice=requireVoice(operation);
            setMix(voice,[&](hp2::audio::NativeVoiceMix& mix) { mix.SetAzimuth(operation.controlCode,mode); });
            return;
        }
        case WORLD_AUDIO_SET_PAUSED: {
            auto& voice=requireVoice(operation);
            std::lock_guard<DeviceLock> guard(lock);
            voice.paused=operation.parameterValue!=0.0f;
            return;
        }
        case WORLD_AUDIO_SET_MUTED: {
            auto& voice=requireVoice(operation);
            setMix(voice,[&](hp2::audio::NativeVoiceMix& mix) {
                mix.Mute(operation.muted!=0,operation.instance->savedMuteVolume,mode);
            });
            voice.muted=operation.muted!=0;return;
        }
        case WORLD_AUDIO_FADE_VOLUME:
            if (!std::isfinite(operation.parameterValue) || operation.durationMilliseconds<=32)
                throw invalid("Invalid CPU fade publication");
            return;
        case WORLD_AUDIO_SET_CORE_EFFECT_VOLUME:effectBus(operation).volume=operation.effectCoreVolume;return;
        case WORLD_AUDIO_SET_CORE_EFFECT_PAN:effectBus(operation).pan=operation.effectCorePan;return;
        case WORLD_AUDIO_SET_CORE_EFFECT_ATTRIBUTE:effectAttribute(operation);return;
        case WORLD_AUDIO_SET_CORE_EFFECT_ENABLED:
            if (operation.effectPreset!=0 && operation.effectPreset!=1)
                throw invalid("Invalid retained effect enable value");
            effectBus(operation).enabled=operation.effectPreset!=0;return;
        case WORLD_AUDIO_SET_AUDIO_MODE:
            if (operation.audioMode<0 || operation.audioMode>2)throw invalid("Invalid retained audio output mode");
            mode=static_cast<uint8_t>(operation.audioMode+1);
            for (auto& voice:voices)if (voice.active)
                setMix(voice,[&](hp2::audio::NativeVoiceMix& mix) { mix.SetMode(mode); });
            return;
        default:
            throw Failure{WORLD_AUDIO_BACKEND_FAILURE,-1,"This retained SDK DSP/device operation has no software mapping"};
        }
    }
    WorldAudioResult pump(size_t maximum)
    {
        if (std::this_thread::get_id()!=thread || queue.generation!=generation)return WORLD_AUDIO_STALE_REFERENCE;
        if (library.softwareFailure_.result!=WORLD_AUDIO_OK)return library.softwareFailure_.result;
        const auto fail=[&](WorldAudioResult result,const std::string& reason) {
            const auto& operation=commands.Current();
            library.softwareFailure_={result,operation ? operation->kind:WORLD_AUDIO_INITIALIZE_DEVICE,
                operation ? operation->sequence:0,-1,reason};
            return result;
        };
        try {
            {
                HP2_PROFILE(hp2::kProfileAudioRefill);
                for (auto& voice:voices)if (voice.active && !voice.releaseTail)refillFile(voice);
            }
            const auto result=commands.Pump(queue,maximum,[&](const WorldAudioRequest& operation) {
                HP2_COUNT(hp2::kCountAudioRequests,1);
                using Applied=hp2::audio::NativeAudioApply;
                const bool chain=operation.kind==WORLD_AUDIO_OPEN_CHAIN || operation.kind==WORLD_AUDIO_APPEND_CHAIN;
                if (operation.instance && operation.instance->retiring && operation.kind!=WORLD_AUDIO_STOP) {
                    if (chain)speech.Forget(operation.sequence);
                    return Applied::Cancelled;
                }
                if (operation.kind==WORLD_AUDIO_OPEN_STREAM && operation.streamSource && operation.streamSource->movie) {
                    if (!openMovie(operation))return Applied::Blocked;
                } else if (chain && operation.instance) {
                    const auto job=speech.Find(operation.sequence);
                    if (!job) {
                        speech.Start(operation.sequence,hp2::audio::CaptureStreamDecodeRange(operation));
                        return Applied::Blocked;
                    }
                    if (!speech.Done(*job))return Applied::Blocked;
                    speech.Forget(operation.sequence);
                    if (job->failure)std::rethrow_exception(job->failure);
                    decodedSpeech=&job->pcm;
                    struct Clear {hp2::audio::PcmWave*& pointer;~Clear(){pointer=nullptr;}} clear{decodedSpeech};
                    apply(operation);
                } else apply(operation);
                return Applied::Applied;
            });
            required(result,"Completed physical request acknowledgement failed");
        } catch (const Failure& failure) {
            return fail(failure.result,failure.reason);
        } catch (const std::bad_alloc&) {
            return fail(WORLD_AUDIO_CAPACITY,"Native audio allocation failed");
        } catch (const std::exception& error) {
            const auto& operation=commands.Current();
            std::string context;
            if (operation && operation->kind==WORLD_AUDIO_LOAD_REGION)
                context=std::string("Bank '")+operation->regionName+"': ";
            else if (operation && operation->streamSource)
                context=std::string("Stream '")+operation->streamSource->path+"': ";
            else if (operation && operation->cue && operation->cue->name)
                context=std::string("Cue '")+operation->cue->name+"': ";
            return fail(WORLD_AUDIO_RESOURCE_FAILURE,context+error.what());
        }
        return WORLD_AUDIO_OK;
    }
};

void bSound::SoftwareDeleter::operator()(SoftwareDevice* device) const noexcept { delete device; }

WorldAudioResult bSound::OpenSoftwareDevice()
{
    if (!queue_ || !status_ || softwareDevice_ || !queue_->count ||
        queue_->retainedCount!=queue_->count ||
        queue_->requests[queue_->readIndex].kind!=WORLD_AUDIO_INITIALIZE_DEVICE)
        return WORLD_AUDIO_INVALID_BINDING;
    softwareFailure_={};
    try {
        auto device=std::unique_ptr<SoftwareDevice,SoftwareDeleter>(new SoftwareDevice(*this));
        std::lock_guard<std::mutex> guard(g_lifetime);
        softwareDevice_=std::move(device);
    } catch (const std::bad_alloc&) { return WORLD_AUDIO_CAPACITY; }
    const auto result=softwareDevice_->pump(1);
    if (result!=WORLD_AUDIO_OK) {
        const auto failure=softwareFailure_;
        const auto closed=CloseSoftwareDevice();
        softwareFailure_=failure;
        if (softwareDevice_)return closed;
    }
    return result;
}

WorldAudioResult bSound::PumpSoftwareDevice(size_t maximumOperations)
{
    if (!softwareDevice_)return WORLD_AUDIO_INVALID_BINDING;
    return softwareDevice_->pump(maximumOperations);
}

void bSound::MixSoftwareDevice(float* interleavedStereo,size_t frames) noexcept
{
    std::lock_guard<std::mutex> guard(g_lifetime);
    if (softwareDevice_)softwareDevice_->Mix(interleavedStereo,frames);
    else std::memset(interleavedStereo,0,frames*2*sizeof(float));
}

bool bSound::TakeSoftwareMixStatistics(uint32_t& voices,float& peak,uint64_t& frames) noexcept
{
    uint64_t clipped=0;
    return TakeSoftwareMixStatistics(voices,peak,frames,clipped);
}

bool bSound::TakeSoftwareMixStatistics(uint32_t& voices,float& peak,uint64_t& frames,uint64_t& clipped) noexcept
{
    std::lock_guard<std::mutex> lifetime(g_lifetime);
    if (!softwareDevice_)return false;
    auto& device=*softwareDevice_;
    std::lock_guard<DeviceLock> guard(device.lock);
    voices=device.maximumVoices;peak=device.peak;frames=device.outputFrames;clipped=device.clipped;
    device.maximumVoices=0;device.peak=0.0f;device.clipped=0;
    return true;
}

std::string bSound::DescribeSoftwareVoices() const
{
    std::lock_guard<std::mutex> lifetime(g_lifetime);
    if (!softwareDevice_)return "closed";
    auto& device=*softwareDevice_;
    std::lock_guard<DeviceLock> guard(device.lock);
    std::string text="master="+std::to_string(device.masterGain);
    for (size_t index=0;index<device.voices.size();++index) {
        const auto& voice=device.voices[index];
        if (!voice.active)continue;
        // The peak of the front buffer's first 4096 samples: a whole engine loop or stream
        // chunk, for every voice, under the device lock, held up the mixer and the frame.
        int maximum=0;
        if (!voice.queued.empty()) {
            const auto& samples=voice.queued.front().pcm->samples;
            const size_t scanned=std::min<size_t>(samples.size(),4096);
            for (size_t index=0;index<scanned;++index)
                maximum=std::max(maximum,std::abs(static_cast<int>(samples[index])));
        }
        char entry[200];
        std::snprintf(entry,sizeof(entry)," v%zu{st=%d pa=%d mu=%d env=%u/%d mix=%.3f,%.3f,%.3f,%.3f vol=%u q=%zu max=%d pos=%.0f step=%.3f}",
            index,voice.started,voice.paused,voice.muted,static_cast<unsigned>(voice.envelope.Level()),
            static_cast<int>(voice.envelope.State()),voice.mix.output[0][0],voice.mix.output[0][1],
            voice.mix.output[1][0],voice.mix.output[1][1],static_cast<unsigned>(voice.mix.volume),voice.queued.size(),
            maximum,voice.position,voice.step);
        text+=entry;
    }
    return text;
}

void bSound::SetSoftwareMasterVolume(float gain) noexcept
{
    if (!softwareDevice_ || !std::isfinite(gain))return;
    std::lock_guard<DeviceLock> guard(softwareDevice_->lock);
    softwareDevice_->masterGain=std::clamp(gain,0.0f,1.0f);
}

WorldAudioResult bSound::CloseSoftwareDevice()
{
    if (!softwareDevice_ || std::this_thread::get_id()!=softwareDevice_->thread)
        return WORLD_AUDIO_INVALID_BINDING;
    auto& device=*softwareDevice_;
    if (queue_->generation!=device.generation)return WORLD_AUDIO_STALE_REFERENCE;
    for (auto& voice:device.voices) {
        const auto sample=voice.sample;
        device.destroy(voice);
        if (sample.instance && sample.instance->occupied && sample.instance->generation==sample.generation) {
            sample.instance->hasHandle=0;sample.instance->playing=0;
            voices_.ReleaseSample(sample);
        }
    }
    {
        std::lock_guard<std::mutex> guard(g_lifetime);
        softwareDevice_.reset();
    }
    return CancelDeviceRequestsAfterClose();
}
#endif
