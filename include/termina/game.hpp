#pragma once
#include "termina/common.hpp"
#include <array>
#include <cmath>
#include <unordered_set>

namespace termina {

struct MapEvent {
    struct MovementSettings {
        int pageIndex = -2, moveType = 0, frequency = 3;
        bool walk = false, step = false;
        std::optional<double> routeSpeed;
    } movementSettings;
    Json data;
    bool spawned = false;
    bool active = true;
    bool ritualCircleInteraction = false;
    bool saveLocationTagChecked = false;
    bool saveLocationEnabled = false;
    int runtimeId = 0;
    int activePageIndex = -1;
    Json forcedRoute;
    std::size_t routeIndex = 0;
    std::size_t originalRouteIndex = 0;
    double routeWaitSeconds = 0.0;
    double moveAccumulator = 0.0;
    double motionFromX = 0.0, motionFromY = 0.0;
    double motionElapsed = 0.0, motionDuration = 0.0;
    double animationCount = 0.0, stopCount = 0.0;
    int originalPattern = 1;
    int originalPageDirection = 2;
    int animationPattern = 1;
    bool forcedRouteActive = false;
    int chaseRange = 0;
    int fleeRange = 0;
    double moveSpeed = 3.0;
    double chaseSpeed = 3.0;
    double fleeSpeed = 3.0;
    double defaultSpeed = 3.0;
    int sightLock = 300;
    double chaseStaggerFrames = 0.0;
    double sightLockRemainingSeconds = 0.0;
    double alertTimerSeconds = 0.0;
    int alertCooldown = 0;
    int alertCommonEvent = 0;
    int alertBalloon = 1;
    std::string alertSound;
    int alertSoundVolume = 100;
    int alertSoundPitch = 100;
    int alertSoundPan = 0;
    int returnWait = 180;
    double returnRemainingSeconds = 0.0;
    int startX = 0;
    int startY = 0;
    int startDirection = 2;
    int initialX = 0;
    int initialY = 0;
    int initialDirection = 2;
    bool seePlayer = true;
    bool returnAfter = true;
    bool chasing = false;
    bool fleeing = false;
    bool returning = false;
    bool alerted = false;
    int direction = 2;
    int diagonalDirection = 0, diagonalEnabled = -1;
    int id() const { return runtimeId != 0 ? runtimeId : jInt(data, "id"); }
    int x() const { return jInt(data, "x"); }
    int y() const { return jInt(data, "y"); }
    void setPosition(int newX, int newY) {
        data["x"] = newX;
        data["y"] = newY;
        motionFromX = newX;
        motionFromY = newY;
        motionElapsed = 0.0;
        motionDuration = 0.0;
    }
    bool isMoving() const { return motionDuration > 0.0 && motionElapsed < motionDuration; }
    double renderX() const {
        if (!isMoving()) return static_cast<double>(x());
        const double progress = std::clamp(motionElapsed / motionDuration, 0.0, 1.0);
        return motionFromX + (static_cast<double>(x()) - motionFromX) * progress;
    }
    double renderY() const {
        if (!isMoving()) return static_cast<double>(y());
        const double progress = std::clamp(motionElapsed / motionDuration, 0.0, 1.0);
        return motionFromY + (static_cast<double>(y()) - motionFromY) * progress;
    }
    int renderedPattern() const { return animationPattern < 3 ? animationPattern : 1; }
};

struct MapData {
    int id = 0;
    int width = 0;
    int height = 0;
    int tilesetId = 0;
    int scrollType = 0;
    bool loopX() const { return width>0 && (scrollType==2 || scrollType==3); }
    bool loopY() const { return height>0 && (scrollType==1 || scrollType==3); }
    int roundX(int x) const { return loopX()?(x%width+width)%width:x; }
    int roundY(int y) const { return loopY()?(y%height+height)%height:y; }
    double deltaX(double a,double b) const {
        double d=a-b;
        if(loopX()) { d=std::fmod(d,width);if(d>width/2.0)d-=width;else if(d<-width/2.0)d+=width; }
        return d;
    }
    double deltaY(double a,double b) const {
        double d=a-b;
        if(loopY()) { d=std::fmod(d,height);if(d>height/2.0)d-=height;else if(d<-height/2.0)d+=height; }
        return d;
    }
    double nearX(double x,double reference) const { return loopX()?reference+deltaX(x,reference):x; }
    double nearY(double y,double reference) const { return loopY()?reference+deltaY(y,reference):y; }
    bool terraxLightingAuthored = false;
    double nameShowFrames = 150.0, nameOpacity = 0.0;
    Json raw;
    std::vector<std::int32_t> tiles;
    std::vector<MapEvent> runtimeEvents;
    std::vector<int> tilesetFlags;
    int tile(int x, int y, int z) const;
    void initializeRitualCircleInteractions();
    bool valid(int x, int y) const { return x >= 0 && y >= 0 && x < width && y < height; }
};

enum class MessageBackground { Window, Dim, Transparent };

struct Dialogue {
    bool visible = false;
    bool choicesVisible = false;
    bool choiceWithMessage = false;
    MessageBackground background = MessageBackground::Window;
    int messagePosition = 2; // MV Show Text: top, middle, bottom.
    MessageBackground choiceBackground = MessageBackground::Window;
    std::vector<std::string> lines;
    bool scrollMode=false,scrollNoFast=false;
    int scrollSpeed=2,scrollLineHeight=36;
    double scrollOffset=-624.0;
    std::string speakerName;
    int speakerNamePosition = 1;
    std::vector<std::string> choices;
    std::vector<bool> choiceEnabled;
    int selectedChoice = 0;
    int choiceScrollOffset = 0;
    int choicePosition = 1;
    int cancelChoice = -1;
    int indent = -1;
    std::uint64_t ownerRunner = 0;
    bool inputMode = false;
    bool numericInput = false;
    int inputMaxLength = 0;
    int inputVariableId = 0;
    int inputActorId = 0;
    std::string inputText;
};

struct ActorRuntime {
    int id = 0;
    int hp = 1, mp = 0, tp = 0;
    int level = 1, exp = 0, classId = 0;
    int maxHpOverride = -1, maxMpOverride = -1;
    std::array<int, 8> paramPlus{};
    std::array<int, 8> equips{};
    std::set<int> states;
    std::set<int> skills;
    std::map<int, int> stateTurns;
    std::set<int> freeStateTurns;
    std::array<int, 8> buffs{};
    std::array<int, 8> buffTurns{};
    std::string name, nickname, profile;
    std::string characterName, faceName, battlerName;
    int characterIndex = 0, faceIndex = 0;
};

enum class MenuPage { Closed, Root, Inventory, Party, Skills, Equip, Craft, Options, ConfirmTitle, Save, Load };

struct SavefileInfo {
    bool exists = false, valid = false;
    fs::path path;
    std::string title, playtime;
    std::vector<std::pair<std::string, int>> faces;
    std::array<std::string, 4> lines{};
    std::int64_t timestamp = 0;
};
struct FileSceneState {
    int index = 0, topRow = 0, heldDirection = 0;
    double repeatFrames = 0.0;
    bool fromTitle = false;
    MenuPage returnPage = MenuPage::Closed;
    int returnSelection = 0, returnStage = 0;
    std::string error;
};

enum class DebugRow { Save, Map, X, Y, Teleport, Day, Time, ApplyClock, Combat, Overdraw, Resume, Count };
struct DebugMenuState {
    bool open = false, releaseInput = false, saveRequested = false;
    bool combatDisabled = false, overdraw = false;
    int selection = 0, targetMap = 1, targetX = 0, targetY = 0;
    int day = 1, time = 0, numberStep = 1;
    int heldDirection = 0;
    double repeatFrames = 0;
    std::string status;
};
enum class InventoryKind { Items, KeyItems, Weapons, Armors };

struct InventoryEntry {
    int id = 0;
    int count = 0;
    int iconIndex = 0;
    std::string name;
    std::string description;
};

struct MenuItemCategory {
    std::string name;
    std::string tag;
    InventoryKind kind = InventoryKind::Items;
};

struct SynthesisIngredient {
    InventoryKind kind = InventoryKind::Items;
    int id = 0;
    int quantity = 1;
    std::string name;
};

struct SynthesisEntry {
    InventoryKind kind = InventoryKind::Items;
    int id = 0;
    int iconIndex = 0;
    int owned = 0;
    int goldCost = 0;
    bool craftable = false;
    bool craftedBefore = false;
    bool hasCustomEffect = false;
    std::string name;
    std::string maskName;
    std::string description;
    std::string soundName;
    int soundVolume = 70;
    int soundPitch = 90;
    int soundPan = 0;
    std::vector<SynthesisIngredient> ingredients;
};

struct SkillEntry {
    int id = 0;
    int mpCost = 0;
    int tpCost = 0;
    int iconIndex = 0;
    std::string name;
    std::string description;
};

enum class BattleMenuMode { ActorCommand, Skill, Item, Target, Result, Equip };
enum class BattleActorMotion { Walk=0, Wait=1, Guard=3, Dying=14, Abnormal=15, Sleep=16, Dead=17 };
inline constexpr std::array<BattleActorMotion,7> kBattleActorMotions{
    BattleActorMotion::Walk,BattleActorMotion::Wait,BattleActorMotion::Guard,
    BattleActorMotion::Dying,BattleActorMotion::Abnormal,BattleActorMotion::Sleep,BattleActorMotion::Dead};

struct BattleEnemy {
    static constexpr double kCollapseDurationFrames = 32.0;

