#pragma once
#include <SDL.h>
#include <cstdint>
#include <array>
#include <vector>

namespace termina {
// Counts raster coverage of scene draw commands. Texture alpha is deliberately
// ignored: transparent fragments still run the GPU texture/blend work.
class OverdrawCounter {
public:
    struct Stats { std::uint64_t draws=0, offscreenDraws=0, fragments=0; int peak=0; };
    ~OverdrawCounter();
    void begin(SDL_Renderer* renderer);
    void stop();
    void reset();
    bool present();
    bool active() const;
    void trackSceneTarget(SDL_Texture* target, const SDL_FRect& destination);
    bool intercept(SDL_Renderer* renderer);
    void rect(SDL_Renderer* renderer, const SDL_FRect* rect, double angle=0, const SDL_FPoint* center=nullptr);
    void line(SDL_Renderer* renderer, int x1, int y1, int x2, int y2);
    void outline(SDL_Renderer* renderer, const SDL_Rect* rect);
    int pixel(int x,int y) const;
    const Stats& stats() const { return stats_; }
    static OverdrawCounter* current();
private:
    SDL_Renderer* renderer_=nullptr;
    SDL_Texture* texture_=nullptr;
    SDL_Texture* sceneTarget_=nullptr;
    int width_=0,height_=0;
    bool resolved_=false;
    float targetX_=0,targetY_=0,targetScaleX_=1,targetScaleY_=1;
    std::vector<int> difference_;
    std::vector<Uint8> colors_;
    // Exact span comparison avoids re-integrating/uploading a static scene.
    std::vector<std::array<int,4>> coverage_, previousCoverage_;
    bool cachedFrame_ = false;
    int cachedPeak_ = 0;
    std::uint64_t cachedFragments_ = 0;
    Stats stats_;
    void box(int x1,int y1,int x2,int y2);
    void polygon(SDL_Renderer* renderer, SDL_FPoint* points,int count);
    void resolve();
};

int countedCopy(SDL_Renderer*,SDL_Texture*,const SDL_Rect*,const SDL_Rect*);
int countedCopyF(SDL_Renderer*,SDL_Texture*,const SDL_Rect*,const SDL_FRect*);
int countedCopyEx(SDL_Renderer*,SDL_Texture*,const SDL_Rect*,const SDL_Rect*,double,const SDL_Point*,SDL_RendererFlip);
int countedCopyExF(SDL_Renderer*,SDL_Texture*,const SDL_Rect*,const SDL_FRect*,double,const SDL_FPoint*,SDL_RendererFlip);
int countedFillRect(SDL_Renderer*,const SDL_Rect*);
int countedDrawRect(SDL_Renderer*,const SDL_Rect*);
int countedDrawLine(SDL_Renderer*,int,int,int,int);
} // namespace termina
