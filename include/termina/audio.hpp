#pragma once
#include "termina/common.hpp"
#include <SDL.h>
#include <array>

namespace termina {
class MovieAudio;

class AudioManager {
public:
    AudioManager();
    ~AudioManager();
    AudioManager(const AudioManager&) = delete;
    AudioManager& operator=(const AudioManager&) = delete;

    bool initialize(bool profileAffinity = false, int affinityMask = 0);
    void process(const AudioCue& cue, const fs::path& gameRoot);
    void update(double dtSeconds);
    void setOptionVolumes(const std::array<int, 5>& volumes);
    void setScreenVisibility(double visibility);
    // Caller detaches before resetting/destroying the movie stream.
    void setMovieAudio(MovieAudio* movie);
    bool available() const;
    bool loadingAssets() const;
    Json saveState() const;

private:
    friend class AudioTestAccess;
    struct StreamingState;

    static void audioCallback(void* userData, Uint8* output, int length);
    static void decoderWorker(StreamingState* state);
    bool available_ = false;
    std::unique_ptr<StreamingState> streaming_;
};

#if TERMINA_AUDIO_TESTING
class AudioTestAccess {
public:
    static bool hasPredecodedFootstep(const AudioManager& audio);
    static void pauseDevice(AudioManager& audio);
    static void constantSignal(AudioManager& audio);
    static std::vector<std::int16_t> render(AudioManager& audio,std::size_t frames);
    static void saturateEffects(AudioManager& audio);
    static std::vector<std::string> effectNames(AudioManager& audio);
};
#endif

} // namespace termina