    int enemyId = 0;
    int hp = 1;
    int mp = 0;
    int maxHp = 1;
    int maxMp = 0;
    int bp = 0;
    int x = 0;
    int y = 0;
    bool hidden = false;
    bool escaped = false;
    bool usedBpThisTurn = false;
    bool collapseStarted = false;
    int collapseType = 0;
    double collapseFramesRemaining = 0.0;
    std::set<int> states;
    std::map<int, int> stateTurns;
    std::set<int> freeStateTurns;
    std::array<int, 8> buffs{};
    std::array<int, 8> buffTurns{};
};

struct BattleAction {
    int actorId = 0;
    int subjectIndex = 0;
    int skillId = 0;
    int itemId = 0;
    int targetIndex = 0;
    int boostPoints = 0;
    double speed = 0.0;
    bool item = false;
    bool enemy = false;
    bool guard = false;
    bool escape = false;
    bool equipment = false;
};

struct BattleDamagePopup {
    int value = 0;
    int targetIndex = 0;
    double elapsedFrames = 0.0;
    bool enemyTarget = false;
    bool mpDamage = false;
    bool missed = false;
    bool critical = false;
};

struct BattleActionPlayback {
    BattleAction action;
    std::vector<int> targets;
    int boostPoints = 0;
    bool enemyTargets = false;
    std::vector<std::pair<int, bool>> animations;
    bool animationsStarted = false;
    bool effectsApplied = false;
    int repeatsRemaining = 1;
    bool waitBeforeEffects = true;
    int initialWait = 0;
};

struct BattleLogLine {
    std::string text;
    bool centered = false;
    bool simple = false;
    int icon = 0;
};

enum class BattleLogOperation { Add, Wait, Clear, PushBase, PopBase, WaitForNewLine };
struct BattleLogCommand {
    BattleLogOperation operation = BattleLogOperation::Add;
    BattleLogLine line;
};

struct BattleTextOptions {
    bool fullAction = true;
    bool states = true, buffs = true, failure = true, critical = true;
    bool miss = true, evasion = true, hp = true, mp = true, tp = true;
};

struct BattleTextResult {
    bool physical = false, missed = false, evaded = false, critical = false;
    bool hpAffected = false, drain = false, success = false;
    int hpDamage = 0, mpDamage = 0, tpDamage = 0;
    std::vector<int> addedStates, removedStates, addedBuffs, addedDebuffs, removedBuffs;
};

struct BattleState {
    struct StateIconVisual { double frames = 0.0; std::size_t index = 0; int icon = 0; };
    std::map<int, StateIconVisual> stateIconVisuals;
    struct ActorVisual { std::string name; int motion = -1; double frames = 0.0; };
    std::map<int, ActorVisual> actorVisuals;
    bool active = false;
    bool finishing = false;
    int troopId = 0;
    int turn = 0;
    bool extraTurn = false;
    std::set<int> extraTurnActors;
    int result = -1;
    int pendingResult = -1;
    bool pendingTitleReturn = false;
    bool canEscape = false;
    bool canLose = false;
    bool escapeFailed = false;
    bool waitingForBattleStartEvent = false;
    bool waitingForTurnEvent = false;
    bool waitingForTurnEndEvent = false;
    bool waitingForMomentEvent = false;
    bool turnActionsResolved = false;
    bool turnActionsPrepared = false;
    std::uint64_t runnerSerial = 0;
    std::size_t actorIndex = 0;
    std::size_t nextTurnAction = 0;
    int selection = 0;
    int targetIndex = 0;
    int pendingSkillId = 0;
    int pendingItemId = 0;
    int pendingBoostPoints = 0;
    bool pendingItem = false;
    BattleMenuMode mode = BattleMenuMode::ActorCommand;
    BattleMenuMode targetMenuMode = BattleMenuMode::ActorCommand;
    int targetMenuSelection = 0;
    int listTopRow = 0;
    int targetMenuTopRow = 0;
    int equipStage = 1;
    int equipSlot = 0;
    bool equipChanged = false;
    std::vector<BattleEnemy> enemies;
    std::vector<BattleDamagePopup> damagePopups;
    std::vector<int> actorBoostPoints;
    std::vector<int> actorBoostUse;
    std::vector<bool> actorUsedBpThisTurn;
    std::vector<BattleAction> actions;
    std::vector<BattleAction> turnActions;
    std::optional<BattleActionPlayback> actionPlayback;
    double elapsedFrames = 0.0;
    std::set<std::string> triggeredTroopPages;
    std::vector<std::string> log;
    // Window_BattleLog is separate from diagnostics and YEP_GabWindow.
    std::vector<BattleLogLine> textLines;
    std::vector<BattleLogCommand> textCommands;
    std::vector<std::size_t> textBases;
    double textFrameRemainder = 0.0;
    int textWaitFrames = 0;
    bool actionFinishing = false;
    bool forcedAction = false;
    std::vector<int> actionCommonEvents;
    // YEP_GabWindow text comes from event commands, never the troop's editor name.
    std::string gabText;
    std::vector<std::string> gabQueue;
    double gabFramesRemaining = 0.0;
    double gabOpacity = 0.0;
    bool gabCurrentValid = false;
};

struct AnimationPlayback {
    std::uint64_t serial = 0;
    int animationId = 0;
    int mapId = 0;
    int targetIndex = -1;
    double x = 0.0;
    double y = 0.0;
    double elapsedFrames = 0.0;
    double delayFrames = 0.0;
    int lastProcessedFrame = -1;
    bool battle = false;
    bool enemyTarget = false;
    bool mirror = false;
};

struct PartyMemberStatus {
    int id = 0;
    int level = 1;
    int hunger = 0;
    double hungerRate = 0.0;
    int hp = 1;
    int maxHp = 1;
    int mp = 0;
    int maxMp = 0;
    std::string name;
    std::string faceName;
    int faceIndex = 0;
    std::string nickname;
    std::vector<int> stateIcons;
};

struct EventFrame {
    Json list;
    std::size_t pc = 0;
    int commonEventId = 0;
    // MV keeps a separate selected branch at each nesting depth. A vendor's
    // confirmation/submenu must not replace the enclosing trade selection.
    std::map<int, int> choiceBranches;
    std::vector<std::size_t> conditionalFalseTargets;
    std::vector<std::size_t> conditionalElseTargets;

