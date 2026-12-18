#include "termina/vita_dxt5.hpp"
#include <mutex>
#include <cmath>
#include "termina/common.hpp"
#include "termina/startup_log.hpp"

#include <SDL.h>
#include <psp2/gxm.h>
#include <psp2/kernel/sysmem.h>
#include <array>
#include <cstring>
#include <fstream>

namespace {
struct ProbeBinding {
    void* proxy = nullptr;
    SceGxmTexture texture{};
    SceGxmContext* context = nullptr;
    bool bound = false;
};


struct MappedMemory {
    SceUID block = -1;
    void* data = nullptr;
    bool mapped = false;
    ~MappedMemory() {
        if (mapped) sceGxmUnmapMemory(data);
        if (block >= 0) sceKernelFreeMemBlock(block);
    }
    bool allocate(const char* name, SceKernelMemBlockType type, unsigned bytes, unsigned alignment) {
        const unsigned rounded = (bytes + alignment - 1) & ~(alignment - 1);
        block = sceKernelAllocMemBlock(name, type, rounded, nullptr);
        if (block < 0 || sceKernelGetMemBlockBase(block, &data) < 0) return false;
        mapped = sceGxmMapMemory(data, rounded,
            SceGxmMemoryAttribFlags(SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE)) >= 0;
        return mapped;
    }
};

std::uint32_t readLe32(const unsigned char* p) {
    return std::uint32_t(p[0]) | std::uint32_t(p[1]) << 8 |
           std::uint32_t(p[2]) << 16 | std::uint32_t(p[3]) << 24;
}
}

namespace { ProbeBinding* findBinding(void* data); }
extern "C" int __real_sceGxmSetFragmentTexture(SceGxmContext*, unsigned int, const SceGxmTexture*);
extern "C" int __wrap_sceGxmSetFragmentTexture(SceGxmContext* context, unsigned int unit,
                                               const SceGxmTexture* texture) {
    auto* binding=texture?findBinding(sceGxmTextureGetData(texture)):nullptr;
    if (binding && texture && sceGxmTextureGetData(texture) == binding->proxy) {
        binding->context = context;
        const int result = __real_sceGxmSetFragmentTexture(context, unit, &binding->texture);
#if TERMINA_ENABLE_DEBUG_TOOLS
        if (!binding->bound && result>=0)
            termina::writeStartupLog("BC3 bound slot "+std::to_string(unit));
#endif
        binding->bound = result >= 0;
        return result;
    }
    return __real_sceGxmSetFragmentTexture(context, unit, texture);
}

namespace {
struct Sheet {
    MappedMemory compressed;
    ProbeBinding state;
    unsigned width=0, height=0;
    std::unique_ptr<SDL_Texture, decltype(&SDL_DestroyTexture)> proxy{nullptr, SDL_DestroyTexture};
};

struct Texture {
    SDL_Renderer* renderer;
    bc3::Image layout;
    std::vector<std::unique_ptr<Sheet>> sheets;
};
std::unordered_map<SDL_Texture*,std::unique_ptr<Texture>> textures;
std::unordered_map<void*,ProbeBinding*> bindings;
ProbeBinding* findBinding(void* data) {
    auto it=bindings.find(data);
    return it==bindings.end()?nullptr:it->second;
}

void initSheet(Sheet& sheet, SDL_Renderer* renderer, const bc3::Piece& piece) {
    const auto require=[](bool ok,const char* error){ if (!ok) throw std::runtime_error(error); };
    unsigned width=piece.pw,height=piece.ph,bytes=width*height;
    sheet.width=width; sheet.height=height;
    auto& compressed=sheet.compressed;
    auto& state=sheet.state;
    // SDL reserves CDRAM for its own pool. Use GPU-mapped main RAM for the cache.
    require(compressed.allocate("BC3 texture", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, bytes, 4096),
        "Unable to allocate compressed texture");
    {
        MappedMemory staging;
        require(staging.allocate("BC3 staging", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, bytes, 4096),
            "Unable to map compressed staging buffer");
        std::memcpy(staging.data,piece.data.data(),bytes);
        require(sceGxmTransferCopy(width / 4, height / 4, 0, 0, SCE_GXM_TRANSFER_COLORKEY_NONE,
            SCE_GXM_TRANSFER_FORMAT_RAW128, SCE_GXM_TRANSFER_LINEAR, staging.data, 0, 0, width * 4,
            SCE_GXM_TRANSFER_FORMAT_RAW128, SCE_GXM_TRANSFER_SWIZZLED, compressed.data, 0, 0, width * 4,
            nullptr, 0, nullptr) >= 0, "Could not swizzle DXT5 blocks");
        require(sceGxmTransferFinish() >= 0, "DXT5 transfer failed");
    }
    auto& proxy=sheet.proxy;
    proxy.reset(SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STREAMING, 8, 8));
    require(bool(proxy), SDL_GetError());
    int pitch = 0;
    require(SDL_LockTexture(proxy.get(), nullptr, &state.proxy, &pitch) == 0, SDL_GetError());
    SDL_UnlockTexture(proxy.get());
    require(sceGxmTextureInitSwizzled(&state.texture, compressed.data, SCE_GXM_TEXTURE_FORMAT_UBC3_ABGR,
        width, height, 0) == 0, "GXM rejected the BC3 texture");
    SDL_SetTextureBlendMode(proxy.get(), SDL_BLENDMODE_BLEND);
}
}


