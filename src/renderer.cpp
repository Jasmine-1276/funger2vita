#include "termina/renderer.hpp"
#include "termina/video.hpp"
#include "termina/camera.hpp"
#include "termina/battle_viewport.hpp"
#include "termina/startup_log.hpp"
#include <array>
#include <charconv>
#include <cmath>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <tuple>
#if TERMINA_HAS_SDL_IMAGE
#include <SDL_image.h>
#endif

#ifndef TERMINA_VITA
#define TERMINA_VITA 0
#endif
#if TERMINA_VITA
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#endif
#include "termina/overdraw_hooks.hpp"

#if TERMINA_VITA
#include "termina/vita_dxt5.hpp"
#endif
namespace termina {
namespace {
#ifndef TERMINA_LOGICAL_WIDTH
#define TERMINA_LOGICAL_WIDTH 960
#endif
#ifndef TERMINA_LOGICAL_HEIGHT
#define TERMINA_LOGICAL_HEIGHT 544
#endif
#ifndef TERMINA_WINDOW_WIDTH
#define TERMINA_WINDOW_WIDTH 960
#endif
#ifndef TERMINA_WINDOW_HEIGHT
#define TERMINA_WINDOW_HEIGHT 544
#endif
constexpr int kLogicalWidth = TERMINA_LOGICAL_WIDTH;
constexpr int kLogicalHeight = TERMINA_LOGICAL_HEIGHT;
constexpr int kMvScreenWidth = 816;
constexpr int kMvScreenHeight = 624;
constexpr int kCharacterIntroMapId = 155;
constexpr int kCharacterIntroProgressVariableId = 1424;
constexpr int kMenuCanvasWidth = kMvScreenWidth;
constexpr int kMenuCanvasHeight = kMvScreenHeight;
constexpr bool kVitaBuild = TERMINA_VITA != 0;
constexpr int kLightingMaskScale = 4;
constexpr int kLightingMaskWidth =
    (kLogicalWidth + kLightingMaskScale - 1) / kLightingMaskScale;
constexpr int kLightingMaskHeight =
    (kLogicalHeight + kLightingMaskScale - 1) / kLightingMaskScale;
constexpr int kLightingFalloffSamples = 1024;
constexpr int kLightingMaximumRadius = 650;
constexpr int kLightingWorldPaddingCells =
    (kLightingMaximumRadius + kLightingMaskScale - 1) / kLightingMaskScale;
constexpr int kLightingWorldPaddingPixels =
    kLightingWorldPaddingCells * kLightingMaskScale;
constexpr int kLightingMaskCellsPerTile = 48 / kLightingMaskScale;
constexpr Uint8 kLightingDarknessAlpha = 255;

bool isTerminaSpeakerHeaderLine(const std::string& line) {
    if (line.rfind("\\>", 0) != 0) return false;
    const std::size_t iconTag = line.find("\\i[", 2);
    if (iconTag == std::string::npos) return false;
    const std::size_t fontIncrease = line.find("\\}", iconTag + 3);
    if (fontIncrease == std::string::npos) return false;
    const std::size_t fontRestore = line.find("\\{", fontIncrease + 2);
    return fontRestore != std::string::npos &&
        line.find("\\<", fontRestore + 2) != std::string::npos;
}

bool animationTimingActive(const AnimationPlayback& playback,
                           const Json& timing, int scope) {
    if (playback.delayFrames > 0.0 ||
        jInt(timing, "flashScope") != scope) return false;
    const double startFrame =
        static_cast<double>(jInt(timing, "frame", -1)) * 4.0 + 1.0;
    const double duration =
        static_cast<double>(jInt(timing, "flashDuration")) * 4.0;
    return startFrame > 0.0 && duration > 0.0 &&
        playback.elapsedFrames >= startFrame &&
        playback.elapsedFrames < startFrame + duration;
}

SDL_Color animationTargetFlashColor(const Game& game, bool battle,
                                    bool enemyTarget, int targetIndex) {
    SDL_Color result{0, 0, 0, 0};
    for (const AnimationPlayback& playback : game.activeAnimations()) {
        if (playback.battle != battle ||
            playback.enemyTarget != enemyTarget ||
            playback.targetIndex != targetIndex ||
            (!battle && playback.mapId != game.mapId())) continue;
        const Json& animation = arrayAt(game.database("Animations"),
            static_cast<std::size_t>(std::max(0, playback.animationId)));
        for (const Json& timing : objectValue(animation, "timings")) {
            if (!animationTimingActive(playback, timing, 1)) continue;
            const Json& color = objectValue(timing, "flashColor");
            if (!color.is_array() || color.size() < 4) continue;
            const double startFrame =
                static_cast<double>(jInt(timing, "frame", -1)) * 4.0 + 1.0;
            const double duration =
                static_cast<double>(jInt(timing, "flashDuration")) * 4.0;
            const double remaining = startFrame + duration -
                playback.elapsedFrames;
            const double alpha = std::clamp(
                static_cast<double>(intAt(color, 3)) * remaining / duration,
                0.0, 255.0);
            result = SDL_Color{
                static_cast<Uint8>(std::clamp(intAt(color, 0), 0, 255)),
                static_cast<Uint8>(std::clamp(intAt(color, 1), 0, 255)),
                static_cast<Uint8>(std::clamp(intAt(color, 2), 0, 255)),
                static_cast<Uint8>(std::lround(alpha))
            };
        }
    }
    return result;
}

void fillActiveViewport(SDL_Renderer* renderer) {
    float sx=1,sy=1;SDL_RenderGetScale(renderer,&sx,&sy);
    const bool clipped=SDL_RenderIsClipEnabled(renderer)==SDL_TRUE;
    SDL_Rect clip{};if(clipped)SDL_RenderGetClipRect(renderer,&clip);
    // Operate in physical viewport pixels. SDL's software backend can round a
    // fractional native scale inward, even for a null fill rectangle.
    SDL_RenderSetScale(renderer,1,1);
    if(clipped)SDL_RenderSetClipRect(renderer,nullptr);
    SDL_RenderFillRect(renderer,nullptr);
    SDL_RenderSetScale(renderer,sx,sy);
    if(clipped)SDL_RenderSetClipRect(renderer,&clip);
}

void drawFlashRect(SDL_Renderer* renderer, const SDL_Rect& destination,
                   SDL_Color color) {
    if (!renderer || color.a == 0 || destination.w <= 0 ||
        destination.h <= 0) return;
    SDL_BlendMode previousBlend = SDL_BLENDMODE_NONE;
    SDL_GetRenderDrawBlendMode(renderer, &previousBlend);
    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(renderer, color.r, color.g, color.b, color.a);
    SDL_RenderFillRect(renderer, &destination);
    SDL_SetRenderDrawBlendMode(renderer, previousBlend);
}

#if TERMINA_HAS_SDL_IMAGE
// The .png suffix in a cache key is a logical MV name, not necessarily a file.
SDL_Surface* loadAssetSurface(const std::string& key) {
#if TERMINA_VITA
    auto image=bc3::load(key);
    if (image.w) return bc3::surface(image);
#endif
    return IMG_Load(key.c_str());
}
#endif

std::uint64_t preloadBytes(const std::string& key, SDL_Point size) {
#if TERMINA_VITA
    if (auto bytes=bc3::lookup(key).bytes()) return bytes;
#else
    (void)key;
#endif
    return static_cast<std::uint64_t>(size.x)*size.y*4;
}

std::size_t textureMemoryEstimate(SDL_Texture* texture, int knownWidth = 0,
                                 int knownHeight = 0) {
    if (!texture) return 0;
#if TERMINA_VITA
    if (auto bytes=bc3::allocation(texture)) return bytes;
#endif
    Uint32 format = SDL_PIXELFORMAT_UNKNOWN;
    int width = knownWidth;
    int height = knownHeight;
    if (SDL_QueryTexture(texture, &format, nullptr, &width, &height) != 0 ||
        width <= 0 || height <= 0)
        return 0;
    const int bitsPerPixel = SDL_BITSPERPIXEL(format);
    const std::size_t bytesPerPixel =
        static_cast<std::size_t>(bitsPerPixel > 0 ? (bitsPerPixel + 7) / 8 : 4);
    return static_cast<std::size_t>(width) * static_cast<std::size_t>(height) *
        bytesPerPixel;
}

std::vector<std::uint32_t> decodeUtf8(const std::string& text) {
    std::vector<std::uint32_t> result;
    for (std::size_t i = 0; i < text.size();) {
        const auto first = static_cast<unsigned char>(text[i]);
        std::uint32_t codepoint = 0xfffd;
        std::size_t length = 1;
        if (first < 0x80) codepoint = first;
        else if ((first & 0xe0) == 0xc0 && i + 1 < text.size()) {
            codepoint = ((first & 0x1f) << 6) | (static_cast<unsigned char>(text[i + 1]) & 0x3f);
            length = 2;
        } else if ((first & 0xf0) == 0xe0 && i + 2 < text.size()) {
            codepoint = ((first & 0x0f) << 12) |
                ((static_cast<unsigned char>(text[i + 1]) & 0x3f) << 6) |
                (static_cast<unsigned char>(text[i + 2]) & 0x3f);
            length = 3;
        } else if ((first & 0xf8) == 0xf0 && i + 3 < text.size()) {
            codepoint = ((first & 0x07) << 18) |
                ((static_cast<unsigned char>(text[i + 1]) & 0x3f) << 12) |
                ((static_cast<unsigned char>(text[i + 2]) & 0x3f) << 6) |
                (static_cast<unsigned char>(text[i + 3]) & 0x3f);
            length = 4;
        }
        result.push_back(codepoint);
        i += length;
    }
    return result;
}

std::string encodeUtf8(std::uint32_t codepoint) {
    std::string result;
    if (codepoint < 0x80) {
        result.push_back(static_cast<char>(codepoint));
    } else if (codepoint < 0x800) {
        result.push_back(static_cast<char>(0xc0 | (codepoint >> 6)));
        result.push_back(static_cast<char>(0x80 | (codepoint & 0x3f)));
    } else if (codepoint < 0x10000) {
        result.push_back(static_cast<char>(0xe0 | (codepoint >> 12)));
        result.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3f)));
        result.push_back(static_cast<char>(0x80 | (codepoint & 0x3f)));
    } else {
        result.push_back(static_cast<char>(0xf0 | (codepoint >> 18)));
        result.push_back(static_cast<char>(0x80 | ((codepoint >> 12) & 0x3f)));
        result.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3f)));
        result.push_back(static_cast<char>(0x80 | (codepoint & 0x3f)));
    }
    return result;
}

std::array<std::uint8_t, 7> glyph(char c) {
    switch (static_cast<char>(std::toupper(static_cast<unsigned char>(c)))) {
    case 'A': return {14,17,17,31,17,17,17}; case 'B': return {30,17,17,30,17,17,30};
    case 'C': return {14,17,16,16,16,17,14}; case 'D': return {30,17,17,17,17,17,30};
    case 'E': return {31,16,16,30,16,16,31}; case 'F': return {31,16,16,30,16,16,16};
    case 'G': return {14,17,16,23,17,17,15}; case 'H': return {17,17,17,31,17,17,17};
    case 'I': return {14,4,4,4,4,4,14}; case 'J': return {7,2,2,2,18,18,12};
    case 'K': return {17,18,20,24,20,18,17}; case 'L': return {16,16,16,16,16,16,31};
    case 'M': return {17,27,21,21,17,17,17}; case 'N': return {17,25,21,19,17,17,17};
    case 'O': return {14,17,17,17,17,17,14}; case 'P': return {30,17,17,30,16,16,16};
    case 'Q': return {14,17,17,17,21,18,13}; case 'R': return {30,17,17,30,20,18,17};
    case 'S': return {15,16,16,14,1,1,30}; case 'T': return {31,4,4,4,4,4,4};
    case 'U': return {17,17,17,17,17,17,14}; case 'V': return {17,17,17,17,17,10,4};
    case 'W': return {17,17,17,21,21,21,10}; case 'X': return {17,17,10,4,10,17,17};
    case 'Y': return {17,17,10,4,4,4,4}; case 'Z': return {31,1,2,4,8,16,31};
    case '0': return {14,17,19,21,25,17,14}; case '1': return {4,12,4,4,4,4,14};
    case '2': return {14,17,1,2,4,8,31}; case '3': return {30,1,1,14,1,1,30};
    case '4': return {2,6,10,18,31,2,2}; case '5': return {31,16,16,30,1,1,30};
    case '6': return {14,16,16,30,17,17,14}; case '7': return {31,1,2,4,8,8,8};
    case '8': return {14,17,17,14,17,17,14}; case '9': return {14,17,17,15,1,1,14};
    case '.': return {0,0,0,0,0,12,12}; case ',': return {0,0,0,0,4,4,8};
    case ':': return {0,12,12,0,12,12,0}; case ';': return {0,12,12,0,4,4,8};
    case '!': return {4,4,4,4,4,0,4}; case '?': return {14,17,1,2,4,0,4};
    case '-': return {0,0,0,31,0,0,0}; case '_': return {0,0,0,0,0,0,31};
    case '+': return {0,4,4,31,4,4,0}; case '/': return {1,2,2,4,8,8,16};
    case '\\': return {16,8,8,4,2,2,1}; case '(': return {2,4,8,8,8,4,2};
    case ')': return {8,4,2,2,2,4,8}; case '[': return {14,8,8,8,8,8,14};
    case ']': return {14,2,2,2,2,2,14}; case '\'': return {4,4,8,0,0,0,0};
    case '"': return {10,10,20,0,0,0,0}; case '=': return {0,31,0,31,0,0,0};
    case '*': return {0,17,10,31,10,17,0}; case '#': return {10,31,10,10,31,10,0};
    case '%': return {17,2,4,8,17,0,0}; case '<': return {2,4,8,16,8,4,2};
    case '>': return {8,4,2,1,2,4,8}; case ' ': return {0,0,0,0,0,0,0};
    default: return {31,17,21,21,17,17,31};
    }
}
SDL_Color parseHexColor(const std::string& value) {
    std::string s = value;
    if (!s.empty() && s.front() == '#') s.erase(s.begin());
    if (s.size() == 3) { std::string expanded; for (char c : s) { expanded += c; expanded += c; } s = expanded; }
    if (s.size() != 6) return SDL_Color{255,255,255,255};
    try { return SDL_Color{static_cast<Uint8>(std::stoul(s.substr(0,2), nullptr, 16)),
                           static_cast<Uint8>(std::stoul(s.substr(2,2), nullptr, 16)),
                           static_cast<Uint8>(std::stoul(s.substr(4,2), nullptr, 16)), 255}; }
    catch (...) { return SDL_Color{255,255,255,255}; }
}
SDL_Color tileColor(int tileId, int z) {
    const std::uint32_t h = static_cast<std::uint32_t>(tileId) * 2654435761u + static_cast<std::uint32_t>(z) * 374761393u;
    return SDL_Color{static_cast<Uint8>(38 + ((h >> 16) & 0x5f)), static_cast<Uint8>(38 + ((h >> 8) & 0x5f)), static_cast<Uint8>(38 + (h & 0x5f)), static_cast<Uint8>(z == 0 ? 255 : 190)};
}

std::string lowercase(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
        [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return value;
}

bool isNamedScreenOverlay(const std::string& name) {
    const std::string normalized = lowercase(name);
    return normalized.find("vignette") != std::string::npos ||
        normalized.find("overlay") != std::string::npos ||
        normalized.find("fog_visibility") != std::string::npos;
}

bool isScreenFillPicture(const std::string& name) {
    const std::string normalized = lowercase(name);
    return isNamedScreenOverlay(normalized) ||
        normalized.find("fog") != std::string::npos ||
        normalized.find("exhaustion") != std::string::npos;
}

bool isCharacterIntroInfoFieldPicture(const Game& game,
                                      const std::string& name) {
    return !game.battleState().active &&
        game.mapId() == kCharacterIntroMapId &&
        lowercase(name).rfind("face_infofield", 0) == 0;
}

bool isViewportSizedLayer(const Json& layer, int width, int height) {
    const bool stationary = std::abs(jDouble(layer, "xspeed")) < 0.0001 &&
        std::abs(jDouble(layer, "yspeed")) < 0.0001 &&
        std::abs(jDouble(layer, "xshift")) < 0.0001 &&
        std::abs(jDouble(layer, "yshift")) < 0.0001;
    const bool screenSized =
        (width == 816 && height == 624) ||
        (width == kBattleViewportWidth && height == kBattleViewportHeight) ||
        (width == kLogicalWidth && height == kLogicalHeight);
    return stationary && screenSized;
}

// RPG Maker MV's 48-shape floor autotile lookup table. Each row selects the
// four 24x24 quadrants (in 24px source-grid coordinates) for one 48x48 tile.
// MV-compatible tables: Copyright (c) 2015 KADOKAWA CORPORATION./YOJI OJIMA.
// Original MIT notice is retained in LICENSES/RPG-Maker-MV-MIT.txt.
constexpr int kFloorAutotileTable[48][4][2] = {
    {{2,4},{1,4},{2,3},{1,3}}, {{2,0},{1,4},{2,3},{1,3}},
    {{2,4},{3,0},{2,3},{1,3}}, {{2,0},{3,0},{2,3},{1,3}},
    {{2,4},{1,4},{2,3},{3,1}}, {{2,0},{1,4},{2,3},{3,1}},
    {{2,4},{3,0},{2,3},{3,1}}, {{2,0},{3,0},{2,3},{3,1}},
    {{2,4},{1,4},{2,1},{1,3}}, {{2,0},{1,4},{2,1},{1,3}},
    {{2,4},{3,0},{2,1},{1,3}}, {{2,0},{3,0},{2,1},{1,3}},
    {{2,4},{1,4},{2,1},{3,1}}, {{2,0},{1,4},{2,1},{3,1}},
    {{2,4},{3,0},{2,1},{3,1}}, {{2,0},{3,0},{2,1},{3,1}},
    {{0,4},{1,4},{0,3},{1,3}}, {{0,4},{3,0},{0,3},{1,3}},
    {{0,4},{1,4},{0,3},{3,1}}, {{0,4},{3,0},{0,3},{3,1}},
    {{2,2},{1,2},{2,3},{1,3}}, {{2,2},{1,2},{2,3},{3,1}},
    {{2,2},{1,2},{2,1},{1,3}}, {{2,2},{1,2},{2,1},{3,1}},
    {{2,4},{3,4},{2,3},{3,3}}, {{2,4},{3,4},{2,1},{3,3}},
    {{2,0},{3,4},{2,3},{3,3}}, {{2,0},{3,4},{2,1},{3,3}},
    {{2,4},{1,4},{2,5},{1,5}}, {{2,0},{1,4},{2,5},{1,5}},
    {{2,4},{3,0},{2,5},{1,5}}, {{2,0},{3,0},{2,5},{1,5}},
    {{0,4},{3,4},{0,3},{3,3}}, {{2,2},{1,2},{2,5},{1,5}},
    {{0,2},{1,2},{0,3},{1,3}}, {{0,2},{1,2},{0,3},{3,1}},
    {{2,2},{3,2},{2,3},{3,3}}, {{2,2},{3,2},{2,1},{3,3}},
    {{2,4},{3,4},{2,5},{3,5}}, {{2,0},{3,4},{2,5},{3,5}},
    {{0,4},{1,4},{0,5},{1,5}}, {{0,4},{3,0},{0,5},{1,5}},
    {{0,2},{3,2},{0,3},{3,3}}, {{0,2},{1,2},{0,5},{1,5}},
    {{0,4},{3,4},{0,5},{3,5}}, {{2,2},{3,2},{2,5},{3,5}},
    {{0,2},{3,2},{0,5},{3,5}}, {{0,0},{1,0},{0,1},{1,1}}
};

// A1 waterfall autotiles use only a 4-shape, 2x2 quadrant pattern.
constexpr int kWaterfallAutotileTable[4][4][2] = {
    {{2,0},{1,0},{2,1},{1,1}}, {{0,0},{1,0},{0,1},{1,1}},
    {{2,0},{3,0},{2,1},{3,1}}, {{0,0},{3,0},{0,1},{3,1}}
};

SDL_Surface* tintSelectedBattler(SDL_Surface* surface, SDL_Rect area) {
    if (!surface) return nullptr;
    if (area.w > 0 && area.h > 0) {
        if (area.x < 0 || area.y < 0 || area.x + area.w > surface->w || area.y + area.h > surface->h) {
            SDL_FreeSurface(surface); return nullptr;
        }
        SDL_Surface* strip = SDL_CreateRGBSurfaceWithFormat(0, area.w, area.h, 32, SDL_PIXELFORMAT_RGBA32);
        if (!strip) { SDL_FreeSurface(surface); return nullptr; }
        SDL_SetSurfaceBlendMode(surface, SDL_BLENDMODE_NONE);
        SDL_BlitSurface(surface, &area, strip, nullptr);
        SDL_FreeSurface(surface); surface = strip;
    }
    // Full-sheet area.x==-1 requests a reusable white alpha silhouette;
    // ordinary selections retain the legacy pre-tinted variant if requested.
    for (int y = 0; y < surface->h; ++y) for (int x = 0; x < surface->w; ++x) {
        auto* pixel = static_cast<Uint8*>(surface->pixels) + y * surface->pitch + x * 4;
        for (int c = 0; c < 3; ++c) pixel[c] = area.x==-1 ? 255 : static_cast<Uint8>((pixel[c] * 191 + 255 * 64 + 127) / 255);
    }
    return surface;
}
}

SDL_Surface* Renderer::packActorFrames(SDL_Surface* surface,int columns,int rows,SpriteAtlas& atlas) {
    if(!surface) return nullptr;
    atlas.frameWidth=surface->w/columns;atlas.frameHeight=surface->h/rows;
    atlas.frames.resize(columns*rows);
    std::vector<SDL_Rect> crops(columns*rows);std::size_t area=0;int widest=1;
    std::vector<int> identical(columns*rows,-1);
    std::vector<std::uint64_t> hashes(columns*rows);
    for(int frame=0;frame<columns*rows;++frame) {
        int left=atlas.frameWidth,top=atlas.frameHeight,right=-1,bottom=-1;
        for(int y=0;y<atlas.frameHeight;++y) {
            const auto* p=static_cast<const Uint8*>(surface->pixels)+(frame/columns*atlas.frameHeight+y)*surface->pitch+frame%columns*atlas.frameWidth*4;
            for(int x=0;x<atlas.frameWidth;++x) if(p[x*4+3]) {
                left=std::min(left,x);right=std::max(right,x);top=std::min(top,y);bottom=std::max(bottom,y);
            }
        }
        if(right<left) continue;
        crops[frame]={frame%columns*atlas.frameWidth+left,frame/columns*atlas.frameHeight+top,right-left+1,bottom-top+1};
        atlas.frames[frame].offset={left,top};
        const auto& crop=crops[frame];
        std::uint64_t hash=14695981039346656037ull;
        for(int cy=0;cy<crop.h;++cy) {
            const auto* pixels=static_cast<const Uint8*>(surface->pixels)+(crop.y+cy)*surface->pitch+crop.x*4;
            for(int byte=0;byte<crop.w*4;++byte) {hash^=pixels[byte];hash*=1099511628211ull;}
        }
        hashes[frame]=hash;
        // Front-view sheets repeat many poses across MV's 18 motion slots.
        // Share identical pixels while keeping each frame's original anchor.
        for(int previous=0;previous<frame;++previous) {
            const auto& other=crops[previous];
            if(other.w!=crop.w || other.h!=crop.h || hashes[previous]!=hash) continue;
            bool equal=true;
            for(int cy=0;equal && cy<crop.h;++cy) equal=std::memcmp(
                static_cast<const Uint8*>(surface->pixels)+(crop.y+cy)*surface->pitch+crop.x*4,
                static_cast<const Uint8*>(surface->pixels)+(other.y+cy)*surface->pitch+other.x*4,crop.w*4)==0;
            if(equal) {identical[frame]=previous;break;}
        }
        if(identical[frame]>=0) continue;
        area+=static_cast<std::size_t>(crop.w)*crop.h;widest=std::max(widest,crop.w);
    }
    const int width=std::max(widest,std::min(1024,std::max(128,static_cast<int>(std::sqrt(static_cast<double>(area))*1.1))));
    int x=0,y=0,rowHeight=0;
    for(std::size_t i=0;i<crops.size();++i) {
        if(!crops[i].w) continue;
        if(identical[i]>=0) {atlas.frames[i].source=atlas.frames[identical[i]].source;continue;}
        if(x+crops[i].w>width) {x=0;y+=rowHeight;rowHeight=0;}
        atlas.frames[i].source={x,y,crops[i].w,crops[i].h};x+=crops[i].w;rowHeight=std::max(rowHeight,crops[i].h);
    }
    SDL_Surface* packed=SDL_CreateRGBSurfaceWithFormat(0,width,std::max(1,y+rowHeight),32,SDL_PIXELFORMAT_RGBA32);
    if(packed) {
        SDL_FillRect(packed,nullptr,0);SDL_SetSurfaceBlendMode(surface,SDL_BLENDMODE_NONE);
        for(std::size_t i=0;i<crops.size();++i) if(crops[i].w && identical[i]<0) SDL_BlitSurface(surface,&crops[i],packed,&atlas.frames[i].source);
    }
    SDL_FreeSurface(surface);return packed;
}

SDL_Surface* Renderer::packBattleActorFrames(SDL_Surface* surface,SpriteAtlas& atlas) {
    if(!surface) return nullptr;
    // Keep the original 54 frame indices and anchors, but upload only rows
    // selected by the battle motion logic. Unused action poses consume no VRAM.
    const int w=surface->w/9,h=surface->h/6;
    for(int motion=0;motion<18;++motion) {
        if(std::find(kBattleActorMotions.begin(),kBattleActorMotions.end(),static_cast<BattleActorMotion>(motion))!=kBattleActorMotions.end()) continue;
        const SDL_Rect unused{motion/6*3*w,motion%6*h,3*w,h};SDL_FillRect(surface,&unused,0);
    }
    return packActorFrames(surface,9,6,atlas);
}

SDL_Surface* Renderer::packAnimationCells(SDL_Surface* surface,const std::vector<int>& cells,SpriteAtlas& atlas) {
    if(!surface || cells.empty()) {SDL_FreeSurface(surface);return nullptr;}
    const int columns=std::min(5,static_cast<int>(cells.size()));
    const int rows=static_cast<int>((cells.size()+4)/5);
    SDL_Surface* grid=SDL_CreateRGBSurfaceWithFormat(0,columns*192,rows*192,32,SDL_PIXELFORMAT_RGBA32);
    if(grid) {
        SDL_FillRect(grid,nullptr,0);SDL_SetSurfaceBlendMode(surface,SDL_BLENDMODE_NONE);
        for(std::size_t i=0;i<cells.size();++i) {
            SDL_Rect from{cells[i]%5*192,cells[i]/5*192,192,192};
            SDL_Rect to{static_cast<int>(i%5)*192,static_cast<int>(i/5)*192,192,192};
            SDL_BlitSurface(surface,&from,grid,&to);
        }
    }
    SDL_FreeSurface(surface);
    return packActorFrames(grid,columns,rows,atlas);
}

std::vector<Uint8> Renderer::buildTileCoverage(SDL_Surface* surface) {
    if(!surface)return {};
    SDL_Surface* rgba=surface->format->format==SDL_PIXELFORMAT_RGBA32?surface:
        SDL_ConvertSurfaceFormat(surface,SDL_PIXELFORMAT_RGBA32,0);
    if(!rgba)return {}; // Unknown coverage must never discard an image.
    const int columns=(rgba->w+23)/24,rows=(rgba->h+23)/24;
    std::vector<Uint8> coverage(static_cast<std::size_t>(columns*rows),0);
    if(SDL_LockSurface(rgba)!=0) {if(rgba!=surface)SDL_FreeSurface(rgba);return {};}
    for(int y=0;y<rgba->h;++y) {
        const auto* pixels=static_cast<const Uint8*>(rgba->pixels)+y*rgba->pitch;
        for(int x=0;x<rgba->w;++x)
            if(pixels[x*4+3])coverage[static_cast<std::size_t>((y/24)*columns+x/24)]=1;
    }
    SDL_UnlockSurface(rgba);if(rgba!=surface)SDL_FreeSurface(rgba);
    return coverage;
}

std::vector<SDL_Rect> Renderer::buildCharacterBounds(SDL_Surface* surface,bool single) {
    if(!surface)return {};
    SDL_Surface* rgba=surface->format->format==SDL_PIXELFORMAT_RGBA32?surface:
        SDL_ConvertSurfaceFormat(surface,SDL_PIXELFORMAT_RGBA32,0);
    if(!rgba)return {};
    const int columns=single?3:12,rows=single?4:8;
    const int fw=rgba->w/columns,fh=rgba->h/rows;
    if(fw<=0 || fh<=0 || SDL_LockSurface(rgba)!=0){if(rgba!=surface)SDL_FreeSurface(rgba);return {};}
    std::vector<SDL_Rect> bounds(static_cast<std::size_t>(columns*rows));
    for(int row=0;row<rows;++row)for(int col=0;col<columns;++col) {
        int left=fw,top=fh,right=-1,bottom=-1;
        for(int y=0;y<fh;++y) {
            const auto* pixels=static_cast<const Uint8*>(rgba->pixels)+(row*fh+y)*rgba->pitch+col*fw*4;
            for(int x=0;x<fw;++x)if(pixels[x*4+3]) {
                left=std::min(left,x);right=std::max(right,x);top=std::min(top,y);bottom=std::max(bottom,y);
            }
        }
        if(right>=left)bounds[static_cast<std::size_t>(row*columns+col)]={left,top,right-left+1,bottom-top+1};
    }
    SDL_UnlockSurface(rgba);if(rgba!=surface)SDL_FreeSurface(rgba);
    return bounds;
}

bool Renderer::transparentTileSource(const TextureEntry& entry,const SDL_Rect& source) {
    if(entry.tileCoverage.empty() || source.x<0 || source.y<0 || source.w<=0 || source.h<=0 ||
        source.x+source.w>entry.width || source.y+source.h>entry.height)return false;
    const int columns=(entry.width+23)/24;
    for(int y=source.y/24;y<=(source.y+source.h-1)/24;++y)
        for(int x=source.x/24;x<=(source.x+source.w-1)/24;++x)
            if(entry.tileCoverage[static_cast<std::size_t>(y*columns+x)])return false;
    return true;
}

struct Renderer::AssetLoader {
#if TERMINA_VITA && TERMINA_HAS_SDL_IMAGE
    struct Decoded {
        std::string key;
        SDL_Surface* surface = nullptr;
        bool collapse = false;
        SpriteAtlas actor;
        bool residentOnly=false;
        std::vector<Uint8> tileCoverage;
        std::vector<SDL_Rect> characterBounds;
        bc3::Image compressed;
    };
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<std::string> requests;
    std::deque<Decoded> decoded;
    std::unordered_set<std::string> outstanding;
    std::atomic<std::size_t> pending{0};
    Decoded upload;
    SDL_Texture* uploadTexture = nullptr;
    int uploadedRows = 0;
    bool uploadUsesActorSpare=false;
    bool stopping = false;
    std::map<std::string,std::vector<unsigned char>> residentImages;
    std::atomic<std::size_t> residentImageBytes{0},residentImageFailures{0};
    std::thread worker;

    AssetLoader() : worker([this] { run(); }) {}
    ~AssetLoader() {
        { std::lock_guard<std::mutex> lock(mutex); stopping = true; }
        wake.notify_all();
        worker.join();
        SDL_FreeSurface(upload.surface);
        SDL_DestroyTexture(uploadTexture);
        for (auto& entry : decoded) SDL_FreeSurface(entry.surface);
    }
    std::unordered_map<std::string,unsigned> requestCounts;
    void request(const std::string& key) {
        std::lock_guard<std::mutex> lock(mutex);
        if (outstanding.insert(key).second) {
            requests.push_back(key); ++pending; wake.notify_all();
            // A key loaded again and again keeps the loading screen up;
            // report it (std::cerr is not visible on Vita).
            const unsigned count=++requestCounts[key];
            if(count==3 || count==10 || count%100==0)
                writeStartupLog("[asset-rerequest] "+key+" count="+std::to_string(count));
        }
    }
    void run() {
        const auto thread = sceKernelGetThreadId();
        const int affinity = sceKernelChangeThreadCpuAffinityMask(thread, SCE_KERNEL_CPU_MASK_USER_2);
        writeStartupLog("PNG worker affinity=" + std::to_string(sceKernelGetThreadCpuAffinityMask(thread)) +
            " result=" + std::to_string(affinity));
        SDL_Surface* retainedActor=nullptr;std::string retainedActorPath;
        for (;;) {
            std::string key;
            {
                std::unique_lock<std::mutex> lock(mutex);
                if(requests.empty()) {SDL_FreeSurface(retainedActor);retainedActor=nullptr;retainedActorPath.clear();}
                wake.wait(lock, [this] { return stopping || (!requests.empty() && decoded.empty()); });
                if (stopping) {SDL_FreeSurface(retainedActor);return;}
                key = std::move(requests.front()); requests.pop_front();
            }
            if(key.compare(0,10,"@resident:")==0) {
                const std::string path=key.substr(10);
                if(!residentImages.count(path)) {
                    std::ifstream file(path,std::ios::binary|std::ios::ate);
                    const auto size=file.tellg();
                    if(size>0 && static_cast<std::uint64_t>(size)<=64u*1024u*1024u-residentImageBytes) {
                        std::vector<unsigned char> bytes(static_cast<std::size_t>(size));file.seekg(0);
                        if(file.read(reinterpret_cast<char*>(bytes.data()),static_cast<std::streamsize>(bytes.size()))) {
                            residentImageBytes+=bytes.size();residentImages.emplace(path,std::move(bytes));
                        } else {++residentImageFailures;writeStartupLog("[battle-image-failure] Could not retain "+path);}
                    } else {++residentImageFailures;writeStartupLog("[battle-image-failure] Invalid size or RAM budget exceeded: "+path);}
                }
                std::lock_guard<std::mutex> lock(mutex);
                decoded.push_back({key,nullptr,false,{},true,{},{},{}});continue;
            }
            auto image=bc3::load(key);
            if (image.w) {
                std::lock_guard<std::mutex> lock(mutex);
                decoded.emplace_back();
                decoded.back().key=key;
                decoded.back().compressed=std::move(image);
                continue;
            }
            const bool collapse = key.compare(0, 10, "@collapse:") == 0;
            const bool selected = key.compare(0, 10, "@selected:") == 0;
            const bool cursor = key.compare(0, 8, "@cursor:") == 0;
            const bool atlas = key.compare(0,14,"@battle-atlas:")==0;
            SDL_Rect selectedArea{};
            const auto separator = selected || cursor ? key.find(':', selected ? 10 : 8) : std::string::npos;
            if (selected && separator != std::string::npos)
                std::sscanf(key.substr(10, separator - 10).c_str(), "%d,%d,%d,%d", &selectedArea.x, &selectedArea.y, &selectedArea.w, &selectedArea.h);
            const bool selectedStrip=selected && selectedArea.w>0;
            if (cursor && separator != std::string::npos)
                std::sscanf(key.substr(8, separator - 8).c_str(), "%d,%d", &selectedArea.w, &selectedArea.h);
            const auto atlasSeparator=atlas?key.find(':',14):std::string::npos;
            const std::string path = atlas?key.substr(atlasSeparator+1):collapse ? key.substr(10) : (selected || cursor) && separator != std::string::npos ? key.substr(separator + 1) : key;
            SDL_Surface* original=nullptr;
            if(selected && selectedArea.w>0 && path.find("/sv_actors/")!=std::string::npos) {
                if(retainedActorPath!=path) {
                    SDL_FreeSurface(retainedActor);retainedActor=loadAssetSurface(path);retainedActorPath=path;
                }
                if(retainedActor) {
                    original=SDL_CreateRGBSurfaceWithFormat(0,selectedArea.w,selectedArea.h,32,SDL_PIXELFORMAT_RGBA32);
                    if(original) {SDL_SetSurfaceBlendMode(retainedActor,SDL_BLENDMODE_NONE);SDL_BlitSurface(retainedActor,&selectedArea,original,nullptr);}
                    selectedArea={};
                }
            } else {
                const auto resident=residentImages.find(path);
                original=resident==residentImages.end()?loadAssetSurface(path):
                    IMG_Load_RW(SDL_RWFromConstMem(resident->second.data(),static_cast<int>(resident->second.size())),1);
            }
            if (!original) std::cerr << "[Termina image] Could not decode " << path
                << ": " << IMG_GetError() << std::endl;
            SDL_Surface* surface = original && original->format->format == SDL_PIXELFORMAT_RGBA32
                ? original : original ? SDL_ConvertSurfaceFormat(original, SDL_PIXELFORMAT_RGBA32, 0) : nullptr;
            if (original && !surface) std::cerr << "[Termina image] Pixel conversion failed for " << path
                << ": " << SDL_GetError() << std::endl;
            if (original != surface) SDL_FreeSurface(original);
            SpriteAtlas actor;
            if(surface && atlas) {
                std::vector<int> cells;std::istringstream ids(key.substr(14,atlasSeparator-14));std::string value;
                while(std::getline(ids,value,',')) if(!value.empty()) cells.push_back(std::stoi(value));
                surface=Renderer::packAnimationCells(surface,cells,actor);
            }
            if (selected) surface = tintSelectedBattler(surface, selectedArea);
            if(path.find("/sv_actors/")!=std::string::npos && !cursor && !atlas && !collapse)
                surface=selectedStrip?Renderer::packActorFrames(surface,3,1,actor):Renderer::packBattleActorFrames(surface,actor);
            if (cursor) {
                const std::string skinName = fs::path(path).stem().string();
                SDL_Surface* pixels = composeWindowCursorArtwork(surface, selectedArea.w, selectedArea.h,
                    skinName == "Window - Copy (3)" || skinName == "Window2");
                SDL_FreeSurface(surface); surface = pixels;
            }
            if (surface && collapse) {
                for (int y = 0; y < surface->h; ++y) {
                    auto* row = static_cast<Uint8*>(surface->pixels) + y * surface->pitch;
                    for (int x = 0; x < surface->w; ++x) {
                        Uint8* pixel = row + x * 4;
                        pixel[0] = (pixel[0] * 127 + 255 * 128) / 255;
                        pixel[1] = (pixel[1] * 127 + 128 * 128) / 255;
                        pixel[2] = (pixel[2] * 127 + 128 * 128) / 255;
                    }
                }
            }
            auto coverage=path.find("/tilesets/")!=std::string::npos || path.find("\\tilesets\\")!=std::string::npos
                ? Renderer::buildTileCoverage(surface):std::vector<Uint8>{};
            const std::string filename=fs::path(path).filename().string();
            auto characterBounds=path.find("/characters/")!=std::string::npos || path.find("\\characters\\")!=std::string::npos
                ? Renderer::buildCharacterBounds(surface,!filename.empty() && filename.front()=='$'):std::vector<SDL_Rect>{};
            {
                std::lock_guard<std::mutex> lock(mutex);
                decoded.push_back({key,surface,collapse,std::move(actor),false,std::move(coverage),std::move(characterBounds),{}});
            }
        }
    }
#endif
};

void Renderer::retainBattleImage(const fs::path& path) {
    if(path.empty()) return;
    const std::string key=path.lexically_normal().string();
#if TERMINA_VITA
    if (bc3::lookup(key).w) {
        // The renderer caches compressed textures directly. Never preload
        // their logical PNG names into the separate battle PNG byte cache.
        battleResidentImages_.insert(key);
        return;
    }
    std::error_code error;
    if(!fs::is_regular_file(path,error) || error) {
        ++battleMissingOptionalImages_;
        writeStartupLog("[battle-image-missing] Optional variant not supplied: "+key);return;
    }
#endif
    if(!battleResidentImages_.insert(key).second) return;
#if TERMINA_VITA && TERMINA_HAS_SDL_IMAGE
    if(imageDecoderReady_) {
        if(!assetLoader_) assetLoader_=std::make_unique<AssetLoader>();
        assetLoader_->request("@resident:"+key);
    }
#endif
}

std::pair<std::size_t,std::size_t> Renderer::retainedBattleImageStatus() const {
#if TERMINA_VITA && TERMINA_HAS_SDL_IMAGE
    if(assetLoader_) return {assetLoader_->residentImageBytes.load(),assetLoader_->residentImageFailures.load()};
#endif
    return {};
}

void Renderer::reserveBattleActorSpare() {
    battleAssetPins_.insert(kBattleActorSpareKey);
    if(textureCache_.count(kBattleActorSpareKey)) return;
    TextureEntry entry;
    entry.texture=SDL_CreateTexture(renderer_,SDL_PIXELFORMAT_RGBA32,SDL_TEXTUREACCESS_STREAMING,kBattleActorTextureSide,kBattleActorTextureSide);
    entry.width=entry.height=kBattleActorTextureSide;
    entry.estimatedBytes=textureMemoryEstimate(entry.texture,entry.width,entry.height);
    entry.lastUsed=++textureUseSequence_;cachedTextureBytes_+=entry.estimatedBytes;
    if(entry.texture) SDL_SetTextureBlendMode(entry.texture,SDL_BLENDMODE_BLEND);
    textureCache_.emplace(kBattleActorSpareKey,entry);
}

SDL_Texture* Renderer::takeBattleActorSpare(const std::string& key,int width,int height) {
    waitingForActorSpare_=false;
    const auto replacement=battleActorReplacements_.find(key);
    if(replacement==battleActorReplacements_.end()) return nullptr;
    const auto old=textureCache_.find(replacement->second),spare=textureCache_.find(kBattleActorSpareKey);
    if(old==textureCache_.end() || !old->second.texture || spare==textureCache_.end() || !spare->second.texture) return nullptr;
    const std::string prefix="@selected:-1,0,0,0:";
    const bool selected=replacement->second.compare(0,prefix.size(),prefix)==0;
    const std::string base=selected?replacement->second.substr(prefix.size()):replacement->second;
    const auto users=std::count(battleActorLastKeys_.begin(),battleActorLastKeys_.end(),base);
    if(users>(selected?0:1)) return nullptr; // Another actor still uses the old image.
    int w=0,h=0;SDL_QueryTexture(spare->second.texture,nullptr,nullptr,&w,&h);
    if(w<width || h<height) return nullptr;
    if(cursorDrawSerial_<battleActorSpareReadyDraw_) {waitingForActorSpare_=true;return nullptr;}
    SDL_Texture* texture=spare->second.texture;
    cachedTextureBytes_-=std::min(cachedTextureBytes_,spare->second.estimatedBytes);
    spare->second.texture=nullptr;spare->second.estimatedBytes=0;
    return texture;
}

void Renderer::recycleBattleActorTexture(const std::string& key) {
    const auto replacement=battleActorReplacements_.find(key);
    if(replacement==battleActorReplacements_.end()) return;
    const std::string oldKey=replacement->second;
    const auto old=textureCache_.find(oldKey);
    if(old==textureCache_.end() || !old->second.texture) return;
    TextureEntry entry=old->second;entry.lastUsed=++textureUseSequence_;
    cachedTextureBytes_-=std::min(cachedTextureBytes_,entry.estimatedBytes);
    textureCache_.erase(old);actorAtlases_.erase(oldKey);battleAssetPins_.erase(oldKey);
    textureCache_[kBattleActorSpareKey]=entry;cachedTextureBytes_+=entry.estimatedBytes;
    for(auto& previous:battleActorLastKeys_) if(previous==oldKey) previous=key;
    for(auto& pending:battleActorReplacements_) if(pending.second==oldKey) pending.second=key;
    battleActorReplacements_.erase(key);
    // Let queued GPU frames finish before this former visible image is written.
    battleActorSpareReadyDraw_=cursorDrawSerial_+3;
}

bool Renderer::loadingAssets() const {
    if (pauseLoadPhase_ != PauseLoadPhase::None && pauseLoadPhase_ != PauseLoadPhase::Ready) return true;
    if(menuStreaming_)return false;
#if TERMINA_VITA && TERMINA_HAS_SDL_IMAGE
    if(battleAssetSession_) return battlePreparing_;
    return deferredTextThisFrame_ || assetUploadFrame_ || (assetLoader_ && assetLoader_->pending.load() != 0) ||
        (menuSnapshotNeededThisFrame_ && (menuSnapshotCapturePending_ || menuSnapshotWork_.valid() || menuSnapshotPixels_));
#else
    return false;
#endif
}

void Renderer::logLoadingState(const char* where) {
#if TERMINA_VITA && TERMINA_HAS_SDL_IMAGE
    // A loading screen that never clears is otherwise silent on Vita.
    static Uint32 last=0;
    if(SDL_GetTicks()-last<5000) return;
    last=SDL_GetTicks();
    std::string state=std::string("[loading-state] ")+where+
        " pending="+std::to_string(assetLoader_?assetLoader_->pending.load():0)+
        " deferredText="+std::to_string(deferredTextThisFrame_)+
        " uploadFrame="+std::to_string(assetUploadFrame_)+
        " battleSession="+std::to_string(battleAssetSession_)+" battlePreparing="+std::to_string(battlePreparing_)+
        " menuSnapshot="+std::to_string(menuSnapshotNeededThisFrame_);
    if(assetLoader_) {
        std::lock_guard<std::mutex> lock(assetLoader_->mutex);
        state+=" requests="+std::to_string(assetLoader_->requests.size())+
            " decoded="+std::to_string(assetLoader_->decoded.size())+
            " upload="+assetLoader_->upload.key+" outstanding:";
        int shown=0;
        for(const auto& key:assetLoader_->outstanding){ if(shown++==6) break; state+=" "+key; }
    }
    writeStartupLog(state);
#else
    (void)where;
#endif
}

bool Renderer::imageLoadsPending() const {
#if TERMINA_VITA && TERMINA_HAS_SDL_IMAGE
    return assetLoader_ && assetLoader_->pending.load()!=0;
#else
    return false;
#endif
}

void Renderer::pumpAssetUploads() {
#if TERMINA_VITA && TERMINA_HAS_SDL_IMAGE
    if (!assetLoader_) return;
    auto& decoded = assetLoader_->upload;
    if (decoded.key.empty()) {
        std::lock_guard<std::mutex> lock(assetLoader_->mutex);
        if (assetLoader_->decoded.empty()) return;
        decoded = std::move(assetLoader_->decoded.front());
        assetLoader_->decoded.pop_front();
        assetLoader_->uploadedRows = 0;
        assetLoader_->uploadUsesActorSpare=false;
        assetLoader_->wake.notify_all();
    }
    TextureEntry entry;
    const bool alreadyCached = textureCache_.find(decoded.key) != textureCache_.end();
    if (!alreadyCached && decoded.compressed.w) {
        entry.width=decoded.compressed.w;
        entry.height=decoded.compressed.h;
        reserveTextureBytes(decoded.compressed.bytes());
        // A projected tileset mesh uses a single continuous UV space.
        if (decoded.compressed.pieces.size()==1 || decoded.key.find("/tilesets/")==std::string::npos)
            entry.texture=bc3::upload(renderer_,decoded.compressed);
        if (!entry.texture) decoded.surface=bc3::surface(decoded.compressed);
        decoded.compressed={};
        if (!entry.texture && !decoded.surface) {
            entry.retryableFailure=true;
            entry.retryAfter=SDL_GetTicks()+1000;
            writeStartupLog("[asset-failure] BC3 upload and fallback failed: "+decoded.key);
        }
    }
    if (!alreadyCached && !decoded.compressed.w && !decoded.surface && !decoded.residentOnly && !entry.texture)
        writeStartupLog("[asset-failure] could not decode: "+decoded.key);
    if (decoded.surface) {
        entry.width = decoded.surface->w; entry.height = decoded.surface->h;
        const Uint64 uploadStart = SDL_GetPerformanceCounter();
        if (!alreadyCached && !assetLoader_->uploadTexture && assetLoader_->uploadedRows == 0) {
            const bool actor=decoded.actor.frames.size()==54 && decoded.key.find("/sv_actors/")!=std::string::npos;
            if(actor && battleAssetSession_ && !battlePreparing_) {
                assetLoader_->uploadTexture=takeBattleActorSpare(decoded.key,entry.width,entry.height);
                if(waitingForActorSpare_) return;
                assetLoader_->uploadUsesActorSpare=assetLoader_->uploadTexture!=nullptr;
            }
            if(!assetLoader_->uploadTexture) {
                const bool fixed=actor && entry.width<=kBattleActorTextureSide && entry.height<=kBattleActorTextureSide;
                const int width=fixed?kBattleActorTextureSide:entry.width;
                const int height=fixed?kBattleActorTextureSide:entry.height;
                prepareTextureAllocation(width,height);
                assetLoader_->uploadTexture = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_RGBA32,
                    SDL_TEXTUREACCESS_STREAMING,width,height);
                if(!assetLoader_->uploadTexture) {
                    trimTextureCache(0);
                    assetLoader_->uploadTexture = SDL_CreateTexture(renderer_,SDL_PIXELFORMAT_RGBA32,
                        SDL_TEXTUREACCESS_STREAMING,width,height);
                }
            }
            if (!assetLoader_->uploadTexture) {
                std::cerr << "[Termina image] Texture allocation failed: " << SDL_GetError() << '\n';
                writeStartupLog("[asset-failure] texture allocation failed: "+decoded.key+" "+
                    std::to_string(entry.width)+"x"+std::to_string(entry.height)+": "+SDL_GetError());
                entry.retryableFailure=true;
                entry.retryAfter=SDL_GetTicks()+1000;
                assetLoader_->uploadedRows = entry.height;
            }
        }
        if (!alreadyCached && assetLoader_->uploadTexture) {
            void* destinationPixels = nullptr;
            int destinationPitch = 0;
            if (SDL_LockTexture(assetLoader_->uploadTexture, nullptr,
                    &destinationPixels, &destinationPitch) != 0) {
                std::cerr << "[Termina image] Texture lock failed: " << SDL_GetError() << '\n';
                SDL_DestroyTexture(assetLoader_->uploadTexture);
                assetLoader_->uploadTexture = nullptr;
                entry.retryableFailure=true;
                entry.retryAfter=SDL_GetTicks()+1000;
                assetLoader_->uploadedRows = entry.height;
            }
            while (assetLoader_->uploadedRows < entry.height) {
                const auto* pixels = static_cast<Uint8*>(decoded.surface->pixels) +
                    assetLoader_->uploadedRows * decoded.surface->pitch;
                auto* destination = static_cast<Uint8*>(destinationPixels) +
                    assetLoader_->uploadedRows * destinationPitch;
                std::memcpy(destination, pixels, static_cast<std::size_t>(entry.width) * 4);
                ++assetLoader_->uploadedRows;
                if (assetLoader_->uploadedRows < entry.height &&
                    static_cast<double>(SDL_GetPerformanceCounter() - uploadStart) *
                        1000.0 / SDL_GetPerformanceFrequency() >= 2.0) break;
            }
            if (assetLoader_->uploadTexture) SDL_UnlockTexture(assetLoader_->uploadTexture);
            if (assetLoader_->uploadedRows < entry.height) return;
            entry.texture = assetLoader_->uploadTexture;
            assetLoader_->uploadTexture = nullptr;
        }
        entry.tileCoverage=std::move(decoded.tileCoverage);
        entry.characterBounds=std::move(decoded.characterBounds);
        if (decoded.key == windowSkinPathCache_.lexically_normal().string()) {
            SDL_FreeSurface(windowSkinCpuSurface_);
            windowSkinCpuSurface_ = decoded.surface;
            windowSkinCpuKey_ = decoded.key;
        } else SDL_FreeSurface(decoded.surface);
        const double uploadMs = static_cast<double>(SDL_GetPerformanceCounter() - uploadStart) *
            1000.0 / SDL_GetPerformanceFrequency();
        if (uploadMs >= 4.0) std::cout << "[asset-upload] " << fs::path(decoded.key).filename().string()
            << " " << entry.width << "x" << entry.height << " ms=" << uploadMs << std::endl;
        if (entry.texture) SDL_SetTextureBlendMode(entry.texture,
            decoded.collapse ? SDL_BLENDMODE_ADD : SDL_BLENDMODE_BLEND);
        if(!decoded.actor.frames.empty()) actorAtlases_[decoded.key]=std::move(decoded.actor);
    }
    entry.estimatedBytes = textureMemoryEstimate(entry.texture, entry.width, entry.height);
    entry.lastUsed = ++textureUseSequence_;
    if (!alreadyCached && !decoded.residentOnly) {
        if(assetLoader_->uploadUsesActorSpare && entry.texture) recycleBattleActorTexture(decoded.key);
        cachedTextureBytes_ += entry.estimatedBytes;
        textureCache_.emplace(decoded.key, entry);
    }
    if (cachedTextureBytes_ > kTextureCacheBudgetBytes)
        trimTextureCache(kTextureCacheBudgetBytes);
    {
        std::lock_guard<std::mutex> lock(assetLoader_->mutex);
        assetLoader_->outstanding.erase(decoded.key);
        --assetLoader_->pending;
    }
    decoded = AssetLoader::Decoded{};
    assetLoader_->uploadedRows = 0;
#endif
}

Renderer::Renderer() = default;
Renderer::~Renderer() {
    overdraw_.reset();
    clearMenuSnapshot();
    assetLoader_.reset();
    SDL_FreeSurface(windowSkinCpuSurface_);
    for (auto& entry : pendingTextRuns_) SDL_FreeSurface(entry.second.surface);
    for (auto& item : glyphCache_) {
        if (item.second.texture) SDL_DestroyTexture(item.second.texture);
        if (item.second.outlineTexture)
            SDL_DestroyTexture(item.second.outlineTexture);
    }
    for (auto& item : textureCache_) if (item.second.texture) SDL_DestroyTexture(item.second.texture);
    if (tonedWindowBackTexture_) SDL_DestroyTexture(tonedWindowBackTexture_);
    if (lightingMaskTexture_) SDL_DestroyTexture(lightingMaskTexture_);
    if (lightingGpuMaskTexture_) SDL_DestroyTexture(lightingGpuMaskTexture_);
    for(auto* mask:lightingGpuMasks_)
        if(mask && mask!=lightingGpuMaskTexture_)SDL_DestroyTexture(mask);
    if (lightingGpuRadialTexture_) SDL_DestroyTexture(lightingGpuRadialTexture_);
    if (lightingColorFallbackTexture_) SDL_DestroyTexture(lightingColorFallbackTexture_);
    for (auto* texture : lightingAlignedMasks_) if (texture) SDL_DestroyTexture(texture);
    if (lightingWorldMaskTexture_)
        SDL_DestroyTexture(lightingWorldMaskTexture_);
    if (visibilityRangeTexture_) SDL_DestroyTexture(visibilityRangeTexture_);
    if (pictureToneTexture_) SDL_DestroyTexture(pictureToneTexture_);
    for (auto* target : sceneFilterTargets_) if (target) SDL_DestroyTexture(target);
    if (screenZoomTexture_) SDL_DestroyTexture(screenZoomTexture_);
    textureCache_.clear();
#if TERMINA_HAS_FREETYPE
    if (gameFont_) FT_Done_Face(gameFont_);
    if (nameEditFont_) FT_Done_Face(nameEditFont_);
    if (fontLibrary_) FT_Done_FreeType(fontLibrary_);
#endif
    if (renderer_) SDL_DestroyRenderer(renderer_);
    if (window_) SDL_DestroyWindow(window_);
#if TERMINA_HAS_SDL_IMAGE
    if (imageDecoderReady_) IMG_Quit();
#endif
    // SDL_Quit tears down every renderer/window in the process. Release only
    // this instance's reference so a second live Renderer remains usable.
    if (initializedSdlSubsystems_) SDL_QuitSubSystem(initializedSdlSubsystems_);
}

bool Renderer::initialize(bool fullscreen) {
#if defined(SDL_MAIN_HANDLED)
    SDL_SetMainReady();
#endif
#if defined(_WIN32)
    // Legacy DirectInput can block device enumeration for a minute even with
    // no gamepad attached. Keep XInput/HIDAPI/WGI available, and allow legacy
    // devices to opt back in with SDL_DIRECTINPUT_ENABLED=1.
    SDL_SetHintWithPriority(SDL_HINT_DIRECTINPUT_ENABLED, "0", SDL_HINT_DEFAULT);
#endif
    writeStartupLog("Renderer::initialize: calling SDL_Init.");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) != 0) {
        writeStartupLog(std::string("Renderer::initialize: SDL_Init failed: ") + SDL_GetError());
        std::cerr << "SDL_Init failed: " << SDL_GetError() << '\n'; return false;
    }
    initializedSdlSubsystems_ = SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER;
    writeStartupLog("Renderer::initialize: SDL initialized; initializing PNG decoder.");
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "0");
#if TERMINA_HAS_SDL_IMAGE
    imageDecoderReady_ = (IMG_Init(IMG_INIT_PNG) & IMG_INIT_PNG) != 0;
    if (!imageDecoderReady_) std::cerr << "SDL_image PNG decoder unavailable: " << IMG_GetError() << '\n';
#else
    std::cerr << "Built without SDL2_image; using diagnostic placeholder graphics. Install SDL2_image and rebuild to load PNG assets.\n";
#endif
    Uint32 flags = 0;
    if (!kVitaBuild && fullscreen) flags = SDL_WINDOW_FULLSCREEN_DESKTOP;
    writeStartupLog("Renderer::initialize: creating SDL window.");
    window_ = SDL_CreateWindow("funger2vita", SDL_WINDOWPOS_CENTERED,
        SDL_WINDOWPOS_CENTERED, TERMINA_WINDOW_WIDTH, TERMINA_WINDOW_HEIGHT, flags);
    if (!window_) {
        writeStartupLog(std::string("Renderer::initialize: SDL_CreateWindow failed: ") + SDL_GetError());
        std::cerr << "SDL_CreateWindow failed: " << SDL_GetError() << '\n'; return false;
    }
    writeStartupLog("Renderer::initialize: SDL window created; creating renderer.");
    renderer_ = SDL_CreateRenderer(window_, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!renderer_) renderer_ = SDL_CreateRenderer(window_, -1, SDL_RENDERER_SOFTWARE);
    if (!renderer_) {
        writeStartupLog(std::string("Renderer::initialize: SDL_CreateRenderer failed: ") + SDL_GetError());
        std::cerr << "SDL_CreateRenderer failed: " << SDL_GetError() << '\n'; return false;
    }
    writeStartupLog("Renderer::initialize: SDL renderer created; configuring logical canvas.");
    SDL_RendererInfo rendererInfo{};
    if (SDL_GetRendererInfo(renderer_, &rendererInfo) == 0) {
        rendererBackend_ = rendererInfo.name ? rendererInfo.name : "unknown";
        rendererAccelerated_ =
            (rendererInfo.flags & SDL_RENDERER_ACCELERATED) != 0;
        presentationVSync_ =
            (rendererInfo.flags & SDL_RENDERER_PRESENTVSYNC) != 0;
        rendererCpuCount_ = std::max(1, SDL_GetCPUCount());
        std::cerr << "[Termina renderer] SDL backend: "
                  << rendererBackend_
                  << (rendererAccelerated_ ? " (accelerated)" : " (software)")
                  << (presentationVSync_ ? ", vsync" : "")
                  << ", SDL CPUs: " << rendererCpuCount_
                  << ".\n";
    }
    if (SDL_RenderSetLogicalSize(renderer_, kLogicalWidth, kLogicalHeight) != 0) {
        std::cerr << "SDL_RenderSetLogicalSize failed: " << SDL_GetError() << '\n';
        return false;
    }
    int outputWidth = 0;
    int outputHeight = 0;
    int windowWidth = 0;
    int windowHeight = 0;
    SDL_GetRendererOutputSize(renderer_, &outputWidth, &outputHeight);
    SDL_GetWindowSize(window_, &windowWidth, &windowHeight);
    std::cerr << "[Termina renderer] Logical canvas: " << kLogicalWidth << 'x'
              << kLogicalHeight << "; window: " << windowWidth << 'x'
              << windowHeight << "; renderer output: " << outputWidth << 'x'
              << outputHeight << ".\n";
    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
    writeStartupLog("Renderer::initialize: renderer ready.");
    return true;
}

void Renderer::loadGameFont(const Game& game) {
    const fs::path gameFontPath = game.root() / "fonts" / "Cardo-Regular.ttf";
    const fs::path nameEditFontPath =
        game.root() / "fonts" / "mplus-1m-regular.ttf";
    if (gameFontPath == gameFontPath_ &&
        nameEditFontPath == nameEditFontPath_) return;
    gameFontPath_ = gameFontPath;
    nameEditFontPath_ = nameEditFontPath;
    for (auto& item : glyphCache_) {
        if (item.second.texture) SDL_DestroyTexture(item.second.texture);
        if (item.second.outlineTexture)
            SDL_DestroyTexture(item.second.outlineTexture);
        cachedTextureBytes_ -= std::min(cachedTextureBytes_, item.second.estimatedBytes);
    }
    glyphCache_.clear();
    glyphAdvanceCache_.clear();
    textGlyphCache_.clear();
    textWidthCache_.clear();
#if TERMINA_HAS_FREETYPE
    if (gameFont_) {
        FT_Done_Face(gameFont_);
        gameFont_ = nullptr;
    }
    if (nameEditFont_) {
        FT_Done_Face(nameEditFont_);
        nameEditFont_ = nullptr;
    }
    if (!fontLibrary_) {
        const FT_Error error = FT_Init_FreeType(&fontLibrary_);
        if (error) {
            std::cerr << "[Termina text] FreeType initialization failed (" << error
                      << "); using the built-in bitmap fallback.\n";
            fontLibrary_ = nullptr;
            return;
        }
    }
    const auto loadFace = [this](const fs::path& path, FT_Face* face,
                                 const char* label) {
        if (!fs::exists(path)) {
            std::cerr << "[Termina text] " << label << " not found at " << path
                      << "; using the built-in bitmap fallback.\n";
            return;
        }
        auto& bytes = face == &nameEditFont_ ? nameEditFontBytes_ : gameFontBytes_;
        std::ifstream input(path, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
        const FT_Error error = bytes.empty() ? FT_Err_Cannot_Open_Resource :
            FT_New_Memory_Face(fontLibrary_, bytes.data(), static_cast<FT_Long>(bytes.size()), 0, face);
        if (error)
            std::cerr << "[Termina text] Could not load " << label << ' '
                      << path << " (FreeType error " << error
                      << "); using the built-in bitmap fallback.\n";
    };
    loadFace(gameFontPath, &gameFont_, "GameFont");
    loadFace(nameEditFontPath, &nameEditFont_, "TextFix name-entry font");
#else
    std::cerr << "[Termina text] Built without FreeType; using the built-in bitmap fallback.\n";
#endif
}

SDL_Texture* Renderer::textureFor(const fs::path& path) {
    TextureEntry* entry = textureEntryFor(path);
    return entry ? entry->texture : nullptr;
}

SDL_Surface* Renderer::loadWindowSkinSurface(const fs::path& path) {
#if TERMINA_HAS_SDL_IMAGE
    const std::string key = path.lexically_normal().string();
    if (windowSkinCpuKey_ != key) {
        SDL_FreeSurface(windowSkinCpuSurface_);
        windowSkinCpuSurface_ = nullptr;
        windowSkinCpuKey_ = key;
    }
    if (!windowSkinCpuSurface_) {
#if TERMINA_VITA
        if (asyncAssetsEnabled_) {
            if (!assetLoader_) assetLoader_ = std::make_unique<AssetLoader>();
            assetLoader_->request(key);
            return nullptr;
        }
#endif
        SDL_Surface* loaded = loadAssetSurface(path.string());
        if (loaded) {
            windowSkinCpuSurface_ = SDL_ConvertSurfaceFormat(loaded, SDL_PIXELFORMAT_RGBA32, 0);
            SDL_FreeSurface(loaded);
        }
    }
    return windowSkinCpuSurface_ ? SDL_ConvertSurfaceFormat(windowSkinCpuSurface_, SDL_PIXELFORMAT_RGBA32, 0) : nullptr;
#else
    (void)path;
    return nullptr;
#endif
}

bool Renderer::queueCursorTexture(const std::string& key) {
#if TERMINA_VITA && TERMINA_HAS_SDL_IMAGE
    if (asyncAssetsEnabled_) {
        if (!assetLoader_) assetLoader_ = std::make_unique<AssetLoader>();
        assetLoader_->request(key); return true;
    }
#else
    (void)key;
#endif
    return false;
}

SDL_Texture* Renderer::selectedBattlerTexture(const fs::path& path, const SDL_Rect& area) {
    const std::string key = "@selected:" + std::to_string(area.x) + "," + std::to_string(area.y) + "," +
        std::to_string(area.w) + "," + std::to_string(area.h) + ":" + path.lexically_normal().string();
    if(battleAssetSession_) battleAssetPins_.insert(key);
    const auto found = textureCache_.find(key);
    if (found != textureCache_.end()) { found->second.lastUsed = ++textureUseSequence_; return found->second.texture; }
#if TERMINA_VITA && TERMINA_HAS_SDL_IMAGE
    if (asyncAssetsEnabled_) {
        if (!assetLoader_) assetLoader_ = std::make_unique<AssetLoader>();
        assetLoader_->request(key); return nullptr;
    }
#endif
#if TERMINA_HAS_SDL_IMAGE
    SDL_Surface* original = loadAssetSurface(path.string());
    if (!original) return nullptr;
    SDL_Surface* pixels = original->format->format == SDL_PIXELFORMAT_RGBA32 ? original :
        SDL_ConvertSurfaceFormat(original, SDL_PIXELFORMAT_RGBA32, 0);
    if (pixels != original) SDL_FreeSurface(original);
    pixels = tintSelectedBattler(pixels, area);
    if (!pixels) return nullptr;
    SpriteAtlas actor;
    const bool packedActor=area.w==0 && path.generic_string().find("/sv_actors/")!=std::string::npos;
    if(packedActor) pixels=packBattleActorFrames(pixels,actor);
    if(!pixels) return nullptr;
    TextureEntry entry;
    entry.width = pixels->w; entry.height = pixels->h;
    entry.texture = SDL_CreateTextureFromSurface(renderer_, pixels); SDL_FreeSurface(pixels);
    if (!entry.texture) return nullptr;
    SDL_SetTextureBlendMode(entry.texture, SDL_BLENDMODE_BLEND);
    entry.estimatedBytes = textureMemoryEstimate(entry.texture, entry.width, entry.height);
    entry.lastUsed = ++textureUseSequence_; cachedTextureBytes_ += entry.estimatedBytes;
    textureCache_.emplace(key, entry);
    if(packedActor) actorAtlases_[key]=std::move(actor);
    return entry.texture;
#else
    return nullptr;
#endif
}

void Renderer::drawSpriteFlash(const fs::path& path,const SDL_Rect* source,const SDL_Rect& destination,SDL_Color color,int opacity) {
    if(!color.a || opacity<=0 || destination.w<=0 || destination.h<=0)return;
    // A cached white silhouette retains every source alpha value. Base RGB is
    // reduced by (1-flash) before drawing; additive silhouette color then gives
    // MV's blend-color result WITHOUT increasing coverage at translucent edges.
    auto* mask=selectedBattlerTexture(path,SDL_Rect{-1,0,0,0});
    if(!mask)return;
    SDL_SetTextureColorMod(mask,color.r,color.g,color.b);
    SDL_SetTextureAlphaMod(mask,static_cast<Uint8>(int(color.a)*std::clamp(opacity,0,255)/255));
    SDL_SetTextureBlendMode(mask,SDL_BLENDMODE_ADD);
    SDL_RenderCopy(renderer_,mask,source,&destination);
    SDL_SetTextureColorMod(mask,255,255,255);SDL_SetTextureAlphaMod(mask,255);
    SDL_SetTextureBlendMode(mask,SDL_BLENDMODE_BLEND);
}

SDL_Texture* Renderer::collapseTextureFor(const fs::path& path) {
    const std::string key = "@collapse:" + path.lexically_normal().string();
    if(battleAssetSession_) battleAssetPins_.insert(key);
    const auto found = textureCache_.find(key);
    if (found != textureCache_.end()) {
        found->second.lastUsed = ++textureUseSequence_;
        return found->second.texture;
    }
#if TERMINA_VITA && TERMINA_HAS_SDL_IMAGE
    if (asyncAssetsEnabled_) {
        if (!assetLoader_) assetLoader_ = std::make_unique<AssetLoader>();
        assetLoader_->request(key);
        return nullptr;
    }
#endif
#if TERMINA_HAS_SDL_IMAGE
    SDL_Surface* original = loadAssetSurface(path.string());
    if (!original) return nullptr;
    SDL_Surface* surface = SDL_ConvertSurfaceFormat(original, SDL_PIXELFORMAT_RGBA32, 0);
    SDL_FreeSurface(original);
    if (!surface) return nullptr;
    // Sprite_Enemy.updateCollapse: setBlendColor([255,128,128,128]).
    for (int y = 0; y < surface->h; ++y) {
        auto* row = static_cast<Uint8*>(surface->pixels) + y * surface->pitch;
        for (int x = 0; x < surface->w; ++x) {
            Uint8* pixel = row + x * 4;
            pixel[0] = (pixel[0] * 127 + 255 * 128) / 255;
            pixel[1] = (pixel[1] * 127 + 128 * 128) / 255;
            pixel[2] = (pixel[2] * 127 + 128 * 128) / 255;
        }
    }
    TextureEntry entry;
    entry.width = surface->w; entry.height = surface->h;
    entry.texture = SDL_CreateTextureFromSurface(renderer_, surface);
    SDL_FreeSurface(surface);
    if (!entry.texture) return nullptr;
    SDL_SetTextureBlendMode(entry.texture, SDL_BLENDMODE_ADD);
    entry.estimatedBytes = textureMemoryEstimate(entry.texture, entry.width, entry.height);
    entry.lastUsed = ++textureUseSequence_;
    cachedTextureBytes_ += entry.estimatedBytes;
    textureCache_.emplace(key, entry);
    return entry.texture;
#else
    return nullptr;
#endif
}

Renderer::TextureEntry* Renderer::textureEntryFor(const fs::path& path) {
    if (path.empty()) return nullptr;
    return textureEntryForKey(path.lexically_normal().string());
}

Renderer::TextureEntry* Renderer::textureEntryForKey(const std::string& key) {
#if TERMINA_HAS_SDL_IMAGE
    if (!imageDecoderReady_ || key.empty()) return nullptr;
    if(battleAssetSession_) battleAssetPins_.insert(key);
    auto it = textureCache_.find(key);
    if (it != textureCache_.end() && !it->second.texture && it->second.retryableFailure &&
        static_cast<Sint32>(SDL_GetTicks() - it->second.retryAfter) >= 0) {
        textureCache_.erase(it);
        it = textureCache_.end();
    }
    if (it != textureCache_.end()) {
        it->second.lastUsed = ++textureUseSequence_;
        return &it->second;
    }
#if TERMINA_VITA
    if (asyncAssetsEnabled_) {
        if (!assetLoader_) assetLoader_ = std::make_unique<AssetLoader>();
        if(battleAssetSession_) {
            battleAssetPins_.insert(key);
            if(!battlePreparing_ && !battleResidentImages_.count(key)) {
                writeStartupLog("[battle-asset-miss] "+key);std::cerr<<"[battle-asset-miss] "<<key<<'\n';
            }
        }
        assetLoader_->request(key);
        return nullptr;
    }
#endif
    TextureEntry entry;
    const Uint64 loadStarted = SDL_GetPerformanceCounter();
    const SDL_Point size = imageSizeForKey(key);
    SDL_Surface* surface=nullptr;
    bool indexed=false;
#if TERMINA_VITA
    auto compressed=bc3::load(key);
    indexed=compressed.w!=0;
    if (indexed) {
        entry.width=compressed.w; entry.height=compressed.h;
        reserveTextureBytes(compressed.bytes());
        if (compressed.pieces.size()==1 || key.find("/tilesets/")==std::string::npos)
            entry.texture=bc3::upload(renderer_,compressed);
        if (!entry.texture) surface=bc3::surface(compressed);
        entry.retryableFailure=!entry.texture && !surface;
    }
#endif
    if (!entry.texture) prepareTextureAllocation(size.x, size.y);
    if (!indexed) surface=IMG_Load(key.c_str());
    if (!indexed && !surface && std::string(IMG_GetError()).find("memory") != std::string::npos) {
        // Decoding needs CPU memory too; release unused cache entries first.
        trimTextureCache(0);
        surface = IMG_Load(key.c_str());
        entry.retryableFailure = !surface;
    }
    if (surface) {
        entry.width = surface->w; entry.height = surface->h;
        imageSizes_[key] = SDL_Point{entry.width,entry.height};
        if(key.find("/tilesets/")!=std::string::npos || key.find("\\tilesets\\")!=std::string::npos)
            entry.tileCoverage=buildTileCoverage(surface);
        if(key.find("/characters/")!=std::string::npos || key.find("\\characters\\")!=std::string::npos) {
            const std::string filename=fs::path(key).filename().string();
            entry.characterBounds=buildCharacterBounds(surface,!filename.empty() && filename.front()=='$');
        }
        entry.texture = createTextureFromSurface(surface);
        entry.retryableFailure = !entry.texture;
        SDL_FreeSurface(surface);
    }
    if (!entry.texture) {
        entry.retryAfter = SDL_GetTicks() + 1000;
        std::cerr << "[Termina image] Could not load " << key << ": " << IMG_GetError() << '\n';
    }
    entry.estimatedBytes = textureMemoryEstimate(entry.texture, entry.width, entry.height);
    entry.lastUsed = ++textureUseSequence_;
    cachedTextureBytes_ += entry.estimatedBytes;
    textureCache_.emplace(key, entry);
    const double loadMs = static_cast<double>(SDL_GetPerformanceCounter() - loadStarted) *
        1000.0 / SDL_GetPerformanceFrequency();
    if (loadMs >= 20.0)
        writeStartupLog("[texture-load] ms=" + std::to_string(loadMs) + " key=" + key);
    it = textureCache_.find(key);
    return it == textureCache_.end() ? nullptr : &it->second;
#else
    (void)key;
    return nullptr;
#endif
}

Renderer::TextureEntry* Renderer::tilesetTextureEntry(const Game& game,
                                                       std::size_t slot) {
    if(slot>=tilesetAssetKeys_.size())return nullptr;
    if(frameTilesetEntriesActive_ && frameTilesetResolved_[slot]) {
        auto* entry=frameTilesetEntries_[slot];
        if(entry)entry->lastUsed=++textureUseSequence_;
        return entry;
    }
    if (tilesetAssetCacheRoot_ != game.assetRoot() ||
        tilesetDataCacheRoot_ != game.root() ||
        tilesetAssetCacheId_ != game.map().tilesetId) {
        tilesetAssetCacheRoot_ = game.assetRoot();
        tilesetDataCacheRoot_ = game.root();
        tilesetAssetCacheId_ = game.map().tilesetId;
        tilesetAssetKeys_.fill(std::string{});
        tilesetAssetPathResolved_.fill(false);
    }
    if (slot >= tilesetAssetKeys_.size()) return nullptr;
    if (!tilesetAssetPathResolved_[slot]) {
        const fs::path path = game.tilesetAssetPath(slot);
        tilesetAssetKeys_[slot] = path.lexically_normal().string();
        tilesetAssetPathResolved_[slot] = true;
    }
    auto* entry=textureEntryForKey(tilesetAssetKeys_[slot]);
    if(frameTilesetEntriesActive_) {
        frameTilesetResolved_[slot]=true;frameTilesetEntries_[slot]=entry;
    }
    return entry;
}

const fs::path& Renderer::characterAssetPath(const Game& game, const std::string& name) {
    if (characterAssetCacheRoot_ != game.assetRoot() ||
        characterDataCacheRoot_ != game.root()) {
        characterAssetCacheRoot_ = game.assetRoot();
        characterDataCacheRoot_ = game.root();
        characterAssetPaths_.clear();
        characterFrameSizes_.clear();
    }
    auto it = characterAssetPaths_.find(name);
    if (it == characterAssetPaths_.end()) {
        it = characterAssetPaths_.emplace(
            name, game.resolveAsset("characters", name)).first;
    }
    return it->second;
}

Renderer::TextureEntry* Renderer::characterTextureEntry(
    const Game& game, const std::string& name) {
    if (name.empty()) return nullptr;
    if(frameCharacterEntriesActive_) {
        const auto cached=frameCharacterEntries_.find(name);
        if(cached!=frameCharacterEntries_.end())return cached->second;
    }
    const fs::path& path = characterAssetPath(game,name);
    TextureEntry* entry = textureEntryFor(path);
    if(frameCharacterEntriesActive_)frameCharacterEntries_.emplace(name,entry);
    return entry;
}

SDL_Point Renderer::imageSizeForKey(const std::string& key) {
    const auto found = imageSizes_.find(key);
    if(found != imageSizes_.end()) return found->second;
    SDL_Point size{0,0};
#if TERMINA_VITA
    const auto layout=bc3::lookup(key);
    if (layout.w) {
        size={layout.w,layout.h};
        imageSizes_.emplace(key,size);
        return size;
    }
#endif
    std::ifstream file(key,std::ios::binary);
    std::array<unsigned char,24> bytes{};
    const unsigned char signature[]{137,80,78,71,13,10,26,10};
    if(file.read(reinterpret_cast<char*>(bytes.data()),bytes.size()) &&
        std::memcmp(bytes.data(),signature,sizeof(signature))==0 &&
        std::memcmp(bytes.data()+12,"IHDR",4)==0) {
        const auto integer=[&](int offset) {
            return (static_cast<std::uint32_t>(bytes[offset])<<24) |
                (static_cast<std::uint32_t>(bytes[offset+1])<<16) |
                (static_cast<std::uint32_t>(bytes[offset+2])<<8) | bytes[offset+3];
        };
        const auto width=integer(16), height=integer(20);
        if(width>0 && height>0 && width<=static_cast<std::uint32_t>(std::numeric_limits<int>::max()) &&
            height<=static_cast<std::uint32_t>(std::numeric_limits<int>::max()))
            size=SDL_Point{static_cast<int>(width),static_cast<int>(height)};
    }
    imageSizes_.emplace(key,size);
    return size;
}

void Renderer::prepareTextureAllocation(int width,int height) {
    if(width<=0 || height<=0) return;
    reserveTextureBytes(static_cast<std::uint64_t>(width)*static_cast<std::uint64_t>(height)*4);
}

void Renderer::reserveTextureBytes(std::uint64_t bytes) {
    const std::size_t target=bytes>=kTextureCacheBudgetBytes ? 0 : kTextureCacheBudgetBytes-static_cast<std::size_t>(bytes);
    if(cachedTextureBytes_>target) trimTextureCache(target);
#if TERMINA_VITA
    // The newlib heap is reserved at startup, leaving a user pool (~40 MiB on
    // hardware) smaller than the cache's byte budget. BC3 memblocks and GXM
    // textures come from that pool, so a long session could exhaust it before
    // the budget trims anything. Evict LRU entries to keep headroom. One pass
    // only: destroyed textures may be released to the kernel lazily.
    constexpr std::int64_t reserve=8ll*1024*1024;
    SceKernelFreeMemorySizeInfo info{};
    info.size=sizeof(info);
    if(sceKernelGetFreeMemorySize(&info)<0) return;
    const std::int64_t needed=static_cast<std::int64_t>(bytes)+reserve;
    if(info.size_user>=needed || cachedTextureBytes_==0) return;
    const auto deficit=static_cast<std::size_t>(needed-info.size_user);
    const auto before=cachedTextureBytes_;
    trimTextureCache(cachedTextureBytes_>deficit ? cachedTextureBytes_-deficit : 0);
    static Uint32 lastPressureLog=0;
    if(SDL_GetTicks()-lastPressureLog>=1000) {
        lastPressureLog=SDL_GetTicks();
        writeStartupLog("[texture-pressure] free_user="+std::to_string(info.size_user)+" need="+std::to_string(needed)+
            " cache "+std::to_string(before)+" -> "+std::to_string(cachedTextureBytes_));
    }
#endif
}

SDL_Texture* Renderer::createTextureFromSurface(SDL_Surface* surface) {
    if(!surface) return nullptr;
    prepareTextureAllocation(surface->w,surface->h);
    SDL_Texture* texture=SDL_CreateTextureFromSurface(renderer_,surface);
    if(!texture) {
        trimTextureCache(0);
        texture=SDL_CreateTextureFromSurface(renderer_,surface);
    }
    return texture;
}

Renderer::TextureEntry* Renderer::pictureTextureEntry(
    const Game& game, const std::string& name) {
    if (pictureAssetCacheRoot_ != game.assetRoot() ||
        pictureDataCacheRoot_ != game.root()) {
        pictureAssetCacheRoot_ = game.assetRoot();
        pictureDataCacheRoot_ = game.root();
        pictureAssetKeys_.clear();
    }
    auto it = pictureAssetKeys_.find(name);
    if (it == pictureAssetKeys_.end()) {
        const fs::path path = game.resolveAsset("pictures", name);
        const std::string key = path.empty()
            ? std::string{} : path.lexically_normal().string();
        it = pictureAssetKeys_.emplace(name, key).first;
    }
    return textureEntryForKey(it->second);
}

std::string Renderer::animationCellKey(const fs::path& path,int cell,int hue,int multiplyOpacity) {
    return "@map-animation:"+std::to_string(cell)+":"+std::to_string((hue%360+360)%360)+":"+
        std::to_string(multiplyOpacity)+":"+path.lexically_normal().string();
}

SDL_Surface* Renderer::animationCellSurface(SDL_Surface* source,int cell,int hue,int multiplyOpacity) {
    if(!source || cell<0 || cell>=100)return nullptr;
    const int sx=(cell%5)*192,sy=(cell/5)*192;
    if(sx+192>source->w || sy+192>source->h)return nullptr;
    SDL_Surface* rgba=SDL_ConvertSurfaceFormat(source,SDL_PIXELFORMAT_RGBA32,0);
    if(!rgba)return nullptr;
    SDL_Surface* out=SDL_CreateRGBSurfaceWithFormat(0,192,192,32,SDL_PIXELFORMAT_RGBA32);
    if(!out){SDL_FreeSurface(rgba);return nullptr;}
    hue=(hue%360+360)%360;
    for(int y=0;y<192;++y)for(int x=0;x<192;++x) {
        const auto* p=static_cast<const Uint8*>(rgba->pixels)+(sy+y)*rgba->pitch+(sx+x)*4;
        auto* q=static_cast<Uint8*>(out->pixels)+y*out->pitch+x*4;
        std::array<int,3> rgb{{p[0],p[1],p[2]}};
        const int high=std::max({rgb[0],rgb[1],rgb[2]}),low=std::min({rgb[0],rgb[1],rgb[2]});
        const double chroma=high-low;
        if(hue && chroma>0) {
            double h=high==rgb[0]?(rgb[1]-rgb[2])/chroma:
                high==rgb[1]?(rgb[2]-rgb[0])/chroma+2:(rgb[0]-rgb[1])/chroma+4;
            h=std::fmod(h+hue/60.0+6,6);
            const double c=chroma*(1-std::abs(std::fmod(h,2)-1));
            std::array<double,3> rotated{};
            switch(static_cast<int>(h)) {
            case 0:rotated={chroma,c,0};break;case 1:rotated={c,chroma,0};break;
            case 2:rotated={0,chroma,c};break;case 3:rotated={0,c,chroma};break;
            case 4:rotated={c,0,chroma};break;default:rotated={chroma,0,c};break;
            }
            for(int i=0;i<3;++i)rgb[i]=std::clamp(static_cast<int>(std::lround(rotated[i]+low)),0,255);
        }
        for(int i=0;i<3;++i) {
            if(multiplyOpacity>=0) {
                // SDL MOD ignores alpha. Bake alpha/opacity against neutral white:
                // dst * (1 - alpha + source * alpha), matching MV multiply.
                const int alpha=(p[3]*std::clamp(multiplyOpacity,0,255)+127)/255;
                q[i]=static_cast<Uint8>(255-alpha+(rgb[i]*alpha+127)/255);
            } else q[i]=static_cast<Uint8>(rgb[i]);
        }
        q[3]=multiplyOpacity>=0?255:p[3];
    }
    SDL_FreeSurface(rgba);return out;
}

Renderer::TextureEntry* Renderer::animationCellTexture(const fs::path& path,int cell,int hue,int multiplyOpacity,SDL_Surface* decoded) {
    if(path.empty())return nullptr;
    const auto key=animationCellKey(path,cell,hue,multiplyOpacity);
    auto found=textureCache_.find(key);
    if(found!=textureCache_.end()){found->second.lastUsed=++textureUseSequence_;return &found->second;}
#if TERMINA_HAS_SDL_IMAGE
    std::unique_ptr<SDL_Surface,decltype(&SDL_FreeSurface)> loaded(nullptr,SDL_FreeSurface);
    if(!decoded){loaded.reset(loadAssetSurface(path.lexically_normal().string()));decoded=loaded.get();}
    std::unique_ptr<SDL_Surface,decltype(&SDL_FreeSurface)> pixels(animationCellSurface(decoded,cell,hue,multiplyOpacity),SDL_FreeSurface);
    if(!pixels)return nullptr;
    prepareTextureAllocation(192,192);
    TextureEntry entry;entry.width=entry.height=192;
    entry.texture=createTextureFromSurface(pixels.get());
    if(!entry.texture)return nullptr;
    entry.estimatedBytes=textureMemoryEstimate(entry.texture,192,192);
    entry.lastUsed=++textureUseSequence_;cachedTextureBytes_+=entry.estimatedBytes;
    return &textureCache_.emplace(key,std::move(entry)).first->second;
#else
    (void)cell;(void)hue;(void)multiplyOpacity;(void)decoded;return nullptr;
#endif
}

std::size_t Renderer::prepareSoulAnimationAssets(const Game& game) {
    std::size_t bytes=0;
#if TERMINA_HAS_SDL_IMAGE
    const auto& animation=arrayAt(game.database("Animations"),403);
    std::map<fs::path,std::set<std::tuple<int,int,int>>> requests;
    for(const auto& frame:arrayValue(animation,"frames"))for(const auto& cell:frame) {
        if(!cell.is_array() || cell.size()<8)continue;
        const int pattern=intAt(cell,0,-1);
        if(pattern<0 || pattern>=200)continue;
        const int sheet=pattern>=100?2:1;
        const auto path=game.resolveAsset("animations",jString(animation,sheet==1?"animation1Name":"animation2Name"));
        if(path.empty())continue;
        const int hue=jInt(animation,sheet==1?"animation1Hue":"animation2Hue");
        const int opacity=intAt(cell,7)==2?std::clamp(intAt(cell,6,255),0,255):-1;
        requests[path].emplace(pattern%100,hue,opacity);
    }
    for(const auto& sheet:requests) {
        bool missing=false;
        for(const auto& request:sheet.second)if(!textureCache_.count(animationCellKey(sheet.first,
            std::get<0>(request),std::get<1>(request),std::get<2>(request))))missing=true;
        std::unique_ptr<SDL_Surface,decltype(&SDL_FreeSurface)> source(
            missing?loadAssetSurface(sheet.first.lexically_normal().string()):nullptr,SDL_FreeSurface);
        for(const auto& request:sheet.second) {
            const auto key=animationCellKey(sheet.first,std::get<0>(request),std::get<1>(request),std::get<2>(request));
            if(missing && !source && !textureCache_.count(key))continue;
            auto* entry=animationCellTexture(sheet.first,std::get<0>(request),std::get<1>(request),std::get<2>(request),source.get());
            if(entry && entry->texture && mapAssetPins_.insert(key).second)bytes+=entry->estimatedBytes;
        }
    }
#else
    (void)game;
#endif
    return bytes;
}

void Renderer::trimTextureCache(std::size_t targetBytes) {
    while (cachedTextureBytes_ > targetBytes) {
        auto oldestTexture = textureCache_.end();
        auto oldestGlyph = glyphCache_.end();
        std::uint64_t oldestUse = std::numeric_limits<std::uint64_t>::max();
        for (auto it = textureCache_.begin(); it != textureCache_.end(); ++it) {
            if (it->second.texture &&
                (!drawingFrame_ || it->second.lastUsed <= frameTextureUseStart_) &&
                battleAssetPins_.find(it->first)==battleAssetPins_.end() &&
                mapAssetPins_.find(it->first)==mapAssetPins_.end() &&
                scenePicturePins_.find(it->first)==scenePicturePins_.end() &&
                pauseAssetPins_.find(it->first)==pauseAssetPins_.end() &&
                !partyAssetPins_.count(it->first) &&
                it->second.lastUsed < oldestUse) {
                oldestUse = it->second.lastUsed;
                oldestTexture = it;
                oldestGlyph = glyphCache_.end();
            }
        }
        for (auto it = glyphCache_.begin(); it != glyphCache_.end(); ++it) {
            if ((it->second.texture || it->second.outlineTexture) &&
                (!drawingFrame_ || it->second.lastUsed <= frameTextureUseStart_) &&
                it->second.lastUsed < oldestUse) {
                oldestUse = it->second.lastUsed;
                oldestGlyph = it;
                oldestTexture = textureCache_.end();
            }
        }
        if (oldestUse == std::numeric_limits<std::uint64_t>::max() ||
            (!drawingFrame_ && oldestUse == textureUseSequence_)) break;
        if (oldestTexture != textureCache_.end()) {
            if (pictureToneSource_ == oldestTexture->second.texture) pictureToneSource_ = nullptr;
            actorAtlases_.erase(oldestTexture->first);
            cachedTextureBytes_ -= std::min(cachedTextureBytes_, oldestTexture->second.estimatedBytes);
            SDL_DestroyTexture(oldestTexture->second.texture);
            textureCache_.erase(oldestTexture);
        } else if (oldestGlyph != glyphCache_.end()) {
            cachedTextureBytes_ -= std::min(cachedTextureBytes_, oldestGlyph->second.estimatedBytes);
            if (oldestGlyph->second.texture)
                SDL_DestroyTexture(oldestGlyph->second.texture);
            if (oldestGlyph->second.outlineTexture)
                SDL_DestroyTexture(oldestGlyph->second.outlineTexture);
            glyphCache_.erase(oldestGlyph);
        }
    }
}

void Renderer::flushMode7Batch() {
    if(mode7BatchTexture_ && !mode7Vertices_.empty())
        SDL_RenderGeometry(renderer_,mode7BatchTexture_,mode7Vertices_.data(),static_cast<int>(mode7Vertices_.size()),nullptr,0);
    mode7Vertices_.clear();
}

void Renderer::drawMode7Tile(SDL_Texture* texture, const SDL_Rect& source, const SDL_Rect& destination) {
    const std::array<UltraMode7Camera::Point,4> bounds{{
        mode7_.view(destination.x,destination.y),mode7_.view(destination.x+destination.w,destination.y),
        mode7_.view(destination.x+destination.w,destination.y+destination.h),mode7_.view(destination.x,destination.y+destination.h)}};
    bool nearOff=true,farOff=true,safe=true,leftOff=true,rightOff=true,topOff=true,bottomOff=true;
    for(const auto& v:bounds) {
        nearOff &= v.z<mode7_.nearZ;farOff &= v.z>mode7_.farZ;safe &= v.z>=mode7_.nearZ;
        if(v.z>=mode7_.nearZ) {
            const auto p=mode7_.project(v);
            leftOff &= p.x<0;rightOff &= p.x>mode7_.width;
            topOff &= p.y<0;bottomOff &= p.y>mode7_.height;
        }
    }
    if(nearOff || farOff || (safe && (leftOff || rightOff || topOff || bottomOff)))return;
    // Only coalesce adjacent texture runs. Never reorder translucent tiles or
    // cross a layer/sprite boundary, even when a later tile reuses the sheet.
    if(!mode7BatchActive_ || mode7BatchTexture_!=texture) {
        flushMode7Batch();mode7BatchTexture_=texture;
        SDL_QueryTexture(texture,nullptr,nullptr,&mode7BatchWidth_,&mode7BatchHeight_);
#if TERMINA_VITA
        bc3::geometrySize(texture,mode7BatchWidth_,mode7BatchHeight_);
#endif
    }
    const int tw=mode7BatchWidth_,th=mode7BatchHeight_;
    if(tw<=0 || th<=0)return;
    // Four 24-pixel patches per 48-pixel tile (2x2), as requested. Autotile
    // quarters are already 24 pixels, so they each contribute a single patch.
    // SDL has affine UVs: this trades some perspective accuracy for less work.
    // Clip in camera space BEFORE division, retaining interpolated UVs.
    struct Vertex { UltraMode7Camera::Point p; double u,v; };
    auto& vertices=mode7Vertices_;
    vertices.reserve(6144);
    constexpr int step=24;
    for(int y=0;y<destination.h;y+=step)for(int x=0;x<destination.w;x+=step) {
        const int right=std::min(x+step,destination.w), bottom=std::min(y+step,destination.h);
        std::array<Vertex,8> polygon{};
        std::size_t count=0;
        for(const auto& corner : std::array<SDL_Point,4>{{{x,y},{right,y},{right,bottom},{x,bottom}}}) {
            const double fx=double(corner.x)/destination.w,fy=double(corner.y)/destination.h;
            const UltraMode7Camera::Point p{
                bounds[0].x+(bounds[1].x-bounds[0].x)*fx+(bounds[3].x-bounds[0].x)*fy,
                bounds[0].y+(bounds[1].y-bounds[0].y)*fx+(bounds[3].y-bounds[0].y)*fy,
                bounds[0].z+(bounds[1].z-bounds[0].z)*fx+(bounds[3].z-bounds[0].z)*fy};
            polygon[count++]={p,
                (source.x+double(corner.x)*source.w/destination.w)/tw,
                (source.y+double(corner.y)*source.h/destination.h)/th};
        }
        for(int plane=0;plane<2;++plane) {
            if(count==0)break;
            std::array<Vertex,8> clipped{};
            std::size_t clippedCount=0;
            const double z=plane==0?mode7_.nearZ:mode7_.farZ;
            auto inside=[&](const Vertex& v){return plane==0?v.p.z>=z:v.p.z<=z;};
            Vertex a=polygon[count-1];
            for(std::size_t i=0;i<count;++i) {
                const Vertex& b=polygon[i];
                if(inside(a)!=inside(b)) {
                    const double t=(z-a.p.z)/(b.p.z-a.p.z);
                    clipped[clippedCount++]={{a.p.x+(b.p.x-a.p.x)*t,a.p.y+(b.p.y-a.p.y)*t,z},
                        a.u+(b.u-a.u)*t,a.v+(b.v-a.v)*t};
                }
                if(inside(b))clipped[clippedCount++]=b;
                a=b;
            }
            polygon=clipped;count=clippedCount;
        }
        if(count<3)continue;
        std::array<SDL_Vertex,8> projected{};
        for(std::size_t i=0;i<count;++i) {
            const Vertex& v=polygon[i];
            const auto p=mode7_.project(v.p);
            const auto shade=static_cast<Uint8>(std::lround(255*(1-mode7_.fog(p.z))));
            projected[i]={{static_cast<float>(p.x),static_cast<float>(p.y)},
                {shade,shade,shade,255},{static_cast<float>(v.u),static_cast<float>(v.v)}};
        }
        bool patchLeft=true,patchRight=true,patchTop=true,patchBottom=true;
        for(std::size_t i=0;i<count;++i) {
            const auto& v=projected[i];
            patchLeft &= v.position.x<0;patchRight &= v.position.x>mode7_.width;
            patchTop &= v.position.y<0;patchBottom &= v.position.y>mode7_.height;
        }
        if(patchLeft || patchRight || patchTop || patchBottom)continue;
        for(std::size_t i=1;i+1<count;++i) {
            if(vertices.size()+3>6144)flushMode7Batch();
            vertices.push_back(projected[0]);vertices.push_back(projected[i]);vertices.push_back(projected[i+1]);
        }
    }
    if(!mode7BatchActive_)flushMode7Batch();
}

bool Renderer::drawStaticTile(const Game& game, int tileId, const SDL_Rect& destination) {
    if (tileId <= 0) return false;
    std::size_t slot = 0;
    int sx = 0;
    int sy = 0;
    if (tileId < 1024) {
        const int localId = tileId % 256;
        slot = static_cast<std::size_t>(5 + tileId / 256); // B, C, D, E sheets
        // MV stores each B-E sheet as two 8-column blocks side by side.
        sx = ((localId / 128) * 8 + (localId % 8)) * 48;
        sy = ((localId / 8) % 16) * 48;
    } else if (tileId >= 1536 && tileId < 2048) {
        slot = 4; // A5 sheet (ordinary 8-column tiles)
        const int localId = tileId - 1536;
        sx = (localId % 8) * 48;
        sy = (localId / 8) * 48;
    } else {
        return false; // A1-A4 use autotile composition, not single-tile blits.
    }

    TextureEntry* entry = tilesetTextureEntry(game, slot);
    // MV leaves tiles referencing an unassigned sheet transparent. The mall
    // deliberately uses A5 tile 1536 with no A5 bitmap as its black backdrop.
    // Do not turn that authored empty sheet into diagnostic colored tiles.
    if (!entry && tilesetAssetKeys_[slot].empty()) return true;
    if (!entry || !entry->texture) return false;
    if (sx + 48 > entry->width || sy + 48 > entry->height) return false;
    const SDL_Rect source{sx, sy, 48, 48};
    if(mode7_.enabled && transparentTileSource(*entry,source))return true;
    if(mode7_.enabled)drawMode7Tile(entry->texture,source,destination);
    else SDL_RenderCopy(renderer_, entry->texture, &source, &destination);
    return true;
}

bool Renderer::drawAutotileA1(const Game& game, int tileId, const SDL_Rect& destination) {
    constexpr int kA1Base = 2048;
    constexpr int kA2Base = 2816;
    constexpr int kQuarter = 24;
    if (tileId < kA1Base || tileId >= kA2Base) return false;

    const int kind = (tileId - kA1Base) / 48;
    const int shape = (tileId - kA1Base) % 48;
    if (kind < 0 || kind >= 16) return false;

    TextureEntry* textureEntry = tilesetTextureEntry(game, 0);
    if (!textureEntry || !textureEntry->texture) return false;

    // MV advances its autotile animation frame every 30 game frames. At the
    // prototype's 60 Hz update rate this is approximately one frame per 500ms.
    const Uint32 animationFrame = SDL_GetTicks() / 500u;
    constexpr int waterSurfaceFrames[4] = {0, 1, 2, 1};
    const int waterSurfaceIndex = waterSurfaceFrames[animationFrame % 4u];
    int bx = 0;
    int by = 0;
    bool waterfall = false;

    if (kind == 0) {
        bx = waterSurfaceIndex * 2;
        by = 0;
    } else if (kind == 1) {
        bx = waterSurfaceIndex * 2;
        by = 3;
    } else if (kind == 2) {
        bx = 6;
        by = 0;
    } else if (kind == 3) {
        bx = 6;
        by = 3;
    } else {
        const int tx = kind % 8;
        const int ty = kind / 8;
        bx = (tx / 4) * 8;
        by = ty * 6 + ((tx / 2) % 2) * 3;
        if ((kind % 2) == 0) {
            bx += waterSurfaceIndex * 2;
        } else {
            bx += 6;
            by += static_cast<int>(animationFrame % 3u);
            waterfall = true;
        }
    }

    const int (*table)[4][2] = waterfall ? kWaterfallAutotileTable : kFloorAutotileTable;
    const int shapeLimit = waterfall ? 4 : 48;
    if (shape >= shapeLimit) return false;
    const int halfW = destination.w / 2;
    const int halfH = destination.h / 2;

    // Validate all four source rectangles before drawing so a malformed sheet
    // cannot leave a partially-rendered tile on screen.
    SDL_Rect sources[4]{};
    SDL_Rect destinations[4]{};
    for (int q = 0; q < 4; ++q) {
        if(mode7_.enabled && transparentTileSource(*textureEntry,sources[q]))continue;
        const int qx = table[shape][q][0];
        const int qy = table[shape][q][1];
        const int sourceX = (bx * 2 + qx) * kQuarter;
        const int sourceY = (by * 2 + qy) * kQuarter;
        if (sourceX < 0 || sourceY < 0 ||
            sourceX + kQuarter > textureEntry->width ||
            sourceY + kQuarter > textureEntry->height) return false;
        sources[q] = SDL_Rect{sourceX, sourceY, kQuarter, kQuarter};
        destinations[q] = SDL_Rect{
            destination.x + (q % 2) * halfW,
            destination.y + (q / 2) * halfH,
            halfW,
            halfH
        };
    }
    for (int q = 0; q < 4; ++q) {
        if(mode7_.enabled)drawMode7Tile(textureEntry->texture,sources[q],destinations[q]);
        else SDL_RenderCopy(renderer_, textureEntry->texture, &sources[q], &destinations[q]);
    }
    return true;
}

int Renderer::characterShiftY(const std::string& name) {
    // ImageManager.isObjectCharacter accepts ! anywhere in the leading !$ signs.
    const auto end=name.find_first_not_of("!$");
    return name.substr(0,end).find('!')!=std::string::npos?0:6;
}

bool Renderer::drawCharacter(const Game& game, const std::string& name,
    int index, int direction, int pattern, int x, int y, int opacity,
    SDL_Color flashColor) {
    if (name.empty()) return false;
    if(opacity<=0)return true;
    const auto mode7View=mode7_.enabled?mode7_.view(x+24,y+48):UltraMode7Camera::Point{};
    if(mode7_.enabled && !mode7_.visible(mode7View.z))return true;
    TextureEntry* entry = characterTextureEntry(game, name);
    if (!entry || !entry->texture || entry->width <= 0 || entry->height <= 0)
        return false;
    SDL_Texture* texture = entry->texture;
    const bool single = !name.empty() && name.front() == '$';
    const int frameW = entry->width / (single ? 3 : 12);
    const int frameH = entry->height / (single ? 4 : 8);
    if (frameW <= 0 || frameH <= 0) return false;
    const int charIndex = single ? 0 : std::clamp(index, 0, 7);
    const int dirRow = direction == 4 ? 1 : direction == 6 ? 2 : direction == 8 ? 3 : 0;
    const int baseX = single ? 0 : (charIndex % 4) * 3 * frameW;
    const int baseY = single ? 0 : (charIndex / 4) * 4 * frameH;
    const int frame = std::clamp(pattern, 0, 2);
    SDL_Rect source{baseX + frame * frameW, baseY + dirRow * frameH, frameW, frameH};
    SDL_Rect destination{x + (48 - frameW) / 2, y + 48 - frameH -
        (mode7_.enabled?0:characterShiftY(name)), frameW, frameH};
    if(mode7_.enabled) {
        const auto view=mode7View;
        const auto p=mode7_.project(view);
        const double scale=mode7_.spriteScale(view.z);
        destination={static_cast<int>(std::lround(p.x-frameW*scale/2)),
            static_cast<int>(std::lround(p.y-frameH*scale)),
            static_cast<int>(std::lround(frameW*scale)),static_cast<int>(std::lround(frameH*scale))};
    }
    SDL_SetTextureAlphaMod(texture, static_cast<Uint8>(std::clamp(opacity, 0, 255)));
    fs::path flashPath;
    if(flashColor.a) {
        flashPath=game.resolveAsset("characters",name);
        if(!selectedBattlerTexture(flashPath,SDL_Rect{-1,0,0,0}))flashColor.a=0;
    }
    const Uint8 flashBase=255-flashColor.a;
    if(flashColor.a)SDL_SetTextureColorMod(texture,flashBase,flashBase,flashBase);
    const std::size_t cell=static_cast<std::size_t>((source.y/frameH)*(single?3:12)+source.x/frameW);
    if(mode7_.enabled && cell<entry->characterBounds.size()) {
        const SDL_Rect b=entry->characterBounds[cell];
        if(b.w>0 && b.h>0) {
            const SDL_Rect trimmedSource{source.x+b.x,source.y+b.y,b.w,b.h};
            // Use the ORIGINAL rounded quad's affine mapping. Cropping must
            // not recenter the frame or change nearest-neighbour sampling.
            const float scaleX=static_cast<float>(destination.w)/frameW,scaleY=static_cast<float>(destination.h)/frameH;
            const SDL_FRect trimmedDestination{destination.x+b.x*scaleX,destination.y+b.y*scaleY,b.w*scaleX,b.h*scaleY};
            SDL_RenderCopyF(renderer_,texture,&trimmedSource,&trimmedDestination);
        }
    } else SDL_RenderCopy(renderer_, texture, &source, &destination);
    SDL_SetTextureAlphaMod(texture, 255);
    if(flashColor.a) {
        SDL_SetTextureColorMod(texture,255,255,255);
        drawSpriteFlash(flashPath,&source,destination,flashColor,opacity);
    }
    return true;
}

void Renderer::fillRect(int x, int y, int w, int h, SDL_Color color) {
    SDL_SetRenderDrawColor(renderer_, color.r, color.g, color.b, color.a);
    SDL_Rect r{x,y,w,h}; SDL_RenderFillRect(renderer_, &r);
}
void Renderer::drawPanel(int x, int y, int w, int h, SDL_Color color) {
    fillRect(x, y, w, h, SDL_Color{0,0,0,220});
    SDL_SetRenderDrawColor(renderer_, color.r, color.g, color.b, color.a);
    SDL_Rect r{x,y,w,h}; SDL_RenderDrawRect(renderer_, &r);
}

fs::path Renderer::windowSkinPath(const Game& game) {
    const std::string configured =
        jString(game.system(), "windowskinName");
    if (windowSkinPathResolved_ &&
        windowSkinAssetRoot_ == game.assetRoot() &&
        windowSkinDataRoot_ == game.root() &&
        windowSkinConfiguredName_ == configured)
        return windowSkinPathCache_;

    windowSkinPathResolved_ = true;
    windowSkinAssetRoot_ = game.assetRoot();
    windowSkinDataRoot_ = game.root();
    windowSkinConfiguredName_ = configured;
    windowSkinPathCache_.clear();
    std::vector<std::string> candidates;
    if (!configured.empty()) candidates.push_back(configured);
    candidates.emplace_back("Window");
    candidates.emplace_back("Window - Copy (3)");
    candidates.emplace_back("Window2");
    for (const std::string& candidate : candidates) {
        const fs::path path = game.resolveAsset("system", candidate);
        std::error_code error;
        if (!path.empty() && fs::is_regular_file(path, error) && !error) {
            windowSkinPathCache_ = path;
            break;
        }
    }
    return windowSkinPathCache_;
}

void Renderer::loadMessagePalette(const Game& game) {
    const fs::path path = windowSkinPath(game);
    const std::string pathKey = path.empty()
        ? std::string{} : path.lexically_normal().string();
    if (messageTextPaletteAttempted_ && pathKey == messageTextPalettePath_)
        return;
    messageTextPaletteAttempted_ = true;
    messageTextPalettePath_ = pathKey;
    const SDL_Color defaults[32] = {
        {255,255,255,255}, {32,160,214,255}, {192,192,0,255}, {102,204,64,255},
        {153,204,255,255}, {204,192,255,255}, {255,255,160,255}, {128,128,128,255},
        {192,192,192,255}, {32,128,204,255}, {255,56,16,255}, {0,160,16,255},
        {62,154,222,255}, {160,152,255,255}, {192,192,0,255}, {0,0,0,255},
        {255,255,255,255}, {220,220,123,255}, {255,32,32,255}, {32,32,64,255},
        {80,48,42,255}, {137,37,17,255}, {80,48,42,255}, {137,37,17,255},
        {220,220,2,255}, {192,128,128,255}, {20,20,255,255}, {65,192,240,255},
        {0,160,64,255}, {0,224,96,255}, {9,9,112,255}, {20,20,255,255}
    };
    std::copy(std::begin(defaults), std::end(defaults),
              messageTextPalette_.begin());
#if TERMINA_HAS_SDL_IMAGE
    if (!path.empty()) {
        SDL_Surface* skin = loadWindowSkinSurface(path);
        if (!skin && asyncAssetsEnabled_) messageTextPaletteAttempted_ = false;
        if (skin) {
            bool locked = false;
            if (!SDL_MUSTLOCK(skin) || SDL_LockSurface(skin) == 0) {
                locked = SDL_MUSTLOCK(skin);
                if (skin->w >= 192 && skin->h >= 192) {
                    for (int i = 0; i < 32; ++i) {
                        const int px = 102 + (i % 8) * 12;
                        const int py = 150 + (i / 8) * 12;
                        const auto* row = static_cast<const Uint8*>(skin->pixels) +
                            py * skin->pitch;
                        Uint8 r = 255, g = 255, b = 255, a = 255;
                        Uint32 pixel = 0;
                        std::memcpy(&pixel,
                            row + px * skin->format->BytesPerPixel,
                            static_cast<std::size_t>(
                                std::min<int>(skin->format->BytesPerPixel, 4)));
                        SDL_GetRGBA(pixel, skin->format, &r, &g, &b, &a);
                        messageTextPalette_[static_cast<std::size_t>(i)] =
                            SDL_Color{r,g,b,a};
                    }
                }
                if (locked) SDL_UnlockSurface(skin);
            }
            SDL_FreeSurface(skin);
        }
    }
#else
    (void)game;
#endif
}

SDL_Texture* Renderer::tonedWindowBackTexture(const Game& game,
                                               const fs::path& skinPath) {
    const Json& tone = game.system()["windowTone"];
    if (!tone.is_array() || tone.size() < 3) return nullptr;
    const auto toneValue = [&tone](std::size_t index) {
        return tone[index].is_number() ? tone[index].get<int>() : 0;
    };
    const int redTone = toneValue(0);
    const int greenTone = toneValue(1);
    const int blueTone = toneValue(2);
    if (redTone == 0 && greenTone == 0 && blueTone == 0) return nullptr;
    const std::string key = skinPath.lexically_normal().string() + "|" +
        std::to_string(redTone) + "|" + std::to_string(greenTone) + "|" +
        std::to_string(blueTone);
    if (key == tonedWindowBackTextureKey_) return tonedWindowBackTexture_;
    if (tonedWindowBackTexture_) {
        SDL_DestroyTexture(tonedWindowBackTexture_);
        tonedWindowBackTexture_ = nullptr;
    }
    tonedWindowBackTextureKey_ = key;
#if TERMINA_HAS_SDL_IMAGE
    SDL_Surface* loaded = loadWindowSkinSurface(skinPath);
    if (!loaded) {
        std::cerr << "[Termina windowskin] Could not load " << skinPath.string()
                  << " for the configured window tone: " << IMG_GetError()
                  << '\n';
        return nullptr;
    }
    SDL_Surface* surface = SDL_ConvertSurfaceFormat(
        loaded, SDL_PIXELFORMAT_RGBA32, 0);
    SDL_FreeSurface(loaded);
    if (!surface) {
        std::cerr << "[Termina windowskin] Could not convert "
                  << skinPath.string() << " for the configured window tone: "
                  << SDL_GetError() << '\n';
        return nullptr;
    }
    bool locked = false;
    if (SDL_MUSTLOCK(surface)) {
        if (SDL_LockSurface(surface) != 0) {
            std::cerr << "[Termina windowskin] Could not lock "
                      << skinPath.string() << " for the configured window tone: "
                      << SDL_GetError() << '\n';
            SDL_FreeSurface(surface);
            return nullptr;
        }
        locked = true;
    }
    for (int y = 0; y < surface->h; ++y) {
        auto* row = reinterpret_cast<Uint32*>(
            static_cast<Uint8*>(surface->pixels) + y * surface->pitch);
        for (int x = 0; x < surface->w; ++x) {
            Uint8 r = 0, g = 0, b = 0, a = 0;
            SDL_GetRGBA(row[x], surface->format, &r, &g, &b, &a);
            r = static_cast<Uint8>(std::clamp(
                static_cast<int>(r) + redTone, 0, 255));
            g = static_cast<Uint8>(std::clamp(
                static_cast<int>(g) + greenTone, 0, 255));
            b = static_cast<Uint8>(std::clamp(
                static_cast<int>(b) + blueTone, 0, 255));
            row[x] = SDL_MapRGBA(surface->format, r, g, b, a);
        }
    }
    if (locked) SDL_UnlockSurface(surface);
    tonedWindowBackTexture_ = SDL_CreateTextureFromSurface(renderer_, surface);
    SDL_FreeSurface(surface);
    if (!tonedWindowBackTexture_) {
        std::cerr << "[Termina windowskin] Could not create toned background for "
                  << skinPath.string() << ": " << SDL_GetError() << '\n';
        return nullptr;
    }
    SDL_SetTextureBlendMode(tonedWindowBackTexture_, SDL_BLENDMODE_BLEND);
    return tonedWindowBackTexture_;
#else
    (void)skinPath;
    return nullptr;
#endif
}

bool Renderer::drawWindowSkinPanel(const Game& game, int x, int y, int w,
                                   int h) {
    const fs::path path = windowSkinPath(game);
    if (path.empty()) return false;
    SDL_Texture* texture = textureFor(path);
    const auto entry = textureCache_.find(path.lexically_normal().string());
    if (!texture || entry == textureCache_.end() ||
        entry->second.width < 192 || entry->second.height < 192 ||
        w <= 0 || h <= 0) return false;

    const Json& tone = game.system()["windowTone"];
    const int redTone = tone.is_array() && tone.size() > 0 &&
        tone[0].is_number() ? tone[0].get<int>() : 0;
    const int greenTone = tone.is_array() && tone.size() > 1 &&
        tone[1].is_number() ? tone[1].get<int>() : 0;
    const int blueTone = tone.is_array() && tone.size() > 2 &&
        tone[2].is_number() ? tone[2].get<int>() : 0;
    const std::string panelKey = std::string("\x1fwindow-panel:") +
        path.lexically_normal().string() + ":" + std::to_string(w) + "x" +
        std::to_string(h) + ":" + std::to_string(redTone) + "," +
        std::to_string(greenTone) + "," + std::to_string(blueTone);
    auto panel = textureCache_.find(panelKey);
    if (panel == textureCache_.end() && !asyncAssetsEnabled_) {
#if !TERMINA_VITA && !defined(TERMINA_FORCE_CPU_WINDOW_PANEL_CACHE)
        TextureEntry cachedPanel;
        // A panel cache is in bitmap pixels. Composing a target while the
        // native scene scale is active can bake that transform into it (and
        // alter the viewport on SDL2-compat). Use the existing CPU compositor
        // for scaled scenes, then transform the completed bitmap once.
        if (SDL_RenderTargetSupported(renderer_) == SDL_TRUE && nativeTextScale_ == 1.0) {
            SDL_Texture* panelTexture = SDL_CreateTexture(
                renderer_, SDL_PIXELFORMAT_RGBA8888,
                SDL_TEXTUREACCESS_TARGET, w, h);
            if (!panelTexture) {
                std::cerr << "[Termina windowskin] Could not create cached "
                             "panel target: "
                          << SDL_GetError() << "; using nine-slice draws.\n";
            } else {
                SDL_Texture* backgroundTexture =
                    tonedWindowBackTexture(game, path);
                if (!backgroundTexture) backgroundTexture = texture;

                SDL_Texture* previousTarget = SDL_GetRenderTarget(renderer_);
                SDL_BlendMode previousDrawBlend = SDL_BLENDMODE_NONE;
                Uint8 previousRed = 0, previousGreen = 0, previousBlue = 0,
                      previousAlpha = 0;
                SDL_GetRenderDrawBlendMode(renderer_, &previousDrawBlend);
                SDL_GetRenderDrawColor(renderer_, &previousRed, &previousGreen,
                                       &previousBlue, &previousAlpha);
                bool rendered = SDL_SetRenderTarget(
                    renderer_, panelTexture) == 0;
                if (rendered) {
                    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_NONE);
                    SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 0);
                    rendered = SDL_RenderClear(renderer_) == 0;
                }
                if (rendered) {
                    SDL_BlendMode previousSkinBlend = SDL_BLENDMODE_BLEND;
                    SDL_BlendMode previousBackgroundBlend =
                        SDL_BLENDMODE_BLEND;
                    Uint8 previousBackgroundAlpha = 255;
                    SDL_GetTextureBlendMode(texture, &previousSkinBlend);
                    SDL_GetTextureBlendMode(backgroundTexture,
                                            &previousBackgroundBlend);
                    SDL_GetTextureAlphaMod(backgroundTexture,
                                           &previousBackgroundAlpha);
                    SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
                    SDL_SetTextureBlendMode(backgroundTexture,
                                            SDL_BLENDMODE_BLEND);
                    SDL_SetTextureAlphaMod(backgroundTexture, 192);
                    const SDL_Rect interior{
                        4, 4, std::max(0, w - 8), std::max(0, h - 8)};
                    if (interior.w > 0 && interior.h > 0) {
                        const SDL_Rect baseSource{0, 0, 96, 96};
                        rendered = SDL_RenderCopy(
                            renderer_, backgroundTexture, &baseSource,
                            &interior) == 0;
                        for (int tileY = 0;
                             rendered && tileY < interior.h; tileY += 96) {
                            for (int tileX = 0;
                                 rendered && tileX < interior.w; tileX += 96) {
                                const int tileWidth =
                                    std::min(96, interior.w - tileX);
                                const int tileHeight =
                                    std::min(96, interior.h - tileY);
                                const SDL_Rect sourceTile{
                                    0, 96, tileWidth, tileHeight};
                                const SDL_Rect destinationTile{
                                    interior.x + tileX, interior.y + tileY,
                                    tileWidth, tileHeight};
                                rendered = SDL_RenderCopy(
                                    renderer_, backgroundTexture, &sourceTile,
                                    &destinationTile) == 0;
                            }
                        }
                    }
                    SDL_SetTextureAlphaMod(backgroundTexture,
                                           previousBackgroundAlpha);
                    SDL_SetTextureBlendMode(backgroundTexture,
                                            previousBackgroundBlend);
                    constexpr int border = 4;
                    const std::array<std::pair<SDL_Rect, SDL_Rect>, 8>
                        frameParts{{
                        {{100,0,88,border},
                         {border,0,std::max(0,w-border*2),border}},
                        {{100,92,88,border},
                         {border,h-border,std::max(0,w-border*2),border}},
                        {{96,4,border,88},
                         {0,border,border,std::max(0,h-border*2)}},
                        {{188,4,border,88},
                         {w-border,border,border,std::max(0,h-border*2)}},
                        {{96,0,border,border},{0,0,border,border}},
                        {{188,0,border,border},
                         {w-border,0,border,border}},
                        {{96,92,border,border},
                         {0,h-border,border,border}},
                        {{188,92,border,border},
                         {w-border,h-border,border,border}}
                    }};
                    for (const auto& [source, destination] : frameParts) {
                        if (!rendered) break;
                        if (destination.w > 0 && destination.h > 0)
                            rendered = SDL_RenderCopy(
                                renderer_, texture, &source, &destination) == 0;
                    }
                    SDL_SetTextureBlendMode(texture, previousSkinBlend);
                }
                const bool targetRestored = SDL_SetRenderTarget(
                    renderer_, previousTarget) == 0;
                SDL_SetRenderDrawBlendMode(renderer_, previousDrawBlend);
                SDL_SetRenderDrawColor(renderer_, previousRed, previousGreen,
                                       previousBlue, previousAlpha);
                const SDL_BlendMode premultipliedBlend =
                    SDL_ComposeCustomBlendMode(
                        SDL_BLENDFACTOR_ONE,
                        SDL_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
                        SDL_BLENDOPERATION_ADD,
                        SDL_BLENDFACTOR_ONE,
                        SDL_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
                        SDL_BLENDOPERATION_ADD);
                if (rendered && targetRestored &&
                    SDL_SetTextureBlendMode(
                        panelTexture, premultipliedBlend) == 0) {
                    cachedPanel.texture = panelTexture;
                    cachedPanel.width = w;
                    cachedPanel.height = h;
                    cachedPanel.estimatedBytes = textureMemoryEstimate(
                        panelTexture, w, h);
                } else {
                    std::cerr << "[Termina windowskin] Could not compose "
                                 "cached panel texture: "
                              << SDL_GetError()
                              << "; using nine-slice draws.\n";
                    SDL_DestroyTexture(panelTexture);
                }
            }
        } else if (nativeTextScale_ == 1.0) {
            std::cerr << "[Termina windowskin] Renderer does not support "
                         "target textures; using nine-slice draws.\n";
        }
        if (cachedPanel.texture) {
            cachedPanel.lastUsed = ++textureUseSequence_;
            cachedTextureBytes_ += cachedPanel.estimatedBytes;
            textureCache_.emplace(panelKey, cachedPanel);
            if (cachedTextureBytes_ > kTextureCacheBudgetBytes)
                trimTextureCache(kTextureCacheBudgetBytes);
            panel = textureCache_.find(panelKey);
        }
#endif
    } else if (panel != textureCache_.end()) {
        panel->second.lastUsed = ++textureUseSequence_;
    }
    if (panel != textureCache_.end() && panel->second.texture) {
        const SDL_Rect destination{x, y, w, h};
        if (SDL_RenderCopy(renderer_, panel->second.texture, nullptr,
                           &destination) == 0)
            return true;
        std::cerr << "[Termina windowskin] Could not draw cached panel "
                     "texture: "
                  << SDL_GetError() << "; using nine-slice draws.\n";
    }

    if (panel == textureCache_.end() && !asyncAssetsEnabled_) {
#if TERMINA_HAS_SDL_IMAGE
        SDL_Surface* loaded = loadWindowSkinSurface(path);
        SDL_Surface* skin = loaded
            ? SDL_ConvertSurfaceFormat(loaded, SDL_PIXELFORMAT_RGBA32, 0)
            : nullptr;
        if (loaded) SDL_FreeSurface(loaded);
        SDL_Surface* background = skin;
        if (skin && (redTone != 0 || greenTone != 0 || blueTone != 0)) {
            background = SDL_ConvertSurfaceFormat(
                skin, SDL_PIXELFORMAT_RGBA32, 0);
            if (background) {
                bool locked = false;
                bool toneSucceeded = true;
                if (SDL_MUSTLOCK(background)) {
                    if (SDL_LockSurface(background) != 0) {
                        toneSucceeded = false;
                        std::cerr << "[Termina windowskin] Could not lock "
                                     "panel cache surface: "
                                  << SDL_GetError() << '\n';
                    } else {
                        locked = true;
                    }
                }
                if (toneSucceeded) {
                    for (int rowIndex = 0; rowIndex < background->h;
                         ++rowIndex) {
                        auto* pixels = reinterpret_cast<Uint32*>(
                            static_cast<Uint8*>(background->pixels) +
                            rowIndex * background->pitch);
                        for (int column = 0; column < background->w;
                             ++column) {
                            Uint8 r = 0, g = 0, b = 0, a = 0;
                            SDL_GetRGBA(pixels[column], background->format,
                                        &r, &g, &b, &a);
                            pixels[column] = SDL_MapRGBA(
                                background->format,
                                static_cast<Uint8>(std::clamp(
                                    static_cast<int>(r) + redTone, 0, 255)),
                                static_cast<Uint8>(std::clamp(
                                    static_cast<int>(g) + greenTone, 0, 255)),
                                static_cast<Uint8>(std::clamp(
                                    static_cast<int>(b) + blueTone, 0, 255)),
                                a);
                        }
                    }
                }
                if (locked) SDL_UnlockSurface(background);
                if (!toneSucceeded) {
                    SDL_FreeSurface(background);
                    background = nullptr;
                }
            }
        }

        SDL_Surface* composed = nullptr;
        bool compositionSucceeded = false;
        if (skin && background && skin->w >= 192 && skin->h >= 192) {
            composed = SDL_CreateRGBSurfaceWithFormat(
                0, w, h, 32, SDL_PIXELFORMAT_RGBA32);
            if (composed) {
                SDL_FillRect(composed, nullptr,
                    SDL_MapRGBA(composed->format, 0, 0, 0, 0));
                SDL_SetSurfaceBlendMode(background, SDL_BLENDMODE_BLEND);
                SDL_SetSurfaceAlphaMod(background, 192);
                const SDL_Rect interior{4, 4, std::max(0, w - 8),
                                        std::max(0, h - 8)};
                if (interior.w > 0 && interior.h > 0) {
                    const SDL_Rect baseSource{0, 0, 96, 96};
                    SDL_Rect baseDestination = interior;
                    compositionSucceeded = SDL_BlitScaled(
                        background, &baseSource, composed,
                        &baseDestination) == 0;
                    for (int tileY = 0;
                         compositionSucceeded && tileY < interior.h;
                         tileY += 96) {
                        for (int tileX = 0;
                             compositionSucceeded && tileX < interior.w;
                             tileX += 96) {
                            const int tileWidth =
                                std::min(96, interior.w - tileX);
                            const int tileHeight =
                                std::min(96, interior.h - tileY);
                            SDL_Rect sourceTile{0, 96, tileWidth, tileHeight};
                            SDL_Rect destinationTile{
                                interior.x + tileX, interior.y + tileY,
                                tileWidth, tileHeight};
                            compositionSucceeded = SDL_BlitSurface(
                                background, &sourceTile, composed,
                                &destinationTile) == 0;
                        }
                    }
                } else {
                    compositionSucceeded = true;
                }
                SDL_SetSurfaceAlphaMod(skin, 255);
                SDL_SetSurfaceBlendMode(skin, SDL_BLENDMODE_BLEND);
                constexpr int border = 4;
                const std::array<std::pair<SDL_Rect, SDL_Rect>, 8> frameParts{{
                    {{100,0,88,border},
                     {border, 0, std::max(0, w - border * 2), border}},
                    {{100,92,88,border},
                     {border, h - border,
                      std::max(0, w - border * 2), border}},
                    {{96,4,border,88},
                     {0, border, border, std::max(0, h - border * 2)}},
                    {{188,4,border,88},
                     {w - border, border, border,
                      std::max(0, h - border * 2)}},
                    {{96,0,border,border}, {0,0,border,border}},
                    {{188,0,border,border}, {w-border,0,border,border}},
                    {{96,92,border,border}, {0,h-border,border,border}},
                    {{188,92,border,border},
                     {w-border,h-border,border,border}}
                }};
                for (const auto& [source, destination] : frameParts) {
                    SDL_Rect localDestination = destination;
                    if (localDestination.w > 0 && localDestination.h > 0 &&
                        SDL_BlitScaled(skin, &source, composed,
                                       &localDestination) != 0) {
                        compositionSucceeded = false;
                        break;
                    }
                }
                if (compositionSucceeded) {
                    bool locked = false;
                    if (SDL_MUSTLOCK(composed)) {
                        if (SDL_LockSurface(composed) != 0) {
                            compositionSucceeded = false;
                            std::cerr << "[Termina windowskin] Could not lock "
                                         "composed panel for alpha conversion: "
                                      << SDL_GetError() << '\n';
                        } else {
                            locked = true;
                        }
                    }
                    if (compositionSucceeded) {
                        for (int rowIndex = 0; rowIndex < composed->h;
                             ++rowIndex) {
                            auto* pixels = reinterpret_cast<Uint32*>(
                                static_cast<Uint8*>(composed->pixels) +
                                rowIndex * composed->pitch);
                            for (int column = 0; column < composed->w;
                                 ++column) {
                                Uint8 r = 0, g = 0, b = 0, a = 0;
                                SDL_GetRGBA(pixels[column], composed->format,
                                            &r, &g, &b, &a);
                                if (a == 0) {
                                    r = g = b = 0;
                                } else if (a < 255) {
                                    r = static_cast<Uint8>(std::min(
                                        255, (static_cast<int>(r) * 255 +
                                              a / 2) / a));
                                    g = static_cast<Uint8>(std::min(
                                        255, (static_cast<int>(g) * 255 +
                                              a / 2) / a));
                                    b = static_cast<Uint8>(std::min(
                                        255, (static_cast<int>(b) * 255 +
                                              a / 2) / a));
                                }
                                pixels[column] = SDL_MapRGBA(
                                    composed->format, r, g, b, a);
                            }
                        }
                    }
                    if (locked) SDL_UnlockSurface(composed);
                }
            }
        }

        TextureEntry composedEntry;
        if (compositionSucceeded && composed) {
            composedEntry.texture =
                SDL_CreateTextureFromSurface(renderer_, composed);
            if (!composedEntry.texture) {
                std::cerr << "[Termina windowskin] Could not upload cached "
                             "panel texture: "
                          << SDL_GetError() << "; using nine-slice draws.\n";
            } else {
                if (SDL_SetTextureBlendMode(
                        composedEntry.texture, SDL_BLENDMODE_BLEND) == 0) {
                    composedEntry.width = w;
                    composedEntry.height = h;
                    composedEntry.estimatedBytes = textureMemoryEstimate(
                        composedEntry.texture, w, h);
                } else {
                    std::cerr << "[Termina windowskin] Could not configure "
                                 "cached panel blending: "
                              << SDL_GetError()
                              << "; using nine-slice draws.\n";
                    SDL_DestroyTexture(composedEntry.texture);
                    composedEntry.texture = nullptr;
                }
            }
        } else {
            std::cerr << "[Termina windowskin] Could not compose cached panel "
                         "texture"
                      << (skin ? std::string(": ") + SDL_GetError()
                               : std::string(": ") + IMG_GetError())
                      << "; using nine-slice draws.\n";
        }
        if (composed) SDL_FreeSurface(composed);
        if (background && background != skin) SDL_FreeSurface(background);
        if (skin) SDL_FreeSurface(skin);
        composedEntry.lastUsed = ++textureUseSequence_;
        cachedTextureBytes_ += composedEntry.estimatedBytes;
        textureCache_.emplace(panelKey, composedEntry);
        if (cachedTextureBytes_ > kTextureCacheBudgetBytes)
            trimTextureCache(kTextureCacheBudgetBytes);
        panel = textureCache_.find(panelKey);
#else
        (void)redTone;
        (void)greenTone;
        (void)blueTone;
#endif
    } else if (panel != textureCache_.end()) {
        panel->second.lastUsed = ++textureUseSequence_;
    }
    if (panel != textureCache_.end() && panel->second.texture) {
        const SDL_Rect destination{x, y, w, h};
        if (SDL_RenderCopy(renderer_, panel->second.texture, nullptr,
                           &destination) == 0)
            return true;
        std::cerr << "[Termina windowskin] Could not draw cached panel "
                     "texture: "
                  << SDL_GetError() << "; using nine-slice draws.\n";
    }

    texture = textureFor(path);
    if (!texture) return false;
    SDL_BlendMode previousBlend = SDL_BLENDMODE_BLEND;
    SDL_GetTextureBlendMode(texture, &previousBlend);
    SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
    SDL_Texture* backgroundTexture = tonedWindowBackTexture(game, path);
    if (!backgroundTexture) backgroundTexture = texture;
    const SDL_Rect interior{x + 4, y + 4, std::max(0, w - 8),
                            std::max(0, h - 8)};
    if (interior.w > 0 && interior.h > 0) {
        Uint8 previousAlpha = 255;
        SDL_GetTextureAlphaMod(backgroundTexture, &previousAlpha);
        SDL_SetTextureAlphaMod(backgroundTexture, 192);
        // MV Window._refreshBack stretches the base tile before the overlay tiles.
        const SDL_Rect baseSource{0, 0, 96, 96};
        SDL_RenderCopy(renderer_, backgroundTexture, &baseSource, &interior);
        for (int tileY = 0; tileY < interior.h; tileY += 96) {
            for (int tileX = 0; tileX < interior.w; tileX += 96) {
                const int tileWidth = std::min(96, interior.w - tileX);
                const int tileHeight = std::min(96, interior.h - tileY);
                const SDL_Rect source{0, 96, tileWidth, tileHeight};
                const SDL_Rect destination{
                    interior.x + tileX, interior.y + tileY,
                    tileWidth, tileHeight
                };
                SDL_RenderCopy(renderer_, backgroundTexture, &source,
                               &destination);
            }
        }
        SDL_SetTextureAlphaMod(backgroundTexture, previousAlpha);
    }
    constexpr int border = 4;
    const std::array<std::pair<SDL_Rect, SDL_Rect>, 8> frameParts{{
        {{100,0,88,border}, {x + border,y,
                             std::max(0, w - border * 2),border}},
        {{100,92,88,border}, {x + border,y + h - border,
                              std::max(0, w - border * 2),border}},
        {{96,4,border,88}, {x,y + border,border,
                            std::max(0, h - border * 2)}},
        {{188,4,border,88}, {x + w - border,y + border,border,
                             std::max(0, h - border * 2)}},
        {{96,0,border,border}, {x,y,border,border}},
        {{188,0,border,border}, {x + w - border,y,border,border}},
        {{96,92,border,border}, {x,y + h - border,border,border}},
        {{188,92,border,border},
         {x + w - border,y + h - border,border,border}}
    }};
    for (const auto& [source, destination] : frameParts)
        if (destination.w > 0 && destination.h > 0)
            SDL_RenderCopy(renderer_, texture, &source, &destination);
    SDL_SetTextureBlendMode(texture, previousBlend);
    return true;
}

bool Renderer::drawWindowSkinArrow(const Game& game, int centerX, int centerY,
                                   bool down) {
    const fs::path path = windowSkinPath(game);
    if (path.empty()) return false;
    SDL_Texture* texture = textureFor(path);
    const auto entry = textureCache_.find(path.lexically_normal().string());
    if (!texture || entry == textureCache_.end() ||
        entry->second.width < 156 || entry->second.height < 72) return false;

    SDL_BlendMode previousBlend = SDL_BLENDMODE_BLEND;
    SDL_GetTextureBlendMode(texture, &previousBlend);
    SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
    // MV Window._refreshArrows uses the 24x12 arrows in the top-right skin cell.
    const SDL_Rect source{132, down ? 60 : 24, 24, 12};
    const SDL_Rect destination{centerX - 12, centerY - 6, 24, 12};
    SDL_RenderCopy(renderer_, texture, &source, &destination);
    SDL_SetTextureBlendMode(texture, previousBlend);
    return true;
}

bool Renderer::drawWindowSkinPauseSign(const Game& game, int centerX,
                                      int bottomY) {
    const fs::path path = windowSkinPath(game);
    if (path.empty()) return false;
    SDL_Texture* texture = textureFor(path);
    const auto entry = textureCache_.find(path.lexically_normal().string());
    if (!texture || entry == textureCache_.end() ||
        entry->second.width < 168 || entry->second.height < 120) return false;

    SDL_BlendMode previousBlend = SDL_BLENDMODE_BLEND;
    SDL_GetTextureBlendMode(texture, &previousBlend);
    SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
    // MV Window._refreshPauseSign places the 24x24 windowskin frame at bottom center.
    const SDL_Rect source{144, 96, 24, 24};
    const SDL_Rect destination{centerX - 12, bottomY - 24, 24, 24};
    SDL_RenderCopy(renderer_, texture, &source, &destination);
    SDL_SetTextureBlendMode(texture, previousBlend);
    return true;
}

void Renderer::drawMessageWindow(const Game& game, int x, int y, int w,
                                 int h) {
    if (drawWindowSkinPanel(game, x, y, w, h)) return;
    fillRect(x, y, w, h, SDL_Color{7, 11, 19, 192});
    for (int row = 2; row < h - 2; ++row) {
        const Uint8 shade = static_cast<Uint8>(std::max(0, 25 - row * 12 / std::max(1, h)));
        SDL_SetRenderDrawColor(renderer_, 24 + shade, 32 + shade, 45 + shade, 110);
        SDL_RenderDrawLine(renderer_, x + 2, y + row, x + w - 3, y + row);
    }
    fillRect(x, y, w, 2, SDL_Color{172, 181, 193, 230});
    fillRect(x, y + h - 2, w, 2, SDL_Color{87, 97, 110, 230});
    fillRect(x, y + 2, 2, h - 4, SDL_Color{145, 155, 168, 225});
    fillRect(x + w - 2, y + 2, 2, h - 4, SDL_Color{87, 97, 110, 225});
    fillRect(x + 2, y + 2, w - 4, 1, SDL_Color{34, 43, 56, 230});
}

SDL_Texture* Renderer::messageDimmerTexture(int height) {
    if (height <= 0) return nullptr;
    const std::string key = std::string("\x1fmessage-dimmer:") +
        std::to_string(height);
    auto cached = textureCache_.find(key);
    if (cached != textureCache_.end()) {
        cached->second.lastUsed = ++textureUseSequence_;
        return cached->second.texture;
    }

    SDL_Surface* surface = SDL_CreateRGBSurfaceWithFormat(
        0, 1, height, 32, SDL_PIXELFORMAT_RGBA32);
    if (!surface) {
        std::cerr << "[Termina dimmer] Could not create "
                     "gradient texture surface: "
                  << SDL_GetError() << "; using a flat single-draw fallback.\n";
    } else {
        bool locked = false;
        bool surfaceReady = true;
        if (SDL_MUSTLOCK(surface)) {
            if (SDL_LockSurface(surface) != 0) {
                std::cerr << "[Termina dimmer] Could not lock gradient "
                             "texture surface: "
                          << SDL_GetError()
                          << "; using a flat single-draw fallback.\n";
                surfaceReady = false;
            } else {
                locked = true;
            }
        }
        if (surfaceReady) {
            constexpr int padding = 18;
            constexpr int dimAlpha = 153;
            for (int row = 0; row < height; ++row) {
                int alpha = dimAlpha;
                if (row < padding) {
                    alpha = dimAlpha * row / padding;
                } else if (row >= height - padding) {
                    alpha = dimAlpha * std::max(0, height - 1 - row) /
                        padding;
                }
                auto* pixel = reinterpret_cast<Uint32*>(
                    static_cast<Uint8*>(surface->pixels) +
                    row * surface->pitch);
                *pixel = SDL_MapRGBA(surface->format, 0, 0, 0,
                                     static_cast<Uint8>(alpha));
            }
        }
        if (locked) SDL_UnlockSurface(surface);

        TextureEntry entry;
        if (surfaceReady) {
            entry.texture = SDL_CreateTextureFromSurface(renderer_, surface);
            if (!entry.texture) {
                std::cerr << "[Termina dimmer] Could not upload gradient "
                             "texture: "
                          << SDL_GetError()
                          << "; using a flat single-draw fallback.\n";
            } else if (SDL_SetTextureBlendMode(
                           entry.texture, SDL_BLENDMODE_BLEND) != 0) {
                std::cerr << "[Termina dimmer] Could not enable gradient "
                             "texture blending: "
                          << SDL_GetError()
                          << "; using a flat single-draw fallback.\n";
                SDL_DestroyTexture(entry.texture);
                entry.texture = nullptr;
            } else {
                entry.width = 1;
                entry.height = height;
                entry.estimatedBytes = textureMemoryEstimate(
                    entry.texture, 1, height);
            }
        }
        SDL_FreeSurface(surface);
        entry.lastUsed = ++textureUseSequence_;
        cachedTextureBytes_ += entry.estimatedBytes;
        textureCache_.emplace(key, entry);
        if (cachedTextureBytes_ > kTextureCacheBudgetBytes)
            trimTextureCache(kTextureCacheBudgetBytes);
        cached = textureCache_.find(key);
        return cached == textureCache_.end() ? nullptr
                                             : cached->second.texture;
    }

    TextureEntry failedEntry;
    failedEntry.lastUsed = ++textureUseSequence_;
    textureCache_.emplace(key, failedEntry);
    return nullptr;
}

void Renderer::drawMessageDimmer(int x, int y, int w, int h) {
    if (w <= 0 || h <= 0) return;
    if (SDL_Texture* texture = messageDimmerTexture(h)) {
        const SDL_Rect source{0, 0, 1, h};
        const SDL_Rect destination{x, y, w, h};
        if (SDL_RenderCopy(renderer_, texture, &source, &destination) == 0)
            return;
        std::cerr << "[Termina dimmer] Could not draw cached gradient "
                     "texture: "
                  << SDL_GetError() << "; using a flat single-draw fallback.\n";
    }
    constexpr int dimAlpha = 153;
    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
    fillRect(x, y, w, h, SDL_Color{0, 0, 0, dimAlpha});
}

int Renderer::measureTextWidth(const std::string& text, int fontSize) {
    const int pixelSize = std::max(1, fontSize);
    std::string cacheKey = std::to_string(pixelSize);
    cacheKey.push_back('\x1f');
    cacheKey += text;
    const auto cached = textWidthCache_.find(cacheKey);
    if (cached != textWidthCache_.end()) return cached->second;

    const auto codepoints = decodeUtf8(text);
    int width = static_cast<int>(codepoints.size()) * 6;
#if TERMINA_HAS_FREETYPE
    if (gameFont_ &&
        FT_Set_Pixel_Sizes(gameFont_, 0,
                           static_cast<FT_UInt>(pixelSize)) == 0) {
        width = 0;
        for (const std::uint32_t codepoint : codepoints) {
            if (FT_Load_Char(gameFont_, codepoint, FT_LOAD_DEFAULT) == 0)
                width += static_cast<int>(gameFont_->glyph->advance.x >> 6);
        }
    }
#endif
    if (textWidthCache_.size() >= 512) textWidthCache_.clear();
    textWidthCache_.emplace(cacheKey, width);
    return width;
}

int Renderer::drawText(const std::string& text, int x, int y, int scale, SDL_Color color,
                       int maxWidth, int fontSizeOverride, bool wrap,
                       bool nameEditFont) {
    const bool scaledNativeText = nativeTextScale_ > 0.0 &&
        nativeTextScale_ < 1.0;
    SDL_Rect sceneGeometryClip{};
    const bool restoreSceneGeometryClip =
        scaledNativeText && SDL_RenderIsClipEnabled(renderer_) == SDL_TRUE;
    if (scaledNativeText) {
        if (restoreSceneGeometryClip)
            SDL_RenderGetClipRect(renderer_, &sceneGeometryClip);
        x = static_cast<int>(std::lround(x * nativeTextScale_));
        y = static_cast<int>(std::lround(y * nativeTextScale_));
        maxWidth = std::max(0, static_cast<int>(
            std::lround(maxWidth * nativeTextScale_)));
        scale = std::max(1, static_cast<int>(
            std::lround(scale * nativeTextScale_)));
        if (fontSizeOverride > 0)
            fontSizeOverride = std::max(1, static_cast<int>(
                std::lround(fontSizeOverride * nativeTextScale_)));
        if (SDL_RenderSetScale(renderer_, 1.0f, 1.0f) != 0) {
            std::cerr << "[Termina text] Could not set native text raster scale: "
                      << SDL_GetError() << '\n';
            return 0;
        }
        if (restoreSceneGeometryClip) {
            const SDL_Rect nativeTextClip{
                static_cast<int>(std::lround(
                    sceneGeometryClip.x * nativeTextScale_)),
                static_cast<int>(std::lround(
                    sceneGeometryClip.y * nativeTextScale_)),
                std::max(0, static_cast<int>(std::lround(
                    sceneGeometryClip.w * nativeTextScale_))),
                std::max(0, static_cast<int>(std::lround(
                    sceneGeometryClip.h * nativeTextScale_)))
            };
            if (SDL_RenderSetClipRect(renderer_, &nativeTextClip) != 0) {
                SDL_RenderSetScale(renderer_,
                    static_cast<float>(nativeTextScale_),
                    static_cast<float>(nativeTextScale_));
                SDL_RenderSetClipRect(renderer_, &sceneGeometryClip);
                std::cerr << "[Termina text] Could not align scene text clipping "
                             "with native text raster scale: "
                          << SDL_GetError() << '\n';
                return 0;
            }
        }
    }
    const auto codepoints = decodeUtf8(text);
    const int fontSize = std::max(1, fontSizeOverride > 0 ? fontSizeOverride : 12 * scale);
    if (!buildingTextRun_ && !wrap && !text.empty() && text.find('\n') == std::string::npos &&
        drawCachedTextRun(text, x, y, scale, color, maxWidth, fontSize, nameEditFont)) {
        if (scaledNativeText) {
            SDL_RenderSetScale(renderer_, static_cast<float>(nativeTextScale_), static_cast<float>(nativeTextScale_));
            if (restoreSceneGeometryClip) SDL_RenderSetClipRect(renderer_, &sceneGeometryClip);
        }
        return fontSize + 12;
    }
#if TERMINA_HAS_FREETYPE
    FT_Face selectedFont = nameEditFont && nameEditFont_
        ? nameEditFont_ : gameFont_;
    const bool useGameFont = selectedFont &&
        FT_Set_Pixel_Sizes(selectedFont, 0, static_cast<FT_UInt>(fontSize)) == 0;
    const std::uint64_t fontCachePrefix =
        (static_cast<std::uint64_t>(fontSize) << 33) |
        (static_cast<std::uint64_t>(nameEditFont && nameEditFont_ ? 1 : 0) << 32);
    const auto glyphCacheKey = [fontCachePrefix](std::uint32_t codepoint) {
        return fontCachePrefix | codepoint;
    };
#else
    const bool useGameFont = false;
    (void)nameEditFont;
#endif
    auto glyphAdvance = [&](std::uint32_t codepoint) {
#if TERMINA_HAS_FREETYPE
        if (useGameFont) {
            const auto cached = glyphCache_.find(glyphCacheKey(codepoint));
            if (cached != glyphCache_.end()) return cached->second.advance;
            if (FT_Load_Char(selectedFont, codepoint, FT_LOAD_DEFAULT) == 0)
                return static_cast<int>(selectedFont->glyph->advance.x >> 6);
        }
#else
        (void)codepoint;
#endif
        return 6 * scale;
    };
    auto measure = [&](const std::vector<std::uint32_t>& line) {
        int width = 0;
        for (const auto codepoint : line) width += glyphAdvance(codepoint);
        return width;
    };

    std::vector<std::vector<std::uint32_t>> lines;
    std::vector<std::uint32_t> current;
    std::vector<std::uint32_t> word;
    bool lineFull = false;
    auto pushCurrent = [&]() {
        lines.push_back(std::move(current));
        current.clear();
    };
    auto appendWord = [&]() {
        if (word.empty() || lineFull) {
            word.clear();
            return;
        }
        std::vector<std::uint32_t> candidate = current;
        if (!candidate.empty()) candidate.push_back(' ');
        candidate.insert(candidate.end(), word.begin(), word.end());
        if (!wrap) {
            std::vector<std::uint32_t> clipped = current;
            if (!clipped.empty()) clipped.push_back(' ');
            const std::size_t prefixSize = clipped.size();
            for (const auto codepoint : word) {
                clipped.push_back(codepoint);
                if (measure(clipped) > maxWidth) {
                    clipped.pop_back();
                    lineFull = true;
                    break;
                }
            }
            if (clipped.size() == prefixSize && prefixSize > current.size())
                clipped.pop_back();
            current = std::move(clipped);
            word.clear();
            return;
        }
        if (!current.empty() && measure(candidate) > maxWidth) pushCurrent();
        if (measure(word) <= maxWidth) {
            if (!current.empty()) current.push_back(' ');
            current.insert(current.end(), word.begin(), word.end());
        } else {
            for (const auto codepoint : word) {
                if (!current.empty()) {
                    auto next = current;
                    next.push_back(codepoint);
                    if (measure(next) > maxWidth) pushCurrent();
                }
                current.push_back(codepoint);
            }
        }
        word.clear();
    };
    for (const auto codepoint : codepoints) {
        if (codepoint == '\n') {
            appendWord();
            pushCurrent();
        } else if (codepoint == ' ' || codepoint == '\t' || codepoint == '\r') {
            appendWord();
        } else {
            word.push_back(codepoint);
        }
    }
    appendWord();
    if (!current.empty() || lines.empty() || (!codepoints.empty() && codepoints.back() == '\n')) pushCurrent();

    const int lineHeight = useGameFont ? fontSize + 12 : 9 * scale;
    int lineY = y;
    for (const auto& line : lines) {
        int cursorX = x;
#if TERMINA_HAS_FREETYPE
        const int baseline = lineY + (useGameFont
            ? static_cast<int>(selectedFont->size->metrics.ascender >> 6)
            : fontSize);
#endif
        for (const auto codepoint : line) {
#if TERMINA_HAS_FREETYPE
            if (useGameFont) {
                auto it = glyphCache_.find(glyphCacheKey(codepoint));
                if (it == glyphCache_.end()) {
                    if (FT_Load_Char(selectedFont, codepoint, FT_LOAD_RENDER) != 0)
                        continue;
                    const FT_GlyphSlot slot = selectedFont->glyph;
                    GlyphEntry entry;
                    entry.lastUsed = ++textureUseSequence_;
                    entry.width = static_cast<int>(slot->bitmap.width);
                    entry.height = static_cast<int>(slot->bitmap.rows);
                    entry.left = slot->bitmap_left;
                    entry.top = slot->bitmap_top;
                    entry.advance = static_cast<int>(slot->advance.x >> 6);
                    if (entry.width > 0 && entry.height > 0) {
                        SDL_Surface* surface = SDL_CreateRGBSurfaceWithFormat(0, entry.width, entry.height, 32, SDL_PIXELFORMAT_RGBA32);
                        if (surface) {
                            std::vector<Uint8> alphaMask(
                                static_cast<std::size_t>(entry.width) *
                                static_cast<std::size_t>(entry.height));
                            if (SDL_MUSTLOCK(surface)) SDL_LockSurface(surface);
                            for (int row = 0; row < entry.height; ++row) {
                                const int bitmapRow = slot->bitmap.pitch >= 0 ? row : entry.height - 1 - row;
                                const auto* source = slot->bitmap.buffer + bitmapRow * std::abs(slot->bitmap.pitch);
                                auto* destination = reinterpret_cast<Uint32*>(static_cast<Uint8*>(surface->pixels) + row * surface->pitch);
                                for (int col = 0; col < entry.width; ++col) {
                                    Uint8 alpha = 0;
                                    if (slot->bitmap.pixel_mode == FT_PIXEL_MODE_MONO)
                                        alpha = (source[col / 8] & (0x80 >> (col % 8))) ? 255 : 0;
                                    else if (slot->bitmap.pixel_mode == FT_PIXEL_MODE_GRAY)
                                        alpha = slot->bitmap.num_grays > 1
                                            ? static_cast<Uint8>(source[col] * 255 / (slot->bitmap.num_grays - 1)) : source[col];
                                    alphaMask[static_cast<std::size_t>(row) *
                                        static_cast<std::size_t>(entry.width) +
                                        static_cast<std::size_t>(col)] = alpha;
                                    destination[col] = SDL_MapRGBA(surface->format, 255, 255, 255, alpha);
                                }
                            }
                            if (SDL_MUSTLOCK(surface)) SDL_UnlockSurface(surface);
                            entry.texture = SDL_CreateTextureFromSurface(renderer_, surface);
                            SDL_FreeSurface(surface);
                            if (entry.texture) SDL_SetTextureBlendMode(entry.texture, SDL_BLENDMODE_BLEND);

                            SDL_Surface* outlineSurface =
                                SDL_CreateRGBSurfaceWithFormat(
                                    0, entry.width + 2, entry.height + 2,
                                    32, SDL_PIXELFORMAT_RGBA32);
                            if (outlineSurface) {
                                bool outlineLocked = false;
                                if (SDL_MUSTLOCK(outlineSurface)) {
                                    if (SDL_LockSurface(outlineSurface) == 0)
                                        outlineLocked = true;
                                }
                                if (!SDL_MUSTLOCK(outlineSurface) ||
                                    outlineLocked) {
                                    for (int y = 0; y < entry.height + 2; ++y) {
                                        auto* destination =
                                            reinterpret_cast<Uint32*>(
                                                static_cast<Uint8*>(
                                                    outlineSurface->pixels) +
                                                y * outlineSurface->pitch);
                                        for (int x = 0; x < entry.width + 2; ++x) {
                                            Uint8 alpha = 0;
                                            for (int oy = -1; oy <= 1; ++oy) {
                                                for (int ox = -1; ox <= 1; ++ox) {
                                                    if (ox == 0 && oy == 0)
                                                        continue;
                                                    const int sourceX = x - 1 - ox;
                                                    const int sourceY = y - 1 - oy;
                                                    if (sourceX < 0 ||
                                                        sourceX >= entry.width ||
                                                        sourceY < 0 ||
                                                        sourceY >= entry.height)
                                                        continue;
                                                    alpha = std::max(alpha,
                                                        alphaMask[
                                                            static_cast<std::size_t>(sourceY) *
                                                            static_cast<std::size_t>(entry.width) +
                                                            static_cast<std::size_t>(sourceX)]);
                                                }
                                            }
                                            destination[x] =
                                                SDL_MapRGBA(outlineSurface->format,
                                                    255, 255, 255, alpha);
                                        }
                                    }
                                    if (outlineLocked)
                                        SDL_UnlockSurface(outlineSurface);
                                    entry.outlineTexture =
                                        SDL_CreateTextureFromSurface(
                                            renderer_, outlineSurface);
                                    if (entry.outlineTexture)
                                        SDL_SetTextureBlendMode(
                                            entry.outlineTexture,
                                            SDL_BLENDMODE_BLEND);
                                } else {
                                    std::cerr << "[Termina text] Could not lock glyph outline surface: "
                                              << SDL_GetError() << '\n';
                                }
                                SDL_FreeSurface(outlineSurface);
                            }
                        }
                    } else {
                        entry.advance = static_cast<int>(slot->advance.x >> 6);
                    }
                    entry.estimatedBytes =
                        textureMemoryEstimate(entry.texture, entry.width,
                                              entry.height) +
                        textureMemoryEstimate(entry.outlineTexture,
                                              entry.width + 2,
                                              entry.height + 2);
                    cachedTextureBytes_ += entry.estimatedBytes;
                    it = glyphCache_.emplace(
                        glyphCacheKey(codepoint), entry).first;
                    if (cachedTextureBytes_ > kTextureCacheBudgetBytes)
                        trimTextureCache(kTextureCacheBudgetBytes);
                } else {
                    it->second.lastUsed = ++textureUseSequence_;
                }
                const GlyphEntry& entry = it->second;
                if (entry.texture) {
                    const SDL_Rect destination{cursorX + entry.left, baseline - entry.top, entry.width, entry.height};
                    const SDL_Color outline{0, 0, 0, static_cast<Uint8>(color.a * 3 / 4)};
                    if (entry.outlineTexture) {
                        const SDL_Rect outlineDestination{
                            destination.x - 1, destination.y - 1,
                            entry.width + 2, entry.height + 2};
                        SDL_SetTextureColorMod(entry.outlineTexture,
                                               outline.r, outline.g, outline.b);
                        SDL_SetTextureAlphaMod(entry.outlineTexture,
                                               outline.a);
                        SDL_RenderCopy(renderer_, entry.outlineTexture, nullptr,
                                       &outlineDestination);
                    } else {
                        SDL_SetTextureColorMod(entry.texture, outline.r,
                                               outline.g, outline.b);
                        SDL_SetTextureAlphaMod(entry.texture, outline.a);
                        for (int oy = -1; oy <= 1; ++oy) {
                            for (int ox = -1; ox <= 1; ++ox) {
                                if (ox == 0 && oy == 0) continue;
                                const SDL_Rect outlineDestination{
                                    destination.x + ox, destination.y + oy,
                                    destination.w, destination.h};
                                SDL_RenderCopy(renderer_, entry.texture, nullptr,
                                               &outlineDestination);
                            }
                        }
                    }
                    SDL_SetTextureColorMod(entry.texture, color.r, color.g, color.b);
                    SDL_SetTextureAlphaMod(entry.texture, color.a);
                    SDL_RenderCopy(renderer_, entry.texture, nullptr, &destination);
                    SDL_SetTextureColorMod(entry.texture, 255, 255, 255);
                    SDL_SetTextureAlphaMod(entry.texture, 255);
                }
                cursorX += entry.advance;
                continue;
            }
#endif
            const char ch = codepoint < 128 ? static_cast<char>(codepoint) : '?';
            const auto rows = glyph(ch);
            for (int gy = 0; gy < 7; ++gy) for (int gx = 0; gx < 5; ++gx) {
                if ((rows[static_cast<std::size_t>(gy)] & (1u << (4 - gx))) != 0)
                    fillRect(cursorX + gx * scale, lineY + gy * scale, scale, scale, color);
            }
            cursorX += 6 * scale;
        }
        lineY += lineHeight;
    }
    if (scaledNativeText) {
        if (SDL_RenderSetScale(renderer_, static_cast<float>(nativeTextScale_),
                               static_cast<float>(nativeTextScale_)) != 0) {
            std::cerr << "[Termina text] Could not restore scene geometry scale: "
                      << SDL_GetError() << '\n';
        } else if (restoreSceneGeometryClip &&
                   SDL_RenderSetClipRect(renderer_, &sceneGeometryClip) != 0) {
            std::cerr << "[Termina text] Could not restore scene text clip: "
                      << SDL_GetError() << '\n';
        }
    }
    return static_cast<int>(lines.size()) * lineHeight;
}

int Renderer::drawMessageText(const Game& game, const std::string& text, int x, int y,
                              int maxWidth, int maxHeight, SDL_Color color,
                              int baseFontSize, int lineSpacing, bool measureOnly,
                              double uiScale, int* measuredWidth) {
    loadMessagePalette(game);
    const auto scaled = [uiScale](int pixels) {
        return std::max(1, static_cast<int>(std::lround(pixels * uiScale)));
    };
    const int iconSize = scaled(32), iconPadding = scaled(2);
    const int iconAdvance = scaled(36);

    struct MessageToken {
        enum class Kind { Character, Icon, NewLine, PositionX, PositionY } kind = Kind::Character;
        std::uint32_t character = 0;
        int value = 0;
        int fontSize = 24;
        int advance = -1;
        SDL_Color color{255,255,255,255};
    };
    std::vector<MessageToken> tokens;
    auto appendString = [&](const std::string& value, int fontSize, SDL_Color textColor) {
        for (const auto cp : decodeUtf8(value)) {
            MessageToken token;
            token.kind = cp == '\n' ? MessageToken::Kind::NewLine : MessageToken::Kind::Character;
            token.character = cp;
            token.fontSize = fontSize;
            token.color = textColor;
            tokens.push_back(token);
        }
    };
    const auto source = decodeUtf8(text);
    int currentFontSize = std::clamp(baseFontSize, 12, 96);
    SDL_Color currentColor = color;
    for (std::size_t i = 0; i < source.size();) {
        if (source[i] != '\\') {
            MessageToken token;
            token.kind = source[i] == '\n' ? MessageToken::Kind::NewLine : MessageToken::Kind::Character;
            token.character = source[i++];
            token.fontSize = currentFontSize;
            token.color = currentColor;
            tokens.push_back(token);
            continue;
        }

        const std::size_t escapeStart = i++;
        if (i < source.size() && source[i] == '\\') {
            MessageToken token;
            token.character = '\\';
            token.fontSize = currentFontSize;
            token.color = currentColor;
            tokens.push_back(token);
            ++i;
            continue;
        }
        std::string code;
        if (i < source.size() && source[i] < 128 &&
            std::string(".$|!><^{}").find(static_cast<char>(source[i])) != std::string::npos) {
            code.push_back(static_cast<char>(source[i++]));
        } else {
            while (i < source.size() && source[i] < 128 &&
                   std::isalpha(static_cast<unsigned char>(source[i]))) {
                code.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(source[i++]))));
            }
        }
        std::string parameter;
        if (i < source.size() && source[i] == '[') {
            const std::size_t parameterStart = ++i;
            while (i < source.size() && source[i] >= '0' && source[i] <= '9') ++i;
            if (i < source.size() && source[i] == ']') {
                parameter.reserve(i - parameterStart);
                for (std::size_t p = parameterStart; p < i; ++p) parameter.push_back(static_cast<char>(source[p]));
                ++i;
            } else {
                i = escapeStart + 1;
            }
        }
        const auto numericParameter = [&]() {
            int value = 0;
            if (!parameter.empty()) {
                const auto parsed = std::from_chars(parameter.data(), parameter.data() + parameter.size(), value);
                if (parsed.ec != std::errc{}) value = 0;
            }
            return value;
        };
        const int value = numericParameter();
        if (code == "C" && !parameter.empty()) {
            currentColor = messageTextPalette_[static_cast<std::size_t>(std::clamp(value, 0, 31))];
        } else if (code == "I" && !parameter.empty()) {
            MessageToken token;
            token.kind = MessageToken::Kind::Icon;
            token.value = value;
            token.fontSize = currentFontSize;
            token.color = currentColor;
            tokens.push_back(token);
        } else if (code == "V" && !parameter.empty()) {
            appendString(std::to_string(game.variableValue(value)), currentFontSize, currentColor);
        } else if (code == "N" && !parameter.empty()) {
            appendString(game.actorName(value), currentFontSize, currentColor);
        } else if (code == "P" && !parameter.empty()) {
            appendString(game.partyMemberName(value), currentFontSize, currentColor);
        } else if (code == "G") {
            appendString(game.currencyUnit(), currentFontSize, currentColor);
        } else if (code == "{" || code == "}") {
            currentFontSize = std::clamp(currentFontSize + (code == "{" ? 12 : -12), 12, 96);
        } else if (code == "FS" && !parameter.empty()) {
            currentFontSize = std::clamp(value, 12, 96);
        } else if ((code == "PX" || code == "PY") && !parameter.empty()) {
            MessageToken token;
            token.kind = code == "PX" ? MessageToken::Kind::PositionX : MessageToken::Kind::PositionY;
            token.value = value;
            token.fontSize = currentFontSize;
            token.color = currentColor;
            tokens.push_back(token);
        } else if (code == "." || code == "|" || code == "!" || code == ">" ||
                   code == "<" || code == "^" || code == "OC" || code == "OW" ||
                   code == "W" || code == "MSGCORE") {
            if (code == "MSGCORE" && value == 0) {
                currentFontSize = 24;
                currentColor = color;
            }
        } else {
            MessageToken slash;
            slash.character = '\\';
            slash.fontSize = currentFontSize;
            slash.color = currentColor;
            tokens.push_back(slash);
            appendString(code, currentFontSize, currentColor);
            if (!parameter.empty()) {
                appendString("[" + parameter + "]", currentFontSize, currentColor);
            }
            if (i == escapeStart + 1 && i < source.size()) {
                MessageToken literal;
                literal.character = source[i++];
                literal.fontSize = currentFontSize;
                literal.color = currentColor;
                tokens.push_back(literal);
            }
        }
    }

    const int right = x + std::max(0, maxWidth);
    const int bottom = y + std::max(0, maxHeight);
    auto& measuredAdvances = glyphAdvanceCache_;
    int configuredFontSize = 0;
    auto measureAdvance = [&](MessageToken& token) {
        if (token.advance >= 0) return;
        if (token.kind == MessageToken::Kind::Icon) {
            token.advance = iconAdvance;
            return;
        }
        if (token.kind != MessageToken::Kind::Character) {
            token.advance = 0;
            return;
        }
        const int size = std::clamp(token.fontSize, 12, 96);
#if TERMINA_HAS_FREETYPE
        if (gameFont_) {
            const std::uint64_t key =
                (static_cast<std::uint64_t>(size) << 33) | token.character;
            const auto cachedGlyph = glyphCache_.find(key);
            if (cachedGlyph != glyphCache_.end()) {
                token.advance = cachedGlyph->second.advance;
                cachedGlyph->second.lastUsed = ++textureUseSequence_;
                return;
            }
            const auto measured = measuredAdvances.find(key);
            if (measured != measuredAdvances.end()) {
                token.advance = measured->second;
                return;
            }
            if (configuredFontSize != size) {
                if (FT_Set_Pixel_Sizes(gameFont_, 0,
                                       static_cast<FT_UInt>(size)) != 0) {
                    configuredFontSize = 0;
                } else {
                    configuredFontSize = size;
                }
            }
            if (configuredFontSize == size &&
                FT_Load_Char(gameFont_, token.character,
                             FT_LOAD_DEFAULT) == 0) {
                token.advance = static_cast<int>(
                    gameFont_->glyph->advance.x >> 6);
                measuredAdvances.emplace(key, token.advance);
                return;
            }
        }
#endif
        token.advance = 6 * std::max(1, size / 12);
    };
    int cursorX = x;
    int widestLine = 0;
    int lineY = y;
    int lineHeight = std::max(1, lineSpacing);
    auto nextLine = [&]() {
        widestLine = std::max(widestLine, cursorX - x);
        lineY += lineHeight;
        cursorX = x;
        lineHeight = std::max(1, lineSpacing);
    };
    auto wordWidth = [&](std::size_t start) {
        int width = 0;
        for (std::size_t j = start; j < tokens.size(); ++j) {
            auto& token = tokens[j];
            if (token.kind != MessageToken::Kind::Character || token.character == ' ' ||
                token.character == '\t' || token.kind == MessageToken::Kind::NewLine) break;
            measureAdvance(token);
            width += token.advance;
        }
        return width;
    };
    struct MessageTextRun {
        std::string text;
        int x = 0;
        int y = 0;
        int endX = 0;
        int fontSize = 0;
        SDL_Color color{255, 255, 255, 255};
    } textRun;
    auto flushTextRun = [&]() {
        if (textRun.text.empty()) return;
        const int scale = std::max(1, textRun.fontSize / 12);
        drawText(textRun.text, textRun.x, textRun.y, scale, textRun.color,
                 maxWidth, textRun.fontSize, false);
        textRun = MessageTextRun{};
    };
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        auto& token = tokens[i];
        if (token.kind == MessageToken::Kind::NewLine) {
            flushTextRun();
            nextLine();
            continue;
        }
        if (token.kind == MessageToken::Kind::PositionX) {
            flushTextRun();
            cursorX = x + token.value;
            continue;
        }
        if (token.kind == MessageToken::Kind::PositionY) {
            flushTextRun();
            lineY = y + token.value;
            continue;
        }
        if (lineY >= bottom) {
            flushTextRun();
            break;
        }
        const int verticalExtent = token.kind == MessageToken::Kind::Icon
            ? iconSize + iconPadding : token.fontSize + scaled(4);
        if (lineY + verticalExtent > bottom) {
            flushTextRun();
            break;
        }
        measureAdvance(token);
        if (token.kind == MessageToken::Kind::Character &&
            (token.character == ' ' || token.character == '\t')) {
            const int spaceWidth = token.advance;
            const int followingWidth = wordWidth(i + 1);
            if (cursorX > x && cursorX + spaceWidth + followingWidth > right) {
                nextLine();
                continue;
            }
        } else if (cursorX > x && cursorX + wordWidth(i) > right) {
            nextLine();
        }
        const int advance = token.advance;
        if (cursorX > x && cursorX + advance > right) nextLine();
        if (token.kind == MessageToken::Kind::Icon) {
            flushTextRun();
            if (!measureOnly) {
                const fs::path iconPath = game.resolveAsset("system", "IconSet");
                if (SDL_Texture* icons = textureFor(iconPath)) {
                    const int icon = std::max(0, token.value);
                    const SDL_Rect sourceRect{(icon % 16) * 32, (icon / 16) * 32, 32, 32};
                    const SDL_Rect destination{cursorX + iconPadding, lineY + iconPadding,
                                               iconSize, iconSize};
                    SDL_SetTextureAlphaMod(icons, color.a);
                    SDL_RenderCopy(renderer_, icons, &sourceRect, &destination);
                    SDL_SetTextureAlphaMod(icons, 255);
                }
            }
            lineHeight = std::max(lineHeight, std::max(lineSpacing, iconAdvance));
        } else {
            if (!measureOnly) {
                const bool sameStyle =
                    !textRun.text.empty() &&
                    textRun.y == lineY &&
                    textRun.endX == cursorX &&
                    textRun.fontSize == token.fontSize &&
                    textRun.color.r == token.color.r &&
                    textRun.color.g == token.color.g &&
                    textRun.color.b == token.color.b &&
                    textRun.color.a == token.color.a;
                if (!sameStyle) flushTextRun();
                if (textRun.text.empty()) {
                    textRun.x = cursorX;
                    textRun.y = lineY;
                    textRun.fontSize = token.fontSize;
                    textRun.color = token.color;
                }
                textRun.text += encodeUtf8(token.character);
                textRun.endX = cursorX + advance;
            }
            lineHeight = std::max(lineHeight, std::max(lineSpacing, token.fontSize + scaled(12)));
        }
        cursorX += advance;
    }
    flushTextRun();
    if (measuredWidth) *measuredWidth = std::max(widestLine, cursorX - x);
    return std::min(maxHeight, std::max(0, lineY - y + lineHeight));
}

void Renderer::drawTitleScreen(const Game& game) {
    fillRect(0, 0, kMvScreenWidth, kMvScreenHeight,
             SDL_Color{8,10,13,255});
    const Json& system = game.system();
    const std::string backgroundName = jString(system, "title1Name");
    const fs::path backgroundPath = game.resolveAsset("titles1", backgroundName);
    if (SDL_Texture* background = textureFor(backgroundPath)) {
        const auto entry = textureCache_.find(backgroundPath.lexically_normal().string());
        if (entry != textureCache_.end() && entry->second.width > 0 &&
            entry->second.height > 0) {
            const CropRect crop = centeredCropForAspect(
                entry->second.width, entry->second.height,
                kMvScreenWidth, kMvScreenHeight);
            const SDL_Rect source{crop.x, crop.y, crop.width, crop.height};
            const SDL_Rect destination{0, 0, kMvScreenWidth,
                                       kMvScreenHeight};
            SDL_RenderCopy(renderer_, background, &source, &destination);
        }
    }

    const std::string logoName = jString(system, "title2Name");
    const fs::path logoPath = game.resolveAsset("titles2", logoName);
    if (SDL_Texture* logo = textureFor(logoPath)) {
        const auto entry = textureCache_.find(logoPath.lexically_normal().string());
        if (entry != textureCache_.end() && entry->second.width > 0 &&
            entry->second.height > 0) {
            const CropRect crop = centeredCropForAspect(
                entry->second.width, entry->second.height,
                kMvScreenWidth, kMvScreenHeight);
            const SDL_Rect source{crop.x, crop.y, crop.width, crop.height};
            const SDL_Rect destination{0, 0, kMvScreenWidth,
                                       kMvScreenHeight};
            SDL_RenderCopy(renderer_, logo, &source, &destination);
        }
    }

    const auto& layout = game.titleCommandLayout();
    const int panelW = game.testsMenuActive() ? 440 : jInt(layout,"width",240);
    constexpr int originalRows = 3;
    const int panelH = (game.testsMenuActive() ? 13 : game.debugToolsEnabled()?4:3) * 36 + 36;
    const int authoredX=(kMvScreenWidth-panelW)/2+jInt(layout,"offsetX");
    const int panelX = game.testsMenuActive() ? std::clamp(authoredX,12,kMvScreenWidth-panelW-12) : authoredX;
    // Preserve the original commands' placement; native demo entries
    // continue below them without moving New Game / Continue upward.
    const int panelY = std::min(kMvScreenHeight-panelH-12,
        kMvScreenHeight-(originalRows*36+36)-96+jInt(layout,"offsetY"));
    const int background = jInt(layout,"background");
    if (background == 0) drawWindowSkinPanel(game, panelX, panelY, panelW, panelH);
    else if (background == 1) drawMessageDimmer(panelX,panelY,panelW,panelH);
    const SDL_Rect contents{panelX + 18, panelY + 18, panelW - 36, panelH - 36};
    drawWindowCursor(game, CursorWindow::Title, contents,
        windowCursorItemRect(contents.w, 1, 36, game.titleSelection()));
    const auto& terms = objectValue(objectValue(system, "terms"), "commands");
    std::vector<std::string> commands=game.testsMenuActive() ? std::vector<std::string>{
        "Menu Demo", "Battle Demo", "Ultra Mode 7 Test", "Ending A Test", "Bunker 6 Video Test",
        "Blood sacrifice", "En garde (Triangle)", "Spice forge", "Slow metabolism", "Extra turns (20 AGI)", "Stat boosts / Latent", "Blank soul / Daan", "Spell Rev costs"} :
        std::vector<std::string>{stringAt(terms,18,"New Game"),stringAt(terms,19,"Continue"),stringAt(terms,11,"Options"),"Tests"};
    if(!game.debugToolsEnabled())commands.resize(3);
    for (int i = 0; i < static_cast<int>(commands.size()); ++i) drawWindowText(commands[i], {contents.x + 6, contents.y + i * 36, contents.w - 12,36},
        game.menuFontSize(), !game.testsMenuActive() && i == 1 && !game.titleContinueAvailable() ? SDL_Color{255,255,255,160} : SDL_Color{255,255,255,255},true);
}

bool Renderer::setNativeSceneViewport(int sceneWidth, int sceneHeight,
                                      const char* sceneName) {
    if (sceneWidth <= 0 || sceneHeight <= 0) {
        std::cerr << "[Termina viewport] Invalid " << sceneName
                  << " layout dimensions: " << sceneWidth << 'x'
                  << sceneHeight << ".\n";
        return false;
    }
    const double scale = static_cast<double>(kLogicalHeight) / sceneHeight;
    const int nativeWidth = std::max(1, static_cast<int>(
        std::lround(sceneWidth * scale)));
    if (SDL_RenderSetLogicalSize(renderer_, nativeWidth, kLogicalHeight) != 0) {
        std::cerr << "[Termina viewport] Could not set the native "
                  << sceneName << " viewport: " << SDL_GetError() << '\n';
        return false;
    }
    if (SDL_RenderSetScale(renderer_, static_cast<float>(scale),
                           static_cast<float>(scale)) != 0) {
        const std::string error = SDL_GetError();
        SDL_RenderSetScale(renderer_, 1.0f, 1.0f);
        SDL_RenderSetLogicalSize(renderer_, kLogicalWidth, kLogicalHeight);
        std::cerr << "[Termina viewport] Could not scale the " << sceneName
                  << " layout to native output pixels: " << error << '\n';
        return false;
    }
    nativeTextScale_ = scale;
    return true;
}

bool Renderer::restoreNativeSceneViewport(const char* sceneName) {
    nativeTextScale_ = 1.0;
    bool restored = true;
    if (SDL_RenderSetScale(renderer_, 1.0f, 1.0f) != 0) {
        std::cerr << "[Termina viewport] Could not reset " << sceneName
                  << " render scale: " << SDL_GetError() << '\n';
        restored = false;
    }
    if (SDL_RenderSetLogicalSize(renderer_, kLogicalWidth,
                                 kLogicalHeight) != 0) {
        std::cerr << "[Termina viewport] Could not restore the normal logical "
                     "canvas after " << sceneName << ": "
                  << SDL_GetError() << '\n';
        restored = false;
    }
    return restored;
}

bool Renderer::drawLetterboxBars(int contentWidth, int contentHeight, double amount, bool whiteFade) {
    if (SDL_RenderSetLogicalSize(renderer_, 0, 0) != 0) {
        std::cerr << "[Termina letterbox] Could not disable the logical canvas: "
                  << SDL_GetError() << '\n';
        return false;
    }
    if (SDL_RenderSetViewport(renderer_, nullptr) != 0) {
        std::cerr << "[Termina letterbox] Could not reset the renderer viewport: "
                  << SDL_GetError() << '\n';
        SDL_RenderSetLogicalSize(renderer_, kLogicalWidth, kLogicalHeight);
        return false;
    }
    if (SDL_RenderSetClipRect(renderer_, nullptr) != 0) {
        std::cerr << "[Termina letterbox] Could not reset the renderer clip: "
                  << SDL_GetError() << '\n';
        SDL_RenderSetLogicalSize(renderer_, kLogicalWidth, kLogicalHeight);
        return false;
    }

    int outputWidth = 0;
    int outputHeight = 0;
    if (SDL_GetRendererOutputSize(renderer_, &outputWidth, &outputHeight) != 0 ||
        outputWidth <= 0 || outputHeight <= 0) {
        std::cerr << "[Termina letterbox] Could not get renderer output size: "
                  << SDL_GetError() << '\n';
        SDL_RenderSetLogicalSize(renderer_, kLogicalWidth, kLogicalHeight);
        return false;
    }

    const double scale = std::min(
        static_cast<double>(outputWidth) / contentWidth,
        static_cast<double>(outputHeight) / contentHeight);
    const int fittedWidth = std::max(1, static_cast<int>(
        std::lround(contentWidth * scale)));
    const int fittedHeight = std::max(1, static_cast<int>(
        std::lround(contentHeight * scale)));
    const int left = (outputWidth - fittedWidth) / 2;
    const int top = (outputHeight - fittedHeight) / 2;
    const int leftBar = static_cast<int>(std::lround(left * (whiteFade?1.0:std::clamp(amount,0.0,1.0))));
    const int rightBar = static_cast<int>(std::lround((outputWidth-left-fittedWidth) * (whiteFade?1.0:std::clamp(amount,0.0,1.0))));
    const SDL_Rect bars[] = {
        {0, 0, outputWidth, top},
        {0, top, leftBar, fittedHeight},
        {outputWidth-rightBar, top, rightBar, fittedHeight},
        {0, top + fittedHeight, outputWidth,
         outputHeight - top - fittedHeight}
    };

    bool rendered = true;
    const Uint8 color=whiteFade?255:0;
    const Uint8 alpha=whiteFade?static_cast<Uint8>(std::lround(255*std::clamp(amount,0.0,1.0))):255;
    if (SDL_SetRenderDrawBlendMode(renderer_, whiteFade?SDL_BLENDMODE_BLEND:SDL_BLENDMODE_NONE) != 0 ||
        SDL_SetRenderDrawColor(renderer_, color, color, color, alpha) != 0) {
        std::cerr << "[Termina letterbox] Could not configure black bars: "
                  << SDL_GetError() << '\n';
        rendered = false;
    } else {
        for (const SDL_Rect& bar : bars) {
            if (bar.w > 0 && bar.h > 0 &&
                SDL_RenderFillRect(renderer_, &bar) != 0) {
                std::cerr << "[Termina letterbox] Could not draw black bars: "
                          << SDL_GetError() << '\n';
                rendered = false;
                break;
            }
        }
    }
    if (SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND) != 0) {
        std::cerr << "[Termina letterbox] Could not restore renderer blending: "
                  << SDL_GetError() << '\n';
        rendered = false;
    }
    if (SDL_RenderSetLogicalSize(renderer_, kLogicalWidth,
                                 kLogicalHeight) != 0) {
        std::cerr << "[Termina letterbox] Could not restore the normal logical "
                     "canvas: " << SDL_GetError() << '\n';
        return false;
    }
    return rendered;
}

void Renderer::clearScenePictureAssets() {
    scenePicturePins_.clear();
    scenePictureMapId_ = -1;
    scenePictureAssetRoot_.clear();
    scenePictureDataRoot_.clear();
}

void Renderer::prepareScenePictureAssets(const Game& game, const Json& mapData,
                                         int mapId) {
    if (scenePictureMapId_ == mapId &&
        scenePictureAssetRoot_ == game.assetRoot() &&
        scenePictureDataRoot_ == game.root()) return;

    scenePicturePins_.clear();
    scenePictureMapId_ = mapId;
    scenePictureAssetRoot_ = game.assetRoot();
    scenePictureDataRoot_ = game.root();

    std::set<std::string> pictureNames;
    std::set<int> pendingCommonEvents;
    const auto collectCommands = [&](const Json& commands) {
        if (!commands.is_array()) return;
        for (const Json& command : commands) {
            const auto& parameters = arrayValue(command, "parameters");
            const int code = jInt(command, "code");
            // MV Show Picture (231) stores its asset name at parameter 1.
            if (code == 231 && parameters.size() > 1 &&
                parameters[1].is_string()) {
                const std::string name = parameters[1].get<std::string>();
                if (!name.empty()) pictureNames.insert(name);
            } else if (code == 117 && !parameters.empty()) {
                const int commonEventId = intAt(parameters, 0);
                if (commonEventId > 0) pendingCommonEvents.insert(commonEventId);
            }
        }
    };

    for (const Json& event : arrayValue(mapData, "events")) {
        for (const Json& page : arrayValue(event, "pages"))
            collectCommands(arrayValue(page, "list"));
    }
    // loadMap moves authored event pages out of raw JSON into runtimeEvents.
    // Every map uses the moved live pages, not just warnings/character selection.
    // Otherwise Show Picture frame sequences (e.g. the post-Logic scene) miss
    // reservation entirely and decode/upload one frame at a time during playback.
    if (mapId == game.mapId()) {
        for (const auto& event : game.map().runtimeEvents)
            for (const Json& page : arrayValue(event.data, "pages"))
                collectCommands(arrayValue(page, "list"));
    }
    std::set<int> scannedCommonEvents;
    const Json& commonEvents = game.database("CommonEvents");
    while (!pendingCommonEvents.empty()) {
        const int commonEventId = *pendingCommonEvents.begin();
        pendingCommonEvents.erase(pendingCommonEvents.begin());
        if (!scannedCommonEvents.insert(commonEventId).second) continue;
        const Json& commonEvent = arrayAt(
            commonEvents, static_cast<std::size_t>(commonEventId));
        collectCommands(arrayValue(commonEvent, "list"));
    }

    constexpr std::uint64_t preloadBudget = 24u * 1024u * 1024u;
    std::uint64_t reservedBytes = 0;
    std::size_t loadedPictures = 0;
    std::vector<std::string> orderedPictures(pictureNames.begin(), pictureNames.end());
    if(mapId==129) {
        // All three days share this map. Reserve today's frames first so the
        // bounded cache is not filled by day-one frames on a day-three visit.
        const std::string prefix="day_"+std::to_string(game.dayTitleDay());
        std::stable_partition(orderedPictures.begin(),orderedPictures.end(),
            [&](const std::string& name){return name==prefix || name.rfind(prefix+"_",0)==0 ||
                (prefix=="day_1" && name=="day_2_8");}); // Authored day-one glitch frame.
    }
    if (mapId == 155) {
        // All five chain frames must be resident before selection/name entry,
        // even when other large selector art exhausts the scene preload budget.
        std::stable_partition(orderedPictures.begin(), orderedPictures.end(),
            [](const std::string& name) { return name.rfind("talk_background2_chain", 0) == 0; });
    }
    for (const std::string& name : orderedPictures) {
        const fs::path path = game.resolveAsset("pictures", name);
        if (path.empty()) {
            std::cerr << "[Termina scene preload] No picture path for "
                      << name << " on map " << mapId << ".\n";
            continue;
        }
        const std::string key = path.lexically_normal().string();
        const SDL_Point size = imageSizeForKey(key);
        if (size.x <= 0 || size.y <= 0) {
            std::cerr << "[Termina scene preload] Could not inspect picture "
                      << name << " on map " << mapId << ": " << key << '\n';
            continue;
        }
        const auto bytes = preloadBytes(key,size);
        if (reservedBytes >= preloadBudget ||
            bytes > preloadBudget - reservedBytes) {
            std::cerr << "[Termina scene preload] Skipping picture " << name
                      << " on map " << mapId
                      << ": the 24 MiB scene preload budget would be exceeded.\n";
            continue;
        }
        scenePicturePins_.insert(key);
        TextureEntry* entry = textureEntryForKey(key);
        if ((!entry && !asyncAssetsEnabled_) || (entry && !entry->texture)) {
            scenePicturePins_.erase(key);
            continue;
        }
        reservedBytes += entry ? entry->estimatedBytes : bytes;
        ++loadedPictures;
    }
    writeStartupLog("[scene-assets] map=" + std::to_string(mapId) +
        " pictures=" + std::to_string(loadedPictures) +
        " reserved_bytes=" + std::to_string(reservedBytes));
}

void Renderer::prepareTitleTransitionPictureAssets(const Game& game) {
    if (!game.titleNewGameTransitionBlack()) return;
    const int mapId = jInt(game.system(), "startMapId", 1);
    if (mapId <= 0) {
        std::cerr << "[Termina scene preload] Invalid starting map ID "
                  << mapId << ".\n";
        return;
    }
    char filename[16]{};
    std::snprintf(filename, sizeof(filename), "Map%03d.json", mapId);
    const fs::path path = game.root() / "data" / filename;
    std::ifstream input(path);
    if (!input) {
        std::cerr << "[Termina scene preload] Could not open starting map "
                  << mapId << " at " << path.string() << ".\n";
        return;
    }
    const Json mapData = Json::parse(input, nullptr, false);
    if (mapData.is_discarded() || !mapData.is_object()) {
        std::cerr << "[Termina scene preload] Invalid starting map JSON at "
                  << path.string() << ".\n";
        return;
    }
    prepareScenePictureAssets(game, mapData, mapId);
}

void Renderer::prepareMapAssets(const Game& game) {
    prepareScenePictureAssets(game, game.map().raw, game.mapId());
    if (game.preTitleActive()) return;
    // The party can change without a map transfer. Compare names before
    // resolving paths or scanning events, including scripted leader overrides.
    std::size_t index = 0;
    bool partyChanged = false;
    const auto remember = [&](std::string value) {
        if (index == partyAssetNames_.size()) {
            partyAssetNames_.push_back(std::move(value));
            partyChanged = true;
        } else if (partyAssetNames_[index] != value) {
            partyAssetNames_[index] = std::move(value);
            partyChanged = true;
        }
        ++index;
    };
    remember(game.playerCharacterName());
    for (int id : game.partyActorIds()) {
        if (id <= 0) continue;
        remember(std::to_string(id));
        remember(game.actorCharacterName(id));
        remember(game.actorFaceName(id));
    }
    if (preparedMapAssetId_ == game.mapId() && preparedMapAssetRoot_ == game.assetRoot() &&
        preparedMapDataRoot_ == game.root() && !partyChanged && index == partyAssetNames_.size()) return;
    partyAssetNames_.resize(index);
    preparedMapAssetId_ = game.mapId();
    preparedMapAssetRoot_ = game.assetRoot();
    preparedMapDataRoot_ = game.root();
    mapAssetPins_.clear();
    partyAssetPins_.clear();
    depthSortedMapProps_.clear();
    depthSortedMapTiles_.clear();
    // Outskirts_D's 96x96 metal hedgehog is authored as four lower-layer
    // tiles, with collision events beside it. Treat a complete footprint as
    // one prop: a fence event must not slice over its foreground beams.
    // Do not move incomplete fragments or change collision/source map data.
    const auto& map=game.map();
    for (std::size_t slot=5;slot<9;++slot) {
        if (lower(game.tilesetAssetPath(slot).stem().string())!="outskirts_d") continue;
        const int first=static_cast<int>(slot-5)*256+134;
        for (int y=0;y+1<map.height;++y)for(int x=0;x+1<map.width;++x) {
            std::array<std::size_t,4> indices{};
            bool complete=true;
            for(int dy=0;dy<2;++dy)for(int dx=0;dx<2;++dx) {
                const int wanted=first+dy*8+dx;
                int layer=-1;
                for(int z=0;z<4;++z)if(map.tile(x+dx,y+dy,z)==wanted)layer=z;
                if(layer<0 || (static_cast<std::size_t>(wanted)<map.tilesetFlags.size() &&
                    (map.tilesetFlags[wanted]&0x10))) {complete=false;continue;}
                indices[dy*2+dx]=static_cast<std::size_t>(x+dx+map.width*(y+dy+map.height*layer));
            }
            if(!complete)continue;
            if(depthSortedMapTiles_.empty())depthSortedMapTiles_.resize(map.tiles.size(),0);
            for(auto index:indices)if(index<depthSortedMapTiles_.size())depthSortedMapTiles_[index]=1;
            depthSortedMapProps_.push_back({x,y,first});
        }
    }
    mapSpriteMaxSize_ = {48, 48};
    // Reserve ordinary movement assets before the first map frame. In
    // particular each authored stamina frame is a separate PNG: loading those
    // on demand used to stall every few sprint steps on the Vita.
    constexpr std::size_t reserveBudget = 80u * 1024u * 1024u;
    std::size_t reservedBytes = 0;
    const auto reserve = [&](const fs::path& path, bool party = false) {
        if (path.empty()) return;
        const std::string key = path.lexically_normal().string();
        if (partyAssetPins_.count(key) || mapAssetPins_.count(key)) return;
        const SDL_Point size = imageSizeForKey(key);
        if (size.x <= 0 || size.y <= 0) return;
        const auto bytes = preloadBytes(key,size);
        if (!party && (reservedBytes >= reserveBudget || bytes > reserveBudget - reservedBytes)) return;
        auto& pins = party ? partyAssetPins_ : mapAssetPins_;
        pins.insert(key);
        auto* entry = textureEntryForKey(key);
        if (entry && entry->texture) reservedBytes += entry->estimatedBytes;
        else if (!entry && asyncAssetsEnabled_) reservedBytes += bytes;
        else pins.erase(key);
    };
    reserve(game.resolveAsset("system", "IconSet"), true);
    const auto pinCharacter = [&](const std::string& name) {
        if (!name.empty()) reserve(characterAssetPath(game, name), true);
    };
    pinCharacter(game.playerCharacterName());
    if (const auto sprint = game.playerSprintCharacter()) pinCharacter(sprint->first);
    for (int id : game.partyActorIds()) {
        if (id <= 0) continue;
        const auto name = game.actorCharacterName(id);
        pinCharacter(name);
        if (const auto sprint = Game::actorSprintCharacter(id, name)) pinCharacter(sprint->first);
        const auto face = game.actorFaceName(id);
        if (!face.empty()) reserve(game.resolveAsset("faces", face), true);
    }
    // Soul gain follows battles/common events throughout the game. Warm its
    // tiny transformed cells with the map, not during the one-second effect.
    reservedBytes+=prepareSoulAnimationAssets(game);
    // The first interaction needs both the dialogue frame and its text palette.
    reserve(windowSkinPath(game));
    for (int frame = 1; frame <= Game::sprintMeterFrameCount(); ++frame)
        reserve(game.resolveAsset("pictures", "meter_" + std::to_string(frame)));
    std::array<bool, 9> usedSheets{};
    const auto tileCount = std::min(game.map().tiles.size(),
        static_cast<std::size_t>(game.map().width) * game.map().height * 4);
    for (std::size_t index = 0; index < tileCount; ++index) {
        const int id = game.map().tiles[index];
        if (id > 0 && id < 1024) usedSheets[5 + id / 256] = true;
        else if (id >= 1536 && id < 2048) usedSheets[4] = true;
        else if (id >= 2048 && id < 2816) usedSheets[0] = true;
    }
    for (std::size_t slot = 0; slot < usedSheets.size(); ++slot)
        if (usedSheets[slot]) reserve(game.tilesetAssetPath(slot));
    std::set<std::string> characters;
    for (const auto& event : game.map().runtimeEvents) {
        for (const auto& page : arrayValue(event.data, "pages")) {
            const std::string name = jString(objectValue(page, "image"), "characterName");
            if (!name.empty()) characters.insert(name);
            for (const auto& command : arrayValue(objectValue(page, "moveRoute"), "list"))
                if (jInt(command, "code") == 41) {
                    const std::string routeName = stringAt(arrayValue(command, "parameters"), 0);
                    if (!routeName.empty()) characters.insert(routeName);
                }
        }
        const std::string name = jString(objectValue(event.data, "_routeImage"), "characterName");
        if (!name.empty()) characters.insert(name);
    }
    for (const auto& name : characters) {
        const auto& path = characterAssetPath(game, name);
        const SDL_Point size = imageSizeForKey(path.lexically_normal().string());
        const bool single = name.front() == '$';
        mapSpriteMaxSize_.x = std::max(mapSpriteMaxSize_.x, size.x / (single ? 3 : 12));
        mapSpriteMaxSize_.y = std::max(mapSpriteMaxSize_.y, size.y / (single ? 4 : 8));
        reserve(path);
    }
    writeStartupLog("[map-assets] map=" + std::to_string(game.mapId()) + " textures=" +
        std::to_string(mapAssetPins_.size()) + " party=" + std::to_string(partyAssetPins_.size()) +
        " reserved_bytes=" + std::to_string(reservedBytes));
}

void Renderer::drawMap(const Game& game, double zoomShiftX, double zoomShiftY) {
    if (movementProfiling_) movementProfileTicks_.fill(0);
    prepareMapAssets(game);
    // Map assets are pinned during this draw. Resolve each sheet once rather
    // than compare root paths and hash its filename for every tile/quarter.
    frameTilesetResolved_.fill(false);frameTilesetEntriesActive_=true;
    frameCharacterEntries_.clear();frameCharacterEntriesActive_=true;
    struct EndTilePass { bool& active; bool& characters; ~EndTilePass(){active=characters=false;} }
        endTilePass{frameTilesetEntriesActive_,frameCharacterEntriesActive_};
    const auto& map = game.map();
    constexpr int tile = 48;
    const int viewportW = nativeMapSceneThisFrame_ ? kMvScreenWidth : kLogicalWidth;
    const int viewportH = nativeMapSceneThisFrame_ ? kMvScreenHeight : kLogicalHeight;
    std::vector<const Json*> mapFilters, worldFilters;
    const auto& filters = objectValue(game.pluginState(), "filters");
    if (sceneFiltersEnabled_ && filters.is_object()) for (const auto& filter : filters) {
        if (!jBool(filter, "enabled", true) || jInt(filter, "mapId", map.id) != map.id ||
            !objectValue(filter, "values").is_array()) continue;
        (jInt(filter, "target") == 2 ? worldFilters : mapFilters).push_back(&filter);
    }
    const auto order = [](const Json* a, const Json* b) { return jInt(*a, "order") < jInt(*b, "order"); };
    std::sort(mapFilters.begin(), mapFilters.end(), order);
    std::sort(worldFilters.begin(), worldFilters.end(), order);
    const auto mapPass = mapFilters.empty() ? SceneFilterPass{} : beginSceneFilters(0, viewportW, viewportH);
    const auto worldPass = worldFilters.empty() ? SceneFilterPass{} : beginSceneFilters(1, viewportW, viewportH);
    mode7_=UltraMode7Camera{};
    const std::string mapNote=jString(map.raw,"note");
    mode7_.enabled=game.ultraMode7Parameters().is_object() && mapNote.find("<UltraMode7")!=std::string::npos;
    if(mode7_.enabled) {
        mode7_.width=viewportW; mode7_.height=viewportH;
        const auto parameter=[&](const char* name,double fallback) {
            try { const double v=std::stod(jString(game.ultraMode7Parameters(),name));return std::isfinite(v)?v:fallback; }
            catch(...) { return fallback; }
        };
        const auto setting=[&](const char* tag,const char* name,double fallback) {
            const auto begin=mapNote.find(std::string("<UltraMode7_")+tag+":");
            if(begin!=std::string::npos)try {
                const double v=std::stod(mapNote.substr(mapNote.find(':',begin)+1));
                if(std::isfinite(v))return v;
            }catch(...){}
            return parameter(name,fallback);
        };
        mode7_.fov=std::clamp(setting("FOV","DEFAULT_FOV",60),0.0,179.0);
        mode7_.pitch=std::clamp(setting("Pitch","DEFAULT_PITCH",45),0.0,90.0);
        mode7_.yaw=setting("Yaw","DEFAULT_YAW",0);mode7_.roll=setting("Roll","DEFAULT_ROLL",0);
        mode7_.distance=std::max(0.0,setting("CameraDistance","DEFAULT_CAMERA_DISTANCE",550));
        mode7_.cameraY=setting("CameraY","DEFAULT_CAMERA_Y",0);
        mode7_.nearZ=std::max(1.0,parameter("NEAR_CLIP_Z",100));
        mode7_.farZ=std::max(mode7_.nearZ+1,parameter("FAR_CLIP_Z",1200));
        mode7_.fadeBegin=setting("FadeBegin","FADE_Z_BEGIN",500);
        mode7_.fadeEnd=setting("FadeEnd","FADE_Z_END",1150);
        mode7_.baseScale=parameter("BASE_SCALE_Z",550);
    }
    mode7_.prepare();
    const Json& screenState = objectValue(game.pluginState(), "screen");
    const Json shake = objectValue(screenState, "shake");
    double shakeX = 0.0, shakeY = 0.0;
    if (shake.is_object() && jDouble(shake, "remaining", 0.0) > 0.0) {
        const double elapsed = jInt(shake, "duration") - jDouble(shake, "remaining");
        const double speed = std::clamp(jDouble(shake, "speed", 5.0), 1.0, 9.0);
        const double power = std::clamp(jDouble(shake, "power", 5.0), 0.0, 9.0) * 2.0;
        const double phase = elapsed * speed * 0.17;
        shakeX = std::sin(phase) * power;
        shakeY = std::cos(phase * 0.83) * power * 0.5;
    }
    const double referenceX=game.playerRenderX(),referenceY=game.playerRenderY();
    const int flatOx = map.loopX() ? static_cast<int>(std::lround(referenceX*tile+tile/2.0-viewportW/2.0+game.mapDisplayOffsetX()+shakeX)) :
        clampedCameraOffset(map.width * tile, viewportW,
        game.playerRenderX() * tile + tile / 2.0, game.mapDisplayOffsetX(), shakeX);
    const int flatOy = map.loopY() ? static_cast<int>(std::lround(referenceY*tile+tile/2.0-viewportH/2.0+game.mapDisplayOffsetY()+shakeY)) :
        clampedCameraOffset(map.height * tile, viewportH,
        game.playerRenderY() * tile + tile / 2.0, game.mapDisplayOffsetY(), shakeY);
    // Ultra Mode 7 allows half a screen of border beyond the map edges.
    const int ox=mode7_.enabled ? static_cast<int>(std::lround(std::clamp(
        game.playerRenderX()*tile+24-viewportW/2.0+game.mapDisplayOffsetX(),
        -(viewportW-48)/2.0,map.width*48-(viewportW+48)/2.0))) : flatOx;
    const int oy=mode7_.enabled ? static_cast<int>(std::lround(std::clamp(
        game.playerRenderY()*tile+24-viewportH/2.0+game.mapDisplayOffsetY(),
        -(viewportH-48)/2.0,map.height*48-(viewportH+48)/2.0))) : flatOy;
    const int shiftedOx = ox + static_cast<int>(std::lround(zoomShiftX));
    const int shiftedOy = oy + static_cast<int>(std::lround(zoomShiftY));

    // The authored pre-title map has empty tiles behind its fading warnings.
    // MV's empty scene is black, including frames where every picture is at 0.
    // Empty space outside a room must stay black even inside a light's radius.
    // This changes only the backing; parallax and map art still draw on top.
    const bool lit = map.terraxLightingAuthored &&
        jBool(objectValue(game.pluginState(), "lighting"), "enabled", false);
    fillRect(0, 0, viewportW, viewportH,
        lit || game.preTitleActive() || map.id==154 || map.id==161
            ? SDL_Color{0,0,0,255} : SDL_Color{13,16,20,255});
    {
    const std::string parallaxName = jString(map.raw, "parallaxName");
    if (!parallaxName.empty()) {
        const fs::path parallaxPath = game.resolveAsset("parallaxes", parallaxName);
        SDL_Texture* parallax = textureFor(parallaxPath);
        if (parallax) {
            const auto pit = textureCache_.find(parallaxPath.lexically_normal().string());
            if (pit != textureCache_.end() && pit->second.width > 0 && pit->second.height > 0) {
                const int pw = pit->second.width, ph = pit->second.height;
                const double seconds = static_cast<double>(SDL_GetTicks()) / 1000.0;
                const bool loopX = jBool(map.raw, "parallaxLoopX"), loopY = jBool(map.raw, "parallaxLoopY");
                const bool zeroParallax = parallaxName.front() == '!';
                // MV uses a tiling sprite at the image's native pixel size;
                // loop flags control scrolling, rather than image stretching.
                // Map-sized fixed backdrops share the small map's centering.
                const int originX = zeroParallax ? ox : loopX
                    ? static_cast<int>(std::lround(ox * 0.5 + seconds * jInt(map.raw,"parallaxSx") * 60.0))
                    : pw == map.width * tile ? std::min(0,ox) : 0;
                const int originY = zeroParallax ? oy : loopY
                    ? static_cast<int>(std::lround(oy * 0.5 + seconds * jInt(map.raw,"parallaxSy") * 60.0))
                    : ph == map.height * tile ? std::min(0,oy) : 0;
                const auto wrapped=[](int value,int size){return (value % size + size) % size;};
                const int startX=-wrapped(originX+static_cast<int>(std::lround(zoomShiftX)),pw);
                const int startY=-wrapped(originY+static_cast<int>(std::lround(zoomShiftY)),ph);
                for(int y=startY;y<viewportH;y+=ph)for(int x=startX;x<viewportW;x+=pw) {
                    const SDL_Rect destination{x,y,pw,ph};
                    SDL_RenderCopy(renderer_,parallax,nullptr,&destination);
                }
            }
        }
    }
    }
    int sx=static_cast<int>(std::floor(double(shiftedOx)/tile));
    int sy=static_cast<int>(std::floor(double(shiftedOy)/tile));
    int ex=static_cast<int>(std::ceil(double(shiftedOx+viewportW)/tile));
    int ey=static_cast<int>(std::ceil(double(shiftedOy+viewportH)/tile));
    if(!map.loopX()){sx=std::max(0,sx);ex=std::min(map.width,ex);}
    if(!map.loopY()){sy=std::max(0,sy);ey=std::min(map.height,ey);}
    if(mode7_.enabled) {
        const auto bounds=mode7_.groundBounds(-shiftedOx,-shiftedOy,map.width*tile-shiftedOx,map.height*tile-shiftedOy);
        if(bounds.empty) {sx=ex=sy=ey=0;}
        else {
            // Outward rounding with a pixel guard keeps tiles touching the
            // frustum; sprite culling remains independent of ground bounds.
            sx=std::clamp(static_cast<int>(std::floor((bounds.left+shiftedOx-1)/tile)),0,map.width);
            sy=std::clamp(static_cast<int>(std::floor((bounds.top+shiftedOy-1)/tile)),0,map.height);
            ex=std::clamp(static_cast<int>(std::ceil((bounds.right+shiftedOx+1)/tile)),0,map.width);
            ey=std::clamp(static_cast<int>(std::ceil((bounds.bottom+shiftedOy+1)/tile)),0,map.height);
        }
    }
    auto drawTilePass = [&](bool aboveCharacters) {
        const auto begin = movementProfiling_ ? SDL_GetPerformanceCounter() : 0;
        mode7BatchActive_=mode7_.enabled;mode7BatchTexture_=nullptr;
        for (int z = 0; z < 4; ++z) for (int y = sy; y < ey; ++y) for (int x = sx; x < ex; ++x) {
            // The loop bounds have already validated x/y/z. Avoid a function
            // call and repeated coordinate checks for every empty map cell.
            const std::size_t tileIndex=static_cast<std::size_t>(map.roundX(x)+map.width*(map.roundY(y)+map.height*z));
            const int id=tileIndex<map.tiles.size()?map.tiles[tileIndex]:0;
            if (id == 0) continue;
            if (!depthSortedMapTiles_.empty() && tileIndex<depthSortedMapTiles_.size() &&
                depthSortedMapTiles_[tileIndex]) continue;
            bool isHigherTile = false;
            if (id >= 0 && static_cast<std::size_t>(id) < map.tilesetFlags.size()) {
                isHigherTile = (map.tilesetFlags[static_cast<std::size_t>(id)] & 0x10) != 0;
            }
            if (isHigherTile != aboveCharacters) continue;
            const int px = x * tile - shiftedOx, py = y * tile - shiftedOy;
            const SDL_Rect destination{px, py, tile, tile};
            const bool rendered = (id >= 2048 && id < 2816)
                ? drawAutotileA1(game, id, destination)
                : drawStaticTile(game, id, destination);
            if (!rendered) {
                flushMode7Batch();
                // A2-A4 and missing sheets remain visible as diagnostic placeholders.
                fillRect(px + z, py + z, tile - 2 * z - 1, tile - 2 * z - 1, tileColor(id, z));
            }
        }
        flushMode7Batch();mode7BatchActive_=false;
        if (movementProfiling_) movementProfileTicks_[0] += SDL_GetPerformanceCounter() - begin;
    };

    // MV uses map tile layers at z=0/4 and character screenZ values of
    // priorityType * 2 + 1; Galv layer sprites share that same z/y sort.
    enum class DrawKind { LowerTiles, UpperTiles, Layer, TileProp, Event, Follower, Player };
    struct DrawItem {
        double z = 0.0;
        double y = 0.0;
        std::size_t order = 0;
        DrawKind kind = DrawKind::Event;
        const Json* layer = nullptr;
        const Json* page = nullptr;
        const MapEvent* event = nullptr;
        int actorId = 0;
        double characterX = 0.0;
        double characterY = 0.0;
        int direction = 2;
        const std::string* imageName=nullptr;
        int imageIndex=0,imageTile=0,imageOpacity=255;
    };
    std::vector<DrawItem> drawItems;
    {
    std::size_t drawOrder = 2;
    drawItems.push_back(DrawItem{0.0, -20.0, 0, DrawKind::LowerTiles});
    drawItems.push_back(DrawItem{4.0, -20.0, 1, DrawKind::UpperTiles});
    for(const auto& prop:depthSortedMapProps_) {
        const double x=map.nearX(prop.x,referenceX),y=map.nearY(prop.y,referenceY);
        DrawItem item{3.0,(y+2)*tile,drawOrder++,DrawKind::TileProp};
        item.characterX=x;item.characterY=y;item.imageTile=prop.firstTile;
        drawItems.push_back(item);
    }
    const Json& layers = objectValue(game.pluginState(), "mapLayers");
    if (layers.is_object()) {
        std::vector<const Json*> orderedLayers;
        for (auto it = layers.begin(); it != layers.end(); ++it) {
            const Json& layer = it.value();
            if (jInt(layer, "mapId", -1) != game.mapId()) continue;
            orderedLayers.push_back(&layer);
        }
        std::sort(orderedLayers.begin(), orderedLayers.end(), [](const Json* a, const Json* b) {
            return jInt(*a, "id", 0) < jInt(*b, "id", 0);
        });
        for (const Json* layerPtr : orderedLayers) {
            const Json& layer = *layerPtr;
            const bool isStatic = jBool(layer, "static", false);
            drawItems.push_back(DrawItem{
                jDouble(layer, "z", 0.0),
                isStatic ? jDouble(layer, "y", 0.0) : 0.0,
                drawOrder++, DrawKind::Layer, layerPtr
            });
        }
    }
    {
    // Validate roots once for the pass. Most events share a handful of sheets;
    // don't normalize a filesystem path for every offscreen event every frame.
    if (characterAssetCacheRoot_ != game.assetRoot() || characterDataCacheRoot_ != game.root()) {
        characterAssetCacheRoot_ = game.assetRoot();
        characterDataCacheRoot_ = game.root();
        characterAssetPaths_.clear();
        characterFrameSizes_.clear();
    }
    for (const auto& ev : map.runtimeEvents) {
        if (!ev.active) continue;
        const double renderX = map.nearX(ev.renderX(),referenceX);
        const double renderY = map.nearY(ev.renderY(),referenceY);
        // Authored sheets bound every page's possible sprite extent. Reject
        // distant anchors before inspecting page/route JSON. Arbitrary runtime
        // image replacements and spawned events still take the exact path.
        if (!mode7_.enabled && preparedMapAssetId_ == game.mapId() && !ev.spawned && !ev.data.contains("_routeImage")) {
            const double left = renderX * tile + (tile - mapSpriteMaxSize_.x) / 2.0 - shiftedOx;
            const double bottom = renderY * tile + tile - shiftedOy;
            if (left >= viewportW || left + mapSpriteMaxSize_.x <= 0 ||
                bottom <= 0 || bottom - mapSpriteMaxSize_.y - 6 >= viewportH) continue;
        }
        if (game.animationTargetHidden(false, false, ev.id())) continue;
        const Json* page = game.cachedSelectedPage(ev);
        if (!page) continue;
        const auto& image = objectValue(*page, "image");
        const auto& routeImage = objectValue(ev.data, "_routeImage");
        const auto& routeName = objectValue(routeImage, "characterName");
        const auto& nameValue = routeName.is_string() ? routeName : objectValue(image, "characterName");
        static const std::string emptyCharacterName;
        const std::string& charName = nameValue.is_string()
            ? nameValue.get_ref<const std::string&>() : emptyCharacterName;
        if (jBool(ev.data, "_routeTransparent", false) ||
            (charName.empty() && jInt(image, "tileId") == 0)) continue;
        const int tileId = jInt(image, "tileId");
        bool intersectsViewport =
            renderX >= sx && renderX < ex && renderY >= sy && renderY < ey;
        if (tileId == 0 && !charName.empty()) {
            auto frameSize = characterFrameSizes_.find(charName);
            if (frameSize == characterFrameSizes_.end()) {
                const SDL_Point size = imageSizeForKey(characterAssetPath(game,charName).lexically_normal().string());
                const bool single = charName.front() == '$';
                frameSize = characterFrameSizes_.emplace(charName, SDL_Point{
                    size.x / (single ? 3 : 12), size.y / (single ? 4 : 8)}).first;
            }
            if (frameSize->second.x > 0 && frameSize->second.y > 0) {
                const int frameW = frameSize->second.x;
                const int frameH = frameSize->second.y;
                if (frameW > 0 && frameH > 0) {
                    const int spriteX = static_cast<int>(std::lround(renderX * tile)) - shiftedOx + (tile - frameW) / 2;
                    const int spriteY = static_cast<int>(std::lround(renderY * tile)) - shiftedOy + tile - frameH -
                        (mode7_.enabled?0:characterShiftY(charName));
                    intersectsViewport = spriteX < viewportW && spriteY < viewportH &&
                        spriteX + frameW > 0 && spriteY + frameH > 0;
                }
            }
        }
        if (!intersectsViewport && !mode7_.enabled) continue;
        const double priority = std::clamp(jDouble(*page, "priorityType", 1.0), 0.0, 2.0);
        // !iki11 contains the ground sigil cells. Corpses also use priority 0,
        // so their common z=1 previously let later sigil cells cover a body.
        // Keep floor sigils above lower tiles and below character sprites.
        const double spriteZ=priority==0.0 && charName=="!iki11" ? 0.5 : priority*2.0+1.0;
        DrawItem eventItem{
            spriteZ,
            std::round(renderY * tile + tile -
                (mode7_.enabled || tileId>0?0:characterShiftY(charName))),
            drawOrder++, DrawKind::Event, nullptr, page, &ev
        };
        // The Game is immutable during a draw. Reuse the exact interpolated
        // position and JSON-backed name resolved above instead of looking up
        // x/y, image and route-image fields again for every submitted sprite.
        eventItem.characterX=renderX;eventItem.characterY=renderY;
        eventItem.imageName=&charName;
        eventItem.imageIndex=jInt(routeImage,"characterIndex",jInt(image,"characterIndex"));
        eventItem.imageTile=tileId;eventItem.imageOpacity=jInt(ev.data,"_routeOpacity",255);
        drawItems.push_back(eventItem);
    }
    const bool playerTransparent = jBool(game.pluginState(), "playerTransparent", false);
    if (game.followersVisible() && !playerTransparent) {
        for (std::size_t i = 0; i < game.partyFollowerCount(); ++i) {
            const int actorId = game.partyFollowerActorId(i);
            if (actorId <= 0 || game.actorCharacterName(actorId).empty()) continue;
            const auto position = game.partyFollowerPosition(i);
            const double renderX=map.nearX(position.first,referenceX),renderY=map.nearY(position.second,referenceY);
            drawItems.push_back(DrawItem{
                3.0, std::round(renderY * tile + tile -
                    (mode7_.enabled?0:characterShiftY(game.actorCharacterName(actorId)))),
                drawOrder++, DrawKind::Follower,
                nullptr, nullptr, nullptr, actorId, renderX, renderY,
                game.partyFollowerDirection(i)
            });
        }
    }
    if (!playerTransparent &&
        !game.animationTargetHidden(false, false, -1)) {
        drawItems.push_back(DrawItem{
            3.0, std::round(game.playerRenderY() * tile + tile -
                (mode7_.enabled?0:characterShiftY(game.playerCharacterName()))),
            drawOrder++, DrawKind::Player
        });
    }
    {
    std::sort(drawItems.begin(), drawItems.end(), [](const DrawItem& a, const DrawItem& b) {
        if (a.z != b.z) return a.z < b.z;
        if (a.y != b.y) return a.y < b.y;
        return a.order < b.order;
    });
    }
    }
    }

    {
    for (const DrawItem& item : drawItems) {
        if (item.kind == DrawKind::LowerTiles) {
            drawTilePass(false);
        } else if (item.kind == DrawKind::UpperTiles) {
            drawTilePass(true);
        } else if (item.kind == DrawKind::TileProp) {
            const int px=static_cast<int>(std::lround(item.characterX*tile))-shiftedOx;
            const int py=static_cast<int>(std::lround(item.characterY*tile))-shiftedOy;
            for(int dy=0;dy<2;++dy)for(int dx=0;dx<2;++dx)
                drawStaticTile(game,item.imageTile+dy*8+dx,{px+dx*tile,py+dy*tile,tile,tile});
        } else if (item.kind == DrawKind::Layer) {
            drawMapLayer(game, *item.layer, shiftedOx, shiftedOy);
        } else if (item.kind == DrawKind::Event) {
            const MapEvent& ev = *item.event;
            const std::string& charName=*item.imageName;
            int charIndex=item.imageIndex;
            if(ev.diagonalDirection!=0 && isDiagonalCharacterName(charName))++charIndex;
            const int px = static_cast<int>(std::lround(item.characterX * tile)) - shiftedOx;
            const int py = static_cast<int>(std::lround(item.characterY * tile)) - shiftedOy;
            const int tileId=item.imageTile;
            const SDL_Color flashColor = animationTargetFlashColor(
                game, false, false, ev.id());
            const bool rendered = tileId > 0
                ? (tileId >= 2048 && tileId < 2816
                    ? drawAutotileA1(game, tileId, SDL_Rect{px, py, tile, tile})
                    : drawStaticTile(game, tileId, SDL_Rect{px, py, tile, tile}))
                : drawCharacter(game, charName, charIndex, ev.direction, ev.renderedPattern(), px, py,
                    item.imageOpacity, flashColor);
            if (!rendered) {
                const std::uint32_t h = static_cast<std::uint32_t>(ev.id() * 1103515245u + 12345u);
                fillRect(px + 12, py + 7, 24, 38, SDL_Color{static_cast<Uint8>(95 + (h & 0x5f)), static_cast<Uint8>(70 + ((h >> 8) & 0x5f)), static_cast<Uint8>(70 + ((h >> 16) & 0x5f)), 255});
            }
            if (tileId > 0)
                drawFlashRect(renderer_, SDL_Rect{px, py, tile, tile},
                              flashColor);
            if (ev.spawned) fillRect(px + 20, py + 15, 8, 8, SDL_Color{255,220,90,255});
        } else if (item.kind == DrawKind::Follower) {
            const int px = static_cast<int>(std::lround(item.characterX * tile)) - shiftedOx;
            const int py = static_cast<int>(std::lround(item.characterY * tile)) - shiftedOy;
            const std::string characterName = game.actorCharacterName(item.actorId);
            const int characterIndex = game.actorCharacterIndex(item.actorId) +
                (game.playerDiagonalDirection() != 0 &&
                 isDiagonalCharacterName(characterName) ? 1 : 0);
            if (!drawCharacter(game, characterName, characterIndex,
                               item.direction, game.playerPattern(), px, py,
                               jInt(game.pluginState(), "playerOpacity", 255))) {
                const std::uint32_t color =
                    static_cast<std::uint32_t>(item.actorId) * 2654435761u;
                fillRect(px + 13, py + 8, 22, 36,
                         SDL_Color{static_cast<Uint8>(95 + (color & 0x7f)),
                                   static_cast<Uint8>(70 + ((color >> 8) & 0x7f)),
                                   static_cast<Uint8>(70 + ((color >> 16) & 0x7f)),
                                   255});
            }
        } else {
            const SDL_Color flashColor = animationTargetFlashColor(
                game, false, false, -1);
            const int px = static_cast<int>(std::lround(game.playerRenderX() * tile)) - shiftedOx;
            const int py = static_cast<int>(std::lround(game.playerRenderY() * tile)) - shiftedOy;
            const std::string characterName = game.playerCharacterName();
            const int characterIndex = game.playerCharacterIndex() +
                (game.playerDiagonalDirection() != 0 && isDiagonalCharacterName(characterName) ? 1 : 0);
            const auto sprintCharacter = game.playerSprintCharacter();
            if (sprintCharacter)
                characterTextureEntry(game, sprintCharacter->first);
            bool rendered = false;
            if (game.playerSprinting() && sprintCharacter) {
                rendered = drawCharacter(
                    game, sprintCharacter->first, sprintCharacter->second,
                    game.playerDirection(), game.playerPattern(), px, py,
                    jInt(game.pluginState(), "playerOpacity", 255),
                    flashColor);
            }
            if (!rendered && !drawCharacter(
                    game, characterName, characterIndex,
                    game.playerDirection(), game.playerPattern(), px, py,
                    jInt(game.pluginState(), "playerOpacity", 255),
                    flashColor)) {
                fillRect(px + 13, py + 8, 22, 36, SDL_Color{235,210,165,255});
                fillRect(px + 19, py + 12, 10, 9, SDL_Color{80,46,37,255});
            }
        }
    }
    }

    {
    mode7_.enabled=false;
    endSceneFilters(worldPass, worldFilters, viewportW, viewportH);
    const auto lightingBegin = movementProfiling_ ? SDL_GetPerformanceCounter() : 0;
    drawLighting(game, shiftedOx, shiftedOy);
    if (movementProfiling_) movementProfileTicks_[1] += SDL_GetPerformanceCounter() - lightingBegin;
    drawAnimations(game, false, shiftedOx, shiftedOy);
    drawVisibilityRange(game,
        static_cast<int>(std::lround(game.playerRenderX() * tile)) + tile / 2 - shiftedOx,
        static_cast<int>(std::lround(game.playerRenderY() * tile)) + tile / 2 - shiftedOy);
    SDL_Rect effectsViewport{};SDL_RenderGetViewport(renderer_,&effectsViewport);
    SDL_Rect shiftedViewport=effectsViewport;
    const double effectScale=nativeMapSceneThisFrame_?nativeTextScale_:1.0;
    shiftedViewport.x-=static_cast<int>(std::lround(zoomShiftX*effectScale));
    shiftedViewport.y-=static_cast<int>(std::lround(zoomShiftY*effectScale));
    // SDL_RenderGetViewport rounds back into integer logical coordinates.
    // Setting that result again at a fractional native scale shrinks the
    // physical viewport. Native scenes need no zoom-offset viewport changes.
    const bool shiftEffects=std::abs(zoomShiftX)>1e-6 || std::abs(zoomShiftY)>1e-6;
    if (shiftEffects && SDL_RenderSetViewport(renderer_, &shiftedViewport) != 0) {
        std::cerr << "[Termina zoom] Could not shift screen-space map effects: "
                  << SDL_GetError() << '\n';
        SDL_RenderSetViewport(renderer_, nullptr);
    }
    drawHorrorEffects(game);
    drawScreenTone(game);
    if (!game.battleState().active &&
        game.mapId() == kCharacterIntroMapId) {
        const Json& pictures = objectValue(game.pluginState(), "pictures");
        const Json* disclaimer = nullptr;
        bool blackScreenPresent = false;
        if (pictures.is_object()) {
            for (auto it = pictures.begin(); it != pictures.end(); ++it) {
                const std::string name = lowercase(jString(it.value(), "name"));
                if (name == "disclaimer1") disclaimer = &it.value();
                if (name == "blackscreen" &&
                    jInt(it.value(), "opacity", 255) > 0)
                    blackScreenPresent = true;
            }
        }
        if (disclaimer && !blackScreenPresent) {
            SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
            fillRect(0, 0, kMvScreenWidth + 1, kMvScreenHeight,
                     SDL_Color{0, 0, 0, 255});
        }
    }
    drawPictures(game);
    if (shiftEffects && SDL_RenderSetViewport(renderer_, &effectsViewport) != 0) {
        std::cerr << "[Termina zoom] Could not restore the map viewport: "
                  << SDL_GetError() << '\n';
    }
    endSceneFilters(mapPass, mapFilters, viewportW, viewportH);
    }
}

SDL_Texture* Renderer::sceneFilterTarget(std::size_t slot, int width, int height) {
    auto*& target = sceneFilterTargets_[slot];
    int w = 0, h = 0;
    if (target) SDL_QueryTexture(target, nullptr, nullptr, &w, &h);
    if (w >= width && h >= height) return target;
    auto* replacement = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_RGBA8888,
        SDL_TEXTUREACCESS_TARGET, std::max(w, width), std::max(h, height));
    if (!replacement) return nullptr;
    if (target) SDL_DestroyTexture(target);
    target = replacement;
    return target;
}

Renderer::SceneFilterPass Renderer::beginSceneFilters(std::size_t slot, int width, int height) {
    SceneFilterPass pass;
    pass.capture = sceneFilterTarget(slot, width, height);
    if (!pass.capture || !sceneFilterTarget(2, width, height)) return {};
    pass.previous = SDL_GetRenderTarget(renderer_);
    SDL_RenderGetViewport(renderer_, &pass.viewport);
    SDL_RenderGetClipRect(renderer_, &pass.clip);
    pass.clipped = SDL_RenderIsClipEnabled(renderer_);
    SDL_RenderGetScale(renderer_, &pass.scaleX, &pass.scaleY);
    if (SDL_SetRenderTarget(renderer_, pass.capture) != 0) return {};
    SDL_RenderSetScale(renderer_, 1, 1);
    const SDL_Rect frame{0, 0, width, height};
    SDL_RenderSetViewport(renderer_, &frame);
    SDL_RenderSetClipRect(renderer_, nullptr);
    return pass;
}

void Renderer::endSceneFilters(SceneFilterPass pass, const std::vector<const Json*>& filters,
                               int width, int height) {
    if (!pass.capture) return;
    const SDL_Rect frame{0, 0, width, height};
    SDL_Texture* input = pass.capture;
    SDL_Texture* output = sceneFilterTargets_[2];
    const auto byte = [](double value) {
        return static_cast<Uint8>(std::lround(std::clamp(value, 0.0, 255.0)));
    };
    const auto restoreCanvas = [&] {
        if (SDL_SetRenderTarget(renderer_, pass.previous) != 0) return false;
        if (pass.previous) {
            SDL_RenderSetScale(renderer_, pass.scaleX, pass.scaleY);
            SDL_RenderSetViewport(renderer_, &pass.viewport);
            SDL_RenderSetClipRect(renderer_, pass.clipped ? &pass.clip : nullptr);
        }
        return true;
    };
    for (std::size_t index = 0; index < filters.size(); ++index) {
        const auto* filter = filters[index];
        const std::string type = jString(*filter, "type");
        const auto& values = objectValue(*filter, "values");
        const auto value = [&](std::size_t index, double fallback = 0.0) {
            const auto& parameter = arrayAt(values, index);
            return parameter.is_number() ? parameter.get<double>() : fallback;
        };
        const double time = jDouble(*filter, "time");
        if ((type == "motionblur" && value(0) == 0 && value(1) == 0) ||
            (type == "rgbsplit" && value(0) == 0) || (type == "zoomblur" && value(3) == 0))
            continue;
        // These effects only add to the current image. Avoid a target switch
        // and a full-screen copy, especially on the Vita's tile-based GPU.
        const bool overlayOnly = type == "godray" || type == "godray-np" || type == "oldfilm";
        const bool final = index + 1 == filters.size();
        // Composite the last effect directly into its parent. The spriteset
        // and tilemap can both be filtered without two extra full-frame blits.
        if (final) {
            if (!restoreCanvas()) return;
        } else if (!overlayOnly) {
            if (SDL_SetRenderTarget(renderer_, output) != 0) break;
            SDL_RenderSetScale(renderer_, 1, 1);
            SDL_RenderSetViewport(renderer_, &frame);
            SDL_RenderSetClipRect(renderer_, nullptr);
        }
        const auto copy = [&](SDL_Rect destination, SDL_BlendMode blend = SDL_BLENDMODE_NONE,
                              Uint8 alpha = 255, SDL_Color color = {255,255,255,255}) {
            SDL_SetTextureBlendMode(input, blend);
            SDL_SetTextureAlphaMod(input, alpha);
            SDL_SetTextureColorMod(input, color.r, color.g, color.b);
            SDL_RenderCopy(renderer_, input, &frame, &destination);
        };
        struct Sample { SDL_Rect destination; SDL_Color color; };
        const auto drawSamples = [&](std::initializer_list<Sample> samples, SDL_BlendMode blend) {
            // The Vita SDL renderer has no programmable shader entry point.
            // Submit the existing taps together, with vertex modulation, so
            // the driver can draw them without per-tap texture state changes.
            int textureW = 0, textureH = 0;
            if (rendererAccelerated_ &&
                SDL_QueryTexture(input, nullptr, nullptr, &textureW, &textureH) == 0) {
                const float u = static_cast<float>(width) / textureW;
                const float v = static_cast<float>(height) / textureH;
                std::array<SDL_Vertex, 18> vertices{};
                std::size_t count = 0;
                for (const auto& sample : samples) {
                    const auto& d = sample.destination;
                    const float l = d.x, t = d.y, r = d.x + d.w, b = d.y + d.h;
                    const auto c = sample.color;
                    vertices[count++] = {{l,t},c,{0,0}};
                    vertices[count++] = {{r,t},c,{u,0}};
                    vertices[count++] = {{l,b},c,{0,v}};
                    vertices[count++] = {{r,t},c,{u,0}};
                    vertices[count++] = {{r,b},c,{u,v}};
                    vertices[count++] = {{l,b},c,{0,v}};
                }
                SDL_SetTextureBlendMode(input, blend);
                SDL_SetTextureAlphaMod(input, 255);
                SDL_SetTextureColorMod(input, 255, 255, 255);
                if (SDL_RenderGeometry(renderer_, input, vertices.data(),
                        static_cast<int>(count), nullptr, 0) == 0) return;
            }
            for (const auto& sample : samples) copy(sample.destination, blend, sample.color.a, sample.color);
        };
        if (type == "adjustment") {
            // Fixed-function GPU approximation of the PIXI color matrix.
            const double gamma = std::clamp(value(0, 1), 0.25, 4.0);
            const double contrast = std::clamp(value(1, 1), 0.0, 4.0);
            const double saturation = std::clamp(value(2, 1), 0.0, 4.0);
            const double gain = value(3, 1) * std::sqrt(gamma) * contrast * (0.85 + 0.15 * saturation);
            const auto color = [&](double passGain) {
                return SDL_Color{byte(255 * passGain * value(4, 1)), byte(255 * passGain * value(5, 1)),
                    byte(255 * passGain * value(6, 1)), 255};
            };
            copy(frame, SDL_BLENDMODE_NONE, 255, color(gain));
            if (gain > 1) copy(frame, SDL_BLENDMODE_ADD, 255, color(gain - 1));
            SDL_SetRenderDrawBlendMode(renderer_, contrast > 1 ? SDL_BLENDMODE_MOD : SDL_BLENDMODE_ADD);
            const Uint8 offset = contrast > 1 ? byte(255 / std::sqrt(contrast)) : byte(127 * (1 - contrast));
            fillRect(0, 0, width, height, {offset,offset,offset,255});
        } else if (type == "rgbsplit") {
            const double distance = std::clamp(value(0), -32.0, 32.0);
            const int border = static_cast<int>(std::ceil(std::abs(distance)));
            const auto channelDestination = [&](int i) {
                const double angle = (value(1) + i * 120) * 0.01745329252;
                const int dx = std::lround(std::sin(angle) * distance);
                const int dy = std::lround(std::cos(angle) * distance);
                return SDL_Rect{dx-border,dy-border,width+2*border,height+2*border};
            };
            // The overscan covers the complete opaque scene. Red can replace
            // the destination directly instead of clearing it in another pass.
            copy(channelDestination(0), SDL_BLENDMODE_NONE, 255, {255,0,0,255});
            drawSamples({{channelDestination(1),{0,255,0,255}},
                         {channelDestination(2),{0,0,255,255}}}, SDL_BLENDMODE_ADD);
        } else {
            if (!overlayOnly || final) copy(frame);
            if (type == "motionblur") {
                const int dx = std::lround(std::clamp(value(0), -32.0, 32.0));
                const int dy = std::lround(std::clamp(value(1), -32.0, 32.0));
                drawSamples({{{-dx,-dy,width,height},{255,255,255,85}},
                             {{dx,dy,width,height},{255,255,255,64}}}, SDL_BLENDMODE_BLEND);
            } else if (type == "zoomblur") {
                const double strength = std::clamp(value(3), 0.0, 1.0);
                const double attenuation = 1.0 / (1.0 + std::max(0.0, value(2)) / height);
                for (int sample = 1; sample <= 3; ++sample) {
                    const double scale = 1 + strength * attenuation * sample * 0.15;
                    copy({static_cast<int>(std::lround(value(0)*(1-scale))),
                        static_cast<int>(std::lround(value(1)*(1-scale))),
                        static_cast<int>(std::lround(width*scale)), static_cast<int>(std::lround(height*scale))},
                        SDL_BLENDMODE_BLEND, 64);
                }
            } else if (type == "reflection-m") {
                const int horizon = std::clamp(static_cast<int>(height * value(0, 0.5)), 0, height);
                SDL_SetTextureBlendMode(input, SDL_BLENDMODE_BLEND);
                for (int y = horizon; y < std::min(height, 2 * horizon); y += 12) {
                    const int h = std::min(12, std::min(height, 2 * horizon) - y);
                    const double t = static_cast<double>(y - horizon) / std::max(1, height - horizon);
                    const double amplitude = value(1) + (value(2) - value(1)) * t;
                    const double wavelength = std::max(1.0, value(3) + (value(4) - value(3)) * t);
                    const int shift = std::lround(std::sin((y - horizon) / wavelength * 6.2831853 + time) * amplitude);
                    SDL_SetTextureAlphaMod(input, byte(255 * (value(5,1) + (value(6,1)-value(5,1))*t)));
                    const SDL_Rect src{0, 2 * horizon - y - h, width, h}, dst{shift,y,width,h};
                    SDL_RenderCopyEx(renderer_, input, &src, &dst, 0, nullptr, SDL_FLIP_VERTICAL);
                }
            } else if (type == "godray" || type == "godray-np") {
                const bool parallel = type == "godray";
                const double strength = value(parallel ? 1 : 2) * value(parallel ? 3 : 4, 1);
                const double spacing = std::clamp(96.0 / std::max(0.5, value(parallel ? 2 : 3)), 12.0, 160.0);
                const float skew = static_cast<float>(std::sin(value(0) * 0.01745329252) * height);
                std::vector<SDL_Vertex> vertices;
                const SDL_Color transparent{255,255,255,0};
                for (float x = -height; x < width + height; x += static_cast<float>(spacing)) {
                    const float startX = parallel ? x : static_cast<float>(value(0));
                    const float startY = parallel ? 0.0f : static_cast<float>(value(1));
                    const float endX = x + skew;
                    const auto alpha = byte(145 * strength * (0.5 + 0.5 * std::sin(x * 0.037 + time)));
                    const SDL_Color bright{255,255,255,alpha};
                    vertices.insert(vertices.end(), {{{startX-4,startY},transparent,{}},
                        {{startX,startY},bright,{}},{{endX,static_cast<float>(height)},transparent,{}},
                        {{startX,startY},bright,{}},{{startX+4,startY},transparent,{}},
                        {{endX+static_cast<float>(spacing)*0.6f,static_cast<float>(height)},transparent,{}}});
                }
                SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_ADD);
                SDL_RenderGeometry(renderer_, nullptr, vertices.data(), static_cast<int>(vertices.size()), nullptr, 0);
            } else if (type == "oldfilm") {
                const auto sepia = byte(value(0) * 80);
                const auto noise = byte(value(1) * 128);
                SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
                if (sepia) fillRect(0,0,width,height,{142,106,65,sepia});
                auto seed = static_cast<std::uint32_t>(std::fmod(std::abs(time), 1048576.0));
                for (int y = 0; noise && y < height; y += 8) {
                    seed = seed * 1664525u + 1013904223u;
                    const Uint8 shade = (seed >> 31) * 255;
                    fillRect(0,y,width,2,{shade,shade,shade,static_cast<Uint8>(noise * ((seed >> 24) & 127) / 127)});
                }
                const auto scratch = byte(value(2) * 90);
                if (scratch) fillRect(static_cast<int>(seed % width),0,1,height,{200,180,150,scratch});
            }
        }
        SDL_SetTextureColorMod(input, 255, 255, 255);
        SDL_SetTextureAlphaMod(input, 255);
        if (final) {
            SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
            return;
        }
        if (!overlayOnly) std::swap(input, output);
    }
    if (!restoreCanvas()) return;
    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
    SDL_SetTextureBlendMode(input, SDL_BLENDMODE_NONE);
    SDL_RenderCopy(renderer_, input, &frame, &frame);
}

void Renderer::drawAnimations(const Game& game, bool battle, int ox, int oy) {
    const auto numberAt = [](const Json& values, std::size_t index,
                             double fallback = 0.0) {
        if (!values.is_array() || index >= values.size()) return fallback;
        try {
            return values[index].get<double>();
        } catch (...) {
            return fallback;
        }
    };
    const int canvasWidth = battle ? kBattleViewportWidth : nativeMapSceneThisFrame_ ? kMvScreenWidth : kLogicalWidth;
    const int canvasHeight = battle ? kBattleViewportHeight : nativeMapSceneThisFrame_ ? kMvScreenHeight : kLogicalHeight;

    for (const AnimationPlayback& playback : game.activeAnimations()) {
        if (playback.battle != battle || playback.delayFrames > 0.0 ||
            (!battle && playback.mapId != game.mapId())) continue;
        const Json& animation = arrayAt(game.database("Animations"),
            static_cast<std::size_t>(std::max(0, playback.animationId)));
        const Json& frames = objectValue(animation, "frames");
        if (!frames.is_array() || frames.empty()) continue;
        const std::size_t frameIndex = playback.elapsedFrames <= 0.0 ? 0
            : std::min(frames.size() - 1, static_cast<std::size_t>(
                (playback.elapsedFrames - 1.0) / 4.0));
        const Json& cells = frames[frameIndex];
        if (!cells.is_array()) continue;

        double centerX = 0.0;
        double centerY = 0.0;
        const int position = jInt(animation, "position", 1);
        if (position == 3) {
            centerX = canvasWidth * 0.5;
            centerY = canvasHeight * 0.5;
        } else if (battle) {
            double targetHeight = 48.0;
            if (playback.enemyTarget) {
                if (playback.targetIndex < 0 ||
                    static_cast<std::size_t>(playback.targetIndex) >=
                        game.battleState().enemies.size()) continue;
                const BattleEnemy& enemy = game.battleState().enemies[
                    static_cast<std::size_t>(playback.targetIndex)];
                centerX = enemy.x;
                centerY = enemy.y;
                const Json& enemyData = arrayAt(game.database("Enemies"),
                    static_cast<std::size_t>(std::max(0, enemy.enemyId)));
                const fs::path enemyPath = game.resolveAsset(
                    "enemies", jString(enemyData, "battlerName"));
                SDL_Texture* enemyTexture = textureFor(enemyPath);
                const auto enemyEntry = textureCache_.find(
                    enemyPath.lexically_normal().string());
                if (enemyTexture && enemyEntry != textureCache_.end() &&
                    enemyEntry->second.height > 0)
                    targetHeight = enemyEntry->second.height;
            } else {
                const auto members = game.partyStatus();
                if (playback.targetIndex < 0 ||
                    static_cast<std::size_t>(playback.targetIndex) >=
                        members.size()) continue;
                const PartyMemberStatus& member = members[
                    static_cast<std::size_t>(playback.targetIndex)];
                const std::string battlerName = game.actorBattlerName(member.id);
                const fs::path actorPath = game.resolveAsset(
                    "sv_actors", battlerName);
                SDL_Texture* actorTexture = textureFor(actorPath);
                const auto actorEntry = textureCache_.find(
                    actorPath.lexically_normal().string());
                const BattleSpritePoint home = frontViewActorHome(
                    playback.targetIndex);
                centerX = home.x;
                centerY = home.y;
                if (actorTexture && actorEntry != textureCache_.end() &&
                    actorEntry->second.height >= 6) {
                    const auto packed=actorAtlases_.find(actorPath.lexically_normal().string());
                    targetHeight=packed==actorAtlases_.end()?actorEntry->second.height/6.0:packed->second.frameHeight;
                }
            }
            if (position == 0) centerY -= targetHeight;
            else if (position == 1) centerY -= targetHeight * 0.5;
        } else {
            double x=playback.x,y=playback.y,targetHeight=48,shift=0;
            std::string characterName;
            if(playback.targetIndex<0) {
                x=game.playerRenderX();y=game.playerRenderY();characterName=game.playerCharacterName();
            } else {
                const auto& events=game.map().runtimeEvents;
                const auto event=std::find_if(events.begin(),events.end(),[&](const MapEvent& e){return e.id()==playback.targetIndex;});
                if(event!=events.end()) {
                    x=event->renderX();y=event->renderY();
                    const auto* page=game.cachedSelectedPage(*event);
                    if(page && jInt(objectValue(*page,"image"),"tileId")==0)
                        characterName=jString(objectValue(event->data,"_routeImage"),"characterName",jString(objectValue(*page,"image"),"characterName"));
                }
            }
            if(!characterName.empty()) {
                if(auto* entry=characterTextureEntry(game,characterName))
                    targetHeight=entry->height/(characterName.front()=='$'?4.0:8.0);
                shift=mode7_.enabled?0:characterShiftY(characterName);
            }
            centerX = game.map().nearX(x,game.playerRenderX()) * 48.0 + 24.0 - ox;
            centerY = game.map().nearY(y,game.playerRenderY()) * 48.0 + 48.0 - shift - oy;
            if (position == 0) centerY -= targetHeight;
            else if (position == 1) centerY -= targetHeight*0.5;
        }

        const std::array<std::string, 2> sheetNames{{
            jString(animation, "animation1Name"),
            jString(animation, "animation2Name")
        }};
        for (const Json& cell : cells) {
            if (!cell.is_array() || cell.size() < 8) continue;
            const int pattern = static_cast<int>(numberAt(cell, 0, -1.0));
            if (pattern < 0 || pattern >= 200) continue;
            const int sheetIndex = pattern >= 100 ? 1 : 0;
            const int hue=jInt(animation,sheetIndex==0?"animation1Hue":"animation2Hue");
            const Uint8 opacity=static_cast<Uint8>(std::clamp(numberAt(cell,6,255.0),0.0,255.0));
            const int blend=static_cast<int>(numberAt(cell,7));
            const std::string& sheetName =
                sheetNames[static_cast<std::size_t>(sheetIndex)];
            if (sheetName.empty()) continue;
            const fs::path sheetPath = game.resolveAsset(
                "animations", sheetName);
            const std::string sheetKey=sheetPath.lexically_normal().string();
            const auto atlas=battle?battleAnimationAtlases_.find(sheetKey):battleAnimationAtlases_.end();
            const std::string& residentKey=atlas==battleAnimationAtlases_.end()?sheetKey:atlas->second.key;
            const bool transformed=!battle && (hue%360!=0 || blend==2);
            TextureEntry* resident=transformed?animationCellTexture(sheetPath,pattern%100,hue,blend==2?opacity:-1):
                textureEntryForKey(residentKey);
            SDL_Texture* sheet=resident?resident->texture:nullptr;
            if (!sheet || !resident) continue;

            const int cellIndex = pattern % 100;
            const int sourceX = transformed?0:atlas==battleAnimationAtlases_.end()?(cellIndex % 5) * 192:atlas->second.cells[cellIndex].x;
            const int sourceY = transformed?0:atlas==battleAnimationAtlases_.end()?(cellIndex / 5) * 192:atlas->second.cells[cellIndex].y;
            const auto packed=battle?actorAtlases_.find(residentKey):actorAtlases_.end();
            const SpriteFrame* cropped=nullptr;
            if(packed!=actorAtlases_.end() && atlas!=battleAnimationAtlases_.end()) {
                if(atlas->second.cells[cellIndex].w==0) continue;
                const int index=sourceY/192*5+sourceX/192;
                if(index>=static_cast<int>(packed->second.frames.size())) continue;
                cropped=&packed->second.frames[index];
                if(cropped->source.w==0 || cropped->source.h==0) continue;
            } else if (sourceX + 192 > resident->width ||
                sourceY + 192 > resident->height) continue;

            double offsetX = numberAt(cell, 1);
            double offsetY = numberAt(cell, 2);
            const double scale = std::max(0.0, numberAt(cell, 3, 100.0)) / 100.0;
            double angle = numberAt(cell, 4);
            SDL_RendererFlip flip = numberAt(cell, 5) != 0.0
                ? SDL_FLIP_HORIZONTAL : SDL_FLIP_NONE;
            if (playback.mirror) {
                offsetX = -offsetX;
                angle = -angle;
                flip = flip == SDL_FLIP_NONE
                    ? SDL_FLIP_HORIZONTAL : SDL_FLIP_NONE;
            }
            if (scale <= 0.0) continue;
            const int width = std::max(1, static_cast<int>(
                std::lround(192.0 * scale)));
            const int height = std::max(1, static_cast<int>(
                std::lround(192.0 * scale)));
            const SDL_Rect source{sourceX, sourceY, 192, 192};
            const SDL_Rect destination{
                static_cast<int>(std::lround(centerX + offsetX - width * 0.5)),
                static_cast<int>(std::lround(centerY + offsetY - height * 0.5)),
                width, height
            };
            const SDL_BlendMode blendMode = blend == 1
                ? SDL_BLENDMODE_ADD : blend == 2 ? SDL_BLENDMODE_MOD
                : SDL_BLENDMODE_BLEND;
            SDL_SetTextureAlphaMod(sheet, transformed && blend==2?255:opacity);
            SDL_SetTextureBlendMode(sheet, blendMode);
            if(cropped) {
                const float sx=width/192.0f,sy=height/192.0f;
                const int left=flip==SDL_FLIP_HORIZONTAL?192-cropped->offset.x-cropped->source.w:cropped->offset.x;
                const SDL_FRect target{destination.x+left*sx,destination.y+cropped->offset.y*sy,
                    cropped->source.w*sx,cropped->source.h*sy};
                // Rotate around the original 192px cell center, including its
                // transparent margin. Mirroring also reflects that margin.
                const SDL_FPoint origin{destination.x+destination.w/2.0f-target.x,
                    destination.y+destination.h/2.0f-target.y};
                SDL_RenderCopyExF(renderer_,sheet,&cropped->source,&target,angle,&origin,flip);
            } else SDL_RenderCopyEx(renderer_, sheet, &source, &destination, angle,
                                   nullptr, flip);
            SDL_SetTextureAlphaMod(sheet, 255);
            SDL_SetTextureBlendMode(sheet, SDL_BLENDMODE_BLEND);
        }
    }
}

void Renderer::drawAnimationScreenFlashes(const Game& game, bool battle) {
    const int width = battle ? kBattleViewportWidth : nativeMapSceneThisFrame_ ? kMvScreenWidth : kLogicalWidth;
    const int height = battle ? kBattleViewportHeight : nativeMapSceneThisFrame_ ? kMvScreenHeight : kLogicalHeight;
    for (const AnimationPlayback& playback : game.activeAnimations()) {
        if (playback.battle != battle ||
            (!battle && playback.mapId != game.mapId())) continue;
        const Json& animation = arrayAt(game.database("Animations"),
            static_cast<std::size_t>(std::max(0, playback.animationId)));
        for (const Json& timing : objectValue(animation, "timings")) {
            if (!animationTimingActive(playback, timing, 2)) continue;
            const Json& color = objectValue(timing, "flashColor");
            if (!color.is_array() || color.size() < 4) continue;
            const double startFrame =
                static_cast<double>(jInt(timing, "frame", -1)) * 4.0 + 1.0;
            const double duration =
                static_cast<double>(jInt(timing, "flashDuration")) * 4.0;
            const double remaining = startFrame + duration -
                playback.elapsedFrames;
            const Uint8 alpha = static_cast<Uint8>(std::lround(
                std::clamp(static_cast<double>(intAt(color, 3)) *
                    remaining / duration, 0.0, 255.0)));
            if (alpha == 0) continue;
            SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
            SDL_SetRenderDrawColor(renderer_,
                static_cast<Uint8>(std::clamp(intAt(color, 0), 0, 255)),
                static_cast<Uint8>(std::clamp(intAt(color, 1), 0, 255)),
                static_cast<Uint8>(std::clamp(intAt(color, 2), 0, 255)),
                alpha);
            const SDL_Rect full{0, 0, width, height};
            SDL_RenderFillRect(renderer_, &full);
        }
    }
    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
}

void Renderer::drawVisibilityRange(const Game& game, int playerX, int playerY) {
    if (!game.visibilityRangePluginEnabled()) return;
    const std::string imageName = jString(game.pluginState(), "visibilityRange");
    const auto opacity = static_cast<Uint8>(std::clamp(
        game.variableValue(game.visibilityRangeOpacityVariable()), 0, 255));
    if (imageName.empty() || opacity == 0) return;

    const fs::path path = game.resolveAsset("system", imageName);
    const std::string key = path.lexically_normal().string();
    if (key != visibilityRangeTextureKey_) {
        visibilityRangeTextureKey_ = key;
        if (visibilityRangeTexture_) SDL_DestroyTexture(visibilityRangeTexture_);
        visibilityRangeTexture_ = nullptr;
#if TERMINA_HAS_SDL_IMAGE
        SDL_Surface* loaded = loadAssetSurface(path.string());
        if (!loaded) {
            std::cerr << "[Termina visibility range] Could not load "
                      << path.string() << ": " << IMG_GetError() << '\n';
            return;
        }
        SDL_Surface* source = SDL_ConvertSurfaceFormat(loaded, SDL_PIXELFORMAT_RGBA32, 0);
        SDL_FreeSurface(loaded);
        if (!source) return;
        Uint32 corner = 0;
        std::memcpy(&corner, source->pixels, sizeof(corner));
        auto& fill = visibilityRangeFill_;
        SDL_GetRGB(corner, source->format, &fill.r, &fill.g, &fill.b);
        visibilityRangeTexture_ = SDL_CreateTextureFromSurface(renderer_, source);
        SDL_FreeSurface(source);
        if (visibilityRangeTexture_)
            SDL_SetTextureBlendMode(visibilityRangeTexture_, SDL_BLENDMODE_BLEND);
#endif
    }
    if (!visibilityRangeTexture_) return;

    int sourceW = 0, sourceH = 0;
    if (SDL_QueryTexture(visibilityRangeTexture_, nullptr, nullptr, &sourceW, &sourceH) != 0) return;
    const double zoom = std::clamp(
        game.variableValue(game.visibilityRangeZoomVariable()) * 0.01 + 0.5, 0.5, 8.0);
    const int maskW = std::max(1, static_cast<int>(std::lround(sourceW * zoom)));
    const int maskH = std::max(1, static_cast<int>(std::lround(sourceH * zoom)));
    const SDL_Rect destination{playerX - maskW / 2, playerY - maskH / 2, maskW, maskH};

    // Galv clears the bitmap rectangle out of its solid surround before
    // drawing it. Keep the regions disjoint so opacity is applied only once.
    const int width = nativeMapSceneThisFrame_ ? kMvScreenWidth : kLogicalWidth;
    const int height = nativeMapSceneThisFrame_ ? kMvScreenHeight : kLogicalHeight;
    const int left = std::clamp(destination.x, 0, width);
    const int right = std::clamp(destination.x + maskW, 0, width);
    const int top = std::clamp(destination.y, 0, height);
    const int bottom = std::clamp(destination.y + maskH, 0, height);
    SDL_Color fill = visibilityRangeFill_;
    fill.a = opacity;
    fillRect(0, 0, width, top, fill);
    fillRect(0, bottom, width, height - bottom, fill);
    fillRect(0, top, left, bottom - top, fill);
    fillRect(right, top, width - right, bottom - top, fill);
    SDL_SetTextureAlphaMod(visibilityRangeTexture_, opacity);
    SDL_RenderCopy(renderer_, visibilityRangeTexture_, nullptr, &destination);
    SDL_SetTextureAlphaMod(visibilityRangeTexture_, 255);
}

void Renderer::drawMapLayer(const Game& game, const Json& layer, int ox, int oy) {
    const int width=nativeMapSceneThisFrame_?kMvScreenWidth:kLogicalWidth;
    const int height=nativeMapSceneThisFrame_?kMvScreenHeight:kLogicalHeight;
    const Uint32 ticks = SDL_GetTicks();
    const bool isStatic = jBool(layer, "static", false);
    const std::string graphic = jString(layer, "graphic");
    const fs::path path = game.resolveAsset("layers", graphic);
    SDL_Texture* texture = textureFor(path);
    if (!texture) return;
    auto tex = textureCache_.find(path.lexically_normal().string());
    if (tex == textureCache_.end() || tex->second.width <= 0 || tex->second.height <= 0) return;
    const int opacity = std::clamp(jInt(layer, "opacity", 255), 0, 255);
    const int blend = jInt(layer, "blend", 0);
    SDL_BlendMode mode = blend == 1 ? SDL_BLENDMODE_ADD : blend == 2 ? SDL_BLENDMODE_MOD : SDL_BLENDMODE_BLEND;
    SDL_SetTextureAlphaMod(texture, static_cast<Uint8>(opacity));
    SDL_SetTextureBlendMode(texture, mode);
    const int w = tex->second.width, h = tex->second.height;
    if (isNamedScreenOverlay(graphic)) {
        const double scaleX = jDouble(layer, "scaleX", 100.0) / 100.0;
        const double scaleY = jDouble(layer, "scaleY", 100.0) / 100.0;
        const int destinationWidth = std::max(1, static_cast<int>(
            std::lround(width * std::abs(scaleX))));
        const int destinationHeight = std::max(1, static_cast<int>(
            std::lround(h * std::abs(scaleY))));
        const SDL_Rect destination{
            (width - destinationWidth) / 2,
            (height - destinationHeight) / 2,
            destinationWidth, destinationHeight
        };
        SDL_RendererFlip flip = SDL_FLIP_NONE;
        if (scaleX < 0) flip = static_cast<SDL_RendererFlip>(
            flip | SDL_FLIP_HORIZONTAL);
        if (scaleY < 0) flip = static_cast<SDL_RendererFlip>(
            flip | SDL_FLIP_VERTICAL);
        SDL_RenderCopyEx(renderer_, texture, nullptr, &destination, 0.0,
                         nullptr, flip);
    } else if (!isStatic && isViewportSizedLayer(layer, w, h)) {
        const SDL_Rect destination{0, 0, width, height};
        SDL_RenderCopy(renderer_, texture, nullptr, &destination);
    } else if (isStatic) {
        const double ax = std::clamp(jDouble(layer, "xa"), 0.0, 1.0);
        const double ay = std::clamp(jDouble(layer, "ya"), 0.0, 1.0);
        // Static Galv layers are anchored to the map, not the viewport.
        const int x = jInt(layer, "x") - ox - static_cast<int>(w * ax);
        const int y = jInt(layer, "y") - oy - static_cast<int>(h * ay);
        SDL_Rect dst{x, y, w, h};
        SDL_RenderCopy(renderer_, texture, nullptr, &dst);
    } else {
        const double elapsed = static_cast<double>(ticks) / 1000.0;
        const double sx = ox + elapsed * jDouble(layer, "xspeed") * 60.0 + (ox / 48) * jDouble(layer, "xshift");
        const double sy = oy + elapsed * jDouble(layer, "yspeed") * 60.0 + (oy / 48) * jDouble(layer, "yshift");
        const int startX = -static_cast<int>(std::fmod(sx, static_cast<double>(w))) - w;
        const int startY = -static_cast<int>(std::fmod(sy, static_cast<double>(h))) - h;
        for (int y = startY; y < height; y += h)
            for (int x = startX; x < width; x += w) {
            SDL_Rect dst{x, y, w, h}; SDL_RenderCopy(renderer_, texture, nullptr, &dst);
        }
    }
    SDL_SetTextureAlphaMod(texture, 255);
    SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
}

void Renderer::drawBattleLayer(const Game& game, const Json& layer) {
    const std::string graphic = jString(layer, "graphic");
    const fs::path path = game.resolveAsset("layers", graphic);
    SDL_Texture* texture = textureFor(path);
    const auto entry = textureCache_.find(path.lexically_normal().string());
    if (!texture || entry == textureCache_.end() ||
        entry->second.width <= 0 || entry->second.height <= 0) return;

    const int width = entry->second.width;
    const int height = entry->second.height;
    const int opacity = std::clamp(jInt(layer, "opacity", 255), 0, 255);
    const int blend = jInt(layer, "blend", 0);
    const SDL_BlendMode mode = blend == 1 ? SDL_BLENDMODE_ADD
        : blend == 2 ? SDL_BLENDMODE_MOD : SDL_BLENDMODE_BLEND;
    SDL_SetTextureAlphaMod(texture, static_cast<Uint8>(opacity));
    SDL_SetTextureBlendMode(texture, mode);
    if (isNamedScreenOverlay(graphic)) {
        const double scaleX = jDouble(layer, "scaleX", 100.0) / 100.0;
        const double scaleY = jDouble(layer, "scaleY", 100.0) / 100.0;
        const int destinationWidth = std::max(1, static_cast<int>(
            std::lround(width * std::abs(scaleX))));
        const int destinationHeight = std::max(1, static_cast<int>(
            std::lround(height * std::abs(scaleY))));
        const SDL_Rect destination{
            (kBattleViewportWidth - destinationWidth) / 2,
            (kBattleViewportHeight - destinationHeight) / 2,
            destinationWidth, destinationHeight
        };
        SDL_RendererFlip flip = SDL_FLIP_NONE;
        if (scaleX < 0) flip = static_cast<SDL_RendererFlip>(
            flip | SDL_FLIP_HORIZONTAL);
        if (scaleY < 0) flip = static_cast<SDL_RendererFlip>(
            flip | SDL_FLIP_VERTICAL);
        SDL_RenderCopyEx(renderer_, texture, nullptr, &destination, 0.0,
                         nullptr, flip);
    } else if (isViewportSizedLayer(layer, width, height)) {
        const SDL_Rect destination{0, 0, kBattleViewportWidth,
                                   kBattleViewportHeight};
        SDL_RenderCopy(renderer_, texture, nullptr, &destination);
    } else {
        const double elapsed = static_cast<double>(SDL_GetTicks()) / 1000.0;
        const double offsetX = elapsed * jDouble(layer, "xspeed") * 60.0;
        const double offsetY = elapsed * jDouble(layer, "yspeed") * 60.0;
        const int startX = -static_cast<int>(std::fmod(
            offsetX, static_cast<double>(width))) - width;
        const int startY = -static_cast<int>(std::fmod(
            offsetY, static_cast<double>(height))) - height;
        for (int y = startY; y < kBattleViewportHeight; y += height) {
            for (int x = startX; x < kBattleViewportWidth; x += width) {
                const SDL_Rect destination{x, y, width, height};
                SDL_RenderCopy(renderer_, texture, nullptr, &destination);
            }
        }
    }
    SDL_SetTextureAlphaMod(texture, 255);
    SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
}

SDL_Texture* Renderer::composePictureTone(SDL_Texture* texture, const SDL_Rect& source,
                                         const Json& tone) {
    if (!tone.is_array()) return texture;
    std::array<int, 3> rgb{};
    for (std::size_t i = 0; i < rgb.size(); ++i) rgb[i] = std::clamp(intAt(tone, i), -255, 255);
    if (rgb == std::array<int, 3>{}) return texture;
    if (pictureToneSource_ == texture && pictureToneRgb_ == rgb) return pictureToneTexture_;
    if (source.w > pictureToneWidth_ || source.h > pictureToneHeight_) {
        const int width = std::max(source.w, pictureToneWidth_);
        const int height = std::max(source.h, pictureToneHeight_);
        SDL_Texture* target = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_RGBA8888,
            SDL_TEXTUREACCESS_TARGET, width, height);
        if (!target) return texture;
        if (pictureToneTexture_) SDL_DestroyTexture(pictureToneTexture_);
        pictureToneTexture_ = target;
        pictureToneWidth_ = width;
        pictureToneHeight_ = height;
    }
    SDL_Texture* previous = SDL_GetRenderTarget(renderer_);
    SDL_Rect viewport{}, clip{};
    SDL_RenderGetViewport(renderer_, &viewport);
    SDL_RenderGetClipRect(renderer_, &clip);
    const bool clipped = SDL_RenderIsClipEnabled(renderer_);
    float sx, sy;
    SDL_RenderGetScale(renderer_, &sx, &sy);
    if (SDL_SetRenderTarget(renderer_, pictureToneTexture_) != 0) return texture;
    pictureToneSource_ = nullptr;
    SDL_RenderSetScale(renderer_, 1, 1);
    SDL_RenderSetViewport(renderer_, nullptr);
    SDL_RenderSetClipRect(renderer_, nullptr);
    SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_NONE);
    const bool copied = SDL_RenderCopy(renderer_, texture, &source, &source) == 0;
    SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
    // SDL's ADD preset changes RGB and preserves the destination alpha.
    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_ADD);
    SDL_SetRenderDrawColor(renderer_, std::max(0, rgb[0]), std::max(0, rgb[1]), std::max(0, rgb[2]), 255);
    SDL_RenderFillRect(renderer_, &source);
    if (std::any_of(rgb.begin(), rgb.end(), [](int value) { return value < 0; })) {
        const SDL_BlendMode subtract = SDL_ComposeCustomBlendMode(
            SDL_BLENDFACTOR_ONE, SDL_BLENDFACTOR_ONE, SDL_BLENDOPERATION_REV_SUBTRACT,
            SDL_BLENDFACTOR_ZERO, SDL_BLENDFACTOR_ONE, SDL_BLENDOPERATION_ADD);
        if (SDL_SetRenderDrawBlendMode(renderer_, subtract) == 0) {
            SDL_SetRenderDrawColor(renderer_, -std::min(0, rgb[0]), -std::min(0, rgb[1]), -std::min(0, rgb[2]), 255);
            SDL_RenderFillRect(renderer_, &source);
        }
    }
    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
    SDL_SetRenderTarget(renderer_, previous);
    if (previous) {
        SDL_RenderSetScale(renderer_, sx, sy);
        SDL_RenderSetViewport(renderer_, &viewport);
        SDL_RenderSetClipRect(renderer_, clipped ? &clip : nullptr);
    }
    if (copied) {
        pictureToneSource_ = texture;
        pictureToneRgb_ = rgb;
    }
    return copied ? pictureToneTexture_ : texture;
}

void Renderer::drawPictures(const Game& game) {
    const Json& pictures = game.screenPictures();
    if (!pictures.is_object()) return;
    auto& orderedPictures = orderedPictureScratch_;
    orderedPictures.clear();
    orderedPictures.reserve(pictures.size());
    for (auto it = pictures.begin(); it != pictures.end(); ++it) {
        int pictureId = 0;
        const char* begin = it.key().data();
        const char* end = begin + it.key().size();
        const auto parsed = std::from_chars(begin, end, pictureId);
        if (parsed.ec == std::errc{} && parsed.ptr == end) {
            orderedPictures.emplace_back(pictureId, &it.value());
        }
    }
    std::sort(orderedPictures.begin(), orderedPictures.end(),
        [](const auto& a, const auto& b) { return a.first < b.first; });

    const bool reading = game.bookReadingActive();
    bool scenePicture = !reading && !game.battleState().active &&
        game.menuPage() == MenuPage::Closed && !nativeMapSceneThisFrame_;
    if (scenePicture) {
        scenePicture = false;
        for (const auto& [pictureId, picturePtr] : orderedPictures) {
            (void)pictureId;
            const Json& picture = *picturePtr;
            const std::string name = jString(picture, "name");
            if (name.empty() || isScreenFillPicture(name) ||
                jInt(picture, "opacity", 255) <= 0 ||
                jInt(picture, "scaleX", 100) == 0 ||
                jInt(picture, "scaleY", 100) == 0) continue;
            const TextureEntry* texture = pictureTextureEntry(game, name);
            if (texture && texture->width == kMvScreenWidth &&
                texture->height == kMvScreenHeight) {
                scenePicture = true;
                break;
            }
        }
    }

    SDL_Rect previousViewport{};
    SDL_RenderGetViewport(renderer_, &previousViewport);
    bool scenePictureViewport = false;
    if (scenePicture) {
        if (setNativeSceneViewport(kMvScreenWidth, kMvScreenHeight,
                                   "picture scene")) {
            scenePictureViewport = true;
            letterboxedPictureSceneThisFrame_ = true;
        }
    }

    // MV creates picture sprites in ascending pictureId order; later IDs render above earlier IDs.
    for (const auto& [pictureId, picturePtr] : orderedPictures) {
        (void)pictureId;
        const Json& picture = *picturePtr;
        const std::string name = jString(picture, "name");
        // Map155 transitions the warning through a separate black overlay.
        if(game.mapId()==161 && lowercase(name)=="black1")continue;
        const int opacity = !game.battleState().active &&
            game.mapId() == kCharacterIntroMapId &&
            lowercase(name) == "disclaimer1"
                ? 255
                : std::clamp(jInt(picture, "opacity", 255), 0, 255);
        if (!game.battleState().active &&
            game.mapId() == kCharacterIntroMapId &&
            lowercase(name) == "blackscreen") {
            continue;
        }
        TextureEntry* tex = pictureTextureEntry(game, name);
        if (!tex || !tex->texture || tex->width <= 0 || tex->height <= 0)
            continue;
        SDL_Texture* texture = tex->texture;
        const double sx = jInt(picture, "scaleX", 100) / 100.0;
        const double sy = jInt(picture, "scaleY", 100) / 100.0;
        if((game.mapId()==154 || game.mapId()==161) && lowercase(name)=="blackscreen" &&
            jInt(picture,"x")==0 && jInt(picture,"y")==0 && jInt(picture,"origin")==0 && sx>=1 && sy>=1) {
            // A semantic full-screen black curtain must not leave a rounding
            // seam when SDL scales the native 816px scene to a physical window.
            SDL_SetRenderDrawBlendMode(renderer_,SDL_BLENDMODE_BLEND);
            SDL_SetRenderDrawColor(renderer_,0,0,0,static_cast<Uint8>(opacity));
            fillActiveViewport(renderer_);
            continue;
        }
        const bool fillMapViewport = !scenePictureViewport && !nativeMapSceneThisFrame_ &&
            !game.battleState().active &&
            isScreenFillPicture(name);
        const double documentScale = reading && !fillMapViewport
            ? static_cast<double>(kLogicalHeight) / kMvScreenHeight : 1.0;
        const double documentOffsetX = reading && !fillMapViewport
            ? (kLogicalWidth - kMvScreenWidth * documentScale) / 2.0 : 0.0;
        const double viewportScaleX = fillMapViewport
            ? static_cast<double>(kLogicalWidth) / tex->width
            : 1.0;
        const int w = std::max(1, static_cast<int>(std::lround(
            tex->width * std::abs(sx) * viewportScaleX * documentScale)));
        const int h = std::max(1, static_cast<int>(std::lround(
            tex->height * std::abs(sy) * documentScale)));
        const int origin = jInt(picture, "origin");
        const int characterIntroOffsetX =
            isCharacterIntroInfoFieldPicture(game, name)
                && !nativeMapSceneThisFrame_ ? (kLogicalWidth - kMenuCanvasWidth) / 2 : 0;
        const int x = fillMapViewport
            ? (kLogicalWidth - w) / 2
            : static_cast<int>(std::lround(jInt(picture, "x") * documentScale + documentOffsetX)) - (origin == 1 ? w / 2 : 0) +
                characterIntroOffsetX;
        const int y = fillMapViewport
            ? (kLogicalHeight - h) / 2
            : static_cast<int>(std::lround(jInt(picture, "y") * documentScale)) - (origin == 1 ? h / 2 : 0);
        const SDL_Rect dst{x, y, w, h};
        const int blend = jInt(picture, "blendMode");
        SDL_BlendMode mode = blend == 1 ? SDL_BLENDMODE_ADD : blend == 2 ? SDL_BLENDMODE_MOD : SDL_BLENDMODE_BLEND;
        SDL_RendererFlip flip = SDL_FLIP_NONE;
        if (sx < 0) flip = static_cast<SDL_RendererFlip>(flip | SDL_FLIP_HORIZONTAL);
        if (sy < 0) flip = static_cast<SDL_RendererFlip>(flip | SDL_FLIP_VERTICAL);
        const SDL_Rect source{0, 0, tex->width, tex->height};
        texture = composePictureTone(texture, source, objectValue(picture, "tone"));
        SDL_SetTextureAlphaMod(texture, static_cast<Uint8>(opacity));
        SDL_SetTextureBlendMode(texture, mode);
        SDL_RenderCopyEx(renderer_, texture, &source, &dst, jDouble(picture, "angle", 0.0), nullptr, flip);
        SDL_SetTextureAlphaMod(texture, 255);
        SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
    }
    if (scenePictureViewport) {
        if (restoreNativeSceneViewport("picture scene") &&
            SDL_RenderSetViewport(renderer_, &previousViewport) != 0) {
            std::cerr << "[Termina letterbox] Could not restore the map "
                         "viewport: " << SDL_GetError() << '\n';
        }
    }
}

void Renderer::drawCharacterIntroBlackScreen(const Game& game) {
    if (game.battleState().active || game.mapId() != kCharacterIntroMapId) {
        characterIntroBlackTransitionPending_ = false;
        return;
    }
    const Json& pictures = objectValue(game.pluginState(), "pictures");
    const bool waitingForFirstWarning =
        game.variableValue(kCharacterIntroProgressVariableId) == 0 &&
        (!pictures.is_object() || pictures.empty());
    if (!pictures.is_object()) {
        if (characterIntroBlackTransitionPending_ || waitingForFirstWarning) {
            SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
            fillRect(0, 0, kMvScreenWidth + 1, kMvScreenHeight,
                     SDL_Color{0, 0, 0, 255});
        }
        return;
    }
    const Json* disclaimer = nullptr;
    int blackScreenOpacity = -1;
    int highestPictureId = std::numeric_limits<int>::min();
    for (auto it = pictures.begin(); it != pictures.end(); ++it) {
        int pictureId = 0;
        const char* begin = it.key().data();
        const char* end = begin + it.key().size();
        const auto parsed = std::from_chars(begin, end, pictureId);
        if (parsed.ec != std::errc{} || parsed.ptr != end) continue;
        const std::string name = lowercase(jString(it.value(), "name"));
        if (name == "disclaimer1") disclaimer = &it.value();
        if (name == "blackscreen" && pictureId >= highestPictureId) {
            highestPictureId = pictureId;
            blackScreenOpacity = std::clamp(
                jInt(it.value(), "opacity", 255), 0, 255);
        }
    }
    int opacity = 0;
    if (disclaimer) {
        const int pictureOpacity = std::clamp(
            jInt(*disclaimer, "opacity", 255), 0, 255);
        const Json target = objectValue(*disclaimer, "_moveTarget");
        const bool fadingOut = target.is_object() &&
            target.contains("opacity") && jInt(target, "opacity") <= 0;
        if (fadingOut) {
            // The warning stays solid while its authored opacity drives the overlay.
            characterIntroBlackTransitionPending_ = true;
            opacity = 255 - pictureOpacity;
        } else if (characterIntroBlackTransitionPending_ || waitingForFirstWarning) {
            opacity = 255;
        }
    } else if (characterIntroBlackTransitionPending_ || waitingForFirstWarning) {
        opacity = 255;
    }
    if (blackScreenOpacity >= 0) {
        opacity = blackScreenOpacity;
        characterIntroBlackTransitionPending_ = false;
    }
    if (opacity <= 0) return;
    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
    fillRect(0, 0, kMvScreenWidth + 1, kMvScreenHeight,
             SDL_Color{0, 0, 0, static_cast<Uint8>(
                 std::clamp(opacity, 0, 255))});
}

void Renderer::drawLighting(const Game& game, int ox, int oy) {
    if (!game.map().terraxLightingAuthored ||
        !jBool(objectValue(game.pluginState(), "lighting"), "enabled", false)) return;
    if (lightingGpuEnabled_ && !lightingGpuFailed_ && SDL_RenderTargetSupported(renderer_)) {
        try {
            drawGpuLighting(game, ox, oy);
            return;
        } catch (const std::exception& error) {
            lightingGpuFailed_ = true;
            writeStartupLog(std::string("[Termina lighting] GPU path unavailable; using CPU fallback: ") + error.what());
        }
    }
    drawCpuLighting(game, ox, oy);
}

void Renderer::collectLightingSources(const Game& game, int ox, int oy) {
    const Json& lighting=objectValue(game.pluginState(), "lighting");
        lightingSources_.clear();
        lightingMapSources_.clear();
        lightingScreenSources_.clear();
        const auto addLight = [](std::vector<LightingSource>& sources,
                                 double x, double y, double radius,
                                 bool fire, int eventId, SDL_Color color) {
            sources.push_back({
                static_cast<float>(x),
                static_cast<float>(y),
                static_cast<float>(radius),
                eventId,
                fire, color
            });
        };

        const double playerRadius = jDouble(
            lighting, "radius", game.terraxPlayerLightRadius());
        const double playerRenderRadius = std::floor(playerRadius);
        if (playerRenderRadius > 0.0) {
            addLight(lightingSources_,
                game.playerRenderX() * 48.0 + 24.0,
                game.playerRenderY() * 48.0 + 24.0,
                playerRenderRadius, jBool(objectValue(game.pluginState(),"fire"),"enabled"), 0,
                parseHexColor(jString(lighting,"playerColor","#FFFFFF")));
        }

        const auto& events=game.map().runtimeEvents;
        if(lightingEventsBase_!=events.data() || lightingEventsSize_!=events.size() || lightingEventsMap_!=game.mapId()) {
            lightingEventIndices_.clear();
            for(std::size_t i=0;i<events.size();++i)
                if(events[i].data.contains("_terraLight"))lightingEventIndices_.push_back(i);
            lightingEventsBase_=events.data();lightingEventsSize_=events.size();lightingEventsMap_=game.mapId();
        }
        for (const auto index : lightingEventIndices_) {
            const auto& event=events[index];
            if (!game.eventLightEnabled(event)) continue;
            const Json& light = objectValue(event.data, "_terraLight");
            if (!light.is_object()) continue;
            const double radius = jDouble(light, "radius", 0.0);
            if (radius <= 0.0) continue;
            const auto kind = light.find("kind");
            const bool fire = kind != light.end() && kind->is_string() &&
                kind->get_ref<const std::string&>() == "fire";
            const bool moving = event.isMoving() || game.map().loopX() || game.map().loopY();
            const double lightX = game.map().nearX(event.renderX(),game.playerRenderX()) * 48.0 + 24.0;
            const double lightY = game.map().nearY(event.renderY(),game.playerRenderY()) * 48.0 + 24.0;
            const double effectiveRadius = radius;
            constexpr int filterMargin = kLightingMaskScale * 2;
            if (lightingCullSources_ &&
                (lightX + effectiveRadius < ox - filterMargin ||
                 lightY + effectiveRadius < oy - filterMargin ||
                 lightX - effectiveRadius > ox + kLogicalWidth + filterMargin ||
                 lightY - effectiveRadius > oy + kLogicalHeight + filterMargin))
                continue;
            const auto& overrides=objectValue(lighting,"colors");
            const auto key=std::to_string(jInt(light,"id"));
            const auto overrideColor=overrides.find(key);
            const auto color=overrideColor!=overrides.end() && overrideColor->is_string()
                ? parseHexColor(overrideColor->get_ref<const std::string&>())
                : parseHexColor(jString(light,"color","#FFFFFF"));
            addLight((moving || fire) ? lightingSources_ : lightingMapSources_,
                lightX, lightY, radius, fire, event.id(),color);
        }

        Uint32 fireAnimationFrame = 0;
        const bool hasFireLight = std::any_of(
            lightingSources_.begin(), lightingSources_.end(),
            [](const LightingSource& source) { return source.fire; });
        if (hasFireLight) fireAnimationFrame = SDL_GetTicks() / 125;
        const auto fireRadius = [&game, fireAnimationFrame](
            const LightingSource& source) {
            std::uint32_t random = fireAnimationFrame ^
                (static_cast<std::uint32_t>(source.eventId) * 0x9E3779B9u) ^
                (static_cast<std::uint32_t>(game.map().id) * 0x85EBCA6Bu);
            random ^= random >> 16;
            random *= 0x7FEB352Du;
            random ^= random >> 15;
            random *= 0x846CA68Bu;
            random ^= random >> 16;
            if ((random & 7u) != 0) return source.radius;
            const float radiusShift =
                static_cast<float>(1u + ((random >> 8) % 7u));
            return std::max(0.0f, source.radius - radiusShift);
        };
        for (LightingSource& source : lightingSources_) {
            if (source.fire) source.radius = fireRadius(source);
        }

}
void Renderer::drawGpuLighting(const Game& game, int ox, int oy) {
    const Json& lighting = objectValue(game.pluginState(), "lighting");
    if (game.map().terraxLightingAuthored &&
        jBool(lighting, "enabled", false)) {
        constexpr int maskWidth = kLightingMaskWidth;
        constexpr int maskHeight = kLightingMaskHeight;
        constexpr int radialTextureSize = 300;

        collectLightingSources(game, ox, oy);
        // Reuse the visible mask until a source or the camera changes.
        std::uint64_t maskKey=1469598103934665603ULL;
        const auto mix=[&](std::uint64_t value){maskKey^=value;maskKey*=1099511628211ULL;};
        mix(game.mapId());mix(static_cast<std::uint32_t>(ox));mix(static_cast<std::uint32_t>(oy));
        for(const auto* sources:{&lightingSources_,&lightingMapSources_}) {
            mix(sources->size());
            for(const auto& source:*sources) {
                for(float value:{source.x,source.y,source.radius}) {std::uint32_t bits;std::memcpy(&bits,&value,sizeof(bits));mix(bits);}
                mix((static_cast<std::uint32_t>(source.color.r)<<16) | (static_cast<std::uint32_t>(source.color.g)<<8) | source.color.b);
            }
        }
        if(lightingGpuValid_ && lightingGpuKey_==maskKey && lightingGpuMaskTexture_) {
            const SDL_Rect destination{0,0,kLogicalWidth,kLogicalHeight};
            if(SDL_RenderCopy(renderer_,lightingGpuMaskTexture_,nullptr,&destination)!=0)throw std::runtime_error(SDL_GetError());
            return;
        }

        // Keep in-flight display frames from reading the same target we are
        // about to overwrite. Three small targets cost less than 400 KiB.
        lightingGpuMaskIndex_=(lightingGpuMaskIndex_+1)%lightingGpuMasks_.size();
        lightingGpuMaskTexture_=lightingGpuMasks_[lightingGpuMaskIndex_];
        if (!SDL_RenderTargetSupported(renderer_)) {
            throw std::runtime_error(
                "[Termina lighting] SDL renderer does not support target textures.");
        }
        if (!lightingGpuMaskTexture_) {
            lightingGpuMaskTexture_ = SDL_CreateTexture(
                renderer_, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_TARGET,
                maskWidth, maskHeight);
            if (!lightingGpuMaskTexture_) {
                throw std::runtime_error(
                    std::string("[Termina lighting] Could not create 240x136 mask target: ") +
                    SDL_GetError());
            }
            if (SDL_SetTextureBlendMode(
                    lightingGpuMaskTexture_, SDL_BLENDMODE_MOD) != 0) {
                throw std::runtime_error(
                    std::string("[Termina lighting] Could not set mask modulation: ") +
                    SDL_GetError());
            }
            if (SDL_SetTextureScaleMode(
                    lightingGpuMaskTexture_, SDL_ScaleModeLinear) != 0) {
                throw std::runtime_error(
                    std::string("[Termina lighting] Could not set mask filtering: ") +
                    SDL_GetError());
            }
            lightingGpuMasks_[lightingGpuMaskIndex_]=lightingGpuMaskTexture_;
        }
        if (!lightingGpuRadialTexture_) {
            SDL_Surface* radialSurface = SDL_CreateRGBSurfaceWithFormat(
                0, radialTextureSize, radialTextureSize, 32,
                SDL_PIXELFORMAT_RGBA32);
            if (!radialSurface) {
                throw std::runtime_error(
                    std::string("[Termina lighting] Could not allocate radial texture surface: ") +
                    SDL_GetError());
            }
            if (SDL_MUSTLOCK(radialSurface) &&
                SDL_LockSurface(radialSurface) != 0) {
                const std::string error = SDL_GetError();
                SDL_FreeSurface(radialSurface);
                throw std::runtime_error(
                    "[Termina lighting] Could not lock radial texture surface: " +
                    error);
            }
            for (int y = 0; y < radialTextureSize; ++y) {
                auto* row = reinterpret_cast<Uint32*>(
                    static_cast<Uint8*>(radialSurface->pixels) +
                    y * radialSurface->pitch);
                const double dy =
                    (y + 0.5 - radialTextureSize * 0.5) /
                    (radialTextureSize * 0.5);
                for (int x = 0; x < radialTextureSize; ++x) {
                    const double dx =
                        (x + 0.5 - radialTextureSize * 0.5) /
                        (radialTextureSize * 0.5);
                    const double distance = std::sqrt(dx * dx + dy * dy);
                    const Uint8 alpha = static_cast<Uint8>(std::lround(
                        std::clamp(1.0 - distance, 0.0, 1.0) * 255.0));
                    row[x] = SDL_MapRGBA(
                        radialSurface->format, 255, 255, 255, alpha);
                }
            }
            if (SDL_MUSTLOCK(radialSurface))
                SDL_UnlockSurface(radialSurface);
            lightingGpuRadialTexture_ = SDL_CreateTextureFromSurface(
                renderer_, radialSurface);
            SDL_FreeSurface(radialSurface);
            if (!lightingGpuRadialTexture_) {
                throw std::runtime_error(
                    std::string("[Termina lighting] Could not create cached radial texture: ") +
                    SDL_GetError());
            }
            if (SDL_SetTextureBlendMode(
                    lightingGpuRadialTexture_, SDL_BLENDMODE_BLEND) != 0) {
                throw std::runtime_error(
                    std::string("[Termina lighting] Could not set radial texture blending: ") +
                    SDL_GetError());
            }
            if (SDL_SetTextureScaleMode(
                    lightingGpuRadialTexture_, SDL_ScaleModeLinear) != 0) {
                throw std::runtime_error(
                    std::string("[Termina lighting] Could not set radial texture filtering: ") +
                    SDL_GetError());
            }
            writeStartupLog("[lighting] GPU texture-blit mask ready: " + std::to_string(maskWidth) + "x" +
                std::to_string(maskHeight) + ", radial=" + std::to_string(radialTextureSize));
        }

        SDL_Texture* const previousTarget = SDL_GetRenderTarget(renderer_);
        SDL_Rect previousViewport{};
        SDL_Rect previousClip{};
        SDL_RenderGetViewport(renderer_, &previousViewport);
        SDL_RenderGetClipRect(renderer_, &previousClip);
        const SDL_bool previousClipEnabled =
            SDL_RenderIsClipEnabled(renderer_);
        int previousLogicalWidth = 0;
        int previousLogicalHeight = 0;
        SDL_RenderGetLogicalSize(
            renderer_, &previousLogicalWidth, &previousLogicalHeight);
        float previousScaleX = 1.0f;
        float previousScaleY = 1.0f;
        SDL_RenderGetScale(renderer_, &previousScaleX, &previousScaleY);
        Uint8 previousDrawR = 0;
        Uint8 previousDrawG = 0;
        Uint8 previousDrawB = 0;
        Uint8 previousDrawA = 255;
        SDL_GetRenderDrawColor(
            renderer_, &previousDrawR, &previousDrawG,
            &previousDrawB, &previousDrawA);
        const auto restoreRenderState = [&]() {
            bool restored = true;
            if (SDL_SetRenderTarget(renderer_, previousTarget) != 0)
                restored = false;
            if (SDL_RenderSetLogicalSize(
                    renderer_, previousLogicalWidth,
                    previousLogicalHeight) != 0)
                restored = false;
            if (SDL_RenderSetScale(
                    renderer_, previousScaleX, previousScaleY) != 0)
                restored = false;
            if (SDL_RenderSetViewport(renderer_, &previousViewport) != 0)
                restored = false;
            if (SDL_RenderSetClipRect(
                    renderer_, previousClipEnabled ? &previousClip : nullptr) != 0)
                restored = false;
            if (SDL_SetRenderDrawColor(
                    renderer_, previousDrawR, previousDrawG,
                    previousDrawB, previousDrawA) != 0)
                restored = false;
            return restored;
        };
        const auto failAfterRestore = [&](const char* action) {
            const std::string error = SDL_GetError();
            const bool restored = restoreRenderState();
            throw std::runtime_error(
                std::string("[Termina lighting] ") + action + ": " +
                error + (restored ? "" : "; also failed to restore SDL renderer state"));
        };

        if (SDL_SetRenderTarget(renderer_, lightingGpuMaskTexture_) != 0)
            failAfterRestore("Could not select the 240x136 mask target");
        if (SDL_RenderSetLogicalSize(
                renderer_, kLogicalWidth, kLogicalHeight) != 0)
            failAfterRestore("Could not set mask logical size");
        if (SDL_RenderSetViewport(renderer_, nullptr) != 0)
            failAfterRestore("Could not reset mask viewport");
        if (SDL_RenderSetClipRect(renderer_, nullptr) != 0)
            failAfterRestore("Could not reset mask clip");
        if (SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 255) != 0 ||
            SDL_RenderClear(renderer_) != 0)
            failAfterRestore("Could not clear mask target");

        // Terrax combines RGB lights additively. Retain the existing approved
        // white-only falloff; colored scenes use channel-wise light addition.
        const auto colored=[](const LightingSource& s){return s.color.r!=255 || s.color.g!=255 || s.color.b!=255;};
        const bool coloredScene=std::any_of(lightingSources_.begin(),lightingSources_.end(),colored) ||
            std::any_of(lightingMapSources_.begin(),lightingMapSources_.end(),colored);
        if(SDL_SetTextureBlendMode(lightingGpuRadialTexture_,coloredScene?SDL_BLENDMODE_ADD:SDL_BLENDMODE_BLEND)!=0)
            failAfterRestore("Could not select light composition");
        const auto drawLights = [&](const std::vector<LightingSource>& sources) {
            for (const LightingSource& source : sources) {
                const double x = source.x - ox;
                const double y = source.y - oy;
                const double radius = source.radius;
                if (x + radius < 0.0 || y + radius < 0.0 ||
                    x - radius > kLogicalWidth ||
                    y - radius > kLogicalHeight)
                    continue;
                const int left = static_cast<int>(std::floor(x - radius));
                const int top = static_cast<int>(std::floor(y - radius));
                const int diameter = static_cast<int>(std::ceil(radius * 2.0));
                const SDL_Rect destination{left, top, diameter, diameter};
                if(SDL_SetTextureColorMod(lightingGpuRadialTexture_,source.color.r,source.color.g,source.color.b)!=0)return false;
                if (SDL_RenderCopy(
                        renderer_, lightingGpuRadialTexture_,
                        nullptr, &destination) != 0)
                    return false;
            }
            return true;
        };
        if (!drawLights(lightingMapSources_) ||
            !drawLights(lightingSources_))
            failAfterRestore("Could not draw a radial light into the mask");
        // The target change preserves command ordering without an extra flush.
        if (!restoreRenderState()) {
            throw std::runtime_error(
                std::string("[Termina lighting] Could not restore SDL renderer state: ") +
                SDL_GetError());
        }

        const SDL_Rect destination{0, 0, kLogicalWidth, kLogicalHeight};
        if (SDL_RenderCopy(
                renderer_, lightingGpuMaskTexture_, nullptr,
                &destination) != 0) {
            throw std::runtime_error(
                std::string("[Termina lighting] Could not apply mask using SDL_BLENDMODE_MOD: ") +
                SDL_GetError());
        }
        lightingGpuKey_=maskKey;lightingGpuValid_=true;
        return;
    }
}

bool Renderer::drawColoredCpuLighting(const Game& game, int ox, int oy) {
    collectLightingSources(game,ox,oy);
    const auto colored=[](const LightingSource& s){return s.color.r!=255 || s.color.g!=255 || s.color.b!=255;};
    if(!std::any_of(lightingSources_.begin(),lightingSources_.end(),colored) &&
       !std::any_of(lightingMapSources_.begin(),lightingMapSources_.end(),colored))return false;
    std::uint64_t key=1469598103934665603ULL;
    const auto mix=[&](std::uint64_t n){key^=n;key*=1099511628211ULL;};
    mix(game.mapId());mix(static_cast<std::uint32_t>(ox));mix(static_cast<std::uint32_t>(oy));
    for(const auto* sources:{&lightingMapSources_,&lightingSources_}) {
        mix(sources->size());for(const auto& s:*sources) {
            for(float f:{s.x,s.y,s.radius}){std::uint32_t n;std::memcpy(&n,&f,sizeof(n));mix(n);}
            mix((s.color.r<<16)|(s.color.g<<8)|s.color.b);
        }
    }
    constexpr int w=kLightingMaskWidth,h=kLightingMaskHeight;
    if(!lightingColorFallbackTexture_) {
        lightingColorFallbackTexture_=SDL_CreateTexture(renderer_,SDL_PIXELFORMAT_RGBA32,SDL_TEXTUREACCESS_STREAMING,w,h);
        if(!lightingColorFallbackTexture_)throw std::runtime_error(SDL_GetError());
        SDL_SetTextureBlendMode(lightingColorFallbackTexture_,SDL_BLENDMODE_MOD);
        SDL_SetTextureScaleMode(lightingColorFallbackTexture_,SDL_ScaleModeLinear);
        lightingColorFallbackValid_=false;
    }
    if(!lightingColorFallbackValid_ || key!=lightingColorFallbackKey_) {
        auto& pixels=lightingColorFallbackPixels_;pixels.assign(w*h*4,0);
        for(int i=0;i<w*h;++i)pixels[i*4+3]=255;
        for(const auto* sources:{&lightingMapSources_,&lightingSources_})for(const auto& s:*sources) {
            if(s.radius<=0)continue;
            const float cx=s.x-ox,cy=s.y-oy;
            const int x0=std::clamp(static_cast<int>(std::floor((cx-s.radius)/kLightingMaskScale)),0,w);
            const int x1=std::clamp(static_cast<int>(std::ceil((cx+s.radius)/kLightingMaskScale)),0,w);
            const int y0=std::clamp(static_cast<int>(std::floor((cy-s.radius)/kLightingMaskScale)),0,h);
            const int y1=std::clamp(static_cast<int>(std::ceil((cy+s.radius)/kLightingMaskScale)),0,h);
            for(int y=y0;y<y1;++y)for(int x=x0;x<x1;++x) {
                const float dx=(x+0.5f)*kLightingMaskScale-cx,dy=(y+0.5f)*kLightingMaskScale-cy;
                const int a=static_cast<int>(std::clamp(1.0f-std::sqrt(dx*dx+dy*dy)/s.radius,0.0f,1.0f)*255+0.5f);
                auto* p=pixels.data()+(y*w+x)*4;
                const Uint8 color[3]={s.color.r,s.color.g,s.color.b};
                for(int c=0;c<3;++c)p[c]=static_cast<Uint8>(std::min(255,int(p[c])+(color[c]*a+127)/255));
            }
        }
        if(SDL_UpdateTexture(lightingColorFallbackTexture_,nullptr,pixels.data(),w*4)!=0)throw std::runtime_error(SDL_GetError());
        lightingColorFallbackKey_=key;lightingColorFallbackValid_=true;
    }
    const SDL_Rect destination{0,0,kLogicalWidth,kLogicalHeight};
    if(SDL_RenderCopy(renderer_,lightingColorFallbackTexture_,nullptr,&destination)!=0)throw std::runtime_error(SDL_GetError());
    return true;
}

void Renderer::drawCpuLighting(const Game& game, int ox, int oy) {
    const Json& lighting = objectValue(game.pluginState(), "lighting");
    if (!game.map().terraxLightingAuthored ||
        !jBool(lighting, "enabled", false)) return;
    if(drawColoredCpuLighting(game,ox,oy))return;

    static const std::array<Uint8, kLightingFalloffSamples> darknessFactor = [] {
        std::array<Uint8, kLightingFalloffSamples> values{};
        for (int i = 0; i < kLightingFalloffSamples; ++i) {
            const double distance = std::sqrt(static_cast<double>(i) /
                (kLightingFalloffSamples - 1));
            values[static_cast<std::size_t>(i)] = static_cast<Uint8>(
                std::lround(distance * 255.0));
        }
        return values;
    }();

    lightingSources_.clear();
    lightingMapSources_.clear();
    lightingScreenSources_.clear();
    const auto addLight = [](std::vector<LightingSource>& sources,
                             double sourceX, double sourceY,
                             double sourceRadius, bool fire, int eventId) {
        sources.push_back({
            static_cast<float>(sourceX),
            static_cast<float>(sourceY),
            static_cast<float>(std::clamp(
                sourceRadius, 8.0,
                static_cast<double>(kLightingMaximumRadius))),
            eventId,
            fire
        });
    };

    const double playerRadius = jDouble(
        lighting, "radius", game.terraxPlayerLightRadius());
    if (playerRadius > 0.0) {
        addLight(lightingSources_,
            game.playerRenderX() * 48.0 + 24.0,
            game.playerRenderY() * 48.0 + 24.0,
            playerRadius, false, 0);
    }

    for (const auto& event : game.map().runtimeEvents) {
        if (!game.eventLightEnabled(event)) continue;
        const Json& light = objectValue(event.data, "_terraLight");
        if (!light.is_object()) continue;
        const double radius = jDouble(light, "radius", 0.0);
        if (radius <= 0.0) continue;
        const auto kind = light.find("kind");
        const bool fire = kind != light.end() && kind->is_string() &&
            kind->get_ref<const std::string&>() == "fire";
        const bool moving = event.isMoving() || game.map().loopX() || game.map().loopY();
        const double lightX = game.map().nearX(event.renderX(),game.playerRenderX()) * 48.0 + 24.0;
        const double lightY = game.map().nearY(event.renderY(),game.playerRenderY()) * 48.0 + 24.0;
        const double effectiveRadius = std::clamp(radius, 8.0, static_cast<double>(kLightingMaximumRadius));
        // Offscreen moving/fire lights used to rewrite large parts of the
        // world mask every flicker tick. They cannot affect the visible mask.
        // Include a filter margin so fractional camera offsets remain exact;
        // entering lights are recomposed immediately through the dirty-rect path.
        constexpr int filterMargin = kLightingMaskScale * 2;
        if (lightingCullSources_ && (moving || fire) &&
            (lightX + effectiveRadius < ox - filterMargin || lightY + effectiveRadius < oy - filterMargin ||
             lightX - effectiveRadius > ox + kLogicalWidth + filterMargin ||
             lightY - effectiveRadius > oy + kLogicalHeight + filterMargin)) continue;
        addLight((moving || fire) ? lightingSources_ : lightingMapSources_,
            lightX, lightY, radius, fire, event.id());
    }

    Uint32 fireAnimationFrame = 0;
    const bool hasFireLight = std::any_of(
        lightingSources_.begin(), lightingSources_.end(),
        [](const LightingSource& source) { return source.fire; });
    if (hasFireLight) fireAnimationFrame = SDL_GetTicks() / 125;

    const auto mixValue = [](std::uint64_t& key, std::uint64_t value) {
        key ^= value;
        key *= 1099511628211ULL;
    };
    const auto mixFloat = [&mixValue](std::uint64_t& key, float value) {
        std::uint32_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        mixValue(key, bits);
    };
    const auto mixSources = [&mixValue, &mixFloat](
        std::uint64_t& key, const std::vector<LightingSource>& sources) {
        mixValue(key, sources.size());
        for (const LightingSource& source : sources) {
            mixFloat(key, source.x);
            mixFloat(key, source.y);
            mixFloat(key, source.radius);
            mixValue(key, static_cast<std::uint32_t>(source.eventId));
            mixValue(key, source.fire ? 1u : 0u);
        }
    };

    std::uint64_t mapCacheKey = 1469598103934665603ULL;
    mixValue(mapCacheKey, static_cast<std::uint32_t>(game.map().id));
    mixValue(mapCacheKey, static_cast<std::uint32_t>(game.map().width));
    mixValue(mapCacheKey, static_cast<std::uint32_t>(game.map().height));
    mixSources(mapCacheKey, lightingMapSources_);

    const auto fireRadius = [&game, fireAnimationFrame](
        const LightingSource& source) {
        std::uint32_t random = fireAnimationFrame ^
            (static_cast<std::uint32_t>(source.eventId) * 0x9E3779B9u) ^
            (static_cast<std::uint32_t>(game.map().id) * 0x85EBCA6Bu);
        random ^= random >> 16;
        random *= 0x7FEB352Du;
        random ^= random >> 15;
        random *= 0x846CA68Bu;
        random ^= random >> 16;
        if ((random & 7u) != 0) return source.radius;
        const float radiusShift =
            static_cast<float>(1u + ((random >> 8) % 7u));
        return std::max(0.0f, source.radius - radiusShift);
    };
    for (LightingSource& source : lightingSources_) {
        if (source.fire) source.radius = fireRadius(source);
    }

    const auto rasterizeLight = [&](Uint8* target, int width, int height,
                                    int stride, int alphaOffset,
                                    const LightingSource& source,
                                    float lightX, float lightY,
                                    const SDL_Rect* clip, int originX = 0, int originY = 0) {
        const float radius = source.radius;
        const float radiusSquared = radius * radius;
        const float inverseRadiusSquared = 1.0f / radiusSquared;
        int top = std::clamp(static_cast<int>(
            std::floor((lightY - radius) / kLightingMaskScale)) - originY, 0, height);
        int bottom = std::clamp(static_cast<int>(
            std::ceil((lightY + radius) / kLightingMaskScale)) - originY, 0, height);
        int lightLeft = std::clamp(static_cast<int>(
            std::floor((lightX - radius) / kLightingMaskScale)) - originX, 0, width);
        int lightRight = std::clamp(static_cast<int>(
            std::ceil((lightX + radius) / kLightingMaskScale)) - originX, 0, width);
        if (clip) {
            top = std::max(top, clip->y);
            bottom = std::min(bottom, clip->y + clip->h);
            lightLeft = std::max(lightLeft, clip->x);
            lightRight = std::min(lightRight, clip->x + clip->w);
        }
        for (int y = top; y < bottom; ++y) {
            const float dy = (y + originY + 0.5f) * kLightingMaskScale - lightY;
            const float dySquared = dy * dy;
            if (dySquared >= radiusSquared) continue;
            const float halfWidth = std::sqrt(radiusSquared - dySquared);
            const int left = std::max(lightLeft, static_cast<int>(
                std::floor((lightX - halfWidth) / kLightingMaskScale)) - originX);
            const int right = std::min(lightRight, static_cast<int>(
                std::ceil((lightX + halfWidth) / kLightingMaskScale)) - originX);
            for (int x = left; x < right; ++x) {
                const float dx = (x + originX + 0.5f) * kLightingMaskScale - lightX;
                const float normalizedDistanceSquared =
                    (dx * dx + dySquared) * inverseRadiusSquared;
                if (normalizedDistanceSquared >= 1.0f) continue;
                const std::size_t falloffIndex = static_cast<std::size_t>(
                    normalizedDistanceSquared * (kLightingFalloffSamples - 1));
                const std::size_t index =
                    (static_cast<std::size_t>(y) * width + x) * stride +
                    alphaOffset;
                const unsigned darkness = target[index];
                const unsigned factor = darknessFactor[falloffIndex];
                target[index] = static_cast<Uint8>(
                    (darkness * factor + 127u) / 255u);
            }
        }
    };

    lightingMapMaskWidth_ =
        std::max(1, game.map().width) * kLightingMaskCellsPerTile +
        kLightingWorldPaddingCells * 2;
    lightingMapMaskHeight_ =
        std::max(1, game.map().height) * kLightingMaskCellsPerTile +
        kLightingWorldPaddingCells * 2;
    const std::size_t mapMaskSize =
        static_cast<std::size_t>(lightingMapMaskWidth_) *
        lightingMapMaskHeight_;
    const bool mapMaskChanged = !lightingMapCacheValid_ ||
        mapCacheKey != lightingMapCacheKey_ ||
        lightingMapDarkness_.size() != mapMaskSize;
    if (mapMaskChanged) {
        lightingMapDarkness_.resize(mapMaskSize);
        std::fill(lightingMapDarkness_.begin(),
                  lightingMapDarkness_.end(), kLightingDarknessAlpha);
        for (const LightingSource& source : lightingMapSources_) {
            rasterizeLight(
                lightingMapDarkness_.data(), lightingMapMaskWidth_,
                lightingMapMaskHeight_, 1, 0, source,
                source.x + kLightingWorldPaddingPixels,
                source.y + kLightingWorldPaddingPixels, nullptr);
        }
        lightingMapCacheKey_ = mapCacheKey;
        lightingMapCacheValid_ = true;
    }

    if (lightingViewportComposition_) {
        // Compose a cell-aligned window of the exact world mask. A guard cell
        // on every edge preserves the original bilinear sampling, including
        // fractional camera offsets, without uploading a map-sized texture.
        constexpr int width = kLightingMaskWidth + 3, height = kLightingMaskHeight + 3;
        const int cellX = static_cast<int>(std::floor(static_cast<double>(ox) / kLightingMaskScale));
        const int cellY = static_cast<int>(std::floor(static_cast<double>(oy) / kLightingMaskScale));
        const int originX = kLightingWorldPaddingCells + cellX - 1;
        const int originY = kLightingWorldPaddingCells + cellY - 1;
        std::uint64_t key = mapCacheKey;
        mixValue(key, static_cast<std::uint32_t>(originX));
        mixValue(key, static_cast<std::uint32_t>(originY));
        mixSources(key, lightingSources_);
        if (lightingAlignedPixels_.empty()) {
            for (auto*& texture : lightingAlignedMasks_) {
                texture = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_RGBA32,
                    SDL_TEXTUREACCESS_STREAMING, width, height);
                if (texture) {
                    SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
                    SDL_SetTextureScaleMode(texture, SDL_ScaleModeLinear);
                }
            }
            lightingAlignedPixels_.assign(static_cast<std::size_t>(width) * height * 4, 0);
            lightingAlignedValid_ = false;
        }
        const bool changed = !lightingAlignedValid_ || key != lightingAlignedKey_ || mapMaskChanged;
        if (changed) lightingAlignedIndex_ = (lightingAlignedIndex_ + 1) % lightingAlignedMasks_.size();
        SDL_Texture* mask = lightingAlignedMasks_[lightingAlignedIndex_];
        if (mask) {
            if (changed) {
                const int left = std::clamp(-originX, 0, width);
                const int right = std::clamp(lightingMapMaskWidth_ - originX, 0, width);
                for (int y = 0; y < height; ++y) {
                    const int mapY = y + originY;
                    Uint8* row = lightingAlignedPixels_.data() + static_cast<std::size_t>(y) * width * 4 + 3;
                    if (mapY < 0 || mapY >= lightingMapMaskHeight_) {
                        for (int x = 0; x < width; ++x) row[x*4] = kLightingDarknessAlpha;
                        continue;
                    }
                    for (int x = 0; x < left; ++x) row[x*4] = kLightingDarknessAlpha;
                    const Uint8* source = lightingMapDarkness_.data() + static_cast<std::size_t>(mapY)*lightingMapMaskWidth_;
                    for (int x = left; x < right; ++x) row[x*4] = source[x+originX];
                    for (int x = right; x < width; ++x) row[x*4] = kLightingDarknessAlpha;
                }
                for (const LightingSource& source : lightingSources_)
                    rasterizeLight(lightingAlignedPixels_.data(), width, height, 4, 3, source,
                        source.x + kLightingWorldPaddingPixels, source.y + kLightingWorldPaddingPixels,
                        nullptr, originX, originY);
                lightingAlignedValid_ = SDL_UpdateTexture(mask, nullptr,
                    lightingAlignedPixels_.data(), width * 4) == 0;
                lightingAlignedKey_ = key;
            }
            const SDL_Rect destination{cellX * kLightingMaskScale - ox - kLightingMaskScale,
                cellY * kLightingMaskScale - oy - kLightingMaskScale,
                width * kLightingMaskScale, height * kLightingMaskScale};
            if (lightingAlignedValid_ && SDL_RenderCopy(renderer_, mask, nullptr, &destination) == 0)
                return;
        }
    }

    if (lightingWorldMaskTextureWidth_ != lightingMapMaskWidth_ ||
        lightingWorldMaskTextureHeight_ != lightingMapMaskHeight_) {
        if (lightingWorldMaskTexture_)
            SDL_DestroyTexture(lightingWorldMaskTexture_);
        lightingWorldMaskTexture_ = nullptr;
        lightingWorldMaskTextureWidth_ = lightingMapMaskWidth_;
        lightingWorldMaskTextureHeight_ = lightingMapMaskHeight_;
        lightingWorldMaskTextureAttempted_ = false;
        lightingWorldMaskCacheValid_ = false;
        lightingPreviousSources_.clear();
        lightingWorldMaskPixels_.resize(mapMaskSize * 4);
    }
    if (!lightingWorldMaskTexture_ &&
        !lightingWorldMaskTextureAttempted_) {
        lightingWorldMaskTextureAttempted_ = true;
        lightingWorldMaskTexture_ = SDL_CreateTexture(
            renderer_, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STREAMING,
            lightingWorldMaskTextureWidth_,
            lightingWorldMaskTextureHeight_);
        if (!lightingWorldMaskTexture_) {
            std::cerr << "[Termina lighting] Could not create map-space darkness mask: "
                      << SDL_GetError() << '\n';
        } else if (SDL_SetTextureBlendMode(lightingWorldMaskTexture_,
                                           SDL_BLENDMODE_BLEND) != 0) {
            std::cerr << "[Termina lighting] Could not set map-space darkness-mask alpha blending: "
                      << SDL_GetError() << '\n';
            SDL_DestroyTexture(lightingWorldMaskTexture_);
            lightingWorldMaskTexture_ = nullptr;
        } else if (SDL_SetTextureScaleMode(lightingWorldMaskTexture_,
                                           SDL_ScaleModeLinear) != 0) {
            std::cerr << "[Termina lighting] Could not enable smooth map-space darkness-mask scaling: "
                      << SDL_GetError() << "; using nearest-neighbor scaling.\n";
        }
    }

    std::uint64_t worldMaskKey = 1469598103934665603ULL;
    mixValue(worldMaskKey, mapCacheKey);
    mixSources(worldMaskKey, lightingSources_);
    if (lightingWorldMaskTexture_) {
        bool updateSucceeded = true;
        if (!lightingWorldMaskCacheValid_ || mapMaskChanged) {
            for (std::size_t i = 0; i < mapMaskSize; ++i) {
                const std::size_t pixel = i * 4;
                lightingWorldMaskPixels_[pixel] = 0;
                lightingWorldMaskPixels_[pixel + 1] = 0;
                lightingWorldMaskPixels_[pixel + 2] = 0;
                lightingWorldMaskPixels_[pixel + 3] =
                    lightingMapDarkness_[i];
            }
            for (const LightingSource& source : lightingSources_) {
                rasterizeLight(
                    lightingWorldMaskPixels_.data(), lightingMapMaskWidth_,
                    lightingMapMaskHeight_, 4, 3, source,
                    source.x + kLightingWorldPaddingPixels,
                    source.y + kLightingWorldPaddingPixels, nullptr);
            }
            if (SDL_UpdateTexture(lightingWorldMaskTexture_, nullptr,
                                  lightingWorldMaskPixels_.data(),
                                  lightingMapMaskWidth_ * 4) != 0) {
                updateSucceeded = false;
            }
        } else if (worldMaskKey != lightingWorldMaskCacheKey_) {
            lightingDirtyRects_.clear();
            const auto addDirtyRect = [this](const LightingSource& source) {
                const float centerX =
                    source.x + kLightingWorldPaddingPixels;
                const float centerY =
                    source.y + kLightingWorldPaddingPixels;
                SDL_Rect rect{
                    std::clamp(static_cast<int>(std::floor(
                        (centerX - source.radius) / kLightingMaskScale)),
                        0, lightingMapMaskWidth_),
                    std::clamp(static_cast<int>(std::floor(
                        (centerY - source.radius) / kLightingMaskScale)),
                        0, lightingMapMaskHeight_),
                    0, 0
                };
                const int right = std::clamp(static_cast<int>(std::ceil(
                    (centerX + source.radius) / kLightingMaskScale)),
                    0, lightingMapMaskWidth_);
                const int bottom = std::clamp(static_cast<int>(std::ceil(
                    (centerY + source.radius) / kLightingMaskScale)),
                    0, lightingMapMaskHeight_);
                rect.w = right - rect.x;
                rect.h = bottom - rect.y;
                if (rect.w <= 0 || rect.h <= 0) return;
                for (std::size_t i = 0; i < lightingDirtyRects_.size();) {
                    SDL_Rect& existing = lightingDirtyRects_[i];
                    if (rect.x > existing.x + existing.w ||
                        existing.x > rect.x + rect.w ||
                        rect.y > existing.y + existing.h ||
                        existing.y > rect.y + rect.h) {
                        ++i;
                        continue;
                    }
                    const int left = std::min(rect.x, existing.x);
                    const int top = std::min(rect.y, existing.y);
                    const int mergedRight = std::max(
                        rect.x + rect.w, existing.x + existing.w);
                    const int mergedBottom = std::max(
                        rect.y + rect.h, existing.y + existing.h);
                    rect = {left, top, mergedRight - left,
                            mergedBottom - top};
                    lightingDirtyRects_.erase(
                        lightingDirtyRects_.begin() +
                        static_cast<std::ptrdiff_t>(i));
                    i = 0;
                }
                lightingDirtyRects_.push_back(rect);
            };
            const auto sameSource = [](const LightingSource& left,
                                       const LightingSource& right) {
                return left.x == right.x && left.y == right.y &&
                    left.radius == right.radius &&
                    left.fire == right.fire;
            };
            for (const LightingSource& previous : lightingPreviousSources_) {
                const auto current = std::find_if(
                    lightingSources_.begin(), lightingSources_.end(),
                    [&previous](const LightingSource& source) {
                        return source.eventId == previous.eventId;
                    });
                if (current == lightingSources_.end() ||
                    !sameSource(previous, *current)) {
                    addDirtyRect(previous);
                    if (current != lightingSources_.end())
                        addDirtyRect(*current);
                }
            }
            for (const LightingSource& current : lightingSources_) {
                const auto previous = std::find_if(
                    lightingPreviousSources_.begin(),
                    lightingPreviousSources_.end(),
                    [&current](const LightingSource& source) {
                        return source.eventId == current.eventId;
                    });
                if (previous == lightingPreviousSources_.end())
                    addDirtyRect(current);
            }
            for (const SDL_Rect& rect : lightingDirtyRects_) {
                for (int y = rect.y; y < rect.y + rect.h; ++y) {
                    for (int x = rect.x; x < rect.x + rect.w; ++x) {
                        const std::size_t mapIndex =
                            static_cast<std::size_t>(y) *
                            lightingMapMaskWidth_ + x;
                        const std::size_t pixel = mapIndex * 4;
                        lightingWorldMaskPixels_[pixel + 3] =
                            lightingMapDarkness_[mapIndex];
                    }
                }
                for (const LightingSource& source : lightingSources_) {
                    rasterizeLight(
                        lightingWorldMaskPixels_.data(),
                        lightingMapMaskWidth_, lightingMapMaskHeight_, 4, 3,
                        source, source.x + kLightingWorldPaddingPixels,
                        source.y + kLightingWorldPaddingPixels, &rect);
                }
                const Uint8* pixels = lightingWorldMaskPixels_.data() +
                    (static_cast<std::size_t>(rect.y) *
                     lightingMapMaskWidth_ + rect.x) * 4;
                if (SDL_UpdateTexture(lightingWorldMaskTexture_, &rect,
                                      pixels, lightingMapMaskWidth_ * 4) != 0) {
                    updateSucceeded = false;
                    break;
                }
            }
        }
        if (updateSucceeded) {
            lightingWorldMaskCacheKey_ = worldMaskKey;
            lightingWorldMaskCacheValid_ = true;
            lightingPreviousSources_ = lightingSources_;

            int offsetCellX = ox / kLightingMaskScale;
            int offsetCellY = oy / kLightingMaskScale;
            int remainderX = ox % kLightingMaskScale;
            int remainderY = oy % kLightingMaskScale;
            if (remainderX < 0) {
                remainderX += kLightingMaskScale;
                --offsetCellX;
            }
            if (remainderY < 0) {
                remainderY += kLightingMaskScale;
                --offsetCellY;
            }
            const SDL_Rect source{
                kLightingWorldPaddingCells + offsetCellX,
                kLightingWorldPaddingCells + offsetCellY,
                kLightingMaskWidth + 1,
                kLightingMaskHeight + 1
            };
            const SDL_Rect destination{
                -remainderX, -remainderY,
                source.w * kLightingMaskScale,
                source.h * kLightingMaskScale
            };
            if (source.x >= 0 && source.y >= 0 &&
                source.x + source.w <= lightingMapMaskWidth_ &&
                source.y + source.h <= lightingMapMaskHeight_ &&
                SDL_RenderCopy(renderer_, lightingWorldMaskTexture_,
                               &source, &destination) == 0) {
                return;
            }
        }
        if (!lightingWorldMaskFailureReported_) {
            std::cerr << "[Termina lighting] Could not update or draw map-space darkness mask: "
                      << SDL_GetError() << "; using viewport-mask fallback.\n";
            lightingWorldMaskFailureReported_ = true;
        }
        lightingWorldMaskCacheValid_ = false;
    }

    if (!lightingMaskTexture_ && !lightingMaskTextureAttempted_) {
        lightingMaskTextureAttempted_ = true;
        lightingMaskTexture_ = SDL_CreateTexture(
            renderer_, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STREAMING,
            kLightingMaskWidth, kLightingMaskHeight);
        if (!lightingMaskTexture_) {
            std::cerr << "[Termina lighting] Could not create viewport darkness mask: "
                      << SDL_GetError() << '\n';
        } else if (SDL_SetTextureBlendMode(lightingMaskTexture_,
                                           SDL_BLENDMODE_BLEND) != 0) {
            std::cerr << "[Termina lighting] Could not set viewport darkness-mask alpha blending: "
                      << SDL_GetError() << '\n';
            SDL_DestroyTexture(lightingMaskTexture_);
            lightingMaskTexture_ = nullptr;
        } else if (SDL_SetTextureScaleMode(lightingMaskTexture_,
                                           SDL_ScaleModeLinear) != 0) {
            std::cerr << "[Termina lighting] Could not enable smooth viewport darkness-mask scaling: "
                      << SDL_GetError() << "; using nearest-neighbor scaling.\n";
        }
        lightingDarkness_.resize(
            static_cast<std::size_t>(kLightingMaskWidth * kLightingMaskHeight));
        lightingMaskPixels_.resize(lightingDarkness_.size() * 4);
    }

    if (!lightingMaskTexture_) {
        SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
        fillRect(0, 0, kLogicalWidth, kLogicalHeight,
                 SDL_Color{0, 0, 0, kLightingDarknessAlpha});
        return;
    }

    for (const LightingSource& source : lightingSources_) {
        LightingSource screenSource = source;
        screenSource.x -= static_cast<float>(ox);
        screenSource.y -= static_cast<float>(oy);
        lightingScreenSources_.push_back(screenSource);
    }
    std::uint64_t viewportKey = 1469598103934665603ULL;
    mixValue(viewportKey, mapCacheKey);
    mixValue(viewportKey, static_cast<std::uint32_t>(ox));
    mixValue(viewportKey, static_cast<std::uint32_t>(oy));
    mixSources(viewportKey, lightingScreenSources_);
    if (!lightingViewportCacheValid_ ||
        viewportKey != lightingViewportCacheKey_) {
        int offsetCellX = ox / kLightingMaskScale;
        int offsetCellY = oy / kLightingMaskScale;
        int remainderX = ox % kLightingMaskScale;
        int remainderY = oy % kLightingMaskScale;
        if (remainderX < 0) {
            remainderX += kLightingMaskScale;
            --offsetCellX;
        }
        if (remainderY < 0) {
            remainderY += kLightingMaskScale;
            --offsetCellY;
        }
        const auto mapPixel = [&](int x, int y) -> unsigned {
            if (x < 0 || y < 0 ||
                x >= lightingMapMaskWidth_ ||
                y >= lightingMapMaskHeight_) {
                return kLightingDarknessAlpha;
            }
            return lightingMapDarkness_[
                static_cast<std::size_t>(y) *
                lightingMapMaskWidth_ + x];
        };
        for (int y = 0; y < kLightingMaskHeight; ++y) {
            const int sourceY = y + kLightingWorldPaddingCells + offsetCellY;
            for (int x = 0; x < kLightingMaskWidth; ++x) {
                const int sourceX = x + kLightingWorldPaddingCells +
                    offsetCellX;
                const unsigned topLeft = mapPixel(sourceX, sourceY);
                const unsigned topRight = mapPixel(sourceX + 1, sourceY);
                const unsigned bottomLeft = mapPixel(sourceX, sourceY + 1);
                const unsigned bottomRight =
                    mapPixel(sourceX + 1, sourceY + 1);
                const unsigned top =
                    (topLeft * (kLightingMaskScale - remainderX) +
                     topRight * remainderX + kLightingMaskScale / 2) /
                    kLightingMaskScale;
                const unsigned bottom =
                    (bottomLeft * (kLightingMaskScale - remainderX) +
                     bottomRight * remainderX + kLightingMaskScale / 2) /
                    kLightingMaskScale;
                lightingDarkness_[
                    static_cast<std::size_t>(y) * kLightingMaskWidth + x] =
                    static_cast<Uint8>(
                        (top * (kLightingMaskScale - remainderY) +
                         bottom * remainderY + kLightingMaskScale / 2) /
                        kLightingMaskScale);
            }
        }
        for (const LightingSource& source : lightingScreenSources_) {
            rasterizeLight(
                lightingDarkness_.data(), kLightingMaskWidth,
                kLightingMaskHeight, 1, 0, source, source.x, source.y,
                nullptr);
        }
        for (std::size_t i = 0; i < lightingDarkness_.size(); ++i)
            lightingMaskPixels_[i * 4 + 3] = lightingDarkness_[i];
        if (SDL_UpdateTexture(lightingMaskTexture_, nullptr,
                              lightingMaskPixels_.data(),
                              kLightingMaskWidth * 4) != 0) {
            if (!lightingMaskFailureReported_) {
                std::cerr << "[Termina lighting] Could not update viewport darkness mask: "
                          << SDL_GetError() << "; drawing ambient darkness without light openings.\n";
                lightingMaskFailureReported_ = true;
            }
            SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
            fillRect(0, 0, kLogicalWidth, kLogicalHeight,
                     SDL_Color{0, 0, 0, kLightingDarknessAlpha});
            return;
        }
        lightingViewportCacheKey_ = viewportKey;
        lightingViewportCacheValid_ = true;
    }
    const SDL_Rect destination{0, 0, kLogicalWidth, kLogicalHeight};
    if (SDL_RenderCopy(renderer_, lightingMaskTexture_, nullptr,
                       &destination) != 0) {
        if (!lightingMaskFailureReported_) {
            std::cerr << "[Termina lighting] Could not draw viewport darkness mask: "
                      << SDL_GetError() << "; drawing ambient darkness without light openings.\n";
            lightingMaskFailureReported_ = true;
        }
        SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
        fillRect(0, 0, kLogicalWidth, kLogicalHeight,
                 SDL_Color{0, 0, 0, kLightingDarknessAlpha});
    }
}

void Renderer::drawHorrorEffects(const Game& game) {
    const Json& horror = objectValue(game.pluginState(), "horror");
    const Json& screen = objectValue(horror, "screen");
    if (!screen.is_object()) return;
    const Uint32 ticks = SDL_GetTicks();
    const Json& noise = objectValue(screen, "noise");
    const Json& glitch = objectValue(screen, "glitch");
    const Json& tv = objectValue(screen, "tv");

    if (jBool(noise, "enabled", false)) {
        const double rate = std::clamp(jDouble(noise, "rate", 0.5), 0.0, 5.0);
        const int samples = static_cast<int>(90 + rate * 190);
        SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
        for (int i = 0; i < samples; ++i) {
            const Uint32 n = static_cast<Uint32>(i * 747796405u + ticks * 2891336453u + 277803737u);
            const int x = static_cast<int>((n ^ (n >> 16)) %
                static_cast<Uint32>(kLogicalWidth));
            const int y = static_cast<int>(((n * 2246822519u) ^ (n >> 13)) %
                static_cast<Uint32>(kLogicalHeight));
            const Uint8 a = static_cast<Uint8>(35 + (n & 0x3f));
            SDL_SetRenderDrawColor(renderer_, (n & 1u) ? 255 : 80, (n & 2u) ? 255 : 80, (n & 4u) ? 255 : 80, a);
            SDL_Rect dot{x, y, 1 + static_cast<int>((n >> 5) & 1u), 1};
            SDL_RenderFillRect(renderer_, &dot);
        }
    }
    if (jBool(tv, "enabled", false)) {
        SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
        SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 32);
        for (int y = 0; y < kLogicalHeight; y += 3)
            SDL_RenderDrawLine(renderer_, 0, y, kLogicalWidth - 1, y);
        const int vignette = std::clamp(static_cast<int>(jDouble(tv, "vignetting", 0.25) * 90.0), 8, 55);
        fillRect(0, 0, kLogicalWidth, 18, SDL_Color{0,0,0,static_cast<Uint8>(vignette)});
        fillRect(0, kLogicalHeight - 18, kLogicalWidth, 18,
                 SDL_Color{0,0,0,static_cast<Uint8>(vignette)});
        fillRect(0, 0, 18, kLogicalHeight, SDL_Color{0,0,0,static_cast<Uint8>(vignette)});
        fillRect(kLogicalWidth - 18, 0, 18, kLogicalHeight,
                 SDL_Color{0,0,0,static_cast<Uint8>(vignette)});
    }
    if (jBool(glitch, "enabled", false)) {
        const int frequency = std::max(1, jInt(glitch, "frequency", 15));
        if ((ticks / static_cast<Uint32>(frequency * 16)) % 2u == 0u) {
            const int offset = std::clamp(jInt(glitch, "offset", 15), 0, 120);
            const int slices = std::clamp(jInt(glitch, "slices", 5), 1, 16);
            SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
            for (int i = 0; i < slices; ++i) {
                const int y = static_cast<int>((ticks / 17u + static_cast<Uint32>(i * 71)) %
                    static_cast<Uint32>(kLogicalHeight));
                const int x = static_cast<int>((ticks / 7u + static_cast<Uint32>(i * 113)) %
                    static_cast<Uint32>(std::max(1, kLogicalWidth - offset)));
                SDL_SetRenderDrawColor(renderer_, (i & 1) ? 180 : 255, 210, (i & 1) ? 255 : 180, 24);
                SDL_Rect band{x, y, std::max(8, offset), 2};
                SDL_RenderFillRect(renderer_, &band);
            }
        }
    }
}

void Renderer::drawScreenTone(const Game& game) {
    const Json& screen = objectValue(game.pluginState(), "screen");
    if (!screen.is_object()) return;
    const Json tone = objectValue(screen, "tone");
    if (tone.is_array() && tone.size() >= 3) {
        int channels[4] = {0, 0, 0, 0};
        for (std::size_t i = 0; i < 4 && i < tone.size(); ++i) {
            try { channels[i] = std::clamp(tone[i].get<int>(), -255, 255); } catch (...) {}
        }
        // SDL blend approximations for MV's color-tone filter: negative values
        // multiply channels down; positive values add channel tint. The gray
        // component is represented as a restrained neutral overlay.
        if (channels[0] < 0 || channels[1] < 0 || channels[2] < 0) {
            SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_MOD);
            SDL_SetRenderDrawColor(renderer_, static_cast<Uint8>(255 + std::min(0, channels[0])),
                static_cast<Uint8>(255 + std::min(0, channels[1])),
                static_cast<Uint8>(255 + std::min(0, channels[2])), 255);
            fillActiveViewport(renderer_);
        }
        const int ar = std::max(0, channels[0]), ag = std::max(0, channels[1]), ab = std::max(0, channels[2]);
        if (ar || ag || ab) {
            SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_ADD);
            SDL_SetRenderDrawColor(renderer_, 255, 255, 255, static_cast<Uint8>(std::max({ar, ag, ab})));
            // Per-channel additive overlays preserve the requested color tint.
            if (ar) { SDL_SetRenderDrawColor(renderer_, 255, 0, 0, static_cast<Uint8>(ar)); fillActiveViewport(renderer_); }
            if (ag) { SDL_SetRenderDrawColor(renderer_, 0, 255, 0, static_cast<Uint8>(ag)); fillActiveViewport(renderer_); }
            if (ab) { SDL_SetRenderDrawColor(renderer_, 0, 0, 255, static_cast<Uint8>(ab)); fillActiveViewport(renderer_); }
        }
        if (channels[3] > 0) {
            const Uint8 alpha = static_cast<Uint8>(std::clamp(channels[3] / 3, 0, 85));
            SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
            SDL_SetRenderDrawColor(renderer_, 128, 128, 128, alpha);
            fillActiveViewport(renderer_);
        }
    }
}

void Renderer::drawScreenOverlays(const Game& game) {
    const Json& screen = objectValue(game.pluginState(), "screen");
    if (!screen.is_object()) return;
    const Json flash = objectValue(screen, "flash");
    const double flashDuration = jDouble(screen, "flashDuration", 0.0);
    const double flashRemaining = jDouble(screen, "flashRemaining", 0.0);
    if (flash.is_array() && flash.size() >= 4 && flashDuration > 0.0 && flashRemaining > 0.0) {
        int c[4] = {255,255,255,0};
        for (std::size_t i = 0; i < 4; ++i) { try { c[i] = std::clamp(flash[i].get<int>(), 0, 255); } catch (...) {} }
        const double progress = std::clamp(flashRemaining / flashDuration, 0.0, 1.0);
        SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
        SDL_SetRenderDrawColor(renderer_, static_cast<Uint8>(c[0]), static_cast<Uint8>(c[1]), static_cast<Uint8>(c[2]), static_cast<Uint8>(std::lround(c[3] * progress)));
        fillActiveViewport(renderer_);
    }
    const int fadeAlpha = std::clamp(jInt(screen, "fadeAlpha", 0), 0, 255);
    if (fadeAlpha > 0) {
        const Json fadeColor = objectValue(screen, "fadeColor");
        const Uint8 red = static_cast<Uint8>(std::clamp(intAt(fadeColor, 0), 0, 255));
        const Uint8 green = static_cast<Uint8>(std::clamp(intAt(fadeColor, 1), 0, 255));
        const Uint8 blue = static_cast<Uint8>(std::clamp(intAt(fadeColor, 2), 0, 255));
        SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
        SDL_SetRenderDrawColor(renderer_, red, green, blue, static_cast<Uint8>(fadeAlpha));
        fillActiveViewport(renderer_);
    }
    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
}

void Renderer::drawScrollingCredits(const Game& game) {
    const auto& d=game.dialogue();
    if(!d.visible || !d.scrollMode)return;
    const double savedTextScale=nativeTextScale_;
    float sx=1,sy=1;SDL_RenderGetScale(renderer_,&sx,&sy);
    SDL_RenderSetScale(renderer_,1,1);
    SDL_Rect viewport{},savedClip{};SDL_RenderGetViewport(renderer_,&viewport);
    const bool clipped=SDL_RenderIsClipEnabled(renderer_)==SDL_TRUE;
    if(clipped)SDL_RenderGetClipRect(renderer_,&savedClip);
    SDL_RenderSetViewport(renderer_,nullptr);
    SDL_Rect output{};SDL_RenderGetViewport(renderer_,&output);
    const double scale=static_cast<double>(output.h)/kMvScreenHeight;
    const int margin=std::max(1,static_cast<int>(std::lround(18.0*output.h/kLogicalHeight)));
    const int top=std::max(1,static_cast<int>(std::lround(18*scale)));
    const int font=std::max(1,static_cast<int>(std::lround(28*scale)));
    const int row=std::max(font+4,static_cast<int>(std::lround(d.scrollLineHeight*scale)));
    const int scroll=static_cast<int>(std::lround(d.scrollOffset*scale));
    const SDL_Rect clip{margin,top,output.w-2*margin,output.h-2*top};
    SDL_RenderSetClipRect(renderer_,&clip);nativeTextScale_=1;
    for(std::size_t i=0;i<d.lines.size();++i) {
        const int y=static_cast<int>(std::lround((19+static_cast<double>(i)*d.scrollLineHeight)*scale))-scroll;
        if(y+row<=clip.y || y>=clip.y+clip.h || d.lines[i].empty())continue;
        drawMessageText(game,d.lines[i],margin,y,16384,row,{255,255,255,255},font,row);
    }
    SDL_RenderSetViewport(renderer_,&viewport);
    SDL_RenderSetClipRect(renderer_,clipped?&savedClip:nullptr);
    SDL_RenderSetScale(renderer_,sx,sy);nativeTextScale_=savedTextScale;
}

void Renderer::drawHud(const Game& game) {
    const int viewportWidth = game.battleState().active
        ? kBattleViewportWidth : nativeMapSceneThisFrame_ ? kMvScreenWidth : game.bookReadingActive()
            ? static_cast<int>(std::lround(kLogicalWidth * static_cast<double>(kMvScreenHeight) / kLogicalHeight)) : kLogicalWidth;
    const int viewportHeight = game.battleState().active
        ? kBattleViewportHeight : nativeMapSceneThisFrame_ || game.bookReadingActive() ? kMvScreenHeight : kLogicalHeight;
    // Vanilla Window_MapName: transparent 360x72 window, 18px padding,
    // 324x36 dimmer, and the map JSON's displayName centered below the meter.
    const std::string areaName = jString(game.map().raw,"displayName");
    const double mapUiScale=static_cast<double>(viewportHeight)/kMvScreenHeight;
    if (!game.battleState().active && !game.bookReadingActive() &&
        game.menuPage()==MenuPage::Closed && !areaName.empty() && game.map().nameOpacity>0.0) {
        const Uint8 opacity = static_cast<Uint8>(std::clamp(game.map().nameOpacity,0.0,255.0));
        const std::string key="@map-name-dimmer";
        auto background=textureCache_.find(key);
        if(background==textureCache_.end()) {
            SDL_Surface* strip=SDL_CreateRGBSurfaceWithFormat(0,324,1,32,SDL_PIXELFORMAT_RGBA32);
            if(strip) {
                for(int x=0;x<324;++x) {
                    const Uint8 alpha=static_cast<Uint8>(std::lround(153.0*(1.0-std::abs(x-161.5)/162.0)));
                    const SDL_Rect column{x,0,1,1};SDL_FillRect(strip,&column,SDL_MapRGBA(strip->format,0,0,0,alpha));
                }
                SDL_Texture* texture=SDL_CreateTextureFromSurface(renderer_,strip);SDL_FreeSurface(strip);
                if(texture) {
                    SDL_SetTextureBlendMode(texture,SDL_BLENDMODE_BLEND);
                    TextureEntry entry;entry.texture=texture;entry.width=324;entry.height=1;
                    entry.estimatedBytes=324*4;cachedTextureBytes_+=entry.estimatedBytes;
                    background=textureCache_.emplace(key,entry).first;
                }
            }
        }
        if(background!=textureCache_.end()) {
            background->second.lastUsed=++textureUseSequence_;
            SDL_SetTextureAlphaMod(background->second.texture,opacity);
            const SDL_Rect destination{static_cast<int>(std::lround(18*mapUiScale)),static_cast<int>(std::lround(18*mapUiScale)),
                static_cast<int>(std::lround(324*mapUiScale)),static_cast<int>(std::lround(36*mapUiScale))};
            SDL_RenderCopy(renderer_,background->second.texture,nullptr,&destination);
        }
        drawWindowText(areaName,{static_cast<int>(std::lround(18*mapUiScale)),static_cast<int>(std::lround(18*mapUiScale)),
            static_cast<int>(std::lround(324*mapUiScale)),static_cast<int>(std::lround(36*mapUiScale))},
            static_cast<int>(std::lround(26*mapUiScale)),SDL_Color{255,255,255,opacity},true);
    }
    if (game.gabVisible() && !game.gabText().empty()) {
        const bool battleGab = game.battleState().active;
        const double scale=battleGab?1.0:mapUiScale;
        // Window_Gab's window starts at (-18, MapY-18), so contents
        // start at (0, MapY), and text is inset (18,18) inside two rows.
        const int contentY = std::clamp(battleGab?game.gabBattleY():static_cast<int>(std::lround(game.gabMapY()*scale)),0,viewportHeight-1);
        const Uint8 opacity=static_cast<Uint8>(std::clamp(game.gabOpacity(),0.0,255.0));
        const int textX=static_cast<int>(std::lround(18*scale));
        const int textY=battleGab?16:static_cast<int>(std::lround(18*scale));
        const int textWidth=viewportWidth-textX*2;
        const int verticalPadding=battleGab?32:textY;
        const int availableTextHeight = viewportHeight - contentY - verticalPadding;
        int fontSize = std::clamp(static_cast<int>(std::lround(game.gabFontSize()*scale)), 12, 96);
        int lineSpacing = battleGab?std::max(20,fontSize+8):static_cast<int>(std::lround(36*scale));
        int textHeight = drawMessageText(
            game, game.gabText(), textX, textY, textWidth, 10000,
            SDL_Color{245,245,245,255}, fontSize, lineSpacing, true);
        while (battleGab && textHeight > availableTextHeight && fontSize > 12) {
            fontSize = std::max(12, fontSize - 2);
            lineSpacing = std::max(20, fontSize + 8);
            textHeight = drawMessageText(
                game, game.gabText(), textX, textY, textWidth, 10000,
                SDL_Color{245,245,245,255}, fontSize, lineSpacing, true);
        }
        const int contentHeight = std::min(viewportHeight-contentY,battleGab?textHeight+verticalPadding:static_cast<int>(std::lround(72*scale)));
        SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
        // The supplied GabWindow uses a 25% solid / 75% gradient background.
        // Cache the strip so a flavour line doesn't add 816 Vita draw calls.
        const std::string key = battleGab ? "@gab-dimmer:battle" : "@gab-dimmer:map";
        auto background = textureCache_.find(key);
        if (background == textureCache_.end()) {
            SDL_Surface* surface = SDL_CreateRGBSurfaceWithFormat(0, 256, 1, 32, SDL_PIXELFORMAT_RGBA32);
            if (surface) {
                for (int x = 0; x < 256; ++x) {
                    const double fraction = std::clamp((x - 64) / 191.0, 0.0, 1.0);
                    const Uint8 alpha = static_cast<Uint8>(std::lround(153 - (battleGab ? 153 : 76) * fraction));
                    static_cast<Uint32*>(surface->pixels)[x] = SDL_MapRGBA(surface->format, 0, 0, 0, alpha);
                }
                TextureEntry entry;
                entry.texture = SDL_CreateTextureFromSurface(renderer_, surface);
                SDL_FreeSurface(surface);
                if (entry.texture) {
                    SDL_SetTextureBlendMode(entry.texture, SDL_BLENDMODE_BLEND);
                    entry.width = 256;
                    entry.height = 1;
                    entry.estimatedBytes = 1024;
                    cachedTextureBytes_ += entry.estimatedBytes;
                    background = textureCache_.emplace(key, entry).first;
                }
            }
        }
        if (background != textureCache_.end()) {
            background->second.lastUsed = ++textureUseSequence_;
            SDL_SetTextureAlphaMod(background->second.texture, opacity);
            const SDL_Rect destination{0, contentY, viewportWidth, contentHeight};
            SDL_RenderCopy(renderer_, background->second.texture, nullptr, &destination);
        } else {
            fillRect(0, contentY, viewportWidth, contentHeight,
                SDL_Color{0,0,0,static_cast<Uint8>(153 * opacity / 255)});
        }
        const SDL_Rect gabClip{0, contentY, viewportWidth, contentHeight};
        SDL_RenderSetClipRect(renderer_, &gabClip);
        drawMessageText(game, game.gabText(), textX, contentY + textY, textWidth,
                        std::max(0, contentHeight - textY),
                        SDL_Color{245,245,245,opacity}, fontSize, lineSpacing);
        SDL_RenderSetClipRect(renderer_, nullptr);
    }
    const auto& dialogue = game.dialogue();
    // Vita name entry belongs entirely to the system IME. Suppress the whole
    // fallback message/input window, including frames before it opens and
    // while its dismissal buttons are being released. Numeric input stays native.
    const bool systemNameEntry =
#if TERMINA_VITA
        dialogue.inputMode && !dialogue.numericInput;
#else
        false;
#endif
    if (dialogue.visible && !dialogue.scrollMode && !systemNameEntry) {
        const auto& d = game.dialogue();
        constexpr int maxVisibleChoiceRows = 8;
        const int choiceStart = std::clamp(
            d.choiceScrollOffset, 0,
            std::max(0, static_cast<int>(d.choices.size()) - maxVisibleChoiceRows));
        const int choiceEnd = std::min(
            static_cast<int>(d.choices.size()), choiceStart + maxVisibleChoiceRows);
        constexpr int messageWindowHeight = 186;
        const int bottomMargin = kVitaBuild ? 0 : 8;
        const int messagePosition = std::clamp(d.messagePosition, 0, 2);
        const int windowY = messagePosition * (viewportHeight - messageWindowHeight) / 2 -
            (messagePosition == 2 ? bottomMargin : 0);
        const double choiceUiScale =
            static_cast<double>(viewportHeight) / kMvScreenHeight;
        const int choiceWindowPadding = static_cast<int>(
            std::lround(18.0 * choiceUiScale));
        const int choiceTextPadding = static_cast<int>(
            std::lround(6.0 * choiceUiScale));
        const int choiceRowHeight = static_cast<int>(
            std::lround(36.0 * choiceUiScale));
        const int choiceFontSize = static_cast<int>(
            std::lround(28.0 * choiceUiScale));
        // MV Window_ChoiceList uses 18px window padding and 36px rows.
        const int choiceWindowHeight = d.choicesVisible
            ? std::min(viewportHeight, choiceWindowPadding * 2 +
                choiceRowHeight * std::min(choiceEnd - choiceStart,
                                           maxVisibleChoiceRows)) : 0;
        int choiceWindowWidth = 0;
        int choiceWindowX = 0;
        int choiceWindowY = windowY;
        if (d.choicesVisible) {
            const int minimumTextWidth = static_cast<int>(
                std::lround(96.0 * choiceUiScale));
            int widestChoice = minimumTextWidth;
            for (const std::string& choice : d.choices) {
                int textWidth = 0;
                // MV measures drawTextEx, so escape codes consume only their
                // rendered width and icons use the same scale as the row.
                // Cache static labels just like plain text. Variable/actor/
                // party/currency substitutions must be measured live.
                bool dynamic = false;
                for (std::size_t i = 0; i + 1 < choice.size(); ++i)
                    if (choice[i] == '\\' && std::string("VvNnPpGg").find(choice[i+1]) != std::string::npos)
                        dynamic = true;
                const std::string key = "choice:" + std::to_string(choiceFontSize) + ":" +
                    std::to_string(choiceRowHeight) + ":" + choice;
                const auto cached = textWidthCache_.find(key);
                if (!dynamic && cached != textWidthCache_.end()) textWidth = cached->second;
                else {
                    drawMessageText(game, choice, 0, 0, 1000000, choiceRowHeight,
                        {255,255,255,255}, choiceFontSize, choiceRowHeight,
                        true, choiceUiScale, &textWidth);
                    if (!dynamic) {
                        if (textWidthCache_.size() >= 512) textWidthCache_.clear();
                        textWidthCache_.emplace(key, textWidth);
                    }
                }
                widestChoice = std::max(widestChoice,
                    textWidth + choiceTextPadding * 2);
            }
            choiceWindowWidth = std::min(viewportWidth,
                widestChoice + choiceWindowPadding * 2);
            choiceWindowX = d.choicePosition == 0 ? 0
                : d.choicePosition == 2 ? viewportWidth - choiceWindowWidth
                : (viewportWidth - choiceWindowWidth) / 2;
            choiceWindowY = d.choiceWithMessage
                ? (windowY >= viewportHeight / 2
                    ? std::max(0, windowY - choiceWindowHeight)
                    : windowY + messageWindowHeight)
                : viewportHeight - bottomMargin - choiceWindowHeight;
        }
        const auto drawBackground = [this, &game](
            MessageBackground background, int x, int y, int width, int height) {
            switch (background) {
            case MessageBackground::Window:
                drawMessageWindow(game, x, y, width, height);
                break;
            case MessageBackground::Dim:
                drawMessageDimmer(x, y, width, height);
                break;
            case MessageBackground::Transparent:
                break;
            }
        };
        if (!d.choicesVisible || d.choiceWithMessage)
            drawBackground(d.background, 0, windowY, viewportWidth,
                           messageWindowHeight);
        if (d.choicesVisible)
            drawBackground(d.choiceBackground, choiceWindowX, choiceWindowY,
                           choiceWindowWidth, choiceWindowHeight);
        if (!d.speakerName.empty()) {
            const int nameWidth = std::clamp(
                40 + static_cast<int>(d.speakerName.size()) * 14, 110, 360);
            const double nameCenter = d.speakerNamePosition == 2 ? viewportWidth * 0.3
                : d.speakerNamePosition == 3 ? viewportWidth * 0.5
                : d.speakerNamePosition == 4 ? viewportWidth * 0.7
                : d.speakerNamePosition == 5 ? viewportWidth - nameWidth * 0.5
                : nameWidth * 0.5 + 24.0;
            const int nameX = std::clamp(
                static_cast<int>(std::lround(nameCenter - nameWidth * 0.5)),
                0, viewportWidth - nameWidth);
            const int nameY = std::max(4, windowY - 38);
            drawPanel(nameX, nameY, nameWidth, 34, SDL_Color{145,155,168,255});
            const SDL_Rect nameClip{nameX + 8, nameY + 3, nameWidth - 16, 28};
            SDL_RenderSetClipRect(renderer_, &nameClip);
            drawMessageText(game, d.speakerName, nameX + 10, nameY + 6,
                            nameWidth - 20, 24, SDL_Color{255,235,185,255}, 20, 24);
            SDL_RenderSetClipRect(renderer_, nullptr);
        }
        if (!d.lines.empty()) {
            const SDL_Rect innerClip{18, windowY + 12, viewportWidth - 36,
                                     messageWindowHeight - 24};
            SDL_RenderSetClipRect(renderer_, &innerClip);
            const int y = windowY + 18;
            std::string messageText;
            const bool startsWithSpeakerHeader =
                !d.lines.empty() && isTerminaSpeakerHeaderLine(d.lines.front());
            for (std::size_t i = 0; i < d.lines.size(); ++i) {
                const std::string& line = d.lines[i];
                if (!messageText.empty() && i == 1 && startsWithSpeakerHeader) {
                    messageText.push_back('\n');
                } else if (!messageText.empty() && !line.empty() &&
                    !std::isspace(static_cast<unsigned char>(messageText.back())) &&
                    !std::isspace(static_cast<unsigned char>(line.front()))) {
                    messageText.push_back(' ');
                }
                messageText += line;
            }
            if (!messageText.empty())
                drawMessageText(game, messageText, 24, y,
                    viewportWidth - 48,
                    windowY + messageWindowHeight - 12 - y,
                    SDL_Color{245,245,245,255});
            SDL_RenderSetClipRect(renderer_, nullptr);
        }
        if (game.dialogue().inputMode) {
            const int inputY = std::clamp(windowY + 26, windowY + 18,
                windowY + messageWindowHeight - 70);
            drawPanel(24, inputY, 520, 56, SDL_Color{180,190,200,255});
            const SDL_Rect inputClip{28, inputY + 4, 512, 48};
            SDL_RenderSetClipRect(renderer_, &inputClip);
            int cellWidth = measureTextWidth(d.numericInput ? "0" : "A", 24);
#if TERMINA_HAS_FREETYPE
            FT_Face inputFont = !d.numericInput && nameEditFont_ ? nameEditFont_ : gameFont_;
            if (inputFont && FT_Set_Pixel_Sizes(inputFont, 0, 24) == 0 && FT_Load_Char(inputFont,
                d.numericInput ? '0' : 'A', FT_LOAD_DEFAULT) == 0) cellWidth = inputFont->glyph->advance.x >> 6;
#endif
            int position = static_cast<int>(decodeUtf8(d.inputText).size());
            position = std::clamp(position, 0, std::max(0, d.inputMaxLength - (d.numericInput ? 1 : 0)));
            drawWindowCursor(game, d.numericInput ? CursorWindow::NumberInput : CursorWindow::NameInput, inputClip,
                {12 + position * cellWidth,8,std::max(1,cellWidth),static_cast<int>(std::lround(36 * choiceUiScale))},
                d.numericInput, choiceUiScale);
            drawText(d.inputText, 40, inputY + 12, 2,
                     SDL_Color{255,245,205,255}, 485, 0, true,
                     !d.numericInput);
            SDL_RenderSetClipRect(renderer_, nullptr);
        } else if (game.dialogue().choicesVisible) {
            const int firstChoiceY = choiceWindowY + choiceWindowPadding;
            const SDL_Rect choicesClip{
                choiceWindowX + choiceWindowPadding,
                choiceWindowY + choiceWindowPadding,
                choiceWindowWidth - choiceWindowPadding * 2,
                choiceWindowHeight - choiceWindowPadding * 2};
            SDL_RenderSetClipRect(renderer_, &choicesClip);
            for (int i = choiceStart; i < choiceEnd; ++i) {
                const std::size_t index = static_cast<std::size_t>(i);
                const bool selected = i == d.selectedChoice;
                const bool enabled = index >= d.choiceEnabled.size() || d.choiceEnabled[index];
                const int rowY = firstChoiceY + (i - choiceStart) * choiceRowHeight;
                if (selected) drawWindowCursor(game, CursorWindow::Choices, choicesClip,
                    {0, rowY - choicesClip.y, choicesClip.w, choiceRowHeight}, true, choiceUiScale);
                const SDL_Color color = enabled
                    ? SDL_Color{245,245,245,255}
                    : SDL_Color{110,110,110,255};
                drawMessageText(game, d.choices[index],
                    choiceWindowX + choiceWindowPadding + choiceTextPadding,
                    rowY, choiceWindowWidth - choiceWindowPadding * 2 -
                        choiceTextPadding * 2,
                    choiceRowHeight, color, choiceFontSize,
                    choiceRowHeight, false, choiceUiScale);
            }
            SDL_RenderSetClipRect(renderer_, nullptr);
            if (choiceStart > 0 || choiceEnd < static_cast<int>(d.choices.size())) {
                SDL_SetRenderDrawColor(renderer_, 200, 205, 215, 220);
                const auto drawChevron = [this](int centerX, int centerY, bool up) {
                    for (int row = 0; row < 5; ++row) {
                        const int halfWidth = up ? row : 4 - row;
                        const int y = centerY + row - 2;
                        SDL_RenderDrawLine(renderer_, centerX - halfWidth, y,
                                           centerX + halfWidth, y);
                    }
                };
                if (choiceStart > 0)
                    drawChevron(choiceWindowX + choiceWindowWidth - 18,
                                choiceWindowY + 18, true);
                if (choiceEnd < static_cast<int>(d.choices.size()))
                    drawChevron(choiceWindowX + choiceWindowWidth - 18,
                                choiceWindowY + choiceWindowHeight - 18,
                                false);
            }
        }
        if (!game.dialogue().inputMode && !game.dialogue().choicesVisible) {
            if (!drawWindowSkinPauseSign(game, viewportWidth / 2,
                                         windowY + messageWindowHeight)) {
                SDL_SetRenderDrawColor(renderer_, 30, 110, 255, 230);
                for (int row = 0; row < 6; ++row) {
                    SDL_RenderDrawLine(renderer_, viewportWidth / 2 - 5 + row,
                        windowY + messageWindowHeight - 8 + row,
                        viewportWidth / 2 + 5 - row,
                        windowY + messageWindowHeight - 8 + row);
                }
            }
        }
    }
}

void Renderer::drawMenuBackground(const Game& game, double frameTimeSeconds) {
    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
    if(game.menuPage()==MenuPage::Craft || (game.fileSceneActive() && game.savefileBackground().empty())) {
        if(menuSnapshotTexture_ && !menuSnapshotPixels_ && !menuSnapshotWork_.valid()) {
            const SDL_Rect destination{0,0,kLogicalWidth,kLogicalHeight};
            SDL_RenderCopy(renderer_,menuSnapshotTexture_,nullptr,&destination);
        }
        return;
    }
    if(game.fileSceneActive()) {
        const auto* background=textureEntryFor(game.resolveAsset("system",game.savefileBackground()));
        if(background && background->texture) {
            const SDL_Rect target{0,0,kLogicalWidth,kLogicalHeight};
            SDL_RenderCopy(renderer_,background->texture,nullptr,&target);
        }
        return;
    }
    fillRect(0, 0, kLogicalWidth, kLogicalHeight, SDL_Color{0,0,0,165});
    if (!game.menuBackgroundName().empty()) {
        const fs::path backgroundPath = game.resolveAsset(
            "menuBackgrounds", game.menuBackgroundName());
        SDL_Texture* background = textureFor(backgroundPath);
        const auto texture = backgroundPath.empty() ? textureCache_.end()
            : textureCache_.find(backgroundPath.lexically_normal().string());
        if (background && texture != textureCache_.end() &&
            texture->second.width > 0 && texture->second.height > 0) {
            const double scaleX = game.menuBackgroundScalesToViewport()
                ? static_cast<double>(kLogicalWidth) / texture->second.width
                : 1.0;
            const double scaleY = game.menuBackgroundScalesToViewport()
                ? static_cast<double>(kLogicalHeight) / texture->second.height
                : 1.0;
            const int tileWidth = std::max(1, static_cast<int>(std::lround(
                texture->second.width * scaleX * game.menuBackgroundScale())));
            const int tileHeight = std::max(1, static_cast<int>(std::lround(
                texture->second.height * scaleY * game.menuBackgroundScale())));
            if (frameTimeSeconds > 0.0 && frameTimeSeconds <= 2.0) {
                menuBackgroundScrollX_ += game.menuBackgroundScrollX() *
                    frameTimeSeconds * 60.0 * game.menuBackgroundScale();
                menuBackgroundScrollY_ += game.menuBackgroundScrollY() *
                    frameTimeSeconds * 60.0 * game.menuBackgroundScale();
            }
            menuBackgroundScrollX_ = std::fmod(
                menuBackgroundScrollX_, static_cast<double>(tileWidth));
            menuBackgroundScrollY_ = std::fmod(
                menuBackgroundScrollY_, static_cast<double>(tileHeight));
            if (menuBackgroundScrollX_ < 0.0)
                menuBackgroundScrollX_ += tileWidth;
            if (menuBackgroundScrollY_ < 0.0)
                menuBackgroundScrollY_ += tileHeight;
            const int offsetX = static_cast<int>(std::lround(menuBackgroundScrollX_));
            const int offsetY = static_cast<int>(std::lround(menuBackgroundScrollY_));
            if (game.menuBackgroundScalesToViewport()) {
                for (int y : {-offsetY, tileHeight - offsetY}) {
                    for (int x : {-offsetX, tileWidth - offsetX}) {
                        const SDL_Rect destination{x, y, tileWidth, tileHeight};
                        SDL_RenderCopy(renderer_, background, nullptr,
                                       &destination);
                    }
                }
            } else {
                for (int y = -offsetY; y < kLogicalHeight; y += tileHeight) {
                    for (int x = -offsetX; x < kLogicalWidth; x += tileWidth) {
                    const SDL_Rect destination{x, y, tileWidth, tileHeight};
                    SDL_RenderCopy(renderer_, background, nullptr, &destination);
                    }
                }
            }
        }
    }
}

void Renderer::drawMenu(const Game& game, double frameTimeSeconds) {
    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
    (void)frameTimeSeconds;
    if (game.menuPage() == MenuPage::ConfirmTitle) {
        loadMessagePalette(game);
        constexpr int x = (816 - 240) / 2, y = (624 - 108) / 2;
        drawWindowSkinPanel(game, x, y, 240, 108);
        const auto& terms = objectValue(objectValue(game.system(), "terms"), "commands");
        for (int i = 0; i < 2; ++i) {
            if (game.menuSelection() == i) drawWindowCursor(game, CursorWindow::GameEnd,
                {x + 18, y + 18, 204, 72}, {0, i * 36, 204, 36});
            drawWindowText(stringAt(terms,i==0?21:22,i==0?"To Title":"Cancel"),{x+24,y+18+i*36,192,36},game.menuFontSize(),messageTextPalette_[0],true);
        }
        return;
    }
    if (game.menuPage() == MenuPage::Root || game.menuPage() == MenuPage::Party ||
        game.menuPage() == MenuPage::ConfirmTitle) {
        const bool actorTargetOverlay = game.menuPage() == MenuPage::Party && game.menuStage() == 1;
        const auto& commandTerms = game.system()["terms"]["commands"];
        const auto commandTerm = [&commandTerms](
            std::size_t index, const char* fallback) {
            return commandTerms.is_array() && index < commandTerms.size() &&
                commandTerms[index].is_string()
                ? commandTerms[index].get<std::string>()
                : std::string(fallback);
        };
        const std::array<std::string, 6> options{
            commandTerm(4, "Item"), commandTerm(5, "Skill"),
            commandTerm(6, "Equip"), "Synthesis",
            commandTerm(11, "Options"), commandTerm(10, "Game End")
        };
        const int commandWidth = actorTargetOverlay ? 0 : std::clamp(
            game.menuCommandWindowWidth(), 48, kMenuCanvasWidth);
        const int commandColumns = std::clamp(
            game.menuCommandColumns(), 1, static_cast<int>(options.size()));
        const int commandRows = std::min(
            10, (static_cast<int>(options.size()) + commandColumns - 1) /
                commandColumns);
        const int commandHeight = std::min(
            kMenuCanvasHeight, commandRows * 36 + 36);
        const int commandX = game.menuCommandOnRight()
            ? kMenuCanvasWidth - commandWidth : 0;
        const int statusX = game.menuCommandOnRight() ? 0 : commandWidth;
        const int statusWidth = kMenuCanvasWidth - commandWidth;
        if (!game.menuActorWindowHidden()) {
            if (!drawWindowSkinPanel(game, statusX, 0, statusWidth,
                                     kMenuCanvasHeight))
                drawPanel(statusX, 0, statusWidth, kMenuCanvasHeight,
                          SDL_Color{20,23,30,192});
        }
        if (!actorTargetOverlay && !drawWindowSkinPanel(game, commandX, 0, commandWidth,
                                 commandHeight))
            drawPanel(commandX, 0, commandWidth, commandHeight,
                      SDL_Color{20,23,30,192});
        loadMessagePalette(game);
        const fs::path iconPath = game.resolveAsset("system", "IconSet");
        SDL_Texture* icons = textureFor(iconPath);
        const auto iconTexture = iconPath.empty() ? textureCache_.end()
            : textureCache_.find(iconPath.lexically_normal().string());
        const int iconSetWidth = iconTexture == textureCache_.end()
            ? 0 : iconTexture->second.width;
        const int iconSetHeight = iconTexture == textureCache_.end()
            ? 0 : iconTexture->second.height;
        const int itemWidth = std::max(
            1, (commandWidth - 36) / commandColumns);
        for (std::size_t i = 0; !actorTargetOverlay && i < options.size(); ++i) {
            const int column = static_cast<int>(i) % commandColumns;
            const int row = static_cast<int>(i) / commandColumns;
            const int itemX = commandX + 18 + column * itemWidth;
            const int itemY = 18 + row * 36;
            const bool rootActive = game.menuPage() == MenuPage::Root;
            if (static_cast<int>(i) == (rootActive ? game.menuSelection() : game.menuReturnSelection()))
                drawWindowCursor(game, CursorWindow::MenuCommand,
                    {commandX + 18, 18, commandWidth - 36, commandHeight - 36},
                    {column * itemWidth, row * 36, itemWidth, 36}, rootActive);
            const int iconIndex = game.menuCommandIcon(options[i]);
            int textX = itemX + 6;
            int textWidth = std::max(0, itemWidth - 12);
            if (icons && iconIndex > 0 &&
                (iconIndex % 16) * 32 + 32 <= iconSetWidth &&
                (iconIndex / 16) * 32 + 32 <= iconSetHeight) {
                const SDL_Rect source{
                    (iconIndex % 16) * 32, (iconIndex / 16) * 32, 32, 32
                };
                const SDL_Rect destination{itemX + 2, itemY + 2, 32, 32};
                SDL_RenderCopy(renderer_, icons, &source, &destination);
                textX += 30;
                textWidth = std::max(0, textWidth - 30);
            }
            if (textWidth > 0)
                drawText(options[i], textX, itemY, 1,
                         messageTextPalette_[0], textWidth, 28, false);
        }

        const auto members = game.partyStatus();
        const int actorColumns = game.menuBustActorCount();
        const int memberCount = std::min(
            actorColumns, static_cast<int>(members.size()));
        if (memberCount == 0) {
            if (!game.menuActorWindowHidden())
                drawText("(No party members)", statusX + 24, 144, 1,
                         messageTextPalette_[0], statusWidth - 48, 28);
        } else if (!game.menuActorWindowHidden()) {
            const int statusPadding = 18;
            const int statusContentX = statusX + statusPadding;
            const int statusContentY = statusPadding;
            const int statusContentWidth = statusWidth - statusPadding * 2;
            const int columnWidth = statusContentWidth / actorColumns;
            const int bustY = game.menuBustY();
            const int bustHeight = game.menuBustHeight();
            const SDL_Rect contentsClip{
                statusContentX, statusContentY, statusContentWidth,
                kMenuCanvasHeight - statusPadding * 2
            };
            SDL_RenderSetClipRect(renderer_, &contentsClip);
            const auto drawGauge = [this, &game](int x, int y, int width, double rate,
                std::size_t color1, std::size_t color2, const std::string& shape) {
                drawCachedMenuGauge(game, x, y, width, rate, color1, color2, shape);
            };
            for (int i = 0; i < memberCount; ++i) {
                const PartyMemberStatus& member =
                    members[static_cast<std::size_t>(i)];
                const int columnX = statusContentX + i * columnWidth;
                const int itemY = statusContentY;
                const bool allTargets = actorTargetOverlay && game.menuTargetsAll();
                if (game.menuPage() == MenuPage::Party && (allTargets ? i == 0 : i == game.menuSelection()))
                    drawWindowCursor(game, CursorWindow::MenuActors, contentsClip,
                        {allTargets ? 0 : i * columnWidth, 0, allTargets ? contentsClip.w : columnWidth, kMenuCanvasHeight - 36});
                const std::string bustName = member.faceName.empty()
                    ? std::string{} : member.faceName + "_" +
                        std::to_string(member.faceIndex + 1);
                const fs::path bustPath = game.resolveAsset("pictures", bustName);
                SDL_Texture* bust = textureFor(bustPath);
                const auto texture = textureCache_.find(
                    bustPath.lexically_normal().string());
                if (bust && texture != textureCache_.end() &&
                    texture->second.width > 0 && texture->second.height > 0) {
                const int sourceX = (texture->second.width - columnWidth) / 2;
                const int sourceY = 0;
                const int sourceWidth = std::min(
                    columnWidth, texture->second.width - std::max(0, sourceX));
                    const int sourceHeight = std::min(
                        bustHeight, texture->second.height);
                const SDL_Rect source{std::max(0, sourceX), sourceY,
                                      sourceWidth, sourceHeight};
                const SDL_Rect destination{
                    columnX + (columnWidth - sourceWidth) / 2 - 1,
                    itemY + bustY, sourceWidth, sourceHeight
                };
                if (sourceWidth > 0 && sourceHeight > 0)
                    SDL_RenderCopy(renderer_, bust, &source, &destination);
                }
                const int textX = columnX + 5;
                const int gaugeWidth = std::max(100, columnWidth - 6) - 5;
                if (game.menuExpGaugeEnabled() &&
                    game.menuBustExpLine() >= 0) {
                    const int hungerX = textX + game.menuExpGaugeOffsetX();
                    const int hungerY = itemY +
                        game.menuBustExpLine() * 36 +
                        game.menuExpGaugeOffsetY();
                    const Json& basicTerms =
                        game.system()["terms"]["basic"];
                    const std::string hungerLabel =
                        basicTerms.is_array() && basicTerms.size() > 9 &&
                                basicTerms[9].is_string()
                            ? basicTerms[9].get<std::string>() : "EXP";
                    std::ostringstream hungerPercentStream;
                    hungerPercentStream << std::fixed << std::setprecision(2)
                        << std::floor(std::clamp(member.hungerRate, 0.0, 1.0) *
                                      10000.0) / 100.0;
                    std::string hungerPercent = hungerPercentStream.str();
                    while (!hungerPercent.empty() &&
                           hungerPercent.back() == '0')
                        hungerPercent.pop_back();
                    if (!hungerPercent.empty() && hungerPercent.back() == '.')
                        hungerPercent.pop_back();
                    hungerPercent += "%";
                    drawGauge(hungerX,
                        hungerY + 36 - game.menuGaugeHeight() - 1,
                        gaugeWidth, member.hungerRate, 0, 8,
                        game.menuExpGaugeShape());
                    drawText(hungerLabel, hungerX, hungerY, 1,
                             messageTextPalette_[16], 72, game.menuFontSize(), false);
                    drawText(hungerPercent,
                        hungerX + gaugeWidth - 2 -
                            measureTextWidth(hungerPercent, game.menuFontSize()),
                        hungerY, 1, messageTextPalette_[0],
                        gaugeWidth, game.menuFontSize(), false);
                }
                if (game.menuBustNameLine() >= 0) {
                const double hpRate = member.maxHp > 0
                    ? static_cast<double>(member.hp) / member.maxHp : 0.0;
                const std::size_t nameColor = member.hp <= 0
                    ? 18 : hpRate < 0.25 ? 17 : 0;
                drawText(member.name, textX,
                    itemY + game.menuBustNameLine() * 36, 1,
                    messageTextPalette_[nameColor], 168, 28, false);
                }
                if (game.menuBustNicknameLine() >= 0)
                drawText(member.nickname, textX,
                    itemY + game.menuBustNicknameLine() * 36, 1,
                    messageTextPalette_[0], 270, 28, false);
                if (game.menuBustStateLine() >= 0) {
                int iconX = textX;
                const int iconY = itemY +
                    game.menuBustStateLine() * 36 + 2;
                for (const int stateIcon : member.stateIcons) {
                    if (!icons || iconX + 32 >
                            statusContentX + statusContentWidth ||
                        stateIcon < 0 ||
                        (stateIcon % 16) * 32 + 32 >
                            iconSetWidth ||
                        (stateIcon / 16) * 32 + 32 >
                            iconSetHeight) break;
                    const SDL_Rect source{
                        (stateIcon % 16) * 32,
                        (stateIcon / 16) * 32, 32, 32
                    };
                    const SDL_Rect destination{iconX, iconY, 32, 32};
                    SDL_RenderCopy(renderer_, icons, &source, &destination);
                    iconX += 32;
                }
                }
                if (game.menuBustBarsEnabled()) {
                const int gaugeX = textX;
                const int valueFont = game.menuGaugeFontSize();
                const Json& basicTerms =
                    game.system()["terms"]["basic"];
                const auto basicTerm = [&basicTerms](
                        std::size_t index, const char* fallback) {
                        return basicTerms.is_array() &&
                            index < basicTerms.size() &&
                            basicTerms[index].is_string()
                            ? basicTerms[index].get<std::string>()
                            : std::string(fallback);
                    };
                    const std::string bodyLabel = basicTerm(2, "Body");
                    const std::string mindLabel = basicTerm(4, "Mind");
                    const int hpValueY =
                        itemY + game.menuBustBarsLine() * 36;
                    drawGauge(gaugeX, hpValueY + 35 -
                        game.menuGaugeHeight(), gaugeWidth,
                        member.maxHp > 0
                            ? static_cast<double>(member.hp) / member.maxHp : 0.0,
                        20, 21, game.menuHpGaugeShape());
                    drawText(bodyLabel, gaugeX + 1, hpValueY, 1,
                        messageTextPalette_[16], gaugeWidth, valueFont, false);
                    const double hpRate = member.maxHp > 0
                        ? static_cast<double>(member.hp) / member.maxHp : 0.0;
                    const std::size_t hpColor = member.hp <= 0
                        ? 18 : hpRate < 0.25 ? 17 : 0;
                    drawText(std::to_string(member.hp),
                        gaugeX + gaugeWidth - 2 -
                            measureTextWidth(std::to_string(member.hp), valueFont),
                        hpValueY, 1, messageTextPalette_[hpColor],
                        gaugeWidth, valueFont, false);
                    const int mpValueY =
                        itemY + (game.menuBustBarsLine() + 1) * 36;
                    drawGauge(gaugeX, mpValueY + 35 -
                        game.menuGaugeHeight(), gaugeWidth,
                        member.maxMp > 0
                            ? static_cast<double>(member.mp) / member.maxMp : 0.0,
                        22, 23, game.menuMpGaugeShape());
                    drawText(mindLabel, gaugeX + 1, mpValueY, 1,
                        messageTextPalette_[16], gaugeWidth, valueFont, false);
                    drawText(std::to_string(member.mp),
                        gaugeX + gaugeWidth - 2 -
                            measureTextWidth(std::to_string(member.mp), valueFont),
                        mpValueY, 1, messageTextPalette_[0],
                        gaugeWidth, valueFont, false);
                }
            }
            SDL_RenderSetClipRect(renderer_, nullptr);
        }

        return;
    }

    drawPauseSubmenu(game);
    return;
}

void Renderer::drawBattleDamagePopups(const Game& game) {
    const BattleState& battle = battlePreview_?*battlePreview_:game.battleState();
    if (battle.damagePopups.empty()) return;
    const auto members = game.partyStatus();

    const fs::path sheetPath = game.resolveAsset("system", "Damage");
    TextureEntry* sheet = textureEntryFor(sheetPath);
    if (!sheet || !sheet->texture || sheet->width < 10 ||
        sheet->height < 5) {
        if (!damagePopupAssetFailureReported_) {
            std::cerr << "[Termina battle] Could not use the Damage.png "
                         "popup sheet; falling back to text.\n";
            damagePopupAssetFailureReported_ = true;
        }
        for (const BattleDamagePopup& popup : battle.damagePopups) {
            if (popup.elapsedFrames >= game.battleDamagePopupDurationFrames())
                continue;
            const int duration = game.battleDamagePopupDurationFrames();
            const double fadeStart = std::max(0, duration - 10);
            const double fade = popup.elapsedFrames <= fadeStart ? 1.0 :
                std::clamp((duration - popup.elapsedFrames) /
                           std::max(1.0, duration - fadeStart), 0.0, 1.0);
            const Uint8 alpha = static_cast<Uint8>(std::lround(255.0 * fade));
            const SDL_Color color = popup.value < 0
                ? SDL_Color{120,245,145,alpha}
                : popup.mpDamage
                    ? SDL_Color{130,190,255,alpha}
                    : SDL_Color{255,245,220,alpha};
            const std::string digits = popup.missed ? "Miss" : std::to_string(std::abs(popup.value));
            int x = 0;
            int y = 0;
            if (popup.enemyTarget) {
                if (popup.targetIndex < 0 ||
                    static_cast<std::size_t>(popup.targetIndex) >=
                        battle.enemies.size()) continue;
                const BattleEnemy& enemy =
                    battle.enemies[static_cast<std::size_t>(popup.targetIndex)];
                if (enemy.hidden || enemy.escaped) continue;
                x = enemy.x;
                y = enemy.y - 8;
            } else {
                if (popup.targetIndex < 0 ||
                    static_cast<std::size_t>(popup.targetIndex) >= members.size())
                    continue;
                const BattleSpritePoint home =
                    frontViewActorHome(popup.targetIndex);
                x = home.x - 32;
                y = home.y;
            }
            const int textWidth = static_cast<int>(digits.size()) * 20;
            drawText(digits, x - textWidth / 2,
                     y - 40 - static_cast<int>(popup.elapsedFrames / 3.0),
                     1, color, textWidth + 4, 24, false);
        }
        return;
    }

    const double digitWidth = static_cast<double>(sheet->width) / 10.0;
    const double digitHeight = static_cast<double>(sheet->height) / 5.0;
    const int destinationWidth = static_cast<int>(std::lround(digitWidth));
    const int destinationHeight = static_cast<int>(std::lround(digitHeight));
    const int duration = game.battleDamagePopupDurationFrames();
    const double overlap = game.battleDamagePopupOverlapRate();
    SDL_SetTextureBlendMode(sheet->texture, SDL_BLENDMODE_BLEND);
    for (std::size_t i = 0; i < battle.damagePopups.size(); ++i) {
        const BattleDamagePopup& popup = battle.damagePopups[i];
        if (popup.elapsedFrames >= duration) continue;

        int stackDepth = 1;
        if (game.battleDamagePopupNewestBottom()) {
            for (std::size_t j = i + 1; j < battle.damagePopups.size(); ++j) {
                const BattleDamagePopup& other = battle.damagePopups[j];
                if (other.enemyTarget == popup.enemyTarget &&
                    other.targetIndex == popup.targetIndex &&
                    other.elapsedFrames < duration) ++stackDepth;
            }
        } else {
            for (std::size_t j = 0; j < i; ++j) {
                const BattleDamagePopup& other = battle.damagePopups[j];
                if (other.enemyTarget == popup.enemyTarget &&
                    other.targetIndex == popup.targetIndex &&
                    other.elapsedFrames < duration) ++stackDepth;
            }
        }

        int centerX = 0;
        int centerY = 0;
        if (popup.enemyTarget) {
            if (popup.targetIndex < 0 ||
                static_cast<std::size_t>(popup.targetIndex) >=
                    battle.enemies.size()) continue;
            const BattleEnemy& enemy =
                battle.enemies[static_cast<std::size_t>(popup.targetIndex)];
            if (enemy.hidden || enemy.escaped) continue;
            centerX = enemy.x;
            centerY = enemy.y - 8;
        } else {
            if (popup.targetIndex < 0 ||
                static_cast<std::size_t>(popup.targetIndex) >= members.size() ||
                popup.targetIndex >= 4) continue;
            const BattleSpritePoint home = frontViewActorHome(popup.targetIndex);
            centerX = home.x - 32;
            centerY = home.y;
        }

        const std::string digits = std::to_string(std::abs(popup.value));
        const int row = (popup.mpDamage ? 2 : 0) + (popup.value < 0 ? 1 : 0);
        const int sourceY = static_cast<int>(std::floor(row * digitHeight));
        const int sourceBottom = static_cast<int>(
            std::floor((row + 1) * digitHeight));
        const int stackOffset = static_cast<int>(std::lround(
            stackDepth * digitHeight * overlap));
        const int durationFrame = std::clamp(
            static_cast<int>(popup.elapsedFrames), 0, duration);
        const double fadeStart = std::max(0, duration - 10);
        const double fade = popup.elapsedFrames <= fadeStart ? 1.0 :
            std::clamp((duration - popup.elapsedFrames) /
                       std::max(1.0, duration - fadeStart), 0.0, 1.0);
        SDL_SetTextureAlphaMod(sheet->texture,
            static_cast<Uint8>(std::lround(255.0 * fade)));
        if (popup.missed) {
            // MV Sprite_Damage.createMiss: the first four cells of atlas row 4.
            const SDL_Rect source{0, static_cast<int>(digitHeight * 4),
                static_cast<int>(digitWidth * 4), destinationHeight};
            const SDL_Rect destination{centerX - source.w / 2,
                centerY - destinationHeight - stackOffset - 40,
                source.w, source.h};
            SDL_RenderCopy(renderer_, sheet->texture, &source, &destination);
            continue;
        }
        for (std::size_t digitIndex = 0; digitIndex < digits.size();
             ++digitIndex) {
            const int digit = digits[digitIndex] - '0';
            const int sourceX = static_cast<int>(
                std::floor(digit * digitWidth));
            const int sourceRight = static_cast<int>(
                std::floor((digit + 1) * digitWidth));
            const SDL_Rect source{
                sourceX, sourceY, sourceRight - sourceX,
                sourceBottom - sourceY
            };
            double verticalOffset = -40.0;
            double velocity = -static_cast<double>(digitIndex);
            for (int frame = 0; frame < durationFrame; ++frame) {
                velocity += 0.5;
                verticalOffset += velocity;
                if (verticalOffset >= 0.0) {
                    verticalOffset = 0.0;
                    velocity *= -0.6;
                }
            }
            const SDL_Rect destination{
                static_cast<int>(std::lround(centerX +
                    (static_cast<double>(digitIndex) -
                     (static_cast<double>(digits.size()) - 1.0) / 2.0) *
                    digitWidth - digitWidth / 2.0)),
                centerY + static_cast<int>(std::lround(verticalOffset)) -
                    destinationHeight - stackOffset,
                destinationWidth, destinationHeight
            };
            SDL_RenderCopy(renderer_, sheet->texture, &source, &destination);
        }
    }
    SDL_SetTextureAlphaMod(sheet->texture, 255);
}

void Renderer::drawBattleStateIcon(const Game& game, bool enemy, int id, int x, int y) {
    const int icon = game.battleStateIcon(enemy, id);
    if (icon <= 0) return;
    const fs::path path = game.resolveAsset("system", "IconSet");
    SDL_Texture* texture = textureFor(path);
    const auto entry = textureCache_.find(path.lexically_normal().string());
    const SDL_Rect source{icon % 16 * 32, icon / 16 * 32, 32, 32};
    if (!texture || entry == textureCache_.end() || source.x + 32 > entry->second.width ||
        source.y + 32 > entry->second.height) return;
    // The supplied MV core changes Sprite_StateIcon's anchor to (0.9, 1.2).
    const SDL_Rect destination{x - static_cast<int>(std::lround(32 * 0.9)),
        y - static_cast<int>(std::lround(32 * 1.2)), 32, 32};
    SDL_SetTextureAlphaMod(texture, 255);
    SDL_RenderCopy(renderer_, texture, &source, &destination);
}

void Renderer::drawBattle(const Game& game) {
    // Request the popup atlas before the first hit so its asynchronous load
    // cannot switch an existing popup from fallback text to sheet digits.
    if (asyncAssetsEnabled_) textureFor(game.resolveAsset("system", "Damage"));
    const BattleState& battle = battlePreview_?*battlePreview_:game.battleState();
    if (!battle.active) return;
    const Json& selectingAction = arrayAt(game.database(battle.pendingItem ? "Items" : "Skills"),
        battle.pendingItem ? battle.pendingItemId : battle.pendingSkillId);
    const int selectingScope = jInt(selectingAction, "scope");
    const bool allEnemyTargets = selectingScope >= 2 && selectingScope <= 6;
    const bool allActorTargets = selectingScope == 8 || selectingScope == 10;
    const bool visualEnemySelection =
        battle.mode == BattleMenuMode::Target &&
        game.battleTargetsEnemies() &&
        game.battleVisualEnemySelectEnabled();
    const BattleMenuMode menuMode = battle.mode == BattleMenuMode::Target
        ? BattleMenuMode::ActorCommand : battle.mode;
    const int menuSelection = battle.mode == BattleMenuMode::Target
        ? (battle.targetMenuMode == BattleMenuMode::Skill ? 1 :
           battle.targetMenuMode == BattleMenuMode::Item ? 4 : battle.targetMenuSelection)
        : battle.selection;
    const bool wideList = menuMode == BattleMenuMode::Skill ||
        menuMode == BattleMenuMode::Item;
    if (!setNativeSceneViewport(kBattleViewportWidth,
                                kBattleViewportHeight, "battle")) return;
    struct RestoreLogicalSize {
        SDL_Renderer* renderer;
        double* textScale;
        ~RestoreLogicalSize() {
            *textScale = 1.0;
            if (SDL_RenderSetScale(renderer, 1.0f, 1.0f) != 0)
                SDL_LogCritical(SDL_LOG_CATEGORY_RENDER,
                    "Could not reset the battle renderer scale: %s",
                    SDL_GetError());
            if (SDL_RenderSetLogicalSize(renderer, kLogicalWidth,
                                         kLogicalHeight) != 0)
                SDL_LogCritical(SDL_LOG_CATEGORY_RENDER,
                    "Could not restore the normal canvas after battle: %s",
                    SDL_GetError());
        }
    } restore{renderer_, &nativeTextScale_};

    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
    fillRect(0, 0, kBattleViewportWidth, kBattleViewportHeight,
             SDL_Color{8,10,14,255});
    loadMessagePalette(game);

    std::vector<const Json*> battleLayers;
    const Json& layerState = objectValue(game.pluginState(), "battleLayers");
    if (layerState.is_object()) {
        for (auto it = layerState.begin(); it != layerState.end(); ++it)
            if (it.value().is_object()) battleLayers.push_back(&it.value());
    } else if (layerState.is_array()) {
        for (const Json& layer : layerState)
            if (layer.is_object()) battleLayers.push_back(&layer);
    }
    std::stable_sort(battleLayers.begin(), battleLayers.end(),
        [](const Json* left, const Json* right) {
            return jDouble(*left, "z") < jDouble(*right, "z");
        });

    const std::string back2Name = game.battlebackName(2);
    const std::string back1Name = game.battlebackName(1);
    const auto drawBattleback = [this, &game](const fs::path& path) {
        SDL_Texture* image = textureFor(path);
        const auto entry = textureCache_.find(path.lexically_normal().string());
        if (!image || entry == textureCache_.end() ||
            entry->second.width <= 0 || entry->second.height <= 0) return;
        const int textureWidth = entry->second.width;
        const int textureHeight = entry->second.height;
        // Mirrors MV's Spriteset_Battle.locateBattleback TilingSprite origin.
        const int sourceX = (textureWidth - kBattleViewportWidth) / 2;
        const int sourceY = jBool(game.system(), "optSideView", false)
            ? textureHeight - kMvBattleScreenHeight : 32;
        int tileY = sourceY % textureHeight;
        if (tileY < 0) tileY += textureHeight;
        for (int outputY = 0; outputY < kBattleViewportHeight;) {
            const int copyHeight = std::min(
                textureHeight - tileY, kBattleViewportHeight - outputY);
            int tileX = sourceX % textureWidth;
            if (tileX < 0) tileX += textureWidth;
            for (int outputX = 0; outputX < kBattleViewportWidth;) {
                const int copyWidth = std::min(
                    textureWidth - tileX, kBattleViewportWidth - outputX);
                const SDL_Rect source{tileX, tileY, copyWidth, copyHeight};
                const SDL_Rect destination{
                    outputX, outputY, copyWidth, copyHeight};
                SDL_RenderCopy(renderer_, image, &source, &destination);
                outputX += copyWidth;
                tileX = 0;
            }
            outputY += copyHeight;
            tileY = 0;
        }
    };
    for (const Json* layer : battleLayers)
        if (jDouble(*layer, "z") < 0.0) drawBattleLayer(game, *layer);
    for (const Json* layer : battleLayers)
        if (std::abs(jDouble(*layer, "z")) < 0.0001)
            drawBattleLayer(game, *layer);
    drawBattleback(game.resolveAsset("battlebacks1", back1Name));
    for (const Json* layer : battleLayers)
        if (std::abs(jDouble(*layer, "z") - 1.0) < 0.0001)
            drawBattleLayer(game, *layer);
    drawBattleback(game.resolveAsset("battlebacks2", back2Name));
    for (const Json* layer : battleLayers)
        if (std::abs(jDouble(*layer, "z") - 2.0) < 0.0001)
            drawBattleLayer(game, *layer);
    constexpr int mvScreenWidth = kBattleViewportWidth;
    constexpr int panelY = kBattleViewportHeight - (4 * 36 + 36);
    for (std::size_t i = 0; i < battle.enemies.size(); ++i) {
        const BattleEnemy& enemy = battle.enemies[i];
        const bool enemySelected = battle.mode == BattleMenuMode::Target && game.battleTargetsEnemies() &&
            (allEnemyTargets || battle.targetIndex == static_cast<int>(i));
        const bool enemySelectionFlash = battlerSelectionClocks_[static_cast<int>(i)].flashing(cursorDeltaSeconds_, enemySelected);
        const bool awaitingActionFinish = !enemy.collapseStarted && battle.actionPlayback &&
            battle.actionPlayback->enemyTargets && std::find(battle.actionPlayback->targets.begin(),
                battle.actionPlayback->targets.end(), static_cast<int>(i)) != battle.actionPlayback->targets.end();
        if (enemy.hidden || enemy.escaped ||
            game.animationTargetHidden(true, true, static_cast<int>(i)) ||
            (enemy.hp <= 0 && !awaitingActionFinish && enemy.collapseType != 3 && (!enemy.collapseStarted ||
                               enemy.collapseFramesRemaining <= 0.0))) continue;
        const Json& data = arrayAt(game.database("Enemies"),
            static_cast<std::size_t>(std::max(0, enemy.enemyId)));
        const fs::path enemyPath = game.resolveAsset("enemies", jString(data, "battlerName"));
        SDL_Texture* image = textureFor(enemyPath);
        const auto entry = textureCache_.find(enemyPath.lexically_normal().string());
        if (!image || entry == textureCache_.end() ||
            entry->second.width <= 0 || entry->second.height <= 0) continue;
        if (asyncAssetsEnabled_ && enemy.hp > 0) collapseTextureFor(enemyPath);
        // Sprite_Enemy keeps the troop database's screen-space bottom-center anchor.
        const int centerX = enemy.x * kBattleViewportWidth / mvScreenWidth;
        const int bottomY = enemy.y;
        const BattleSpriteRect placed = placeBattleSprite(centerX, bottomY,
            entry->second.width, entry->second.height, 0.5, 1.0);
        const SDL_Rect destination{placed.x, placed.y, placed.width, placed.height};
        const double collapseOpacity = enemy.hp > 0 || awaitingActionFinish || enemy.collapseType == 3 ? 1.0 :
            std::clamp(enemy.collapseFramesRemaining /
                BattleEnemy::kCollapseDurationFrames, 0.0, 1.0);
        const Uint8 opacity = static_cast<Uint8>(
            std::lround(255.0 * collapseOpacity));
        if (enemy.collapseStarted && enemy.collapseType != 3) {
            if (SDL_Texture* collapseImage = collapseTextureFor(enemyPath))
                image = collapseImage;
        }
        SDL_SetTextureAlphaMod(image, opacity);
        SDL_Color flashColor=animationTargetFlashColor(game,true,true,static_cast<int>(i));
        if(!flashColor.a && enemySelectionFlash && enemy.hp>0)flashColor={255,255,255,64};
        if(flashColor.a && !selectedBattlerTexture(enemyPath,SDL_Rect{-1,0,0,0}))flashColor.a=0;
        const Uint8 flashBase=255-flashColor.a;
        if(flashColor.a)SDL_SetTextureColorMod(image,flashBase,flashBase,flashBase);
        SDL_RenderCopy(renderer_, image, nullptr, &destination);
        SDL_SetTextureAlphaMod(image, 255);
        if(flashColor.a)SDL_SetTextureColorMod(image,255,255,255);
        drawSpriteFlash(enemyPath,nullptr,destination,flashColor,opacity);
        if (enemy.hp > 0 && game.battleSpriteStateIconsEnabled(true)) {
            const int iconY = bottomY + std::max(-static_cast<int>(std::lround((entry->second.height + 30) * 0.9)), 20 - bottomY);
            drawBattleStateIcon(game, true, static_cast<int>(i), centerX, iconY);
        }
        if (enemySelected && game.battleEnemySelectBoxEnabled()) {
            const int width = std::max(destination.w, measureTextWidth(game.battleEnemyDisplayName(static_cast<int>(i)), game.menuFontSize()) + 12);
            const int height = std::max(destination.h, 36);
            const int wx = std::min(std::max(centerX - (width + 36) / 2, -18), kBattleViewportWidth - width - 18);
            const int wy = std::clamp(bottomY - height - 18, -18, std::max(-18, kBattleViewportHeight - height - 18 - 180));
            drawWindowCursor(game, CursorWindow::BattleEnemies, {wx + 18,wy + 18,width,height},
                {0,height - 36,width,36}, false);
        }
    }

    const auto members = game.partyStatus();
    static bool loggedActorSettings = false;
    if (!loggedActorSettings) {
        loggedActorSettings = true;
        std::cout << "[battle-actor-settings] sprites=" << game.battleFrontActorSpritesEnabled()
            << " members=" << members.size() << std::endl;
    }
    if (game.battleFrontActorSpritesEnabled()) {
        static std::set<std::string> loggedActorImages;
        for (std::size_t i = 0; i < members.size() && i < 4; ++i) {
            if (game.animationTargetHidden(true, false,
                    static_cast<int>(i))) continue;
            const std::string battlerName = game.actorBattlerName(members[i].id);
            if (battlerName.empty()) continue;
            fs::path actorPath = game.resolveAsset("sv_actors", battlerName);
#if TERMINA_VITA
            const std::string requestedKey=actorPath.lexically_normal().string();
            const auto& previous=battleActorLastKeys_[i];
            if(battleAssetSession_ && !battlePreparing_ && !previous.empty() && previous!=requestedKey) {
                const auto normal=textureCache_.find(requestedKey);
                if(normal==textureCache_.end() || !normal->second.texture) battleActorReplacements_[requestedKey]=previous;
                const std::string selected="@selected:-1,0,0,0:"+requestedKey;
                const auto tinted=textureCache_.find(selected);
                if(tinted==textureCache_.end() || !tinted->second.texture) battleActorReplacements_[selected]="@selected:-1,0,0,0:"+previous;
            }
#endif
            SDL_Texture* actorImage = textureFor(actorPath);
            auto actorEntry = textureCache_.find(actorPath.lexically_normal().string());
#if TERMINA_VITA
            if(battleAssetSession_ && !battlePreparing_) selectedBattlerTexture(actorPath,SDL_Rect{-1,0,0,0});
            if(!actorImage && !battleActorLastKeys_[i].empty()) {
                // A status-change variant is already in RAM; its worker decode
                // and bounded upload must not blank an otherwise visible actor.
                actorPath=fs::path(battleActorLastKeys_[i]);actorImage=textureFor(actorPath);
                actorEntry=textureCache_.find(battleActorLastKeys_[i]);
            } else if(actorImage && battleActorLastKeys_[i]!=requestedKey) {
                const auto& old=battleActorLastKeys_[i];
                if(!old.empty() && std::count(battleActorLastKeys_.begin(),battleActorLastKeys_.end(),old)<=1) {
                    battleAssetPins_.erase(old);
                    if(!battleActorReplacements_.count("@selected:-1,0,0,0:"+requestedKey)) battleAssetPins_.erase("@selected:-1,0,0,0:"+old);
                }
                battleActorLastKeys_[i]=requestedKey;
            }
#endif
            if (!actorImage || actorEntry == textureCache_.end() ||
                actorEntry->second.width < 9 || actorEntry->second.height < 6) continue;
            if (loggedActorImages.insert(actorPath.string()).second)
                std::cout << "[battle-actor] " << actorPath.string() << " "
                    << actorEntry->second.width << "x" << actorEntry->second.height << std::endl;
            const std::string actorKey=actorPath.lexically_normal().string();
            const auto packedActor=actorAtlases_.find(actorKey);
            const SpriteAtlas* frameAtlas=packedActor==actorAtlases_.end()?nullptr:&packedActor->second;
            const int frameWidth = frameAtlas?frameAtlas->frameWidth:actorEntry->second.width / 9;
            const int frameHeight = frameAtlas?frameAtlas->frameHeight:actorEntry->second.height / 6;
            const BattleSpritePoint home = frontViewActorHome(static_cast<int>(i));
            const BattleSpriteRect placed = placeBattleSprite(
                home.x, home.y, frameWidth, frameHeight,
                game.battleActorAnchorX(), game.battleActorAnchorY());
            // MV loops 0,1,2,1, advancing every 12 game frames. Motions are
            // arranged as three groups of six rows in the original SV sheet.
            const int motion = game.battleActorMotionIndex(members[i].id);
            const int pattern = game.battleActorPattern(members[i].id);
            SDL_Rect source{(motion / 6 * 3 + pattern) * frameWidth,
                (motion % 6) * frameHeight, frameWidth, frameHeight};
            SDL_Rect destination{
                placed.x, placed.y, placed.width, placed.height
            };
            const bool actorSelected = battle.mode == BattleMenuMode::Target && !game.battleTargetsEnemies() &&
                (allActorTargets || battle.targetIndex == static_cast<int>(i));
            int atlasFrame=motion%6*9+motion/6*3+pattern;
            const bool selectionFlash=battlerSelectionClocks_[1000+static_cast<int>(i)].flashing(cursorDeltaSeconds_,actorSelected);
            if(frameAtlas && atlasFrame<static_cast<int>(frameAtlas->frames.size())) {
                const auto& frame=frameAtlas->frames[atlasFrame];source=frame.source;
                destination={placed.x+frame.offset.x,placed.y+frame.offset.y,source.w,source.h};
                if(!source.w || !source.h) continue;
            }
            auto flash=animationTargetFlashColor(game,true,false,static_cast<int>(i));
            if(!flash.a && selectionFlash)flash={255,255,255,64};
            if(flash.a && !selectedBattlerTexture(actorPath,SDL_Rect{-1,0,0,0}))flash.a=0;
            const Uint8 flashBase=255-flash.a;
            if(flash.a)SDL_SetTextureColorMod(actorImage,flashBase,flashBase,flashBase);
            SDL_RenderCopy(renderer_, actorImage, &source, &destination);
            if(flash.a)SDL_SetTextureColorMod(actorImage,255,255,255);
            if(flash.a) {
                selectedBattlerTexture(actorPath,SDL_Rect{-1,0,0,0});
                const auto maskAtlas=actorAtlases_.find("@selected:-1,0,0,0:"+actorKey);
                SDL_Rect maskSource=source,maskDestination=destination;
                if(maskAtlas!=actorAtlases_.end() && atlasFrame<static_cast<int>(maskAtlas->second.frames.size())) {
                    const auto& frame=maskAtlas->second.frames[atlasFrame];maskSource=frame.source;
                    maskDestination={placed.x+frame.offset.x,placed.y+frame.offset.y,maskSource.w,maskSource.h};
                }
                drawSpriteFlash(actorPath,&maskSource,maskDestination,flash);
            }
            if (members[i].hp > 0 && game.battleSpriteStateIconsEnabled(false))
                drawBattleStateIcon(game, false, members[i].id, home.x, std::min(home.y, panelY));
        }
    }
    {
        drawAnimations(game, true);
    }
    for (const Json* layer : battleLayers)
        if (jDouble(*layer, "z") > 2.0) drawBattleLayer(game, *layer);
    drawPictures(game);
    drawBattleDamagePopups(game);

    constexpr int commandPanelX = 0;
    constexpr int commandPanelWidth = 192;
    constexpr int statusPanelX = commandPanelX + commandPanelWidth;
    constexpr int statusPanelWidth = kBattleViewportWidth - statusPanelX;
    const int panelHeight = kBattleViewportHeight - panelY;
    const auto drawBattlePanel = [this, &game](
        int x, int y, int width, int height) {
        if (drawWindowSkinPanel(game, x, y, width, height)) return;
        fillRect(x, y, width, height, SDL_Color{31,24,23,218});
        fillRect(x, y, width, 2, SDL_Color{181,171,161,235});
        fillRect(x, y + height - 2, width, 2, SDL_Color{102,94,88,235});
        fillRect(x, y + 2, 2, height - 4, SDL_Color{163,153,143,235});
        fillRect(x + width - 2, y + 2, 2, height - 4,
                 SDL_Color{102,94,88,235});
    };
    if (battle.mode == BattleMenuMode::Target && game.battleSelectHelpWindowEnabled()) {
        constexpr int helpWindowHeight = 108;
        constexpr int textMargin = 24;
        constexpr int maximumTextWidth =
            kBattleViewportWidth - textMargin * 2;
        drawBattlePanel(0, 0, kBattleViewportWidth, helpWindowHeight);
        std::string name;
        std::vector<int> targetIcons;
        const Json& action = arrayAt(game.database(battle.pendingItem ? "Items" : "Skills"),
            static_cast<std::size_t>(battle.pendingItem ? battle.pendingItemId : battle.pendingSkillId));
        const int scope = jInt(action, "scope");
        if (scope == 11) name = "User";
        else if (scope == 2) name = "All Enemies";
        else if (scope == 8 || scope == 10) name = "All Allies";
        else if (scope >= 3 && scope <= 6) name = std::to_string(scope - 2) +
            (scope == 3 ? " Random Enemy" : " Random Enemies");
        else if (!game.battleTargetsEnemies() && battle.targetIndex >= 0 &&
            static_cast<std::size_t>(battle.targetIndex) < members.size()) {
            name = members[battle.targetIndex].name;
            targetIcons = game.battleStateIcons(false, members[battle.targetIndex].id);
        }
        else if (battle.targetIndex >= 0 &&
            static_cast<std::size_t>(battle.targetIndex) <
                battle.enemies.size()) {
            name = game.battleEnemyDisplayName(battle.targetIndex);
            targetIcons = game.battleStateIcons(true, battle.targetIndex);
        }
            if (!name.empty()) {
                int fontSize = 26;
                int textWidth = measureTextWidth(name, fontSize);
                if (textWidth > maximumTextWidth) {
                    fontSize = std::max(18, fontSize * maximumTextWidth /
                        textWidth);
                    textWidth = measureTextWidth(name, fontSize);
                }
                const int textX = std::max(0,
                    (kBattleViewportWidth - textWidth) / 2);
                drawText(name, textX, targetIcons.empty() ? 38 : 20, 1,
                    SDL_Color{242,238,230,255}, maximumTextWidth,
                    fontSize, false);
            }
        // YEP_BuffsStatesCore draws all target icons under the target's name;
        // generic all/random/user selection text has no individual icon row.
        const int count = std::min(static_cast<int>(targetIcons.size()), maximumTextWidth / 32);
        if (count > 0) {
            if (SDL_Texture* atlas = textureFor(game.resolveAsset("system", "IconSet"))) {
                const int x = (kBattleViewportWidth - count * 32) / 2;
                SDL_SetTextureAlphaMod(atlas,255);
                for (int i = 0; i < count; ++i) {
                    const int icon = targetIcons[static_cast<std::size_t>(i)];
                    const SDL_Rect source{icon % 16 * 32, icon / 16 * 32, 32, 32};
                    const SDL_Rect destination{x + i * 32, 56, 32, 32};
                    SDL_RenderCopy(renderer_, atlas, &source, &destination);
                }
            }
        }
    }
    if (wideList) {
        drawBattlePanel(0, panelY, kBattleViewportWidth, panelHeight);
    } else {
        drawBattlePanel(commandPanelX, panelY, commandPanelWidth, panelHeight);
        drawBattlePanel(statusPanelX, panelY, statusPanelWidth, panelHeight);
    }

    const int actorId = battle.actorIndex < game.partyActorIds().size()
        ? game.partyActorIds()[battle.actorIndex] : 0;
    const auto drawBattleHighlight = [this, &game](int x, int y, int width, int height,
        CursorWindow window = CursorWindow::BattleCommand, bool active = true) {
        SDL_Rect contents{commandPanelX + 18, panelY + 18, commandPanelWidth - 36, panelHeight - 36};
        if (window == CursorWindow::BattleSkills || window == CursorWindow::BattleItems)
            contents = {18, panelY + 18, kBattleViewportWidth - 36, panelHeight - 36};
        if (window == CursorWindow::BattleStatus || window == CursorWindow::BattleActors)
            contents = {statusPanelX + 18, panelY + 18, statusPanelWidth - 36, panelHeight - 36};
        drawWindowCursor(game, window, contents,
            {x - contents.x, y - contents.y, width, height}, active);
    };
    const auto drawBattleScrollArrows = [this, &game](
        bool hasPrevious, bool hasNext, int centerX = -1) {
        if (centerX < 0)
            centerX = commandPanelX + commandPanelWidth / 2;
        if (hasPrevious &&
            !drawWindowSkinArrow(game, centerX, panelY + 12, false)) {
            SDL_SetRenderDrawColor(renderer_, 178, 174, 166, 220);
            for (int row = 0; row < 5; ++row)
                SDL_RenderDrawLine(renderer_, centerX - row, panelY + 4 + row,
                                   centerX + row, panelY + 4 + row);
        }
        if (hasNext &&
            !drawWindowSkinArrow(game, centerX,
                                 panelY + panelHeight - 12, true)) {
            SDL_SetRenderDrawColor(renderer_, 178, 174, 166, 220);
            for (int row = 0; row < 5; ++row)
                SDL_RenderDrawLine(renderer_, centerX - (4 - row),
                    panelY + panelHeight - 8 + row,
                    centerX + (4 - row), panelY + panelHeight - 8 + row);
        }
    };

    int menuY = panelY + 18;
    SDL_Texture* icons = nullptr;
    const fs::path iconPath = game.resolveAsset("system", "IconSet");
    const auto drawIcon = [this, &icons, &iconPath](
        int iconIndex, int x, int y, int width, int height) {
        if (iconIndex < 0) return false;
        if (!icons) icons = textureFor(iconPath);
        if (!icons) return false;
        const auto entry = textureCache_.find(iconPath.lexically_normal().string());
        if (entry == textureCache_.end() || entry->second.width <= 0 ||
            entry->second.height <= 0) return false;
        const SDL_Rect source{(iconIndex % 16) * 32,
            (iconIndex / 16) * 32, 32, 32};
        if (source.x + source.w > entry->second.width ||
            source.y + source.h > entry->second.height) return false;
        const SDL_Rect destination{x, y, width, height};
        return SDL_RenderCopy(renderer_, icons, &source, &destination) == 0;
    };
    // Window_BattleLog uses a 64/255 black strip, no windowskin, at (0,0).
    // Its contents are independent of event dialogue, GabText and diagnostics.
    if (!battle.textLines.empty()) {
        fillRect(0, 18, kBattleViewportWidth,
            static_cast<int>(battle.textLines.size()) * 36, SDL_Color{0,0,0,64});
        const int font = game.menuFontSize();
        for (std::size_t i = 0; i < battle.textLines.size(); ++i) {
            const auto& line = battle.textLines[i];
            const int y = 18 + static_cast<int>(i) * 36;
            if (line.simple) {
                if (line.icon > 0) {
                    const int textWidth = measureTextWidth(line.text, font);
                    drawIcon(line.icon, 24 + (768 - textWidth) / 2 - 4, y + 2, 32, 32);
                }
                // BEC uses Graphics.boxWidth here, rather than the inner width.
                drawWindowText(line.text, {24, y, kBattleViewportWidth, 36}, font,
                    messageTextPalette_[0], true);
            } else {
                const int x = line.centered ? 24 + (768 - measureTextWidth(line.text, font)) / 2 : 24;
                drawMessageText(game, line.text, x, y, kBattleViewportWidth - 24 - x,
                    36, messageTextPalette_[0], font, 36);
            }
        }
    }
    const auto drawOption = [this, &game, &battle, &menuY, &drawIcon,
                             &drawBattleHighlight](
        int index, const std::string& label, int iconIndex = -1) {
        constexpr int rowHeight = 36;
        const int x = commandPanelX + 18;
        const int width = commandPanelWidth - 36;
        if (index == battle.selection) {
            drawBattleHighlight(x, menuY, width, 36, CursorWindow::BattleEnemies);
        }
        const bool hasIcon = drawIcon(iconIndex, x + 2, menuY + 5, 24, 24);
        drawWindowText(label, {x + (hasIcon ? 36 : 6), menuY,
            width - (hasIcon ? 42 : 12), rowHeight}, game.menuFontSize(),
            index == battle.selection ? SDL_Color{255,255,255,255}
                                      : SDL_Color{224,219,211,255});
        menuY += rowHeight;
    };
    const auto drawGridOption = [this, &game, menuSelection, menuMode, &drawIcon,
                                 &drawBattleHighlight](
        int index, int column, int row, const std::string& label,
        int iconIndex = -1, bool enabled = true) {
        constexpr int cellWidth = (kBattleViewportWidth - 36) / 2;
        constexpr int rowHeight = 36;
        const int x = column * cellWidth;
        const int y = panelY + 18 + row * rowHeight;
        const int contentX = x + 18;
        const int contentWidth = cellWidth;
        if (index == menuSelection)
            drawBattleHighlight(contentX, y, contentWidth, 36,
                menuMode == BattleMenuMode::Skill ? CursorWindow::BattleSkills : CursorWindow::BattleItems);
        const bool hasIcon = drawIcon(
            iconIndex, contentX + 8, y + 2, 32, 32);
        drawWindowText(label, {contentX + (hasIcon ? 42 : 6), y,
            contentWidth - (hasIcon ? 48 : 12), rowHeight}, game.menuFontSize(),
            !enabled ? SDL_Color{160,156,151,160} : index == menuSelection ? SDL_Color{255,255,255,255}
                                   : SDL_Color{224,219,211,255});
    };
    if (menuMode == BattleMenuMode::ActorCommand) {
        const Json& commandTerms = game.system()["terms"]["commands"];
        const auto commandTerm = [&commandTerms](std::size_t index,
                                                  const char* fallback) {
            return commandTerms.is_array() && index < commandTerms.size() &&
                commandTerms[index].is_string()
                ? commandTerms[index].get<std::string>() : std::string(fallback);
        };
        const std::array<std::string, 7> commands{{
            commandTerm(2, "Attack"), "Skills", game.battleBoostCommand(),
            commandTerm(3, "Guard"), commandTerm(4, "Item"),
            commandTerm(1, "Run!"), commandTerm(6, "Equip")
        }};
        constexpr int visibleRows = 4;
        const int first = std::clamp(menuSelection - visibleRows + 1, 0,
            static_cast<int>(commands.size()) - visibleRows);
        for (int row = 0; row < visibleRows; ++row) {
            const int commandIndex = first + row;
            const int y = panelY + 18 + row * 36;
            if (commandIndex == menuSelection && !battle.waitingForBattleStartEvent && !battle.finishing && !battle.turnActionsPrepared)
                drawBattleHighlight(commandPanelX + 18, y,
                                    commandPanelWidth - 36, 36, CursorWindow::BattleCommand,
                                    battle.mode == BattleMenuMode::ActorCommand && !battle.turnActionsPrepared &&
                                        !game.dialogue().visible && !battle.finishing);
            drawWindowText(commands[static_cast<std::size_t>(commandIndex)],
                {commandPanelX + 24, y, commandPanelWidth - 48, 36}, game.menuFontSize(),
                commandIndex == menuSelection
                    ? SDL_Color{255,255,255,255}
                    : SDL_Color{229,224,216,255},
                true);
        }
        drawBattleScrollArrows(first > 0,
            first + visibleRows < static_cast<int>(commands.size()));
    } else if (menuMode == BattleMenuMode::Skill) {
        const auto skills = game.skillEntries(actorId);
        const int first = battle.listTopRow * 2;
        for (int i = first; i < static_cast<int>(skills.size()) &&
             i < first + 8; ++i) {
            const SkillEntry& skill = skills[static_cast<std::size_t>(i)];
            const std::string cost = skill.tpCost > 0 ? "  " + std::to_string(skill.tpCost) :
                skill.mpCost > 0 ? "  " + std::to_string(skill.mpCost) : std::string{};
            const int offset = i - first;
            drawGridOption(i, offset % 2, offset / 2,
                skill.name + cost, skill.iconIndex,
                game.canUseBattleAction(actorId, arrayAt(game.database("Skills"), skill.id)));
        }
        if (!skills.empty() && menuSelection < static_cast<int>(skills.size())) {
            drawBattlePanel(0, 0, kBattleViewportWidth, 108);
            drawMessageText(game, skills[menuSelection].description, 18, 18,
                kBattleViewportWidth - 36, 72, messageTextPalette_[0], 26, 36);
        }
        drawBattleScrollArrows(first > 0,
            first + 8 < static_cast<int>(skills.size()),
            kBattleViewportWidth / 2);
    } else if (menuMode == BattleMenuMode::Item) {
        std::vector<InventoryEntry> usable;
        for (const InventoryEntry& item : game.inventoryEntries(InventoryKind::Items)) {
            const Json& data = arrayAt(game.database("Items"),
                static_cast<std::size_t>(std::max(0, item.id)));
            const int occasion = jInt(data, "occasion");
            if (occasion == 0 || occasion == 1) usable.push_back(item);
        }
        const int first = battle.listTopRow * 2;
        for (int i = first; i < static_cast<int>(usable.size()) &&
             i < first + 8; ++i) {
            const InventoryEntry& item = usable[static_cast<std::size_t>(i)];
            const int offset = i - first;
            drawGridOption(i, offset % 2, offset / 2,
                item.name + " x" + std::to_string(item.count), item.iconIndex);
        }
        if (!usable.empty() && menuSelection < static_cast<int>(usable.size())) {
            drawBattlePanel(0, 0, kBattleViewportWidth, 108);
            drawMessageText(game, usable[menuSelection].description, 18, 18,
                kBattleViewportWidth - 36, 72, messageTextPalette_[0], 26, 36);
        }
        drawBattleScrollArrows(first > 0,
            first + 8 < static_cast<int>(usable.size()),
            kBattleViewportWidth / 2);
    } else if (battle.mode == BattleMenuMode::Target &&
               !visualEnemySelection) {
        const auto targets = game.battleTargetIndices();
        const int first = std::clamp(battle.selection - 3, 0,
            std::max(0, static_cast<int>(targets.size()) - 4));
        const int last = std::min(first + 4, static_cast<int>(targets.size()));
        if (game.battleTargetsEnemies()) {
            for (int row = first; row < last; ++row) {
                const int enemyIndex = targets[static_cast<std::size_t>(row)];
                drawOption(row, game.battleEnemyDisplayName(enemyIndex));
            }
        } else {
            for (int row = first; row < last; ++row) {
                const int actorIndex = targets[static_cast<std::size_t>(row)];
                if (actorIndex >= 0 &&
                    static_cast<std::size_t>(actorIndex) < members.size())
                    drawOption(row,
                        members[static_cast<std::size_t>(actorIndex)].name);
            }
        }
        drawBattleScrollArrows(first > 0, last < static_cast<int>(targets.size()));
    }

    const Json& basicTerms = game.system()["terms"]["basic"];
    const auto basicTerm = [&basicTerms](std::size_t index, const char* fallback) {
        return basicTerms.is_array() && index < basicTerms.size() &&
            basicTerms[index].is_string()
            ? basicTerms[index].get<std::string>() : std::string(fallback);
    };
    const std::string bodyLabel = basicTerm(2, "Body");
    const std::string mindLabel = basicTerm(4, "Mind");
    for (std::size_t i = 0; !wideList && i < members.size() && i < 4; ++i) {
        const PartyMemberStatus& member = members[i];
        const int y = panelY + 18 + static_cast<int>(i) * 36;
        const int stored = i < battle.actorBoostPoints.size()
            ? std::clamp(battle.actorBoostPoints[i], 0, 3) : 0;
        const bool selected = battle.mode == BattleMenuMode::Target && !game.battleTargetsEnemies()
            ? battle.targetIndex == static_cast<int>(i) : battle.actorIndex == i;
        const bool actorTarget = battle.mode == BattleMenuMode::Target && !game.battleTargetsEnemies();
        const Json& pending = arrayAt(game.database(battle.pendingItem ? "Items" : "Skills"),
            battle.pendingItem ? battle.pendingItemId : battle.pendingSkillId);
        const int scope = jInt(pending, "scope");
        const bool allActors = actorTarget && (scope == 8 || scope == 10);
        if ((allActors ? i == 0 : selected) && battle.mode != BattleMenuMode::Result && !battle.turnActionsPrepared &&
            !battle.waitingForBattleStartEvent && !battle.finishing)
            drawBattleHighlight(statusPanelX + 18, allActors ? panelY + 18 : y,
                statusPanelWidth - 36, allActors ? static_cast<int>(members.size()) * 36 : 36,
                actorTarget ? CursorWindow::BattleActors : CursorWindow::BattleStatus, actorTarget);
        const int iconSize = game.battleBoostSmallIcons()
            ? std::clamp(static_cast<int>(std::lround(
                32.0 * game.battleBoostIconSize())), 1, 32)
            : 32;
        if (game.battleBoostIconsVisible()) {
            for (int point = 0; point < 3; ++point) {
                drawIcon(point < stored ? game.battleBoostFilledIcon()
                                        : game.battleBoostEmptyIcon(),
                    statusPanelX + 24 + point * iconSize, y + 2,
                    iconSize, iconSize);
            }
        }
        const int nameX = statusPanelX + 24 +
            (game.battleBoostIconsVisible() ? iconSize * 3 + 8 : 0);
        constexpr int bodyLabelX = statusPanelX + 270;
        constexpr int bodyGaugeWidth = 201;
        constexpr int mindLabelX = bodyLabelX + 216;
        constexpr int mindGaugeWidth = 114;
        const int gaugeFont = game.menuGaugeFontSize();
        const int gaugeY = y + 36 - game.menuGaugeHeight() - 1;
        drawCachedMenuGauge(game, bodyLabelX, gaugeY, bodyGaugeWidth,
            static_cast<double>(member.hp) / std::max(1, member.maxHp),
            20, 21, game.menuHpGaugeShape());
        drawCachedMenuGauge(game, mindLabelX, gaugeY, mindGaugeWidth,
            static_cast<double>(member.mp) / std::max(1, member.maxMp),
            22, 23, game.menuMpGaugeShape());
        drawWindowText(member.name, {nameX, y, std::max(36, bodyLabelX - nameX - 12), 36}, game.menuFontSize(),
                 member.hp > 0 ? SDL_Color{240,231,211,255}
                               : SDL_Color{142,133,126,255});
        drawWindowText(bodyLabel, {bodyLabelX + 1, y, bodyGaugeWidth, 36}, gaugeFont,
                 messageTextPalette_[16]);
        drawWindowText(std::to_string(member.hp) + "/" + std::to_string(member.maxHp),
                 {bodyLabelX, y, bodyGaugeWidth - 2, 36}, gaugeFont,
                 messageTextPalette_[0], false, true);
        drawWindowText(mindLabel, {mindLabelX + 1, y, mindGaugeWidth, 36}, gaugeFont,
                 messageTextPalette_[16]);
        drawWindowText(std::to_string(member.mp), {mindLabelX, y, mindGaugeWidth - 2, 36},
                 gaugeFont, messageTextPalette_[0], false, true);
    }
    if (menuMode == BattleMenuMode::Equip) drawPauseSubmenu(game);
}

bool Renderer::capturePresentation(const fs::path& screenshotPath) {
    if (!screenshotPath.empty()) {
        int width = 0;
        int height = 0;
        if (SDL_GetRendererOutputSize(renderer_, &width, &height) != 0) {
            std::cerr << "Could not capture renderer output: " << SDL_GetError() << '\n';
            return false;
        }
        SDL_Surface* surface = SDL_CreateRGBSurfaceWithFormat(0, width, height, 32, SDL_PIXELFORMAT_RGBA32);
        if (!surface) {
            std::cerr << "Could not allocate screenshot surface: " << SDL_GetError() << '\n';
            return false;
        }
        const bool pixelsRead = SDL_RenderReadPixels(renderer_, nullptr, SDL_PIXELFORMAT_RGBA32, surface->pixels, surface->pitch) == 0;
        const bool saved = pixelsRead && SDL_SaveBMP(surface, screenshotPath.string().c_str()) == 0;
        SDL_FreeSurface(surface);
        if (!saved) {
            std::cerr << "Could not save renderer screenshot to " << screenshotPath << ": " << SDL_GetError() << '\n';
            return false;
        }
    }
    return true;
}
bool Renderer::draw(const Game& game, const fs::path& screenshotPath,
                    double frameTimeSeconds) {
    if(video_) video_->update(renderer_);
    if(video_ && game.videoActive()) {
        // No map traversal, lighting, sprite preparation or RGB conversion while
        // HTML-style fullscreen video hides the scene. Decode runs off-thread.
        overdraw_.stop();
        if(!restoreNativeSceneViewport("movie"))return false;
        SDL_RenderSetViewport(renderer_,nullptr);SDL_RenderSetClipRect(renderer_,nullptr);
        if(!video_->draw(renderer_,game.dayTitleActive()?255:0) || !capturePresentation(screenshotPath))return false;
        SDL_RenderPresent(renderer_);return true;
    }
    overdraw_.stop();
    if(!game.debugMenu().overdraw)overdraw_.reset();
    struct OverdrawFrameGuard {OverdrawCounter& counter;~OverdrawFrameGuard(){counter.stop();}} overdrawFrameGuard{overdraw_};
    frameTextureUseStart_ = textureUseSequence_;
    drawingFrame_ = true;
    struct FrameCacheGuard { bool& active; ~FrameCacheGuard(){active=false;} } frameCacheGuard{drawingFrame_};
    drawStartCounter_ = SDL_GetPerformanceCounter();
    deferredTextThisFrame_ = false;
    assetUploadFrame_ = false;
    const bool menuOpen=game.menuPage()!=MenuPage::Closed && !game.battleState().active && !game.titleScreenActive();
    if(!menuOpen && menuSnapshotSession_) clearMenuSnapshot();
    if(menuOpen && !menuSnapshotSession_ &&
        (game.menuPage()==MenuPage::Root || game.menuPage()==MenuPage::Craft || game.fileSceneActive() || game.demoActive())) {
        clearMenuSnapshot();menuSnapshotSession_=true;menuSnapshotCapturePending_=true;
        pauseInstant_=frameTimeSeconds<=0.0;
        pauseLoadPhase_=pauseInstant_?PauseLoadPhase::Preparing:PauseLoadPhase::FadeOut;
        pauseFadeAlpha_=pauseInstant_?1.0:0.0;
    }
    const bool pauseFadingOut=pauseLoadPhase_==PauseLoadPhase::FadeOut;
    menuStreaming_=menuOpen && pauseLoadPhase_==PauseLoadPhase::Ready;
    if(pauseFadingOut)pauseFadeAlpha_=std::min(1.0,pauseFadeAlpha_+std::max(0.0,frameTimeSeconds)/0.18);
    else if(pauseLoadPhase_==PauseLoadPhase::FadeIn)
        pauseFadeAlpha_=std::max(0.0,pauseFadeAlpha_-std::max(0.0,frameTimeSeconds)/0.18);
    menuSnapshotNeededThisFrame_=menuOpen && (game.menuPage()==MenuPage::Craft || (game.fileSceneActive() && game.savefileBackground().empty()));
    if(!pauseFadingOut)pumpMenuSnapshot();
    if ((game.titleScreenActive() && !game.titleNewGameTransitionPending()) ||
        (!game.titleScreenActive() && scenePictureMapId_ >= 0 &&
         scenePictureMapId_ != game.mapId())) {
        clearScenePictureAssets();
    }
    const bool showingMap = !game.titleScreenActive() && !game.battleState().active &&
        !menuOpen && !game.videoActive() && !game.preTitleActive();
    if (game.titleScreenActive() || game.battleState().active || game.preTitleActive() ||
        preparedMapAssetId_ != game.mapId() || preparedMapAssetRoot_ != game.assetRoot() ||
        preparedMapDataRoot_ != game.root()) mapPresented_ = false;
    if (game.titleScreenActive()) {
        partyAssetPins_.clear();
        partyAssetNames_.clear();
    }
#if TERMINA_VITA
    const bool streamingMap = !game.titleScreenActive() && !game.battleState().active &&
        !menuOpen && !game.videoActive() && screenshotPath.empty();
    // Once the map is visible, resolve interaction pictures and glyphs in
    // this draw. The display retains the previous frame until presentation.
    const bool inPlace = showingMap && mapPresented_;
    asyncAssetsEnabled_ = game.battleState().active || (menuOpen && !pauseFadingOut) ||
        (streamingMap && !inPlace);
    if (game.battleState().active || game.titleScreenActive()) {
        mapAssetPins_.clear();
        preparedMapAssetId_ = -1;
    }
    if(battlePreparationComplete_) {battlePreparing_=false;battlePreparationComplete_=false;}
    if(!game.battleState().active && battleAssetSession_) {
        assetLoader_.reset();
        endBattleAssets();
    }
    if(game.battleState().active && (!battleAssetSession_ || battleAssetSerial_!=game.battleState().runnerSerial)) {
        loadGameFont(game);
        beginBattleAssets(game);
    }
    if (streamingMap) prepareMapAssets(game);
#endif
    if(pauseLoadPhase_==PauseLoadPhase::Preparing)preparePauseAssets(game);
    // DataManager.loadAllSavefileImages reserves portraits for every slot on
    // entry, so scrolling to another page does not start a new image load.
    if(!pauseFadingOut && game.fileSceneActive() && cursorScene_!=10+static_cast<int>(game.menuPage())) {
        std::set<std::string> faces;
        for(const auto& info:game.savefiles())if(info.valid)
            for(const auto& face:info.faces)if(!face.first.empty() && face.first.find("cursor")==std::string::npos)faces.insert(face.first);
        for(const auto& face:faces)(void)textureEntryFor(game.resolveAsset("faces",face));
    }
    prepareTitleTransitionPictureAssets(game);
#if TERMINA_VITA
    const bool pendingImages = assetLoader_ && assetLoader_->pending.load() != 0;
#endif
    {
        pumpAssetUploads();
    }
#if TERMINA_VITA
    if(battlePreparing_ && !imageLoadsPending()) warmBattleAssets(game);
    if ((battlePreparing_ || (pendingImages && !battleAssetSession_ && !menuStreaming_)) && !game.gameOverScreenActive() && screenshotPath.empty()) {
        // Spend this frame on the upload rather than also drawing a scene
        // whose assets are incomplete. Keep the last upload frame paused too.
        assetUploadFrame_ = true;
        logLoadingState("upload-screen");
        // A preview may still be uploading when the menu closes.
        if (inPlace) return true;
        SDL_RenderSetLogicalSize(renderer_, kLogicalWidth, kLogicalHeight);
        SDL_RenderSetViewport(renderer_, nullptr);
        SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_NONE);
        SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 255);
        SDL_RenderFillRect(renderer_, nullptr);
        SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
        if(!menuOpen)drawText("Loading...", 420, 252, 2, SDL_Color{220,215,205,255}, 160);
        SDL_RenderFlush(renderer_);
        SDL_RenderPresent(renderer_);
        // Loading is the first presented frame too. Finish startup diagnostics
        // here so host0 log writes do not stall the first interactive frame.
        firstFrameRendered_=true;
        return true;
    }
#endif
    letterboxedPictureSceneThisFrame_ = false;
    nativeMapSceneThisFrame_ = false;
    const bool logFirstFrame = !firstFrameRendered_;
    if (logFirstFrame) writeStartupLog("Renderer::draw: initializing first frame and loading font.");
    MenuPage cursorPage = game.menuPage();
    if (cursorPage == MenuPage::Party) cursorPage = game.menuStage() == 0 ? MenuPage::Root : game.menuReturnPage();
    const int cursorScene = game.titleScreenActive() ? 0 : game.battleState().active ? 1 :
        cursorPage == MenuPage::Closed ? 2 : 10 + static_cast<int>(cursorPage);
    if (cursorScene_ != cursorScene) {
        cursorClocks_ = {}; cursorDraws_ = {}; battlerSelectionClocks_.clear(); cursorScene_ = cursorScene;
    }
    ++cursorDrawSerial_;
    cursorDeltaSeconds_ = frameTimeSeconds;
    if (game.menuPage() == MenuPage::Closed) {
        menuBackgroundScrollX_ = 0; menuBackgroundScrollY_ = 0;
    }
    loadGameFont(game);
    if (!game.gameOverScreenActive() && !game.titleScreenActive() && !game.battleState().active && !game.bookReadingActive() &&
        (game.menuPage() == MenuPage::Closed || menuSnapshotCapturePending_)) {
        nativeMapSceneThisFrame_ = game.preTitleActive() || game.map().id == 155 || game.map().id==140 || game.map().id==162 ||
            game.map().id==154 || game.map().id==161 || game.dayTitleActive() || (game.dialogue().visible && game.dialogue().scrollMode) ||
            (game.ultraMode7Parameters().is_object() && jString(game.map().raw,"note").find("<UltraMode7")!=std::string::npos);
        const auto& pictures = objectValue(game.pluginState(),"pictures");
        if (pictures.is_object()) for (const auto& picture : pictures) {
            const std::string name = jString(picture,"name");
            if (name.empty() || jInt(picture,"opacity",255)<=0 || jInt(picture,"scaleX",100)==0 || jInt(picture,"scaleY",100)==0) continue;
            if (name.rfind("day_",0)==0 || name.rfind("splash_screen",0)==0 || name.rfind("content_warning",0)==0) {
                nativeMapSceneThisFrame_ = true; break;
            }
            if (isScreenFillPicture(name)) continue;
            const auto* texture = pictureTextureEntry(game,name);
            if (texture && texture->width==kMvScreenWidth && texture->height==kMvScreenHeight) {
                nativeMapSceneThisFrame_ = true; break;
            }
        }
    }
    if (logFirstFrame) writeStartupLog("Renderer::draw: clearing first frame.");
    if(!game.gameOverScreenActive() && game.debugMenu().overdraw && !menuSnapshotCapturePending_)overdraw_.begin(renderer_);
    if (game.preTitleActive()) SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 255);
    else SDL_SetRenderDrawColor(renderer_, 8, 10, 13, 255);
    SDL_RenderClear(renderer_);
    if (logFirstFrame) {
        writeStartupLog(game.titleScreenActive()
            ? "Renderer::draw: drawing title screen."
            : game.battleState().active
                ? "Renderer::draw: drawing battle scene."
                : "Renderer::draw: drawing map scene.");
    }
    if(game.gameOverScreenActive()) {
        SDL_SetRenderDrawColor(renderer_,0,0,0,255);SDL_RenderClear(renderer_);
        if(!setNativeSceneViewport(kMvScreenWidth,kMvScreenHeight,"game over"))return false;
        auto* image=textureEntryFor(game.resolveAsset("system","GameOver"));
        if(image && image->texture) {
            const SDL_Rect destination{0,0,image->width,image->height};
            SDL_RenderCopy(renderer_,image->texture,nullptr,&destination);
        }
        SDL_SetRenderDrawBlendMode(renderer_,SDL_BLENDMODE_BLEND);
        SDL_SetRenderDrawBlendMode(renderer_,SDL_BLENDMODE_BLEND);
        SDL_SetRenderDrawColor(renderer_,0,0,0,static_cast<Uint8>(std::lround(game.gameOverFadeAlpha()*255)));
        fillActiveViewport(renderer_);
        if(!restoreNativeSceneViewport("game over"))return false;
    }
    else if (game.titleScreenActive() || (game.fileSceneActive() && game.fileScene().fromTitle && menuSnapshotCapturePending_)) {
        SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 255);
        if (SDL_RenderClear(renderer_) != 0) {
            std::cerr << "[Termina letterbox] Could not clear the title "
                         "background: " << SDL_GetError() << '\n';
            return false;
        }
        if (!setNativeSceneViewport(kMvScreenWidth, kMvScreenHeight,
                                    "title")) return false;
        drawTitleScreen(game);
        if (!restoreNativeSceneViewport("title")) return false;
        if (game.titleNewGameTransitionPending()) drawScreenOverlays(game);
        if(game.titleReturnFadeAlpha()>0) {
            SDL_SetRenderDrawBlendMode(renderer_,SDL_BLENDMODE_BLEND);
            SDL_SetRenderDrawColor(renderer_,0,0,0,static_cast<Uint8>(std::lround(game.titleReturnFadeAlpha()*255)));
            fillActiveViewport(renderer_);
        }
    }
    else {
        if (game.battleState().active) {
            drawBattle(game);
            if (game.dialogue().visible || game.gabVisible()) {
                if (setNativeSceneViewport(kBattleViewportWidth,
                                           kBattleViewportHeight,
                                           "battle dialogue")) {
                    struct RestoreLogicalSize {
                        SDL_Renderer* renderer;
                        double* textScale;
                        ~RestoreLogicalSize() {
                            *textScale = 1.0;
                            if (SDL_RenderSetScale(renderer, 1.0f, 1.0f) != 0)
                                SDL_LogCritical(SDL_LOG_CATEGORY_RENDER,
                                    "Could not reset the battle-dialogue renderer scale: %s",
                                    SDL_GetError());
                            if (SDL_RenderSetLogicalSize(renderer, kLogicalWidth,
                                                         kLogicalHeight) != 0)
                                SDL_LogCritical(SDL_LOG_CATEGORY_RENDER,
                                    "Could not restore the normal canvas after battle dialogue: %s",
                                    SDL_GetError());
                        }
                    } restore{renderer_, &nativeTextScale_};
                    drawHud(game);
                }
            }
        } else if (game.menuPage() != MenuPage::Closed && !menuSnapshotCapturePending_ && !pauseFadingOut) {
            if(!drawPauseMenuScene(game,frameTimeSeconds)) return false;
        } else if (nativeMapSceneThisFrame_) {
            const Uint8 backdrop = 0;
            SDL_SetRenderDrawColor(renderer_,backdrop,backdrop,backdrop,255);
            SDL_RenderClear(renderer_);
            if (!setNativeSceneViewport(kMvScreenWidth,kMvScreenHeight,"authored map scene")) return false;
            if(game.dayTitleActive()) {
                SDL_SetRenderDrawColor(renderer_,255,255,255,255);
                fillActiveViewport(renderer_);
            }
            letterboxedPictureSceneThisFrame_ = true;
            drawMap(game);
            drawHud(game);
            // MV's screen fade belongs above both map sprites and the HUD.
            if(!(game.dialogue().visible && game.dialogue().scrollMode))drawScreenOverlays(game);
            drawCharacterIntroBlackScreen(game);
            if (!restoreNativeSceneViewport("authored map scene")) return false;
        } else {
            const double zoom = game.screenZoom();
            if (std::abs(zoom - 1.0) > 1e-6) {
                if (!screenZoomTexture_ && !screenZoomTextureUnavailable_) {
                    if (!SDL_RenderTargetSupported(renderer_)) {
                        std::cerr << "[Termina zoom] SDL renderer does not support "
                                     "render-target textures; screen zoom cannot be rendered.\n";
                        screenZoomTextureUnavailable_ = true;
                    } else {
                        screenZoomTexture_ = SDL_CreateTexture(
                            renderer_, SDL_PIXELFORMAT_RGBA8888,
                            SDL_TEXTUREACCESS_TARGET, kLogicalWidth,
                            kLogicalHeight);
                        if (!screenZoomTexture_) {
                            std::cerr << "[Termina zoom] Could not create the "
                                         "map render target: " << SDL_GetError() << '\n';
                            screenZoomTextureUnavailable_ = true;
                        } else if (SDL_SetTextureBlendMode(
                                       screenZoomTexture_, SDL_BLENDMODE_NONE) != 0) {
                            std::cerr << "[Termina zoom] Could not configure the "
                                         "map render target: " << SDL_GetError() << '\n';
                            SDL_DestroyTexture(screenZoomTexture_);
                            screenZoomTexture_ = nullptr;
                            screenZoomTextureUnavailable_ = true;
                        }
                    }
                }
                if (!screenZoomTexture_) return false;
                if(overdraw_.active()) {
                    const int zw=std::max(1,int(std::lround(kLogicalWidth*zoom)));
                    const int zh=std::max(1,int(std::lround(kLogicalHeight*zoom)));
                    overdraw_.trackSceneTarget(screenZoomTexture_,SDL_FRect{
                        float((kLogicalWidth-zw)/2),float((kLogicalHeight-zh)/2),float(zw),float(zh)});
                }
                if (SDL_SetRenderTarget(renderer_, screenZoomTexture_) != 0) {
                    std::cerr << "[Termina zoom] Could not select the map render "
                                 "target: " << SDL_GetError() << '\n';
                    return false;
                }
                if (SDL_RenderSetLogicalSize(renderer_, kLogicalWidth,
                                             kLogicalHeight) != 0) {
                    std::cerr << "[Termina zoom] Could not set the map render "
                                 "viewport: " << SDL_GetError() << '\n';
                    SDL_SetRenderTarget(renderer_, nullptr);
                    SDL_RenderSetLogicalSize(renderer_, kLogicalWidth,
                                             kLogicalHeight);
                    return false;
                }
                SDL_SetRenderDrawColor(renderer_, 8, 10, 13, 255);
                if (SDL_RenderClear(renderer_) != 0) {
                    std::cerr << "[Termina zoom] Could not clear the map render "
                                 "target: " << SDL_GetError() << '\n';
                    SDL_SetRenderTarget(renderer_, nullptr);
                    SDL_RenderSetLogicalSize(renderer_, kLogicalWidth,
                                             kLogicalHeight);
                    return false;
                }
                const double centerX = kLogicalWidth * 0.5;
                const double centerY = kLogicalHeight * 0.5;
                const double zoomShiftX = (zoom - 1.0) / zoom *
                    (game.screenZoomPivotX() - centerX);
                const double zoomShiftY = (zoom - 1.0) / zoom *
                    (game.screenZoomPivotY() - centerY);
                drawMap(game, zoomShiftX, zoomShiftY);
                if (SDL_SetRenderTarget(renderer_, nullptr) != 0) {
                    std::cerr << "[Termina zoom] Could not restore the window "
                                 "render target: " << SDL_GetError() << '\n';
                    return false;
                }
                if (SDL_RenderSetLogicalSize(renderer_, kLogicalWidth,
                                             kLogicalHeight) != 0) {
                    std::cerr << "[Termina zoom] Could not restore the window "
                                 "viewport: " << SDL_GetError() << '\n';
                    return false;
                }
                const int width = std::max(1, static_cast<int>(
                    std::lround(kLogicalWidth * zoom)));
                const int height = std::max(1, static_cast<int>(
                    std::lround(kLogicalHeight * zoom)));
                const SDL_Rect destination{
                    (kLogicalWidth - width) / 2,
                    (kLogicalHeight - height) / 2,
                    width,
                    height
                };
                if (SDL_RenderCopy(renderer_, screenZoomTexture_, nullptr,
                                   &destination) != 0) {
                    std::cerr << "[Termina zoom] Could not render the zoomed map: "
                              << SDL_GetError() << '\n';
                    return false;
                }
            } else {
                drawMap(game);
            }
            if(game.bookReadingActive()) {
                // Retain MV's authored vertical metrics while extending the
                // document message window across the complete Vita display.
                nativeTextScale_=static_cast<double>(kLogicalHeight)/kMvScreenHeight;
                SDL_RenderSetScale(renderer_,static_cast<float>(nativeTextScale_),static_cast<float>(nativeTextScale_));
                drawHud(game);
                SDL_RenderSetScale(renderer_,1.0f,1.0f);nativeTextScale_=1.0;
            } else drawHud(game);
            if(!(game.dialogue().visible && game.dialogue().scrollMode))drawScreenOverlays(game);
            drawCharacterIntroBlackScreen(game);
        }
    }
    if (!game.gameOverScreenActive() && !game.titleScreenActive() &&
        (game.battleState().active ||
         game.menuPage() == MenuPage::Closed || menuSnapshotCapturePending_)) {
        if (game.battleState().active) {
            if (!setNativeSceneViewport(kBattleViewportWidth,
                                        kBattleViewportHeight,
                                        "battle animation")) return false;
            drawAnimationScreenFlashes(game, true);
            if (!restoreNativeSceneViewport("battle animation")) return false;
        } else if (nativeMapSceneThisFrame_) {
            if (!setNativeSceneViewport(kMvScreenWidth,kMvScreenHeight,"authored map animation")) return false;
            drawAnimationScreenFlashes(game,false);
            if (!restoreNativeSceneViewport("authored map animation")) return false;
        } else {
            drawAnimationScreenFlashes(game, false);
        }
    }
    if(menuSnapshotCapturePending_) {
        if(nativeMapSceneThisFrame_ && !drawLetterboxBars(kMvScreenWidth,kMvScreenHeight)) return false;
        captureMenuSnapshot();
        if(!pauseFadingOut)pumpMenuSnapshot();
        nativeMapSceneThisFrame_=false;letterboxedPictureSceneThisFrame_=false;
        if(game.debugMenu().overdraw && !overdraw_.active())overdraw_.begin(renderer_);
        if(!pauseFadingOut && !drawPauseMenuScene(game,frameTimeSeconds)) return false;
    }
    if (game.gameOverScreenActive() || game.titleScreenActive() || game.battleState().active ||
        letterboxedPictureSceneThisFrame_) {
        const bool battle = game.battleState().active;
        if (!drawLetterboxBars(
                kMvScreenWidth,
                battle ? kBattleViewportHeight : kMvScreenHeight,
                game.dayTitleActive() ? game.dayTitlePillarOpacity() : 1.0, game.dayTitleActive()))
            return false;
    }
    if(game.dialogue().visible && game.dialogue().scrollMode && game.menuPage()==MenuPage::Closed && !menuSnapshotCapturePending_) {
        // Credits are a full-display overlay, above the artwork's pillarboxes.
        drawScrollingCredits(game);
        drawScreenOverlays(game);
    }
    if (!game.gameOverScreenActive() && loadingAssets() && (pauseLoadPhase_==PauseLoadPhase::None || pauseLoadPhase_==PauseLoadPhase::Ready)) {
        logLoadingState("scene-screen");
#if TERMINA_VITA
        if (inPlace) return true;
#endif
        // Keep incomplete sprites off screen while the worker prepares them.
        // The main loop freezes simulation so waits and animations lose no time.
        SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 255);
        SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_NONE);
        SDL_RenderFillRect(renderer_, nullptr);
        SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
        drawText("Loading...", 420, 252, 2, SDL_Color{220,215,205,255}, 160);
    }
    if(overdraw_.active()) {
        if(overdraw_.present())drawOverdrawLegend();
        else {
            SDL_RenderSetLogicalSize(renderer_,kLogicalWidth,kLogicalHeight);
            SDL_RenderSetScale(renderer_,1,1);SDL_RenderSetClipRect(renderer_,nullptr);
            drawText("Overdraw buffer unavailable. R / F5 opens debug controls.",16,16,1,{255,220,180,255},920,20,false);
        }
    }
    if(game.debugMenu().open)drawDebugMenu(game);
    if(pauseLoadPhase_==PauseLoadPhase::Preparing) {
        const bool ready=!imageLoadsPending() && !deferredTextThisFrame_ &&
            !menuSnapshotCapturePending_ && !menuSnapshotWork_.valid() && !menuSnapshotPixels_;
        pauseReadyFrames_=ready?pauseReadyFrames_+1:0;
        if(ready && (pauseInstant_ || pauseReadyFrames_>=2)) {
            pauseLoadPhase_=pauseInstant_?PauseLoadPhase::Ready:PauseLoadPhase::FadeIn;
            if(pauseInstant_)pauseFadeAlpha_=0.0;
        }
    }
    if(pauseFadeAlpha_>0.0) {
        SDL_RenderSetLogicalSize(renderer_,kLogicalWidth,kLogicalHeight);
        SDL_RenderSetViewport(renderer_,nullptr);SDL_RenderSetScale(renderer_,1.0f,1.0f);
        SDL_RenderSetClipRect(renderer_,nullptr);
        SDL_SetRenderDrawBlendMode(renderer_,SDL_BLENDMODE_BLEND);
        SDL_SetRenderDrawColor(renderer_,0,0,0,static_cast<Uint8>(std::lround(pauseFadeAlpha_*255.0)));
        SDL_RenderFillRect(renderer_,nullptr);
    }
    if(!capturePresentation(screenshotPath))return false;
    // Submit pending batches before presentation.
    {
        SDL_RenderFlush(renderer_);
    }
    SDL_RenderPresent(renderer_);
    if (showingMap && !loadingAssets() && preparedMapAssetId_ == game.mapId()) mapPresented_ = true;
    // Present a fully black frame before starting any menu asset allocation.
    if(pauseLoadPhase_==PauseLoadPhase::FadeOut && pauseFadeAlpha_>=1.0)
        pauseLoadPhase_=PauseLoadPhase::Preparing;
    else if(pauseLoadPhase_==PauseLoadPhase::FadeIn && pauseFadeAlpha_<=0.0)
        pauseLoadPhase_=PauseLoadPhase::Ready;
    if (logFirstFrame) {
        writeStartupLog("Renderer::draw: first frame presented.");
        firstFrameRendered_ = true;
    }
    return true;
}
} // namespace termina