    EventFrame() = default;
    EventFrame(Json commandList, std::size_t commandPc = 0, int eventId = 0);
    void rebuildControlFlow();
};
struct EventRunner {
    std::uint64_t serial = 0;
    int mapId = 0;
    int eventId = 0;
    std::string selfSwitchKey;
    int trigger = 0;
    int commonEventId = 0;
    bool parallel = false;
    bool autorun = false;
    bool active = true;
    int pageIndex = -1;
    int battleTroopPageIndex = -1;
    bool waitingForTransfer = false;
    bool waitingForBattle = false;
    std::uint64_t waitingForVideo = 0;
    bool waitingForAnimation = false;
    bool waitingForMoveRoute = false;
    bool battleTroopEvent = false;
    std::string pendingGabText;
    bool waitingForGab = false;
    bool waitingForForcedAction = false;
    std::uint64_t forcedActionSerial = 0;
    int battleResult = -1;
    int moveRouteEventId = 0;
    std::uint64_t animationSerial = 0;
    double waitSeconds = 0.0;
    std::vector<EventFrame> stack;
};

class Game {
public:
    explicit Game(fs::path root, fs::path assetRoot = {});
    void initialize();
    void update(double dt, int moveX, int moveY, bool action, bool accept, int choiceDelta,
                bool shiftPressed = false, bool menuToggle = false, bool cancelPressed = false,
                bool fadeTitleNewGame = false);

