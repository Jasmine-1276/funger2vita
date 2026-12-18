#include "termina/audio.hpp"
#include "termina/startup_log.hpp"

#include <SDL.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include "termina/movie_audio.hpp"
#include <iostream>
#include <mutex>
#include <sstream>
#include <thread>
#if TERMINA_VITA
#include <psp2/kernel/threadmgr.h>
#endif

#if TERMINA_HAS_VORBISFILE
#include <vorbis/vorbisfile.h>
#endif

namespace termina {
namespace {
constexpr int kOutputFrequency = 44100;
constexpr std::size_t kTrackCount = 16;
constexpr std::size_t kRingFrames = 16384;
constexpr std::uint32_t kRingMask = static_cast<std::uint32_t>(kRingFrames - 1);
constexpr std::uint32_t kBufferTargetFrames =
    static_cast<std::uint32_t>(kRingFrames * 3 / 4);
constexpr std::uint64_t kMeBgmFadeInFrames = kOutputFrequency / 2;
constexpr auto kDecoderPollInterval = std::chrono::milliseconds(10);
}

struct AudioManager::StreamingState {
    struct Track {
        std::array<std::int16_t, kRingFrames * 2> pcm{};
        std::atomic<std::uint32_t> readFrame{0};
        std::atomic<std::uint32_t> writtenFrame{0};
        std::atomic<bool> active{false};
        std::atomic<bool> eof{false};
        std::atomic<bool> paused{false};
        int sourceRate = kOutputFrequency;
        int baseVolume = 100;
        int pan = 0;
        int optionCategory = 1;
        double sourceFramesPerOutputFrame = 1.0;
        double phase = 0.0;
        std::string name;
        int pitch = 100;
        std::uint64_t playedSourceFrames = 0;
        double startPositionSeconds = 0.0, durationSeconds = 0.0;
        std::uint64_t voiceSequence = 0;
        std::uint64_t fadeFramesRemaining = 0;
        std::uint64_t fadeFramesTotal = 0;
        std::uint64_t fadeInFramesRemaining = 0;
        std::uint64_t fadeInFramesTotal = 0;
    };

#if TERMINA_HAS_VORBISFILE
    struct MemoryOgg {
        std::shared_ptr<const std::vector<unsigned char>> bytes;
        std::size_t offset=0;
        static std::size_t read(void* target,std::size_t size,std::size_t count,void* opaque) {
            auto& stream=*static_cast<MemoryOgg*>(opaque);
            if(!size) return 0;
            const std::size_t items=std::min(count,(stream.bytes->size()-stream.offset)/size);
            std::memcpy(target,stream.bytes->data()+stream.offset,items*size);stream.offset+=items*size;return items;
        }
        static int seek(void* opaque,ogg_int64_t offset,int whence) {
            auto& stream=*static_cast<MemoryOgg*>(opaque);
            const ogg_int64_t base=whence==SEEK_SET?0:whence==SEEK_CUR?static_cast<ogg_int64_t>(stream.offset):
                whence==SEEK_END?static_cast<ogg_int64_t>(stream.bytes->size()):-1;
            if(base<0 || offset < -base || offset > static_cast<ogg_int64_t>(stream.bytes->size())-base) return -1;
            stream.offset=static_cast<std::size_t>(base+offset);return 0;
        }
        static long tell(void* opaque) {return static_cast<long>(static_cast<MemoryOgg*>(opaque)->offset);}
        static int close(void*) {return 0;}
        int open(OggVorbis_File& file) {
            const ov_callbacks callbacks{read, seek, close, tell};
            return ov_open_callbacks(this, &file, nullptr, 0, callbacks);
        }
    };
    struct FootstepPcm {
        std::vector<char> bytes;
        int channels = 0;
        int rate = 0;
    };
    struct Decoder {
        OggVorbis_File file{};
        bool opened = false;
        bool looping = false;
        bool decodedSinceLoop = false;
        int channels = 0;
        int sampleRate = 0;
        fs::path path;
        std::unique_ptr<MemoryOgg> memory;
        std::shared_ptr<const FootstepPcm> pcm;
        std::size_t pcmOffset = 0;
    };

    struct QueuedCue {
        AudioCue cue;
        fs::path gameRoot;
    };
#endif

