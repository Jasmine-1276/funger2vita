#pragma once
#include "termina/game.hpp"
#include "termina/window_cursor.hpp"
#include "termina/overdraw.hpp"
#include "termina/ultra_mode7.hpp"
#include <SDL.h>
#include <unordered_map>
#include <unordered_set>
#include <future>
#if TERMINA_HAS_FREETYPE
#include <ft2build.h>
#include FT_FREETYPE_H
#endif

namespace termina {
class VideoPlayer;
class Renderer {
    friend class EventInterpreterAccess;
    friend class MapTransitionAudit;
public:
    Renderer();
    ~Renderer();
    bool initialize(bool fullscreen = false);
    bool draw(const Game& game, const fs::path& screenshotPath = {},
              double frameTimeSeconds = 0.0);
    bool presentationVSync() const { return presentationVSync_; }
    bool loadingAssets() const;
    double audioVisibility(const Game& game) const {
        const double fade=std::clamp(jDouble(objectValue(game.pluginState(),"screen"),"fadeAlpha")/255.0,0.0,1.0);
        return (1.0-fade)*(1.0-std::clamp(pauseFadeAlpha_,0.0,1.0));
    }
    std::vector<AudioCue> takeBattleAudioPreloads() { auto result=std::move(battleAudioPreloads_);battleAudioPreloads_.clear();return result; }
    SDL_Window* window() const { return window_; }
    void setVideoPlayer(VideoPlayer* video) {video_=video;}
    void setSceneFiltersEnabled(bool enabled) { sceneFiltersEnabled_ = enabled; }
    void setMovementProfiling(bool enabled) { movementProfiling_ = enabled; }
    std::array<Uint64, 2> movementProfileTicks() const { return movementProfileTicks_; }
private:
    bool movementProfiling_ = false;
    std::array<Uint64, 2> movementProfileTicks_{};
    bool sceneFiltersEnabled_ = true;
    VideoPlayer* video_=nullptr;
    bool capturePresentation(const fs::path& screenshotPath);
    static constexpr std::size_t kTextureCacheBudgetBytes = 96u * 1024u * 1024u;
    static constexpr int kBattleActorTextureSide=960;
    static constexpr const char* kBattleActorSpareKey="@battle-actor-upload-spare";
    struct BattleAtlas { std::string key; std::array<SDL_Rect,100> cells{}; };
    struct SpriteFrame { SDL_Rect source{}; SDL_Point offset{}; };
    struct SpriteAtlas { int frameWidth=0,frameHeight=0; std::vector<SpriteFrame> frames; };
    static SDL_Surface* packActorFrames(SDL_Surface* surface,int columns,int rows,SpriteAtlas& atlas);
    static SDL_Surface* packBattleActorFrames(SDL_Surface* surface,SpriteAtlas& atlas);
    static SDL_Surface* packAnimationCells(SDL_Surface* surface,const std::vector<int>& cells,SpriteAtlas& atlas);
    std::unordered_map<std::string,SpriteAtlas> actorAtlases_;
    std::unordered_map<std::string,BattleAtlas> battleAnimationAtlases_;
    std::unordered_set<std::string> battleAssetPins_;
    std::unordered_set<std::string> battleResidentImages_;
    std::array<std::string,4> battleActorLastKeys_{};
    std::unordered_map<std::string,std::string> battleActorReplacements_;
    std::uint64_t battleActorSpareReadyDraw_=0;
    bool waitingForActorSpare_=false;
    std::size_t battleMissingOptionalImages_=0;
    std::vector<BattleState> battleWarmupViews_;
    std::vector<std::string> battleWarmupText_;
    const BattleState* battlePreview_ = nullptr;
    std::uint64_t battleAssetSerial_ = 0;
    bool battleAssetSession_ = false, battlePreparing_ = false, battlePreparationComplete_ = false;
    std::vector<AudioCue> battleAudioPreloads_;
    std::size_t battleWarmupView_ = 0, battleWarmupLine_ = 0;
    void beginBattleAssets(const Game& game);
    void endBattleAssets();
    void retainBattleImage(const fs::path& path);
    std::pair<std::size_t,std::size_t> retainedBattleImageStatus() const;
    void reserveBattleActorSpare();
    SDL_Texture* takeBattleActorSpare(const std::string& key,int width,int height);
    void recycleBattleActorTexture(const std::string& key);
    void warmBattleAssets(const Game& game);
    bool imageLoadsPending() const;
    void logLoadingState(const char* where);
    struct AssetLoader;
    std::unique_ptr<AssetLoader> assetLoader_;
    bool asyncAssetsEnabled_ = false;
    bool deferredTextThisFrame_ = false;
    bool assetUploadFrame_ = false;
    Uint64 drawStartCounter_ = 0;
    struct TextRunBuild {
        SDL_Surface* surface = nullptr;
        std::size_t position = 0;
        int pen = 2;
    };
    std::unordered_map<std::string, TextRunBuild> pendingTextRuns_;
    struct TextGlyph { int width=0,height=0,left=0,top=0,advance=0; std::vector<Uint8> fill,outline; };
    std::unordered_map<std::uint64_t,TextGlyph> textGlyphCache_;
    SDL_Surface* windowSkinCpuSurface_ = nullptr;
    std::string windowSkinCpuKey_;
    SDL_Surface* loadWindowSkinSurface(const fs::path& path);
    void pumpAssetUploads();
    SDL_Window* window_ = nullptr;
    Uint32 initializedSdlSubsystems_ = 0;
    SDL_Renderer* renderer_ = nullptr;
    UltraMode7Camera mode7_;
    std::vector<SDL_Vertex> mode7Vertices_;
    bool mode7BatchActive_=false;
    SDL_Texture* mode7BatchTexture_=nullptr;
    int mode7BatchWidth_=0,mode7BatchHeight_=0;
    void flushMode7Batch();
    void drawMode7Tile(SDL_Texture* texture, const SDL_Rect& source, const SDL_Rect& destination);
    OverdrawCounter overdraw_;
    void drawDebugMenu(const Game& game);
    void drawOverdrawLegend();
    bool presentationVSync_ = false;
    bool rendererAccelerated_ = false;
    bool buildingTextRun_ = false;
    std::string rendererBackend_ = "unknown";
    int rendererCpuCount_ = 1;
    struct TextureEntry {
        SDL_Texture* texture = nullptr;
        int width = 0;
        int height = 0;
        std::size_t estimatedBytes = 0;
        std::uint64_t lastUsed = 0;
        bool retryableFailure = false;
        Uint32 retryAfter = 0;
        // Any nonzero alpha in each 24px tileset cell; populated at decode time.
        std::vector<Uint8> tileCoverage;
        std::vector<SDL_Rect> characterBounds;
    };
    static std::vector<Uint8> buildTileCoverage(SDL_Surface* surface);
    static std::vector<SDL_Rect> buildCharacterBounds(SDL_Surface* surface,bool single);
    static bool transparentTileSource(const TextureEntry& entry,const SDL_Rect& source);
    std::unordered_map<std::string,TextureEntry*> frameCharacterEntries_;
    bool frameCharacterEntriesActive_=false;
    std::array<std::string, 9> tilesetAssetKeys_{};
    std::array<bool, 9> tilesetAssetPathResolved_{};
    fs::path tilesetAssetCacheRoot_;
    fs::path tilesetDataCacheRoot_;
    int tilesetAssetCacheId_ = -1;
    std::array<TextureEntry*,9> frameTilesetEntries_{};
    std::array<bool,9> frameTilesetResolved_{};
    bool frameTilesetEntriesActive_ = false;
    std::unordered_map<std::string, fs::path> characterAssetPaths_;
    std::unordered_map<std::string, SDL_Point> characterFrameSizes_;
    fs::path characterAssetCacheRoot_;
    fs::path characterDataCacheRoot_;
    std::set<std::string> partyAssetPins_;
    std::vector<std::string> partyAssetNames_;
    bool mapPresented_ = false;
    int preparedMapAssetId_ = -1;
    fs::path preparedMapAssetRoot_, preparedMapDataRoot_;
    std::set<std::string> mapAssetPins_;
    struct MapTileProp { int x=0,y=0,firstTile=0; };
    std::vector<MapTileProp> depthSortedMapProps_;
    std::vector<unsigned char> depthSortedMapTiles_;
    int scenePictureMapId_ = -1;
    fs::path scenePictureAssetRoot_, scenePictureDataRoot_;
    std::set<std::string> scenePicturePins_;
    SDL_Point mapSpriteMaxSize_{48, 48};
    void prepareMapAssets(const Game& game);
    void prepareScenePictureAssets(const Game& game, const Json& mapData, int mapId);
    void prepareTitleTransitionPictureAssets(const Game& game);
    void clearScenePictureAssets();
    std::unordered_map<std::string, std::string> pictureAssetKeys_;
    fs::path pictureAssetCacheRoot_;
    fs::path pictureDataCacheRoot_;
    std::vector<std::pair<int, const Json*>> orderedPictureScratch_;
    struct GlyphEntry {
        SDL_Texture* texture = nullptr;
        SDL_Texture* outlineTexture = nullptr;
        int width = 0;
        int height = 0;
        int left = 0;
        int top = 0;
        int advance = 0;
        std::size_t estimatedBytes = 0;
        std::uint64_t lastUsed = 0;
    };
    std::unordered_map<std::string, TextureEntry> textureCache_;
    std::unordered_map<std::string, SDL_Point> imageSizes_;
    // Cache eviction must not invalidate textures already used by this frame.
    std::uint64_t frameTextureUseStart_ = 0;
    bool drawingFrame_ = false;
    std::unordered_map<std::uint64_t, GlyphEntry> glyphCache_;
    std::unordered_map<std::uint64_t, int> glyphAdvanceCache_;
    std::vector<unsigned char> gameFontBytes_, nameEditFontBytes_;
    std::unordered_map<std::string, int> textWidthCache_;
    std::array<SDL_Color, 32> messageTextPalette_{};
    bool messageTextPaletteAttempted_ = false;
    std::string messageTextPalettePath_;
    bool windowSkinPathResolved_ = false;
    std::string windowSkinConfiguredName_;
    fs::path windowSkinAssetRoot_;
    fs::path windowSkinDataRoot_;
    fs::path windowSkinPathCache_;
    SDL_Texture* tonedWindowBackTexture_ = nullptr;
    std::string tonedWindowBackTextureKey_;
    SDL_Texture* lightingMaskTexture_ = nullptr;
    SDL_Texture* lightingGpuMaskTexture_ = nullptr;
    std::array<SDL_Texture*,3> lightingGpuMasks_{};
    std::size_t lightingGpuMaskIndex_ = 0;
    SDL_Texture* lightingGpuRadialTexture_ = nullptr;
    bool lightingGpuEnabled_ = true, lightingGpuFailed_ = false;
    std::uint64_t lightingGpuKey_ = 0;
    bool lightingGpuValid_ = false;
    const MapEvent* lightingEventsBase_ = nullptr;
    std::size_t lightingEventsSize_ = 0;
    int lightingEventsMap_ = -1;
    std::vector<std::size_t> lightingEventIndices_;
    void drawGpuLighting(const Game& game, int ox, int oy);
    void collectLightingSources(const Game& game, int ox, int oy);
    bool drawColoredCpuLighting(const Game& game, int ox, int oy);
    SDL_Texture* lightingColorFallbackTexture_=nullptr;
    std::vector<Uint8> lightingColorFallbackPixels_;
    std::uint64_t lightingColorFallbackKey_=0;
    bool lightingColorFallbackValid_=false;
    void drawCpuLighting(const Game& game, int ox, int oy);
    std::array<SDL_Texture*,3> lightingAlignedMasks_{};
    std::size_t lightingAlignedIndex_ = 0;
    bool lightingViewportComposition_ = true, lightingAlignedValid_ = false;
    std::uint64_t lightingAlignedKey_ = 0;
    std::vector<Uint8> lightingAlignedPixels_;
    bool lightingMaskTextureAttempted_ = false;
    bool lightingMaskFailureReported_ = false;
    SDL_Texture* lightingWorldMaskTexture_ = nullptr;
    int lightingWorldMaskTextureWidth_ = 0;
    int lightingWorldMaskTextureHeight_ = 0;
    bool lightingWorldMaskTextureAttempted_ = false;
    bool lightingWorldMaskFailureReported_ = false;
    struct LightingSource {
        float x = 0.0f;
        float y = 0.0f;
        float radius = 0.0f;
        int eventId = 0;
        bool fire = false;
        SDL_Color color{255,255,255,255};
    };
    std::vector<LightingSource> lightingSources_;
    std::vector<LightingSource> lightingMapSources_;
    std::vector<LightingSource> lightingScreenSources_;
    std::vector<LightingSource> lightingPreviousSources_;
    bool lightingCullSources_ = true;
    std::vector<Uint8> lightingDarkness_;
    std::vector<Uint8> lightingMaskPixels_;
    std::vector<Uint8> lightingMapDarkness_;
    std::vector<Uint8> lightingWorldMaskPixels_;
    std::vector<SDL_Rect> lightingDirtyRects_;
    int lightingMapMaskWidth_ = 0;
    int lightingMapMaskHeight_ = 0;
    std::uint64_t lightingMapCacheKey_ = 0;
    bool lightingMapCacheValid_ = false;
    std::uint64_t lightingWorldMaskCacheKey_ = 0;
    bool lightingWorldMaskCacheValid_ = false;
    std::uint64_t lightingViewportCacheKey_ = 0;
    bool lightingViewportCacheValid_ = false;
    SDL_Texture* visibilityRangeTexture_ = nullptr;
    SDL_Texture* pictureToneTexture_ = nullptr;
    SDL_Texture* pictureToneSource_ = nullptr;
    std::array<int, 3> pictureToneRgb_{};
    int pictureToneWidth_ = 0;
    int pictureToneHeight_ = 0;
    std::array<SDL_Texture*, 3> sceneFilterTargets_{};
    std::string visibilityRangeTextureKey_;
    SDL_Color visibilityRangeFill_{};
    SDL_Texture* screenZoomTexture_ = nullptr;
    bool screenZoomTextureUnavailable_ = false;
    bool imageDecoderReady_ = false;
    bool letterboxedPictureSceneThisFrame_ = false;
    bool nativeMapSceneThisFrame_ = false;
    bool characterIntroBlackTransitionPending_ = false;
    bool firstFrameRendered_ = false;
    double nativeTextScale_ = 1.0;
    std::array<WindowCursorClock, static_cast<std::size_t>(CursorWindow::Count)> cursorClocks_{};
    struct CursorDrawInfo { SDL_Rect rectangle{}, clip{}; Uint8 opacity = 0; bool active = false; std::uint64_t draw = 0; };
    std::array<CursorDrawInfo, static_cast<std::size_t>(CursorWindow::Count)> cursorDraws_{};
    std::uint64_t cursorDrawSerial_ = 0;
    double cursorDeltaSeconds_ = 0;
    int cursorScene_ = -1;
    std::map<int, BattlerSelectionClock> battlerSelectionClocks_;
    SDL_Texture* selectedBattlerTexture(const fs::path& path, const SDL_Rect& area = SDL_Rect{0,0,0,0});
    void drawSpriteFlash(const fs::path& path,const SDL_Rect* source,const SDL_Rect& destination,SDL_Color color,int opacity=255);
    bool queueCursorTexture(const std::string& key);
    Uint8 windowCursorOpacity(CursorWindow window, bool active = true, Uint8 contentsOpacity = 255);
    bool drawWindowCursor(const Game& game, CursorWindow window, SDL_Rect contents,
        SDL_Rect item, bool active = true, double bitmapScale = 1.0, Uint8 contentsOpacity = 255);
    double menuBackgroundScrollX_ = 0.0;
    double menuBackgroundScrollY_ = 0.0;
    std::future<SDL_Surface*> menuSnapshotWork_;
    SDL_Surface* menuSnapshotPixels_ = nullptr;
    SDL_Texture* menuSnapshotTexture_ = nullptr;
    std::size_t menuSnapshotBytes_ = 0;
    int menuSnapshotUploadedRows_ = 0;
    bool menuSnapshotSession_ = false, menuSnapshotCapturePending_ = false;
    enum class PauseLoadPhase { None, FadeOut, Preparing, FadeIn, Ready };
    PauseLoadPhase pauseLoadPhase_ = PauseLoadPhase::None;
    bool menuStreaming_ = false;
    double pauseFadeAlpha_ = 0.0;
    bool pauseAssetsQueued_ = false, pauseInstant_ = false;
    int pauseReadyFrames_ = 0;
    std::set<std::string> pauseAssetPins_;
    void preparePauseAssets(const Game& game);
    bool menuSnapshotNeededThisFrame_ = false;
    static SDL_Surface* blurMenuSnapshot(SDL_Surface* pixels);
    void clearMenuSnapshot();
    void captureMenuSnapshot();
    void pumpMenuSnapshot();
    bool drawPauseMenuScene(const Game& game, double frameTimeSeconds);
    void drawFileScene(const Game& game);
    std::size_t cachedTextureBytes_ = 0;
    std::uint64_t textureUseSequence_ = 0;
    bool damagePopupAssetFailureReported_ = false;
#if TERMINA_HAS_FREETYPE
    FT_Library fontLibrary_ = nullptr;
    FT_Face gameFont_ = nullptr;
    FT_Face nameEditFont_ = nullptr;
#endif
    fs::path gameFontPath_;
    fs::path nameEditFontPath_;
    SDL_Texture* textureFor(const fs::path& path);
    SDL_Texture* collapseTextureFor(const fs::path& path);
    TextureEntry* textureEntryFor(const fs::path& path);
    TextureEntry* textureEntryForKey(const std::string& key);
    TextureEntry* tilesetTextureEntry(const Game& game, std::size_t slot);
    TextureEntry* characterTextureEntry(const Game& game,
                                        const std::string& name);
    const fs::path& characterAssetPath(const Game& game, const std::string& name);
    SDL_Point imageSizeForKey(const std::string& key);
    void prepareTextureAllocation(int width, int height);
    void reserveTextureBytes(std::uint64_t bytes);
    SDL_Texture* createTextureFromSurface(SDL_Surface* surface);
    TextureEntry* pictureTextureEntry(const Game& game,
                                     const std::string& name);
    void trimTextureCache(std::size_t targetBytes);
    static SDL_Surface* animationCellSurface(SDL_Surface* source,int cell,int hue,int multiplyOpacity);
    static std::string animationCellKey(const fs::path& path,int cell,int hue,int multiplyOpacity);
    TextureEntry* animationCellTexture(const fs::path& path,int cell,int hue,int multiplyOpacity,SDL_Surface* decoded=nullptr);
    std::size_t prepareSoulAnimationAssets(const Game& game);
    void loadGameFont(const Game& game);
    bool drawStaticTile(const Game& game, int tileId, const SDL_Rect& destination);
    static int characterShiftY(const std::string& name);
    bool drawAutotileA1(const Game& game, int tileId, const SDL_Rect& destination);
    bool drawCharacter(const Game& game, const std::string& name, int index,
                       int direction, int pattern, int x, int y,
                       int opacity = 255,
                       SDL_Color flashColor = SDL_Color{0, 0, 0, 0});
    void fillRect(int x, int y, int w, int h, SDL_Color color);
    int drawText(const std::string& text, int x, int y, int scale, SDL_Color color,
                 int maxWidth = 780, int fontSizeOverride = 0,
                 bool wrap = true, bool nameEditFont = false);
    int measureTextWidth(const std::string& text, int fontSize);
    void drawWindowText(const std::string& text, SDL_Rect line, int fontSize,
                        SDL_Color color, bool centered = false, bool rightAligned = false);
    void drawTitleScreen(const Game& game);
    bool setNativeSceneViewport(int sceneWidth, int sceneHeight,
                                const char* sceneName);
    bool restoreNativeSceneViewport(const char* sceneName);
    bool drawLetterboxBars(int contentWidth, int contentHeight, double amount = 1.0, bool whiteFade = false);
    void drawMap(const Game& game, double zoomShiftX = 0.0,
                 double zoomShiftY = 0.0);
    void drawMapLayer(const Game& game, const Json& layer, int ox, int oy);
    void drawBattleLayer(const Game& game, const Json& layer);
    void drawPictures(const Game& game);
    void drawCharacterIntroBlackScreen(const Game& game);
    void drawLighting(const Game& game, int ox, int oy);
    void drawVisibilityRange(const Game& game, int playerX, int playerY);
    SDL_Texture* composePictureTone(SDL_Texture* texture, const SDL_Rect& source, const Json& tone);
    struct SceneFilterPass {
        SDL_Texture* previous = nullptr;
        SDL_Texture* capture = nullptr;
        SDL_Rect viewport{}, clip{};
        float scaleX = 1, scaleY = 1;
        bool clipped = false;
    };
    SceneFilterPass beginSceneFilters(std::size_t slot, int width, int height);
    void endSceneFilters(SceneFilterPass pass, const std::vector<const Json*>& filters, int width, int height);
    SDL_Texture* sceneFilterTarget(std::size_t slot, int width, int height);
    void drawHorrorEffects(const Game& game);
    void drawAnimations(const Game& game, bool battle, int ox = 0, int oy = 0);
    void drawBattleDamagePopups(const Game& game);
    void drawBattleStateIcon(const Game& game, bool enemy, int id, int x, int y);
    void drawAnimationScreenFlashes(const Game& game, bool battle);
    void drawScreenTone(const Game& game);
    void drawScreenOverlays(const Game& game);
    void drawHud(const Game& game);
    void drawScrollingCredits(const Game& game);
    void drawMenuBackground(const Game& game, double frameTimeSeconds);
    void drawMenu(const Game& game, double frameTimeSeconds);
    void drawPauseSubmenu(const Game& game);
    void drawCachedMenuGauge(const Game& game, int x, int y, int width, double rate,
        std::size_t color1, std::size_t color2, const std::string& shape);
    bool drawCachedTextRun(const std::string& text, int x, int y, int scale,
        SDL_Color color, int maxWidth, int fontSize, bool nameEditFont);
    void drawBattle(const Game& game);
    void drawPanel(int x, int y, int w, int h, SDL_Color color);
    fs::path windowSkinPath(const Game& game);
    void loadMessagePalette(const Game& game);
    SDL_Texture* tonedWindowBackTexture(const Game& game,
                                        const fs::path& skinPath);
    bool drawWindowSkinPanel(const Game& game, int x, int y, int w, int h);
    bool drawWindowSkinSelection(const Game& game, int x, int y, int w,
                                      int h, Uint8 opacity, double bitmapScale = 1.0);
    SDL_Texture* messageDimmerTexture(int height);
    bool drawWindowSkinArrow(const Game& game, int centerX, int centerY,
                             bool down);
    bool drawWindowSkinPauseSign(const Game& game, int centerX, int bottomY);
    void drawMessageWindow(const Game& game, int x, int y, int w, int h);
    void drawMessageDimmer(int x, int y, int w, int h);
    int drawMessageText(const Game& game, const std::string& text, int x, int y,
                        int maxWidth, int maxHeight, SDL_Color color,
                        int baseFontSize = 24, int lineSpacing = 36,
                        bool measureOnly = false, double uiScale = 1.0,
                        int* measuredWidth = nullptr);
};
} // namespace termina