    bool titleScreenActive() const { return titleScreenActive_; }
    bool titleNewGameTransitionPending() const { return titleNewGameTransitionPending_; }
    bool titleNewGameTransitionBlack() const {
        return titleNewGameTransitionPending_ && titleNewGameFadeComplete_;
    }
    void startDemo(bool battle);
    void startSkillTest(int index);
    void activateEnGarde();
    bool testsMenuActive() const { return testsMenuActive_; }
    bool debugToolsEnabled() const;
    void startEndingATest();
    void startVideoTest();
    bool videoTestActive() const {return videoTest_;}
    bool videoActive() const {return videoActive_;}
    const std::string& videoName() const {return videoName_;}
    std::uint64_t videoSerial() const {return videoSerial_;}
    void finishVideo(std::uint64_t serial,const std::string& error = {});
    bool endingATestActive() const { return endingATest_; }
    // Disposable diagnostic scene using the original map/events and day flags.
    void startSceneProbe(int mapId, int x, int y, bool hidePlayer = false,
                         const std::vector<int>& switchesOn = {},
                         const std::vector<int>& lightsOn = {});
    void setEffectsProfilePhase(int phase);
    void startAuthoredFilterProfile(int phase);
    std::array<int, 3> startSprintProfile(int mapId, bool lighting, bool footsteps, bool authoredFilters = false);
    void repeatAuthoredFilterPulse(bool allowMovement = false);
    // Disposable Map005 fixture that spawns a corpse before drawing the sigil.
    void startRitualCorpseSceneProbe();
    bool demoActive() const { return demoActive_; }
    // HIME_PreTitleEvents: run the configured pre-title map once before the
    // title screen. Returns false when the plugin is disabled or the map is absent.
    bool startPreTitle();
    bool preTitleActive() const { return preTitleActive_; }
    bool gameOverScreenActive() const { return gameOverActive_; }
    double titleReturnFadeAlpha() const { return std::clamp(titleReturnFadeFrames_/48.0,0.0,1.0); }
    double gameOverFadeAlpha() const {
        const double t=std::clamp(gameOverFrames_/48.0,0.0,1.0);
        return gameOverReturning_?t:1.0-t;
    }
    bool dayTitleActive() const {
        return !battle_.active && (map_.id == 129 ||
            jInt(objectValue(pluginState_,"dayTitle"),"mapId",-1)==map_.id);
    }
    double dayTitleBarAmount() const {
        const auto& title = objectValue(pluginState_, "dayTitle");
        const double t = std::clamp(jDouble(title, "frames") / 24.0, 0.0, 1.0);
        const double remaining = 1.0-t;
        return jBool(title, "leaving") ? 1.0 - t*t*t : 1.0 - remaining*remaining*remaining;
    }
    double dayTitlePillarOpacity() const {
        if(videoActive())return 1.0;
        double opacity=0;
        for(const auto& entry:screenPictures().items())
            if(jString(entry.value(),"name").rfind("day_",0)==0)
                opacity=std::max(opacity,jDouble(entry.value(),"opacity",255)/255.0);
        return std::clamp(opacity,0.0,1.0);
    }
    int dayTitleDay() const { return switchValue(1506)?3:switchValue(1505)?2:1; }
    int titleSelection() const { return titleSelection_; }
    bool titleContinueAvailable() const;
    bool fileSceneActive() const { return menuPage_ == MenuPage::Save || menuPage_ == MenuPage::Load; }
    const FileSceneState& fileScene() const { return fileScene_; }
    int maxSavefiles() const { return maxSavefiles_; }
    bool simpleSavefileLayout() const { return simpleSavefileLayout_; }
    const std::vector<SavefileInfo>& savefiles() const { return savefiles_; }
    const std::array<int,4>& savefileLineIcons() const { return savefileLineIcons_; }
    const std::string& savefileBackground() const { return savefileBackground_; }
    const fs::path& saveDirectory() const { return saveDirectory_; }
    void setSaveDirectory(fs::path directory);
    int framerateCap() const { return framerateCap_; }
    void setFramerateCap(int cap);
    bool openSaveScene(bool eventOrDebug = false);
    bool openLoadScene();
    void moveFilePage(int delta);
    void captureSaveAudioState(const Json& state);
    const MapData& map() const { return map_; }
    bool eventLightEnabled(const MapEvent& event) const;
    const Json& screenPictures() const {
        return objectValue(pluginState_, battle_.active ? "battlePictures" : "pictures");
    }
    Json& screenPictures() {
        return ensureObject(pluginState_, battle_.active ? "battlePictures" : "pictures");
    }
    MapData& map() { return map_; }
    const Json* selectedPage(const MapEvent& event) const {
        // Every condition-changing command marks its dependent events dirty.
        // Queries between refreshes can reuse the selected page until then.
        if (!eventPageConditionsDirty_ && dirtyEventPageIds_.count(event.id()) == 0 && event.activePageIndex >= 0)
            return cachedSelectedPage(event);
        return activePage(event);
    }
    const Json* cachedSelectedPage(const MapEvent& event) const {
        const Json& pages = objectValue(event.data, "pages");
        if (!pages.is_array() || event.activePageIndex < 0 ||
            static_cast<std::size_t>(event.activePageIndex) >= pages.size())
            return nullptr;
        return &pages[static_cast<std::size_t>(event.activePageIndex)];
    }
    const Dialogue& dialogue() const { return dialogue_; }
    int playerX() const { return playerX_; }
    int playerY() const { return playerY_; }
    bool playerThrough() const { return playerThrough_; }
    int playerDirection() const { return playerDirection_; }
    int playerDiagonalDirection() const { return playerDiagonalDirection_; }
    int playerPattern() const { return playerPattern_ < 3 ? playerPattern_ : 1; }
    bool playerSprinting() const {
        return sprintMovementActive_ ||
            (playerSprintAnimationActive_ && playerPattern() != 1);
    }
    double sprintStamina() const { return sprintStamina_; }
    static constexpr int sprintMeterFrameCount() { return static_cast<int>(kSprintStaminaMaximum); }
    bool sprintRecovering() const { return recovering_; }
    double playerRenderX() const;
    double playerRenderY() const;
    double terraxPlayerLightRadius() const { return terraxPlayerLightRadius_; }
    std::size_t partyFollowerCount() const {
        return partyActorIds_.size() > 1 ? partyActorIds_.size() - 1 : 0;
    }
    int partyFollowerActorId(std::size_t index) const;
    std::pair<double, double> partyFollowerPosition(std::size_t index) const;
    int partyFollowerDirection(std::size_t index) const;
    int mapId() const { return map_.id; }
    int variableValue(int id) const;
    std::string actorName(int id) const;
    std::string actorBattlerName(int id) const;
    std::string partyMemberName(int index) const;
    std::string currencyUnit() const { return jString(system_, "currencyUnit"); }
    int tileSize() const { return 48; }
    double mapDisplayOffsetX() const { return mapDisplayOffsetX_; }
    double mapDisplayOffsetY() const { return mapDisplayOffsetY_; }
    const Json& database(const std::string& name) const;
    const Json& system() const { return system_; }
    const std::string& gabText() const { return battle_.active ? battle_.gabText : gabText_; }
    std::vector<BattleLogLine> battleActionText(const BattleAction& action) const;
    const Json& pluginState() const { return pluginState_; }
    const Json& ultraMode7Parameters() const { return ultraMode7Parameters_; }
    double screenZoom() const { return zoom_; }
    double screenZoomPivotX() const { return zoomPivotX_; }
    double screenZoomPivotY() const { return zoomPivotY_; }
    bool visibilityRangePluginEnabled() const {
        return visibilityRangePluginEnabled_;
    }
    int visibilityRangeZoomVariable() const {
        return visibilityRangeZoomVariable_;
    }
    int visibilityRangeOpacityVariable() const {
        return visibilityRangeOpacityVariable_;
    }
    bool dashingEnabled() const { return dashingEnabled_; }
    bool diagonalMovementEnabled() const { return diagonalMovementEnabled_; }
    bool diagonalPathfindingEnabled() const { return diagonalMovementPluginEnabled_; }
    bool diagonalCornerPassability() const { return diagonalCornerPassability_; }
    bool diagonalTriggerEnabled() const { return diagonalTriggerEnabled_; }
    bool gabVisible() const { return battle_.active ? battle_.gabOpacity > 0.0 : gabVisible_; }
    double gabOpacity() const { return battle_.active ? battle_.gabOpacity : mapGabOpacity_; }
    int gabMapY() const { return gabMapY_; }
    int gabFontSize() const { return gabFontSize_; }
    int gabBattleY() const { return gabBattleY_; }
    const std::vector<std::string>& diagnostics() const { return diagnostics_; }
    const fs::path& root() const { return root_; }
    const fs::path& assetRoot() const { return assetRoot_; }
    bool isTilePassable(int x, int y, int direction) const;
    bool isLadderTile(int x, int y) const;
    bool hasImageAssets() const;
    fs::path resolveAsset(const std::string& category, const std::string& name) const;
    fs::path tilesetAssetPath(std::size_t slot) const;
    std::string playerCharacterName() const;
    int playerCharacterIndex() const;
    std::optional<std::pair<std::string, int>> playerSprintCharacter() const;
    static std::optional<std::pair<std::string, int>> actorSprintCharacter(int id, const std::string& image);
    std::string actorFaceName(int id) const;
    std::string actorCharacterName(int id) const;
    int actorCharacterIndex(int id) const;
    bool followersVisible() const {
        return jBool(pluginState_, "followersVisible",
                     jBool(system_, "optFollowers", true));
    }
    MenuPage menuPage() const { return menuPage_; }
    int menuSelection() const { return menuSelection_; }
    int menuCategoryIndex() const { return menuCategoryIndex_; }
    int menuListSelection() const { return menuListSelection_; }
    int menuEquipSlot() const { return menuEquipSlot_; }
    int menuQuantity() const { return menuQuantity_; }
    MenuPage menuReturnPage() const { return menuReturnPage_; }
    int menuReturnSelection() const { return menuReturnSelection_; }
    int menuPendingSkill() const { return menuPendingSkillId_; }
    bool menuTargetsAll() const;
    int menuSynthesisMaximum(const SynthesisEntry& entry) const;
    int menuSourceActorIndex() const { return menuPage_ == MenuPage::Party && menuStage_ == 1 && menuReturnPage_ == MenuPage::Skills ? menuPendingActorIndex_ : menuActorIndex_; }
    const std::vector<MenuItemCategory>& menuCategories() const { return menuCategories_; }
    std::vector<InventoryEntry> menuInventoryEntries() const;
    std::vector<InventoryEntry> menuInventoryEntriesForCategory(int categoryIndex) const;
    bool bookReadingActive() const;
    std::vector<SkillEntry> menuSkillEntries(int actorId) const;
    std::vector<int> menuEquipSlots(int actorId) const;
    std::vector<InventoryEntry> menuEquipmentEntries(int actorId, int slot) const;
    const Json& menuSelectedItem() const;
    const Json& menuEquippedItem(int actorId, int slot) const { return actorEquipData(actorId, slot); }
    // Read-only MV condition evaluation for battle dependency planning.
    bool battleAssetConditionHolds(const Json& parameters) const { return evaluateCondition(parameters,0,map_.id); }
    int menuActorParameter(int actorId, int paramId) const { return actorParam(actorId, paramId); }
    int menuEquipmentPreview(int actorId, int slot, int itemId, int paramId) const;
    bool menuItemUsable(const Json& item) const;
    bool menuItemDiscardable(const Json& item) const;
    const std::vector<Json>& menuOptionCategories() const { return menuOptionCategories_; }
    std::vector<Json> menuOptions() const;
    int menuOptionCategory() const { return menuOptionCategory_; }
    int menuFontSize() const { return menuFontSize_; }
    int menuOptionStatusWidth() const { return menuOptionStatusWidth_; }
    const std::string& menuOptionAllText() const { return menuOptionAllText_; }
    const std::string& menuOptionExitText() const { return menuOptionExitText_; }
    const std::string& menuOptionAllHelp() const { return menuOptionAllHelp_; }
    const std::string& menuOptionExitHelp() const { return menuOptionExitHelp_; }
    std::string menuOptionValue(const Json& option) const;
    InventoryKind inventoryKind() const { return inventoryKind_; }
    std::vector<InventoryEntry> inventoryEntries(InventoryKind kind) const;
    std::vector<SynthesisEntry> synthesisEntries(InventoryKind kind) const;
    bool synthesizeMenuItem(InventoryKind kind, int itemId);
    bool itemSynthesisEnabled() const { return itemSynthesisEnabled_; }
    bool synthesisMaskUnknown() const { return synthesisMaskUnknown_; }
    const std::string& synthesisMaskHelpText() const { return synthesisMaskHelpText_; }
    int menuBustActorCount() const { return menuBustActorCount_; }
    int menuCommandWindowWidth() const { return menuCommandWindowWidth_; }
    int menuCommandColumns() const { return menuCommandColumns_; }
    bool menuCommandOnRight() const { return menuCommandOnRight_; }
    bool menuActorWindowHidden() const { return menuActorWindowHidden_; }
    bool menuGoldWindowHidden() const { return menuGoldWindowHidden_; }
    int menuBustY() const { return menuBustY_; }
    int menuBustHeight() const { return menuBustHeight_; }
    bool menuBustBarsEnabled() const { return menuBustBarsEnabled_; }
    int menuBustBarsLine() const { return menuBustBarsLine_; }
    int menuBustExpLine() const { return menuBustExpLine_; }
    int menuBustNameLine() const { return menuBustNameLine_; }
    int menuBustNicknameLine() const { return menuBustNicknameLine_; }
    int menuBustStateLine() const { return menuBustStateLine_; }
    bool menuExpGaugeEnabled() const { return menuExpGaugeEnabled_; }
    int menuExpGaugeOffsetX() const { return menuExpGaugeOffsetX_; }
    int menuExpGaugeOffsetY() const { return menuExpGaugeOffsetY_; }
    const std::string& menuExpGaugeShape() const { return menuExpGaugeShape_; }
    int menuGaugeHeight() const { return menuGaugeHeight_; }
    int menuGaugeFontSize() const { return menuGaugeFontSize_; }
    const std::string& menuGaugeOutlineColor() const {
        return menuGaugeOutlineColor_;
    }
    const std::string& menuHpGaugeShape() const { return menuHpGaugeShape_; }
    const std::string& menuMpGaugeShape() const { return menuMpGaugeShape_; }
    const std::string& menuBackgroundName() const {
        return menuBackgroundName_;
    }
    bool menuBackgroundScalesToViewport() const {
        return menuBackgroundScalesToViewport_;
    }
    double menuBackgroundScale() const { return menuBackgroundScale_; }
    double menuBackgroundScrollX() const {
        return menuBackgroundScrollX_;
    }
    double menuBackgroundScrollY() const {
        return menuBackgroundScrollY_;
    }
    int menuCommandIcon(const std::string& command) const {
        const auto it = menuCommandIcons_.find(command);
        if (it != menuCommandIcons_.end()) return it->second;
        if (command == stringAt(objectValue(objectValue(system_, "terms"), "commands"), 6)) {
            const auto equipment = menuCommandIcons_.find("quip");
            if (equipment != menuCommandIcons_.end()) return equipment->second;
        }
        return 0;
    }
    const Json& titleCommandLayout() const { return titleCommandLayout_; }
    std::array<int, 5> optionVolumes() const;
    void adjustOptionVolume(std::size_t index, int delta);
    std::vector<SkillEntry> skillEntries(int actorId) const;
    std::string battlebackName(int layer) const;
    int battleActorPattern(int actorId) const;
    bool canUseBattleAction(int actorId, const Json& data, bool item = false) const;
    int battleSkillMpCost(int actorId, const Json& skill) const;
    std::vector<PartyMemberStatus> partyStatus() const;
    int menuActorIndex() const { return menuActorIndex_; }
    int menuStage() const { return menuStage_; }
    const BattleState& battleState() const { return battle_; }
    int battleActorMotionIndex(int actorId) const;
    int actorBattleAttackSkill(int actorId) const { return battleAttackSkill(actorId); }
    int defaultEnemyAttackAnimation() const { return enemyAttackAnimationId_; }
    const std::vector<AnimationPlayback>& activeAnimations() const {
        return animations_;
    }
    bool animationTargetHidden(bool battle, bool enemyTarget,
                               int targetIndex) const;
    bool battleFrontActorSpritesEnabled() const { return battleFrontActorSpritesEnabled_; }
    bool battleVisualEnemySelectEnabled() const {
        return battleVisualEnemySelectEnabled_;
    }
    bool battleSelectHelpWindowEnabled() const {
        return battleSelectHelpWindowEnabled_;
    }
    bool battleEnemySelectBoxEnabled() const {
        return battleEnemySelectBoxEnabled_;
    }
    double battleActorAnchorX() const { return battleActorAnchorX_; }
    double battleActorAnchorY() const { return battleActorAnchorY_; }
    std::vector<int> battleStateIcons(bool enemy, int id) const;
    int battleStateIcon(bool enemy, int id) const;
    bool battleSpriteStateIconsEnabled(bool enemy) const {
        return enemy ? battleEnemySpriteStateIcons_ : battleActorSpriteStateIcons_;
    }
    int battleDamagePopupDurationFrames() const {
        return battleDamagePopupDurationFrames_;
    }
    double battleDamagePopupOverlapRate() const {
        return battleDamagePopupOverlapRate_;
    }
    bool battleDamagePopupNewestBottom() const {
        return battleDamagePopupNewestBottom_;
    }
    bool battleTargetsEnemies() const;
    std::vector<int> battleTargetIndices() const;
    bool battleBoostIconsVisible() const { return battleBoostIconsVisible_; }
    bool battleBoostSmallIcons() const { return battleBoostSmallIcons_; }
    int battleBoostFilledIcon() const { return battleBoostFilledIcon_; }
    int battleBoostEmptyIcon() const { return battleBoostEmptyIcon_; }
    double battleBoostIconSize() const { return battleBoostIconSize_; }
    const std::string& battleBoostCommand() const { return battleBoostCommand_; }
    int gold() const { return gold_; }
    const std::vector<int>& partyActorIds() const { return partyActorIds_; }
    std::string battleEnemyDisplayName(int enemyIndex) const {return battleBattlerName(true,enemyIndex);}
    std::vector<AudioCue> takeAudioCues();
    void addDiagnostic(const std::string& s);
    void appendInputText(const std::string& text);
    const DebugMenuState& debugMenu() const { return debug_; }
    void toggleDebugMenu();
    bool takeDebugSaveRequest();
    void saveDebugGame();
    void replaceInputText(const std::string& text);
    void backspaceInputText();
    void save(const fs::path& file) const;
    void loadSave(const fs::path& file);

private:
    struct PendingTransfer {
        int mapId = 0;
        int x = 0;
        int y = 0;
        int direction = 2;
        int fadeType = 0;
    };

