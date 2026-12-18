#include "termina/overdraw.hpp"
#include <algorithm>
#include <cmath>
#include <limits>

namespace termina {
namespace {
thread_local OverdrawCounter* counter=nullptr;
SDL_FRect floatRect(const SDL_Rect& r) { return {float(r.x),float(r.y),float(r.w),float(r.h)}; }
struct PhysicalState {SDL_Rect viewport{},clip{};float sx=1,sy=1;bool clipped=false;};
PhysicalState physicalState(SDL_Renderer* renderer) {
    PhysicalState state;SDL_RenderGetScale(renderer,&state.sx,&state.sy);
    static const bool compat=[] {
        SDL_version version{};SDL_GetVersion(&version);
        // sdl2-compat deliberately uses a high SDL2 patch level. Its SDL3
        // viewport/clip getters remain in logical units when scale changes.
        return version.major==2 && (version.minor>32 || (version.minor==32 && version.patch>=50));
    }();
    if(compat) {
        SDL_RenderGetViewport(renderer,&state.viewport);SDL_RenderGetClipRect(renderer,&state.clip);
        for(SDL_Rect* rect:{&state.viewport,&state.clip}) {
            rect->x=int(std::floor(rect->x*state.sx));rect->y=int(std::floor(rect->y*state.sy));
            rect->w=int(std::ceil(rect->w*state.sx));rect->h=int(std::ceil(rect->h*state.sy));
        }
        state.clipped=SDL_RenderIsClipEnabled(renderer)==SDL_TRUE;return state;
    }
    // SDL's public getters divide by scale and floor. Query at scale 1 to
    // recover exactly the integer viewport/scissor sent to the backend. Scale
    // changes do not queue commands or change those stored rectangles.
    SDL_RenderSetScale(renderer,1,1);
    SDL_RenderGetViewport(renderer,&state.viewport);SDL_RenderGetClipRect(renderer,&state.clip);
    state.clipped=SDL_RenderIsClipEnabled(renderer)==SDL_TRUE;
    SDL_RenderSetScale(renderer,state.sx,state.sy);return state;
}
SDL_FRect viewportRect(SDL_Renderer* r) {
    const auto state=physicalState(r);
    return {0,0,state.viewport.w/state.sx,state.viewport.h/state.sy};
}
}
OverdrawCounter::~OverdrawCounter() { reset(); }
OverdrawCounter* OverdrawCounter::current() { return counter; }
bool OverdrawCounter::active() const { return counter==this; }
void OverdrawCounter::stop() { if(counter==this)counter=nullptr; }
void OverdrawCounter::reset() {
    stop();if(texture_)SDL_DestroyTexture(texture_);texture_=nullptr;renderer_=nullptr;
    std::vector<int>().swap(difference_);std::vector<Uint8>().swap(colors_);width_=height_=0;
    decltype(coverage_)().swap(coverage_);decltype(previousCoverage_)().swap(previousCoverage_);
    cachedFrame_=false;
}
void OverdrawCounter::begin(SDL_Renderer* renderer) {
    int w=0,h=0;SDL_GetRendererOutputSize(renderer,&w,&h);
    if(renderer_!=renderer || width_!=w || height_!=h) {
        reset();renderer_=renderer;width_=w;height_=h;
        difference_.resize(std::size_t(w+1)*(h+1));colors_.resize(std::size_t(w)*h*4);
    }
    coverage_.clear();
    stats_={};resolved_=false;sceneTarget_=nullptr;counter=this;
}
bool OverdrawCounter::intercept(SDL_Renderer* renderer) {
    if(counter!=this || renderer!=renderer_)return false;
    SDL_Texture* target=SDL_GetRenderTarget(renderer);
    if(target && target!=sceneTarget_) {++stats_.offscreenDraws;return false;}
    ++stats_.draws;return true;
}
void OverdrawCounter::trackSceneTarget(SDL_Texture* target,const SDL_FRect& destination) {
    if(!active())return;
    int w=0,h=0;SDL_QueryTexture(target,nullptr,nullptr,&w,&h);
    if(w<=0 || h<=0)return;
    const auto state=physicalState(renderer_);
    sceneTarget_=target;
    targetX_=state.viewport.x+destination.x*state.sx;targetY_=state.viewport.y+destination.y*state.sy;
    targetScaleX_=destination.w*state.sx/w;targetScaleY_=destination.h*state.sy/h;
}
void OverdrawCounter::box(int x1,int y1,int x2,int y2) {
    x1=std::clamp(x1,0,width_);x2=std::clamp(x2,0,width_);
    y1=std::clamp(y1,0,height_);y2=std::clamp(y2,0,height_);
    if(x2<=x1 || y2<=y1)return;
    coverage_.push_back({x1,y1,x2,y2});
}
void OverdrawCounter::polygon(SDL_Renderer* renderer,SDL_FPoint* points,int count) {
    const auto state=physicalState(renderer);
    const auto viewport=state.viewport,clip=state.clip;
    const float sx=state.sx,sy=state.sy;
    const bool target=sceneTarget_ && SDL_GetRenderTarget(renderer)==sceneTarget_;
    const float tx=target?targetX_:0,ty=target?targetY_:0;
    const float ax=target?targetScaleX_:1,ay=target?targetScaleY_:1;
    float left=float(viewport.x),top=float(viewport.y);
    float right=float(viewport.x+viewport.w),bottom=float(viewport.y+viewport.h);
    if(state.clipped) {
        left=std::max(left,float(viewport.x+clip.x));top=std::max(top,float(viewport.y+clip.y));
        right=std::min(right,float(viewport.x+clip.x+clip.w));
        bottom=std::min(bottom,float(viewport.y+clip.y+clip.h));
    }
    left=tx+left*ax;right=tx+right*ax;top=ty+top*ay;bottom=ty+bottom*ay;
    for(int i=0;i<count;++i) {
        points[i].x=tx+(viewport.x+points[i].x*sx)*ax;
        points[i].y=ty+(viewport.y+points[i].y*sy)*ay;
    }
    const int clipLeft=std::max(0,int(std::ceil(left-.5f))),clipTop=std::max(0,int(std::ceil(top-.5f)));
    const int clipRight=std::min(width_,int(std::ceil(right-.5f))),clipBottom=std::min(height_,int(std::ceil(bottom-.5f)));
    if(clipLeft>=clipRight || clipTop>=clipBottom)return;
    if(points[0].y==points[1].y && points[1].x==points[2].x &&
       points[2].y==points[3].y && points[3].x==points[0].x) {
        box(std::max(clipLeft,int(std::ceil(std::min(points[0].x,points[2].x)-.5f))),
            std::max(clipTop,int(std::ceil(std::min(points[0].y,points[2].y)-.5f))),
            std::min(clipRight,int(std::ceil(std::max(points[0].x,points[2].x)-.5f))),
            std::min(clipBottom,int(std::ceil(std::max(points[0].y,points[2].y)-.5f))));return;
    }
    float minY=points[0].y,maxY=minY;
    for(int i=1;i<count;++i){minY=std::min(minY,points[i].y);maxY=std::max(maxY,points[i].y);}
    for(int y=std::max(clipTop,int(std::ceil(minY-.5f)));y<std::min(clipBottom,int(std::ceil(maxY-.5f)));++y) {
        const float py=y+.5f;
        float first=std::numeric_limits<float>::infinity(),last=-first;int n=0;
        for(int i=0;i<count;++i) {
            const auto& a=points[i];const auto& b=points[(i+1)%count];
            if((a.y<=py && b.y>py)||(b.y<=py && a.y>py)) {
                const float edge=a.x+(py-a.y)*(b.x-a.x)/(b.y-a.y);
                first=std::min(first,edge);last=std::max(last,edge);++n;
            }
        }
        if(n<2)continue;
        box(std::max(clipLeft,int(std::ceil(first-.5f))),y,
            std::min(clipRight,int(std::ceil(last-.5f))),y+1);
    }
}
void OverdrawCounter::rect(SDL_Renderer* renderer,const SDL_FRect* rectangle,double angle,const SDL_FPoint* center) {
    const SDL_FRect r=rectangle?*rectangle:viewportRect(renderer);
    if(r.w<=0 || r.h<=0)return;
    SDL_FPoint p[4]={{r.x,r.y},{r.x+r.w,r.y},{r.x+r.w,r.y+r.h},{r.x,r.y+r.h}};
    if(std::fmod(angle,360.0)!=0) {
        const double radians=angle*3.14159265358979323846/180.0,c=std::cos(radians),s=std::sin(radians);
        const double cx=r.x+(center?center->x:r.w/2),cy=r.y+(center?center->y:r.h/2);
        for(auto& v:p) {const double x=v.x-cx,y=v.y-cy;v={float(cx+x*c-y*s),float(cy+x*s+y*c)};}
    }
    polygon(renderer,p,4);
}
void OverdrawCounter::line(SDL_Renderer* renderer,int x1,int y1,int x2,int y2) {
    if(x1==x2 || y1==y2) {
        const SDL_FRect r{float(std::min(x1,x2)),float(std::min(y1,y2)),float(std::abs(x2-x1)+1),float(std::abs(y2-y1)+1)};
        rect(renderer,&r);return;
    }
    const int dx=std::abs(x2-x1),dy=-std::abs(y2-y1),sx=x1<x2?1:-1,sy=y1<y2?1:-1;
    int error=dx+dy;
    for(;;) {
        const SDL_FRect r{float(x1),float(y1),1,1};rect(renderer,&r);
        if(x1==x2 && y1==y2)break;
        const int twice=2*error;if(twice>=dy){error+=dy;x1+=sx;}if(twice<=dx){error+=dx;y1+=sy;}
    }
}
void OverdrawCounter::outline(SDL_Renderer* renderer,const SDL_Rect* rectangle) {
    const SDL_FRect r=rectangle?floatRect(*rectangle):viewportRect(renderer);
    if(r.w<=0 || r.h<=0)return;
    line(renderer,int(r.x),int(r.y),int(r.x+r.w-1),int(r.y));
    if(r.h>1)line(renderer,int(r.x),int(r.y+r.h-1),int(r.x+r.w-1),int(r.y+r.h-1));
    if(r.h>2) {
        line(renderer,int(r.x),int(r.y+1),int(r.x),int(r.y+r.h-2));
        if(r.w>1)line(renderer,int(r.x+r.w-1),int(r.y+1),int(r.x+r.w-1),int(r.y+r.h-2));
    }
}
void OverdrawCounter::resolve() {
    if(resolved_)return;
    const int stride=width_+1;
    for(int y=0;y<height_;++y) {
        int row=0;
        for(int x=0;x<width_;++x) {
            const auto index=std::size_t(y)*stride+x;
            row+=difference_[index];const int value=row+(y?difference_[index-stride]:0);
            difference_[index]=value;stats_.peak=std::max(stats_.peak,value);stats_.fragments+=std::max(0,value);
            auto* p=colors_.data()+(std::size_t(y)*width_+x)*4;
            const int v=std::clamp(value,0,8);
            p[0]=v?Uint8(v<=4?(v-1)*85:255):0;
            p[1]=v?Uint8(v<=4?255:(8-v)*255/4):0;p[2]=0;p[3]=255;
        }
    }
    resolved_=true;
}
int OverdrawCounter::pixel(int x,int y) const {
    return resolved_ && x>=0 && y>=0 && x<width_ && y<height_?difference_[std::size_t(y)*(width_+1)+x]:0;
}
bool OverdrawCounter::present() {
    stop();
    const bool unchanged=cachedFrame_ && texture_ && coverage_==previousCoverage_;
    if(unchanged) {
        stats_.peak=cachedPeak_;stats_.fragments=cachedFragments_;resolved_=true;
    } else {
        std::fill(difference_.begin(),difference_.end(),0);
        const int stride=width_+1;
        for(const auto& box:coverage_) {
            ++difference_[std::size_t(box[1])*stride+box[0]];--difference_[std::size_t(box[1])*stride+box[2]];
            --difference_[std::size_t(box[3])*stride+box[0]];++difference_[std::size_t(box[3])*stride+box[2]];
        }
        resolve();
    }
    if(!texture_)texture_=SDL_CreateTexture(renderer_,SDL_PIXELFORMAT_RGBA32,SDL_TEXTUREACCESS_STREAMING,width_,height_);
    if(!texture_ || (!unchanged && SDL_UpdateTexture(texture_,nullptr,colors_.data(),width_*4)!=0))return false;
    if(!unchanged) {
        previousCoverage_=coverage_;cachedPeak_=stats_.peak;cachedFragments_=stats_.fragments;cachedFrame_=true;
    }
    SDL_SetTextureBlendMode(texture_,SDL_BLENDMODE_NONE);
    SDL_RenderSetLogicalSize(renderer_,0,0);SDL_RenderSetScale(renderer_,1,1);
    SDL_RenderSetViewport(renderer_,nullptr);SDL_RenderSetClipRect(renderer_,nullptr);
    return SDL_RenderCopy(renderer_,texture_,nullptr,nullptr)==0;
}

int countedCopyF(SDL_Renderer* r,SDL_Texture* t,const SDL_Rect* s,const SDL_FRect* d) {
    auto* c=OverdrawCounter::current();if(c && t && c->intercept(r)){c->rect(r,d);return 0;}
    return SDL_RenderCopyF(r,t,s,d);
}
int countedCopy(SDL_Renderer* r,SDL_Texture* t,const SDL_Rect* s,const SDL_Rect* d) {
    auto* c=OverdrawCounter::current();if(c && t && c->intercept(r)){const SDL_FRect f=d?floatRect(*d):viewportRect(r);c->rect(r,&f);return 0;}
    return SDL_RenderCopy(r,t,s,d);
}
int countedCopyExF(SDL_Renderer* r,SDL_Texture* t,const SDL_Rect* s,const SDL_FRect* d,double a,const SDL_FPoint* p,SDL_RendererFlip f) {
    auto* c=OverdrawCounter::current();if(c && t && c->intercept(r)){c->rect(r,d,a,p);return 0;}
    return SDL_RenderCopyExF(r,t,s,d,a,p,f);
}
int countedCopyEx(SDL_Renderer* r,SDL_Texture* t,const SDL_Rect* s,const SDL_Rect* d,double a,const SDL_Point* p,SDL_RendererFlip f) {
    auto* c=OverdrawCounter::current();if(c && t && c->intercept(r)) {
        const SDL_FRect rect=d?floatRect(*d):viewportRect(r);const SDL_FPoint center=p?SDL_FPoint{float(p->x),float(p->y)}:SDL_FPoint{};
        c->rect(r,&rect,a,p?&center:nullptr);return 0;
    }
    return SDL_RenderCopyEx(r,t,s,d,a,p,f);
}
int countedFillRect(SDL_Renderer* r,const SDL_Rect* d) {
    auto* c=OverdrawCounter::current();if(c && c->intercept(r)){const SDL_FRect f=d?floatRect(*d):viewportRect(r);c->rect(r,&f);return 0;}
    return SDL_RenderFillRect(r,d);
}
int countedDrawRect(SDL_Renderer* r,const SDL_Rect* d) {
    auto* c=OverdrawCounter::current();if(c && c->intercept(r)){c->outline(r,d);return 0;}
    return SDL_RenderDrawRect(r,d);
}
int countedDrawLine(SDL_Renderer* r,int x1,int y1,int x2,int y2) {
    auto* c=OverdrawCounter::current();if(c && c->intercept(r)){c->line(r,x1,y1,x2,y2);return 0;}
    return SDL_RenderDrawLine(r,x1,y1,x2,y2);
}
} // namespace termina