    SDL_AudioDeviceID device = 0;
#if TERMINA_VITA
    bool profileAffinity = false;
    int affinityMask = 0;
    std::atomic<int> callbackAffinity{-1};
    std::atomic<int> callbackAffinityResult{0};
    bool reportedCallbackAffinity = false;
#endif
    MovieAudio* movie = nullptr; // guarded by SDL_LockAudioDevice on changes
#if TERMINA_HAS_VORBISFILE
    std::array<Track, kTrackCount> tracks;
    std::array<Decoder, kTrackCount> decoders;
    std::array<std::atomic<int>, 5> optionVolumes{{
        100, 100, 100, 100, 100
    }};
    std::atomic<bool> resumeBgmAfterMe{false};
    std::atomic<int> screenGainTarget{10000};
    double screenGain = 1.0;
    std::uint64_t voiceSequence = 0;
    std::mutex commandMutex;
    std::condition_variable commandReady;
    std::deque<QueuedCue> commands;
    std::map<std::string,std::shared_ptr<const std::vector<unsigned char>>> audioFiles;
    std::map<std::string,std::shared_ptr<const FootstepPcm>> footstepPcm;
    std::size_t footstepPcmBytes = 0;
    std::size_t audioFileBytes=0;
    std::size_t audioPreloadFailures=0;
    std::atomic<std::size_t> preloadPending{0};
    std::atomic<std::size_t> synchronizedStartsPending{0};
    std::thread worker;
    std::atomic<bool> workerFailed{false};
    bool stopping = false;
#endif
};

namespace {

#if TERMINA_HAS_VORBISFILE
template <typename State>
void writeDecodedFrames(State& state, std::size_t channel,
                        const char* data, std::size_t frames) {
    auto& track = state.tracks[channel];
    const auto& decoder = state.decoders[channel];
    std::uint32_t write = track.writtenFrame.load(std::memory_order_relaxed);
    for (std::size_t frame = 0; frame < frames; ++frame) {
        const std::uint32_t ringFrame =
            (write + static_cast<std::uint32_t>(frame)) & kRingMask;
        std::int16_t left = 0;
        std::int16_t right = 0;
        if (decoder.channels == 1) {
            std::memcpy(&left, data + frame * sizeof(std::int16_t),
                        sizeof(std::int16_t));
            right = left;
        } else {
            std::memcpy(&left, data + frame * 2 * sizeof(std::int16_t),
                        sizeof(std::int16_t));
            std::memcpy(&right, data + (frame * 2 + 1) * sizeof(std::int16_t),
                        sizeof(std::int16_t));
        }
        track.pcm[static_cast<std::size_t>(ringFrame) * 2] = left;
        track.pcm[static_cast<std::size_t>(ringFrame) * 2 + 1] = right;
    }
    track.writtenFrame.store(write + static_cast<std::uint32_t>(frames),
                             std::memory_order_release);
}

template <typename State>
void stopDecoder(State& state, std::size_t channel) {
    auto& decoder = state.decoders[channel];
    if (decoder.opened) {
        if (!decoder.pcm) ov_clear(&decoder.file);
        decoder.opened = false;
    }
    decoder.memory.reset();
    decoder.pcm.reset();
    decoder.pcmOffset = 0;
    if (state.device) SDL_LockAudioDevice(state.device);
    auto& track = state.tracks[channel];
    track.active.store(false, std::memory_order_release);
    track.paused.store(false, std::memory_order_release);
    track.eof.store(false, std::memory_order_release);
    track.readFrame.store(0, std::memory_order_relaxed);
    track.writtenFrame.store(0, std::memory_order_relaxed);
    track.phase = 0.0;
    track.fadeFramesRemaining = 0;
    track.fadeFramesTotal = 0;
    track.fadeInFramesRemaining = 0;
    track.fadeInFramesTotal = 0;
    if (state.device) SDL_UnlockAudioDevice(state.device);
    decoder.path.clear();
}

template <typename State>
void resumeBgmAfterMe(State& state) {
    if (!state.resumeBgmAfterMe.exchange(false, std::memory_order_acq_rel))
        return;
    if (!state.device) return;
    SDL_LockAudioDevice(state.device);
    auto& bgm = state.tracks[0];
    if (bgm.active.load(std::memory_order_acquire)) {
        bgm.paused.store(false, std::memory_order_release);
        bgm.fadeInFramesTotal = kMeBgmFadeInFrames;
        bgm.fadeInFramesRemaining = kMeBgmFadeInFrames;
    }
    SDL_UnlockAudioDevice(state.device);
}

template <typename State>
void stopChannel(State& state, std::size_t channel) {
    stopDecoder(state, channel);
    if (channel == 0) {
        state.resumeBgmAfterMe.store(false, std::memory_order_release);
    } else if (channel == 2) {
        resumeBgmAfterMe(state);
    }
}

template <typename State>
void closeFinishedDecoders(State& state) {
    for (std::size_t channel = 0; channel < kTrackCount; ++channel) {
        if (state.decoders[channel].opened &&
            !state.tracks[channel].active.load(std::memory_order_acquire)) {
            if (channel == 2) resumeBgmAfterMe(state);
            stopDecoder(state, channel);
        }
    }
}

template <typename State>
bool hasActiveDecoder(const State& state) {
    for (std::size_t channel = 0; channel < kTrackCount; ++channel) {
        if (state.decoders[channel].opened &&
            state.tracks[channel].active.load(std::memory_order_acquire) &&
            !state.tracks[channel].eof.load(std::memory_order_acquire)) {
            return true;
        }
    }
    return false;
}

template <typename State>
bool fillDecoder(State& state, std::size_t channel) {
    auto& decoder = state.decoders[channel];
    auto& track = state.tracks[channel];
    if (!decoder.opened ||
        !track.active.load(std::memory_order_acquire) ||
        track.eof.load(std::memory_order_acquire)) return false;

    bool filled = false;
    std::array<char, 16384> decoded{};
    for (int pass = 0; pass < 4; ++pass) {
        const std::uint32_t write =
            track.writtenFrame.load(std::memory_order_relaxed);
        const std::uint32_t read =
            track.readFrame.load(std::memory_order_acquire);
        const std::uint32_t buffered = write - read;
        if (buffered >= kBufferTargetFrames) break;
        const std::uint32_t freeFrames =
            static_cast<std::uint32_t>(kRingFrames) - buffered;
        const std::size_t requestFrames = std::min<std::size_t>(
            {freeFrames, decoded.size() /
                (sizeof(std::int16_t) * static_cast<std::size_t>(decoder.channels)),
             4096});
        if (requestFrames == 0) break;
        const int requestBytes = static_cast<int>(
            requestFrames * sizeof(std::int16_t) *
            static_cast<std::size_t>(decoder.channels));
        int bitstream = 0;
        long bytes = 0;
        if (decoder.pcm) {
            const auto& pcm = decoder.pcm->bytes;
            const auto count = std::min<std::size_t>(requestBytes, pcm.size() - decoder.pcmOffset);
            if (count) std::memcpy(decoded.data(), pcm.data() + decoder.pcmOffset, count);
            decoder.pcmOffset += count;
            bytes = static_cast<long>(count);
        } else bytes = ov_read(
            &decoder.file, decoded.data(), requestBytes,
            SDL_BYTEORDER == SDL_BIG_ENDIAN, 2, 1, &bitstream);
        if (bytes < 0) {
            std::cerr << "[Termina audio] Audio decoding failed for "
                      << decoder.path.string() << " (decoder code " << bytes
                      << ").\n";
            writeStartupLog("Audio stream decode failed: " +
                            decoder.path.string() + ", decoder code " +
                            std::to_string(bytes) + ".");
            track.eof.store(true, std::memory_order_release);
            break;
        }
        if (bytes == 0) {
            if (decoder.looping && decoder.decodedSinceLoop &&
                ov_pcm_seek(&decoder.file, 0) == 0) {
                decoder.decodedSinceLoop = false;
                continue;
            }
            if (decoder.looping && !decoder.decodedSinceLoop) {
                std::cerr << "[Termina audio] Refusing to loop an empty OGG: "
                          << decoder.path.string() << '\n';
                writeStartupLog("Audio stream contained no data and could not loop: " +
                                decoder.path.string() + ".");
            }
            track.eof.store(true, std::memory_order_release);
            break;
        }
        const std::size_t frameBytes = sizeof(std::int16_t) *
            static_cast<std::size_t>(decoder.channels);
        bool validFormat = static_cast<std::size_t>(bytes) % frameBytes == 0;
        if (!decoder.pcm) {
            const auto* info = ov_info(&decoder.file, bitstream);
            validFormat = validFormat && info && info->channels == decoder.channels && info->rate == decoder.sampleRate;
        }
        if (!validFormat) {
            std::cerr << "[Termina audio] OGG changes stream format within "
                      << decoder.path.string() << ".\n";
            writeStartupLog("Audio stream has an unsupported mid-stream format change: " +
                            decoder.path.string() + ".");
            track.eof.store(true, std::memory_order_release);
            break;
        }
        const std::size_t frames = static_cast<std::size_t>(bytes) / frameBytes;
        if (frames == 0) break;
        decoder.decodedSinceLoop = true;
        writeDecodedFrames(state, channel, decoded.data(), frames);
        filled = true;
    }
    return filled;
}

template <typename State>
void startStream(State& state, const AudioCue& cue, const fs::path& path,
                 const std::string& category) {
    std::size_t channel = 0;
    bool looping = false;
    if (category == "bgm") {
        channel = 0;
        looping = true;
    } else if (category == "bgs") {
        channel = 1;
        looping = true;
    } else if (category == "me") {
        channel = 2;
    } else {
        channel = kTrackCount;
        for (std::size_t candidate = 3; candidate < kTrackCount; ++candidate) {
            if (!state.decoders[candidate].opened &&
                !state.tracks[candidate].active.load(std::memory_order_acquire)) {
                channel = candidate;
                break;
            }
        }
        if (channel == kTrackCount) {
            // Reuse the oldest effect's tail rather than dropping new effects
            // when several walking characters fill the bounded voice pool.
            channel=3;
            for(std::size_t candidate=4;candidate<kTrackCount;++candidate)
                if(state.tracks[candidate].voiceSequence<state.tracks[channel].voiceSequence)channel=candidate;
        }
    }

    auto& decoder = state.decoders[channel];
    auto& track = state.tracks[channel];
    if ((category == "bgm" || category == "bgs") && cue.positionSeconds < 0.0 && decoder.opened && decoder.path == path &&
        track.active.load(std::memory_order_acquire)) {
        const int volume = std::clamp(cue.volume, 0, 100);
        const int pan = std::clamp(cue.pan, -100, 100);
        const int pitch = std::clamp(cue.pitch, 50, 150);
        SDL_LockAudioDevice(state.device);
        track.baseVolume = volume;
        track.pan = pan;
        track.pitch = pitch;
        track.sourceFramesPerOutputFrame =
            static_cast<double>(decoder.sampleRate) * pitch /
            (100.0 * kOutputFrequency);
        SDL_UnlockAudioDevice(state.device);
        return;
    }

    OggVorbis_File openedFile{};
    std::unique_ptr<typename State::MemoryOgg> memory;
    const auto resident=state.audioFiles.find(path.string());
    if(category=="se" && !state.audioFiles.empty() && resident==state.audioFiles.end())
        writeStartupLog("[battle-audio-miss] "+path.string());
    const auto cached = state.footstepPcm.find(path.string());
    const auto pcm = category == "se" && cached != state.footstepPcm.end() ? cached->second : nullptr;
    int sourceRate = 0, sourceChannels = 0;
    double duration = 0;
    if (pcm) {
        sourceRate = pcm->rate;
        sourceChannels = pcm->channels;
        duration = pcm->bytes.size() / (double(sourceRate) * sourceChannels * sizeof(std::int16_t));
    } else {
    int openResult=0;
    if(resident!=state.audioFiles.end()) {
        memory=std::make_unique<typename State::MemoryOgg>();memory->bytes=resident->second;
        openResult = memory->open(openedFile);
    } else openResult=ov_fopen(path.string().c_str(),&openedFile);
    if (openResult != 0) {
        std::cerr << "[Termina audio] Could not decode OGG " << path.string()
                  << ".\n";
        writeStartupLog("Could not open OGG stream: " + path.string() + ".");
        return;
    }
    const vorbis_info* info = ov_info(&openedFile, -1);
    if (!info || info->rate <= 0 ||
        (info->channels != 1 && info->channels != 2)) {
        std::cerr << "[Termina audio] Unsupported OGG stream layout in "
                  << path.string() << "; only mono/stereo Vorbis is supported.\n";
        writeStartupLog("Unsupported OGG stream layout: " + path.string() + ".");
        ov_clear(&openedFile);
        return;
    }
    sourceRate = static_cast<int>(info->rate);
    sourceChannels = info->channels;
    duration = std::max(0.0,ov_time_total(&openedFile,-1));
    }
    double startPosition = std::max(0.0, cue.positionSeconds);
    if(looping && duration>0)startPosition=std::fmod(startPosition,duration);

    if (decoder.opened) stopDecoder(state, channel);
    decoder.file = openedFile;
    decoder.memory=std::move(memory);
    decoder.pcm = pcm;
    decoder.opened = true;
    decoder.looping = looping;
    decoder.decodedSinceLoop = false;
    decoder.channels = sourceChannels;
    decoder.sampleRate = sourceRate;
    decoder.path = path;
    // Seeking initializes codec state containing pointers into OggVorbis_File.
    // Do it only after the file lives at its permanent decoder address.
    if (pcm) {
        startPosition = std::min(startPosition, duration);
        decoder.pcmOffset = std::min(pcm->bytes.size(),
            static_cast<std::size_t>(startPosition * sourceRate) * sourceChannels * sizeof(std::int16_t));
    } else if(startPosition>0 && ov_time_seek(&decoder.file,startPosition)!=0) {
        startPosition=0;ov_time_seek(&decoder.file,0);
    }

    const int pitch = std::clamp(cue.pitch, 50, 150);
    SDL_LockAudioDevice(state.device);
    track.readFrame.store(0, std::memory_order_relaxed);
    track.writtenFrame.store(0, std::memory_order_relaxed);
    track.eof.store(false, std::memory_order_relaxed);
    track.paused.store(false, std::memory_order_relaxed);
    track.sourceRate = sourceRate;
    track.baseVolume = std::clamp(cue.volume, 0, category=="se"?1000:100);
    track.pan = std::clamp(cue.pan, -100, 100);
    track.optionCategory = category == "bgm" ? 1 :
        category == "bgs" ? 2 : category == "me" ? 3 : 4;
    track.sourceFramesPerOutputFrame =
        static_cast<double>(sourceRate) * pitch /
        (100.0 * kOutputFrequency);
    track.phase = 0.0;
    track.name=cue.name;track.pitch=pitch;track.playedSourceFrames=0;
    track.voiceSequence=++state.voiceSequence;
    track.startPositionSeconds=startPosition;track.durationSeconds=duration;
    track.fadeFramesRemaining = 0;
    track.fadeFramesTotal = 0;
    track.fadeInFramesRemaining = 0;
    track.fadeInFramesTotal = 0;
    if (channel == 2) {
        const bool pauseBgm =
            state.tracks[0].active.load(std::memory_order_acquire) &&
            !state.tracks[0].paused.load(std::memory_order_acquire);
        if (pauseBgm) {
            state.tracks[0].paused.store(true, std::memory_order_release);
            state.resumeBgmAfterMe.store(true, std::memory_order_release);
        }
    }
    track.active.store(true, std::memory_order_release);
    if (channel == 0 && state.tracks[2].active.load(std::memory_order_acquire) &&
        state.resumeBgmAfterMe.load(std::memory_order_acquire)) {
        track.paused.store(true, std::memory_order_release);
    }
    SDL_UnlockAudioDevice(state.device);

    // Resident battle SEs are routine playback. A synchronous host0/SD log
    // flush per cue can stall other threads and delay filling the PCM rings.
    // Keep cache-miss/decode errors and nonresident stream diagnostics above.
    if(category=="se" && (pcm || resident!=state.audioFiles.end())) return;

    std::ostringstream message;
    message << "Audio stream opened: " << category << ", " << path.string()
            << ", " << sourceRate << " Hz, " << sourceChannels
            << " channel(s), pitch " << pitch
            << "; resident_ogg=" << (resident!=state.audioFiles.end()?1:0)
            << "; PCM ring capacity " << kRingFrames << " frames.";
    writeStartupLog(message.str());
}

template <typename State>
void predecodeFootstep(State& state, const std::string& key) {
    if (state.footstepPcm.count(key)) return;
    constexpr std::size_t clipLimit = 512 * 1024;
    constexpr std::size_t cacheLimit = 8 * 1024 * 1024;
    const auto encoded = state.audioFiles.find(key);
    if (encoded == state.audioFiles.end() || state.footstepPcmBytes >= cacheLimit) return;
    typename State::MemoryOgg memory;
    memory.bytes = encoded->second;
    OggVorbis_File file{};
    if (memory.open(file) != 0) return;
    const auto* info = ov_info(&file, -1);
    const auto frames = ov_pcm_total(&file, -1);
    const auto limit = std::min(clipLimit, cacheLimit - state.footstepPcmBytes);
    if (!info || info->rate <= 0 || (info->channels != 1 && info->channels != 2) ||
        frames <= 0 || static_cast<std::uint64_t>(frames) > limit / (info->channels * sizeof(std::int16_t))) {
        ov_clear(&file);
        return;
    }
    auto pcm = std::make_shared<typename State::FootstepPcm>();
    pcm->channels = info->channels;
    pcm->rate = static_cast<int>(info->rate);
    pcm->bytes.resize(static_cast<std::size_t>(frames) * pcm->channels * sizeof(std::int16_t));
    std::size_t offset = 0;
    while (offset < pcm->bytes.size()) {
        int bitstream = 0;
        const auto count = ov_read(&file, pcm->bytes.data() + offset,
            static_cast<int>(pcm->bytes.size() - offset), SDL_BYTEORDER == SDL_BIG_ENDIAN, 2, 1, &bitstream);
        const auto* stream = ov_info(&file, bitstream);
        if (count <= 0 || !stream || stream->channels != pcm->channels || stream->rate != pcm->rate) break;
        offset += static_cast<std::size_t>(count);
    }
    ov_clear(&file);
    if (offset != pcm->bytes.size()) return;
    state.footstepPcmBytes += offset;
    state.footstepPcm.emplace(key, std::move(pcm));
    writeStartupLog("Footstep PCM cached: " + key + ", bytes=" + std::to_string(offset));
}

template <typename State>
void processCue(State& state, const AudioCue& cue, const fs::path& gameRoot) {
    if(cue.action=="preload-reset") {
        // Keep recurring map effects resident across battle preload resets.
        state.audioFileBytes=0;
        for(auto it=state.audioFiles.begin();it!=state.audioFiles.end();) {
            const auto name = fs::path(it->first).stem().string();
            if(name.rfind("footstep",0)==0 || name == "heartbeat_387072__tobiasludwig__heartbeat_01") {
                state.audioFileBytes+=it->second->size();++it;
            }
            else it=state.audioFiles.erase(it);
        }
        state.audioPreloadFailures=0;return;
    }
    const std::string category = lower(cue.category);
    const bool knownCategory = category == "bgm" || category == "bgs" ||
        category == "me" || category == "se";
    if (!knownCategory) {
        std::cerr << "[Termina audio] Unsupported audio category: "
                  << cue.category << '\n';
        writeStartupLog("Unsupported audio category: " + cue.category + ".");
        return;
    }
    const std::size_t channel = category == "bgm" ? 0 :
        category == "bgs" ? 1 : category == "me" ? 2 : kTrackCount;
    if (cue.action == "stop") {
        if (category == "se") {
            for (std::size_t index = 3; index < kTrackCount; ++index)
                stopChannel(state, index);
        } else {
            stopChannel(state, channel);
        }
        return;
    }
    if (cue.action == "fade") {
        const auto applyFade = [&state, &cue](std::size_t index) {
            auto& track = state.tracks[index];
            if (!track.active.load(std::memory_order_acquire)) return;
            const double seconds = std::clamp(cue.durationSeconds, 0.0, 3600.0);
            const auto frames = static_cast<std::uint64_t>(
                std::llround(seconds * kOutputFrequency));
            if (frames == 0) {
                stopChannel(state, index);
                return;
            }
            SDL_LockAudioDevice(state.device);
            track.fadeFramesTotal = frames;
            track.fadeFramesRemaining = frames;
            SDL_UnlockAudioDevice(state.device);
        };
        if (category == "se") {
            for (std::size_t index = 3; index < kTrackCount; ++index)
                applyFade(index);
        } else {
            applyFade(channel);
        }
        return;
    }
    if (cue.action != "play" && cue.action != "preload") {
        std::cerr << "[Termina audio] Unsupported audio action: "
                  << cue.action << '\n';
        writeStartupLog("Unsupported audio action: " + cue.action + ".");
        return;
    }

    fs::path relative(cue.name);
    if (relative.is_absolute() || relative.has_root_name()) {
        writeStartupLog("Rejected absolute audio asset path.");
        return;
    }
    for (const auto& part : relative) {
        if (part == "..") {
            writeStartupLog("Rejected parent traversal in audio asset path.");
            return;
        }
    }
    fs::path asset = gameRoot / "audio" / category / relative;
    if (asset.has_extension()) {
        if (lower(asset.extension().string()) != ".ogg") {
            std::cerr << "[Termina audio] Ignoring non-OGG asset reference: "
                      << asset.string() << '\n';
            writeStartupLog("Ignored non-OGG audio asset: " + asset.string() + ".");
            return;
        }
        asset.replace_extension();
    }
    asset += ".ogg";
    std::error_code error;
    const bool resident=state.audioFiles.find(asset.string())!=state.audioFiles.end();
    if (!resident && !state.footstepPcm.count(asset.string()) &&
        (!fs::is_regular_file(asset, error) || error)) {
        if(cue.action=="preload") ++state.audioPreloadFailures;
        std::cerr << "[Termina audio] Missing OGG asset: " << asset.string()
                  << '\n';
        writeStartupLog("Missing OGG audio asset: " + asset.string() + ".");
        return;
    }
    if (cue.action == "preload" && !resident && !state.footstepPcm.count(asset.string())) {
        std::ifstream file(asset, std::ios::binary | std::ios::ate);
        const auto size = file.tellg();
        if (size <= 0 || static_cast<std::uint64_t>(size) > 32u * 1024u * 1024u - state.audioFileBytes) {
            ++state.audioPreloadFailures;
            writeStartupLog("[battle-audio-failure] Invalid size or preload budget exceeded: " + asset.string());
            return;
        }
        auto bytes = std::make_shared<std::vector<unsigned char>>(static_cast<std::size_t>(size));
        file.seekg(0);
        if (!file.read(reinterpret_cast<char*>(bytes->data()), static_cast<std::streamsize>(bytes->size()))) {
            ++state.audioPreloadFailures;
            writeStartupLog("[battle-audio-failure] Could not read: " + asset.string());
            return;
        }
        state.audioFileBytes += bytes->size();
        state.audioFiles.emplace(asset.string(), std::move(bytes));
    }
    if (cue.action == "preload") {
        if (cue.predecode && category == "se") predecodeFootstep(state, asset.string());
    } else startStream(state, cue, asset, category);
}
#endif

} // namespace

AudioManager::AudioManager() : streaming_(std::make_unique<StreamingState>()) {}

bool AudioManager::initialize(bool profileAffinity, int affinityMask) {
#if TERMINA_VITA
    streaming_->profileAffinity = profileAffinity;
    streaming_->affinityMask = affinityMask;
#else
    (void)profileAffinity; (void)affinityMask;
#endif
    if (available_) return available();
#if TERMINA_HAS_VORBISFILE
    // A failed worker cannot be restarted safely while its std::thread object
    // remains joinable. Treat this AudioManager instance as permanently failed.
    if (streaming_->workerFailed.load(std::memory_order_acquire)) return false;
    SDL_AudioSpec desired{};
    desired.freq = kOutputFrequency;
    desired.format = AUDIO_S16SYS;
    desired.channels = 2;
    desired.samples = 1024;
    desired.callback = &AudioManager::audioCallback;
    desired.userdata = streaming_.get();
    streaming_->device = SDL_OpenAudioDevice(nullptr, 0, &desired, nullptr, 0);
    if (!streaming_->device) {
        std::cerr << "[Termina audio] SDL_OpenAudioDevice failed: "
                  << SDL_GetError() << '\n';
        writeStartupLog(std::string("SDL audio-device open failed: ") +
                        SDL_GetError() + ".");
        return false;
    }
    try {
        streaming_->worker =
            std::thread(&AudioManager::decoderWorker, streaming_.get());
    } catch (const std::exception& error) {
        std::cerr << "[Termina audio] Could not start OGG decoder thread: "
                  << error.what() << '\n';
        writeStartupLog(std::string("Could not start OGG decoder thread: ") +
                        error.what() + ".");
        SDL_CloseAudioDevice(streaming_->device);
        streaming_->device = 0;
        return false;
    }
    available_ = true;
    SDL_PauseAudioDevice(streaming_->device, 0);
    writeStartupLog("Streaming audio ready: 44.1 kHz signed 16-bit stereo; " +
        std::to_string(kTrackCount) + " fixed PCM rings (" +
        std::to_string(kTrackCount * kRingFrames * 2 * sizeof(std::int16_t) /
                       (1024 * 1024)) +
        " MiB total ring capacity).");
    std::cerr << "[Termina audio] Streaming decoder ready: 44100 Hz, "
                 "signed 16-bit stereo; bounded PCM rings enabled.\n";
    return true;
#else
    std::cerr << "[Termina audio] Built without libvorbisfile; OGG playback is disabled.\n";
    writeStartupLog("Audio unavailable: build lacks libvorbisfile.");
    return false;
#endif
}

void AudioManager::process(const AudioCue& cue, const fs::path& gameRoot) {
#if TERMINA_HAS_VORBISFILE
    if (!available()) return;
    bool queueFull = false;
    {
        std::lock_guard<std::mutex> lock(streaming_->commandMutex);
        // Recheck under the queue lock: the worker can fail after the initial
        // available() check but before this command is submitted.
        if (streaming_->stopping ||
            streaming_->workerFailed.load(std::memory_order_acquire)) return;
        if (streaming_->commands.size() >= (cue.action=="preload"?512u:128u)) {
            queueFull = true;
        } else {
            streaming_->commands.push_back({cue, gameRoot});
            if(cue.action=="preload") ++streaming_->preloadPending;
            if(cue.synchronizeStart) ++streaming_->synchronizedStartsPending;
        }
    }
    if (queueFull) {
        std::cerr << "[Termina audio] Audio command queue is full; cue dropped.\n";
        writeStartupLog("Audio command queue full; cue dropped.");
        return;
    }
    streaming_->commandReady.notify_one();
#else
    (void)cue;
    (void)gameRoot;
#endif
}

bool AudioManager::available() const {
#if TERMINA_HAS_VORBISFILE
    return available_ && streaming_ &&
        !streaming_->workerFailed.load(std::memory_order_acquire);
#else
    return available_;
#endif
}

bool AudioManager::loadingAssets() const {
#if TERMINA_HAS_VORBISFILE
    return available() && (streaming_->preloadPending.load()!=0 || streaming_->synchronizedStartsPending.load()!=0);
#else
    return false;
#endif
}

Json AudioManager::saveState() const {
#if TERMINA_HAS_VORBISFILE
    if(!available())return Json();
    Json result=Json::object();
    SDL_LockAudioDevice(streaming_->device);
    try {
        for(int channel=0;channel<2;++channel) {
            const auto& track=streaming_->tracks[channel];
            Json audio={{"name",""},{"volume",0},{"pitch",100},{"pan",0},{"pos",0.0}};
            if(track.active.load(std::memory_order_acquire)) {
                double position=track.startPositionSeconds+(track.playedSourceFrames+track.phase)/std::max(1,track.sourceRate);
                if(track.durationSeconds>0)position=std::fmod(position,track.durationSeconds);
                audio={{"name",track.name},{"volume",track.baseVolume},{"pitch",track.pitch},{"pan",track.pan},{"pos",position}};
            }
            result[channel==0?"bgm":"bgs"]=std::move(audio);
        }
    } catch (...) {SDL_UnlockAudioDevice(streaming_->device);throw;}
    SDL_UnlockAudioDevice(streaming_->device);
    return result;
#else
    return Json();
#endif
}

void AudioManager::setOptionVolumes(const std::array<int, 5>& volumes) {
#if TERMINA_HAS_VORBISFILE
    for (std::size_t i = 0; i < volumes.size(); ++i)
        streaming_->optionVolumes[i].store(std::clamp(volumes[i], 0, 100),
                                            std::memory_order_relaxed);
#else
    (void)volumes;
#endif
}

void AudioManager::update(double dtSeconds) {
#if TERMINA_VITA
    if (streaming_->profileAffinity && !streaming_->reportedCallbackAffinity) {
        const int mask = streaming_->callbackAffinity.load(std::memory_order_acquire);
        if (mask != -1) {
            streaming_->reportedCallbackAffinity = true;
            writeStartupLog("Audio mixer affinity=" + std::to_string(mask) +
                " result=" + std::to_string(streaming_->callbackAffinityResult.load()));
        }
    }
#endif
    (void)dtSeconds;
}

void AudioManager::setScreenVisibility(double visibility) {
#if TERMINA_HAS_VORBISFILE
    if(streaming_)streaming_->screenGainTarget.store(static_cast<int>(std::lround(std::clamp(visibility,0.0,1.0)*10000)),std::memory_order_relaxed);
#else
    (void)visibility;
#endif
}

void AudioManager::setMovieAudio(MovieAudio* movie) {
    if(!streaming_ || !streaming_->device)return;
    SDL_LockAudioDevice(streaming_->device);
    streaming_->movie=movie;
    SDL_UnlockAudioDevice(streaming_->device);
}

void AudioManager::audioCallback(void* userData, Uint8* output, int length) {
    auto& state = *static_cast<StreamingState*>(userData);
#if TERMINA_VITA
    if (state.profileAffinity && state.callbackAffinity.load(std::memory_order_relaxed) == -1) {
        const auto thread = sceKernelGetThreadId();
        const int result = state.affinityMask ? sceKernelChangeThreadCpuAffinityMask(thread, state.affinityMask) : 0;
        state.callbackAffinityResult.store(result, std::memory_order_relaxed);
        state.callbackAffinity.store(sceKernelGetThreadCpuAffinityMask(thread), std::memory_order_release);
    }
#endif
    std::memset(output, 0, static_cast<std::size_t>(std::max(0, length)));
#if TERMINA_HAS_VORBISFILE
    const std::size_t frameCount = static_cast<std::size_t>(length) /
        (sizeof(std::int16_t) * 2);
    auto* destination = reinterpret_cast<std::int16_t*>(output);
    const double target=state.screenGainTarget.load(std::memory_order_relaxed)/10000.0;
    const double gainStep=frameCount?(target-state.screenGain)/frameCount:0.0;
    for (std::size_t frame = 0; frame < frameCount; ++frame) {
        double mixedLeft = 0.0;
        double mixedRight = 0.0;
        for (std::size_t channel = 0; channel < kTrackCount; ++channel) {
            auto& track = state.tracks[channel];
            if (!track.active.load(std::memory_order_acquire) ||
                track.paused.load(std::memory_order_acquire)) continue;
            const std::uint32_t read =
                track.readFrame.load(std::memory_order_relaxed);
            const std::uint32_t written =
                track.writtenFrame.load(std::memory_order_acquire);
            const std::uint32_t available = written - read;
            if (available == 0) {
                if (track.eof.load(std::memory_order_acquire)) {
                    track.active.store(false, std::memory_order_release);
                    if (channel == 2 &&
                        state.resumeBgmAfterMe.exchange(
                            false, std::memory_order_acq_rel)) {
                        auto& bgm = state.tracks[0];
                        if (bgm.active.load(std::memory_order_acquire)) {
                            bgm.paused.store(false, std::memory_order_release);
                            bgm.fadeInFramesTotal = kMeBgmFadeInFrames;
                            bgm.fadeInFramesRemaining = kMeBgmFadeInFrames;
                        }
                    }
                }
                continue;
            }

            const double nextPhase =
                track.phase + track.sourceFramesPerOutputFrame;
            if (!track.eof.load(std::memory_order_acquire) &&
                available <= static_cast<std::uint32_t>(std::floor(nextPhase))) {
                continue;
            }
            const std::uint32_t firstFrame = read & kRingMask;
            const std::uint32_t secondFrame = available > 1
                ? (read + 1) & kRingMask : firstFrame;
            const double fraction = track.phase;
            const double leftSample =
                track.pcm[static_cast<std::size_t>(firstFrame) * 2] +
                (track.pcm[static_cast<std::size_t>(secondFrame) * 2] -
                 track.pcm[static_cast<std::size_t>(firstFrame) * 2]) * fraction;
            const double rightSample =
                track.pcm[static_cast<std::size_t>(firstFrame) * 2 + 1] +
                (track.pcm[static_cast<std::size_t>(secondFrame) * 2 + 1] -
                 track.pcm[static_cast<std::size_t>(firstFrame) * 2 + 1]) * fraction;

            const int master = state.optionVolumes[0].load(std::memory_order_relaxed);
            const int category = state.optionVolumes[
                static_cast<std::size_t>(track.optionCategory)].load(
                    std::memory_order_relaxed);
            double gain = static_cast<double>(track.baseVolume * master * category) /
                1000000.0;
            if (track.fadeFramesTotal > 0) {
                gain *= static_cast<double>(track.fadeFramesRemaining) /
                    static_cast<double>(track.fadeFramesTotal);
            }
            if (track.fadeInFramesTotal > 0) {
                gain *= 1.0 - static_cast<double>(track.fadeInFramesRemaining) /
                    static_cast<double>(track.fadeInFramesTotal);
            }
            const double pan = static_cast<double>(track.pan) / 100.0;
            const double leftPan = pan > 0.0 ? 1.0 - pan : 1.0;
            const double rightPan = pan < 0.0 ? 1.0 + pan : 1.0;
            mixedLeft += leftSample * gain * leftPan;
            mixedRight += rightSample * gain * rightPan;

            track.phase = nextPhase;
            const auto consumed = static_cast<std::uint32_t>(
                std::floor(track.phase));
            if (consumed > 0) {
                const std::uint32_t actualConsumed =
                    std::min(consumed, available);
                track.readFrame.store(read + actualConsumed,
                                      std::memory_order_release);
                if(channel<2)track.playedSourceFrames+=actualConsumed;
                track.phase -= actualConsumed;
            }
            if (track.fadeFramesRemaining > 0 &&
                --track.fadeFramesRemaining == 0) {
                track.active.store(false, std::memory_order_release);
                if (channel == 2 &&
                    state.resumeBgmAfterMe.exchange(
                        false, std::memory_order_acq_rel)) {
                    auto& bgm = state.tracks[0];
                    if (bgm.active.load(std::memory_order_acquire)) {
                        bgm.paused.store(false, std::memory_order_release);
                        bgm.fadeInFramesTotal = kMeBgmFadeInFrames;
                        bgm.fadeInFramesRemaining = kMeBgmFadeInFrames;
                    }
                }
            }
            if (track.fadeInFramesRemaining > 0)
                --track.fadeInFramesRemaining;
        }
        state.screenGain+=gainStep;
        std::int16_t movieLeft=0,movieRight=0;
        if(state.movie)state.movie->pop(movieLeft,movieRight);
        const double movieGain=state.optionVolumes[0].load(std::memory_order_relaxed)/100.0;
        destination[frame * 2] = static_cast<std::int16_t>(
            std::clamp(std::lround(mixedLeft*state.screenGain+movieLeft*movieGain), -32768l, 32767l));
        destination[frame * 2 + 1] = static_cast<std::int16_t>(
            std::clamp(std::lround(mixedRight*state.screenGain+movieRight*movieGain), -32768l, 32767l));
    }
#endif
}

void AudioManager::decoderWorker(StreamingState* statePointer) {
#if TERMINA_HAS_VORBISFILE
    auto& state = *statePointer;
#if TERMINA_VITA
    if (state.profileAffinity) {
        const auto thread = sceKernelGetThreadId();
        const int result = state.affinityMask ? sceKernelChangeThreadCpuAffinityMask(thread, state.affinityMask) : 0;
        writeStartupLog("Audio decoder affinity=" + std::to_string(sceKernelGetThreadCpuAffinityMask(thread)) +
            " result=" + std::to_string(result));
    }
#endif
    const auto markWorkerFailed = [&state] {
        // Publish failure before taking the queue lock. process() checks this
        // flag both before and while holding that lock, so no commands can be
        // stranded after the consumer exits.
        state.workerFailed.store(true, std::memory_order_release);
        std::lock_guard<std::mutex> lock(state.commandMutex);
        state.commands.clear();
    };
    try {
        while (true) {
            std::deque<StreamingState::QueuedCue> pending;
            {
                std::unique_lock<std::mutex> lock(state.commandMutex);
                const auto hasCommand = [&state] {
                    return state.stopping || !state.commands.empty();
                };
                if (hasActiveDecoder(state)) {
                    state.commandReady.wait_for(
                        lock, kDecoderPollInterval, hasCommand);
                } else {
                    state.commandReady.wait(lock, hasCommand);
                }
                if (state.stopping) break;
                pending.swap(state.commands);
            }
            closeFinishedDecoders(state);
            for (const auto& command : pending) {
                processCue(state, command.cue, command.gameRoot);
                if(command.cue.synchronizeStart) {
                    for(std::size_t channel=0;channel<kTrackCount;++channel) fillDecoder(state,channel);
                    --state.synchronizedStartsPending;
                }
                if(command.cue.action=="preload") {
                    if(--state.preloadPending==0) writeStartupLog("[battle-audio] ready files="+std::to_string(state.audioFiles.size())+
                        " bytes="+std::to_string(state.audioFileBytes)+" failures="+std::to_string(state.audioPreloadFailures));
                    for(std::size_t channel=0;channel<kTrackCount;++channel) fillDecoder(state,channel);
                }
            }
            closeFinishedDecoders(state);
            for (std::size_t channel = 0; channel < kTrackCount; ++channel)
                fillDecoder(state, channel);
        }
    } catch (const std::exception& error) {
        markWorkerFailed();
        std::cerr << "[Termina audio] Streaming worker failed: " << error.what()
                  << '\n';
        writeStartupLog(std::string("Audio streaming worker failed: ") +
                        error.what() + ".");
    } catch (...) {
        markWorkerFailed();
        std::cerr << "[Termina audio] Streaming worker failed unexpectedly.\n";
        writeStartupLog("Audio streaming worker failed unexpectedly.");
    }
    for (std::size_t channel = 0; channel < kTrackCount; ++channel)
        stopDecoder(state, channel);
#else
    (void)statePointer;
#endif
}

AudioManager::~AudioManager() {
#if TERMINA_HAS_VORBISFILE
    if (streaming_) {
        {
            std::lock_guard<std::mutex> lock(streaming_->commandMutex);
            streaming_->stopping = true;
        }
        streaming_->commandReady.notify_one();
        if (streaming_->worker.joinable()) streaming_->worker.join();
    }
#endif
    if (streaming_ && streaming_->device) {
        SDL_PauseAudioDevice(streaming_->device, 1);
        SDL_CloseAudioDevice(streaming_->device);
        streaming_->device = 0;
    }
}

#if TERMINA_AUDIO_TESTING
bool AudioTestAccess::hasPredecodedFootstep(const AudioManager& audio) {
    // Observe only after the last preload command has published completion.
    return !audio.loadingAssets() && audio.streaming_->footstepPcmBytes > 0;
}

void AudioTestAccess::pauseDevice(AudioManager& audio) {
    SDL_PauseAudioDevice(audio.streaming_->device,1);
}

void AudioTestAccess::constantSignal(AudioManager& audio) {
    auto& state=*audio.streaming_;
    pauseDevice(audio);
    for(std::size_t i=0;i<kTrackCount;++i)stopChannel(state,i);
    SDL_LockAudioDevice(state.device);
    auto& track=state.tracks[3];
    track.pcm.fill(10000);track.readFrame=0;track.writtenFrame=kRingFrames;
    track.sourceFramesPerOutputFrame=1;track.phase=0;track.baseVolume=100;
    track.pan=0;track.optionCategory=4;track.active=true;
    for(auto& volume:state.optionVolumes)volume=100;
    state.screenGain=1;state.screenGainTarget=10000;
    SDL_UnlockAudioDevice(state.device);
}

std::vector<std::int16_t> AudioTestAccess::render(AudioManager& audio,std::size_t frames) {
    std::vector<std::int16_t> result(frames*2);
    auto& state=*audio.streaming_;SDL_LockAudioDevice(state.device);
    AudioManager::audioCallback(&state,reinterpret_cast<Uint8*>(result.data()),static_cast<int>(result.size()*sizeof(std::int16_t)));
    SDL_UnlockAudioDevice(state.device);return result;
}

void AudioTestAccess::saturateEffects(AudioManager& audio) {
    auto& state=*audio.streaming_;
    for(std::size_t i=3;i<kTrackCount;++i)stopChannel(state,i);
    SDL_LockAudioDevice(state.device);
    for(std::size_t i=3;i<kTrackCount;++i) {
        auto& track=state.tracks[i];track.pcm.fill(0);track.readFrame=0;track.writtenFrame=kRingFrames;
        track.sourceFramesPerOutputFrame=1;track.baseVolume=0;track.active=true;
        track.name="voice"+std::to_string(i);track.voiceSequence=i-2;
    }
    state.voiceSequence=kTrackCount-3;
    SDL_UnlockAudioDevice(state.device);
}

std::vector<std::string> AudioTestAccess::effectNames(AudioManager& audio) {
    std::vector<std::string> result;auto& state=*audio.streaming_;
    SDL_LockAudioDevice(state.device);
    for(std::size_t i=3;i<kTrackCount;++i)if(state.tracks[i].active)result.push_back(state.tracks[i].name);
    SDL_UnlockAudioDevice(state.device);return result;
}
#endif

} // namespace termina