    fs::path root_;
    fs::path assetRoot_;
    bool canonicalImageLayout_ = false;
    Json system_;
    bool titleScreenActive_ = true;
    bool titleNewGameTransitionPending_ = false;
    bool titleNewGameFadeComplete_ = false;
    int titleSelection_ = 0;
    bool testsMenuActive_ = false;
    bool skillTestActive_ = false;
    Json ultraMode7Parameters_;
    bool mode7Demo_ = false;
    bool endingATest_ = false;
    bool videoTest_=false,videoActive_=false;
    std::uint64_t videoSerial_=0;
    std::string videoName_;
    mutable std::unordered_map<int,std::size_t> runtimeEventLookup_;
    mutable const MapEvent* runtimeEventLookupBase_=nullptr;
    mutable std::size_t runtimeEventLookupSize_=0;
    mutable int runtimeEventLookupMap_=-1;
    Json mapInfos_;
    Json tilesets_;
    std::unordered_map<std::string, Json> databases_;
    std::vector<std::size_t> switchTriggeredCommonEventIds_;
    MapData map_;
    int playerX_ = 0, playerY_ = 0, playerDirection_ = 2;
    int playerDiagonalDirection_ = 0;
    double moveSpeed_ = 4.0;
    double moveAccumulator_ = 0.0;
    bool playerMovementInputActive_ = false;
    bool playerMovementStartPending_ = false;
    int playerMovementInputX_ = 0, playerMovementInputY_ = 0;
    double playerMotionFromX_ = 0.0, playerMotionFromY_ = 0.0;
    double playerMotionElapsed_ = 0.0, playerMotionDuration_ = 0.0;
    double playerMotionSpeed_ = 4.0;
    bool playerMotionActive_ = false;
    double playerRouteMoveAccumulator_ = 0.0;
    Json playerMoveRoute_;
    std::size_t playerRouteIndex_ = 0;
    double playerRouteWaitSeconds_ = 0.0;
    bool playerRouteActive_ = false;
    bool playerThrough_ = false;
    bool diagonalMovementEnabled_ = false;
    bool diagonalMovementPluginEnabled_ = false, diagonalEventsEnabled_ = false;
    bool diagonalCornerPassability_ = false;
    bool diagonalTriggerEnabled_ = false;
    std::map<int, bool> switches_;
    std::map<int, int> variables_;
    std::map<std::string, bool> selfSwitches_;
    bool eventPageConditionsDirty_ = true;
    std::unordered_set<int> dirtyEventPageIds_;
    std::unordered_map<int, std::unordered_set<int>> switchConditionEvents_;
    std::unordered_map<int, std::unordered_set<int>> variableConditionEvents_;
    std::unordered_map<int, std::unordered_set<int>> selfSwitchConditionEvents_;
    std::unordered_map<int, std::unordered_set<int>> actorConditionEvents_;
    std::unordered_map<int, std::unordered_set<int>> itemConditionEvents_;
    std::vector<int> partyActorIds_;
    struct PartyFollowerRuntime {
        int x = 0, y = 0, direction = 2;
        double motionFromX = 0.0, motionFromY = 0.0;
        double motionElapsed = 0.0, motionDuration = 0.0;
        double renderX() const {
            if (motionDuration <= 0.0 || motionElapsed >= motionDuration)
                return static_cast<double>(x);
            const double progress = std::clamp(motionElapsed / motionDuration, 0.0, 1.0);
            return motionFromX + (static_cast<double>(x) - motionFromX) * progress;
        }
        double renderY() const {
            if (motionDuration <= 0.0 || motionElapsed >= motionDuration)
                return static_cast<double>(y);
            const double progress = std::clamp(motionElapsed / motionDuration, 0.0, 1.0);
            return motionFromY + (static_cast<double>(y) - motionFromY) * progress;
        }
    };
    std::vector<PartyFollowerRuntime> partyFollowers_;
    std::map<int, ActorRuntime> actors_;
    std::map<int, int> itemCounts_;
    std::map<int, int> weaponCounts_;
    std::map<int, int> armorCounts_;
    int gold_ = 0;
    std::uint64_t stepCount_ = 0;
    double playTimeSeconds_ = 0.0;
    double timerRemainingSeconds_ = -1.0;
    int timerFrames_ = 0;
    double mapDisplayOffsetX_ = 0.0, mapDisplayOffsetY_ = 0.0;
    double mapScrollRemaining_ = 0.0;
    int mapScrollDirection_ = 2, mapScrollSpeed_ = 4;
    std::set<int> disabledChoices_;
    std::map<int, std::string> choiceTextOverrides_;
    std::vector<EventRunner> runners_;
    std::vector<EventRunner> pendingRunners_;
    std::vector<std::size_t> automaticMapEventIndices_;
    std::size_t automaticMapEventCount_ = 0;
    bool automaticMapEventIndexDirty_ = true;
    std::uint64_t nextRunnerSerial_ = 1;
    Dialogue dialogue_;
    DebugMenuState debug_;
    FileSceneState fileScene_;
    fs::path saveDirectory_;
    int framerateCap_ = 30;
    bool metaControlsEnabled_ = false;
    std::set<int> globalMetaSwitchIds_, globalMetaVariableIds_;
    Json metaControls_ = Json::object();
    void loadMetaControls();
    void applyMetaControls(bool adoptMissing = false);
    void writeMetaControls();
    int maxSavefiles_ = 20, lastAccessedSavefile_ = 1, saveCount_ = 0;
    bool simpleSavefileLayout_ = false;
    std::array<std::string,4> savefileLines_{{"time","none","none","none"}};
    std::array<int,4> savefileLineIcons_{};
    std::string savefileBackground_;
    mutable bool savefilesScanned_ = false;
    mutable std::vector<SavefileInfo> savefiles_;
    void refreshSavefiles() const;
    void selectSavefileForNewGame();
    void updateFileScene(double dt, int moveY, int choiceDelta, bool accept, bool cancel);
    void closeFileScene();
    void playFileSound(int index);
    Json saveContents() const;
    void applySaveContents(const Json& data);
    Json makeSavefileInfo(const Json& contents) const;
    void writeSaveSlot(int id);
    void updateDebugMenu(double dt, int x, int y, bool accept, bool cancel, bool fast);
    bool debugTeleport();
    void debugApplyClock();
    void refreshTimeOfDayAppearance();
    void debugWinBattle();
    struct CharacterSelectionSnapshot {
        std::vector<int> party;
        std::map<int, bool> switches;
        Json pictures;
    };
    std::optional<CharacterSelectionSnapshot> characterSelectionBeforeName_;
    MenuPage menuPage_ = MenuPage::Closed;
    InventoryKind inventoryKind_ = InventoryKind::Items;
    int menuSelection_ = 0;
    int menuMoveXLast_ = 0;
    int menuNavigationDirection_ = 0;
    double menuNavigationFramesUntilRepeat_ = 0.0;
    mutable std::optional<std::pair<InventoryKind, std::vector<SynthesisEntry>>>
        synthesisMenuCache_;
    double playerAnimationAccumulator_ = 0.0;
    int playerPattern_ = 1;
    bool playerSprintAnimationActive_ = false;
    static constexpr double kSprintStaminaMaximum = 52.0;
    static constexpr double kSprintDrainPerSecond = 3.0;
    static constexpr double kSprintRechargePerSecond = 4.0;
    static constexpr double kSprintMeterFadeSeconds = 0.25;
    double sprintStamina_ = kSprintStaminaMaximum;
    double sprintMeterFadeRemaining_ = 0.0;
    int sprintMeterFadeStartOpacity_ = 200;
    bool sprintMeterFadeActive_ = false;
    bool recovering_ = false;
    bool sprintMovementActive_ = false;
    std::string gabText_;
    bool gabVisible_ = false;
    std::vector<std::string> mapGabQueue_;
    double mapGabFramesRemaining_ = 0.0, mapGabOpacity_ = 0.0;
    bool mapGabCurrentValid_ = false;
    int gabMapY_ = 0;
    int gabFontSize_ = 28;
    int gabBattleY_ = 373;
    int gabBaseWaitFrames_ = 90;
    int gabFramesPerCharacter_ = 4;
    int gabFadeRate_ = 16;
    bool gabAntiRepeat_ = true;
    bool demoActive_ = false;
    std::string terraxLightKillSwitch_ = "No";
    bool footstepPluginEnabled_ = false, playerFootsteps_ = true, eventFootsteps_ = true;
    AudioCue defaultFootstep_{"play","se","footstep_tile",20,70};
    double playerFootstepVolume_ = 1.2, playerFootstepPitch_ = 1.0;
    double eventFootstepVolume_ = 2.7, eventFootstepPitch_ = 1.0;
    double footstepDistanceVolume_ = -0.1, footstepDistancePitch_ = 0.0;
    std::map<int,AudioCue> terrainFootsteps_, regionFootsteps_;
    void setupMapFootsteps();
    void queueFootstep(int x,int y,const MapEvent* event=nullptr,bool follower=false);
    std::vector<MenuItemCategory> menuCategories_;
    int menuCategoryIndex_ = 0;
    int menuListSelection_ = 0;
    int menuEquipSlot_ = 0;
    int menuQuantity_ = 1;
    int menuReturnSelection_ = 0;
    int menuPendingActorIndex_ = 0;
    MenuPage menuReturnPage_ = MenuPage::Inventory;
    mutable std::map<int, std::vector<int>> equipmentSlotCache_;
    mutable std::map<std::string, fs::path> resolvedAssetCache_;
    std::map<int, std::optional<EventFrame>> battleCommonFrameCache_;
    std::vector<Json> menuOptionCategories_;
    int menuOptionCategory_ = 0;
    int menuFontSize_ = 28;
    int menuOptionStatusWidth_ = 120;
    std::string menuOptionAllText_ = "All", menuOptionExitText_ = "Exit";
    std::string menuOptionAllHelp_, menuOptionExitHelp_;
    mutable std::uint64_t menuInventoryFingerprint_ = 0;
    mutable std::vector<InventoryEntry> menuInventoryCache_;
    bool largeChoicesPluginEnabled_ = false;
    bool eventChasePluginEnabled_ = false;
    int eventChaseSightLock_ = 300;
    bool eventChaseSeePlayer_ = true;
    int eventChaseAlertTimer_ = 120;
    int eventChaseAlertBalloon_ = 1;
    int eventChaseAlertCommonEvent_ = 0;
    std::string eventChaseAlertSound_;
    bool eventChaseReturnAfter_ = true;
    int eventChaseReturnWait_ = 180;
    bool saveEventLocationsPluginEnabled_ = false;
    std::map<std::string, std::array<int, 3>> savedEventLocations_;
    double zoom_ = 1.0;
    double zoomPivotX_ = kRuntimeViewportWidth * 0.5;
    double zoomPivotY_ = kRuntimeViewportHeight * 0.5;
    double zoomTargetScale_ = 1.0;
    double zoomTargetPivotX_ = kRuntimeViewportWidth * 0.5;
    double zoomTargetPivotY_ = kRuntimeViewportHeight * 0.5;
    double zoomFrameRemainder_ = 0.0;
    int zoomDurationRemaining_ = 0;
    bool visibilityRangePluginEnabled_ = false;
    int visibilityRangeZoomVariable_ = 0;
    int visibilityRangeOpacityVariable_ = 0;
    bool dashingEnabled_ = true;
    Json titleCommandLayout_ = {{"offsetX",0},{"offsetY",0},{"width",240},{"background",0}};
    bool titleOptionsActive_ = false;
    bool shiftPressed_ = false;
    bool saveEnabled_ = true, menuEnabled_ = true, encountersEnabled_ = true, formationEnabled_ = true;
    bool itemSynthesisEnabled_ = false;
    bool synthesisAutoPlaceCommand_ = false;
    bool synthesisEquippedRecipes_ = true;
    bool synthesisMaskUnknown_ = true;
    std::string synthesisSoundName_ = "termina_decision_03";
    int synthesisSoundVolume_ = 70;
    int synthesisSoundPitch_ = 90;
    int synthesisSoundPan_ = 0;
    std::string synthesisMaskText_ = "?";
    std::string synthesisMaskHelpText_ = "This item has not been synthesized yet.";
    int menuBustActorCount_ = 4;
    int menuCommandWindowWidth_ = 240;
    int menuCommandColumns_ = 1;
    bool menuCommandOnRight_ = false;
    bool menuActorWindowHidden_ = false;
    bool menuGoldWindowHidden_ = false;
    int menuBustY_ = 109;
    int menuBustHeight_ = 360;
    bool menuBustBarsEnabled_ = true;
    int menuBustBarsLine_ = 13;
    int menuBustExpLine_ = -1;
    int menuBustNameLine_ = 1;
    int menuBustNicknameLine_ = 0;
    int menuBustStateLine_ = 12;
    bool menuExpGaugeEnabled_ = false;
    int menuExpGaugeOffsetX_ = 0;
    int menuExpGaugeOffsetY_ = 0;
    std::string menuExpGaugeShape_;
    int menuGaugeHeight_ = 10;
    int menuGaugeFontSize_ = 23;
    std::string menuGaugeOutlineColor_ = "#FFFFFF";
    std::string menuHpGaugeShape_ = "//";
    std::string menuMpGaugeShape_ = "//";
    std::string menuBackgroundName_;
    bool menuBackgroundScalesToViewport_ = true;
    double menuBackgroundScale_ = 1.0;
    double menuBackgroundScrollX_ = 0.0;
    double menuBackgroundScrollY_ = 0.0;
    std::map<std::string, int> menuCommandIcons_;
    std::set<std::string> inputPressed_;
    int menuActorIndex_ = 0;
    int menuStage_ = 0;
    int menuPendingItemId_ = 0;
    int menuPendingSkillId_ = 0;
    InventoryKind menuEquipKind_ = InventoryKind::Weapons;
    BattleState battle_;
    std::vector<AnimationPlayback> animations_;
    std::uint64_t nextAnimationSerial_ = 1;
    double battleAnimationQueueFrames_ = 0.0;
    std::string battleActionSpeedFormula_;
    int enemyAttackAnimationId_ = 1;
    bool battleBoostIconsVisible_ = true;
    bool battleBoostSmallIcons_ = true;
    bool battleFrontActorSpritesEnabled_ = false;
    bool battleVisualEnemySelectEnabled_ = false;
    bool battleSelectHelpWindowEnabled_ = false;
    bool battleEnemySelectBoxEnabled_ = false;
    bool battleCriticalControlEnabled_ = false;
    BattleTextOptions battleTextOptions_;
    double battleActorAnchorX_ = 0.5;
    double battleActorAnchorY_ = 0.7;
    bool battleActorSpriteStateIcons_ = false, battleEnemySpriteStateIcons_ = true;
    int battleDamagePopupDurationFrames_ = 128;
    double battleDamagePopupOverlapRate_ = 0.9;
    bool battleDamagePopupNewestBottom_ = true;
    int battleBoostFilledIcon_ = 160;
    int battleBoostEmptyIcon_ = 161;
    double battleBoostIconSize_ = 0.5;
    std::string battleBoostCommand_ = "Boost";
    // Olivia_OctoBattle Boost Point mechanics; the defaults are the plugin's
    // own parameter fallbacks (Olivia_OctoBattle.js, BoostPoint block).
    int battleBpStart_ = 1;
    int battleBpRegen_ = 1;
    bool battleBpAlwaysRegen_ = false;
    int battleBpMaxStored_ = 5;
    int battleBpMaxUse_ = 3;
    bool battleBpDeathRemoval_ = true;
    std::vector<double> battleBpDamageMultipliers_{1.0};
    std::vector<int> battleBpDamageAdditions_{0};
    std::vector<double> battleBpRepeatMultipliers_{1.0};
    std::vector<int> battleBpRepeatAdditions_{0};
    // YEP_OptionsCore VolumeOffset (Window_Options.volumeOffset).
    int optionVolumeStep_ = 20;
    // HIME_PreTitleEvents: map shown once before the title screen (0 = none).
    int preTitleMapId_ = 0;
    double terraxPlayerLightRadius_ = 0.0;
    // Directory listings keyed by lower-case filename for resolveAsset's
    // case-insensitive fallback.
    mutable std::map<std::string, std::map<std::string, fs::path>> caseFoldCache_;
    bool preTitleActive_ = false;
    bool gameOverActive_ = false, gameOverReturning_ = false;
    bool endingLogoAutoReturn_=false;
    double endingLogoHoldFrames_=0,titleReturnFadeFrames_=0;
    double gameOverFrames_ = 0;
    bool preTitleReturnPending_ = false;
    int battleNavigationDirection_ = 0;
    double battleNavigationFramesUntilRepeat_ = 0.0;
    Json pluginState_ = Json::object();
    std::map<std::string, Json> labelsCache_;
    std::string spawnOverlapMode_ = "none";
    int spawnMapId_ = 0, lastSpawnEventId_ = 0;
    std::vector<std::string> diagnostics_;
    std::vector<AudioCue> audioCues_;
    std::set<std::string> diagnosticOnce_;
    bool initialized_ = false;
    std::optional<PendingTransfer> pendingTransfer_;

