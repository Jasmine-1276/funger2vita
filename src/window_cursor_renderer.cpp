#include "termina/renderer.hpp"
#include "termina/overdraw_hooks.hpp"
namespace termina {
Uint8 Renderer::windowCursorOpacity(CursorWindow window, bool active, Uint8 contentsOpacity) {
    auto& clock = cursorClocks_[static_cast<std::size_t>(window)];
    if (clock.lastDraw != cursorDrawSerial_) {
        clock.advance(cursorDeltaSeconds_, active);
        clock.lastDraw = cursorDrawSerial_;
    }
    return clock.opacity(active, contentsOpacity);
}

bool Renderer::drawWindowCursor(const Game& game, CursorWindow window, SDL_Rect contents,
    SDL_Rect item, bool active, double bitmapScale, Uint8 contentsOpacity) {
    const SDL_Rect rectangle{contents.x + item.x, contents.y + item.y, item.w, item.h};
    const std::string skinName=windowSkinPath(game).stem().string();
    const bool fallback=skinName=="Window - Copy (3)" || skinName=="Window2";
    const int haloX=fallback?static_cast<int>(std::ceil(kCursorHaloX*bitmapScale)):0;
    const int haloY=fallback?static_cast<int>(std::ceil(kCursorHaloY*bitmapScale)):0;
    const SDL_Rect cursorBounds{contents.x-haloX,contents.y-haloY,contents.w+2*haloX,contents.h+2*haloY};
    SDL_Rect previous{}, clip = cursorBounds;
    const bool hadClip = SDL_RenderIsClipEnabled(renderer_) == SDL_TRUE;
    if (hadClip) {
        SDL_RenderGetClipRect(renderer_, &previous);
        const bool contentsMask=previous.x==contents.x && previous.y==contents.y && previous.w==contents.w && previous.h==contents.h;
        if(!fallback || !contentsMask) SDL_IntersectRect(&cursorBounds, &previous, &clip);
    }
    const Uint8 opacity = windowCursorOpacity(window, active, contentsOpacity);
    cursorDraws_[static_cast<std::size_t>(window)] = {rectangle, clip, opacity, active, cursorDrawSerial_};
    if (clip.w <= 0 || clip.h <= 0 || item.w <= 0 || item.h <= 0) return true;
    SDL_RenderSetClipRect(renderer_, &clip);
    const bool drawn = drawWindowSkinSelection(game, rectangle.x, rectangle.y, rectangle.w, rectangle.h, opacity, bitmapScale);
    SDL_RenderSetClipRect(renderer_, hadClip ? &previous : nullptr);
    return drawn;
}

bool Renderer::drawWindowSkinSelection(const Game& game, int x, int y, int w,
    int h, Uint8 opacity, double bitmapScale) {
    if (w <= 0 || h <= 0 || !std::isfinite(bitmapScale) || bitmapScale <= 0) return true;
    const fs::path path = windowSkinPath(game);
    if (path.empty()) return false;
    const int bitmapWidth = std::max(1, static_cast<int>(std::lround(w / bitmapScale)));
    const int bitmapHeight = std::max(1, static_cast<int>(std::lround(h / bitmapScale)));
    SDL_Rect target{x,y,w,h};
    const std::string skinName = path.stem().string();
    const bool fallback = skinName == "Window - Copy (3)" || skinName == "Window2";
    if (bitmapHeight == 36 && fallback) {
        // The supplied alternate skins have a compressed, low cursor ellipse.
        // In the PC reference its visible band occupies row pixels 10..30;
        // these skins composed by MV occupy 18..31. Restore that silhouette
        // (14 -> 21px) independently of the 36px item/hit-test rectangle.
        target.y -= static_cast<int>(std::lround(17 * bitmapScale));
        target.h = static_cast<int>(std::lround(h * 1.5));
    }
    const SDL_Rect coreTarget=target;
    if (fallback) {
        const double scaleY=static_cast<double>(target.h)/bitmapHeight;
        target.x-=static_cast<int>(std::lround(kCursorHaloX*bitmapScale));
        target.w+=static_cast<int>(std::lround(2*kCursorHaloX*bitmapScale));
        target.y-=static_cast<int>(std::lround(kCursorHaloY*scaleY));
        target.h+=static_cast<int>(std::lround(2*kCursorHaloY*scaleY));
    }
    const std::string key = "@cursor:" + std::to_string(bitmapWidth) + "," +
        std::to_string(bitmapHeight) + ":" + path.lexically_normal().string();
    if(battleAssetSession_) battleAssetPins_.insert(key);
    auto found = textureCache_.find(key);
    if (found == textureCache_.end()) {
        if (queueCursorTexture(key)) return true;
        SDL_Surface* skin = loadWindowSkinSurface(path);
        SDL_Surface* pixels = composeWindowCursorArtwork(skin, bitmapWidth, bitmapHeight, fallback);
        SDL_FreeSurface(skin);
        if (pixels) {
            TextureEntry entry;
            entry.width = pixels->w; entry.height = pixels->h;
            entry.texture = SDL_CreateTextureFromSurface(renderer_, pixels);
            SDL_FreeSurface(pixels);
            if (entry.texture) {
                SDL_SetTextureBlendMode(entry.texture, SDL_BLENDMODE_BLEND);
                SDL_SetTextureScaleMode(entry.texture, SDL_ScaleModeNearest);
                entry.estimatedBytes = static_cast<std::size_t>(entry.width) * entry.height * 4;
                entry.lastUsed = ++textureUseSequence_;
                cachedTextureBytes_ += entry.estimatedBytes;
                found = textureCache_.emplace(key, entry).first;
                if (cachedTextureBytes_ > kTextureCacheBudgetBytes) trimTextureCache(kTextureCacheBudgetBytes);
            }
        }
    }
    if (found != textureCache_.end()) {
        found->second.lastUsed = ++textureUseSequence_;
        SDL_SetTextureScaleMode(found->second.texture, fallback ? SDL_ScaleModeLinear : SDL_ScaleModeNearest);
        SDL_SetTextureAlphaMod(found->second.texture, opacity);
        const int result = SDL_RenderCopy(renderer_, found->second.texture, nullptr, &target);
        SDL_SetTextureAlphaMod(found->second.texture, 255);
        return result == 0;
    }
    // An unavailable cache must preserve the nine-slice geometry too.
    SDL_Texture* skin = textureFor(path);
    if (!skin) return false;
    target=coreTarget;
    SDL_BlendMode blend; Uint8 alpha; SDL_ScaleMode filtering;
    SDL_GetTextureBlendMode(skin, &blend); SDL_GetTextureAlphaMod(skin, &alpha); SDL_GetTextureScaleMode(skin, &filtering);
    SDL_SetTextureBlendMode(skin, SDL_BLENDMODE_BLEND); SDL_SetTextureAlphaMod(skin, opacity);
    SDL_SetTextureScaleMode(skin, SDL_ScaleModeLinear);
    bool success = true;
    for (auto part : windowCursorSlices(bitmapWidth, bitmapHeight)) {
        if (!part.destination.w) part.destination.w = part.source.w;
        if (!part.destination.h) part.destination.h = part.source.h;
        if (part.destination.w <= 0 || part.destination.h <= 0) continue;
        const double scaleY = static_cast<double>(target.h) / bitmapHeight;
        SDL_FRect destination{static_cast<float>(target.x + part.destination.x * bitmapScale), static_cast<float>(target.y + part.destination.y * scaleY),
            static_cast<float>(part.destination.w * bitmapScale), static_cast<float>(part.destination.h * scaleY)};
        success = SDL_RenderCopyF(renderer_, skin, &part.source, &destination) == 0 && success;
    }
    SDL_SetTextureBlendMode(skin, blend); SDL_SetTextureAlphaMod(skin, alpha); SDL_SetTextureScaleMode(skin, filtering);
    return success;
}
}