namespace bc3 {
static std::string rootOverride;
static std::string folded(std::string name) {
    for (char& c:name) if (c>='A' && c<='Z') c+='a'-'A';
    return name;
}
// Production and test builds share the same packed BC3 reader. The pack is
// external game data, never part of the application/VPK.
static Index readBundle(const std::string& path) {
    std::ifstream input(path,std::ios::binary|std::ios::ate);
    if (!input) return {};
    const auto invalid=[&]() {
        termina::writeStartupLog("BC3 invalid bundle: "+path);
        return Index{};
    };
    auto index=bundleIndex(input);
    if (index.empty()) return invalid();
    for (auto& item:index) item.second.bundleFile=path;
    termina::writeStartupLog("BC3 bundle: "+path);
    return index;
}
#if TERMINA_TEST_DDS_BUNDLE
// Test data stays outside the installed app and the normal www tree. A partial
// USB transfer is never selected: the filename carries the expected byte count.
static Index testBundle() {
    namespace fs=termina::fs;
    std::error_code ec;
    for (fs::directory_iterator it("ux0:/data/termina",ec),end; !ec && it!=end; it.increment(ec)) {
        auto path=it->path();
        const auto name=path.filename().string();
        if (name.rfind("TRMNTEST1-",0)!=0 || path.extension()!=".bc3") continue;
        std::ifstream input(path,std::ios::binary|std::ios::ate);
        const auto length=static_cast<std::streamoff>(input.tellg());
        if (length<4 || name!="TRMNTEST1-"+std::to_string(length)+".bc3") continue;
        auto index=readBundle(path.string());
        if (!index.empty()) return index;
    }
    return {};
}
#endif
void overrideRoot(const std::string& root) { rootOverride=root; }
static std::string base(const std::string& key) {
    return rootOverride.empty()?key.substr(0,key.find("/img/")+1):rootOverride;
}
Image lookup(const std::string& key) {
    auto pos=key.find("/img/");
    if (key.empty() || key[0]=='@' || pos==std::string::npos) return {};
    static std::mutex mutex;
    static std::string currentRoot;
    static Index index;
    static bool loose=false;
    std::lock_guard<std::mutex> guard(mutex);
    auto root=base(key);
    if (root!=currentRoot) {
        auto entries=readBundle(root+"textures.bc3");
        if (entries.empty()) {
            std::ifstream file(root+"dxt5.tsv");
            entries=parse(file);
        }
#if TERMINA_TEST_DDS_BUNDLE
        if (rootOverride.empty() && entries.empty() &&
            root=="ux0:/data/termina/www/") entries=testBundle();
#endif
        loose=entries.empty();
        index.clear();
        for (auto& item:entries) {
            const auto id=folded(item.first);
            // Earlier test bundles predate the player sprint exclusion.
            // Filter after parsing so offsets for subsequent sheets stay valid.
            constexpr std::string_view run="img/characters/run";
            if (id.rfind(run,0)==0 && id.size()>run.size()+1 &&
                id[run.size()]>='1' && id[run.size()]<='4' &&
                (id[run.size()+1]=='_' || id[run.size()+1]=='.')) continue;
            index.emplace(id,std::move(item.second));
        }
        currentRoot=root;
        termina::writeStartupLog("BC3 index: "+std::to_string(index.size()));
    }
    const auto relative=key.substr(pos+1);
    const auto id=folded(relative);
    auto it=index.find(id);
    // Without a converter index a standalone DDS uses its stored dimensions.
    // Cache negative probes too, so HUD frames don't repeatedly hit storage.
    if (loose && it==index.end() && id.size()>4 && id.substr(id.size()-4)==".png") {
        auto& image=index[id];
        Piece p;
        p.file=relative.substr(0,relative.size()-4)+".dds";
        std::ifstream dds(root+p.file,std::ios::binary);
        unsigned char header[88]{};
        if (dds.read(reinterpret_cast<char*>(header),sizeof(header)) &&
            !std::memcmp(header,"DDS ",4) && !std::memcmp(header+84,"DXT5",4)) {
            p.w=p.pw=readLe32(header+16);
            p.h=p.ph=readLe32(header+12);
            if (p.w==padded(p.w) && p.h==padded(p.h)) {
                image.w=p.w; image.h=p.h;
                image.pieces.push_back(std::move(p));
            }
        }
        return image;
    }
    if (it==index.end()) return {};
    return it->second;
}
Image load(const std::string& key) {
    auto image=lookup(key);
    try {
        for (auto& p:image.pieces) {
            std::ifstream file(p.offset?image.bundleFile:base(key)+p.file,std::ios::binary);
            if (p.offset) file.seekg(p.offset);
            if (!read(file,p)) {
                termina::writeStartupLog("BC3 invalid, refusing PNG substitution: "+p.file);
                image.pieces.clear();
                return image;
            }
        }
    } catch (const std::bad_alloc&) { image.pieces.clear(); }
    return image;
}
SDL_Surface* surface(const Image& image) {
    if (image.pieces.empty()) return nullptr;
    auto* out=SDL_CreateRGBSurfaceWithFormat(0,image.w,image.h,32,SDL_PIXELFORMAT_RGBA32);
    if (out) for (auto& piece:image.pieces)
        decode(piece,static_cast<unsigned char*>(out->pixels),out->pitch);
    return out;
}
SDL_Texture* upload(SDL_Renderer* renderer,const Image& im) {
    if (im.pieces.empty()) return nullptr;
    auto tex=std::make_unique<Texture>();
    tex->renderer=renderer;
    tex->layout.w=im.w; tex->layout.h=im.h;
    try {
        for (auto& p:im.pieces) {
            auto sheet=std::make_unique<Sheet>();
            initSheet(*sheet,renderer,p);
            tex->layout.pieces.push_back({p.file,p.x,p.y,p.w,p.h,p.pw,p.ph,{}});
            tex->sheets.push_back(std::move(sheet));
        }
    } catch (const std::exception& e) {
        termina::writeStartupLog(std::string("BC3 upload fallback: ")+e.what());
        return nullptr;
    }
    auto handle=tex->sheets.front()->proxy.get();
    for (auto& sheet:tex->sheets) bindings[sheet->state.proxy]=&sheet->state;
    textures.emplace(handle,std::move(tex));
#if TERMINA_ENABLE_DEBUG_TOOLS
    termina::writeStartupLog("BC3 cached "+im.pieces.front().file+" bytes="+std::to_string(im.bytes()));
#endif
    return handle;
}
size_t allocation(SDL_Texture* t) {
    auto it=textures.find(t);
    return it==textures.end()?0:it->second->layout.bytes();
}
void geometrySize(SDL_Texture* t,int& w,int& h) {
    auto it=textures.find(t);
    if (it!=textures.end()) {
        auto& p=it->second->layout.pieces.front();
        w=p.pw; h=p.ph;
    }
}
}