    void loadMap(int id, int x, int y, int direction, bool startEvents = true);
    void startNewGame();
    void startNewGameAtMapForTesting(int mapId, int x, int y);
    void resetNewGameState();
    void returnToTitle();
    void combineLargeChoices(EventFrame& frame, std::size_t commandIndex);
    void playTitleBgm();
    void startMapEvents();
    void startCommonEvents();
    void startReservedCommonEvent(int commonEventId);
    void resetEventChaseSettings(MapEvent& event);
    void indexEventPageConditions(const MapEvent& event);
    void markEventPageConditionsFor(
        const std::unordered_map<int, std::unordered_set<int>>& index,
        int conditionId);
    bool sprintLocked() const;
    bool canStartSprint() const;
    bool actorHasSkill(int actorId, int skillId) const;
    void updateSprintStamina(double dt);
    void updateSprintMeterPicture(double dt = 0.0);
    void setSwitchValue(int id, bool value);
    void setVariableValue(int id, int value);
    void setSelfSwitchValue(const std::string& key, bool value);
    void noteItemCountChange(int itemId, int previousCount, int nextCount);
    void startScreenZoom(double focusX, double focusY, double scale, int duration);
    void updateScreenZoom(double dt);
    bool isSaveEventLocation(MapEvent& event) const;
    void saveEventLocation(MapEvent& event);
    void resetEventLocations();
    void startEvent(const MapEvent& event, int trigger,
                    const Json* selectedPage = nullptr,
                    int selectedPageIndex = -1);
    int activePageIndex(const MapEvent& event) const;
    const Json* activePage(const MapEvent& event) const;
    void refreshEventPages();
    bool pageConditionsMet(const Json& conditions, int eventId) const;
    void checkTouchEvents(int x, int y);
    void interact();
    bool movePlayer(int dx, int dy, double speed = -1.0,
                    bool sprintStep = false);
    void updatePlayerMotion(double dt);
    void refreshPartyFollowers();
    void synchronizePartyFollowers();
    void advancePartyFollowers(int previousX, int previousY);
    void updateEventMovement(double dt, bool pageConditionsStable);
    void executePlayerMoveRoute(double dt);
    bool moveEvent(MapEvent& event, int dx, int dy, const Json& page, double speed = -1.0);
    bool canMoveEvent(const MapEvent& event,const Json& page,int x,int y,int dx,int dy) const;
    void executeMoveRoute(MapEvent& event, const Json& page);
    void tickRunners(double dt);
    void tickRunner(EventRunner& runner, double dt);
    void executeCommand(EventRunner& runner, EventFrame& frame, const Json& command);
    void updateRitualCentering();
    void startGameOver();
    void startBattle(EventRunner& runner, int troopId, bool canEscape, bool canLose);
    void updateBattleInput(int moveX, int moveY, bool accept, int choiceDelta, bool cancelPressed);
    void resolveBattleAction(const BattleAction& action, bool deferEffects = false);
    void applyBattleActionEffects(const BattleAction& action,
        const std::vector<int>& targets, bool enemyTargets, int bp,
        bool singleSequence = false, bool counterStrike = false);
    void finishBattleActionEffects(const BattleAction& action);
    int battleSequenceRepeats(const Json& skill, int bp) const;
    void resolveBattleRound();
    void prepareBattleCommonFrames();
    EventFrame takeCommonEventFrame(int commonEventId);
    void recycleCommonEventFrame(EventFrame& frame);
    void recycleRunnerFrames(EventRunner& runner);
    void updateBattleGab(double dt);
    void queueBattleGab(const std::string& text, bool force = false);
    void resetMapGab();
    void queueMapGab(const std::string& text, bool force = false);
    void updateMapGab(double dt);
    void updateBattleText(double dt);
    bool battleTextBusy() const;
    void displayBattleAction(const BattleAction& action);
    void displayBattleResult(bool enemy, int id, const BattleTextResult& result);
    void endBattleActionText();
    void prepareBattleDisplayNames();
    std::unordered_map<int,std::pair<std::string,std::string>> battleDisplayNames_;
    std::string battleBattlerName(bool enemy, int id) const;
    void queueBattleText(const std::string& text);
    const Json& actorEquipData(int actorId, std::size_t slot) const;
    std::vector<const Json*> battleTraitObjects(bool enemy, int id) const;
    double battleTrait(bool enemy, int id, int code, int dataId, bool multiply) const;
    int battleParam(bool enemy, int id, int paramId) const;
    int battleRestriction(bool enemy, int id) const;
    int battleAttackSkill(int actorId) const;
    void changeBattleState(bool enemy, int id, int stateId, bool add);
    void updateBattleStateTurns(bool enemy, int id, int timing);
    void regenerateBattleBattlers();
    std::uint64_t startAnimation(int animationId, bool battle,
        bool enemyTarget, int targetIndex, double x, double y, bool mirror,
        double delayFrames, const std::string& context);
    void queueBattleAnimations(
        const std::vector<std::pair<int, bool>>& animationIds,
        const std::vector<int>& targets, bool enemyTargets);
    void updateAnimations(double dt);
    void checkBattleEnd();
    void finishBattle(int result);
    void updateBattleEvents(int troopPageSpan = -1, bool turnEnding = false);
    bool useMenuItem(int itemId, int actorId);
    bool useMenuSkill(int actorId, int skillId);
    bool equipMenuItem(int itemId, int actorId, InventoryKind kind);
    void updateMenuInput(int moveX, int moveY, bool action, bool accept, int choiceDelta);
    void updatePauseMenuInput(int moveX, int moveY, bool accept, int choiceDelta);
    void cancelPauseMenu();
    bool changeMenuEquipment(int actorId, int slot, int itemId);
    std::array<int, 8> normalizeMenuEquipment(int actorId, const std::array<int, 8>& original) const;
    bool evaluateCondition(const Json& parameters, int eventId, int mapId = 0) const;
    void executePluginCommand(EventRunner& runner, const std::string& command);
    void executeScript(EventRunner& runner, const std::string& script);
    MessageBackground messageBackgroundFromMv(int type,
        const EventRunner& runner, int commandCode);
    void showMessage(EventRunner& runner, std::vector<std::string> lines,
                     MessageBackground background = MessageBackground::Window);
    void showChoices(EventRunner& runner, const Json& command, const Json& list,
                     bool preserveMessage = false);
    void resumeDialogue(bool cancelled = false);
    void finishRunnerIfNeeded(EventRunner& runner);
    ActorRuntime& actorState(int id);
    const ActorRuntime* findActorState(int id) const;
    int actorParam(int actorId, int paramId) const;
    int gameDataOperand(const Json& p, int eventId) const;
    bool evaluateScriptCondition(const std::string& expression, int eventId) const;
    bool switchValue(int id) const;
    std::string selfKey(int mapId, int eventId, const std::string& letter) const;
    void transferPlayer(int mapId, int x, int y, int direction);
    void spawnEvent(int sourceEventId, int x, int y, bool persist = false);
    void unspawnEvent(int eventId);
    MapEvent* findRuntimeEvent(int id);
    const MapEvent* findRuntimeEvent(int id) const;
    friend class EventInterpreterAccess;
    friend class DeviceBlankSoulChecks;
    friend class DeviceSpellChecks;
    void verifyBlankSoulForTesting();
    void verifySpellCostsForTesting();
    friend class MapTransitionAudit;
};

} // namespace termina
