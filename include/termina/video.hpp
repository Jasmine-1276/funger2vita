#pragma once
#include "termina/common.hpp"
#include "termina/movie_audio.hpp"
#include <SDL.h>

namespace termina {
class VideoPlayer {
public:
    struct Statistics {std::uint64_t decoded=0,presented=0,dropped=0;int width=0,height=0;double seconds=0;bool gpuColorConversion=false;};
    VideoPlayer();
    ~VideoPlayer();
    VideoPlayer(const VideoPlayer&)=delete;
    VideoPlayer& operator=(const VideoPlayer&)=delete;
    // Uses a derived H.264/AAC MP4; never writes into the supplied game root.
    static fs::path resolveMovie(const fs::path& root,const fs::path& cache,const std::string& name);
    bool start(const fs::path& path, bool deferred = false);
    void play(); // Release a prepared first frame without reopening the decoder.
    void stop();
    void update(SDL_Renderer* renderer);
    bool draw(SDL_Renderer* renderer, Uint8 background = 0);
    bool finished() const;
    std::string error() const;
    Statistics statistics() const;
    MovieAudio& audio();
    void setAudioAvailable(bool available);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