extern "C" void __real_SDL_DestroyTexture(SDL_Texture*);
extern "C" void __wrap_SDL_DestroyTexture(SDL_Texture* t) {
    auto it=textures.find(t);
    if (it==textures.end()) return __real_SDL_DestroyTexture(t);
    auto tex=std::move(it->second);
    textures.erase(it);
    SDL_RenderFlush(tex->renderer);
    for (auto& sheet:tex->sheets) {
        if (sheet->state.context) sceGxmFinish(sheet->state.context);
        bindings.erase(sheet->state.proxy);
    }
    // Sheet destructors now destroy the unregistered SDL proxies.
}

namespace {
int copyBc3(Texture& tex,const SDL_Rect* source,const SDL_FRect* destination,
            double angle,const SDL_FPoint* pivot,SDL_RendererFlip flip) {
    auto& im=tex.layout;
    SDL_Rect src=source?*source:SDL_Rect{0,0,im.w,im.h};
    SDL_Rect viewport{};
    if (!destination) SDL_RenderGetViewport(tex.renderer,&viewport);
    SDL_FRect dst=destination?*destination:SDL_FRect{0,0,float(viewport.w),float(viewport.h)};
    if (src.w<=0 || src.h<=0 || dst.w<=0 || dst.h<=0) return 0;
    auto center=pivot?*pivot:SDL_FPoint{dst.w/2,dst.h/2};
    const double radians=angle*3.141592653589793/180;
    const float c=std::cos(radians),s=std::sin(radians);
    auto first=tex.sheets.front()->proxy.get();
    SDL_Color color{255,255,255,255};
    SDL_GetTextureColorMod(first,&color.r,&color.g,&color.b);
    SDL_GetTextureAlphaMod(first,&color.a);
    SDL_BlendMode blend;
    SDL_GetTextureBlendMode(first,&blend);
    for (size_t i=0;i<im.pieces.size();++i) {
        const auto& p=im.pieces[i];
        const SDL_Rect bounds{p.x,p.y,p.w,p.h};
        SDL_Rect cut;
        if (!SDL_IntersectRect(&src,&bounds,&cut)) continue;
        auto vertex=[&](int x,int y) {
            auto point=bc3::sample(p,x,y,src.x,src.y,src.w,src.h,
                flip&SDL_FLIP_HORIZONTAL,flip&SDL_FLIP_VERTICAL);
            float dx=point.x*dst.w-center.x,dy=point.y*dst.h-center.y;
            return SDL_Vertex{{dst.x+center.x+c*dx-s*dy,dst.y+center.y+s*dx+c*dy},
                color,{point.u,point.v}};
        };
        SDL_Vertex verts[]={vertex(cut.x,cut.y),vertex(cut.x+cut.w,cut.y),
            vertex(cut.x+cut.w,cut.y+cut.h),vertex(cut.x,cut.y+cut.h)};
        const int indices[]={0,1,2,0,2,3};
        auto proxy=tex.sheets[i]->proxy.get();
        if (i) SDL_SetTextureBlendMode(proxy,blend);
        if (SDL_RenderGeometry(tex.renderer,proxy,verts,4,indices,6)<0) return -1;
    }
    return 0;
}
}
extern "C" int __real_SDL_RenderCopy(SDL_Renderer* r,SDL_Texture* t,const SDL_Rect* src,const SDL_Rect* dst);
extern "C" int __wrap_SDL_RenderCopy(SDL_Renderer* r,SDL_Texture* t,const SDL_Rect* src,const SDL_Rect* dst) {
    auto it=textures.find(t);
    if (it==textures.end()) return __real_SDL_RenderCopy(r,t,src,dst);
    SDL_FRect d{};
    if (dst) d={float(dst->x),float(dst->y),float(dst->w),float(dst->h)};
    return copyBc3(*it->second,src,dst?&d:nullptr,0,nullptr,SDL_FLIP_NONE);
}
extern "C" int __real_SDL_RenderCopyF(SDL_Renderer* r,SDL_Texture* t,const SDL_Rect* src,const SDL_FRect* dst);
extern "C" int __wrap_SDL_RenderCopyF(SDL_Renderer* r,SDL_Texture* t,const SDL_Rect* src,const SDL_FRect* dst) {
    auto it=textures.find(t);
    if (it==textures.end()) return __real_SDL_RenderCopyF(r,t,src,dst);
    return copyBc3(*it->second,src,dst,0,nullptr,SDL_FLIP_NONE);
}
extern "C" int __real_SDL_RenderCopyEx(SDL_Renderer* r,SDL_Texture* t,const SDL_Rect* src,const SDL_Rect* dst,double angle,const SDL_Point* center,SDL_RendererFlip flip);
extern "C" int __wrap_SDL_RenderCopyEx(SDL_Renderer* r,SDL_Texture* t,const SDL_Rect* src,const SDL_Rect* dst,double angle,const SDL_Point* center,SDL_RendererFlip flip) {
    auto it=textures.find(t);
    if (it==textures.end()) return __real_SDL_RenderCopyEx(r,t,src,dst,angle,center,flip);
    SDL_FRect d{};
    if (dst) d={float(dst->x),float(dst->y),float(dst->w),float(dst->h)};
    SDL_FPoint p{};
    if (center) p={float(center->x),float(center->y)};
    return copyBc3(*it->second,src,dst?&d:nullptr,angle,center?&p:nullptr,flip);
}
extern "C" int __real_SDL_RenderCopyExF(SDL_Renderer* r,SDL_Texture* t,const SDL_Rect* src,const SDL_FRect* dst,double angle,const SDL_FPoint* center,SDL_RendererFlip flip);
extern "C" int __wrap_SDL_RenderCopyExF(SDL_Renderer* r,SDL_Texture* t,const SDL_Rect* src,const SDL_FRect* dst,double angle,const SDL_FPoint* center,SDL_RendererFlip flip) {
    auto it=textures.find(t);
    if (it==textures.end()) return __real_SDL_RenderCopyExF(r,t,src,dst,angle,center,flip);
    return copyBc3(*it->second,src,dst,angle,center,flip);
}

