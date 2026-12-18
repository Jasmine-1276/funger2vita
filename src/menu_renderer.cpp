#include "termina/renderer.hpp"
#include "termina/startup_log.hpp"

#include <cmath>
#include <charconv>
#include <cstring>
#include <regex>
#if TERMINA_VITA
#include <psp2/gxm.h>
#endif
#include "termina/overdraw_hooks.hpp"

namespace termina {
namespace {
std::string itemPictureName(const Json& item) {
    static const std::regex picture(R"(<(?:Picture|Picture Image|Picture Name):\s*([^>]+)>)", std::regex::icase);
    std::smatch match;
    const std::string note = jString(item, "note");
    return std::regex_search(note, match, picture) ? match[1].str() : std::string{};
}
}

void Renderer::preparePauseAssets(const Game& game) {
    if (pauseAssetsQueued_) return;
    pauseAssetsQueued_ = true;
    const auto reserve = [&](const fs::path& path) {
        if (path.empty()) return;
        const std::string key = path.lexically_normal().string();
        pauseAssetPins_.insert(key);
        (void)textureEntryForKey(key);
    };
    // Every small item/skill/equipment/state icon is in this shared atlas.
    reserve(game.resolveAsset("system", "IconSet"));
    reserve(windowSkinPath(game));
    if (!game.menuBackgroundName().empty()) reserve(game.resolveAsset("menuBackgrounds", game.menuBackgroundName()));
    for (const auto& member : game.partyStatus()) if (!member.faceName.empty()) reserve(game.resolveAsset("faces", member.faceName));
    std::size_t previews = 0;
    for (std::size_t category = 0; category < game.menuCategories().size(); ++category) {
        const auto entries = game.menuInventoryEntriesForCategory(static_cast<int>(category));
        const auto kind = game.menuCategories()[category].kind;
        const auto& rows = game.database(kind == InventoryKind::Weapons ? "Weapons" : kind == InventoryKind::Armors ? "Armors" : "Items");
        for (std::size_t i = 0; i < std::min<std::size_t>(5, entries.size()); ++i) {
            const std::string name = itemPictureName(arrayAt(rows, entries[i].id));
            if (!name.empty()) { reserve(game.resolveAsset("pictures", name)); ++previews; }
        }
    }
    writeStartupLog("[pause-assets] textures=" + std::to_string(pauseAssetPins_.size()) +
        " previews=" + std::to_string(previews));
}

SDL_Surface* Renderer::blurMenuSnapshot(SDL_Surface* pixels) {
    if (!pixels) return nullptr;
    // MV Bitmap.blur: two 3x3 additive passes over an opaque black canvas.
    // Canvas quantizes globalAlpha=1/9 to 28/255 on each draw, not after summing.
    const int width=pixels->w, height=pixels->h;
    using Sum=std::array<unsigned short,3>;
    std::array<std::vector<Sum>,3> rows;
    for(auto& row:rows) row.resize(width);
    const auto quantize=[](Uint8 value) {return static_cast<unsigned short>((value*28+127)/255);};
    const auto pixel=[&](int x,int y) {
        const auto* p=static_cast<const Uint8*>(pixels->pixels)+y*pixels->pitch+x*4;
        return Sum{quantize(p[0]),quantize(p[1]),quantize(p[2])};
    };
    for(int pass=0;pass<2;++pass) {
        const std::array<Sum,4> corners{pixel(0,0),pixel(width-1,0),pixel(0,height-1),pixel(width-1,height-1)};
        const auto loadRow=[&](std::vector<Sum>& row,int y) {
            y=std::clamp(y,0,height-1);
            Sum left=pixel(0,y), middle=left;
            for(int x=0;x<width;++x) {
                const Sum right=pixel(std::min(x+1,width-1),y);
                for(int c=0;c<3;++c) row[x][c]=left[c]+middle[c]+right[c];
                left=middle;middle=right;
            }
        };
        loadRow(rows[0],0);loadRow(rows[1],0);loadRow(rows[2],1);
        for(int y=0;y<height;++y) {
            auto* destination=static_cast<Uint8*>(pixels->pixels)+y*pixels->pitch;
            for(int x=0;x<width;++x) {
                for(int c=0;c<3;++c) {
                    int sum=rows[0][x][c]+rows[1][x][c]+rows[2][x][c];
                    // MV pads the four edge strips but leaves the corners empty.
                    if(x==0 && y==0)sum-=corners[0][c];
                    if(x==width-1 && y==0)sum-=corners[1][c];
                    if(x==0 && y==height-1)sum-=corners[2][c];
                    if(x==width-1 && y==height-1)sum-=corners[3][c];
                    destination[x*4+c]=static_cast<Uint8>(std::min(sum,255));
                }
                destination[x*4+3]=255;
            }
            if(y+1<height) {
                rows[0].swap(rows[1]);rows[1].swap(rows[2]);loadRow(rows[2],y+2);
            }
        }
    }
    return pixels;
}

void Renderer::clearMenuSnapshot() {
    if(menuSnapshotWork_.valid()) SDL_FreeSurface(menuSnapshotWork_.get());
    SDL_FreeSurface(menuSnapshotPixels_);menuSnapshotPixels_=nullptr;
    if(menuSnapshotTexture_) SDL_DestroyTexture(menuSnapshotTexture_);
    menuSnapshotTexture_=nullptr;
    cachedTextureBytes_-=std::min(cachedTextureBytes_,menuSnapshotBytes_);
    menuSnapshotBytes_=0;menuSnapshotUploadedRows_=0;
    menuSnapshotSession_=false;menuSnapshotCapturePending_=false;menuSnapshotNeededThisFrame_=false;
    pauseLoadPhase_=PauseLoadPhase::None;pauseFadeAlpha_=0.0;
    pauseAssetsQueued_=false;pauseReadyFrames_=0;pauseAssetPins_.clear();
}

void Renderer::captureMenuSnapshot() {
    if(imageLoadsPending()) return;
    menuSnapshotCapturePending_=false;
    int width=0,height=0;
    if(SDL_GetRendererOutputSize(renderer_,&width,&height)!=0) return;
    SDL_Surface* pixels=SDL_CreateRGBSurfaceWithFormat(0,width,height,32,SDL_PIXELFORMAT_RGBA32);
    if(!pixels) return;
#if TERMINA_VITA
    // GXM readback samples the display surface, rather than the queued back
    // buffer. Present the map once and finish its display callback before
    // reading, so it can never capture a previous menu or loading frame.
    if(rendererAccelerated_) {SDL_RenderPresent(renderer_);sceGxmDisplayQueueFinish();}
#endif
    if(SDL_RenderReadPixels(renderer_,nullptr,SDL_PIXELFORMAT_RGBA32,pixels->pixels,pixels->pitch)!=0) {
        SDL_FreeSurface(pixels);
        std::cerr<<"[Termina menu] Could not capture paused map: "<<SDL_GetError()<<'\n';
        return;
    }
    // Match the logical canvas even in a resized/high-DPI desktop window.
    if(width!=TERMINA_LOGICAL_WIDTH || height!=TERMINA_LOGICAL_HEIGHT) {
        SDL_Surface* scaled=SDL_CreateRGBSurfaceWithFormat(0,TERMINA_LOGICAL_WIDTH,TERMINA_LOGICAL_HEIGHT,32,SDL_PIXELFORMAT_RGBA32);
        if(scaled) {SDL_SetSurfaceBlendMode(pixels,SDL_BLENDMODE_NONE);SDL_BlitScaled(pixels,nullptr,scaled,nullptr);SDL_FreeSurface(pixels);pixels=scaled;}
    }
#if TERMINA_VITA
    menuSnapshotWork_=std::async(std::launch::async,[pixels]{return blurMenuSnapshot(pixels);});
#else
    menuSnapshotPixels_=blurMenuSnapshot(pixels);
#endif
}

void Renderer::pumpMenuSnapshot() {
    if(menuSnapshotWork_.valid() && menuSnapshotWork_.wait_for(std::chrono::seconds(0))==std::future_status::ready)
        menuSnapshotPixels_=menuSnapshotWork_.get();
    if(!menuSnapshotPixels_) return;
    auto* pixels=menuSnapshotPixels_;
    if(!menuSnapshotTexture_) {
        menuSnapshotTexture_=SDL_CreateTexture(renderer_,SDL_PIXELFORMAT_RGBA32,SDL_TEXTUREACCESS_STREAMING,pixels->w,pixels->h);
        if(!menuSnapshotTexture_) return;
        SDL_SetTextureBlendMode(menuSnapshotTexture_,SDL_BLENDMODE_NONE);
        SDL_SetTextureScaleMode(menuSnapshotTexture_,SDL_ScaleModeLinear);
        menuSnapshotBytes_=static_cast<std::size_t>(pixels->w)*pixels->h*4;
        cachedTextureBytes_+=menuSnapshotBytes_;
    }
    void* target=nullptr;int pitch=0;
    if(SDL_LockTexture(menuSnapshotTexture_,nullptr,&target,&pitch)!=0) return;
#if TERMINA_VITA
    const Uint64 started=SDL_GetPerformanceCounter();
#endif
    while(menuSnapshotUploadedRows_<pixels->h) {
        const int y=menuSnapshotUploadedRows_++;
        std::memcpy(static_cast<Uint8*>(target)+y*pitch,static_cast<const Uint8*>(pixels->pixels)+y*pixels->pitch,pixels->w*4);
#if TERMINA_VITA
        if(static_cast<double>(SDL_GetPerformanceCounter()-started)*1000.0/SDL_GetPerformanceFrequency()>=2.0) break;
#endif
    }
    SDL_UnlockTexture(menuSnapshotTexture_);
    if(menuSnapshotUploadedRows_==pixels->h) {SDL_FreeSurface(pixels);menuSnapshotPixels_=nullptr;}
}

bool Renderer::drawPauseMenuScene(const Game& game,double frameTimeSeconds) {
    drawMenuBackground(game,frameTimeSeconds);
    constexpr int height=TERMINA_LOGICAL_HEIGHT, width=(816*height+312)/624;
    if(SDL_RenderSetLogicalSize(renderer_,width,height)!=0) return false;
    nativeTextScale_=static_cast<double>(height)/624;
    if(SDL_RenderSetScale(renderer_,static_cast<float>(nativeTextScale_),static_cast<float>(nativeTextScale_))!=0) return false;
    static const bool sdl2Compat=[] {
        SDL_version version{};SDL_GetVersion(&version);
        return version.major==2 && (version.minor>32 || (version.minor==32 && version.patch>=50));
    }();
    // SDL2-compat retains a viewport measured before the scale change. Classic
    // SDL2 already retains the correct physical letterbox; resetting it there
    // would move the menu against the left edge of the window.
    if(sdl2Compat && SDL_RenderSetViewport(renderer_,nullptr)!=0) return false;
    if(game.fileSceneActive())drawFileScene(game);
    else drawMenu(game,frameTimeSeconds);
    nativeTextScale_=1.0;
    if(SDL_RenderSetScale(renderer_,1.0f,1.0f)!=0) return false;
    return SDL_RenderSetLogicalSize(renderer_,TERMINA_LOGICAL_WIDTH,TERMINA_LOGICAL_HEIGHT)==0;
}

void Renderer::drawFileScene(const Game& game) {
    loadMessagePalette(game);
    // Scene_File + enabled MrTS_SimpleSaveLoadMenu at the original 816x624.
    // Its drawItem intentionally omits File N, including for empty slots.
    const bool simple=game.simpleSavefileLayout();
    const int rowHeight=simple?162:108;
    const int rows=simple?3:5;
    const int listHeight=rows*rowHeight+36;
    const int listY=72+(624-72-listHeight)/2;
    const int helpY=static_cast<int>(std::floor(listY/2.0-36.0));
    const auto panel=[&](int y,int height) {
        if(!drawWindowSkinPanel(game,0,y,816,height))drawPanel(0,y,816,height,SDL_Color{20,23,30,242});
    };
    panel(helpY,72);panel(listY,listHeight);
    const auto& messages=objectValue(objectValue(game.system(),"terms"),"messages");
    const std::string help=game.menuPage()==MenuPage::Save?jString(messages,"saveMessage","Save to which file?"):
        jString(messages,"loadMessage","Load which file?");
    drawText(help,18,helpY+18,1,messageTextPalette_[0],780,game.menuFontSize(),false);
    const auto& state=game.fileScene();
    const SDL_Rect contents{18,listY+18,780,listHeight-36};
    drawWindowCursor(game,CursorWindow::SavefileList,contents,
        {0,(state.index-state.topRow)*rowHeight,780,rowHeight},true);
    SDL_Rect previousClip{};
    const bool clipped=SDL_RenderIsClipEnabled(renderer_)==SDL_TRUE;
    SDL_RenderGetClipRect(renderer_,&previousClip);
    SDL_RenderSetClipRect(renderer_,&contents);
    const auto* icons=textureEntryFor(game.resolveAsset("system","IconSet"));
    for(int row=0;row<rows;++row) {
        const int index=state.topRow+row;
        if(index>=static_cast<int>(game.savefiles().size()))break;
        const auto& info=game.savefiles()[index];
        const int x=24,y=contents.y+row*rowHeight;
        const auto text=[&](const std::string& value,int tx,int ty,int width,bool right=false) {
            auto color=messageTextPalette_[0];
            if(!info.valid)color.a=160;
            const int measured=std::min(width,measureTextWidth(value,game.menuFontSize()));
            drawText(value,tx+(right?width-measured:0),ty,1,color,width,game.menuFontSize(),false);
        };
        if(!simple)text(jString(messages,"file","File")+" "+std::to_string(index+1),x,y,180);
        if(!info.exists)continue;
        if(info.valid)for(std::size_t actor=0;actor<info.faces.size();++actor) {
            const auto& face=info.faces[actor];
            if(face.first.empty() || face.first.find("cursor")!=std::string::npos)continue;
            auto* sheet=textureEntryFor(game.resolveAsset("faces",face.first));
            if(!sheet || !sheet->texture)continue;
            SDL_Rect source{face.second%4*144,face.second/4*144,144,144};
            SDL_Rect target{x+static_cast<int>(actor)*144,y+9,144,144};
            if(!simple) {target.y=y+36;target.w=72;target.h=72;}
            SDL_RenderCopy(renderer_,sheet->texture,&source,&target);
        }
        if(simple)for(int line=0;line<4;++line) {
            const int lineY=y+9+line*36;
            text(info.lines[line],x,lineY,768,true);
            const int icon=game.savefileLineIcons()[line];
            if(icons && icons->texture && icon>=0) {
                const SDL_Rect source{icon%16*32,icon/16*32,32,32};
                const SDL_Rect target{x+768-measureTextWidth(info.lines[line],game.menuFontSize())-36,lineY,32,32};
                if(source.y+32<=icons->height)SDL_RenderCopy(renderer_,icons->texture,&source,&target);
            }
        } else text(info.playtime,x,y+rowHeight-36,768,true);
    }
    SDL_RenderSetClipRect(renderer_,clipped?&previousClip:nullptr);
    const auto* skin=textureEntryFor(windowSkinPath(game));
    if(skin && skin->texture) {
        const auto arrow=[&](bool up) {
            const SDL_Rect source{132,up?24:60,24,12};
            const SDL_Rect target{396,up?listY+6:listY+listHeight-18,24,12};
            SDL_RenderCopy(renderer_,skin->texture,&source,&target);
        };
        if(state.topRow>0)arrow(true);
        if(state.topRow+rows<game.maxSavefiles())arrow(false);
    }
}

void Renderer::drawWindowText(const std::string& text, SDL_Rect line, int fontSize,
    SDL_Color color, bool centered, bool rightAligned) {
    if (line.w <= 0 || line.h <= 0 || text.empty()) return;
    const double sceneScale = nativeTextScale_;
    const double scale = sceneScale > 0.0 && sceneScale < 1.0 ? sceneScale : 1.0;
    const int pixelFontSize = std::max(1, static_cast<int>(std::lround(fontSize * scale)));
    int ascender = pixelFontSize;
#if TERMINA_HAS_FREETYPE
    if (gameFont_ && FT_Set_Pixel_Sizes(gameFont_, 0, pixelFontSize) == 0)
        ascender = static_cast<int>(gameFont_->size->metrics.ascender >> 6);
#endif
    int x = static_cast<int>(std::lround(line.x * scale));
    const int width = std::max(1, static_cast<int>(std::lround(line.w * scale)));
    if (centered || rightAligned) {
        const int spare = width - std::min(width, measureTextWidth(text, pixelFontSize));
        x += centered ? spare / 2 : spare;
    }
    // Bitmap.drawText's alphabetic baseline is relative to the MV line box,
    // not to the font's ascender. Round once, after scaling to output pixels.
    const int y = static_cast<int>(std::lround(
        (line.y + line.h * 0.5 + fontSize * 0.35) * scale)) - ascender;
    SDL_Rect clip{};
    const bool clipped = SDL_RenderIsClipEnabled(renderer_) == SDL_TRUE;
    if (clipped) SDL_RenderGetClipRect(renderer_, &clip);
    SDL_RenderSetScale(renderer_, 1.0f, 1.0f);
    if (clipped) {
        const SDL_Rect pixels{static_cast<int>(std::lround(clip.x * scale)),
            static_cast<int>(std::lround(clip.y * scale)),
            static_cast<int>(std::lround(clip.w * scale)),
            static_cast<int>(std::lround(clip.h * scale))};
        SDL_RenderSetClipRect(renderer_, &pixels);
    }
    nativeTextScale_ = 1.0;
    drawText(text, x, y, 1, color, width, pixelFontSize, false);
    nativeTextScale_ = sceneScale;
    SDL_RenderSetScale(renderer_, static_cast<float>(scale), static_cast<float>(scale));
    if (clipped) SDL_RenderSetClipRect(renderer_, &clip);
}

bool Renderer::drawCachedTextRun(const std::string& text, int x, int y, int scale,
    SDL_Color color, int maxWidth, int fontSize, bool nameEditFont) {
    // Cache opaque pixels, then modulate the whole run for Gab/window fades.
    if (maxWidth <= 0 || maxWidth > 1600 || fontSize > 96) return false;
    // MV Bitmap.drawText passes maxWidth to Canvas.fillText/strokeText, which
    // compresses the entire string horizontally rather than truncating glyphs.
    const int naturalWidth = nameEditFont ? maxWidth : measureTextWidth(text, fontSize);
    const double fit = naturalWidth > maxWidth ? static_cast<double>(maxWidth) / naturalWidth : 1.0;
    const int rasterWidth = std::max(1,std::min(maxWidth,naturalWidth));
    if (rasterWidth > 1600) return false;
    const std::string key = "@text-run:" + gameFontPath_.string() + ":" +
        std::to_string(fontSize) + ":" + std::to_string(scale) + ":" + std::to_string(nameEditFont) + ":" +
        std::to_string(std::min(maxWidth,naturalWidth)) + ":" + std::to_string(color.r) + ":" + std::to_string(color.g) + ":" +
        std::to_string(color.b) + ":" + text;
    auto found = textureCache_.find(key);
    if (found == textureCache_.end()) {
        auto& pending = pendingTextRuns_[key];
        if (!pending.surface) {
            pending.surface = SDL_CreateRGBSurfaceWithFormat(0, rasterWidth + 4, fontSize + 16, 32, SDL_PIXELFORMAT_RGBA32);
            if (pending.surface) SDL_FillRect(pending.surface, nullptr, 0);
        }
        SDL_Surface* surface = pending.surface;
        if (!surface) return false;
#if TERMINA_HAS_FREETYPE
        FT_Face face = nameEditFont && nameEditFont_ ? nameEditFont_ : gameFont_;
        if (!face || FT_Set_Pixel_Sizes(face, 0, fontSize) != 0) { SDL_FreeSurface(surface); pendingTextRuns_.erase(key); return false; }
        const int baseline = 2 + static_cast<int>(face->size->metrics.ascender >> 6);
        int pen = pending.pen;
        const auto blend = [&](int dx, int dy, Uint8 alpha, bool outline) {
            if (dx < 0 || dy < 0 || dx >= surface->w || dy >= surface->h || !alpha) return;
            auto* pixel = static_cast<Uint8*>(surface->pixels) + dy * surface->pitch + dx * 4;
            const unsigned a = outline ? alpha * 3 / 4 : alpha;
            const unsigned inverse = 255 - a;
            pixel[0] = static_cast<Uint8>(((outline ? 0 : color.r) * a + pixel[0] * inverse + 127) / 255);
            pixel[1] = static_cast<Uint8>(((outline ? 0 : color.g) * a + pixel[1] * inverse + 127) / 255);
            pixel[2] = static_cast<Uint8>(((outline ? 0 : color.b) * a + pixel[2] * inverse + 127) / 255);
            pixel[3] = static_cast<Uint8>(a + (pixel[3] * inverse + 127) / 255);
        };
        // Always rasterize at least one glyph per call: if the scene alone has
        // already used the frame budget, checking before the first glyph would
        // defer forever and hold the loading screen (seen on Vita in Map096).
        bool advanced = false;
        for (std::size_t& position = pending.position; position < text.size(); advanced = true) {
            if (advanced && asyncAssetsEnabled_ && drawStartCounter_ &&
                static_cast<double>(SDL_GetPerformanceCounter() - drawStartCounter_) *
                    1000.0 / SDL_GetPerformanceFrequency() >= 8.0) {
                pending.pen = pen;
                deferredTextThisFrame_ = true;
                return true;
            }
            std::uint32_t cp = static_cast<unsigned char>(text[position++]);
            if (cp >= 0x80) {
                const int count = cp < 0xe0 ? 1 : cp < 0xf0 ? 2 : 3;
                cp &= count == 1 ? 0x1f : count == 2 ? 0x0f : 0x07;
                for (int i = 0; i < count && position < text.size(); ++i)
                    cp = (cp << 6) | (static_cast<unsigned char>(text[position++]) & 0x3f);
            }
            if (cp == '\t' || cp == '\r') cp = ' ';
            const std::uint64_t glyphKey=(static_cast<std::uint64_t>(fontSize)<<33) |
                (static_cast<std::uint64_t>(nameEditFont)<<32) | cp;
            auto cached=textGlyphCache_.find(glyphKey);
            TextGlyph fittedGlyph;
            const bool fitted = fit < 1.0;
            if(fitted || cached==textGlyphCache_.end()) {
                int advance = 0;
                if (fitted) {
                    if (FT_Load_Char(face,cp,FT_LOAD_DEFAULT)!=0) continue;
                    advance = static_cast<int>(face->glyph->advance.x >> 6);
                    // Fit the glyph outline before rasterization. Resizing a
                    // finished text texture also shrinks its outline and makes
                    // thin vertical strokes vary between destination pixels.
                    FT_Matrix transform{static_cast<FT_Fixed>(std::lround(fit * 65536)),0,0,65536};
                    FT_Vector delta{static_cast<FT_Pos>(std::lround((pen * fit - std::floor(pen * fit)) * 64)),0};
                    FT_Set_Transform(face,&transform,&delta);
                }
                const auto loaded = FT_Load_Char(face,cp,FT_LOAD_RENDER);
                FT_Set_Transform(face,nullptr,nullptr);
                if(loaded!=0) continue;
                const auto glyph=face->glyph;
                TextGlyph image;image.width=glyph->bitmap.width;image.height=glyph->bitmap.rows;
                image.left=glyph->bitmap_left;image.top=glyph->bitmap_top;
                image.advance=fitted?advance:static_cast<int>(glyph->advance.x>>6);
                image.fill.resize(image.width*image.height);
                for(int gy=0;gy<image.height;++gy) for(int gx=0;gx<image.width;++gx) {
                    const int row=glyph->bitmap.pitch>=0?gy:image.height-1-gy;
                    const auto* data=glyph->bitmap.buffer+row*std::abs(glyph->bitmap.pitch);
                    image.fill[gy*image.width+gx]=glyph->bitmap.pixel_mode==FT_PIXEL_MODE_MONO?
                        (data[gx/8]&(0x80>>(gx%8))?255:0):data[gx];
                }
                image.outline.resize((image.width+2)*(image.height+2));
                for(int gy=-1;gy<=image.height;++gy) for(int gx=-1;gx<=image.width;++gx) {
                    Uint8 alpha=0;
                    for(int oy=-1;oy<=1;++oy) for(int ox=-1;ox<=1;++ox) {
                        const int xx=gx-ox,yy=gy-oy;
                        if((ox || oy) && xx>=0 && xx<image.width && yy>=0 && yy<image.height)
                            alpha=std::max(alpha,image.fill[yy*image.width+xx]);
                    }
                    image.outline[(gy+1)*(image.width+2)+gx+1]=alpha;
                }
                if(fitted) fittedGlyph=std::move(image);
                else cached=textGlyphCache_.emplace(glyphKey,std::move(image)).first;
            }
            const auto& glyph=fitted?fittedGlyph:cached->second;
            if(pen+glyph.advance>naturalWidth+2) break;
            const int left=static_cast<int>(std::floor(pen*fit))+glyph.left,top=baseline-glyph.top;
            for(int gy=-1;gy<=glyph.height;++gy) for(int gx=-1;gx<=glyph.width;++gx)
                blend(left+gx,top+gy,glyph.outline[(gy+1)*(glyph.width+2)+gx+1],true);
            for(int gy=0;gy<glyph.height;++gy) for(int gx=0;gx<glyph.width;++gx)
                blend(left+gx,top+gy,glyph.fill[gy*glyph.width+gx],false);
            pen+=glyph.advance;
        }
#else
        SDL_FreeSurface(surface); pendingTextRuns_.erase(key); return false;
#endif
        // Convert the CPU-composed premultiplied pixels to straight alpha once.
        for (int row = 0; row < surface->h; ++row) {
            auto* pixels = reinterpret_cast<Uint32*>(static_cast<Uint8*>(surface->pixels) + row * surface->pitch);
            for (int column = 0; column < surface->w; ++column) {
                Uint8 r, g, b, a;
                SDL_GetRGBA(pixels[column], surface->format, &r, &g, &b, &a);
                if (a) pixels[column] = SDL_MapRGBA(surface->format,
                    std::min(255, r * 255 / a), std::min(255, g * 255 / a), std::min(255, b * 255 / a), a);
            }
        }
        TextureEntry entry;
        entry.texture = SDL_CreateTextureFromSurface(renderer_, surface);
        entry.width = surface->w; entry.height = surface->h;
        entry.estimatedBytes = entry.width * entry.height * 4;
        SDL_FreeSurface(surface);
        pendingTextRuns_.erase(key);
        if (!entry.texture) return false;
        SDL_SetTextureBlendMode(entry.texture, SDL_BLENDMODE_BLEND);
        SDL_SetTextureScaleMode(entry.texture, SDL_ScaleModeNearest);
        cachedTextureBytes_ += entry.estimatedBytes;
        found = textureCache_.emplace(key, entry).first;
        if(battleAssetSession_) battleAssetPins_.insert(key);
    }
    found->second.lastUsed = ++textureUseSequence_;
    const SDL_Rect target{x - 2, y - 2, found->second.width, found->second.height};
    SDL_SetTextureAlphaMod(found->second.texture, color.a);
    const bool rendered = SDL_RenderCopy(renderer_, found->second.texture, nullptr, &target) == 0;
    SDL_SetTextureAlphaMod(found->second.texture, 255);
    return rendered;
}

void Renderer::drawCachedMenuGauge(const Game& game, int x, int y, int width, double rate,
    std::size_t color1, std::size_t color2, const std::string& shape) {
    const double pixelScale=nativeTextScale_>0.0 && nativeTextScale_<1.0?nativeTextScale_:1.0;
    const bool nativePixels=pixelScale!=1.0;
    SDL_Rect clip{};const bool clipped=SDL_RenderIsClipEnabled(renderer_)==SDL_TRUE;
    if(clipped)SDL_RenderGetClipRect(renderer_,&clip);
    float scaleX=1.0f,scaleY=1.0f;SDL_RenderGetScale(renderer_,&scaleX,&scaleY);
    struct RestoreGaugeScale {
        SDL_Renderer* renderer;bool active,clipped;float x,y;SDL_Rect clip;
        ~RestoreGaugeScale(){if(active){SDL_RenderSetScale(renderer,x,y);if(clipped)SDL_RenderSetClipRect(renderer,&clip);}}
    } restore{renderer_,nativePixels,clipped,scaleX,scaleY,clip};
    if(nativePixels) {
        // Rasterize the outline once at final resolution, like menu text.
        // Scaling a source-sized one-pixel stroke made its thickness depend
        // on the fractional pixel phase of each actor column.
        x=static_cast<int>(std::lround(x*pixelScale));
        y=static_cast<int>(std::lround(y*pixelScale));
        SDL_RenderSetScale(renderer_,1.0f,1.0f);
        if(clipped) {
            const SDL_Rect pixels{static_cast<int>(std::lround(clip.x*pixelScale)),
                static_cast<int>(std::lround(clip.y*pixelScale)),static_cast<int>(std::lround(clip.w*pixelScale)),
                static_cast<int>(std::lround(clip.h*pixelScale))};
            SDL_RenderSetClipRect(renderer_,&pixels);
        }
    }
    const int height=std::max(1,static_cast<int>(std::lround(game.menuGaugeHeight()*pixelScale)));
    const int w=std::max(2,static_cast<int>(std::lround(std::max(2,width-2)*pixelScale)));
    const int filled = static_cast<int>(std::lround(w * std::clamp(rate, 0.0, 1.0)));
    const SDL_Color start = messageTextPalette_[color1], end = messageTextPalette_[color2];
    const SDL_Color back = messageTextPalette_[19];
    SDL_Color outline{255,255,255,255};
    const auto& outlineText = game.menuGaugeOutlineColor();
    unsigned outlineRgb = 0;
    if (outlineText.size() == 7 && outlineText[0] == '#' &&
        std::from_chars(outlineText.data() + 1, outlineText.data() + 7, outlineRgb, 16).ec == std::errc{})
        outline = {static_cast<Uint8>(outlineRgb >> 16), static_cast<Uint8>(outlineRgb >> 8), static_cast<Uint8>(outlineRgb),255};
    const auto colorKey = [](SDL_Color c) {
        return std::to_string(c.r) + "," + std::to_string(c.g) + "," + std::to_string(c.b) + "," + std::to_string(c.a);
    };
    const std::string key = "@menu-gauge:" + std::to_string(w) + ":" + std::to_string(height) + ":" +
        std::to_string(filled) + ":" + colorKey(start) + ":" + colorKey(end) + ":" + colorKey(back) + ":" + colorKey(outline) + ":" + shape;
    auto found = textureCache_.find(key);
    if (found == textureCache_.end()) {
        // drawTrap strokes the polygon with a one-pixel centered Canvas pen.
        // Keep the outside half of that outline rather than clipping it off.
        SDL_Surface* surface = SDL_CreateRGBSurfaceWithFormat(0, w + 4, height + 2, 32, SDL_PIXELFORMAT_RGBA32);
        if (!surface) return;
        SDL_FillRect(surface, nullptr, 0);
        const bool slantLeft = !shape.empty() && shape[0] == '/';
        const bool slantRight = shape.size() > 1 && shape[1] == '/';
        for (int row = 0; row < surface->h; ++row) {
            auto* pixels = reinterpret_cast<Uint32*>(static_cast<Uint8*>(surface->pixels) + row * surface->pitch);
            for (int column = 0; column < surface->w; ++column) {
                double baseCoverage = 0, fillCoverage = 0, strokeCoverage = 0;
                const double pixelX = column - 2;
                for (int sample = 0; sample < 8; ++sample) {
                    const double yy = row - 1 + (sample + 0.5) / 8;
                    const double left = slantLeft ? height - yy : 0;
                    const double right = w - (slantRight ? yy : 0);
                    const auto span = [pixelX](double a, double b) {
                        return std::max(0.0, std::min(pixelX + 1, b) - std::max(pixelX, a));
                    };
                    if (yy >= 0 && yy < height) {
                        baseCoverage += span(left, right) / 8;
                        fillCoverage += span(left, filled - (slantRight ? yy : 0)) / 8;
                    }
                }
                // Canvas/Skia's one-pixel hairlines cover one diagonal pixel
                // at 45 degrees, and two half-covered pixels on integer axes.
                const double cx = pixelX + 0.5, cy = row - 0.5;
                const auto hairline = [](double distance) { return std::clamp(1 - std::abs(distance), 0.0, 1.0); };
                if (cy >= 0 && cy <= height) {
                    strokeCoverage = std::max(hairline(cx - (slantLeft ? height - cy : 0)),
                        hairline(cx - (w - (slantRight ? cy : 0))));
                }
                if (cx >= (slantLeft ? height : 0) && cx <= w)
                    strokeCoverage = std::max(strokeCoverage, hairline(cy));
                if (cx >= 0 && cx <= w - (slantRight ? height : 0))
                    strokeCoverage = std::max(strokeCoverage, hairline(cy - height));
                const double t = filled <= 0 ? 0.0 : std::clamp((pixelX + 0.5) / filled, 0.0, 1.0);
                const double fillAlpha = fillCoverage * (start.a + (end.a - start.a) * t) / 255;
                const double baseAlpha = baseCoverage * back.a / 255;
                const double penAlpha = std::clamp(strokeCoverage, 0.0, 1.0) * outline.a / 255;
                const double alpha = penAlpha + baseAlpha * (1 - penAlpha);
                const auto channel = [&](Uint8 a, Uint8 b, Uint8 background, Uint8 pen) {
                    const double color = ((a + (b - a) * t) * fillAlpha + background * (1 - fillAlpha)) * baseAlpha;
                    return alpha <= 0 ? Uint8{0} : static_cast<Uint8>(std::clamp(std::lround(
                        (pen * penAlpha + color * (1 - penAlpha)) / alpha), 0l, 255l));
                };
                pixels[column] = SDL_MapRGBA(surface->format,
                    channel(start.r,end.r,back.r,outline.r), channel(start.g,end.g,back.g,outline.g),
                    channel(start.b,end.b,back.b,outline.b), static_cast<Uint8>(std::lround(alpha * 255)));
            }
        }
        TextureEntry entry;
        entry.texture = SDL_CreateTextureFromSurface(renderer_, surface);
        SDL_FreeSurface(surface);
        if (!entry.texture) return;
        SDL_SetTextureBlendMode(entry.texture, SDL_BLENDMODE_BLEND);
        SDL_SetTextureScaleMode(entry.texture,SDL_ScaleModeNearest);
        entry.width = w + 4; entry.height = height + 2; entry.estimatedBytes = entry.width * entry.height * 4;
        cachedTextureBytes_ += entry.estimatedBytes;
        found = textureCache_.emplace(key, entry).first;
    }
    found->second.lastUsed = ++textureUseSequence_;
    const SDL_Rect destination{x - 2, y - 1, w + 4, height + 2};
    SDL_RenderCopy(renderer_, found->second.texture, nullptr, &destination);
}

void Renderer::drawPauseSubmenu(const Game& game) {
    loadMessagePalette(game);
    const auto& battle = battlePreview_ ? *battlePreview_ : game.battleState();
    const bool battleEquipment = battle.active && battle.mode == BattleMenuMode::Equip;
    const int equipmentOffset = battleEquipment ? 36 : 0;
    const auto layoutY = [equipmentOffset](int y) { return y >= 144 ? y - equipmentOffset : y; };
    const bool targeting = game.menuPage() == MenuPage::Party && game.menuStage() == 1;
    const MenuPage page = battleEquipment ? MenuPage::Equip : targeting ? game.menuReturnPage() : game.menuPage();
    const int stage = battleEquipment ? battle.equipStage : targeting ? 1 : game.menuStage();
    const int equipSlot = battleEquipment ? battle.equipSlot : game.menuEquipSlot();
    int selection = battleEquipment ? battle.selection : targeting ? game.menuListSelection() : game.menuSelection();
    if (targeting && page == MenuPage::Skills) {
        const auto& party = game.partyActorIds();
        if (!party.empty()) {
            const auto skills = game.menuSkillEntries(party[game.menuSourceActorIndex()]);
            const auto found = std::find_if(skills.begin(), skills.end(), [&](const auto& skill) { return skill.id == game.menuPendingSkill(); });
            selection = found == skills.end() ? 0 : static_cast<int>(std::distance(skills.begin(), found));
        }
    }
    const auto term = [&](const char* family, int index, const char* fallback) {
        const std::string value = stringAt(objectValue(objectValue(game.system(), "terms"), family), index);
        return value.empty() ? std::string(fallback) : value;
    };
    const auto panel = [&](int x, int y, int w, int h) {
        if (battleEquipment && y >= 324) h += 24; // 612px battle canvas, 108px help.
        y = layoutY(y);
        if (!drawWindowSkinPanel(game, x, y, w, h)) drawPanel(x, y, w, h, SDL_Color{20,23,30,242});
    };
    const auto text = [&](const std::string& value, int x, int y, int width, bool enabled = true, int size = 0) {
        auto color = messageTextPalette_[0];
        if (!enabled) color.a = 160;
        drawText(value, x, layoutY(y), 1, color, width, size ? size : game.menuFontSize(), false);
    };
    const auto alignedText = [&](const std::string& value, int x, int y, int width, SDL_Color color, bool centered = false) {
        const int measured = std::min(width, measureTextWidth(value, game.menuFontSize()));
        drawText(value, x + (centered ? (width - measured) / 2 : width - measured), layoutY(y),
            1, color, width, game.menuFontSize(), false);
    };
    const auto highlight = [&](CursorWindow window, int x, int y, int width, bool selected, bool active = true) {
        if (!selected) return;
        SDL_Rect contents{18,342,372,264};
        switch (window) {
        case CursorWindow::ItemCategory: case CursorWindow::SkillType:
        case CursorWindow::EquipCommand: case CursorWindow::CraftCommand: contents = {18,162,204,144}; break;
        case CursorWindow::SkillList: contents = {18,342,780,264}; break;
        case CursorWindow::OptionsCategory: contents = {18,162,204,444}; break;
        case CursorWindow::OptionsList: contents = {258,162,540,480}; break;
        case CursorWindow::ItemDiscard: contents = {162,240,564,144}; break;
        case CursorWindow::CraftNumber: contents = {426,342,372,192}; break;
        default: break;
        }
        const int relativeY = y - contents.y;
        if (battleEquipment && contents.y >= 324) contents.h += 24;
        contents.y = layoutY(contents.y);
        drawWindowCursor(game, window, contents, {x - contents.x,relativeY,width,36}, active && !targeting);
    };
    TextureEntry* icons = textureEntryFor(game.resolveAsset("system", "IconSet"));
    const auto icon = [&](int index, int x, int y, int size = 32) {
        if (!icons || !icons->texture || index < 0) return;
        const SDL_Rect source{index % 16 * 32, index / 16 * 32, 32, 32};
        if (source.y + 32 > icons->height) return;
        const SDL_Rect target{x, layoutY(y), size, size};
        SDL_RenderCopy(renderer_, icons->texture, &source, &target);
    };
    const auto item = [&](const InventoryEntry& entry, int x, int y, int width, bool active, bool enabled = true) {
        const auto window = page == MenuPage::Equip ? CursorWindow::EquipItem :
            page == MenuPage::Craft ? CursorWindow::CraftList : CursorWindow::ItemList;
        highlight(window, x, y, width, active, page == MenuPage::Equip ? stage == 3 : stage == 1);
        icon(entry.iconIndex, x + 2, y + 2);
        text(entry.name, x + 36, y, width - 90, enabled);
        if (entry.id) text(":"+std::to_string(entry.count), x + width - 48, y, 48, enabled);
    };
    const auto help = [&](const std::string& description) {
        panel(0, 0, 816, 144 - equipmentOffset);
        drawMessageText(game, description, 18, 18, 780, 108 - equipmentOffset, messageTextPalette_[0], game.menuFontSize(), 36);
    };
    const auto actorStatus = [&](int actorId) {
        panel(240, 144, 576, 180);
        const auto members = game.partyStatus();
        const auto found = std::find_if(members.begin(), members.end(), [actorId](const auto& member) { return member.id == actorId; });
        if (found == members.end()) return;
        const auto& member = *found;
        auto* face = textureEntryFor(game.resolveAsset("faces", member.faceName));
        if (face && face->texture) {
            const SDL_Rect source{member.faceIndex % 4 * 144, member.faceIndex / 4 * 144, 144, 144};
            const SDL_Rect destination{258, layoutY(162), 144, 144};
            SDL_RenderCopy(renderer_, face->texture, &source, &destination);
        }
        const auto nameColor=messageTextPalette_[member.hp<=0?18:member.hp<member.maxHp/4?17:0];
        drawWindowText(member.name,{420,layoutY(180),168,36},game.menuFontSize(),nameColor);
        text(member.nickname, 600, 180, 186);
        int x = 420;
        for (int stateIcon : member.stateIcons) { icon(stateIcon, x, 254); x += 32; if (x > 570) break; }
        const int gaugeFont=game.menuGaugeFontSize();
        drawCachedMenuGauge(game,600,layoutY(216+35-game.menuGaugeHeight()),186,static_cast<double>(member.hp)/std::max(1,member.maxHp),20,21,game.menuHpGaugeShape());
        drawCachedMenuGauge(game,600,layoutY(252+35-game.menuGaugeHeight()),186,static_cast<double>(member.mp)/std::max(1,member.maxMp),22,23,game.menuMpGaugeShape());
        drawWindowText(term("basic",2,"HP"),{601,layoutY(216),186,36},gaugeFont,messageTextPalette_[16]);
        drawWindowText(std::to_string(member.hp)+"/"+std::to_string(member.maxHp),{600,layoutY(216),186,36},gaugeFont,nameColor,false,true);
        drawWindowText(term("basic",4,"MP"),{601,layoutY(252),186,36},gaugeFont,messageTextPalette_[16]);
        drawWindowText(std::to_string(member.mp)+"/"+std::to_string(member.maxMp),{600,layoutY(252),186,36},gaugeFont,messageTextPalette_[0],false,true);
    };
    const auto members = game.partyStatus();
    const int actorIndex = battleEquipment ? static_cast<int>(battle.actorIndex) : game.menuSourceActorIndex();
    const int actorId = members.empty() ? 0 : members[std::clamp(actorIndex, 0, static_cast<int>(members.size()) - 1)].id;
    if (page == MenuPage::Inventory) {
        const auto entries = game.menuInventoryEntries();
        const int index = entries.empty() ? 0 : std::clamp(stage >= 2 ? game.menuListSelection() : selection, 0, static_cast<int>(entries.size()) - 1);
        const Json& data = game.menuSelectedItem();
        help(stage > 0 ? jString(data, "description") : "");
        panel(0, 144, 240, 180);
        panel(240, 144, 576, 180);
        panel(0, 324, 408, 300);
        panel(408, 324, 408, 300);
        const auto& categories = game.menuCategories();
        const int firstCategory = std::max(0, game.menuCategoryIndex() - 3);
        for (int i = firstCategory; i < std::min(firstCategory + 4, static_cast<int>(categories.size())); ++i) {
            const int y = 162 + (i - firstCategory) * 36;
            highlight(CursorWindow::ItemCategory, 18, y, 204, i == game.menuCategoryIndex(), stage == 0);
            text(categories[i].name, 24, y, 192);
        }
        if (firstCategory) drawWindowSkinArrow(game, 120, 156, false);
        if (firstCategory + 4 < static_cast<int>(categories.size())) drawWindowSkinArrow(game, 120, 312, true);
        const int first = std::max(0, index - 6);
        for (int i = first; i < std::min(first + 7, static_cast<int>(entries.size())); ++i)
            item(entries[i], 18, 342 + (i - first) * 36, 372, stage == 1 && i == selection);
        if (first) drawWindowSkinArrow(game, 204, 336, false);
        if (first + 7 < static_cast<int>(entries.size())) drawWindowSkinArrow(game, 204, 612, true);
        if (!entries.empty() && stage > 0) {
            // YEP_ItemPictureImg uses <Picture Image: filename>; otherwise a 128px icon.
            const std::string pictureName = itemPictureName(data);
            bool drawn = false;
            if (!pictureName.empty()) {
                auto* image = textureEntryFor(game.resolveAsset("pictures", pictureName));
                if (image && image->texture && image->width > 0 && image->height > 0) {
                    const double scale = std::min({1.0, 128.0 / image->width, 128.0 / image->height});
                    const int imageWidth=static_cast<int>(image->width*scale),imageHeight=static_cast<int>(image->height*scale);
                    const SDL_Rect destination{258+(128-imageWidth)/2,162+(128-imageHeight)/2,imageWidth,imageHeight};
                    SDL_RenderCopy(renderer_, image->texture, nullptr, &destination); drawn = true;
                }
            }
            if (!drawn && pictureName.empty()) icon(jInt(data, "iconIndex"), 258, 162, 128);
            const Json& params = objectValue(data, "params");
            if (params.is_array()) {
                for (int i = 0; i < 8; ++i) {
                    const int x = 408 + i % 2 * 198, y = 162 + i / 2 * 36;
                    drawText(term("params",i,""),x,y,1,messageTextPalette_[16],186,20,false);
                    const int value=intAt(params,i);auto color=messageTextPalette_[0];if(!value)color.a=160;
                    drawWindowText((value>=0?"+":"")+std::to_string(value),{x,y,186,36},20,color,false,true);
                }
            } else {
                const auto& effects=objectValue(data,"effects");
                for(int field=0;field<8;++field) {
                    const int x=408+(field%2)*198,y=162+(field/2)*36;
                    const std::string label=field<4?(field%2?term("basic",field<2?2:4,""):term("params",field<2?0:1,""))+" Heal":
                        field==4?"+State":field==5?"-State":field==6?"+Buff":"-Buff";
                    drawText(label,x,y,1,messageTextPalette_[16],186,20,false);
                    std::string value="---";std::vector<int> effectIcons;
                    for(const auto& effect:effects) {
                        const int code=jInt(effect,"code"),id=jInt(effect,"dataId");
                        if(field<4 && code==(field<2?11:12)) {
                            const double amount=jDouble(effect,field%2?"value2":"value1")*(field%2?1:100);
                            value=amount==0?"---":(amount>0?"+":"")+std::to_string(static_cast<int>(amount))+(field%2?"":"%");
                        }
                        if((field==4 && code==21)||(field==5 && code==22)) {
                            const int idIcon=jInt(arrayAt(game.database("States"),id),"iconIndex");if(idIcon)effectIcons.push_back(idIcon);
                        }
                        if((field==6 && (code==31 || code==32))||(field==7 && (code==33 || code==34)))
                            effectIcons.push_back((code==32 || code==34?48:32)+id);
                    }
                    if(effectIcons.size()>4)effectIcons.resize(4);
                    if(!effectIcons.empty()) {
                        int iconX=x+186-static_cast<int>(effectIcons.size())*32+4;
                        for(int id:effectIcons){icon(id,iconX,y+2);iconX+=32;}
                    } else {auto color=messageTextPalette_[0];if(value=="---")color.a=160;drawWindowText(value,{x,y,186,36},20,color,false,true);}
                }
            }
            // Window_ItemInfo's data-driven information blocks (not description duplication).
            static const std::regex info(R"(<Info Text (?:Top|Bottom)>([\s\S]*?)</Info Text (?:Top|Bottom)>)", std::regex::icase);
            const std::string note=jString(data,"note");
            int y = 342;
            for (std::sregex_iterator it(note.begin(), note.end(), info), end; it != end; ++it) {
                y += drawMessageText(game, (*it)[1].str(), 426, y, 372, 606 - y, messageTextPalette_[0], 26, 36);
            }
        }
        if (stage >= 2) {
            panel(0, 324, 408, 300);
            const bool discard = game.menuItemDiscardable(data) && !entries.empty() && entries[index].count>0;
            const std::string itemName="\\I["+std::to_string(jInt(data,"iconIndex"))+"]"+jString(data,"name");
            const std::vector<std::string> actions = discard ? std::vector<std::string>{"Use " + itemName, "Discard " + itemName + " ×" + std::to_string(game.menuQuantity()), term("commands", 22, "Cancel")} :
                std::vector<std::string>{"Use " + itemName, term("commands", 22, "Cancel")};
            for (int i = 0; i < static_cast<int>(actions.size()); ++i) {
                highlight(CursorWindow::ItemAction, 18, 342 + i * 36, 372, (stage == 4 ? 1 : selection) == i, stage == 2);
                auto color=messageTextPalette_[0];if(i==0 && !game.menuItemUsable(data))color.a=160;
                drawMessageText(game,actions[i],24,342+i*36,360,36,color,game.menuFontSize(),36);
            }
        }
        if (stage == 4) {
            const std::string plain="Are you sure you want to discard "+jString(data,"name")+" ×"+std::to_string(game.menuQuantity())+"?";
            const std::string rich="Are you sure you want to discard \\I["+std::to_string(jInt(data,"iconIndex"))+"]"+jString(data,"name")+" ×"+std::to_string(game.menuQuantity())+"?";
            const int width=std::min(816,measureTextWidth(plain,game.menuFontSize())+36+72),x=(816-width)/2,y=240;
            panel(x,y,width,144);
            drawMessageText(game,rich,x+24,y+18,width-48,36,messageTextPalette_[0],game.menuFontSize(),36);
            const SDL_Rect contents{x+18,y+18,width-36,108};
            for(int i=0;i<2;++i) {
                if(selection==i)drawWindowCursor(game,CursorWindow::ItemDiscard,contents,{0,36+i*36,width-36,36});
                drawWindowText(i?"No":"Yes",{x+24,y+54+i*36,width-48,36},game.menuFontSize(),messageTextPalette_[0],true);
            }
        }
        return;
    }
    if (page == MenuPage::Skills) {
        const auto skills = game.menuSkillEntries(actorId);
        const int selected = skills.empty() ? 0 : std::clamp(selection, 0, static_cast<int>(skills.size()) - 1);
        help(stage && !skills.empty() ? skills[selected].description : "");
        panel(0, 144, 240, 180); actorStatus(actorId); panel(0, 324, 816, 300);
        highlight(CursorWindow::SkillType, 18, 162, 204, true, stage == 0);
        text(stringAt(objectValue(game.system(), "skillTypes"), 1, "Skills"), 24, 162, 192);
        const int first = std::max(0, selected / 2 - 6) * 2;
        for (int i = first; i < std::min(first + 14, static_cast<int>(skills.size())); ++i) {
            const int x = 18 + (i - first) % 2 * 414, y = 342 + (i - first) / 2 * 36;
            const auto& skill = skills[i];
            const auto& data = arrayAt(game.database("Skills"), skill.id);
            const int occasion = jInt(data, "occasion");
            const bool enabled = (occasion == 0 || occasion == 2) &&
                !members.empty() && members[game.menuActorIndex()].mp >= skill.mpCost;
            highlight(CursorWindow::SkillList, x, y, 366, stage == 1 && i == selection);
            icon(skill.iconIndex, x + 2, y + 2);
            text(skill.name, x + 36, y, 246, enabled);
            if (skill.mpCost || skill.tpCost) text(std::to_string(skill.tpCost ? skill.tpCost : skill.mpCost), x + 288, y, 60, enabled);
        }
        return;
    }
    if (page == MenuPage::Equip) {
        help(""); panel(0, 144, 240, 180); actorStatus(actorId);
        panel(0, 324, 408, 300); panel(408, 324, 408, 300);
        const std::vector<std::string> commands{term("commands", 15, "Equip"), term("commands", 16, "Optimize"), term("commands", 17, "Clear"), "Finish"};
        for (int i = 0; i < 4; ++i) { highlight(CursorWindow::EquipCommand, 18, 162 + i * 36, 204, (stage == 1 ? selection : 0) == i, stage == 1); text(commands[i], 24, 162 + i * 36, 192); }
        const auto slots = game.menuEquipSlots(actorId);
        const auto equipmentCandidates = stage == 3 ? game.menuEquipmentEntries(actorId, equipSlot) : std::vector<InventoryEntry>{};
        if (stage != 3) {
            for (int i = 0; i < static_cast<int>(slots.size()); ++i) {
                const int y = 342 + i * 36;
                highlight(CursorWindow::EquipSlot, 18, y, 372, stage == 2 && selection == i);
                text(stringAt(objectValue(game.system(), "equipTypes"), slots[i]), 24, y, 120);
                // Runtime equipment is exposed through the selected slot helper.
                const Json& equip = game.menuEquippedItem(actorId, i);
                if (equip.is_object()) { icon(jInt(equip, "iconIndex"), 144, y + 2); text(jString(equip, "name"), 180, y, 204); }
                if (stage == 2 && i == selection) help(jString(equip, "description"));
            }
        } else {
            const auto& entries = equipmentCandidates;
            const int first = std::max(0, selection - 6);
            for (int i = first; i < std::min(first + 7, static_cast<int>(entries.size())); ++i)
                item(entries[i], 18, 342 + (i - first) * 36, 372, i == selection);
            if (!entries.empty()) help(entries[std::clamp(selection, 0, static_cast<int>(entries.size()) - 1)].description);
        }
        // YEP_EquipCore's Window_StatCompare, with TY_RemoveLuck's seven rows.
        int nameWidth = 0;
        for (int param = 0; param < 8; ++param)
            nameWidth = std::max(nameWidth, measureTextWidth(term("params", param, ""), game.menuFontSize()));
        const int buffer = measureTextWidth(" ", game.menuFontSize());
        const int valueWidth = measureTextWidth("9,999", game.menuFontSize());
        const int arrowWidth = measureTextWidth("→ ", game.menuFontSize());
        int bonusWidth = valueWidth + measureTextWidth("(+)", game.menuFontSize()) + buffer;
        if (nameWidth + buffer + valueWidth * 2 + arrowWidth + bonusWidth > 372) bonusWidth = 0;
        const int newX = 798 - 6 - valueWidth - bonusWidth;
        const int arrowX = newX - arrowWidth;
        const int currentX = arrowX - valueWidth;
        for (int param = 0; param < 7; ++param) {
            const int y = 342 + param * 36;
            auto back = messageTextPalette_[19]; back.a = 160;
            fillRect(427, layoutY(y) + 1, 370, 34, back);
            drawText(term("params", param, ""), 432, layoutY(y), 1, messageTextPalette_[16],
                nameWidth + buffer, game.menuFontSize(), false);
            const int current = game.menuActorParameter(actorId, param);
            alignedText(std::to_string(current), currentX, y, valueWidth, messageTextPalette_[0]);
            alignedText("→", arrowX, y, arrowWidth, messageTextPalette_[16], true);
            if (stage == 3) {
                const auto& entries = equipmentCandidates;
                if (!entries.empty()) {
                    const int proposed = game.menuEquipmentPreview(actorId, equipSlot,
                        entries[std::clamp(selection, 0, static_cast<int>(entries.size()) - 1)].id, param);
                    const auto color = messageTextPalette_[proposed > current ? 24 : proposed < current ? 25 : 0];
                    alignedText(std::to_string(proposed), newX, y, valueWidth, color);
                    if (bonusWidth && proposed != current) {
                        const int difference = proposed - current;
                        drawText(" (" + std::string(difference > 0 ? "+" : "") + std::to_string(difference) + ")",
                            newX + valueWidth, layoutY(y), 1, color, bonusWidth, game.menuFontSize(), false);
                    }
                }
            }
        }
        return;
    }
    if (page == MenuPage::Craft) {
        const auto entries = game.synthesisEntries(game.inventoryKind());
        const int index = entries.empty() ? 0 : std::clamp(stage == 2 ? game.menuListSelection() : selection, 0, static_cast<int>(entries.size()) - 1);
        help(stage && !entries.empty() ? (entries[index].craftedBefore ? entries[index].description : game.synthesisMaskHelpText()) : "");
        panel(0, 144, 240, 180); panel(240, 144, 576, 180); panel(0, 324, 408, 300); panel(408, 324, 408, 228);panel(408,552,408,72);
        const std::vector<std::string> commands{"Craft Item", "Craft Weapon", "Craft Armor", "Finish"};
        const int craftCategory = stage == 0 ? selection : game.inventoryKind() == InventoryKind::Weapons ? 1 : game.inventoryKind() == InventoryKind::Armors ? 2 : 0;
        for (int i = 0; i < 4; ++i) { highlight(CursorWindow::CraftCommand, 18, 162 + i * 36, 204, i == craftCategory, stage == 0); text(commands[i], 24, 162 + i * 36, 192); }
        text("Collected Recipes", 258, 162, 340); text(std::to_string(entries.size()), 636, 162, 162);
        const int unitWidth=std::min(80,measureTextWidth(game.currencyUnit(),game.menuFontSize()));
        alignedText(std::to_string(game.gold()),426,570,372-unitWidth-6,messageTextPalette_[0]);
        alignedText(game.currencyUnit(),798-unitWidth,570,unitWidth,messageTextPalette_[16]);
        if (!stage || entries.empty()) return;
        const int first = std::max(0, index - 6);
        for (int i = first; i < std::min(first + 7, static_cast<int>(entries.size())); ++i) {
            const auto& recipe = entries[i];
            item({recipe.craftedBefore?recipe.id:0, recipe.owned, recipe.iconIndex, recipe.craftedBefore ? recipe.name : recipe.maskName, recipe.description},
                18, 342 + (i - first) * 36, 372, index == i, recipe.craftable);
        }
        const auto& recipe = entries[index];
        if (stage == 2) {
            const int cursorWidth = measureTextWidth("0", game.menuFontSize()) *
                static_cast<int>(std::to_string(game.menuSynthesisMaximum(recipe)).size()) + 24;
            const int cursorX = 798 - cursorWidth - 6;
            highlight(CursorWindow::CraftNumber, cursorX, 342, cursorWidth, true);
            drawWindowText("Quantity",{426,342,cursorX-432,36},game.menuFontSize(),messageTextPalette_[16]);
            alignedText("× " + std::to_string(game.menuQuantity()), cursorX, 342, cursorWidth, messageTextPalette_[0]);
        }
        int y = stage==2?378:342;
        for (const auto& ingredient : recipe.ingredients) {
            const auto& data=arrayAt(game.database(ingredient.kind==InventoryKind::Weapons?"Weapons":ingredient.kind==InventoryKind::Armors?"Armors":"Items"),ingredient.id);
            const auto inventory=game.inventoryEntries(ingredient.kind);
            const auto found=std::find_if(inventory.begin(),inventory.end(),[&](const auto& entry){return entry.id==ingredient.id;});
            const int owned=found==inventory.end()?0:found->count, required=ingredient.quantity*(stage==2?game.menuQuantity():1);
            icon(jInt(data,"iconIndex"),428,y+2);text(ingredient.name,462,y,300);
            drawWindowText(stage==2?std::to_string(required)+"/"+std::to_string(owned):std::to_string(owned)+"/"+std::to_string(required),{426,y,372,36},20,messageTextPalette_[owned>=required?24:25],false,true);
            y+=36;if(y>516)break;
        }
        if(recipe.goldCost>0 && y<=516)alignedText(std::to_string(recipe.goldCost*(stage==2?game.menuQuantity():1))+" "+game.currencyUnit(),426,y,368,messageTextPalette_[0]);
        return;
    }
    if (page == MenuPage::Options) {
        const auto& categories = game.menuOptionCategories();
        const auto options = game.menuOptions();
        std::string description;
        if (stage && !options.empty()) description = jString(options[std::clamp(selection, 0, static_cast<int>(options.size()) - 1)], "HelpDesc");
        else if (game.menuOptionCategory()>0 && game.menuOptionCategory()<=static_cast<int>(categories.size())) description=jString(categories[game.menuOptionCategory()-1],"HelpDesc");
        else description=game.menuOptionCategory()==0?game.menuOptionAllHelp():game.menuOptionExitHelp();
        if (!description.empty() && description.front() == '"') {
            const Json decoded = Json::parse(description, nullptr, false);
            if (decoded.is_string()) description = decoded.get<std::string>();
        }
        help(description); panel(0, 144, 240, 480); panel(240, 144, 576, 516);
        for (int i = 0; i < static_cast<int>(categories.size()) + 2; ++i) {
            const std::string label=i==0?game.menuOptionAllText():i<=static_cast<int>(categories.size())?jString(categories[i-1],"Name"):game.menuOptionExitText();
            highlight(CursorWindow::OptionsCategory, 18, 162 + i * 36, 204, i == game.menuOptionCategory(), stage == 0);
            text(label, 24, 162 + i * 36, 192);
        }
        const int first = std::max(0, selection - 12);
        for (int i = first; i < std::min(first + 13, static_cast<int>(options.size())); ++i) {
            const int y = 162 + (i - first) * 36;
            highlight(CursorWindow::OptionsList, 258, y, 540, stage == 1 && i == selection);
            const std::string symbol = jString(options[i], "Symbol");
            if (symbol == "none") continue;
            text(jString(options[i], "Name"), 264, y, 528);
            // YEP_OptionsCore caps this parameter at half the contents width.
            const int statusWidth = std::min(game.menuOptionStatusWidth(), 540 / 2);
            // OptionsCore uses itemRectForText's width, but draws the status
            // relative to contents.x rather than rect.x (an authored 6px inset).
            const int statusX = 258 + 528 - statusWidth;
            const std::string value = game.menuOptionValue(options[i]);
            if (symbol.find("Volume") != std::string::npos) {
                const auto& volumes = game.optionVolumes();
                const std::array<std::string, 5> symbols{"masterVolume", "bgmVolume", "bgsVolume", "meVolume", "seVolume"};
                const auto found = std::find(symbols.begin(), symbols.end(), symbol);
                if (found != symbols.end()) drawCachedMenuGauge(game, statusX, y + 26, statusWidth + 2,
                    volumes[std::distance(symbols.begin(), found)] / 100.0, symbol == "masterVolume" ? 22 : 30,
                    symbol == "masterVolume" ? 23 : 31, "//");
                alignedText(value, statusX, y, statusWidth, messageTextPalette_[0], true);
            } else if (symbol == "framerateCap") {
                auto disabled = messageTextPalette_[0]; disabled.a = 160;
                alignedText("30", statusX, y, statusWidth / 2, value == "30" ? messageTextPalette_[0] : disabled, true);
                alignedText("60", statusX + statusWidth / 2, y, statusWidth / 2, value == "60" ? messageTextPalette_[0] : disabled, true);
            } else if (value == "ON" || value == "OFF") {
                auto disabled = messageTextPalette_[0]; disabled.a = 160;
                alignedText("OFF", statusX, y, statusWidth / 2, value == "OFF" ? messageTextPalette_[0] : disabled, true);
                alignedText("ON", statusX + statusWidth / 2, y, statusWidth / 2, value == "ON" ? messageTextPalette_[0] : disabled, true);
            }
        }
    }
}
}
