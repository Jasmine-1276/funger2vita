#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>
#if TERMINA_VITA
#include <psp2/kernel/rng.h>
#else
#include <random>
#endif

namespace termina {
// PCG-XSH-RR: identical output on Windows/Vita, no dependence on libc rand's
// low bits, and rejection sampling instead of biased modulo reduction.
class RandomEngine {
public:
    explicit RandomEngine(std::uint64_t value,std::uint64_t stream=54){seed(value,stream);}
    void seed(std::uint64_t value,std::uint64_t stream=54) {
        state_=0;increment_=(stream<<1)|1;next();state_+=value;next();
    }
    std::uint32_t next() {
        const auto old=state_;state_=old*6364136223846793005ULL+increment_;
        const auto bits=static_cast<std::uint32_t>(((old>>18)^old)>>27);
        const auto rotation=static_cast<std::uint32_t>(old>>59);
        return (bits>>rotation)|(bits<<((32u-rotation)&31u));
    }
    std::uint32_t bounded(std::uint32_t count) {
        if(!count)return 0;
        const auto threshold=(0u-count)%count;
        for(;;){const auto value=next();if(value>=threshold)return value%count;}
    }
    int range(int low,int high) {
        if(high<=low)return low;
        const auto width=static_cast<std::uint64_t>(static_cast<std::int64_t>(high)-low)+1;
        const auto offset=width==(1ULL<<32)?next():bounded(static_cast<std::uint32_t>(width));
        return static_cast<int>(static_cast<std::int64_t>(low)+offset);
    }
    double unit(){return next()/4294967296.0;} // [0,1), never 1
private:
    std::uint64_t state_=0,increment_=1;
};

inline std::uint64_t randomSeed() {
    std::uint64_t value=0;
#if TERMINA_VITA
    if(sceKernelGetRandomNumber(&value,sizeof(value))==0)return value;
#else
    try {std::random_device source;value=(std::uint64_t(source())<<32)^source();return value;}catch(...){}
#endif
    static std::atomic<std::uint32_t> serial{0};
    return static_cast<std::uint64_t>(std::chrono::high_resolution_clock::now().time_since_epoch().count())^
        static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count())^
        (std::uint64_t(++serial)<<32)^reinterpret_cast<std::uintptr_t>(&value);
}
inline RandomEngine& gameplayRandom(){static thread_local RandomEngine engine(randomSeed(),54);return engine;}
inline RandomEngine& movementRandom(){static thread_local RandomEngine engine(randomSeed(),117);return engine;}
inline int randomInt(int count){return count>0?static_cast<int>(gameplayRandom().bounded(static_cast<std::uint32_t>(count))):0;}
inline int randomRange(int low,int high){return gameplayRandom().range(low,high);}
inline double randomUnit(){return gameplayRandom().unit();}
inline int movementRandomInt(int count){return count>0?static_cast<int>(movementRandom().bounded(static_cast<std::uint32_t>(count))):0;}
}