#if TERMINA_ENABLE_DEBUG_TOOLS
int runVitaDxt5Probe(const termina::fs::path& path) {
    const auto require = [](bool success, const char* message) {
        if (!success) throw std::runtime_error(message);
    };
    require(SDL_Init(SDL_INIT_VIDEO) == 0, SDL_GetError());
    struct SdlLifetime { ~SdlLifetime() { SDL_Quit(); } } sdl;
    std::unique_ptr<SDL_Window, decltype(&SDL_DestroyWindow)> window(
        SDL_CreateWindow("DXT5 probe", 0, 0, 960, 544, 0), SDL_DestroyWindow);
    require(bool(window), SDL_GetError());
    std::unique_ptr<SDL_Renderer, decltype(&SDL_DestroyRenderer)> renderer(
        SDL_CreateRenderer(window.get(), -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC),
        SDL_DestroyRenderer);
    require(bool(renderer), SDL_GetError());
    SDL_RendererInfo info{};
    require(SDL_GetRendererInfo(renderer.get(), &info) == 0 && std::string_view(info.name) == "VITA gxm",
        "DXT5 probe requires the SDL Vita GXM renderer");


    std::ifstream input(path,std::ios::binary);
    unsigned char header[20]{};
    require(bool(input.read(reinterpret_cast<char*>(header),20)), "Missing DDS");
    bc3::Piece piece;
    piece.pw=readLe32(header+16); piece.ph=readLe32(header+12);
    input.seekg(0);
    require(bc3::read(input,piece),"Invalid DXT5 DDS");
    // Exercise normal cache registration, queued draws, destruction and pointer
    // reuse before displaying the standalone reference. No PNG is involved.
    piece.file=path.string();
    piece.w=piece.pw; piece.h=piece.ph;
    bc3::Image test;
    test.w=piece.w; test.h=piece.h;
    test.pieces.push_back(std::move(piece));
    const auto initialBindings=bindings.size(),initialTextures=textures.size();
    for (int cycle=0;cycle<4;++cycle) {
        std::unique_ptr<SDL_Texture,decltype(&SDL_DestroyTexture)> handle(
            bc3::upload(renderer.get(),test),SDL_DestroyTexture);
        require(handle && bc3::allocation(handle.get())==test.bytes(),"BC3 cache allocation failed");
        SDL_SetTextureAlphaMod(handle.get(),128);
        require(SDL_RenderCopyEx(renderer.get(),handle.get(),nullptr,nullptr,0,nullptr,
            SDL_FLIP_HORIZONTAL)==0,"BC3 copy failed");
        SDL_RenderPresent(renderer.get());
        require(textures.at(handle.get())->sheets.front()->state.bound,"BC3 cache binding failed");
        handle.reset();
        require(bindings.size()==initialBindings && textures.size()==initialTextures,
            "BC3 eviction left stale bindings");
    }
    termina::writeStartupLog("BC3 cache lifecycle passed");
    std::unique_ptr<SDL_Texture,decltype(&SDL_DestroyTexture)> proxy(
        bc3::upload(renderer.get(),test),SDL_DestroyTexture);
    require(bool(proxy),"BC3 probe upload failed");
    auto& state=textures.at(proxy.get())->sheets.front()->state;
    const unsigned width=test.w,height=test.h,bytes=width*height;
    const double scale = std::min(880.0 / width, 480.0 / height);
    const int drawW = static_cast<int>(width * scale), drawH = static_cast<int>(height * scale);
    const SDL_Rect destination{(960 - drawW) / 2, (544 - drawH) / 2, drawW, drawH};
    const Uint32 begin = SDL_GetTicks();
    do {
        SDL_Event event;
        while (SDL_PollEvent(&event)) if (event.type == SDL_QUIT) return 0;
        for (int y = 0; y < 544; y += 32) for (int x = 0; x < 960; x += 32) {
            const Uint8 shade = ((x + y) / 32) % 2 ? 76 : 130;
            SDL_SetRenderDrawColor(renderer.get(), shade, shade, shade, 255);
            const SDL_Rect cell{x,y,32,32};
            SDL_RenderFillRect(renderer.get(), &cell);
        }
        require(SDL_RenderCopy(renderer.get(), proxy.get(), nullptr, &destination) == 0, SDL_GetError());
        SDL_RenderPresent(renderer.get());
        require(state.bound, "SDL draw did not bind the native BC3 texture");
    } while (SDL_GetTicks() - begin < 8000);
    termina::writeStartupLog("DXT5 probe: bound native GXM BC3, " + std::to_string(width) + "x" +
        std::to_string(height) + ", compressed payload " + std::to_string(bytes) + " bytes.");
    return 0;
}


#endif
