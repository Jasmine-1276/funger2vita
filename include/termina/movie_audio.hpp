#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <cstddef>
#include <algorithm>

namespace termina {
// One decoder producer and the existing SDL audio callback consumer. Bounded,
// allocation-free and lock-free on the realtime callback; 44100 Hz stereo S16.
class MovieAudio {
public:
    static constexpr std::uint32_t capacity = 65536;
    std::atomic<bool> playing{false};
    std::size_t push(const std::int16_t* input, std::size_t frames) {
        const auto w=written_.load(std::memory_order_relaxed);
        frames=std::min(frames,static_cast<std::size_t>(capacity-(w-read_.load(std::memory_order_acquire))));
        for(std::size_t i=0;i<frames;++i) {
            const auto p=((w+static_cast<std::uint32_t>(i))&(capacity-1))*2;
            samples_[p]=input[i*2];samples_[p+1]=input[i*2+1];
        }
        written_.store(w+static_cast<std::uint32_t>(frames),std::memory_order_release);
        return frames;
    }
    bool pop(std::int16_t& left,std::int16_t& right) {
        if(!playing.load(std::memory_order_acquire))return false;
        const auto r=read_.load(std::memory_order_relaxed);
        if(r==written_.load(std::memory_order_acquire))return false;
        left=samples_[(r&(capacity-1))*2];right=samples_[(r&(capacity-1))*2+1];
        read_.store(r+1,std::memory_order_release);return true;
    }
    std::uint32_t buffered() const {return written_.load(std::memory_order_acquire)-read_.load(std::memory_order_acquire);}
    // Only while detached from AudioManager and with the producer stopped.
    void reset() {playing=false;read_=0;written_=0;}
private:
    std::array<std::int16_t,capacity*2> samples_{};
    std::atomic<std::uint32_t> read_{0},written_{0};
};
}
