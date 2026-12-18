#include "termina/game.hpp"
#include "termina/random.hpp"
#ifndef TERMINA_ENABLE_DEBUG_TOOLS
#define TERMINA_ENABLE_DEBUG_TOOLS 1
#endif
#include "termina/camera.hpp"
#include "termina/startup_log.hpp"
#include "termina/text_input.hpp"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <queue>
#include <regex>

#ifndef TERMINA_VITA
#define TERMINA_VITA 0
#endif

namespace termina {
namespace {
#if TERMINA_VITA
bool isVitaDevicePath(const fs::path& path) {
    const std::string value = path.string();
    const auto colon = value.find(':');
    return colon != std::string::npos && colon > 0 &&
        colon + 1 < value.size() && value[colon + 1] == '/';
}
#endif

fs::path normalizeRootPath(fs::path path) {
#if TERMINA_VITA
    // Vita mount paths (for example ux0:/...) are absolute to the device,
    // though std::filesystem may treat them as relative POSIX paths.
    if (isVitaDevicePath(path)) return path;
#endif
    return fs::absolute(std::move(path));
}

double mvMoveInterval(double speed) {
    // MV Game_CharacterBase.distancePerFrame() uses 2^speed / 256 map tiles per frame.
    return std::pow(2.0, 8.0 - std::clamp(speed, 1.0, 6.0)) / 60.0;
}

double mvFramesToSeconds(int frames) {
    return static_cast<double>(std::max(0, frames)) / 60.0;
}

int mvExpForLevel(const Json& expParams, int level) {
    const int boundedLevel = std::max(1, level);
    const double basis = intAt(expParams, 0, 30);
    const double extra = intAt(expParams, 1, 20);
    const double accA = intAt(expParams, 2, 30);
    const double accB = std::max(1, intAt(expParams, 3, 30));
    const double n = static_cast<double>(boundedLevel - 1);
    const double value = basis * std::pow(n, 0.9 + accA / 250.0) *
        boundedLevel * (boundedLevel + 1) /
        (6.0 + std::pow(boundedLevel, 2) / 50.0 / accB) + n * extra;
    return static_cast<int>(std::round(value));
}

bool mapPassable(const Game& game, int x, int y, int dx, int dy) {
    // MV canPass checks both tile edges; canPassDiagonally tries both orthogonal routes.
    const auto canPassStraight = [&game](int fromX, int fromY, int direction) {
        const int toX = fromX + (direction == 6) - (direction == 4);
        const int toY = fromY + (direction == 2) - (direction == 8);
        return game.isTilePassable(fromX, fromY, direction) &&
            game.isTilePassable(toX, toY, 10 - direction);
    };
    if (dx == 0) return dy == 0 || canPassStraight(x, y, dy > 0 ? 2 : 8);
    if (dy == 0) return canPassStraight(x, y, dx > 0 ? 6 : 4);

    const int horizontal = dx > 0 ? 6 : 4;
    const int vertical = dy > 0 ? 2 : 8;
    if (game.diagonalMovementEnabled() && !game.diagonalCornerPassability()) {
        return canPassStraight(x, y, vertical) &&
            canPassStraight(x, y + dy, horizontal) &&
            canPassStraight(x, y, horizontal) &&
            canPassStraight(x + dx, y, vertical);
    }
    return (canPassStraight(x, y, vertical) &&
            canPassStraight(x, y + dy, horizontal)) ||
        (canPassStraight(x, y, horizontal) &&
         canPassStraight(x + dx, y, vertical));
}

int findPathDirection(const Game& game, const MapEvent& mover, int targetX, int targetY) {
    const MapData& map = game.map();
    if (!map.valid(mover.x(), mover.y()) || !map.valid(targetX, targetY) ||
        (mover.x() == targetX && mover.y() == targetY)) return 0;
    targetX=mover.x()+static_cast<int>(map.deltaX(targetX,mover.x()));
    targetY=mover.y()+static_cast<int>(map.deltaY(targetY,mover.y()));
    // RPG Maker MV uses stable-order A*, a 12-step search horizon, and the
    // closest discovered node when the goal is unreachable. A full-map BFS
    // both changed enemy decisions and stalled the Vita behind obstacles.
    constexpr int limit = 12, side = limit * 2 + 1;
    constexpr int capacity = side * side;
    struct Node { int x, y; double g, f; int parent; };
    std::array<Node, capacity> nodes{};
    std::array<int, capacity> open{};
    std::array<int, side * side> nodeAt;
    std::array<bool, side * side> blocked{};
    std::array<unsigned char, capacity> checkedEdges{}, passableEdges{};
    nodeAt.fill(-1);
    const int left = mover.x() - limit, top = mover.y() - limit;
    const auto indexOf = [left, top](int x, int y) { return (y - top) * side + x - left; };
    const auto distance = [targetX, targetY](int x, int y) { return std::abs(x-targetX)+std::abs(y-targetY); };
    const Json* moverPage = game.selectedPage(mover);
    const bool through = jBool(mover.data, "_routeThrough", moverPage && jBool(*moverPage, "through"));
    // Resolve nearby occupants once per search, rather than scanning hundreds
    // of event pages for every neighbor. The scratch footprint is map-size independent.
    if (!through) for (const auto& other : map.runtimeEvents) {
        if (!other.active || other.id() == mover.id()) continue;
        const int x = mover.x()+static_cast<int>(map.deltaX(other.x(),mover.x()));
        const int y = mover.y()+static_cast<int>(map.deltaY(other.y(),mover.y()));
        if (x < left || x >= left + side || y < top || y >= top + side) continue;
        const Json* page = game.selectedPage(other);
        if (page && !jBool(other.data, "_routeThrough", jBool(*page, "through")) && jInt(*page, "priorityType", 1) == 1)
            blocked[indexOf(x, y)] = true;
    }
    const int playerX=mover.x()+static_cast<int>(map.deltaX(game.playerX(),mover.x()));
    const int playerY=mover.y()+static_cast<int>(map.deltaY(game.playerY(),mover.y()));
    if (!through && !game.playerThrough() && moverPage && jInt(*moverPage, "priorityType", 1) == 1 &&
        playerX >= left && playerX < left + side && playerY >= top && playerY < top + side)
        blocked[indexOf(playerX,playerY)] = true;
    nodes[0] = {mover.x(), mover.y(), 0.0, static_cast<double>(distance(mover.x(), mover.y())), -1};
    nodeAt[indexOf(mover.x(), mover.y())] = 0;
    int nodeCount = 1, openCount = 1, best = 0;
    constexpr std::array<std::array<int, 3>, 8> directions{{
        {{2, 0, 1}}, {{4, -1, 0}}, {{6, 1, 0}}, {{8, 0, -1}},
        {{1, -1, 1}}, {{3, 1, 1}}, {{7, -1, -1}}, {{9, 1, -1}}
    }};
    const auto canPassStraight=[&](int x,int y,int dx,int dy) {
        const int nx=x+dx,ny=y+dy;
        if (!map.valid(map.roundX(nx),map.roundY(ny))) return false;
        if (through) return true;
        const int index=indexOf(x,y);
        const unsigned char bit=dy>0?1:dx<0?2:dx>0?4:8;
        if (!(checkedEdges[index]&bit)) {
            checkedEdges[index]|=bit;
            if (!blocked[indexOf(nx,ny)] && mapPassable(game,x,y,dx,dy)) passableEdges[index]|=bit;
        }
        return (passableEdges[index]&bit)!=0;
    };
    while (openCount > 0) {
        int bestOpen = 0;
        for (int i = 1; i < openCount; ++i)
            if (nodes[open[i]].f < nodes[open[bestOpen]].f) bestOpen = i;
        const int currentIndex = open[bestOpen];
        const Node current = nodes[currentIndex];
        for (int i = bestOpen + 1; i < openCount; ++i) open[i-1] = open[i];
        --openCount;
        nodeAt[indexOf(current.x, current.y)] = -2;
        if (current.x == targetX && current.y == targetY) { best = currentIndex; break; }
        if (current.g >= limit) continue;
        for (const auto& step : directions) {
            if(step[0]%2!=0 && !game.diagonalPathfindingEnabled())continue;
            const int dx = step[1], dy = step[2];
            const int nx = current.x + dx, ny = current.y + dy;
            if (!map.valid(map.roundX(nx),map.roundY(ny))) continue;
            const int position = indexOf(nx, ny);
            int neighbor = nodeAt[position];
            if (neighbor == -2)continue;
            bool pass;
            if(dx && dy) {
                const bool vertical=canPassStraight(current.x,current.y,0,dy) && canPassStraight(current.x,current.y+dy,dx,0);
                const bool horizontal=canPassStraight(current.x,current.y,dx,0) && canPassStraight(current.x+dx,current.y,0,dy);
                pass=game.diagonalCornerPassability()?(vertical||horizontal):(vertical&&horizontal);
            } else pass=canPassStraight(current.x,current.y,dx,dy);
            if(!pass)continue;
            const double g = current.g + (dx && dy ? 1.4 : 1.0);
            if (neighbor >= 0 && g >= nodes[neighbor].g) continue;
            if (neighbor < 0) {
                neighbor = nodeCount++;
                nodeAt[position] = neighbor;
                open[openCount++] = neighbor;
            }
            nodes[neighbor] = {nx, ny, g, g + distance(nx, ny), currentIndex};
            if (distance(nx, ny) < nodes[best].f - nodes[best].g) best = neighbor;
        }
    }
    while (nodes[best].parent > 0) best = nodes[best].parent;
    if(nodes[best].x!=mover.x() && nodes[best].y!=mover.y())
        return nodes[best].y>mover.y()?(nodes[best].x<mover.x()?1:3):(nodes[best].x<mover.x()?7:9);
    if (nodes[best].y > mover.y()) return 2;
    if (nodes[best].x < mover.x()) return 4;
    if (nodes[best].x > mover.x()) return 6;
    if (nodes[best].y < mover.y()) return 8;
    const int dx = mover.x() - targetX, dy = mover.y() - targetY;
    if (std::abs(dx) > std::abs(dy)) return dx > 0 ? 4 : 6;
    if (dy != 0) return dy > 0 ? 8 : 2;
    return 0;
}

const std::vector<std::string> kDatabaseFiles = {
    "Actors", "Classes", "Skills", "Items", "Weapons", "Armors", "Enemies",
    "Troops", "States", "Animations", "Tilesets", "CommonEvents", "System",
    "MapInfos", "Events", "Terms"
};

void startScreenFade(Json& screen, double target, int duration, int fadeType) {
    const double current = jDouble(screen, "fadeAlpha", 0.0);
    const bool white = fadeType == 1;
    screen["fadeColor"] = white
        ? Json::array({255, 255, 255})
        : Json::array({0, 0, 0});
    screen["fadeStart"] = current;
    screen["fadeTarget"] = target;
    screen["fadeDuration"] = duration;
    screen["fadeRemaining"] = duration;
    screen["fade"] = target > current ? "out" : "in";
}

void advanceScreenFade(Json& screen, double frameStep) {
    if (jDouble(screen, "fadeRemaining", 0.0) <= 0.0) return;
    const double duration = std::max(1.0, jDouble(screen, "fadeDuration", 24.0));
    const double remaining = std::max(0.0, jDouble(screen, "fadeRemaining") - frameStep);
    const double progress = std::clamp(1.0 - remaining / duration, 0.0, 1.0);
    const double from = jDouble(screen, "fadeStart", 0.0);
    const double to = jDouble(screen, "fadeTarget", 0.0);
    screen["fadeAlpha"] = static_cast<int>(std::lround(from + (to - from) * progress));
    screen["fadeRemaining"] = remaining;
    if (remaining <= 0.0) screen["fadeAlpha"] = static_cast<int>(std::lround(to));
}
}

EventFrame::EventFrame(Json commandList, std::size_t commandPc, int eventId)
    : list(std::move(commandList)), pc(commandPc), commonEventId(eventId) {
    rebuildControlFlow();
}

void EventFrame::rebuildControlFlow() {
    conditionalFalseTargets.assign(list.size(), list.size());
    conditionalElseTargets.assign(list.size(), list.size() + 1);
    if (!list.is_array()) return;

    std::unordered_map<int, std::size_t> nextBranchMarkerByIndent;
    std::unordered_map<int, std::size_t> nextConditionalEndByIndent;
    for (std::size_t i = list.size(); i > 0; --i) {
        const std::size_t index = i - 1;
        const Json& command = list[index];
        const int code = jInt(command, "code");
        const int indent = jInt(command, "indent", -1);
        if (code == 412) {
            nextConditionalEndByIndent[indent] = index + 1;
            nextBranchMarkerByIndent[indent] = index + 1;
        } else if (code == 411) {
            nextBranchMarkerByIndent[indent] = index + 1;
            const auto end = nextConditionalEndByIndent.find(indent);
            if (end != nextConditionalEndByIndent.end())
                conditionalElseTargets[index] = end->second;
        } else if (code == 111) {
            const auto marker = nextBranchMarkerByIndent.find(indent);
            if (marker != nextBranchMarkerByIndent.end())
                conditionalFalseTargets[index] = marker->second;
        }
    }
}

Game::Game(fs::path root, fs::path assetRoot) : root_(normalizeRootPath(std::move(root))) {
    setSaveDirectory({});
    writeStartupLog("Game constructor: validating root " + root_.string());
    // Accept the game directory, its www/ directory, or its data/ directory.
    if (fs::exists(root_ / "www" / "data" / "System.json")) root_ /= "www";
    else if (root_.filename() == "data" && fs::exists(root_ / "System.json")) root_ = root_.parent_path();
    if (!fs::exists(root_ / "data" / "System.json")) {
        throw std::runtime_error("Could not find data/System.json under game root: " + root_.string());
    }
    assetRoot_ = assetRoot.empty() ? root_ : normalizeRootPath(std::move(assetRoot));
    if (fs::exists(assetRoot_ / "www" / "img") || fs::exists(assetRoot_ / "www" / "audio")) assetRoot_ /= "www";
    writeStartupLog("Game constructor: paths validated; asset root " + assetRoot_.string());
}

void Game::initialize() {
    writeStartupLog("Game::initialize: loading System.json.");
    system_ = loadJson(root_ / "data" / "System.json");
    writeStartupLog("Game::initialize: loading MapInfos.json.");
    mapInfos_ = loadJson(root_ / "data" / "MapInfos.json");
    // Read the settings for the enabled plugins whose native behavior is used.
    const fs::path pluginConfig = root_ / "js" / "plugins.js";
    terraxPlayerLightRadius_ = 0.0;
    writeStartupLog("Game::initialize: reading enabled plugin settings.");
    if (fs::exists(pluginConfig)) {
        std::ifstream in(pluginConfig, std::ios::binary);
        std::string source((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        const auto begin = source.find('['), end = source.rfind(']');
        if (begin != std::string::npos && end != std::string::npos && end > begin) {
            try {
                const Json plugins = Json::parse(source.substr(begin, end - begin + 1));
                if (plugins.is_array()) for (const auto& plugin : plugins) {
                    if (!jBool(plugin, "status")) continue;
                    const Json& parameters = objectValue(plugin, "parameters");
                    const std::string name = jString(plugin, "name");
                    if (name == "UltraMode7") ultraMode7Parameters_ = parameters;
                    if (name == "MrTS_SimpleSaveLoadMenu") {
                        simpleSavefileLayout_ = true;
                        try { maxSavefiles_ = std::clamp(std::stoi(jString(parameters,"Max Saves","99")),1,999); }
                        catch (...) { maxSavefiles_ = 99; }
                        savefileBackground_ = jString(parameters,"Background Image");
                        for (int line=0;line<4;++line) {
                            const std::string key="Line "+std::to_string(line+1);
                            savefileLines_[line]=jString(parameters,key.c_str(),line==0?"time":"none");
                            try { savefileLineIcons_[line]=std::stoi(jString(parameters,(key+" Icon").c_str(),"0")); }
                            catch (...) { savefileLineIcons_[line]=0; }
                        }
                    }
                    const auto parameterInt = [&parameters](const char* key, int fallback) {
                        const std::string value = jString(parameters, key);
                        if (value.empty()) return fallback;
                        try { return std::stoi(value); } catch (...) { return fallback; }
                    };
                    const auto parameterBool = [&parameters](const char* key, bool fallback) {
                        const std::string value = lower(jString(parameters, key));
                        return value.empty() ? fallback : value == "true";
                    };
                    const auto parameterDouble = [this, &parameters](
                        const char* key, double fallback) {
                        const std::string value = jString(parameters, key);
                        if (value.empty()) return fallback;
                        try {
                            std::size_t parsed = 0;
                            const double result = std::stod(value, &parsed);
                            if (parsed == value.size() && std::isfinite(result) &&
                                result >= 0.0 && result <= 1.0) return result;
                        } catch (const std::exception&) {
                        }
                        addDiagnostic(std::string("YEP_BattleEngineCore has an invalid ") +
                            key + " setting; using its plugin default.");
                        return fallback;
                    };
                    const auto octoParameterInt = [this, &parameters](
                        const char* key, int fallback) {
                        const std::string value = jString(parameters, key);
                        if (value.empty()) return fallback;
                        try {
                            std::size_t parsed = 0;
                            const int result = std::stoi(value, &parsed);
                            if (parsed == value.size()) return result;
                        } catch (const std::exception&) {
                        }
                        addDiagnostic(std::string("Olivia_OctoBattle has an invalid ") +
                            key + " setting; using its plugin default.");
                        return fallback;
                    };
                    const auto octoParameterBool = [this, &parameters](
                        const char* key, bool fallback) {
                        const std::string value = lower(jString(parameters, key));
                        if (value.empty()) return fallback;
                        if (value == "true") return true;
                        if (value == "false") return false;
                        addDiagnostic(std::string("Olivia_OctoBattle has an invalid ") +
                            key + " setting; using its plugin default.");
                        return fallback;
                    };
                    if (name == "YEP_CoreEngine") {
                        menuFontSize_ = std::clamp(parameterInt("Font Size", 28), 12, 64);
                    } else if (name == "gametxtsize") {
                        // This enabled plugin replaces Window_Base.standardFontSize.
                        menuFontSize_ = 26;
                    } else if (name == "YEP_X_VisualStateFX") {
                        battleActorSpriteStateIcons_ = lower(jString(parameters,"Actor State Icons","true")) == "true";
                        battleEnemySpriteStateIcons_ = lower(jString(parameters,"Enemy State Icons","true")) == "true";
                    } else if (name == "TerraxLighting") {
                        terraxLightKillSwitch_ = jString(parameters, "Kill Switch", "No");
                         terraxPlayerLightRadius_ = static_cast<double>(
                            std::clamp(parameterInt("Player radius", 300), 0, 650));
                    } else if (name == "YEP_FootstepSounds") {
                        footstepPluginEnabled_ = true;
                        defaultFootstep_.name = jString(parameters,"Default Sound","footstep_tile");
                        defaultFootstep_.volume = parameterInt("Default Volume",20);
                        defaultFootstep_.pitch = parameterInt("Default Pitch",70);
                        const auto value = [&parameters](const char* key,double fallback) {
                            try { return std::stod(jString(parameters,key)); } catch (...) { return fallback; }
                        };
                        playerFootsteps_ = lower(jString(parameters,"Player Enable","true"))=="true";
                        eventFootsteps_ = lower(jString(parameters,"Event Enable","true"))=="true";
                        playerFootstepVolume_=value("Player Volume",1.2);playerFootstepPitch_=value("Player Pitch",1);
                        eventFootstepVolume_=value("Event Volume",2.7);eventFootstepPitch_=value("Event Pitch",1);
                        footstepDistanceVolume_=value("Distance Volume",-0.1);footstepDistancePitch_=value("Distance Pitch",0);
                    } else if (name == "GALV_EventSpawner") {
                        try { spawnMapId_ = std::stoi(jString(parameters, "Spawn Map Id", "0")); } catch (...) { spawnMapId_ = 0; }
                    } else if (name == "YEP_MainMenuManager") {
                        menuCommandWindowWidth_ = std::clamp(
                            parameterInt("Command Width", 240), 48, 816);
                        menuCommandColumns_ = std::clamp(
                            parameterInt("Command Columns", 1), 1, 8);
                        menuCommandOnRight_ =
                            jString(parameters, "Command Position", "left") ==
                            "right";
                        menuActorWindowHidden_ =
                            parameterBool("Hide Actor Window", false);
                        menuGoldWindowHidden_ =
                            parameterBool("Hide Gold Window", false);
                    } else if (name == "GALV_BustMenu" ||
                               name == "Galv_BustMenu") {
                        menuBustActorCount_ =
                            std::clamp(parameterInt("Menu Actors", 4), 1, 4);
                        menuBustY_ = std::max(0, parameterInt("Bust Y", 109));
                        menuBustHeight_ =
                            std::max(1, parameterInt("Bust Height", 360));
                        menuBustBarsLine_ = parameterInt("Bars", 14) - 1;
                        menuBustBarsEnabled_ = menuBustBarsLine_ >= 0;
                        const int expBarLine = parameterInt("Exp Bar", 0);
                        menuBustExpLine_ = expBarLine > 0
                            ? expBarLine - 1 : -1;
                        menuBustNameLine_ = parameterInt("Name", 2) - 1;
                        menuBustNicknameLine_ =
                            parameterInt("Nickname", 1) - 1;
                        menuBustStateLine_ =
                            parameterInt("States", 13) - 1;
                    } else if (name == "PrettySleekGauges") {
                        const std::string defaultShape =
                            jString(parameters, "Bar Shape", "//");
                        menuGaugeHeight_ = std::clamp(
                            parameterInt("Gauge Height", 10), 1, 64);
                        menuGaugeFontSize_ = std::clamp(
                            parameterInt("Text Font Size", 23), 8, 64);
                        menuGaugeOutlineColor_ =
                            jString(parameters, "Outline Color", "#FFFFFF");
                        menuHpGaugeShape_ = jString(parameters, "HP Bar Shape");
                        menuMpGaugeShape_ = jString(parameters, "MP Bar Shape");
                        menuExpGaugeEnabled_ =
                            parameterBool("Show EXP Bar", true);
                        menuExpGaugeShape_ = jString(
                            parameters, "EXP Bar Shape",
                            jString(parameters, "Bar Shape", "//"));
                        const std::string expOffset =
                            jString(parameters, "EXP Bar XY Offset", "0, 0");
                        std::istringstream expOffsetStream(expOffset);
                        char comma = 0;
                        if (!(expOffsetStream >> menuExpGaugeOffsetX_ >>
                              comma >> menuExpGaugeOffsetY_) || comma != ',') {
                            menuExpGaugeOffsetX_ = 0;
                            menuExpGaugeOffsetY_ = 0;
                            addDiagnostic(
                                "PrettySleekGauges has an invalid EXP Bar XY "
                                "Offset; using 0, 0.");
                        }
                        if (menuHpGaugeShape_.size() != 2)
                            menuHpGaugeShape_ = defaultShape;
                        if (menuMpGaugeShape_.size() != 2)
                            menuMpGaugeShape_ = defaultShape;
                        if (menuHpGaugeShape_ != "//" ||
                            menuMpGaugeShape_ != "//")
                            addDiagnostic(
                                "PrettySleekGauges menu bars only render the configured // shape.");
                    } else if (name == "SRD_MenuBackgrounds") {
                        menuBackgroundName_ =
                            jString(parameters, "Menu Background");
                        menuBackgroundScalesToViewport_ =
                            parameterBool("Scale Background", true);
                        const std::string scaleValue =
                            jString(parameters, "Menu Scale");
                        menuBackgroundScale_ = 1.0;
                        if (!scaleValue.empty()) {
                            try {
                                std::size_t parsed = 0;
                                const double scale =
                                    std::stod(scaleValue, &parsed);
                                if (parsed == scaleValue.size() &&
                                    std::isfinite(scale) && scale > 0.0 &&
                                    scale <= 4.0) {
                                    menuBackgroundScale_ = scale;
                                } else {
                                    addDiagnostic(
                                        "SRD_MenuBackgrounds has an invalid Menu Scale; using 1.0.");
                                }
                            } catch (const std::exception&) {
                                addDiagnostic(
                                    "SRD_MenuBackgrounds has an invalid Menu Scale; using 1.0.");
                            }
                        }
                        menuBackgroundScrollX_ = 0.0;
                        menuBackgroundScrollY_ = 0.0;
                        std::istringstream motion(
                            jString(parameters, "Menu Motion"));
                        std::string motionType;
                        double scrollX = 0.0;
                        double scrollY = 0.0;
                        if (motion >> motionType >> scrollX >> scrollY &&
                            motionType == "scroll" &&
                            std::isfinite(scrollX) &&
                            std::isfinite(scrollY)) {
                            menuBackgroundScrollX_ = scrollX;
                            menuBackgroundScrollY_ = scrollY;
                        } else if (!jString(parameters, "Menu Motion").empty()) {
                            addDiagnostic(
                                "SRD_MenuBackgrounds has an unsupported Menu Motion; using a stationary menu background.");
                        }
                    } else if (name == "ARP_CommandIcons") {
                        if (jString(parameters, "Scenes To Draw")
                                .find("Scene_Menu") == std::string::npos)
                            continue;
                        for (int batch = 1; batch <= 6; ++batch) {
                            const std::string key =
                                "Command Icons Batch " + std::to_string(batch);
                            std::istringstream entries(
                                jString(parameters, key.c_str()));
                            std::string entry;
                            while (std::getline(entries, entry, ',')) {
                                const std::size_t colon = entry.rfind(':');
                                if (colon == std::string::npos) continue;
                                const auto trim = [](std::string value) {
                                    const auto first = value.find_first_not_of(
                                        " \t\r\n");
                                    if (first == std::string::npos) return std::string{};
                                    const auto last = value.find_last_not_of(
                                        " \t\r\n");
                                    return value.substr(first, last - first + 1);
                                };
                                const std::string command =
                                    trim(entry.substr(0, colon));
                                const std::string iconText =
                                    trim(entry.substr(colon + 1));
                                if (command.empty()) continue;
                                try {
                                    std::size_t parsed = 0;
                                    const int icon = std::stoi(iconText, &parsed);
                                    if (parsed != iconText.size() ||
                                        icon < 0 || icon >= 16 * 23) {
                                        addDiagnostic(
                                            "ARP_CommandIcons has an invalid icon index for " +
                                            command + "; skipping that menu icon.");
                                        continue;
                                    }
                                    menuCommandIcons_[command] = icon;
                                } catch (const std::exception&) {
                                    addDiagnostic(
                                        "ARP_CommandIcons has an invalid icon index for " +
                                        command + "; skipping that menu icon.");
                                }
                            }
                        }
                    } else if (name == "YEP_ItemSynthesis") {
                        itemSynthesisEnabled_ = true;
                        synthesisAutoPlaceCommand_ =
                            parameterBool("Auto Place Command", false);
                        synthesisEquippedRecipes_ =
                            parameterBool("Equipped Recipes", true);
                        synthesisMaskUnknown_ =
                            parameterBool("Mask Unknown", true);
                        synthesisMaskText_ =
                            jString(parameters, "Mask Text", "?");
                        synthesisMaskHelpText_ =
                            jString(parameters, "Mask Help Text",
                                "This item has not been synthesized yet.");
                        synthesisSoundName_ =
                            jString(parameters, "Default SE", "termina_decision_03");
                        synthesisSoundVolume_ =
                            std::clamp(parameterInt("Default Volume", 70), 0, 100);
                        synthesisSoundPitch_ =
                            std::clamp(parameterInt("Default Pitch", 90), 50, 150);
                        synthesisSoundPan_ =
                            std::clamp(parameterInt("Default Pan", 0), -100, 100);
                    } else if (name == "VE_DiagonalMovement") {
                        diagonalMovementPluginEnabled_ = true;
                        diagonalEventsEnabled_ = parameterBool("Diagonal Events", false);
                        diagonalMovementEnabled_ = true;
                        diagonalCornerPassability_ = lower(jString(parameters, "Corner Passability")) == "true";
                        diagonalTriggerEnabled_ = lower(jString(parameters, "Diagonal Trigger")) == "true";
                    } else if (name == "YEP_GabWindow") {
                        gabMapY_ = parameterInt("Map Y Location", 0);
                        gabFontSize_ = std::clamp(parameterInt("Gab Font Size", 28), 12, 96);
                        gabBattleY_ = parameterInt("Battle Y Location", 373);
                        gabBaseWaitFrames_ = std::max(0, parameterInt("Base Wait Time", 90));
                        gabFramesPerCharacter_ = std::max(0, parameterInt("Time Per Character", 4));
                        gabFadeRate_ = std::max(1, parameterInt("Fade Rate", 16));
                        gabAntiRepeat_ = parameterBool("Anti-Repeat", true);
                    } else if (name == "YEP_X_ItemCategories") {
                        const std::string order = jString(parameters, "Category Order");
                        std::istringstream categories(order);
                        std::string category;
                        while (std::getline(categories, category, ',')) {
                            category.erase(0, category.find_first_not_of(" \t"));
                            if (category.rfind("Category:", 0) == 0)
                                menuCategories_.push_back({category.substr(9), category.substr(9), InventoryKind::Items});
                            else if (lower(category) == "weapons") menuCategories_.push_back({stringAt(objectValue(objectValue(system_, "terms"), "commands"), 12, "Weapon"), "", InventoryKind::Weapons});
                            else if (lower(category) == "armors") menuCategories_.push_back({stringAt(objectValue(objectValue(system_, "terms"), "commands"), 13, "Armor"), "", InventoryKind::Armors});
                            else if (lower(category) == "keyitems") menuCategories_.push_back({stringAt(objectValue(objectValue(system_, "terms"), "commands"), 14, "Key Items"), "", InventoryKind::KeyItems});
                        }
                    } else if (name == "HIME_LargeChoices") {
                        largeChoicesPluginEnabled_ = true;
                    } else if (name == "YEP_EventChasePlayer") {
                        eventChasePluginEnabled_ = true;
                        eventChaseSightLock_ = std::max(0, parameterInt("Sight Lock", 300));
                        eventChaseSeePlayer_ = parameterBool("See Player", true);
                        eventChaseAlertTimer_ = std::max(0, parameterInt("Alert Timer", 120));
                        eventChaseAlertBalloon_ = parameterInt("Alert Balloon", 1);
                        eventChaseAlertCommonEvent_ = std::max(0, parameterInt("Alert Common Event", 0));
                        eventChaseAlertSound_ = jString(parameters, "Alert Sound");
                        eventChaseReturnAfter_ = parameterBool("Return After", true);
                        eventChaseReturnWait_ = std::max(0, parameterInt("Return Wait", 180));
                    } else if (name == "YEP_SaveEventLocations") {
                        saveEventLocationsPluginEnabled_ = true;
                    } else if (name == "GALV_VisibilityRange") {
                        visibilityRangePluginEnabled_ = true;
                        visibilityRangeZoomVariable_ =
                            parameterInt("Zoom Variable", 0);
                        visibilityRangeOpacityVariable_ =
                            parameterInt("Opacity Variable", 0);
                    } else if (name == "TitleCommandPosition") {
                        titleCommandLayout_ = {{"offsetX",parameterInt("Offset X",0)},
                            {"offsetY",parameterInt("Offset Y",0)},
                            {"width",std::max(36,parameterInt("Width",240))},
                            {"background",parameterInt("Background",0)}};
                    } else if (name == "YEP_BattleEngineCore") {
                        battleTextOptions_.fullAction = parameterBool("Show Action Text", false);
                        battleTextOptions_.states = parameterBool("Show State Text", false);
                        battleTextOptions_.buffs = parameterBool("Show Buff Text", false);
                        battleTextOptions_.failure = parameterBool("Show Fail Text", false);
                        battleTextOptions_.critical = parameterBool("Show Critical Text", false);
                        battleTextOptions_.miss = parameterBool("Show Miss Text", false);
                        battleTextOptions_.evasion = parameterBool("Show Evasion Text", false);
                        battleTextOptions_.hp = parameterBool("Show HP Text", false);
                        battleTextOptions_.mp = parameterBool("Show MP Text", false);
                        battleTextOptions_.tp = parameterBool("Show TP Text", false);
                        battleFrontActorSpritesEnabled_ =
                            parameterBool("Front Actor Sprite", true);
                        battleVisualEnemySelectEnabled_ =
                            parameterBool("Visual Enemy Select", true);
                        battleSelectHelpWindowEnabled_ =
                            parameterBool("Select Help Window", true);
                        battleEnemySelectBoxEnabled_ =
                            parameterBool("Show Select Box", false);
                        battleActorAnchorX_ = parameterDouble("Default X Anchor", 0.5);
                        battleActorAnchorY_ = parameterDouble("Default Y Anchor", 0.7);
                        battleDamagePopupDurationFrames_ =
                            std::max(1, parameterInt("Popup Duration", 128));
                        battleDamagePopupOverlapRate_ =
                            parameterDouble("Popup Overlap Rate", 0.9);
                        battleDamagePopupNewestBottom_ =
                            parameterBool("Newest Popup Bottom", true);
                        battleActionSpeedFormula_ =
                            jString(parameters, "Action Speed", "agi");
                        if (battleActionSpeedFormula_.empty())
                            battleActionSpeedFormula_ = "agi";
                        enemyAttackAnimationId_ =
                            parameterInt("Enemy Attack Animation", 1);
                    } else if (name == "YEP_X_CriticalControl") {
                        battleCriticalControlEnabled_ = true;
                    } else if (name == "Olivia_OctoBattle") {
                        battleBoostIconsVisible_ = octoParameterBool(
                            "Boost Point Show Icons", true);
                        battleBoostSmallIcons_ = octoParameterBool(
                            "Small Boost Icons", true);
                        battleBoostFilledIcon_ = octoParameterInt(
                            "Boost Point Icon Filled", 160);
                        battleBoostEmptyIcon_ = octoParameterInt(
                            "Boost Point Icon Empty", 161);
                        battleBoostCommand_ = jString(
                            parameters, "Boost Point Boost Command", "Boost");
                        if (battleBoostCommand_.empty()) battleBoostCommand_ = "Boost";
                        const std::string size = jString(parameters, "Boost Icon Size");
                        if (!size.empty()) {
                            try {
                                std::size_t parsed = 0;
                                const double value = std::stod(size, &parsed);
                                if (parsed != size.size() || !std::isfinite(value) ||
                                    value <= 0.0 || value > 1.0)
                                    throw std::invalid_argument("invalid icon size");
                                battleBoostIconSize_ = value;
                            } catch (const std::exception&) {
                                addDiagnostic("Olivia_OctoBattle has an invalid Boost Icon Size setting; using its plugin default.");
                                battleBoostIconSize_ = 0.5;
                            }
                        }
                        // Boost Point mechanics (Olivia.OctoBattle.BoostPoint).
                        // Fallbacks match the plugin's `parameters[...] || default`.
                        battleBpStart_ = std::max(0, octoParameterInt("Boost Point Start Battle", 1));
                        battleBpRegen_ = octoParameterInt("Boost Point Regen", 1);
                        battleBpAlwaysRegen_ = octoParameterBool("Boost Point Always Regen", false);
                        battleBpMaxStored_ = std::max(0, octoParameterInt("Boost Point Maximum Stored", 5));
                        battleBpMaxUse_ = std::max(0, octoParameterInt("Boost Point Maximum Use", 3));
                        battleBpDeathRemoval_ = octoParameterBool("Boost Point Death Removal", true);
                        // Lists are JSON arrays of numeric strings, indexed by the BP in use.
                        const auto numberList = [this, &parameters](const char* key,
                                                                    double fallback) {
                            std::vector<double> values;
                            const std::string text = jString(parameters, key);
                            if (text.empty()) return std::vector<double>{fallback};
                            try {
                                for (const Json& entry : Json::parse(text)) {
                                    const std::string value = entry.is_string()
                                        ? entry.get<std::string>() : entry.dump();
                                    values.push_back(std::stod(value));
                                }
                            } catch (const std::exception&) {
                                addDiagnostic(std::string("Olivia_OctoBattle has an invalid ") +
                                    key + " setting; using its plugin default.");
                                values.clear();
                            }
                            if (values.empty()) values.push_back(fallback);
                            return values;
                        };
                        const auto intList = [&numberList](const char* key) {
                            std::vector<int> values;
                            for (const double v : numberList(key, 0.0))
                                values.push_back(static_cast<int>(v));  // parseInt
                            return values;
                        };
                        battleBpDamageMultipliers_ = numberList("Boost Point Damage Multipliers", 1.0);
                        battleBpDamageAdditions_ = intList("Boost Point Damage Addition");
                        battleBpRepeatMultipliers_ = numberList("Boost Point Repeat Multipliers", 1.0);
                        battleBpRepeatAdditions_ = intList("Boost Point Repeat Addition");
                    } else if (name == "YEP_OptionsCore") {
                        menuOptionStatusWidth_ = std::clamp(parameterInt("StatusWidth", 120), 0, 528);
                        menuOptionAllText_ = jString(parameters, "AllCommand", "All");
                        menuOptionExitText_ = jString(parameters, "ExitCommand", "Exit");
                        menuOptionAllHelp_ = jString(parameters, "AllHelpDesc");
                        menuOptionExitHelp_ = jString(parameters, "ExitHelpDesc");
                        const Json categories = Json::parse(jString(parameters, "OptionsCategories", "[]"));
                        for (const Json& entry : categories) {
                            Json category = entry.is_string() ? Json::parse(entry.get<std::string>()) : entry;
                            if (lower(jString(category,"Name"))=="controls") continue;
                            Json options = Json::array();
                            for (const Json& optionEntry : Json::parse(jString(category, "OptionsList", "[]"))) {
                                Json option = optionEntry.is_string() ? Json::parse(optionEntry.get<std::string>()) : optionEntry;
                                const std::string symbol = jString(option, "Symbol");
                                if (symbol == "gamepadConfig" || symbol == "keyConfig" || symbol == "messageSpeed") continue;
                                options.push_back(std::move(option));
                            }
                            if (lower(jString(category,"Name"))=="general")
                                options.push_back({{"Name","framerate cap"},{"Symbol","framerateCap"},
                                    {"HelpDesc","Limit the frame rate to 30 or 60 FPS."}});
                            category["options"] = std::move(options);
                            menuOptionCategories_.push_back(std::move(category));
                        }
                        // Window_Options.volumeOffset: `OptionsVolumeOffset || 20`.
                        const int step = parameterInt("VolumeOffset", 0);
                        optionVolumeStep_ = step != 0 ? std::clamp(step, 1, 100) : 20;
                    } else if (name == "Olivia_MetaControls") {
                        metaControlsEnabled_ = true;
                    } else if (name == "HIME_PreTitleEvents") {
                        preTitleMapId_ = std::max(0, parameterInt("Pre-Title Map ID", 0));
                    }
                }
            } catch (...) { addDiagnostic("Could not parse js/plugins.js; GALV_EventSpawner will use current-map source events."); }
        }
    }
    if (metaControlsEnabled_) {
        const std::regex globalTag(R"(<(?:Global|Global Meta)>)",std::regex::icase);
        const auto collect = [&](const char* names, std::set<int>& ids) {
            const auto& rows = arrayValue(system_,names);
            for (std::size_t i=1;i<rows.size();++i)
                if (rows[i].is_string() && std::regex_search(rows[i].get<std::string>(),globalTag))
                    ids.insert(static_cast<int>(i));
        };
        collect("switches",globalMetaSwitchIds_);
        collect("variables",globalMetaVariableIds_);
        loadMetaControls();
    }
    writeStartupLog("Game::initialize: loading Tilesets.json and database files.");
    tilesets_ = loadJson(root_ / "data" / "Tilesets.json");
    for (const auto& name : kDatabaseFiles) {
        const fs::path file = root_ / "data" / (name + ".json");
        if (fs::exists(file)) {
            writeStartupLog("Game::initialize: loading " + name + ".json.");
            databases_[name] = loadJson(file);
        }
    }
    const Json& commonEvents = database("CommonEvents");
    switchTriggeredCommonEventIds_.clear();
    if (commonEvents.is_array()) {
        for (std::size_t id = 1; id < commonEvents.size(); ++id) {
            const int trigger = jInt(commonEvents[id], "trigger");
            if (trigger == 1 || trigger == 2)
                switchTriggeredCommonEventIds_.push_back(id);
        }
    }
    const auto& initialParty = system_["partyMembers"];
    if (initialParty.is_array()) for (const auto& actorId : initialParty) {
        try {
            const int id = actorId.get<int>();
            if (id > 0 && std::find(partyActorIds_.begin(), partyActorIds_.end(), id) == partyActorIds_.end())
                partyActorIds_.push_back(id);
        } catch (...) {}
    }
    prepareBattleDisplayNames();
    initialized_ = true;
    titleScreenActive_ = true;
    titleSelection_ = 0;
    testsMenuActive_ = false;
    playTitleBgm();
    addDiagnostic("Loaded game data directly from: " + root_.string());
    addDiagnostic(hasImageAssets()
        ? "PNG image assets found under the configured asset root; files are referenced in place (not copied)."
        : "No PNG image assets found under the configured asset root; placeholder rendering is active.");
    if (jBool(system_, "hasEncryptedImages", false)) addDiagnostic("System.json marks the original images as encrypted; this build expects decrypted PNG files in the configured asset root.");
    addDiagnostic(fs::exists(assetRoot_ / "audio") ? "Audio assets are resolved directly from audio/* as OGG files." : "No audio/ directory found under asset root; audio playback will be silent.");
    addDiagnostic("Asset root: " + assetRoot_.string());
    addDiagnostic("This build expects user-supplied decrypted PNG/OGG assets; encrypted RPGMVP/RPGMA files are not loaded.");
#if TERMINA_VITA
    std::error_code layoutError;
    canonicalImageLayout_ = fs::is_directory(assetRoot_ / "img", layoutError) && !layoutError;
    prepareBattleCommonFrames();
#endif
    writeStartupLog("Game::initialize: game data ready; title screen initialized.");
}

bool Game::titleContinueAvailable() const {
    if (!savefilesScanned_) refreshSavefiles();
    return std::any_of(savefiles_.begin(),savefiles_.end(),[](const SavefileInfo& info){return info.valid;});
}

void Game::prepareBattleCommonFrames() {
    battleCommonFrameCache_.clear();
    std::map<int, int> frequency;
    for (const Json& troop : database("Troops"))
        for (const Json& page : arrayValue(troop, "pages"))
            for (const Json& command : arrayValue(page, "list"))
                if (jInt(command, "code") == 117)
                    ++frequency[intAt(objectValue(command, "parameters"), 0)];
    // Include nested helpers, but visit once to handle recursive event graphs.
    std::set<int> visited;
    std::vector<int> pending;
    for (const auto& entry : frequency) pending.push_back(entry.first);
    while (!pending.empty()) {
        const int id = pending.back(); pending.pop_back();
        if (id <= 0 || !visited.insert(id).second) continue;
        const Json& list = arrayValue(arrayAt(database("CommonEvents"), id), "list");
        for (const Json& command : list) if (jInt(command, "code") == 117) {
            const int child = intAt(objectValue(command, "parameters"), 0);
            frequency[child] += std::max(1, frequency[id]);
            pending.push_back(child);
        }
    }
    std::vector<std::pair<int, int>> ordered(frequency.begin(), frequency.end());
    std::stable_sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) {
        return a.second > b.second;
    });
    std::size_t cachedCommands = 0;
    for (const auto& [id, count] : ordered) {
        (void)count;
        if (id <= 0) continue;
        const Json& list = arrayValue(arrayAt(database("CommonEvents"), id), "list");
        if (list.size() < 128 || cachedCommands + list.size() > 24000) continue;
        // Large Choices rewrites a frame's list; keep those frames independent.
        if (std::any_of(list.begin(), list.end(), [](const Json& command) {
                return jInt(command, "code") == 102;
            })) continue;
        battleCommonFrameCache_.emplace(id, EventFrame{list, 0, id});
        cachedCommands += list.size();
    }
    std::cout << "[battle-event-cache] frames=" << battleCommonFrameCache_.size()
        << " commands=" << cachedCommands << std::endl;
}

EventFrame Game::takeCommonEventFrame(int id) {
    const Json& list = arrayValue(arrayAt(database("CommonEvents"), id), "list");
    const auto cached = battleCommonFrameCache_.find(id);
    if (cached != battleCommonFrameCache_.end() && cached->second &&
        cached->second->list.size() == list.size()) {
        EventFrame frame = std::move(*cached->second);
        cached->second.reset();
        frame.pc = 0;
        frame.choiceBranches.clear();
        return frame;
    }
    return EventFrame{list, 0, id};
}

void Game::recycleCommonEventFrame(EventFrame& frame) {
    const auto cached = battleCommonFrameCache_.find(frame.commonEventId);
    if (cached != battleCommonFrameCache_.end() && !cached->second) {
        frame.pc = 0;
        frame.choiceBranches.clear();
        cached->second.emplace(std::move(frame));
    }
}

void Game::recycleRunnerFrames(EventRunner& runner) {
    for (EventFrame& frame : runner.stack) recycleCommonEventFrame(frame);
    runner.stack.clear();
}

void Game::playTitleBgm() {
    const Json& bgm = objectValue(system_, "titleBgm");
    const std::string name = jString(bgm, "name");
    if (name.empty()) return;
    AudioCue cue;
    cue.category = "bgm";
    cue.name = name;
    cue.volume = std::clamp(jInt(bgm, "volume", 90), 0, 100);
    cue.pitch = std::clamp(jInt(bgm, "pitch", 100), 50, 150);
    cue.pan = std::clamp(jInt(bgm, "pan", 0), -100, 100);
    audioCues_.push_back(std::move(cue));
}

void Game::startDemo(bool battle) {
    resetNewGameState();
    pluginState_["playerTransparent"] = false;
    demoActive_ = true;
    saveEnabled_ = false;
    preTitleActive_ = false;
    titleScreenActive_ = false;
    battle_ = BattleState{};
    animations_.clear();
    battleAnimationQueueFrames_ = 0;
    // Use real actor/class/equipment and skill rows. Only session state is seeded.
    partyActorIds_ = {1, 4, 5, 13};
    for (int id : partyActorIds_) {
        ActorRuntime& actor = actorState(id);
        actor.hp = actorParam(id, 0) * 3 / 4;
        actor.mp = actorParam(id, 1);
        const Json& skills = database("Skills");
        int learned = 0;
        for (std::size_t i = 3; i < skills.size() && learned < 16; ++i)
            if (jInt(skills[i], "stypeId") == 1 && !jString(skills[i], "name").empty()) {
                actor.skills.insert(static_cast<int>(i));
                ++learned;
            }
    }
    for (const char* category : {"Items", "Weapons", "Armors"}) {
        const Json& data = database(category);
        auto& inventory = std::string(category) == "Items" ? itemCounts_ :
            std::string(category) == "Weapons" ? weaponCounts_ : armorCounts_;
        for (std::size_t i = 1; i < data.size() && i <= 100; ++i)
            if (data[i].is_object() && !jString(data[i], "name").empty()) inventory[i] = 5;
    }
    gold_ = 999;
    // A real backdrop without map autoruns. Demos are scene fixtures, not saves.
    map_ = MapData{};
    map_.id = 5;
    map_.width = map_.height = 1;
    map_.raw = {{"battleback1Name", ""}, {"battleback2Name", ""}};
    runners_.clear();
    pendingRunners_.clear();
    setSwitchValue(625, true); // Already-met Woodsman branch, from the original troop.
    if (battle) {
        // MV writes these two fields in the map header. Avoid parsing every
        // map event just to obtain a demo backdrop; fall back for other layouts.
        std::ifstream input(root_ / "data" / "Map005.json", std::ios::binary);
        std::array<char, 4096> buffer{};
        input.read(buffer.data(), buffer.size());
        const std::string prefix(buffer.data(), static_cast<std::size_t>(input.gcount()));
        static const std::regex backdrops(R"rx("battleback([12])Name"\s*:\s*("(?:\\.|[^"\\])*"))rx");
        int found = 0;
        for (std::sregex_iterator it(prefix.begin(), prefix.end(), backdrops), end; it != end; ++it) {
            map_.raw["battleback" + (*it)[1].str() + "Name"] = Json::parse((*it)[2].str());
            ++found;
        }
        if (found != 2) {
            const Json map = loadJson(root_ / "data" / "Map005.json");
            map_.raw["battleback1Name"] = jString(map, "battleback1Name");
            map_.raw["battleback2Name"] = jString(map, "battleback2Name");
        }
        EventRunner runner;
        runner.serial = nextRunnerSerial_++;
        runner.mapId = map_.id;
        startBattle(runner, 2, true, true);
    } else {
        menuPage_ = MenuPage::Root;
        menuSelection_ = menuStage_ = menuActorIndex_ = 0;
    }
}

void Game::startSceneProbe(int mapId, int x, int y, bool hidePlayer,
                           const std::vector<int>& switchesOn,
                           const std::vector<int>& lightsOn) {
    startNewGameAtMapForTesting(mapId, x, y);
    saveEnabled_ = false;
    debug_.day = 1;
    debug_.time = 0;
    debugApplyClock();
    pluginState_["nativeSceneProbe"] = true;
    // Unpopulated scene captures (e.g. LiveArea art) keep the camera on this
    // tile while hiding the player sprite, as MV's Change Transparency does.
    if (hidePlayer) pluginState_["playerTransparent"] = true;
    // Authored page states (e.g. lit candles) selected by ordinary switches.
    for (const int id : switchesOn) setSwitchValue(id, true);
    // ID-tagged Terrax lights start off; run the same command events use.
    EventRunner runner;
    runner.mapId = map_.id;
    for (const int id : lightsOn) executePluginCommand(runner, "Light on " + std::to_string(id));
}

void Game::setEffectsProfilePhase(int phase) {
#if TERMINA_ENABLE_DEBUG_TOOLS
    if (phase == 0) {
        startSceneProbe(114, 40, 18);
        runners_.clear();
        pendingRunners_.clear();
        switchTriggeredCommonEventIds_.clear();
    }
    EventRunner runner;
    executePluginCommand(runner, "eraseFilter");
    screenPictures().erase("99");
    if (phase == 1 || phase == 4) {
        screenPictures()["99"] = {{"name","prehevil_fog1"},{"opacity",100},
            {"scaleX",100},{"scaleY",100},{"tone",{90,90,90,0}}};
    }
    if (phase == 2 || phase == 4) {
        executePluginCommand(runner, "createFilter SATURATION adjustment 0");
        executePluginCommand(runner, "setFilter SATURATION 1 0.8 1.2 1.05 1 1 1 1");
        executePluginCommand(runner, "createFilter OLDTIME oldfilm 0");
        executePluginCommand(runner, "setFilter OLDTIME 0 0.04 0");
        executePluginCommand(runner, "createFilter MOTION motionblur 0");
        executePluginCommand(runner, "setFilter MOTION 1 1");
    }
    if (phase == 3 || phase == 4) {
        executePluginCommand(runner, "createFilter GODRAY godray 2 screen");
        executePluginCommand(runner, "setFilter GODRAY 0 0.4 2.5 1");
        executePluginCommand(runner, "createFilter REFLECT reflection-m 2");
        executePluginCommand(runner, "createFilter ZOOM zoomblur 2");
        executePluginCommand(runner, "setFilter ZOOM 425 320 230 0.5");
    }
    if (phase == 4) {
        executePluginCommand(runner, "createFilter RGB rgbsplit 0");
        executePluginCommand(runner, "setFilter RGB 3 3");
    }
#else
    (void)phase;
#endif
}

void Game::startAuthoredFilterProfile(int phase) {
#if TERMINA_ENABLE_DEBUG_TOOLS
    // Reproduce the heartbeat at each authored call site without changing a save
    // or advancing the surrounding cutscene into dialogue, battle, or transfer.
    constexpr int maps[][3] = {{111, 19, 27}, {127, 54, 21}, {134, 35, 55}};
    const auto& location = maps[phase];
    startSceneProbe(location[0], location[1], location[2]);
    runners_.clear();
    pendingRunners_.clear();
    setSwitchValue(3400, true); // Filter Effects option
    setSwitchValue(3399, false);
    setVariableValue(800, phase == 0 ? 8 : 0); // Temple's Daan camera target
    startReservedCommonEvent(370);
#else
    (void)phase;
#endif
}

void Game::repeatAuthoredFilterPulse(bool allowMovement) {
#if TERMINA_ENABLE_DEBUG_TOOLS
    if (switchValue(3399)) {
        const auto pending = pendingRunners_.size();
        startReservedCommonEvent(457);
        // Authored callers are cutscenes. Only this benchmark overlaps the
        // unmodified pulse with movement by running it in parallel.
        if (allowMovement && pendingRunners_.size() > pending) pendingRunners_.back().parallel = true;
    }
#else
    (void)allowMovement;
#endif
}

std::array<int, 3> Game::startSprintProfile(int mapId, bool lighting, bool footsteps, bool authoredFilters) {
#if TERMINA_ENABLE_DEBUG_TOOLS
    startSceneProbe(mapId, 1, 1);
    runners_.clear();
    pendingRunners_.clear();
    switchTriggeredCommonEventIds_.clear();
    const int centerX = map_.width / 2, centerY = map_.height / 2;
    std::vector<bool> blocked(static_cast<std::size_t>(map_.width) * map_.height);
    for (const auto& event : map_.runtimeEvents) {
        const auto* page = event.active ? activePage(event) : nullptr;
        if (page && map_.valid(event.x(), event.y()) &&
            (jInt(*page, "trigger") == 1 || jInt(*page, "trigger") == 2 ||
             (jInt(*page, "priorityType") == 1 && !jBool(*page, "through"))))
            blocked[static_cast<std::size_t>(event.y()) * map_.width + event.x()] = true;
    }
    // Pick a long, unobstructed lane near the center, and reuse it for each mode.
    int bestScore = std::numeric_limits<int>::min();
    std::array<int, 3> lane{};
    int laneY = 0;
    for (int dy = 0; dy <= 1; ++dy) {
        const int dx = 1 - dy;
        for (int y = 1; y < map_.height - 1; ++y) for (int x = 1; x < map_.width - 1; ++x) {
            if (blocked[static_cast<std::size_t>(y) * map_.width + x]) continue;
            int length = 0;
            while (length < 24 && mapPassable(*this, x + dx * length, y + dy * length, dx, dy)) {
                const int nx = x + dx * (length + 1), ny = y + dy * (length + 1);
                if (blocked[static_cast<std::size_t>(ny) * map_.width + nx]) break;
                ++length;
            }
            if (length < 8) continue;
            const int score = length * 4 - std::abs(x + dx * length / 2 - centerX)
                - std::abs(y + dy * length / 2 - centerY);
            if (score <= bestScore) continue;
            bestScore = score;
            lane = {dy ? y : x, (dy ? y : x) + length, dy};
            laneY = dy ? x : y;
        }
    }
    if (bestScore == std::numeric_limits<int>::min())
        throw std::runtime_error("No passable sprint profile lane for map " + std::to_string(mapId));
    playerX_ = playerMotionFromX_ = lane[2] ? laneY : lane[0];
    playerY_ = playerMotionFromY_ = lane[2] ? lane[0] : laneY;
    synchronizePartyFollowers();
    pluginState_["lighting"]["enabled"] = lighting && map_.terraxLightingAuthored;
    pluginState_["footstepsEnabled"] = footsteps;
    if (authoredFilters) {
        // The lane was checked against map passage and initial event
        // positions. Ignore wandering blockers and map triggers in this
        // disposable run so a combat encounter cannot interrupt sampling.
        pluginState_["sprintFilterProbe"] = true;
        playerThrough_ = true;
        setSwitchValue(3400, true);
        setSwitchValue(3399, false);
        setVariableValue(800, mapId == 111 ? 8 : 0);
        startReservedCommonEvent(370);
    }
    return lane;
#else
    (void)mapId; (void)lighting; (void)footsteps; (void)authoredFilters;
    return {};
#endif
}

void Game::activateEnGarde() {
    if(titleScreenActive_ || battle_.active || dialogue_.visible || menuPage_!=MenuPage::Closed ||
       partyActorIds_.empty() || variableValue(2729)!=0 || switchValue(4180))return;
    const int id=partyActorIds_.front();
    if(!evaluateCondition(Json::array({4,id,3,146}),0))return;
    if(actorState(id).hp<=0 || switchValue(1041))return;
    startReservedCommonEvent(570);
}

bool Game::debugToolsEnabled() const { return TERMINA_ENABLE_DEBUG_TOOLS != 0; }

void Game::startSkillTest(int index) {
#if TERMINA_ENABLE_DEBUG_TOOLS
    if(index==6 || index==7) {
        // Vita's bounded CPU heap cannot hold two parsed game databases.
        // Tests own this disposable state, then reload pristine data before UI resumes.
        std::string failure;
        skillTestActive_=false;demoActive_=true;saveEnabled_=false;
        try {
            if(index==6)verifyBlankSoulForTesting();else verifySpellCostsForTesting();
        } catch(const std::exception& error) { failure=error.what(); }
        runners_.clear();pendingRunners_.clear();battleCommonFrameCache_.clear();
        labelsCache_.clear();equipmentSlotCache_.clear();battle_=BattleState{};
        actors_.clear();partyActorIds_.clear();map_=MapData{};databases_.clear();
        initialize();
        startSceneProbe(140,26,30);
        runners_.clear();pendingRunners_.clear();dialogue_=Dialogue{};
        for(auto& event:map_.runtimeEvents)event.active=false;
        skillTestActive_=true;demoActive_=true;saveEnabled_=false;battle_.result=-1;
        dialogue_.visible=true;
        dialogue_.lines={failure.empty()?"PASS":"FAIL",failure.empty()?
            (index==6?"Blank soul purchases, Diagnosis, cures and resurrection verified.":
             "Rev requirements, spending, refunds and First/Double spells verified."):failure,
            "Start / Circle: return to title."};
        return;
    }
    startSceneProbe(140,26,30);
    runners_.clear();pendingRunners_.clear();dialogue_=Dialogue{};
    for(auto& event:map_.runtimeEvents)event.active=false;
    skillTestActive_=true;demoActive_=true;saveEnabled_=false;battle_.result=-1;
    partyActorIds_={3,5};
    actorState(3).skills.insert(146);setSwitchValue(1041,false);
    const auto check=[](bool ok,const char* why){if(!ok)throw std::runtime_error(why);};
    const auto common=[&](int id,int frames) {
        EventRunner runner;runner.active=true;runner.mapId=map_.id;
        runner.stack.emplace_back(database("CommonEvents")[id]["list"],0);
        for(int f=0;f<frames && runner.active;++f)tickRunner(runner,1.0/60.0);
    };
    const auto command=[&](int code,Json parameters) {
        EventRunner runner;EventFrame frame;
        executeCommand(runner,frame,Json{{"code",code},{"parameters",std::move(parameters)}});
    };
    std::string detail;
    try {
        if(index==0) {
            partyActorIds_={1};auto& actor=actorState(1);actor.maxHpOverride=1000;actor.hp=1000;
            actor.skills.insert(450);setSwitchValue(246,true);setSwitchValue(37,false);setVariableValue(2101,1);
            common(530,240);
            check(actor.hp==850,"Blood sacrifice must cost 150 HP");
            check(variableValue(2087)==1,"Blood sacrifice must mark this circle used");
            detail="Original ritual: 150 HP spent; circle recorded.";
        } else if(index==1) {
            activateEnGarde();tickRunners(1.0/60.0);tickRunners(1.0/60.0);
            check(switchValue(4180) && switchValue(4140),"En garde must arm attack and cooldown");
            common(571,120);
            check(variableValue(2729)==0 && !switchValue(4180),"En garde cooldown must expire");
            detail="En garde armed. Triangle / E activates it; cooldown applies.";
        } else if(index==2) {
            actorState(3).skills.insert(447);setVariableValue(1841,1);setVariableValue(1861,3);
            actorState(5).skills.insert(682);
            common(505,20);
            check(actorState(3).skills.count(682)!=0,"Spice forge must assign chosen first spell to the selected actor");
            check(actorState(5).skills.count(682)==0,"Spice forge must remove old party assignments");
            setVariableValue(1841,2);common(505,20);
            check(actorState(3).skills.count(704) && !actorState(3).skills.count(682),"Double spice must replace the first spell");
            setVariableValue(1841,3);common(505,20);
            check(actorState(3).skills.count(722) && !actorState(3).skills.count(704),"Greater spice must replace the double spell");
            check(battleSkillMpCost(3,database("Skills")[722])<battleSkillMpCost(3,database("Skills")[704]),"Greater spell must have reduced Mind cost");
            detail="First / double / greater assignments and Mind costs verified.";
        } else if(index==3) {
            setSwitchValue(4819,true);setSwitchValue(4818,false);setSwitchValue(202,false);
            setVariableValue(1898,1);actorState(3).exp=1000;
            common(125,1000);check(actorState(3).exp<1000,"Normal metabolism must advance hunger");
            actorState(3).skills.insert(454);actorState(3).exp=1000;
            common(125,1000);check(actorState(3).exp==1000,"Slow metabolism must delay hunger");
            common(125,3100);check(actorState(3).exp<1000,"Slow metabolism must still advance hunger eventually");
            detail="Original hunger event: normal eats sooner; slow still advances later.";
        } else if(index==4) {
            startEndingATest();skillTestActive_=true;
            for(int id:partyActorIds_){actorState(id).states.clear();actorState(id).equips.fill(0);}
            for(std::size_t i=0;i<partyActorIds_.size();++i) {
                const int id=partyActorIds_[i];auto& actor=actorState(id);
                actor.paramPlus[6]+=(i==0?19:i==1?20:21)-actorParam(id,6);
            }
            return;
        } else {
            const int base=actorParam(3,4),other=actorParam(5,2);
            actorState(3).skills.insert(444);setVariableValue(1996,0);
            common(467,12);check(actorState(3).states.count(199) && actorParam(3,4)>base,"La Danse Macabre must increase magic attack");
            const int first=actorParam(3,4);common(467,12);
            check(actorState(3).states.count(200) && actorParam(3,4)>first,"Dance must ramp on later turns");
            common(467,12);check(actorState(3).states.count(201),"Dance must reach final stage");
            const int attack=actorParam(3,2);setVariableValue(4000,3);
            command(317,Json::array({1,4000,2,0,0,1}));
            check(actorParam(3,2)==attack+1 && actorParam(5,2)==other,"Latent-style stat upgrades must affect only selected actor/stat");
            for(int param:{0,1,3,4,5,6,7}) {
                const auto before=actorState(3).paramPlus;
                const auto partner=actorState(5).paramPlus;
                command(317,Json::array({1,4000,param,0,0,1}));
                for(int p=0;p<8;++p)check(actorState(3).paramPlus[p]==before[p]+(p==param?1:0),"Stat upgrade changed the wrong parameter");
                check(actorState(5).paramPlus==partner,"Stat upgrade leaked to another party member");
            }
            detail="Dance ramps through all 3 stages; targeted permanent +1 ATK works.";
        }
        dialogue_.lines={"PASS",detail,"Start / Circle: return to title."};
    } catch(const std::exception& error) {
        dialogue_.lines={"FAIL",error.what(),"Start / Circle: return to title."};
    }
    runners_.clear();pendingRunners_.clear();dialogue_.visible=true;
#else
    (void)index;
#endif
}

void Game::startVideoTest() {
    startSceneProbe(50,56,47);
    runners_.clear();pendingRunners_.clear();dialogue_=Dialogue{};
    demoActive_=true;videoTest_=true;saveEnabled_=false;
    playerDirection_=8;battle_=BattleState{};
    setSwitchValue(1540,true); // Original "Video files" option: on.
    setSelfSwitchValue(selfKey(50,174,"A"),true); // Reel already inserted.
    setSelfSwitchValue(selfKey(50,174,"B"),false);
    refreshEventPages();
    if(const auto* projector=findRuntimeEvent(174))startEvent(*projector,0);
}

void Game::finishVideo(std::uint64_t serial,const std::string& error) {
    if(!videoActive_ || serial!=videoSerial_)return;
    videoActive_=false;
    if(!error.empty())addDiagnostic("Movie "+videoName_+": "+error);
}

void Game::startEndingATest() {
    startNewGameAtMapForTesting(140,26,30);
    runners_.clear();pendingRunners_.clear();dialogue_=Dialogue{};
    playerDirection_=8;
    pluginState_["playerTransparent"]=false;
    partyActorIds_={3,5,15,13}; // Marina leads Abella, Olivia and Marcoh.
    setVariableValue(1422,2);
    setSwitchValue(495,true);setSwitchValue(242,true);setSwitchValue(240,true);
    setSwitchValue(246,false);setSwitchValue(239,false);
    for(int id:{4,19,29,35})weaponCounts_[id]=4;
    for(int id:{86,97,62,79,27,65})armorCounts_[id]=4;
    for(int id:partyActorIds_) {
        auto& actor=actorState(id);actor.states.clear();actor.equips.fill(0);
        actor.skills.insert(150); // The real player Black orb, with normal MP cost.
        int weapon=0,attack=-1;
        for(const auto& entry:menuEquipmentEntries(id,0)) {
            // Meat grinder's real three-hit attack outranks single-hit ATK.
            const int value=entry.id==19?10000:intAt(arrayValue(arrayAt(database("Weapons"),entry.id),"params"),2);
            if(entry.id>0 && value>attack){attack=value;weapon=entry.id;}
        }
        if(weapon>0)changeMenuEquipment(id,0,weapon);
        const auto slots=menuEquipSlots(id);int accessory=0;
        for(std::size_t slot=1;slot<slots.size();++slot) {
            const int item=slots[slot]==3?97:slots[slot]==4?86:slots[slot]==6?65:
                slots[slot]==5?std::array<int,3>{62,79,27}[std::min(accessory++,2)]:0;
            if(item>0)changeMenuEquipment(id,static_cast<int>(slot),item);
        }
        actor.hp=actorParam(id,0);actor.mp=actorParam(id,1);
    }
    for(int id:{10,28,67,134,335,38,74})itemCounts_[id]=99;
    synchronizePartyFollowers();
    demoActive_=true;endingATest_=true;saveEnabled_=false;
    setSwitchValue(202,true);setSwitchValue(410,true);setSwitchValue(3259,true);
    setSwitchValue(4818,false); // Normal, not Maso-mode Logic troop.
    pluginState_["battleBgm"]={{"name","Unknowable"},{"volume",90},{"pitch",100},{"pan",0}};
    const auto* event=findRuntimeEvent(19);
    if(!event)throw std::runtime_error("Ending A Logic controller is missing");
    const auto& list=event->data["pages"][0]["list"];
    std::size_t battleCommand=0;
    for(;battleCommand<list.size();++battleCommand)
        if(jInt(list[battleCommand],"code")==301 && intAt(arrayValue(list[battleCommand],"parameters"),1)==191)break;
    if(battleCommand==list.size())throw std::runtime_error("Ending A Logic battle command is missing");
    EventRunner runner;runner.serial=nextRunnerSerial_++;runner.mapId=140;runner.eventId=19;
    runner.stack.emplace_back(list,battleCommand+1);
    startBattle(runner,191,false,false);
    runners_.push_back(std::move(runner));
}

void Game::startRitualCorpseSceneProbe() {
    constexpr int mapId = 5, circleEventId = 146;
    constexpr int centerX = 21, centerY = 59;
    constexpr int corpseSourceEventId = 18;

    startSceneProbe(mapId, centerX - 2, centerY);
    runners_.clear();
    pendingRunners_.clear();
    dialogue_ = Dialogue{};
    switches_.clear();
    variables_.clear();
    selfSwitches_.clear();
    itemCounts_.clear();
    switchTriggeredCommonEventIds_.clear();
    for (auto& commonEvent : databases_["CommonEvents"])
        if (commonEvent.is_object()) commonEvent["trigger"] = 0;
    for (auto& event : map_.runtimeEvents)
        event.active = event.id() >= 138 && event.id() <= circleEventId;
    for (int id : {1401, 3201, 3202, 3203, 4021, 4022, 4023})
        setSwitchValue(id, false);
    setSwitchValue(1421, true);
    setSwitchValue(281, true);
    itemCounts_[207] = 1;
    refreshEventPages();
    if (spawnMapId_ != 28)
        throw std::runtime_error(
            "The ritual corpse probe requires GALV_EventSpawner Map028 templates.");

    EventRunner spawner;
    spawner.mapId = mapId;
    spawner.eventId = circleEventId;
    executeScript(spawner, "Galv.SPAWN.overlap = 'chars';");
    executeScript(spawner, "Galv.SPAWN.event(18,21,59);");
    const int corpseId = lastSpawnEventId_;
    refreshEventPages();
    const MapEvent* corpse = findRuntimeEvent(corpseId);
    const Json* corpsePage = corpse ? activePage(*corpse) : nullptr;
    if (!corpse || !corpse->spawned || !corpse->active ||
        corpse->x() != centerX || corpse->y() != centerY || !corpsePage ||
        jString(objectValue(*corpsePage, "image"), "characterName") !=
            "%mercenary2" ||
        jInt(*corpsePage, "priorityType") != 0)
        throw std::runtime_error(
            "GALV did not spawn the configured dead mercenary on the ritual circle.");

    playerX_ = centerX - 2;
    playerY_ = centerY;
    playerDirection_ = 6;
    interact();
    for (int frame = 0; frame < 10000; ++frame) {
        if (dialogue_.visible && dialogue_.choicesVisible) break;
        if (dialogue_.visible) resumeDialogue();
        update(1.0 / 60.0, 0, 0, false, false, 0);
    }
    if (!dialogue_.visible || !dialogue_.choicesVisible ||
        dialogue_.choices.empty() ||
        dialogue_.choices[0].find("Draw the sigil") == std::string::npos ||
        !dialogue_.choiceEnabled[0])
        throw std::runtime_error(
            "The Map005 ritual probe did not reach the enabled sigil choice.");
    dialogue_.selectedChoice = 0;
    resumeDialogue();
    update(1.0 / 60.0, 0, 0, false, false, 0);

    bool finished = false;
    for (int frame = 0; frame < 10000; ++frame) {
        if (dialogue_.visible && dialogue_.choicesVisible) {
            const auto leaveChoice = std::find(
                dialogue_.choices.begin(), dialogue_.choices.end(), "Leave");
            if (leaveChoice == dialogue_.choices.end())
                throw std::runtime_error(
                    "The Map005 ritual probe opened an unexpected choice list.");
            dialogue_.selectedChoice = static_cast<int>(std::distance(
                dialogue_.choices.begin(), leaveChoice));
            resumeDialogue();
        } else if (dialogue_.visible) {
            resumeDialogue();
        }
        if (runners_.empty() && pendingRunners_.empty() &&
            !dialogue_.visible) {
            finished = true;
            break;
        }
        update(1.0 / 60.0, 0, 0, false, false, 0);
    }
    if (!finished || !switchValue(3201))
        throw std::runtime_error(
            "The Map005 ritual probe did not finish drawing Gro-goroth.");
    refreshEventPages();
    for (int id = 138; id <= circleEventId; ++id) {
        const MapEvent* event = findRuntimeEvent(id);
        const Json* page = event ? activePage(*event) : nullptr;
        if (!event || !event->active || !page ||
            jString(objectValue(*page, "image"), "characterName") != "!iki11")
            throw std::runtime_error(
                "The Map005 ritual probe did not activate all sigil cells.");
    }

    auto corpsePosition = std::find_if(
        map_.runtimeEvents.begin(), map_.runtimeEvents.end(),
        [corpseId](const MapEvent& event) { return event.id() == corpseId; });
    auto circlePosition = std::find_if(
        map_.runtimeEvents.begin(), map_.runtimeEvents.end(),
        [](const MapEvent& event) { return event.id() == 138; });
    if (corpsePosition == map_.runtimeEvents.end() ||
        circlePosition == map_.runtimeEvents.end())
        throw std::runtime_error(
            "The Map005 ritual probe lost the corpse or sigil events.");
    // Keep the corpse earlier in insertion order to exercise the equal-Y draw-order bug.
    if (corpsePosition > circlePosition)
        std::rotate(circlePosition, corpsePosition,
            std::next(corpsePosition));

    playerX_ = centerX - 3;
    playerY_ = centerY;
    playerMotionActive_ = false;
    playerMovementInputActive_ = false;
    playerMovementStartPending_ = false;
    playerMotionFromX_ = playerX_;
    playerMotionFromY_ = playerY_;
    saveEnabled_ = false;
    pluginState_["nativeSceneProbe"] = true;
}

void Game::startNewGame() {
    demoActive_ = false;
    resetNewGameState();
    selectSavefileForNewGame();
    loadMap(jInt(system_, "startMapId", 1), jInt(system_, "startX"), jInt(system_, "startY"), 2);
    titleScreenActive_ = false;
}

void Game::startNewGameAtMapForTesting(int mapId, int x, int y) {
    if (mapId <= 0) throw std::invalid_argument("Start map ID must be positive.");
    const std::string filename = "Map" +
        (mapId < 10 ? std::string("00") : mapId < 100 ? std::string("0") : std::string()) +
        std::to_string(mapId) + ".json";
    if (!fs::exists(root_ / "data" / filename))
        throw std::runtime_error("Cannot start new game: map " + std::to_string(mapId) + " does not exist.");
    resetNewGameState();
    // Disposable direct-map fixtures bypass the authored command that reveals
    // the player after character selection.
    pluginState_["playerTransparent"] = false;
    // Direct map starts skip Map155's character-selection event; carry the default party leader's
    // selection flag so map events with character-specific pages can still run their authored routes.
    constexpr std::array<std::pair<int, int>, 8> selectionSwitches{{
        {1, 246}, {3, 242}, {4, 243}, {5, 244},
        {6, 2401}, {15, 2402}, {13, 2403}, {14, 2404}
    }};
    if (!partyActorIds_.empty()) {
        const int leaderId = partyActorIds_.front();
        const auto selection = std::find_if(
            selectionSwitches.begin(), selectionSwitches.end(),
            [leaderId](const auto& entry) { return entry.first == leaderId; });
        if (selection != selectionSwitches.end())
            setSwitchValue(selection->second, true);
    }
    loadMap(mapId, x, y, 2);
    titleScreenActive_ = false;
}

void Game::resetNewGameState() {
    titleReturnFadeFrames_=0;endingLogoAutoReturn_=false;endingLogoHoldFrames_=0;
    mode7Demo_ = false;
    endingATest_ = false;
    videoTest_=false;videoActive_=false;videoName_.clear();
    gameOverActive_=gameOverReturning_=false;gameOverFrames_=0;
    resetMapGab();
    preTitleReturnPending_ = false;
    titleNewGameTransitionPending_ = false;
    titleNewGameFadeComplete_ = false;
    automaticMapEventIndexDirty_ = true;
    eventPageConditionsDirty_ = true;
    dirtyEventPageIds_.clear();
    for (const char* category : {"bgm", "bgs", "me"}) {
        AudioCue cue;
        cue.action = "fade";
        cue.category = category;
        cue.durationSeconds = 0.8;
        audioCues_.push_back(std::move(cue));
    }
    switches_.clear();
    variables_.clear();
    selfSwitches_.clear();
    for (EventRunner& runner : runners_) recycleRunnerFrames(runner);
    for (EventRunner& runner : pendingRunners_) recycleRunnerFrames(runner);
    runners_.clear();
    pendingRunners_.clear();
    dialogue_ = Dialogue{};
    actors_.clear();
    characterSelectionBeforeName_.reset();
    partyFollowers_.clear();
    itemCounts_.clear();
    weaponCounts_.clear();
    armorCounts_.clear();
    savedEventLocations_.clear();
    gold_ = 0;
    stepCount_ = 0;
    playTimeSeconds_ = 0.0;
    saveCount_ = 0;
    fileScene_ = FileSceneState{};
    timerRemainingSeconds_ = -1.0;
    timerFrames_ = 0;
    variables_[2714] = 0;
    partyActorIds_.clear();
    const auto& initialParty = system_["partyMembers"];
    if (initialParty.is_array()) for (const auto& actorId : initialParty) {
        try {
            const int id = actorId.get<int>();
            if (id > 0 && std::find(partyActorIds_.begin(), partyActorIds_.end(), id) == partyActorIds_.end())
                partyActorIds_.push_back(id);
        } catch (...) {}
    }
    pluginState_ = Json{{"playerTransparent", jBool(system_, "optTransparent", false)}};
    playerMoveRoute_ = Json{};
    playerRouteIndex_ = 0;
    playerRouteWaitSeconds_ = 0.0;
    playerRouteMoveAccumulator_ = 0.0;
    playerRouteActive_ = false;
    playerThrough_ = false;
    pendingTransfer_.reset();
    moveSpeed_ = 4.0;
    moveAccumulator_ = 0.0;
    playerAnimationAccumulator_ = 0.0;
    playerPattern_ = 1;
    playerSprintAnimationActive_ = false;
    sprintStamina_ = kSprintStaminaMaximum;
    sprintMeterFadeRemaining_ = 0.0;
    sprintMeterFadeStartOpacity_ = 200;
    sprintMeterFadeActive_ = false;
    recovering_ = false;
    sprintMovementActive_ = false;
    shiftPressed_ = false;
    menuPage_ = MenuPage::Closed;
    menuMoveXLast_ = 0;
    synthesisMenuCache_.reset();
    zoom_ = 1.0;
    zoomPivotX_ = zoomTargetPivotX_ = kRuntimeViewportWidth * 0.5;
    zoomPivotY_ = zoomTargetPivotY_ = kRuntimeViewportHeight * 0.5;
    zoomTargetScale_ = 1.0;
    zoomFrameRemainder_ = 0.0;
    zoomDurationRemaining_ = 0;
    dashingEnabled_ = true;
    saveEnabled_ = true;
    menuEnabled_ = true;
    encountersEnabled_ = true;
    formationEnabled_ = true;
    disabledChoices_.clear();
    choiceTextOverrides_.clear();
    spawnOverlapMode_ = "none";
    // The source map is plugin configuration, not per-playthrough state.
    // Clearing it made Galv spawns clone unrelated events from the current map
    // instead, losing continuations such as the bonesaw's final screen tint.
    lastSpawnEventId_ = 0;
    inputPressed_.clear();
    applyMetaControls();
}

bool Game::startPreTitle() {
    if (preTitleMapId_ <= 0) return false;
    char filename[16];
    std::snprintf(filename, sizeof filename, "Map%03d.json", preTitleMapId_);
    if (!fs::exists(root_ / "data" / filename)) {
        addDiagnostic("HIME_PreTitleEvents map " + std::to_string(preTitleMapId_) +
            " does not exist; showing the title screen directly.");
        return false;
    }
    // Scene_PretitleMap.initialize: DataManager.setupNewGame(), then
    // $gamePlayer.reserveTransfer(MapID, 0, 0). The title BGM is not started
    // until the map's events return to the title (command 354).
    audioCues_.clear();
    resetNewGameState();
    loadMap(preTitleMapId_, 0, 0, 2);
    titleScreenActive_ = false;
    preTitleActive_ = true;
    return true;
}

void Game::startGameOver() {
    if(gameOverActive_)return;
    endingLogoAutoReturn_=map_.id==161;
    endingLogoHoldFrames_=0;titleReturnFadeFrames_=0;
    gameOverActive_=true;gameOverReturning_=false;gameOverFrames_=0;
    titleScreenActive_=preTitleActive_=false;
    titleNewGameTransitionPending_=false;preTitleReturnPending_=false;
    battle_.active=false;battle_.finishing=false;battle_.result=2;
    menuPage_=MenuPage::Closed;dialogue_=Dialogue{};debug_.open=false;
    pendingTransfer_.reset();playerRouteActive_=false;resetMapGab();
    for(auto& runner:runners_)runner.active=false;
    for(auto& runner:pendingRunners_)runner.active=false;
    pluginState_["screen"]=Json::object();
    for(const char* category:{"bgm","bgs","me"}) {
        AudioCue cue;cue.action="stop";cue.category=category;audioCues_.push_back(cue);
    }
    const auto& music=objectValue(system_,"gameoverMe");
    if(!jString(music,"name").empty()) {
        AudioCue cue;cue.category="me";cue.name=jString(music,"name");
        cue.volume=jInt(music,"volume",90);cue.pitch=jInt(music,"pitch",100);cue.pan=jInt(music,"pan");
        audioCues_.push_back(cue);
    }
}

void Game::returnToTitle() {
    endingLogoAutoReturn_=false;endingLogoHoldFrames_=0;titleReturnFadeFrames_=0;
    mode7Demo_=false;
    endingATest_=false;
    videoTest_=false;videoActive_=false;videoName_.clear();
    gameOverActive_=gameOverReturning_=false;gameOverFrames_=0;
    preTitleReturnPending_ = false;
    savefilesScanned_ = false;
    demoActive_ = false;
    preTitleActive_ = false;
    titleNewGameTransitionPending_ = false;
    titleNewGameFadeComplete_ = false;
    titleScreenActive_ = true;
    titleSelection_ = 0;
    battle_.active = false;
    battle_.result = 2;
    battle_.mode = BattleMenuMode::Result;
    testsMenuActive_=false;skillTestActive_=false;
    dialogue_ = Dialogue{};
    menuPage_ = MenuPage::Closed;
    menuMoveXLast_ = 0;
    synthesisMenuCache_.reset();
    pendingTransfer_.reset();
    for (EventRunner& runner : runners_) runner.active = false;
    for (EventRunner& runner : pendingRunners_) runner.active = false;

    for (const char* category : {"bgm", "bgs", "me"}) {
        AudioCue cue;
        cue.action = "stop";
        cue.category = category;
        audioCues_.push_back(std::move(cue));
    }
    playTitleBgm();
}

const Json& Game::database(const std::string& name) const {
    static const Json empty;
    auto it = databases_.find(name);
    return it == databases_.end() ? empty : it->second;
}

std::uint64_t Game::startAnimation(int animationId, bool battle,
    bool enemyTarget, int targetIndex, double x, double y, bool mirror,
    double delayFrames, const std::string& context) {
    if (animationId <= 0) return 0;
    const Json& animation = arrayAt(database("Animations"),
        static_cast<std::size_t>(animationId));
    const Json& frames = objectValue(animation, "frames");
    if (!animation.is_object() || !frames.is_array() || frames.empty()) {
        addDiagnostic(context + " referenced invalid animation " +
            std::to_string(animationId) + ".");
        return 0;
    }

    if(!battle && animationId==403) {
        // Load the soul cue's encoded sounds before advancing its first frame.
        // Audio preloads pause simulation without presenting a loading screen.
        std::set<std::string> sounds;
        for(const auto& timing:arrayValue(animation,"timings")) {
            const auto name=jString(objectValue(timing,"se"),"name");
            if(name.empty() || !sounds.insert(name).second)continue;
            AudioCue cue;cue.action="preload";cue.category="se";cue.name=name;
            audioCues_.push_back(std::move(cue));
        }
    }
    AnimationPlayback playback;
    playback.serial = nextAnimationSerial_++;
    playback.animationId = animationId;
    playback.mapId = battle ? 0 : map_.id;
    playback.targetIndex = targetIndex;
    playback.x = x;
    playback.y = y;
    playback.delayFrames = std::max(0.0, delayFrames);
    playback.battle = battle;
    playback.enemyTarget = enemyTarget;
    playback.mirror = mirror;
    animations_.push_back(playback);
    return playback.serial;
}

bool Game::animationTargetHidden(bool battle, bool enemyTarget,
    int targetIndex) const {
    for (const AnimationPlayback& playback : animations_) {
        if (playback.battle != battle ||
            playback.enemyTarget != enemyTarget ||
            playback.targetIndex != targetIndex ||
            playback.delayFrames > 0.0 ||
            (!battle && playback.mapId != map_.id)) continue;
        const Json& animation = arrayAt(database("Animations"),
            static_cast<std::size_t>(std::max(0, playback.animationId)));
        for (const Json& timing : objectValue(animation, "timings")) {
            if (jInt(timing, "flashScope") != 3) continue;
            const double startFrame =
                static_cast<double>(jInt(timing, "frame", -1)) * 4.0 + 1.0;
            const double duration =
                static_cast<double>(jInt(timing, "flashDuration")) * 4.0;
            if (startFrame <= 0.0 || playback.elapsedFrames < startFrame)
                continue;
            if (duration <= 0.0) {
                const Json& frames = objectValue(animation, "frames");
                if (frames.is_array() &&
                    playback.elapsedFrames < frames.size() * 4.0 + 1.0)
                    return true;
            } else if (playback.elapsedFrames < startFrame + duration) {
                return true;
            }
        }
    }
    return false;
}

void Game::queueBattleAnimations(
    const std::vector<std::pair<int, bool>>& animationIds,
    const std::vector<int>& targets, bool enemyTargets) {
    if (targets.empty()) return;

    double longestDuration = 0.0;
    bool screenPosition = false;
    std::vector<std::pair<int, bool>> validAnimations;
    for (const auto& [animationId, mirror] : animationIds) {
        if (animationId <= 0) continue;
        const Json& animation = arrayAt(database("Animations"),
            static_cast<std::size_t>(animationId));
        const Json& frames = objectValue(animation, "frames");
        if (!animation.is_object() || !frames.is_array() || frames.empty()) {
            startAnimation(animationId, true, enemyTargets, targets.front(),
                0.0, 0.0, mirror, 0.0, "Battle action");
            continue;
        }
        longestDuration = std::max(longestDuration,
            static_cast<double>(frames.size() * 4 + 1));
        screenPosition = screenPosition || jInt(animation, "position") == 3;
        validAnimations.emplace_back(animationId, mirror);
    }
    if (validAnimations.empty()) return;

    const double baseDelay = battleAnimationQueueFrames_ + 8.0;
    const std::size_t targetCount = screenPosition ? 1 : targets.size();
    for (const auto& [animationId, mirror] : validAnimations) {
        for (std::size_t targetOffset = 0; targetOffset < targetCount;
             ++targetOffset) {
            startAnimation(animationId, true, enemyTargets,
                targets[targetOffset], 0.0, 0.0, mirror,
                baseDelay + static_cast<double>(targetOffset) * 12.0,
                "Battle action");
        }
    }
    battleAnimationQueueFrames_ = baseDelay +
        static_cast<double>(targetCount - 1) * 12.0 + longestDuration;
}

void Game::updateAnimations(double dt) {
    const double frameStep = std::max(0.0, dt) * 60.0;
    updateBattleText(dt);
    if (battle_.active) {
        battle_.elapsedFrames += frameStep;
        const auto updateIcon = [this, frameStep](bool enemy, int id) {
            auto& visual = battle_.stateIconVisuals[enemy ? -id - 1 : id];
            visual.frames += frameStep;
            if (visual.frames + 1e-9 < 40.0) return;
            const auto ticks = static_cast<std::size_t>((visual.frames + 1e-9) / 40.0);
            visual.frames = std::max(0.0, visual.frames - ticks * 40.0);
            const auto icons = battleStateIcons(enemy, id);
            if (icons.empty()) { visual.index = 0; visual.icon = 0; }
            else {
                visual.index = (visual.index + ticks) % icons.size();
                visual.icon = icons[visual.index];
            }
        };
        for (int actor : partyActorIds_) updateIcon(false, actor);
        for (std::size_t i = 0; i < battle_.enemies.size(); ++i) updateIcon(true, static_cast<int>(i));
        for (int actor : partyActorIds_) {
            auto& visual = battle_.actorVisuals[actor];
            const auto name = actorBattlerName(actor);
            const int motion = battleActorMotionIndex(actor);
            if (visual.name != name || visual.motion != motion) {
                visual.name = name; visual.motion = motion; visual.frames = 0.0;
            } else visual.frames += frameStep;
        }
    }
    battleAnimationQueueFrames_ = std::max(
        0.0, battleAnimationQueueFrames_ - frameStep);
    for (BattleEnemy& enemy : battle_.enemies) {
        if (enemy.collapseStarted) {
            enemy.collapseFramesRemaining = std::max(
                0.0, enemy.collapseFramesRemaining - frameStep);
        }
    }
    for (BattleDamagePopup& popup : battle_.damagePopups)
        popup.elapsedFrames += frameStep;
    battle_.damagePopups.erase(
        std::remove_if(battle_.damagePopups.begin(),
                       battle_.damagePopups.end(),
            [this](const BattleDamagePopup& popup) {
                return popup.elapsedFrames >=
                    static_cast<double>(battleDamagePopupDurationFrames_);
            }),
        battle_.damagePopups.end());

    for (AnimationPlayback& playback : animations_) {
        const Json& animation = arrayAt(database("Animations"),
            static_cast<std::size_t>(playback.animationId));
        const Json& frames = objectValue(animation, "frames");
        if (playback.delayFrames > 0.0) {
            const double delayStep = std::min(frameStep, playback.delayFrames);
            playback.delayFrames -= delayStep;
            playback.elapsedFrames += frameStep - delayStep;
        } else {
            playback.elapsedFrames += frameStep;
        }
        if (playback.elapsedFrames <= 0.0 || !frames.is_array() ||
            frames.empty()) continue;

        const double duration = static_cast<double>(frames.size() * 4 + 1);
        const int currentFrame = std::min(
            static_cast<int>(frames.size()) - 1,
            static_cast<int>((playback.elapsedFrames - 1.0) / 4.0));
        if (currentFrame < 0) continue;
        for (int frameIndex = playback.lastProcessedFrame + 1;
             frameIndex <= currentFrame; ++frameIndex) {
            for (const Json& timing : objectValue(animation, "timings")) {
                if (jInt(timing, "frame", -1) != frameIndex) continue;
                const Json& se = objectValue(timing, "se");
                const std::string name = jString(se, "name");
                if (name.empty()) continue;
                AudioCue cue;
                cue.category = "se";
                cue.name = name;
                cue.volume = jInt(se, "volume", 90);
                cue.pitch = jInt(se, "pitch", 100);
                cue.pan = jInt(se, "pan");
                audioCues_.push_back(std::move(cue));
            }
        }
        playback.lastProcessedFrame = std::max(
            playback.lastProcessedFrame, currentFrame);
        playback.elapsedFrames = std::min(playback.elapsedFrames, duration);
    }

    animations_.erase(std::remove_if(animations_.begin(), animations_.end(),
        [this](const AnimationPlayback& playback) {
            const Json& animation = arrayAt(database("Animations"),
                static_cast<std::size_t>(playback.animationId));
            const Json& frames = objectValue(animation, "frames");
            const double duration = frames.is_array()
                ? static_cast<double>(frames.size() * 4 + 1) : 0.0;
            return duration <= 0.0 ||
                playback.elapsedFrames >= duration;
        }), animations_.end());
}

bool Game::hasImageAssets() const {
    if (fs::is_directory(assetRoot_ / "img")) return true;
    // A tileset-only extraction may be supplied directly as --assets. In that
    // layout the PNG files are the contents of img/tilesets/, not an img tree.
    std::error_code ec;
    if (!fs::is_directory(assetRoot_, ec) || ec) return false;
    for (fs::directory_iterator it(assetRoot_, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_regular_file(ec) && !ec && lower(it->path().extension().string()) == ".png") return true;
    }
    return false;
}

bool Game::eventLightEnabled(const MapEvent& event) const {
    if (!event.active) return false;
    const Json& light = objectValue(event.data, "_terraLight");
    if (!light.is_object()) return false;
    const int id = jInt(light, "id");
    if (id > 0 && !jBool(objectValue(objectValue(pluginState_, "lighting"), "switches"),
                         std::to_string(id).c_str(), false)) return false;
    if (terraxLightKillSwitch_.size() == 1) {
        const auto killed = selfSwitches_.find(selfKey(map_.id, event.id(), terraxLightKillSwitch_));
        if (killed != selfSwitches_.end() && killed->second) return false;
    }
    return true;
}

fs::path Game::resolveAsset(const std::string& categoryValue, const std::string& name) const {
    if (name.empty()) return {};
    const std::string resolutionKey = assetRoot_.string() + "\x1f" + categoryValue + "\x1f" + name;
    const auto resolved = resolvedAssetCache_.find(resolutionKey);
    if (resolved != resolvedAssetCache_.end()) return resolved->second;
    const std::string category = lower(categoryValue);
    const bool isAudio = category == "audio" || category == "bgm" || category == "bgs" || category == "me" || category == "se";
    const std::set<std::string> imageFolders = {
        "animations", "battlebacks1", "battlebacks2", "characters", "enemies", "faces", "layers", "parallaxes", "pictures",
        "sv_actors", "sv_enemies", "system", "tilesets", "titles1", "titles2",
        "menubackgrounds"
    };
    const std::set<std::string> audioFolders = {"bgm", "bgs", "me", "se"};
    if ((!isAudio && imageFolders.count(category) == 0) || (isAudio && category != "audio" && audioFolders.count(category) == 0)) return {};

    fs::path relative(name);
    if (relative.is_absolute() || relative.has_root_name()) return {};
    for (const auto& part : relative) if (part == "..") return {};

    const std::string requiredExtension = isAudio ? ".ogg" : ".png";
    if (relative.has_extension()) {
        if (lower(relative.extension().string()) != requiredExtension) return {};
        relative.replace_extension();
    }
    const fs::path base = isAudio ? assetRoot_ / "audio" : assetRoot_ / "img";
    const fs::path categoryBase = category == "menubackgrounds"
        ? base / "SumRndmDde" / "menu"
        : category == "audio" ? base : base / category;
    const fs::path stem = categoryBase / relative;
#if TERMINA_VITA
    if (!isAudio && canonicalImageLayout_ && category != "system") {
        // The supplied www/img tree has MV's standard layout. Let the image
        // worker validate/open PNGs, rather than blocking rendering on stat.
        // System images keep verified lookup for windowskin fallback aliases.
        const fs::path path = stem.string() + requiredExtension;
        resolvedAssetCache_[resolutionKey] = path;
        return path;
    }
#endif
    const fs::path extensionless = relative.has_extension() ? relative : fs::path(relative.string() + requiredExtension);
    std::vector<fs::path> candidates;
    candidates.push_back(stem.string() + requiredExtension);
    if (!isAudio) {
        // The supplied RPG-Files.zip is the CONTENTS of img/tilesets/, so it
        // can be extracted to a folder and passed directly as --assets. Also
        // accept an img/ root, where the same files live in tilesets/.
        if (category == "tilesets") {
            candidates.push_back(assetRoot_ / extensionless);
        }
        // Also accept an asset root that is itself the img/ directory.
        candidates.push_back(assetRoot_ / category / extensionless);
    } else {
        candidates.push_back(assetRoot_ / extensionless);
        candidates.push_back(assetRoot_ / category / extensionless);
    }
    std::error_code ec;
    for (const auto& candidate : candidates) {
        ec.clear();
        if (fs::is_regular_file(candidate, ec) && !ec) {
            resolvedAssetCache_[resolutionKey] = candidate;
            return candidate;
        }
    }
    // RPG Maker MV shipped on case-insensitive filesystems, and the data relies
    // on it (e.g. Actors.json battlerName "occultist1_1" vs
    // img/sv_actors/Occultist1_1.png). Fall back to a case-insensitive match in
    // the same directory, caching each directory listing once.
    for (const auto& candidate : candidates) {
        const fs::path directory = candidate.parent_path();
        auto cached = caseFoldCache_.find(directory.string());
        if (cached == caseFoldCache_.end()) {
            std::map<std::string, fs::path> listing;
            ec.clear();
            for (fs::directory_iterator it(directory, ec), end; !ec && it != end; it.increment(ec))
                listing.emplace(lower(it->path().filename().string()), it->path());
            cached = caseFoldCache_.emplace(directory.string(), std::move(listing)).first;
        }
        const auto match = cached->second.find(lower(candidate.filename().string()));
        if (match != cached->second.end()) {
            ec.clear();
            if (fs::is_regular_file(match->second, ec) && !ec) {
                resolvedAssetCache_[resolutionKey] = match->second;
                return match->second;
            }
        }
    }
    return {};
}

fs::path Game::tilesetAssetPath(std::size_t slot) const {
    const auto& tileset = arrayAt(tilesets_, static_cast<std::size_t>(map_.tilesetId));
    const auto& names = objectValue(tileset,"tilesetNames");
    if (!names.is_array() || slot >= names.size() || !names[slot].is_string()) return {};
    return resolveAsset("tilesets", names[slot].get<std::string>());
}

std::string Game::playerCharacterName() const {
    if (pluginState_.contains("playerImageOverride")) return jString(pluginState_, "playerImageOverride");
    for (const int id : partyActorIds_) {
        const ActorRuntime* runtime = findActorState(id);
        if (runtime && !runtime->characterName.empty()) return runtime->characterName;
        const auto& actor = arrayAt(database("Actors"), static_cast<std::size_t>(std::max(0, id)));
        const std::string name = jString(actor, "characterName");
        if (!name.empty()) return name;
    }
    return {};
}

int Game::playerCharacterIndex() const {
    if (pluginState_.contains("playerImageOverrideIndex")) return jInt(pluginState_, "playerImageOverrideIndex");
    for (const int id : partyActorIds_) {
        const ActorRuntime* runtime = findActorState(id);
        if (runtime && !runtime->characterName.empty()) return runtime->characterIndex;
        const auto& actor = arrayAt(database("Actors"), static_cast<std::size_t>(std::max(0, id)));
        if (!jString(actor, "characterName").empty()) return jInt(actor, "characterIndex");
    }
    return 0;
}

std::optional<std::pair<std::string, int>> Game::actorSprintCharacter(int playerActorId, const std::string& image) {
    struct SprintSprite {
        int actorId;
        const char* characterName;
        const char* sheetName;
        int sheetIndex;
    };
    static constexpr std::array<SprintSprite, 8> sprites{{
        {1, "mercenary", "run1", 0},
        {3, "occultist", "run1", 4},
        {4, "doctor", "run2", 0},
        {5, "mechanic", "run2", 4},
        {6, "yellow_mage", "run3", 0},
        {15, "botanist", "run3", 4},
        {13, "thug", "run4", 0},
        {14, "journalist", "run4", 4}
    }};

    const auto mapping = std::find_if(sprites.begin(), sprites.end(),
        [playerActorId](const SprintSprite& sprite) {
            return sprite.actorId == playerActorId;
        });
    if (mapping == sprites.end()) return std::nullopt;

    std::string imageName = lower(image);
    if (!imageName.empty() && imageName.front() == '%')
        imageName.erase(imageName.begin());
    const std::string baseName(mapping->characterName);
    if (imageName.compare(0, baseName.size(), baseName) != 0)
        return std::nullopt;

    std::string variant = imageName.substr(baseName.size());
    std::string variantSuffix;
    for (const std::string suffix : {"_crab", "_alt"}) {
        if (variant.size() >= suffix.size() &&
            variant.compare(variant.size() - suffix.size(),
                            suffix.size(), suffix) == 0) {
            variantSuffix = suffix;
            variant.resize(variant.size() - suffix.size());
            break;
        }
    }
    if (!variant.empty() && !std::all_of(variant.begin(), variant.end(),
            [](unsigned char ch) { return ch >= '0' && ch <= '9'; }))
        return std::nullopt;

    std::string sheetName(mapping->sheetName);
    sheetName += variantSuffix;
    return std::make_pair(std::move(sheetName), mapping->sheetIndex);
}

std::optional<std::pair<std::string, int>> Game::playerSprintCharacter() const {
    for (const int id : partyActorIds_) {
        if (id <= 0) continue;
        const ActorRuntime* runtime = findActorState(id);
        const Json& actor = arrayAt(database("Actors"), static_cast<std::size_t>(id));
        if ((runtime && !runtime->characterName.empty()) || !jString(actor, "characterName").empty())
            return actorSprintCharacter(id, playerCharacterName());
    }
    return std::nullopt;
}

std::string Game::actorFaceName(int id) const {
    if (const ActorRuntime* runtime = findActorState(id)) return runtime->faceName;
    return jString(arrayAt(database("Actors"), static_cast<std::size_t>(std::max(0, id))), "faceName");
}

std::string Game::actorCharacterName(int id) const {
    const ActorRuntime* runtime = findActorState(id);
    if (runtime) return runtime->characterName;
    return jString(arrayAt(database("Actors"),
                           static_cast<std::size_t>(std::max(0, id))),
                   "characterName");
}

int Game::actorCharacterIndex(int id) const {
    const ActorRuntime* runtime = findActorState(id);
    if (runtime) return runtime->characterIndex;
    return jInt(arrayAt(database("Actors"),
                        static_cast<std::size_t>(std::max(0, id))),
                "characterIndex");
}

int Game::partyFollowerActorId(std::size_t index) const {
    const std::size_t partyIndex = index + 1;
    return partyIndex < partyActorIds_.size() ? partyActorIds_[partyIndex] : 0;
}

std::pair<double, double> Game::partyFollowerPosition(std::size_t index) const {
    if (index >= partyFollowers_.size())
        return {static_cast<double>(playerX_), static_cast<double>(playerY_)};
    return {partyFollowers_[index].renderX(), partyFollowers_[index].renderY()};
}

int Game::partyFollowerDirection(std::size_t index) const {
    return index < partyFollowers_.size() ? partyFollowers_[index].direction
                                          : playerDirection_;
}

void Game::refreshPartyFollowers() {
    const std::size_t desiredCount = partyFollowerCount();
    partyFollowers_.resize(std::min(partyFollowers_.size(), desiredCount));
    while (partyFollowers_.size() < desiredCount) {
        int x = partyFollowers_.empty() ? playerX_ : partyFollowers_.back().x;
        int y = partyFollowers_.empty() ? playerY_ : partyFollowers_.back().y;
        switch (playerDirection_) {
        case 2: --y; break;
        case 4: ++x; break;
        case 6: --x; break;
        case 8: ++y; break;
        default: --y; break;
        }
        PartyFollowerRuntime follower;
        follower.x = std::clamp(map_.roundX(x), 0, std::max(0, map_.width - 1));
        follower.y = std::clamp(map_.roundY(y), 0, std::max(0, map_.height - 1));
        follower.direction = playerDirection_;
        follower.motionFromX = follower.x;
        follower.motionFromY = follower.y;
        partyFollowers_.push_back(follower);
    }
}

void Game::synchronizePartyFollowers() {
    refreshPartyFollowers();
    for(auto& follower:partyFollowers_) {
        follower.x=playerX_;follower.y=playerY_;
        follower.motionFromX=playerX_;follower.motionFromY=playerY_;
        follower.motionElapsed=follower.motionDuration=0.0;
        follower.direction=playerDirection_;
    }
}

void Game::setupMapFootsteps() {
    terrainFootsteps_.clear();regionFootsteps_.clear();
    if(!footstepPluginEnabled_)return;
    regionFootsteps_[0]=defaultFootstep_;
    const auto parse=[&](const std::string& note,const char* label,std::map<int,AudioCue>& sounds,int maxId) {
        const std::regex pattern(std::string("<")+label+"[ ](\\d+)[ ]FOOTSTEP SOUND:[ ]([^>]+)>",std::regex::icase);
        for(std::sregex_iterator it(note.begin(),note.end(),pattern),end;it!=end;++it) {
            AudioCue cue=defaultFootstep_;
            std::istringstream values((*it)[2].str());std::string value;
            if(std::getline(values,value,',')) {
                const auto first=value.find_first_not_of(" \t\r");
                cue.name=first==std::string::npos?"":value.substr(first,value.find_last_not_of(" \t\r")-first+1);
            }
            if(std::getline(values,value,','))try {cue.volume=std::stoi(value);}catch(...){}
            if(std::getline(values,value,','))try {cue.pitch=std::stoi(value);}catch(...){}
            sounds[std::clamp(std::stoi((*it)[1]),0,maxId)]=std::move(cue);
        }
    };
    parse(jString(arrayAt(tilesets_,map_.tilesetId),"note"),"TERRAIN TAG",terrainFootsteps_,7);
    parse(jString(map_.raw,"note"),"REGION",regionFootsteps_,255);
    std::set<std::string> sounds;
    for(const auto* mapping:{&terrainFootsteps_,&regionFootsteps_})for(const auto& [id,cue]:*mapping)
        if(!cue.name.empty() && sounds.insert(cue.name).second) {
            auto preload=cue;preload.action="preload";preload.predecode=true;
            audioCues_.push_back(std::move(preload));
        }
}

void Game::queueFootstep(int x,int y,const MapEvent* event,bool follower) {
    if(!footstepPluginEnabled_ || !jBool(pluginState_,"footstepsEnabled",true))return;
    const bool player=!event && !follower;
    if(player?!playerFootsteps_:!eventFootsteps_)return;
    if(event && lower(jString(event->data,"note")).find("<no footsteps>")!=std::string::npos)return;
    const auto delta=[](int value,int size,bool loop) {
        if(loop && std::abs(value)>size/2.0)value+=value<0?size:-size;
        return value;
    };
    const int scroll=jInt(map_.raw,"scrollType");
    const int dx=delta(x-playerX_,map_.width,scroll==2 || scroll==3);
    const int dy=delta(y-playerY_,map_.height,scroll==1 || scroll==3);
    const int distance=std::abs(dx)+std::abs(dy);
    const double volume=player?playerFootstepVolume_:eventFootstepVolume_+distance*footstepDistanceVolume_;
    const double pitch=player?playerFootstepPitch_:eventFootstepPitch_+distance*footstepDistancePitch_;
    if(volume<=0 || pitch<=0)return;
    // Preserve the enabled plugin's coordinate sampling, including its x/y
    // comparisons (rather than silently replacing them with facing direction).
    const int sampleX=x+(x==6?1:x==4?-1:0),sampleY=y+(y==2?1:y==8?-1:0);
    const int region=map_.tile(sampleX,sampleY,5);
    const AudioCue* sound=nullptr;
    const auto regional=regionFootsteps_.find(region);
    if(region>0 && regional!=regionFootsteps_.end())sound=&regional->second;
    if(!sound)for(int layer=3;layer>=0;--layer) {
        const int tile=map_.tile(sampleX,sampleY,layer);
        const int tag=tile>=0 && static_cast<std::size_t>(tile)<map_.tilesetFlags.size()?map_.tilesetFlags[tile]>>12:0;
        if(tag>0) {const auto found=terrainFootsteps_.find(tag);if(found!=terrainFootsteps_.end())sound=&found->second;break;}
    }
    if(!sound) {const auto found=regionFootsteps_.find(0);sound=found==regionFootsteps_.end()?&defaultFootstep_:&found->second;}
    if(sound->name.empty())return;
    auto cue=*sound;
    cue.volume=std::clamp(static_cast<int>(std::lround(cue.volume*volume)),0,1000);
    cue.pitch=std::clamp(static_cast<int>(std::lround(cue.pitch*pitch)),0,150);
    cue.pan=player?0:std::clamp(-dx,-100,100);
    if(cue.volume>0)audioCues_.push_back(std::move(cue));
}

void Game::advancePartyFollowers(int previousX, int previousY) {
    for (std::size_t i = partyFollowers_.size(); i > 0; --i) {
        PartyFollowerRuntime& follower = partyFollowers_[i - 1];
        const int targetX = i == 1 ? previousX : partyFollowers_[i - 2].x;
        const int targetY = i == 1 ? previousY : partyFollowers_[i - 2].y;
        const bool moved = targetX != follower.x || targetY != follower.y;
        follower.motionFromX = map_.nearX(follower.renderX(),targetX);
        follower.motionFromY = map_.nearY(follower.renderY(),targetY);
        follower.motionElapsed = 0.0;
        follower.motionDuration = playerMotionDuration_;
        if (map_.deltaX(targetX,follower.x)>0) follower.direction = 6;
        else if (map_.deltaX(targetX,follower.x)<0) follower.direction = 4;
        else if (map_.deltaY(targetY,follower.y)>0) follower.direction = 2;
        else if (map_.deltaY(targetY,follower.y)<0) follower.direction = 8;
        if (isLadderTile(targetX, targetY)) follower.direction = 8;
        follower.x = targetX;
        follower.y = targetY;
        if(moved && jBool(pluginState_,"followersVisible",true)) queueFootstep(targetX,targetY,nullptr,true);
    }
}

double Game::playerRenderX() const {
    if (!playerMotionActive_ || playerMotionDuration_ <= 0.0) return static_cast<double>(playerX_);
    const double progress = std::clamp(playerMotionElapsed_ / playerMotionDuration_, 0.0, 1.0);
    return playerMotionFromX_ + (static_cast<double>(playerX_) - playerMotionFromX_) * progress;
}

double Game::playerRenderY() const {
    if (!playerMotionActive_ || playerMotionDuration_ <= 0.0) return static_cast<double>(playerY_);
    const double progress = std::clamp(playerMotionElapsed_ / playerMotionDuration_, 0.0, 1.0);
    return playerMotionFromY_ + (static_cast<double>(playerY_) - playerMotionFromY_) * progress;
}

void Game::updatePlayerMotion(double dt) {
    const double elapsed = std::max(0.0, dt);
    if (playerMotionActive_) {
        playerMotionElapsed_ = std::min(playerMotionDuration_,
                                        playerMotionElapsed_ + elapsed);
        if (playerMotionElapsed_ >= playerMotionDuration_) {
            playerMotionActive_ = false;
            sprintMovementActive_ = false;
        }
    }
    for (PartyFollowerRuntime& follower : partyFollowers_) {
        if (follower.motionDuration <= 0.0) continue;
        follower.motionElapsed = std::min(follower.motionDuration,
                                          follower.motionElapsed + elapsed);
        if (follower.motionElapsed >= follower.motionDuration)
            follower.motionDuration = 0.0;
    }
}

std::vector<InventoryEntry> Game::inventoryEntries(InventoryKind kind) const {
    const Json* databaseItems = nullptr;
    const std::map<int, int>* counts = nullptr;
    switch (kind) {
    case InventoryKind::Items:
    case InventoryKind::KeyItems:
        databaseItems = &database("Items");
        counts = &itemCounts_;
        break;
    case InventoryKind::Weapons:
        databaseItems = &database("Weapons");
        counts = &weaponCounts_;
        break;
    case InventoryKind::Armors:
        databaseItems = &database("Armors");
        counts = &armorCounts_;
        break;
    }
    std::vector<InventoryEntry> entries;
    for (const auto& [id, count] : *counts) {
        if (count <= 0 || id <= 0 || static_cast<std::size_t>(id) >= databaseItems->size()) continue;
        const Json& item = (*databaseItems)[static_cast<std::size_t>(id)];
        if (item.is_null()) continue;
        if (kind == InventoryKind::Items && jInt(item, "itypeId", 1) == 2) continue;
        if (kind == InventoryKind::KeyItems && jInt(item, "itypeId", 1) != 2) continue;
        entries.push_back(InventoryEntry{id, count, jInt(item, "iconIndex"),
            jString(item, "name"), jString(item, "description")});
    }
    return entries;
}

std::vector<SynthesisEntry> Game::synthesisEntries(InventoryKind kind) const {
    if (menuPage_ == MenuPage::Craft && synthesisMenuCache_ &&
        synthesisMenuCache_->first == kind)
        return synthesisMenuCache_->second;
    if (!itemSynthesisEnabled_ ||
        (kind != InventoryKind::Items && kind != InventoryKind::Weapons &&
         kind != InventoryKind::Armors)) return {};

    const auto cachedExpression = [](const std::string& pattern) -> const std::regex& {
        static std::map<std::string, std::regex> expressions;
        const auto found = expressions.find(pattern);
        if (found != expressions.end()) return found->second;
        return expressions.emplace(pattern, std::regex(pattern, std::regex::icase)).first->second;
    };
    struct Recipe {
        std::set<int> items;
        std::set<int> weapons;
        std::set<int> armors;
    };
    const auto parseRecipes = [&cachedExpression](const std::string& note) {
        Recipe recipes;
        const std::array<std::pair<const char*, std::set<int>*>, 3> tags{{
            {"ITEM", &recipes.items},
            {"WEAPON", &recipes.weapons},
            {"ARMOR", &recipes.armors}
        }};
        for (const auto& [tag, output] : tags) {
            const std::regex& expression = cachedExpression("<\\s*" + std::string(tag) +
                R"(\s+RECIPE\s*:\s*([^>]+)\s*>)");
            for (std::sregex_iterator it(note.begin(), note.end(), expression), end;
                 it != end; ++it) {
                const std::string value = (*it)[1].str();
                std::smatch range;
                static const std::regex rangeExpression(
                    R"(^\s*(\d+)\s+(?:through|to)\s+(\d+)\s*$)",
                    std::regex::icase);
                if (std::regex_match(value, range, rangeExpression)) {
                    int first = std::stoi(range[1]);
                    int last = std::stoi(range[2]);
                    if (first > last) std::swap(first, last);
                    for (int id = first; id <= last; ++id) output->insert(id);
                    continue;
                }
                static const std::regex number(R"(\d+)");
                for (std::sregex_iterator idIt(value.begin(), value.end(), number);
                     idIt != end; ++idIt)
                    output->insert(std::stoi((*idIt)[0]));
            }
        }
        return recipes;
    };

    std::map<std::string, std::pair<InventoryKind, int>> ingredientNames;
    const auto indexNames = [&ingredientNames](const Json& database, InventoryKind type) {
        if (!database.is_array()) return;
        for (std::size_t id = 1; id < database.size(); ++id) {
            const Json& item = database[id];
            const std::string name = jString(item, "name");
            if (!name.empty())
                ingredientNames.try_emplace(
                    lower(name), std::make_pair(type, static_cast<int>(id)));
        }
    };
    indexNames(database("Items"), InventoryKind::Items);
    indexNames(database("Weapons"), InventoryKind::Weapons);
    indexNames(database("Armors"), InventoryKind::Armors);

    std::set<int> availableIds;
    const auto inspectSource = [&](const Json& source) {
        if (!source.is_object()) return;
        const Recipe recipes = parseRecipes(jString(source, "note"));
        const std::set<int>* output = kind == InventoryKind::Items ? &recipes.items :
            kind == InventoryKind::Weapons ? &recipes.weapons : &recipes.armors;
        for (int id : *output) if (id > 0) availableIds.insert(id);
    };
    const auto inspectOwned = [&](const Json& database, const std::map<int, int>& counts) {
        for (const auto& [id, count] : counts) {
            if (count > 0)
                inspectSource(arrayAt(database, static_cast<std::size_t>(std::max(0, id))));
        }
    };
    inspectOwned(database("Items"), itemCounts_);
    inspectOwned(database("Weapons"), weaponCounts_);
    inspectOwned(database("Armors"), armorCounts_);

    if (synthesisEquippedRecipes_) {
        for (const auto& [actorId, state] : actors_) {
            const Json& actor = arrayAt(database("Actors"),
                static_cast<std::size_t>(std::max(0, actorId)));
            const int classId = state.classId > 0 ? state.classId :
                jInt(actor, "classId", 1);
            const Json& classData = arrayAt(database("Classes"),
                static_cast<std::size_t>(std::max(0, classId)));
            bool dualWield = false;
            const auto checkTraits = [&dualWield](const Json& data) {
                const Json& traits = objectValue(data, "traits");
                if (!traits.is_array()) return;
                for (const Json& trait : traits)
                    if (jInt(trait, "code") == 55 && jInt(trait, "dataId") == 1 &&
                        jDouble(trait, "value") > 0.0) dualWield = true;
            };
            checkTraits(actor);
            checkTraits(classData);
            for (std::size_t slot = 0; slot < state.equips.size(); ++slot) {
                const int equippedId = state.equips[slot];
                if (equippedId <= 0) continue;
                const bool weaponSlot = slot == 0 || (slot == 1 && dualWield);
                inspectSource(arrayAt(database(weaponSlot ? "Weapons" : "Armors"),
                    static_cast<std::size_t>(equippedId)));
            }
        }
    }

    const Json& outputDatabase = database(
        kind == InventoryKind::Items ? "Items" :
        kind == InventoryKind::Weapons ? "Weapons" : "Armors");
    const std::map<int, int>& outputCounts = kind == InventoryKind::Items
        ? itemCounts_ : kind == InventoryKind::Weapons ? weaponCounts_ : armorCounts_;
    const auto crafted = [&]() -> const Json& {
        static const Json empty = Json::array();
        const Json& synthesis = objectValue(pluginState_, "synthesis");
        const char* key = kind == InventoryKind::Items ? "craftedItems" :
            kind == InventoryKind::Weapons ? "craftedWeapons" : "craftedArmors";
        const Json& list = objectValue(synthesis, key);
        return list.is_array() ? list : empty;
    }();
    const auto isCrafted = [&crafted](int id) {
        return std::any_of(crafted.begin(), crafted.end(), [id](const Json& value) {
            return value.is_number_integer() && value.get<int>() == id;
        });
    };

    std::vector<SynthesisEntry> entries;
    for (const int id : availableIds) {
        const Json& output = arrayAt(outputDatabase, static_cast<std::size_t>(id));
        const std::string name = jString(output, "name");
        if (name.empty()) continue;
        const std::string note = jString(output, "note");
        const bool maskName = synthesisMaskUnknown_ && !isCrafted(id);
        SynthesisEntry entry;
        entry.kind = kind;
        entry.id = id;
        entry.iconIndex = jInt(output, "iconIndex");
        entry.owned = [&outputCounts, id]() {
            const auto it = outputCounts.find(id);
            return it == outputCounts.end() ? 0 : it->second;
        }();
        entry.craftedBefore = isCrafted(id);
        entry.name = name;
        entry.maskName = maskName ? jString(output, "maskName") : name;
        if (maskName && entry.maskName.empty()) {
            static const std::regex maskNameTag(
                R"(<\s*MASK NAME\s*:\s*([^>]+)\s*>)", std::regex::icase);
            std::smatch maskMatch;
            if (std::regex_search(note, maskMatch, maskNameTag))
                entry.maskName = maskMatch[1].str();
        }
        if (maskName && entry.maskName.empty())
            entry.maskName = std::string(name.size(), synthesisMaskText_.empty() ? '?' : synthesisMaskText_[0]);
        entry.description = jString(output, "description");
        entry.soundName = synthesisSoundName_;
        entry.soundVolume = synthesisSoundVolume_;
        entry.soundPitch = synthesisSoundPitch_;
        entry.soundPan = synthesisSoundPan_;
        const std::array<std::pair<const char*, std::string*>, 1> soundTags{{
            {"SYNTHESIS SE", &entry.soundName}
        }};
        for (const auto& [tag, value] : soundTags) {
            const std::regex& expression = cachedExpression("<\\s*" + std::string(tag) +
                R"(\s*:\s*([^>]+)\s*>)");
            std::smatch match;
            if (std::regex_search(note, match, expression)) *value = match[1].str();
        }
        const auto readNumberTag = [&note, &cachedExpression](const std::string& tag, int fallback) {
            const std::regex& expression = cachedExpression("<\\s*" + tag + R"(\s*:\s*(\d+)\s*>)");
            std::smatch match;
            return std::regex_search(note, match, expression)
                ? std::stoi(match[1]) : fallback;
        };
        entry.soundVolume = std::clamp(
            readNumberTag("SYNTHESIS VOLUME", entry.soundVolume), 0, 100);
        entry.soundPitch = std::clamp(
            readNumberTag("SYNTHESIS PITCH", entry.soundPitch), 50, 150);
        entry.soundPan = std::clamp(
            readNumberTag("SYNTHESIS PAN", entry.soundPan), -100, 100);
        entry.hasCustomEffect = std::regex_search(note,
            cachedExpression(R"(<\s*CUSTOM SYNTHESIS EFFECT\s*>)"));

        bool gathering = false;
        std::istringstream lines(note);
        std::string line;
        while (std::getline(lines, line)) {
            if (std::regex_search(line, cachedExpression(
                    R"(<\s*SYNTHESIS INGREDIENTS\s*>)"))) {
                gathering = true;
                continue;
            }
            if (std::regex_search(line, cachedExpression(
                    R"(</\s*SYNTHESIS INGREDIENTS\s*>)"))) {
                gathering = false;
                continue;
            }
            if (!gathering) continue;
            line = std::regex_replace(line,
                cachedExpression(R"(^\s+|\s+$)"), "");
            if (line.empty()) continue;
            std::smatch match;
            if (std::regex_search(line, match,
                    cachedExpression(R"(GOLD:[ ](\d+))"))) {
                entry.goldCost = std::stoi(match[1]);
                continue;
            }
            static const std::regex explicitIngredient(
                // YEP_ItemSynthesis uses "item 118: 3", with the colon
                // immediately after the ID. Requiring a space before it
                // discarded valid recipes, including Soul stone.
                R"(^(ITEM|WEAPON|ARMOR)[ ](\d+)(?::[ ](\d+))?\s*$)",
                std::regex::icase);
            if (std::regex_match(line, match, explicitIngredient)) {
                const std::string type = lower(match[1]);
                const InventoryKind ingredientKind = type == "weapon"
                    ? InventoryKind::Weapons : type == "armor"
                    ? InventoryKind::Armors : InventoryKind::Items;
                const int ingredientId = std::stoi(match[2]);
                const int quantity = match[3].matched ? std::stoi(match[3]) : 1;
                const Json& ingredientDatabase = database(
                    ingredientKind == InventoryKind::Items ? "Items" :
                    ingredientKind == InventoryKind::Weapons ? "Weapons" : "Armors");
                const std::string ingredientName =
                    jString(arrayAt(ingredientDatabase,
                        static_cast<std::size_t>(ingredientId)), "name");
                if (ingredientId > 0 && !ingredientName.empty() && quantity > 0)
                    entry.ingredients.push_back(
                        {ingredientKind, ingredientId, quantity, ingredientName});
                continue;
            }
            std::string ingredientName = line;
            int quantity = 1;
            const std::size_t colon = line.rfind(':');
            if (colon != std::string::npos) {
                ingredientName = line.substr(0, colon);
                const std::string quantityText = line.substr(colon + 1);
                try { quantity = std::stoi(quantityText); }
                catch (const std::exception&) { quantity = 0; }
            }
            const auto named = ingredientNames.find(lower(ingredientName));
            if (named != ingredientNames.end() && quantity > 0) {
                const auto [ingredientKind, ingredientId] = named->second;
                entry.ingredients.push_back({
                    ingredientKind, ingredientId, quantity, ingredientName});
            }
        }
        if (entry.ingredients.empty() && entry.goldCost <= 0) continue;

        std::map<std::pair<InventoryKind, int>, int> required;
        for (const SynthesisIngredient& ingredient : entry.ingredients)
            required[{ingredient.kind, ingredient.id}] += ingredient.quantity;
        entry.craftable = !entry.hasCustomEffect && entry.owned < 99 &&
            gold_ >= entry.goldCost;
        for (const auto& [ingredient, quantity] : required) {
            const std::map<int, int>& inventory = ingredient.first == InventoryKind::Items
                ? itemCounts_ : ingredient.first == InventoryKind::Weapons
                ? weaponCounts_ : armorCounts_;
            const auto owned = inventory.find(ingredient.second);
            if (owned == inventory.end() || owned->second < quantity)
                entry.craftable = false;
        }
        entries.push_back(std::move(entry));
    }
    if (menuPage_ == MenuPage::Craft)
        synthesisMenuCache_ = std::make_pair(kind, entries);
    return entries;
}

bool Game::synthesizeMenuItem(InventoryKind kind, int itemId) {
    const auto entries = synthesisEntries(kind);
    const auto selected = std::find_if(entries.begin(), entries.end(),
        [itemId](const SynthesisEntry& entry) { return entry.id == itemId; });
    if (selected == entries.end()) return false;
    if (selected->hasCustomEffect) {
        const std::string key = "YEP_ItemSynthesis-custom-effect-" +
            std::to_string(static_cast<int>(kind)) + "-" +
            std::to_string(itemId);
        if (diagnosticOnce_.insert(key).second)
            addDiagnostic("YEP_ItemSynthesis cannot craft " + selected->name +
                " (item " + std::to_string(itemId) +
                "): its Custom Synthesis Effect is not translated natively.");
        return false;
    }
    if (!selected->craftable) return false;
    std::map<std::pair<InventoryKind, int>, int> required;
    for (const SynthesisIngredient& ingredient : selected->ingredients)
        required[{ingredient.kind, ingredient.id}] += ingredient.quantity;
    for (const auto& [ingredient, quantity] : required) {
        std::map<int, int>& inventory = ingredient.first == InventoryKind::Items
            ? itemCounts_ : ingredient.first == InventoryKind::Weapons
            ? weaponCounts_ : armorCounts_;
        auto owned = inventory.find(ingredient.second);
        if (owned == inventory.end() || owned->second < quantity) return false;
    }
    if (gold_ < selected->goldCost) return false;

    for (const auto& [ingredient, quantity] : required) {
        std::map<int, int>& inventory = ingredient.first == InventoryKind::Items
            ? itemCounts_ : ingredient.first == InventoryKind::Weapons
            ? weaponCounts_ : armorCounts_;
        auto owned = inventory.find(ingredient.second);
        const int previousCount = owned->second;
        owned->second -= quantity;
        if (ingredient.first == InventoryKind::Items)
            noteItemCountChange(ingredient.second, previousCount, owned->second);
        if (owned->second <= 0) inventory.erase(owned);
    }
    gold_ -= selected->goldCost;
    std::map<int, int>& output = kind == InventoryKind::Items
        ? itemCounts_ : kind == InventoryKind::Weapons ? weaponCounts_ : armorCounts_;
    const int previousOutputCount = output[itemId];
    ++output[itemId];
    if (kind == InventoryKind::Items)
        noteItemCountChange(itemId, previousOutputCount, output[itemId]);

    Json& synthesis = ensureObject(pluginState_, "synthesis");
    const char* craftedKey = kind == InventoryKind::Items ? "craftedItems" :
        kind == InventoryKind::Weapons ? "craftedWeapons" : "craftedArmors";
    Json& crafted = synthesis[craftedKey];
    if (!crafted.is_array()) crafted = Json::array();
    if (std::find(crafted.begin(), crafted.end(), itemId) == crafted.end())
        crafted.push_back(itemId);
    if (!selected->soundName.empty()) {
        AudioCue cue;
        cue.category = "se";
        cue.name = selected->soundName;
        cue.volume = selected->soundVolume;
        cue.pitch = selected->soundPitch;
        cue.pan = selected->soundPan;
        audioCues_.push_back(std::move(cue));
    }
    synthesisMenuCache_.reset();
    return true;
}

std::array<int, 5> Game::optionVolumes() const {
    std::array<int, 5> volumes{{100, 100, 100, 100, 100}};
    const Json& options = objectValue(pluginState_, "options");
    const Json& stored = objectValue(options, "audioVolumes");
    if (stored.is_array()) {
        for (std::size_t i = 0; i < volumes.size() && i < stored.size(); ++i)
            if (stored[i].is_number_integer())
                volumes[i] = std::clamp(stored[i].get<int>(), 0, 100);
    }
    return volumes;
}

void Game::adjustOptionVolume(std::size_t index, int delta) {
    if (index >= 5 || delta == 0) return;
    auto volumes = optionVolumes();
    volumes[index] = std::clamp(volumes[index] + delta, 0, 100);
    Json& options = ensureObject(pluginState_, "options");
    options["audioVolumes"] = Json::array();
    for (const int volume : volumes) options["audioVolumes"].push_back(volume);
}

std::vector<PartyMemberStatus> Game::partyStatus() const {
    std::vector<PartyMemberStatus> members;
    members.reserve(partyActorIds_.size());
    for (const int id : partyActorIds_) {
        const ActorRuntime* state = findActorState(id);
        const Json& actor = arrayAt(database("Actors"), static_cast<std::size_t>(std::max(0, id)));
        const int level = state ? state->level
            : std::max(1, jInt(actor, "initialLevel", 1));
        const int classId = state ? state->classId : jInt(actor, "classId");
        const Json& klass = arrayAt(database("Classes"),
            static_cast<std::size_t>(std::max(0, classId)));
        const Json& expParams = klass["expParams"];
        const int hunger = state ? state->exp : mvExpForLevel(expParams, level);
        const int maxLevel = std::max(1, jInt(actor, "maxLevel", 99));
        const int currentLevelExp = mvExpForLevel(expParams, level);
        const int nextLevelExp = mvExpForLevel(
            expParams, std::min(maxLevel, level + 1));
        const double hungerRate = level >= maxLevel ? 1.0
            : nextLevelExp > currentLevelExp
                ? std::clamp(static_cast<double>(hunger - currentLevelExp) /
                    (nextLevelExp - currentLevelExp), 0.0, 1.0)
                : 0.0;
        std::vector<int> stateIcons;
        if (state) {
            const Json& states = database("States");
            for (const int stateId : state->states) {
                const int icon = jInt(arrayAt(states,
                    static_cast<std::size_t>(std::max(0, stateId))),
                    "iconIndex");
                if (icon > 0) stateIcons.push_back(icon);
            }
        }
        const int maxHp = actorParam(id, 0);
        const int maxMp = actorParam(id, 1);
        members.push_back(PartyMemberStatus{
            id,
            level,
            hunger,
            hungerRate,
            state ? std::clamp(state->hp, 0, maxHp) : maxHp,
            maxHp,
            state ? std::clamp(state->mp, 0, maxMp) : maxMp,
            maxMp,
            actorName(id),
            state ? state->faceName : jString(actor, "faceName"),
            state ? state->faceIndex : jInt(actor, "faceIndex"),
            state ? state->nickname : jString(actor, "nickname"),
            std::move(stateIcons)
        });
    }
    return members;
}

bool Game::battleTargetsEnemies() const {
    if (battle_.mode != BattleMenuMode::Target) return false;
    const Json& action = battle_.pendingItem
        ? arrayAt(database("Items"), static_cast<std::size_t>(
            std::max(0, battle_.pendingItemId)))
        : arrayAt(database("Skills"), static_cast<std::size_t>(
            std::max(0, battle_.pendingSkillId)));
    const int scope = jInt(action, "scope");
    return scope >= 1 && scope <= 6;
}

std::vector<int> Game::battleTargetIndices() const {
    std::vector<int> targets;
    if (battle_.mode != BattleMenuMode::Target) return targets;
    const Json& action = battle_.pendingItem
        ? arrayAt(database("Items"), static_cast<std::size_t>(
            std::max(0, battle_.pendingItemId)))
        : arrayAt(database("Skills"), static_cast<std::size_t>(
            std::max(0, battle_.pendingSkillId)));
    const int scope = jInt(action, "scope");
    if (scope >= 1 && scope <= 6) {
        for (std::size_t i = 0; i < battle_.enemies.size(); ++i) {
            const BattleEnemy& enemy = battle_.enemies[i];
            if (!enemy.hidden && !enemy.escaped && enemy.hp > 0)
                targets.push_back(static_cast<int>(i));
        }
        if (battleVisualEnemySelectEnabled_) {
            std::stable_sort(targets.begin(), targets.end(), [this](int a, int b) {
                const auto& left = battle_.enemies[a];
                const auto& right = battle_.enemies[b];
                return left.x != right.x ? left.x < right.x : left.y < right.y;
            });
        }
    } else if (scope >= 7 && scope <= 11) {
        // Window_BattleActor retains every party row. Dead-friend confirmation
        // is disabled on living members; user/all scopes lock the cursor.
        for (std::size_t i = 0; i < partyActorIds_.size() && i < 4; ++i)
            targets.push_back(static_cast<int>(i));
    }
    return targets;
}

std::vector<AudioCue> Game::takeAudioCues() {
    std::vector<AudioCue> result;
    result.swap(audioCues_);
    return result;
}

void Game::addDiagnostic(const std::string& s) {
    if (diagnostics_.size() < 100) diagnostics_.push_back(s);
    std::cout << "[Termina] " << s << '\n';
}

void Game::replaceInputText(const std::string& text) {
    if (!dialogue_.visible || !dialogue_.inputMode) return;
    dialogue_.inputText = limitedInputText(text, std::max(1, dialogue_.inputMaxLength));
    if (dialogue_.numericInput) {
        auto& input = dialogue_.inputText;
        input.erase(std::remove_if(input.begin(), input.end(),
            [](unsigned char ch) { return ch < '0' || ch > '9'; }), input.end());
    }
}

void Game::appendInputText(const std::string& text) {
    if (!dialogue_.visible || !dialogue_.inputMode || text.empty()) return;
    replaceInputText(dialogue_.inputText + text);
}
void Game::backspaceInputText() {
    if (!dialogue_.visible || !dialogue_.inputMode || dialogue_.inputText.empty()) return;
    std::size_t last = dialogue_.inputText.size() - 1;
    while (last > 0 && (static_cast<unsigned char>(dialogue_.inputText[last]) & 0xc0) == 0x80) --last;
    dialogue_.inputText.erase(last);
}

int Game::variableValue(int id) const {
    auto it = variables_.find(id);
    return it == variables_.end() ? 0 : it->second;
}

void Game::setVariableValue(int id, int value) {
    const int previous = variableValue(id);
    if (id == 2714) {
        value = std::clamp(value, 0,
                           static_cast<int>(kSprintStaminaMaximum));
        sprintStamina_ = kSprintStaminaMaximum - value;
        if (sprintStamina_ >= kSprintStaminaMaximum) {
            recovering_ = false;
        } else if (previous < static_cast<int>(kSprintStaminaMaximum) &&
                   value >= static_cast<int>(kSprintStaminaMaximum)) {
            recovering_ = true;
        }
    }
    variables_[id] = value;
    if (globalMetaVariableIds_.count(id) &&
        (!objectValue(metaControls_,"variables").contains(std::to_string(id)) ||
         jInt(objectValue(metaControls_,"variables"),std::to_string(id).c_str())!=value)) {
        metaControls_["variables"][std::to_string(id)]=value;
        writeMetaControls();
    }
    if (previous != value)
        markEventPageConditionsFor(variableConditionEvents_, id);
    if (id == 2714) updateSprintMeterPicture();
}

std::string Game::actorName(int id) const {
    if (const ActorRuntime* state = findActorState(id)) return state->name;
    return jString(arrayAt(database("Actors"), static_cast<std::size_t>(std::max(0, id))), "name");
}

std::string Game::actorBattlerName(int id) const {
    if (const ActorRuntime* state = findActorState(id)) return state->battlerName;
    return jString(arrayAt(database("Actors"), static_cast<std::size_t>(std::max(0, id))),
                   "battlerName");
}

std::string Game::partyMemberName(int index) const {
    if (index < 1 || static_cast<std::size_t>(index) > partyActorIds_.size()) return {};
    return actorName(partyActorIds_[static_cast<std::size_t>(index - 1)]);
}

const ActorRuntime* Game::findActorState(int id) const {
    const auto it = actors_.find(id);
    return it == actors_.end() ? nullptr : &it->second;
}

int Game::actorParam(int actorId, int paramId) const {
    if (paramId < 0 || paramId >= 8) return 0;
    const ActorRuntime* state = findActorState(actorId);
    const auto& actor = arrayAt(database("Actors"), static_cast<std::size_t>(std::max(0, actorId)));
    const int classId = state ? state->classId : jInt(actor, "classId");
    const int level = state ? state->level : std::max(1, jInt(actor, "initialLevel", 1));
    const auto& klass = arrayAt(database("Classes"), static_cast<std::size_t>(std::max(0, classId)));
    const auto& rows = arrayAt(klass["params"], static_cast<std::size_t>(paramId));
    int base = intAt(rows, static_cast<std::size_t>(std::clamp(level, 1, 99)), 1);
    if (state) base += state->paramPlus[static_cast<std::size_t>(paramId)];
    if (state && paramId == 0 && state->maxHpOverride >= 0) base = state->maxHpOverride;
    if (state && paramId == 1 && state->maxMpOverride >= 0) base = state->maxMpOverride;

    double rate = 1.0;
    const auto applyTraits = [&rate, paramId](const Json& data) {
        const Json& traits = objectValue(data, "traits");
        if (!traits.is_array()) return;
        for (const Json& trait : traits)
            if (jInt(trait, "code") == 21 && jInt(trait, "dataId") == paramId)
                rate *= jDouble(trait, "value", 1.0);
    };
    applyTraits(actor);
    applyTraits(klass);

    for (std::size_t slot = 0; slot < 8; ++slot) {
        const Json& equip = actorEquipData(actorId, slot);
        if (!equip.is_object()) continue;
        base += intAt(objectValue(equip, "params"), static_cast<std::size_t>(paramId));
        applyTraits(equip);
    }

    if (state) {
        for (const int stateId : state->states)
            applyTraits(arrayAt(database("States"), static_cast<std::size_t>(stateId)));
    }
    if (state) rate *= 1.0 + state->buffs[paramId] * 0.25;
    return std::max(paramId == 1 ? 0 : 1, static_cast<int>(std::floor(base * rate + 0.5)));
}

ActorRuntime& Game::actorState(int id) {
    id = std::max(1, id);
    auto it = actors_.find(id);
    if (it != actors_.end()) return it->second;
    ActorRuntime state;
    state.id = id;
    const auto& actor = arrayAt(database("Actors"), static_cast<std::size_t>(id));
    state.level = std::max(1, jInt(actor, "initialLevel", 1));
    state.classId = jInt(actor, "classId");
    const Json& klass = arrayAt(database("Classes"),
        static_cast<std::size_t>(std::max(0, state.classId)));
    state.exp = mvExpForLevel(klass["expParams"], state.level);
    state.name = jString(actor, "name");
    state.nickname = jString(actor, "nickname");
    state.profile = jString(actor, "profile");
    state.characterName = jString(actor, "characterName");
    state.characterIndex = jInt(actor, "characterIndex");
    state.faceName = jString(actor, "faceName");
    state.faceIndex = jInt(actor, "faceIndex");
    state.battlerName = jString(actor, "battlerName");
    const auto& equips = actor["equips"];
    if (equips.is_array()) for (std::size_t i = 0; i < std::min<std::size_t>(8, equips.size()); ++i) state.equips[i] = intAt(equips, i);
    auto inserted = actors_.emplace(id, std::move(state));
    auto& created = inserted.first->second;
    created.equips = normalizeMenuEquipment(id, created.equips);
    created.hp = actorParam(id, 0);
    created.mp = actorParam(id, 1);
    return created;
}

int Game::gameDataOperand(const Json& p, int eventId) const {
    const int dataType = intAt(p, 4, -1);
    const int a = intAt(p, 5), b = intAt(p, 6);
    if (dataType == 0) return itemCounts_.count(a) ? itemCounts_.at(a) : 0;
    if (dataType == 1) return weaponCounts_.count(a) ? weaponCounts_.at(a) : 0;
    if (dataType == 2) return armorCounts_.count(a) ? armorCounts_.at(a) : 0;
    if (dataType == 3) {
        const ActorRuntime* st = findActorState(a);
        const auto& actor = arrayAt(database("Actors"), static_cast<std::size_t>(std::max(0, a)));
        const int level = st ? st->level : std::max(1, jInt(actor, "initialLevel", 1));
        switch (b) {
        case 0: return level;
        case 1: return st ? st->exp : 0;
        case 2: return st ? st->hp : actorParam(a, 0);
        case 3: return st ? st->mp : actorParam(a, 1);
        default: return (b >= 4 && b <= 11) ? actorParam(a, b - 4) : 0;
        }
    }
    if (dataType == 4) {
        if(a<0 || static_cast<std::size_t>(a)>=battle_.enemies.size())return 0;
        const auto& enemy=battle_.enemies[a];
        if(b==0)return enemy.hp;
        if(b==1)return enemy.mp;
        return b>=2 && b<=9?battleParam(true,a,b-2):0;
    }
    if (dataType == 5) {
        int x = playerX_, y = playerY_, d = playerDirection_;
        // MV Game_Interpreter.character() maps negative IDs to the player,
        // zero to the current event, and positive IDs to map events.
        if (a == 0) {
            if (const auto* ev = findRuntimeEvent(eventId)) { x = ev->x(); y = ev->y(); d = ev->direction; }
        } else if (a > 0) {
            if (const auto* ev = findRuntimeEvent(a)) { x = ev->x(); y = ev->y(); d = ev->direction; }
        }
        switch (b) {
        case 0: return x;
        case 1: return y;
        case 2: return d;
        case 3: return x * 48 + 24;
        case 4: return y * 48 + 48;
        default: return 0;
        }
    }
    if (dataType == 6) {
        if (a < 0 || static_cast<std::size_t>(a) >= partyActorIds_.size()) return 0;
        return partyActorIds_[static_cast<std::size_t>(a)];
    }
    if (dataType == 7) {
        switch (a) {
        case 0: return map_.id;
        case 1: return static_cast<int>(partyActorIds_.size());
        case 2: return gold_;
        case 3: return static_cast<int>(stepCount_);
        case 4: return static_cast<int>(playTimeSeconds_);
        case 5: return timerRemainingSeconds_ < 0.0 ? 0 : static_cast<int>(std::ceil(timerRemainingSeconds_));
        default: return 0; // Save/battle/win/escape counters are not exposed by this runtime yet.
        }
    }
    return 0;
}

bool Game::evaluateScriptCondition(const std::string& expression, int eventId) const {
    std::string s = expression;
    s.erase(std::remove_if(s.begin(), s.end(), [](unsigned char c) { return std::isspace(c); }), s.end());
    if (s == "true" || s == "1") return true;
    if (s == "false" || s == "0" || s.empty()) return false;
    if (!s.empty() && s[0] == '!') return !evaluateScriptCondition(s.substr(1), eventId);
    static const std::regex inputExpr(R"(Input\.isPressed\(['"](up|down|left|right|shift|ok|cancel)['"]\))");
    std::smatch inputMatch;
    if (std::regex_search(s, inputMatch, inputExpr)) return inputPressed_.count(inputMatch[1]) != 0;
    if (s.find("$gamePlayer.isMoving()") != std::string::npos) return playerMotionActive_;
    static const std::regex livingTroop(R"(\$gameTroop\.aliveMembers\(\)\.length(?:(===|==|!==|!=|>=|<=|>|<)(-?\d+))?)");
    if(std::regex_match(s,inputMatch,livingTroop)) {
        // MV aliveMembers filters hidden/dead battlers; escaped native enemies
        // likewise must not keep a troop's completion branch waiting forever.
        const int count=static_cast<int>(std::count_if(battle_.enemies.begin(),battle_.enemies.end(),
            [](const BattleEnemy& enemy){return !enemy.hidden && !enemy.escaped && enemy.hp>0;}));
        if(!inputMatch[1].matched)return count!=0;
        const int rhs=std::stoi(inputMatch[2]);const std::string op=inputMatch[1];
        if(op=="==" || op=="===")return count==rhs;
        if(op=="!=" || op=="!==")return count!=rhs;
        if(op==">")return count>rhs;
        if(op=="<")return count<rhs;
        if(op==">=")return count>=rhs;
        return count<=rhs;
    }
    static const std::regex noWeapons(R"(\$gameActors\.actor\((\d+)\)\.weapons\(\)\.length===0)");
    if (std::regex_search(s, inputMatch, noWeapons)) {
        const int actorId = std::stoi(inputMatch[1]);
        const ActorRuntime* actor = findActorState(actorId);
        const Json& initial = objectValue(arrayAt(database("Actors"),
            static_cast<std::size_t>(std::max(0, actorId))), "equips");
        const auto slots = menuEquipSlots(actorId);
        for (std::size_t slot = 0; slot < slots.size(); ++slot) {
            // Weapons and armors have independent IDs. An armor numbered 1
            // must not keep weapons().length nonzero after unequipping a limb-
            // incompatible weapon. Include actual dual-wield slots as weapons.
            if (slots[slot] != 1) continue;
            const int id = actor ? (slot < actor->equips.size() ? actor->equips[slot] : 0)
                : intAt(initial, slot);
            if (id > 0 && arrayAt(database("Weapons"), static_cast<std::size_t>(id)).is_object())
                return false;
        }
        return true;
    }
    static const std::regex switchExpr(R"(\$gameSwitches\.value\((\d+)\))");
    static const std::regex variableExpr(R"(\$gameVariables\.value\((\d+)\))");
    static const std::regex playerXExpr(R"(\$gamePlayer\.x)");
    static const std::regex playerYExpr(R"(\$gamePlayer\.y)");
    static const std::regex goldExpr(R"(\$gameParty\.gold\(\))");
    std::smatch m;
    std::string lhs;
    if (std::regex_search(s, m, switchExpr)) lhs = switchValue(std::stoi(m[1])) ? "1" : "0";
    else if (std::regex_search(s, m, variableExpr)) lhs = std::to_string(variableValue(std::stoi(m[1])));
    else if (std::regex_search(s, m, playerXExpr)) lhs = std::to_string(playerX_);
    else if (std::regex_search(s, m, playerYExpr)) lhs = std::to_string(playerY_);
    else if (std::regex_search(s, m, goldExpr)) lhs = std::to_string(gold_);
    else {
        static const std::regex thisEventX(R"(\$gameMap\.event\(this\._eventId\)\.x)");
        if (std::regex_search(s, m, thisEventX)) { const auto* ev = findRuntimeEvent(eventId); lhs = std::to_string(ev ? ev->x() : 0); }
        else return false;
    }
    static const std::regex comparison(R"((==={0,1}|!={1,2}|>=|<=|>|<)(-?\d+(?:\.\d+)?))");
    if (std::regex_search(s, m, comparison)) {
        const double left = std::strtod(lhs.c_str(), nullptr), right = std::strtod(std::string(m[2]).c_str(), nullptr);
        const std::string op = m[1];
        if (op == "==" || op == "===") return left == right;
        if (op == "!=" || op == "!==") return left != right;
        if (op == ">") return left > right;
        if (op == "<") return left < right;
        if (op == ">=") return left >= right;
        if (op == "<=") return left <= right;
    }
    return lhs != "0";
}

bool Game::switchValue(int id) const {
    auto it = switches_.find(id);
    return it != switches_.end() && it->second;
}

bool Game::sprintLocked() const {
    return recovering_ || sprintStamina_ <= 0.0;
}

bool Game::canStartSprint() const {
    return !recovering_ && sprintStamina_ > 0.0;
}

bool Game::actorHasSkill(int actorId, int skillId) const {
    const auto* actor = findActorState(actorId);
    if (actor && actor->skills.count(skillId)) return true;
    const auto& data = arrayAt(database("Actors"),std::max(0,actorId));
    const int classId = actor ? actor->classId : jInt(data,"classId");
    const int level = actor ? actor->level : jInt(data,"initialLevel",1);
    for (const auto& learning : objectValue(arrayAt(database("Classes"),std::max(0,classId)),"learnings"))
        if (jInt(learning,"skillId")==skillId && jInt(learning,"level",1)<=level) return true;
    for (const auto* object : battleTraitObjects(false,actorId))
        for (const auto& trait : objectValue(*object,"traits"))
            if (jInt(trait,"code")==43 && jInt(trait,"dataId")==skillId) return true;
    return false;
}

void Game::updateSprintStamina(double dt) {
    // The original sprint events are map parallel events, paused in battle.
    if (battle_.active) return;
    const double elapsed = std::max(0.0, dt);
    if (sprintMovementActive_ && !recovering_ && sprintStamina_ > 0.0) {
        sprintStamina_ = std::max(
            0.0, sprintStamina_ - kSprintDrainPerSecond * elapsed);
        if (sprintStamina_ <= 0.0) {
            sprintStamina_ = 0.0;
            recovering_ = true;
        }
    } else if (!sprintMovementActive_ &&
               sprintStamina_ < kSprintStaminaMaximum) {
        sprintStamina_ = std::min(
            kSprintStaminaMaximum,
            sprintStamina_ + kSprintRechargePerSecond * elapsed);
        if (sprintStamina_ >= kSprintStaminaMaximum) {
            sprintStamina_ = kSprintStaminaMaximum;
            recovering_ = false;
        }
    }

    const double fatigue = kSprintStaminaMaximum - sprintStamina_;
    const int meterValue = std::clamp(
        static_cast<int>(std::floor(fatigue + 1e-9)),
        0, static_cast<int>(kSprintStaminaMaximum));
    if (variableValue(2714) != meterValue) {
        variables_[2714] = meterValue;
        markEventPageConditionsFor(variableConditionEvents_, 2714);
    }
    updateSprintMeterPicture(dt);
}

void Game::updateSprintMeterPicture(double dt) {
    const std::string pictureId = "18";
    const double elapsed = std::max(0.0, dt);
    if (!pluginState_.contains("pictures") ||
        !pluginState_["pictures"].is_object()) {
        if (sprintStamina_ >= kSprintStaminaMaximum) {
            sprintMeterFadeRemaining_ = 0.0;
            sprintMeterFadeActive_ = false;
            return;
        }
        pluginState_["pictures"] = Json::object();
    }
    Json& pictures = pluginState_["pictures"];
    const bool hasPicture = pictures.contains(pictureId);
    const bool isStaminaPicture = hasPicture &&
        (jBool(pictures[pictureId], "nativeSprintMeter") ||
         jString(pictures[pictureId], "name").rfind("meter_", 0) == 0);
    if (sprintStamina_ >= kSprintStaminaMaximum) {
        if (!isStaminaPicture) {
            sprintMeterFadeRemaining_ = 0.0;
            sprintMeterFadeActive_ = false;
            return;
        }
        Json& picture = pictures[pictureId];
        if (!sprintMeterFadeActive_) {
            sprintMeterFadeActive_ = true;
            sprintMeterFadeRemaining_ = kSprintMeterFadeSeconds;
            sprintMeterFadeStartOpacity_ = std::clamp(
                jInt(picture, "opacity", 200), 0, 255);
        } else {
            sprintMeterFadeRemaining_ = std::max(
                0.0, sprintMeterFadeRemaining_ - elapsed);
        }
        if (sprintMeterFadeRemaining_ <= 0.0) {
            pictures.erase(pictureId);
            sprintMeterFadeActive_ = false;
            return;
        }
        picture["opacity"] = static_cast<int>(std::lround(
            sprintMeterFadeStartOpacity_ *
            sprintMeterFadeRemaining_ / kSprintMeterFadeSeconds));
        return;
    }
    if (hasPicture && !isStaminaPicture) {
        sprintMeterFadeRemaining_ = 0.0;
        sprintMeterFadeActive_ = false;
        return;
    }

    sprintMeterFadeRemaining_ = 0.0;
    sprintMeterFadeStartOpacity_ = 200;
    sprintMeterFadeActive_ = false;
    const double fatigue = kSprintStaminaMaximum - sprintStamina_;
    const int frame = std::clamp(
        static_cast<int>(std::floor(fatigue + 1e-9)) + 1,
        1, static_cast<int>(kSprintStaminaMaximum));
    pictures[pictureId] = Json{
        {"id", 18}, {"name", "meter_" + std::to_string(frame)},
        {"origin", 0}, {"x", 2}, {"y", 2}, {"scaleX", 80},
        {"scaleY", 50}, {"opacity", 200}, {"blendMode", 0},
        {"angle", 0.0}, {"nativeSprintMeter", true}
    };
}

void Game::setSwitchValue(int id, bool value) {
    const bool previous = switchValue(id);
    switches_[id] = value;
    if (globalMetaSwitchIds_.count(id) &&
        (!objectValue(metaControls_,"switches").contains(std::to_string(id)) ||
         jBool(objectValue(metaControls_,"switches"),std::to_string(id).c_str())!=value)) {
        metaControls_["switches"][std::to_string(id)]=value;
        writeMetaControls();
    }
    if (previous != value)
        markEventPageConditionsFor(switchConditionEvents_, id);
}

std::string Game::selfKey(int mapId, int eventId, const std::string& letter) const {
    return std::to_string(mapId) + "," + std::to_string(eventId) + "," + letter;
}

void Game::setSelfSwitchValue(const std::string& key, bool value) {
    const auto current = selfSwitches_.find(key);
    const bool previous = current != selfSwitches_.end() && current->second;
    selfSwitches_[key] = value;
    if (previous != value) {
        std::istringstream keyStream(key);
        int mapId = 0;
        int eventId = 0;
        char firstSeparator = '\0';
        char secondSeparator = '\0';
        if (keyStream >> mapId >> firstSeparator >> eventId >> secondSeparator &&
            firstSeparator == ',' && secondSeparator == ',' && mapId == map_.id) {
            markEventPageConditionsFor(selfSwitchConditionEvents_, eventId);
        }
    }
}

void Game::noteItemCountChange(int itemId, int previousCount, int nextCount) {
    // Owned items provide synthesis recipes (a soul stone shard provides
    // Soul stone). Refresh both recipe visibility and ingredient quantities
    // when inventory changes, rather than keeping a previously empty list.
    if (previousCount != nextCount) synthesisMenuCache_.reset();
    if ((previousCount > 0) != (nextCount > 0))
        markEventPageConditionsFor(itemConditionEvents_, itemId);
}

void Game::indexEventPageConditions(const MapEvent& event) {
    automaticMapEventIndexDirty_ = true;
    const Json& pages = objectValue(event.data, "pages");
    if (!pages.is_array()) return;

    for (const Json& page : pages) {
        const Json& conditions = objectValue(page, "conditions");
        const auto add = [&event](auto& index, int conditionId) {
            index[conditionId].insert(event.id());
        };
        if (jBool(conditions, "switch1Valid"))
            add(switchConditionEvents_, jInt(conditions, "switch1Id"));
        if (jBool(conditions, "switch2Valid"))
            add(switchConditionEvents_, jInt(conditions, "switch2Id"));
        if (jBool(conditions, "variableValid"))
            add(variableConditionEvents_, jInt(conditions, "variableId"));
        if (jBool(conditions, "selfSwitchValid"))
            add(selfSwitchConditionEvents_, event.id());
        if (jBool(conditions, "actorValid"))
            add(actorConditionEvents_, jInt(conditions, "actorId"));
        if (jBool(conditions, "itemValid"))
            add(itemConditionEvents_, jInt(conditions, "itemId"));
    }
}

void Game::markEventPageConditionsFor(
    const std::unordered_map<int, std::unordered_set<int>>& index,
    int conditionId) {
    const auto events = index.find(conditionId);
    if (events != index.end())
        dirtyEventPageIds_.insert(events->second.begin(), events->second.end());
}

void Game::loadMap(int id, int x, int y, int direction, bool startEvents) {
    automaticMapEventIndexDirty_ = true;
    eventPageConditionsDirty_ = true;
    dirtyEventPageIds_.clear();
    switchConditionEvents_.clear();
    variableConditionEvents_.clear();
    selfSwitchConditionEvents_.clear();
    actorConditionEvents_.clear();
    itemConditionEvents_.clear();
    writeStartupLog("Game::loadMap: loading map " + std::to_string(id) + ".");
    const fs::path path = root_ / "data" / ("Map" + (id < 10 ? std::string("00") : id < 100 ? std::string("0") : std::string()) + std::to_string(id) + ".json");
    if (!fs::exists(path)) throw std::runtime_error("Map JSON does not exist: " + path.string());
    map_ = MapData{};
    map_.id = id;
    if(id==143)pluginState_["playerTransparent"]=true;
    map_.raw = loadJson(path);
    if (id == 161 && variableValue(1814) > 0) {
        // ENDING_MACHINE: everybody accompanying the protagonist joins Logic.
        // Credits otherwise exclude only the selected protagonist, since their
        // survivor branches read world death flags rather than party membership.
        // Use the same contestant flags as Common Event 53 (deathCheck), but do
        // not kill HP, spawn corpses or remove the party during the ending.
        constexpr std::array<std::pair<int,int>,8> contestantDeaths{{
            {1,3485},{3,3552},{4,2815},{5,2637},
            {6,3774},{15,2695},{13,2676},{14,3433}
        }};
        for (const auto& contestant : contestantDeaths) {
            if (std::find(partyActorIds_.begin(),partyActorIds_.end(),contestant.first)==partyActorIds_.end()) continue;
            if (!switchValue(contestant.second)) {
                setSwitchValue(contestant.second,true);
                setVariableValue(201,std::max(0,variableValue(201)-1));
            }
        }
    }
    if (id == 129) pluginState_["dayTitle"] = Json{{"frames",0.0},{"leaving",false}};
    else pluginState_.erase("dayTitle");
    // Game_Map.setupBattleback resets event overrides on every map setup.
    pluginState_.erase("battlebacks");
    writeStartupLog("Game::loadMap: map JSON parsed for map " + std::to_string(id) + ".");
    map_.width = jInt(map_.raw, "width");
    map_.scrollType = jInt(map_.raw,"scrollType");
    map_.height = jInt(map_.raw, "height");
    map_.tilesetId = jInt(map_.raw, "tilesetId");
    const Json& tileData = arrayValue(map_.raw, "data");
    map_.tiles.reserve(tileData.size());
    for (const Json& tile : tileData) {
        try { map_.tiles.push_back(tile.get<std::int32_t>()); }
        catch (...) { map_.tiles.push_back(0); }
    }
    map_.raw.erase("data");
    mapDisplayOffsetX_ = mapDisplayOffsetY_ = mapScrollRemaining_ = 0.0;
    // Galv Layer Graphics map-note declarations are part of the actual maps.
    // The note lines omit mapId, while plugin commands include it.
    {
        const std::string note = jString(map_.raw, "note");
        if (lower(note).find("daynight") != std::string::npos)
            map_.terraxLightingAuthored = true;
        std::istringstream noteLines(note);
        std::string line;
        EventRunner noteRunner;
        while (std::getline(noteLines, line)) {
            line = line.substr(line.find_first_not_of(" \t") == std::string::npos ? line.size() : line.find_first_not_of(" \t"));
            const std::string lowered = lower(line);
            std::istringstream tag(line);
            std::string kind;
            tag >> kind;
            const std::string loweredKind = lower(kind);
            if (loweredKind == "light" || loweredKind == "fire" ||
                loweredKind == "daynight" || loweredKind == "flashlight")
                map_.terraxLightingAuthored = true;
            if (lowered.rfind("layer ", 0) == 0 || lowered.rfind("layer_s ", 0) == 0) {
                const auto split = line.find_first_of(" \t");
                if (split != std::string::npos) executePluginCommand(noteRunner, line.substr(0, split) + " " + std::to_string(id) + line.substr(split));
            }
        }
    }
    playerX_ = std::clamp(map_.roundX(x), 0, std::max(0, map_.width - 1));
    playerY_ = std::clamp(map_.roundY(y), 0, std::max(0, map_.height - 1));
    playerDiagonalDirection_ = 0;
    playerMotionFromX_ = playerX_;
    playerMotionFromY_ = playerY_;
    playerMotionElapsed_ = playerMotionDuration_ = 0.0;
    playerMotionActive_ = false;
    playerDirection_ = direction == 0 ? 2 : direction;
    partyFollowers_.clear();
    synchronizePartyFollowers();
    moveAccumulator_ = 0.0;
    playerMovementInputActive_ = false;
    playerMovementStartPending_ = false;
    menuMoveXLast_ = 0;
    playerMovementInputX_ = 0;
    playerMovementInputY_ = 0;
    playerAnimationAccumulator_ = 0.0;
    playerPattern_ = 1;
    playerSprintAnimationActive_ = false;
    sprintMovementActive_ = false;
    const auto& tileset = arrayAt(tilesets_, static_cast<std::size_t>(map_.tilesetId));
    const auto& flags = tileset["flags"];
    if (flags.is_array()) {
        map_.tilesetFlags.reserve(flags.size());
        for (const auto& f : flags) { try { map_.tilesetFlags.push_back(f.get<int>()); } catch (...) { map_.tilesetFlags.push_back(0); } }
    }
    setupMapFootsteps();
    // Map-level autoplay BGM/BGS are part of the map JSON, not event commands.
    struct MapAudioSetting { const char* enabledKey; const char* dataKey; const char* category; };
    for (const auto& entry : {MapAudioSetting{"autoplayBgm", "bgm", "bgm"}, MapAudioSetting{"autoplayBgs", "bgs", "bgs"}}) {
        const auto& audio = map_.raw[entry.dataKey];
        if (jBool(map_.raw, entry.enabledKey) && audio.is_object()) {
            AudioCue cue;
            cue.category = entry.category;
            cue.name = jString(audio, "name");
            cue.volume = std::clamp(jInt(audio, "volume", 90), 0, 100);
            cue.pitch = std::clamp(jInt(audio, "pitch", 100), 50, 150);
            cue.pan = std::clamp(jInt(audio, "pan", 0), -100, 100);
            // MV AudioManager.playBgm/playBgs stop the old stream before checking for an empty name.
            if (cue.name.empty()) cue.action = "stop";
            pluginState_[std::string("current")+(std::string(entry.category)=="bgm"?"Bgm":"Bgs")]=audio;
            audioCues_.push_back(std::move(cue));
        }
    }
    Json& events = map_.raw["events"];
    if (events.is_array()) {
        for (auto& ev : events) {
            if (ev.is_object()) {
                MapEvent runtime;
                runtime.data = std::move(ev);
                runtime.activePageIndex = activePageIndex(runtime);
                if (runtime.activePageIndex >= 0) {
                    const Json& page = arrayAt(runtime.data["pages"], static_cast<std::size_t>(runtime.activePageIndex));
                    const Json& image = objectValue(page, "image");
                    runtime.direction = jInt(image, "direction", 2);
                    runtime.originalPageDirection = runtime.direction;
                    runtime.originalPattern = jInt(image, "pattern", 1);
                    runtime.animationPattern = runtime.originalPattern;
                }
                runtime.initialX = runtime.x();
                runtime.initialY = runtime.y();
                const Json& firstPage = arrayAt(objectValue(runtime.data, "pages"), 0);
                runtime.initialDirection = jInt(objectValue(firstPage, "image"), "direction", 2);
                if (isSaveEventLocation(runtime)) {
                    // YEP_SaveEventLocations.Game_Event.loadLocation keys positions by map and event.
                    const std::string key = std::to_string(id) + ":" + std::to_string(runtime.id());
                    const auto saved = savedEventLocations_.find(key);
                    if (saved != savedEventLocations_.end()) {
                        runtime.setPosition(saved->second[0], saved->second[1]);
                        runtime.direction = saved->second[2];
                    } else {
                        saveEventLocation(runtime);
                    }
                }
                resetEventChaseSettings(runtime);
                // TerraxLighting uses event-note tags rather than event commands.
                // Preserve the parsed source values on the runtime event so the
                // renderer can position lights against the event's live location.
                const std::string eventNote = jString(runtime.data, "note");
                std::istringstream noteStream(eventNote);
                std::string noteLine;
                while (std::getline(noteStream, noteLine)) {
                    std::istringstream tag(noteLine);
                    std::string kind; tag >> kind;
                    const std::string loweredKind = lower(kind);
                    if (loweredKind == "light" || loweredKind == "fire" ||
                        loweredKind == "daynight" || loweredKind == "flashlight")
                        map_.terraxLightingAuthored = true;
                    if (loweredKind == "light" || loweredKind == "fire") {
                        double radius = 0.0; std::string color;
                        if (!(tag >> radius >> color) || radius <= 0.0) continue;
                        Json light = Json::object();
                        light["kind"] = loweredKind; light["radius"] = radius; light["color"] = color;
                        std::string option; int lightId = 0;
                        while (tag >> option) {
                            const std::string loweredOption = lower(option);
                            try {
                                if (!option.empty() && (option[0] == 'B' || option[0] == 'b')) light["brightness"] = std::stod(option.substr(1)) / 100.0;
                                else if (!option.empty() && (option[0] == 'D' || option[0] == 'd')) light["direction"] = std::stoi(option.substr(1));
                                else lightId = std::stoi(option);
                            } catch (...) {}
                        }
                        if (lightId > 0) light["id"] = lightId;
                        runtime.data["_terraLight"] = std::move(light);
                        pluginState_["lighting"]["enabled"] = true;
                    } else if (loweredKind == "flashlight") {
                        Json beam = Json::object();
                        std::string value;
                        if (tag >> value) beam["length"] = std::strtod(value.c_str(), nullptr);
                        if (tag >> value) beam["width"] = std::strtod(value.c_str(), nullptr);
                        if (tag >> value) beam["color"] = value;
                        if (tag >> value) beam["enabled"] = (value != "0" && lower(value) != "off");
                        if (tag >> value) beam["direction"] = std::strtol(value.c_str(), nullptr, 10);
                        runtime.data["_terraFlashlight"] = std::move(beam);
                    }
                }
                map_.runtimeEvents.push_back(std::move(runtime));
            }
        }
    }
    map_.initializeRitualCircleInteractions();
    map_.raw.erase("events");
    for (const MapEvent& event : map_.runtimeEvents)
        indexEventPageConditions(event);
    writeStartupLog("Game::loadMap: map events initialized for map " + std::to_string(id) + ".");
    runners_.clear();
    pendingRunners_.clear();
    dialogue_ = Dialogue{};
    resetMapGab();
    if(startEvents)startMapEvents();
    addDiagnostic("Entered map " + std::to_string(id) + " (" + std::to_string(map_.width) + "x" + std::to_string(map_.height) + ").");
    writeStartupLog("Game::loadMap: map " + std::to_string(id) + " ready.");
}

bool Game::pageConditionsMet(const Json& c, int eventId) const {
    if (jBool(c, "switch1Valid") && !switchValue(jInt(c, "switch1Id"))) return false;
    if (jBool(c, "switch2Valid") && !switchValue(jInt(c, "switch2Id"))) return false;
    if (jBool(c, "variableValid") && variableValue(jInt(c, "variableId")) < jInt(c, "variableValue")) return false;
    if (jBool(c, "selfSwitchValid")) {
        const std::string key = selfKey(map_.id, eventId, jString(c, "selfSwitchCh", "A"));
        const auto it = selfSwitches_.find(key);
        if (it == selfSwitches_.end() || !it->second) return false;
    }
    if (jBool(c, "actorValid")) {
        const int actorId = jInt(c, "actorId");
        if (std::find(partyActorIds_.begin(), partyActorIds_.end(), actorId) == partyActorIds_.end()) return false;
    }
    if (jBool(c, "itemValid")) {
        const int itemId = jInt(c, "itemId");
        const auto it = itemCounts_.find(itemId);
        if (it == itemCounts_.end() || it->second <= 0) return false;
    }
    return true;
}

int Game::activePageIndex(const MapEvent& ev) const {
    const Json& pages = objectValue(ev.data, "pages");
    if (!pages.is_array()) return -1;
    for (std::size_t i = pages.size(); i > 0; --i) {
        if (pageConditionsMet(objectValue(pages[i - 1], "conditions"), ev.id())) {
            return static_cast<int>(i - 1);
        }
    }
    return -1;
}

const Json* Game::activePage(const MapEvent& ev) const {
    const int pageIndex = activePageIndex(ev);
    if (pageIndex < 0) return nullptr;
    const Json& pages = objectValue(ev.data, "pages");
    return &pages[static_cast<std::size_t>(pageIndex)];
}

void Game::refreshEventPages() {
    const bool refreshAll = eventPageConditionsDirty_;
    if (refreshAll) automaticMapEventIndexDirty_ = true;
    if (!refreshAll && dirtyEventPageIds_.empty()) return;
    for (auto& event : map_.runtimeEvents) {
        if (!refreshAll && dirtyEventPageIds_.count(event.id()) == 0) continue;
        const int pageIndex = activePageIndex(event);
        if (pageIndex == event.activePageIndex) continue;
        event.activePageIndex = pageIndex;
        if (pageIndex < 0) { resetEventChaseSettings(event); continue; }
        const Json& pages = objectValue(event.data, "pages");
        const Json& page = pages[static_cast<std::size_t>(pageIndex)];
        const Json& image = objectValue(page, "image");
        // MV setupPageSettings replaces the route and these page-owned flags.
        // Leaving them behind can skip chase setup scripts or keep a pursuing
        // enemy through/direction-fixed after a cutscene or a map-state change.
        for (const char* key : {"_routeImage", "_routeMoveSpeed", "_routeMoveFrequency",
                "_routeWalkAnimation", "_routeStepAnimation", "_routeDirectionFix", "_routeThrough"})
            event.data.erase(key);
        event.forcedRouteActive = false;
        event.forcedRoute = Json{};
        event.routeIndex = 0;
        event.originalRouteIndex = 0;
        const int pageDirection = jInt(image, "direction", 2);
        if (event.originalPageDirection != pageDirection) {
            event.originalPageDirection = pageDirection;
            event.direction = pageDirection;
            event.stopCount = 0.0;
        }
        const int pagePattern = jInt(image, "pattern", 1);
        if (event.originalPattern != pagePattern) {
            event.originalPattern = pagePattern;
            event.animationPattern = pagePattern;
        }
        resetEventChaseSettings(event);
        saveEventLocation(event);
    }
    eventPageConditionsDirty_ = false;
    dirtyEventPageIds_.clear();
}

void Game::startEvent(const MapEvent& ev, int trigger,
                      const Json* selectedPage, int selectedPageIndex) {
#if TERMINA_ENABLE_DEBUG_TOOLS
    if (jBool(pluginState_, "sprintFilterProbe")) return;
#endif
    if (trigger == 3 || trigger == 4) {
        const auto alreadyRunning = [&ev, this](const EventRunner& runner) {
            return runner.active && runner.mapId == map_.id && runner.eventId == ev.id() &&
                runner.commonEventId == 0 && (runner.autorun || runner.parallel);
        };
        if (std::any_of(runners_.begin(), runners_.end(), alreadyRunning) ||
            std::any_of(pendingRunners_.begin(), pendingRunners_.end(), alreadyRunning)) return;
    }
    int pageIndex = selectedPageIndex;
    const Json* page = selectedPage;
    if (!page) {
        pageIndex = activePageIndex(ev);
        const Json& pages = objectValue(ev.data, "pages");
        if (pages.is_array() && pageIndex >= 0 &&
            static_cast<std::size_t>(pageIndex) < pages.size()) {
            page = &pages[static_cast<std::size_t>(pageIndex)];
        }
    }
    if (!page || jInt(*page, "trigger", -1) != trigger) return;
    const Json& list = (*page)["list"];
    if (!list.is_array() || std::none_of(list.begin(), list.end(), [](const Json& command) {
            return jInt(command,"code") != 0;
        })) return;
    if (trigger != 4) {
        // MV runs one foreground map interpreter. Include pending starts:
        // diagonal/follower touch checks can reach several adjacent trigger
        // tiles before any of their runners has begun executing.
        const auto busy=[](const EventRunner& runner) {return runner.active && !runner.parallel;};
        if (std::any_of(runners_.begin(),runners_.end(),busy) ||
            std::any_of(pendingRunners_.begin(),pendingRunners_.end(),busy)) return;
    }
    for (const auto& r : runners_) if (r.active && r.eventId == ev.id() && r.trigger == trigger) return;
    if (map_.id == 155 && ev.id() == 1 && pageIndex == 4 && !characterSelectionBeforeName_)
        characterSelectionBeforeName_ = CharacterSelectionSnapshot{partyActorIds_, switches_, screenPictures()};
    EventRunner runner;
    runner.serial = nextRunnerSerial_++;
    runner.mapId = map_.id;
    runner.eventId = ev.id();
    runner.selfSwitchKey = selfKey(map_.id, ev.id(), "A");
    runner.trigger = trigger;
    runner.parallel = (trigger == 4);
    runner.autorun = (trigger == 3);
    runner.pageIndex = pageIndex;
    runner.stack.push_back(EventFrame{list, 0});
    pendingRunners_.push_back(std::move(runner));
}

void Game::startMapEvents() {
    // The authored page lists are immutable at runtime. Keep every event that
    // could ever have an automatic page, then test its current selected page.
    // New/spawned/restored maps invalidate this derived index.
    if (automaticMapEventIndexDirty_ || automaticMapEventCount_ != map_.runtimeEvents.size()) {
        automaticMapEventIndices_.clear();
        for (std::size_t i=0;i<map_.runtimeEvents.size();++i) {
            const auto& pages=arrayValue(map_.runtimeEvents[i].data,"pages");
            if (std::any_of(pages.begin(),pages.end(),[](const Json& page) {
                const int trigger=jInt(page,"trigger",-1);return trigger==3 || trigger==4;
            })) automaticMapEventIndices_.push_back(i);
        }
        automaticMapEventCount_=map_.runtimeEvents.size();
        automaticMapEventIndexDirty_=false;
    }
    for (const std::size_t index : automaticMapEventIndices_) {
        const auto& ev=map_.runtimeEvents[index];
        if (!ev.active) continue;
        // These Map114 pages duplicate the legacy run_meter logic now handled natively.
        if (map_.id == 114 && (ev.id() == 340 || ev.id() == 348)) continue;
        const Json* page = cachedSelectedPage(ev);
        if (!page) continue;
        const int trigger = jInt(*page, "trigger", -1);
        if (trigger == 3 || trigger == 4)
            startEvent(ev, trigger, page, ev.activePageIndex);
    }
    // Runner commands may change switches; scan common-event triggers once after page refresh.
    startCommonEvents();
}

void Game::startCommonEvents() {
    const auto& common = database("CommonEvents");
    if (!common.is_array()) return;
    for (const std::size_t id : switchTriggeredCommonEventIds_) {
        if (id >= common.size()) continue;
        // Native stamina replaces the old meter, cooldown and exhaustion runners.
        if (id == 573 || id == 574 || id == 575 || id == 582) continue;
        const auto& ce = common[id];
        if (!ce.is_object()) continue;
        const int trigger = jInt(ce, "trigger");
        const int switchId = jInt(ce, "switchId");
        if ((trigger != 1 && trigger != 2) || !switchValue(switchId)) continue;
        bool alreadyRunning = false;
        for (const auto& r : runners_) if (r.active && r.commonEventId == static_cast<int>(id)) alreadyRunning = true;
        for (const auto& r : pendingRunners_) if (r.active && r.commonEventId == static_cast<int>(id)) alreadyRunning = true;
        if (alreadyRunning) continue;
        const auto& list = ce["list"];
        if (!list.is_array() || list.empty()) continue;
        EventRunner runner;
        runner.serial = nextRunnerSerial_++;
        runner.mapId = map_.id;
        runner.eventId = 0;
        runner.commonEventId = static_cast<int>(id);
        runner.trigger = trigger;
        runner.autorun = trigger == 1;
        runner.parallel = trigger == 2;
        runner.stack.push_back(EventFrame{list, 0});
        pendingRunners_.push_back(std::move(runner));
    }
}

void Game::startReservedCommonEvent(int commonEventId) {
    if (commonEventId <= 0) return;
    for (const auto& runner : runners_) {
        if (runner.active && runner.commonEventId == commonEventId) return;
    }
    for (const auto& runner : pendingRunners_) {
        if (runner.active && runner.commonEventId == commonEventId) return;
    }
    const Json& commonEvents = database("CommonEvents");
    const Json& commonEvent = arrayAt(commonEvents, static_cast<std::size_t>(commonEventId));
    const Json& list = arrayValue(commonEvent, "list");
    if (!list.is_array() || list.empty()) {
        addDiagnostic("YEP_EventChasePlayer requested missing or empty common event " +
            std::to_string(commonEventId) + " on map " + std::to_string(map_.id) + ".");
        return;
    }
    EventRunner runner;
    runner.serial = nextRunnerSerial_++;
    runner.mapId = map_.id;
    runner.commonEventId = commonEventId;
    runner.battleTroopEvent = battle_.active;
    runner.stack.push_back(takeCommonEventFrame(commonEventId));
    pendingRunners_.push_back(std::move(runner));
}

void Game::resetEventChaseSettings(MapEvent& event) {
    event.diagonalEnabled = -1;
    const Json* page = activePage(event);
    const double pageSpeed = page ? jDouble(*page, "moveSpeed", 3.0) : 3.0;
    event.chaseRange = 0;
    event.fleeRange = 0;
    event.moveSpeed = pageSpeed;
    event.chaseSpeed = pageSpeed;
    event.fleeSpeed = pageSpeed;
    event.defaultSpeed = pageSpeed;
    event.sightLock = eventChaseSightLock_;
    event.sightLockRemainingSeconds = 0.0;
    event.alertTimerSeconds = 0.0;
    event.chaseStaggerFrames = 0.0;
    event.alertCooldown = 0;
    event.alertCommonEvent = eventChaseAlertCommonEvent_;
    event.alertBalloon = eventChaseAlertBalloon_;
    event.alertSound = eventChaseAlertSound_;
    event.alertSoundVolume = 100;
    event.alertSoundPitch = 100;
    event.alertSoundPan = 0;
    event.returnWait = eventChaseReturnWait_;
    event.returnRemainingSeconds = 0.0;
    event.seePlayer = eventChaseSeePlayer_;
    event.returnAfter = eventChaseReturnAfter_;
    event.chasing = false;
    event.fleeing = false;
    event.returning = false;
    event.alerted = false;
    event.startX = event.x();
    event.startY = event.y();
    event.startDirection = event.direction;
}

bool Game::isSaveEventLocation(MapEvent& event) const {
    if (!saveEventLocationsPluginEnabled_) return false;
    if (event.saveLocationTagChecked) return event.saveLocationEnabled;

    static const std::regex saveLocationTag(R"(<\s*save event locations?\s*>)", std::regex::icase);
    event.saveLocationEnabled =
        std::regex_search(jString(event.data, "note"), saveLocationTag) ||
        std::regex_search(jString(map_.raw, "note"), saveLocationTag);
    event.saveLocationTagChecked = true;
    return event.saveLocationEnabled;
}

void Game::saveEventLocation(MapEvent& event) {
    if (!isSaveEventLocation(event)) return;
    const std::string key = std::to_string(map_.id) + ":" + std::to_string(event.id());
    savedEventLocations_[key] = {event.x(), event.y(), event.direction};
}

void Game::resetEventLocations() {
    for (auto& event : map_.runtimeEvents) {
        if (event.spawned) continue;
        event.setPosition(event.initialX, event.initialY);
        event.direction = event.initialDirection;
        saveEventLocation(event);
    }
}

void Game::transferPlayer(int mapId, int x, int y, int direction) {
    // Game_Player.performTransfer calls refresh after locating the player.
    pluginState_.erase("playerImageOverride");
    pluginState_.erase("playerImageOverrideIndex");
    const int arrivalDirection = direction > 0 &&
        !jBool(pluginState_, "playerDirectionFix", false) ? direction : playerDirection_;
    if (mapId == map_.id) {
        map_.nameShowFrames=150;map_.nameOpacity=0;
        // MV performs a locate, not Game_Map.setup, for same-map transfers.
        // NPC positions, chase locks, parallel events and page routes survive.
        playerX_ = std::clamp(map_.roundX(x), 0, std::max(0, map_.width - 1));
        playerY_ = std::clamp(map_.roundY(y), 0, std::max(0, map_.height - 1));
        playerDirection_ = isLadderTile(playerX_, playerY_) &&
            !jBool(pluginState_, "playerDirectionFix", false) ? 8 : arrivalDirection;
        playerDiagonalDirection_ = 0;
        playerMotionFromX_ = playerX_; playerMotionFromY_ = playerY_;
        playerMotionElapsed_ = playerMotionDuration_ = 0.0;
        playerMotionActive_ = false;
        playerMovementInputActive_ = playerMovementStartPending_ = false;
        playerMovementInputX_ = playerMovementInputY_ = 0;
        moveAccumulator_ = playerAnimationAccumulator_ = 0.0;
        playerPattern_ = 1;
        playerSprintAnimationActive_ = sprintMovementActive_ = false;
        mapDisplayOffsetX_ = mapDisplayOffsetY_ = 0.0;
        synchronizePartyFollowers();
        for (auto& runner : runners_) runner.waitingForTransfer = false;
        for (auto& runner : pendingRunners_) runner.waitingForTransfer = false;
        return;
    }
    std::vector<EventRunner> transferContinuations;
    for (auto it = runners_.begin(); it != runners_.end();) {
        if (it->waitingForTransfer) {
            it->waitingForTransfer = false;
            transferContinuations.push_back(std::move(*it));
            it = runners_.erase(it);
        } else {
            ++it;
        }
    }
    // MV resumes the existing foreground interpreter before selecting a new
    // destination autorun. Door animation switches are cleared by its authored
    // Room_CHANGE continuation; scheduling early can queue an unrelated door.
    loadMap(mapId, x, y, arrivalDirection, false);
    if (isLadderTile(playerX_, playerY_) && !jBool(pluginState_, "playerDirectionFix", false))
        playerDirection_ = 8;
    for (auto& runner : transferContinuations) runners_.push_back(std::move(runner));
    synchronizePartyFollowers();
    startMapEvents();
}

bool Game::isTilePassable(int x, int y, int direction) const {
    x=map_.roundX(x);y=map_.roundY(y);
    if (!map_.valid(x, y)) return false;
    // MV direction bits: down=1, left=2, right=4, up=8. A flagged tile blocks that side.
    const int bit = direction == 2 ? 1 : direction == 4 ? 2 : direction == 6 ? 4 : 8;
    for (int z = 3; z >= 0; --z) {
        const int tileId = map_.tile(x, y, z);
        if (tileId < 0) continue;
        // MV treats undefined flag entries as zero, including the nightclub's
        // invisible A5 walkable tiles. Tile zero normally has the star flag.
        const auto index = static_cast<std::size_t>(tileId);
        const int flags = index < map_.tilesetFlags.size()
            ? map_.tilesetFlags[index] : (tileId == 0 ? 0x10 : 0);
        if (flags & 0x10) continue; // star/overhead tiles do not determine passage
        return (flags & bit) == 0;
    }
    // Empty space and overhead-only walls have no layer granting passage.
    return false;
}

void Game::checkTouchEvents(int x, int y) {
    x=map_.roundX(x);y=map_.roundY(y);
    for (const auto& ev : map_.runtimeEvents) {
        if (!ev.active || ev.x() != x || ev.y() != y) continue;
        const Json* page = activePage(ev);
        if (!page) continue;
        const int trigger = jInt(*page, "trigger", -1);
        const Json& commands = objectValue(*page, "list");
        // Termina's carriage exits use trigger-1 on above-character pages with command201.
        const bool transferOnTouch = trigger == 1 && commands.is_array() &&
            std::any_of(commands.begin(), commands.end(), [](const Json& command) {
                return jInt(command, "code") == 201;
            });
        const double priorityType = jDouble(*page, "priorityType", 1.0);
        const bool aboveCharacterPriority = std::abs(priorityType - 0.0) < 0.001;
        const bool normalPriority = std::abs(priorityType - 1.0) < 0.001;
        // MV trigger-1/2 touch checks are evaluated on above-character pages (priority 0)
        // as well as ordinary event pages, and transfer pages can also fire on touch.
        if ((trigger == 1 || trigger == 2) && (aboveCharacterPriority || normalPriority || transferOnTouch)) {
            startEvent(ev, trigger);
        }
    }
}

bool Game::isLadderTile(int x, int y) const {
    x=map_.roundX(x);y=map_.roundY(y);
    if (!map_.valid(x, y)) return false;
    for (int layer = 3; layer >= 0; --layer) {
        const int tileId = map_.tile(x, y, layer);
        if (tileId >= 0 && static_cast<std::size_t>(tileId) < map_.tilesetFlags.size() &&
            (map_.tilesetFlags[static_cast<std::size_t>(tileId)] & 0x20)) return true;
    }
    return false;
}

bool Game::movePlayer(int dx, int dy, double speed, bool sprintStep) {
    if (dx == 0 && dy == 0) return false;
    const int moveDirection = dx > 0 ? 6 : dx < 0 ? 4 : dy > 0 ? 2 : 8;
    playerDiagonalDirection_ = diagonalMovementEnabled_ && dx != 0 && dy != 0
        ? (dy > 0 ? (dx < 0 ? 1 : 3) : (dx < 0 ? 7 : 9))
        : 0;
    if (!jBool(pluginState_, "playerDirectionFix", false)) {
        if (playerDiagonalDirection_ != 0 && isDiagonalCharacterName(playerCharacterName())) {
            playerDirection_ = playerDiagonalDirection_ == 1 ? 2 :
                playerDiagonalDirection_ == 3 ? 6 :
                playerDiagonalDirection_ == 7 ? 4 : 8;
        } else {
            playerDirection_ = moveDirection;
        }
    }
    const int nx = map_.roundX(playerX_ + dx), ny = map_.roundY(playerY_ + dy);
    if(!map_.valid(nx,ny)) return false;
    const auto checkDiagonalTouch = [this, dx, dy](int x, int y) {
        if (!diagonalTriggerEnabled_ || dx == 0 || dy == 0) return;
        checkTouchEvents(x, y);
        checkTouchEvents(x - dx, y);
        checkTouchEvents(x, y - dy);
    };
    if (!playerThrough_ && !mapPassable(*this, playerX_, playerY_, dx, dy)) {
        // MV checks trigger-1/2 events in front even when map passage, not an event, blocks movement.
        checkTouchEvents(nx, ny);
        checkDiagonalTouch(nx, ny);
        return false;
    }
    if (!playerThrough_) for (const auto& ev : map_.runtimeEvents) {
        if (!ev.active || ev.x() != nx || ev.y() != ny) continue;
        const Json* page = activePage(ev);
        if (page && std::abs(jDouble(*page, "priorityType", 1.0) - 1.0) < 0.001) {
            const int trigger = jInt(*page, "trigger", -1);
            // MV starts touch-trigger events regardless of the event's through flag,
            // but still blocks movement when the event is not passable through.
            if (trigger == 1 || trigger == 2) startEvent(ev, trigger);
            if (!jBool(*page, "through", false)) return false;
        }
    }
    const int fromX = playerX_, fromY = playerY_;
    playerX_ = nx; playerY_ = ny;
    if (isLadderTile(nx, ny) && !jBool(pluginState_, "playerDirectionFix", false)) {
        playerDirection_ = 8;
        playerDiagonalDirection_ = 0;
    }
    playerMotionFromX_ = nx-dx;
    playerMotionFromY_ = ny-dy;
    playerMotionElapsed_ = 0.0;
    playerMotionSpeed_ = std::clamp(
        speed > 0.0 ? speed : moveSpeed_, 1.0, 6.0);
    playerMotionDuration_ = mvMoveInterval(playerMotionSpeed_);
    playerMotionActive_ = playerMotionDuration_ > 0.0;
    sprintMovementActive_ = sprintStep;
    playerSprintAnimationActive_ = sprintStep;
    advancePartyFollowers(fromX, fromY);
    ++stepCount_;
    queueFootstep(playerX_,playerY_);
    checkTouchEvents(playerX_, playerY_);
    checkDiagonalTouch(playerX_, playerY_);
    return true;
}

bool Game::canMoveEvent(const MapEvent& event,const Json& page,int x,int y,int dx,int dy) const {
    const bool through=jBool(event.data,"_routeThrough",jBool(page,"through"));
    const auto straight=[&](int fromX,int fromY,int sx,int sy) {
        const int nx=map_.roundX(fromX+sx),ny=map_.roundY(fromY+sy);
        if(!map_.valid(nx,ny))return false;
        if(through)return true;
        if(!mapPassable(*this,fromX,fromY,sx,sy))return false;
        for(const auto& other:map_.runtimeEvents) {
            if(!other.active || other.id()==event.id() || other.x()!=nx || other.y()!=ny)continue;
            const Json* otherPage=selectedPage(other);
            if(otherPage && jInt(*otherPage,"priorityType",1)==1 &&
                !jBool(other.data,"_routeThrough",jBool(*otherPage,"through")))return false;
        }
        return playerThrough_ || playerX_!=nx || playerY_!=ny || jInt(page,"priorityType",1)!=1;
    };
    if(!dx || !dy)return straight(x,y,dx,dy);
    const bool vertical=straight(x,y,0,dy) && straight(x,y+dy,dx,0);
    const bool horizontal=straight(x,y,dx,0) && straight(x+dx,y,0,dy);
    return diagonalMovementPluginEnabled_ && !diagonalCornerPassability_ ? vertical&&horizontal : vertical||horizontal;
}

bool Game::moveEvent(MapEvent& event, int dx, int dy, const Json& page, double speed) {
    if (dx == 0 && dy == 0) return true;
    if (event.isMoving()) return false;
    int direction = dx > 0 ? 6 : dx < 0 ? 4 : dy > 0 ? 2 : 8;
    event.diagonalDirection=dx && dy && diagonalMovementPluginEnabled_ && event.diagonalEnabled!=0
        ?(dy>0?(dx<0?1:3):(dx<0?7:9)):0;
    if (!jBool(event.data, "_routeDirectionFix", jBool(page, "directionFix"))) {
        if(dx && dy) {
            direction=event.direction;
            const int horizontal=dx>0?6:4,vertical=dy>0?2:8;
            if(direction==10-horizontal)direction=horizontal;
            if(direction==10-vertical)direction=vertical;
            const auto& image=objectValue(page,"image");
            const auto& routeImage=objectValue(event.data,"_routeImage");
            if(event.diagonalDirection && isDiagonalCharacterName(jString(routeImage,"characterName",jString(image,"characterName"))))
                direction=event.diagonalDirection==1?2:event.diagonalDirection==3?6:event.diagonalDirection==7?4:8;
        }
        event.direction = direction;
        saveEventLocation(event);
    }
    const int nx = map_.roundX(event.x() + dx), ny = map_.roundY(event.y() + dy);
    if(!canMoveEvent(event,page,event.x(),event.y(),dx,dy)) {
        if(jInt(page,"trigger",-1)==2 && jInt(page,"priorityType",1)==1 &&
            ((playerX_==nx && playerY_==ny) ||
             (dx && dy && diagonalTriggerEnabled_ && ((playerX_==nx && playerY_==event.y()) || (playerX_==event.x() && playerY_==ny)))))
            startEvent(event,2);
        return false;
    }
    event.motionFromX = nx-dx;
    event.motionFromY = ny-dy;
    event.motionElapsed = 0.0;
    const double moveSpeed = speed > 0.0 ? std::clamp(speed, 1.0, 6.0) :
        std::clamp(jDouble(event.data, "_routeMoveSpeed", event.moveSpeed), 1.0, 6.0);
    event.motionDuration = mvMoveInterval(moveSpeed);
    event.data["x"] = nx;
    event.data["y"] = ny;
    if (isLadderTile(nx, ny) &&
        !jBool(event.data, "_routeDirectionFix", jBool(page, "directionFix")))
        event.direction = 8;
    event.stopCount = 0.0;
    queueFootstep(nx,ny,&event);
    saveEventLocation(event);
    if (playerX_ == nx && playerY_ == ny) {
        const int trigger = jInt(page, "trigger", -1);
        if (trigger == 2) startEvent(event, 2);
    }
    return true;
}

void Game::executeMoveRoute(MapEvent& event, const Json& page) {
    event.movementSettings.pageIndex = -2;
    const Json& route = event.forcedRouteActive ? event.forcedRoute : objectValue(page, "moveRoute");
    const auto& list = route["list"];
    if (!list.is_array() || list.empty()) return;
    if (event.routeWaitSeconds > 0.0) return;
    if (event.routeIndex >= list.size()) event.routeIndex = 0;
    const Json& command = list[event.routeIndex];
    const int code = jInt(command, "code");
    const Json& p = arrayValue(command, "parameters");
    if (code == 0) {
        if (event.forcedRouteActive) {
            if (jBool(route, "repeat")) event.routeIndex = 0;
            else { event.forcedRouteActive = false; event.routeIndex = event.originalRouteIndex; }
        } else if (jBool(route, "repeat", true)) event.routeIndex = 0;
        else event.routeIndex = 0;
        return;
    }
    int dx = 0, dy = 0;
    const int originalDirection = event.direction;
    const bool directionFixed = jBool(event.data, "_routeDirectionFix", jBool(page, "directionFix"));
    switch (code) {
    case 1: dy = 1; break;
    case 2: dx = -1; break;
    case 3: dx = 1; break;
    case 4: dy = -1; break;
    case 5: dx = -1; dy = 1; break;
    case 6: dx = 1; dy = 1; break;
    case 7: dx = -1; dy = -1; break;
    case 8: dx = 1; dy = -1; break;
    case 9: { const int d = 2 + movementRandomInt(4); if (d == 2) dy = 1; else if (d == 3) dx = -1; else if (d == 4) dx = 1; else dy = -1; break; }
    case 12: case 13: {
        const int d = code == 13 ? 10 - event.direction : event.direction;
        dx = d == 6 ? 1 : d == 4 ? -1 : 0;
        dy = d == 2 ? 1 : d == 8 ? -1 : 0;
        break;
    }
    case 10: case 11: {
        const double tx=map_.deltaX(playerX_,event.x()),ty=map_.deltaY(playerY_,event.y());
        int ax = (tx>0)-(tx<0), ay=(ty>0)-(ty<0);
        if (code == 11) { ax = -ax; ay = -ay; }
        if (std::abs(tx) >= std::abs(ty)) dx = ax; else dy = ay;
        if (dx == 0 && dy == 0) dy = 1;
        break;
    }
    case 14: { dx = intAt(p, 0); dy = intAt(p, 1); break; }
    case 15: event.routeWaitSeconds = mvFramesToSeconds(std::max(1, intAt(p, 0))); ++event.routeIndex; return;
    case 16: event.direction = 2; break;
    case 17: event.direction = 4; break;
    case 18: event.direction = 6; break;
    case 19: event.direction = 8; break;
    case 20: event.direction = event.direction == 2 ? 4 : event.direction == 4 ? 8 : event.direction == 8 ? 6 : 2; break;
    case 21: event.direction = event.direction == 2 ? 6 : event.direction == 6 ? 8 : event.direction == 8 ? 4 : 2; break;
    case 22: event.direction = 10 - event.direction; break;
    case 23: event.direction = 2 + 2 * (movementRandomInt(4)); break;
    case 24: case 25: {
        const double tx=map_.deltaX(playerX_,event.x()),ty=map_.deltaY(playerY_,event.y());
        int d = std::abs(tx)>std::abs(ty)?(tx>0?6:4):(ty>0?2:8);
        if (code == 25) d = d == 2 ? 8 : d == 8 ? 2 : d == 4 ? 6 : 4;
        event.direction = d; break;
    }
    case 27: setSwitchValue(intAt(p, 0), true); break;
    case 28: setSwitchValue(intAt(p, 0), false); break;
    case 29:
        event.moveSpeed = std::clamp(intAt(p, 0), 1, 6);
        event.data["_routeMoveSpeed"] = event.moveSpeed;
        break;
    case 30: event.data["_routeMoveFrequency"] = std::clamp(intAt(p, 0), 1, 5); break;
    case 31: event.data["_routeWalkAnimation"] = true; break;
    case 32: event.data["_routeWalkAnimation"] = false; break;
    case 33: event.data["_routeStepAnimation"] = true; break;
    case 34: event.data["_routeStepAnimation"] = false; break;
    case 35: event.data["_routeDirectionFix"] = true; break;
    case 36: event.data["_routeDirectionFix"] = false; break;
    case 37: event.data["_routeThrough"] = true; break;
    case 38: event.data["_routeThrough"] = false; break;
    case 39: event.data["_routeTransparent"] = true; break;
    case 40: event.data["_routeTransparent"] = false; break;
    case 41: event.data["_routeImage"] = Json{{"characterName", stringAt(p, 0)}, {"characterIndex", intAt(p, 1)}}; break;
    case 42: event.data["_routeOpacity"] = std::clamp(intAt(p, 0), 0, 255); break;
    case 43: event.data["_routeBlendMode"] = intAt(p, 0); break;
    case 44: {
        const Json& se = arrayAt(p, 0);
        if (!jString(se, "name").empty()) { AudioCue cue; cue.category = "se"; cue.name = jString(se, "name"); cue.volume = jInt(se, "volume", 90); cue.pitch = jInt(se, "pitch", 100); cue.pan = jInt(se, "pan"); audioCues_.push_back(std::move(cue)); }
        break;
    }
    case 45: {
        EventRunner routeScript; routeScript.eventId = event.id();
        executeScript(routeScript, stringAt(p, 0));
        break;
    }
    default: break;
    }
    if (code >= 16 && code <= 25 && directionFixed) event.direction = originalDirection;
    bool success = true;
    if (code == 13) event.data["_routeDirectionFix"] = true;
    if (dx || dy) success = moveEvent(event, dx, dy, page);
    if (code == 13) event.data["_routeDirectionFix"] = directionFixed;
    saveEventLocation(event);
    if (success || jBool(route, "skippable")) ++event.routeIndex;
}

void Game::updateEventMovement(double dt, bool pageConditionsStable) {
    if (playerRouteActive_) executePlayerMoveRoute(dt);
    const double dtSeconds = std::max(0.0, dt);
    const double frames = dtSeconds * 60.0;
    for (auto& event : map_.runtimeEvents) {
        if (!event.active) continue;
        const Json* page = pageConditionsStable
            ? cachedSelectedPage(event) : activePage(event);
        // MV still updates forced routes on characters without a selected
        // page. Opening scenes turn absent party-dependent NPCs before moving
        // on; skipping their route would leave "wait for completion" stuck.
        static const Json emptyRoutePage={{"moveType",0},{"priorityType",0},{"through",true}};
        if (!page && event.forcedRouteActive) page=&emptyRoutePage;
        if (!page) continue;
        if(event.diagonalEnabled<0) {
            std::string notes=lower(jString(event.data,"note"));
            for(const auto& command:arrayValue(*page,"list"))
                if(jInt(command,"code")==108 || jInt(command,"code")==408)notes+=' '+lower(stringAt(command["parameters"],0));
            event.diagonalEnabled=diagonalMovementPluginEnabled_ &&
                (diagonalEventsEnabled_ || notes.find("<diagonal move>")!=std::string::npos) &&
                notes.find("<disable diagonal>")==std::string::npos;
        }
        auto& settings = event.movementSettings;
        if (!pageConditionsStable || settings.pageIndex != event.activePageIndex) {
            settings.pageIndex = event.activePageIndex;
            settings.moveType = jInt(*page, "moveType");
            settings.frequency = std::clamp(jInt(event.data, "_routeMoveFrequency", jInt(*page, "moveFrequency", 3)), 1, 5);
            settings.walk = jBool(event.data, "_routeWalkAnimation", jBool(*page, "walkAnime"));
            settings.step = jBool(event.data, "_routeStepAnimation", jBool(*page, "stepAnime"));
            const auto speed = event.data.find("_routeMoveSpeed");
            settings.routeSpeed = speed != event.data.end() && speed->is_number()
                ? std::optional<double>(speed->get<double>()) : std::nullopt;
        }
        const int moveType = settings.moveType;
        // Settled fixed events have no movement or animation work. Preserve
        // their MV stopped-frame clock, and resume the full path immediately
        // for any route, stepping animation, page change or chase state.
        // 120 exceeds every clamped self-movement frequency threshold; <9 is
        // below every possible animation threshold, so no state is skipped.
        if (moveType == 0 && !event.isMoving() && !event.forcedRouteActive &&
            event.stopCount > 120.0 && event.routeWaitSeconds <= 0.0 &&
            event.moveAccumulator == 0.0 && event.animationCount < 9.0 &&
            event.renderedPattern() == event.originalPattern &&
            event.chaseRange <= 0 && event.fleeRange <= 0 && !event.chasing &&
            !event.fleeing && !event.returning && !event.alerted &&
            event.sightLockRemainingSeconds <= 0.0 && event.returnRemainingSeconds <= 0.0 &&
            !settings.step) {
            event.stopCount += frames;
            continue;
        }

        if (eventChasePluginEnabled_ &&
            (event.chaseRange > 0 || event.fleeRange > 0 || event.chasing ||
             event.fleeing || event.returning || event.alerted ||
             event.sightLockRemainingSeconds > 0.0 ||
             event.returnRemainingSeconds > 0.0)) {
            const int dx=static_cast<int>(map_.deltaX(event.x(),playerX_));
            const int dy=static_cast<int>(map_.deltaY(event.y(),playerY_));
            const int distance=std::abs(dx)+std::abs(dy);
            const int towardPlayer = std::abs(dx) > std::abs(dy)
                ? (dx > 0 ? 4 : 6) : (dy > 0 ? 8 : 2);
            const bool canSeePlayer = event.seePlayer && event.direction == towardPlayer;
            // YEP hooks updateSelfMovement, which MV only calls while stopped
            // and outside a forced route. Alert/return clocks still run below.
            if (!event.isMoving() && !event.forcedRouteActive) {
            bool shouldChase = false;
            if (event.chaseRange > 0) {
                if (distance <= event.chaseRange && !event.seePlayer) {
                    event.sightLockRemainingSeconds = mvFramesToSeconds(event.sightLock);
                    shouldChase = true;
                } else if (event.sightLockRemainingSeconds > 0.0) {
                    shouldChase = true;
                } else if (distance <= event.chaseRange && canSeePlayer) {
                    event.sightLockRemainingSeconds = mvFramesToSeconds(event.sightLock);
                    shouldChase = true;
                }
            }
            bool shouldFlee = false;
            if (event.fleeRange > 0) {
                if (event.sightLockRemainingSeconds > 0.0) {
                    shouldFlee = true;
                } else if (distance <= event.fleeRange && canSeePlayer) {
                    event.sightLockRemainingSeconds = mvFramesToSeconds(event.sightLock);
                    shouldFlee = true;
                } else if (distance <= event.fleeRange && !event.seePlayer) {
                    event.sightLockRemainingSeconds = mvFramesToSeconds(event.sightLock);
                    shouldFlee = true;
                }
            }
            if (shouldChase) {
                event.chasing = true;
                event.moveSpeed = event.chaseSpeed;
            } else if (event.chaseRange > 0 && event.chasing) {
                event.chasing = false;
                event.moveSpeed = event.defaultSpeed;
                if (event.alertTimerSeconds <= 0.0) event.alerted = false;
                if (event.returnAfter) {
                    event.returning = true;
                    event.returnRemainingSeconds = mvFramesToSeconds(event.returnWait);
                }
            }
                if (shouldFlee) {
                    event.fleeing = true;
                    event.moveSpeed = event.fleeSpeed;
                } else if (event.fleeRange > 0 && event.fleeing) {
                    event.fleeing = false;
                    event.moveSpeed = event.defaultSpeed;
                    if (event.alertTimerSeconds <= 0.0) event.alerted = false;
                    if (event.returnAfter) {
                        event.returning = true;
                        event.returnRemainingSeconds = mvFramesToSeconds(event.returnWait);
                    }
                }
            }
            if ((event.chasing || event.fleeing) && !event.alerted) {
                event.alerted = true;
                event.alertTimerSeconds = mvFramesToSeconds(eventChaseAlertTimer_);
                if (!event.alertSound.empty()) {
                    AudioCue cue;
                    cue.category = "se";
                    cue.name = event.alertSound;
                    cue.volume = event.alertSoundVolume;
                    cue.pitch = event.alertSoundPitch;
                    cue.pan = event.alertSoundPan;
                    audioCues_.push_back(std::move(cue));
                }
                if (event.alertCommonEvent > 0) startReservedCommonEvent(event.alertCommonEvent);
                if (event.alertBalloon >= 0) {
                    const std::string key = "chase-balloon-" + std::to_string(map_.id) + "-" +
                        std::to_string(event.id());
                    if (diagnosticOnce_.insert(key).second) {
                        addDiagnostic("YEP_EventChasePlayer alert balloon is state-only for map " +
                            std::to_string(map_.id) + ", event " + std::to_string(event.id()) + ".");
                    }
                }
            }
            const double elapsed = dtSeconds;
            event.sightLockRemainingSeconds = std::max(
                0.0, event.sightLockRemainingSeconds - elapsed);
            if (event.alerted) event.alertTimerSeconds = std::max(
                0.0, event.alertTimerSeconds - elapsed);
            if (event.returning) event.returnRemainingSeconds = std::max(
                0.0, event.returnRemainingSeconds - elapsed);
        }

        const double routeSpeed = std::clamp(settings.routeSpeed.value_or(event.moveSpeed), 1.0, 6.0);
        const double speed = eventChasePluginEnabled_ && !event.forcedRouteActive &&
            (event.chasing || event.fleeing || event.returning)
            ? std::clamp(event.moveSpeed, 1.0, 6.0) : routeSpeed;
        const bool moving = event.isMoving();
        if (moving) {
            event.motionElapsed = std::min(event.motionDuration, event.motionElapsed + std::max(0.0, dt));
        } else {
            event.stopCount += frames;
        }
        const bool walkAnimation = settings.walk;
        const bool stepAnimation = settings.step;
        const int animationPattern = event.renderedPattern();
        // MV Game_Event uses its page image pattern as the idle pattern.
        if (moving && walkAnimation) event.animationCount += frames * 1.5;
        else if (stepAnimation || animationPattern != event.originalPattern) event.animationCount += frames;
        const double animationWait = (9.0 - speed) * 3.0;
        while (event.animationCount >= animationWait) {
            event.animationCount -= animationWait;
            if (!stepAnimation && event.stopCount > 0.0) event.animationPattern = event.originalPattern;
            else event.animationPattern = (event.animationPattern + 1) % 4;
        }
        double movementDt = dtSeconds;
        const bool chaseMovement = eventChasePluginEnabled_ && !event.forcedRouteActive &&
            (event.chasing || event.fleeing || event.returning);
        if (event.routeWaitSeconds > 0.0 && !chaseMovement) {
            const double waitElapsed = std::min(movementDt, event.routeWaitSeconds);
            event.routeWaitSeconds = std::max(0.0, event.routeWaitSeconds - waitElapsed);
            if (event.routeWaitSeconds <= 1e-9) event.routeWaitSeconds = 0.0;
            if (!eventChasePluginEnabled_ || (!event.chasing && !event.fleeing && !event.returning)) {
                movementDt -= waitElapsed;
                if (event.routeWaitSeconds > 1e-9) continue;
            }
        }
        if (!event.forcedRouteActive && eventChasePluginEnabled_ &&
            !moving && event.chaseStaggerFrames > 0.0) {
            event.chaseStaggerFrames = std::max(0.0, event.chaseStaggerFrames - frames);
            continue;
        }
        event.moveAccumulator += movementDt;
        if (!chaseMovement && !event.forcedRouteActive) {
            const int frequency = settings.frequency;
            if (event.stopCount <= 30.0 * (5 - frequency)) continue;
        }
        // MV doesn't invoke self movement again on the frame a step finishes.
        if (moving) continue;
        if (event.isMoving()) {
            continue;
        }
        event.moveAccumulator = 0.0;
        const auto moveDirection = [&](int direction) {
            return moveEvent(event, direction == 6 ? 1 : direction == 4 ? -1 : 0,
                direction == 2 ? 1 : direction == 8 ? -1 : 0, *page, speed);
        };
        const auto moveRelative = [&](int targetX, int targetY, bool away) {
            const int sx = event.x() - targetX, sy = event.y() - targetY;
            int horizontal = sx > 0 ? 4 : 6;
            int vertical = sy > 0 ? 8 : 2;
            if (away) { horizontal = 10 - horizontal; vertical = 10 - vertical; }
            if (std::abs(sx) > std::abs(sy)) {
                if (!moveDirection(horizontal) && sy != 0) moveDirection(vertical);
            } else if (sy != 0) {
                if (!moveDirection(vertical) && sx != 0) moveDirection(horizontal);
            }
        };
        if (event.forcedRouteActive) {
            executeMoveRoute(event, *page);
        } else if (eventChasePluginEnabled_ && event.chasing) {
            const int direction = findPathDirection(*this, event, playerX_, playerY_);
            if (direction != 0) {
                const int dx = direction==6 || direction==3 || direction==9 ? 1 : direction==4 || direction==1 || direction==7 ? -1 : 0;
                const int dy = direction==2 || direction==1 || direction==3 ? 1 : direction==8 || direction==7 || direction==9 ? -1 : 0;
                const int x=event.x(),y=event.y();
                if(direction%2==0 || event.diagonalEnabled)moveEvent(event,dx,dy,*page,speed);
                if (event.x()==x && event.y()==y)
                    event.chaseStaggerFrames = 20.0;
            }
        } else if (eventChasePluginEnabled_ && event.fleeing) {
            if (movementRandomInt(6) <= 4) moveRelative(playerX_, playerY_, true);
            else moveDirection(2 + 2 * (movementRandomInt(4)));
        } else if (eventChasePluginEnabled_ && event.returning) {
            if (event.returnRemainingSeconds <= 0.0 &&
                event.x() == event.startX && event.y() == event.startY) {
                event.returning = false;
                event.direction = event.startDirection;
            } else if (event.returnRemainingSeconds <= 0.0) {
                if (movementRandomInt(6) <= 4) moveRelative(event.startX, event.startY, false);
                else moveDirection(2 + 2 * (movementRandomInt(4)));
            }
        } else if (moveType == 3) {
            executeMoveRoute(event, *page);
        } else if (moveType == 1) {
            const int d = 2 + movementRandomInt(4);
            const int dx = d == 3 ? -1 : d == 4 ? 1 : 0;
            const int dy = d == 2 ? 1 : d == 5 ? -1 : 0;
            moveEvent(event, dx, dy, *page);
        } else if (moveType == 2) {
            const double tx=map_.deltaX(playerX_,event.x()),ty=map_.deltaY(playerY_,event.y());
            const int dx=(tx>0)-(tx<0),dy=(ty>0)-(ty<0);
            if (std::abs(tx) >= std::abs(ty)) moveEvent(event, dx, 0, *page);
            else moveEvent(event, 0, dy, *page);
        }
        saveEventLocation(event);
    }
}

void Game::executePlayerMoveRoute(double dt) {
    if (!playerRouteActive_) return;
    if (playerMotionActive_) return;
    double movementDt = std::max(0.0, dt);
    if (playerRouteWaitSeconds_ > 0.0) {
        const double waitElapsed = std::min(movementDt, playerRouteWaitSeconds_);
        playerRouteWaitSeconds_ = std::max(0.0, playerRouteWaitSeconds_ - waitElapsed);
        if (playerRouteWaitSeconds_ <= 1e-9) playerRouteWaitSeconds_ = 0.0;
        movementDt -= waitElapsed;
        if (playerRouteWaitSeconds_ > 1e-9) return;
    }
    const auto& list = playerMoveRoute_["list"];
    if (!list.is_array() || list.empty()) { playerRouteActive_ = false; return; }
    if (playerRouteIndex_ >= list.size()) playerRouteIndex_ = 0;
    const Json& command = list[playerRouteIndex_];
    const int code = jInt(command, "code");
    const Json& p = arrayValue(command, "parameters");
    if (code == 0) {
        if (jBool(playerMoveRoute_, "repeat")) playerRouteIndex_ = 0;
        else playerRouteActive_ = false;
        playerRouteMoveAccumulator_ = 0.0;
        return;
    }
    int dx = 0, dy = 0;
    const int originalPlayerDirection = playerDirection_;
    switch (code) {
    case 1: dy = 1; break; case 2: dx = -1; break; case 3: dx = 1; break; case 4: dy = -1; break;
    case 5: dx = -1; dy = 1; break; case 6: dx = 1; dy = 1; break; case 7: dx = -1; dy = -1; break; case 8: dx = 1; dy = -1; break;
    case 9: { const int d = 2 + movementRandomInt(4); if (d == 2) dy = 1; else if (d == 3) dx = -1; else if (d == 4) dx = 1; else dy = -1; break; }
    // The player is its own target for these MV route commands.
    case 10: case 11: break;
    case 12: case 13: {
        const int d = code == 13 ? 10 - playerDirection_ : playerDirection_;
        dx = d == 6 ? 1 : d == 4 ? -1 : 0;
        dy = d == 2 ? 1 : d == 8 ? -1 : 0;
        break;
    }
    case 14: {
        const int nx = map_.roundX(playerX_ + intAt(p, 0)), ny = map_.roundY(playerY_ + intAt(p, 1));
        if (map_.valid(nx, ny)) {
            playerX_ = nx;
            playerY_ = ny;
            refreshPartyFollowers();
            checkTouchEvents(playerX_, playerY_);
        }
        break;
    }
    case 15: playerRouteWaitSeconds_ = mvFramesToSeconds(std::max(1, intAt(p, 0))); ++playerRouteIndex_; return;
    case 16: playerDirection_ = 2; break; case 17: playerDirection_ = 4; break; case 18: playerDirection_ = 6; break; case 19: playerDirection_ = 8; break;
    case 20: playerDirection_ = playerDirection_ == 2 ? 4 : playerDirection_ == 4 ? 8 : playerDirection_ == 8 ? 6 : 2; break;
    case 21: playerDirection_ = playerDirection_ == 2 ? 6 : playerDirection_ == 6 ? 8 : playerDirection_ == 8 ? 4 : 2; break;
    case 22: playerDirection_ = 10 - playerDirection_; break;
    case 23: playerDirection_ = 2 + 2 * (movementRandomInt(4)); break;
    case 24: case 25: break;
    case 27: setSwitchValue(intAt(p, 0), true); break;
    case 28: setSwitchValue(intAt(p, 0), false); break;
    case 29: moveSpeed_ = std::clamp(static_cast<double>(intAt(p, 0)), 1.0, 6.0); break;
    case 30: pluginState_["playerMoveFrequency"] = std::clamp(intAt(p, 0), 1, 5); break;
    case 31: pluginState_["playerWalkAnimation"] = true; break;
    case 32: pluginState_["playerWalkAnimation"] = false; break;
    case 33: pluginState_["playerStepAnimation"] = true; break;
    case 34: pluginState_["playerStepAnimation"] = false; break;
    case 35: pluginState_["playerDirectionFix"] = true; break;
    case 36: pluginState_["playerDirectionFix"] = false; break;
    case 37: playerThrough_ = true; break;
    case 38: playerThrough_ = false; break;
    case 39: pluginState_["playerTransparent"] = true; break;
    case 40: pluginState_["playerTransparent"] = false; break;
    case 41:
        pluginState_["playerImageOverride"] = stringAt(p, 0);
        pluginState_["playerImageOverrideIndex"] = intAt(p, 1);
        break;
    case 42: pluginState_["playerOpacity"] = std::clamp(intAt(p, 0), 0, 255); break;
    case 43: pluginState_["playerBlendMode"] = intAt(p, 0); break;
    case 44: { AudioCue cue; const Json& se = arrayAt(p, 0); cue.category = "se"; cue.name = jString(se, "name"); cue.volume = jInt(se, "volume", 90); cue.pitch = jInt(se, "pitch", 100); cue.pan = jInt(se, "pan"); if (!cue.name.empty()) audioCues_.push_back(std::move(cue)); break; }
    case 45: {
        // Map155 uses a fractional speed in a player movement-route script.
        static const std::regex setSpeed(R"(this\.setMoveSpeed\(\s*([0-9]+(?:\.[0-9]+)?)\s*\))");
        const std::string script = stringAt(p, 0);
        std::smatch match;
        if (std::regex_search(script, match, setSpeed))
            moveSpeed_ = std::clamp(std::stod(match[1]), 1.0, 6.0);
        else { EventRunner routeScript; executeScript(routeScript, script); }
        break;
    }
    default: break;
    }
    bool success = true;
    const bool directionFixed = jBool(pluginState_, "playerDirectionFix", false);
    if (code >= 16 && code <= 25) {
        if (directionFixed) playerDirection_ = originalPlayerDirection;
        else playerDiagonalDirection_ = 0;
    }
    if (code == 13) pluginState_["playerDirectionFix"] = true;
    if (dx || dy) success = movePlayer(dx, dy, moveSpeed_);
    if (code == 13) pluginState_["playerDirectionFix"] = directionFixed;
    if (success || jBool(playerMoveRoute_, "skippable")) ++playerRouteIndex_;
    if (playerRouteIndex_ >= list.size() && !jBool(playerMoveRoute_, "repeat")) playerRouteActive_ = false;
}

void Game::interact() {
    const int dx = playerDirection_ == 6 ? 1 : playerDirection_ == 4 ? -1 : 0;
    const int dy = playerDirection_ == 2 ? 1 : playerDirection_ == 8 ? -1 : 0;
    auto triggerAt = [this](int x, int y, const std::set<int>& triggers, bool normalPriority) {
        x=map_.roundX(x);y=map_.roundY(y);
        for (const auto& ev : map_.runtimeEvents) {
            if (!ev.active || ev.x() != x || ev.y() != y) continue;
            const Json* page = activePage(ev);
            if (!page || triggers.count(jInt(*page, "trigger", -1)) == 0) continue;
            const bool isNormal = std::abs(jDouble(*page, "priorityType", 1.0) - 1.0) < 0.001;
            if (isNormal != normalPriority) continue;
            const Json& list = objectValue(*page, "list");
            if (!list.is_array() || list.size() <= 1) continue;
            startEvent(ev, jInt(*page, "trigger", -1));
            return true;
        }
        return false;
    };
    if (triggerAt(playerX_, playerY_, {0}, true)) return;
    if (triggerAt(playerX_, playerY_, {0}, false)) return;
    // Hexen uses a touch page to preview a node and enable its confirm page.
    // A cursor restored or placed directly on a node may not have stepped on it.
    if (map_.id == 31 && triggerAt(playerX_, playerY_, {1}, false)) return;
    const auto triggerCircle = [this](int targetX, int targetY) {
        for (const MapEvent& event : map_.runtimeEvents) {
            if (!event.active || !event.ritualCircleInteraction) continue;
            const auto within = [&](int x, int y) {
                return std::abs(x - event.x()) <= 1 && std::abs(y - event.y()) <= 1;
            };
            if (!within(playerX_, playerY_) && !within(targetX, targetY)) continue;
            const Json* page = activePage(event);
            if (!page || jInt(*page, "trigger", -1) != 0 ||
                jInt(*page, "priorityType", 1) != 0) continue;
            const Json& list = objectValue(*page, "list");
            if (!list.is_array() || list.size() <= 1) continue;
            startEvent(event, 0);
            return true;
        }
        return false;
    };
    if (diagonalTriggerEnabled_ && playerDiagonalDirection_ != 0) {
        const int diagonalX = playerDiagonalDirection_ == 1 || playerDiagonalDirection_ == 7 ? -1 : 1;
        const int diagonalY = playerDiagonalDirection_ == 1 || playerDiagonalDirection_ == 3 ? 1 : -1;
        if (!triggerAt(playerX_ + diagonalX, playerY_ + diagonalY, {0, 1, 2}, true))
            triggerCircle(playerX_ + diagonalX, playerY_ + diagonalY);
        return;
    }
    const int frontX = playerX_ + dx, frontY = playerY_ + dy;
    if (triggerAt(frontX, frontY, {0, 1, 2}, true)) return;
    for (int z = 0; z < 6; ++z) {
        const int tileId = map_.tile(frontX, frontY, z);
        if (tileId > 0 && static_cast<std::size_t>(tileId) < map_.tilesetFlags.size() &&
            (map_.tilesetFlags[static_cast<std::size_t>(tileId)] & 0x80) != 0) {
            if (!triggerAt(playerX_ + dx * 2, playerY_ + dy * 2, {0, 1, 2}, true))
                triggerCircle(frontX, frontY);
            return;
        }
    }
    triggerCircle(frontX, frontY);
}

MessageBackground Game::messageBackgroundFromMv(int type,
    const EventRunner& runner, int commandCode) {
    switch (type) {
    case 0: return MessageBackground::Window;
    case 1: return MessageBackground::Dim;
    case 2: return MessageBackground::Transparent;
    default: {
        const std::string key = "message-background-" +
            std::to_string(commandCode) + "-" + std::to_string(runner.mapId) +
            "-" + std::to_string(runner.eventId) + "-" + std::to_string(type);
        if (diagnosticOnce_.insert(key).second) {
            addDiagnostic("MV command " + std::to_string(commandCode) +
                " has unsupported message background type " +
                std::to_string(type) + " on map " +
                std::to_string(runner.mapId) + ", event " +
                std::to_string(runner.eventId) +
                "; using the window background.");
        }
        return MessageBackground::Window;
    }
    }
}

void Game::showMessage(EventRunner& runner, std::vector<std::string> lines,
                       MessageBackground background) {
    dialogue_ = Dialogue{};
    dialogue_.visible = true;
    dialogue_.background = background;
    dialogue_.lines = std::move(lines);
    dialogue_.ownerRunner = runner.serial;
    // YEP MessageCore consumes these name-box escapes; MV's \N[n] actor tags remain untouched.
    static const std::regex nameBoxTag(R"(\\N([1-5]|C|R)?<(.*?)>)", std::regex::icase);
    for (std::string& line : dialogue_.lines) {
        std::smatch match;
        while (std::regex_search(line, match, nameBoxTag)) {
            dialogue_.speakerName = match[2].str();
            const std::string position = lower(match[1].str());
            dialogue_.speakerNamePosition = position == "c" ? 3 : position == "r" ? 5 :
                position.empty() ? 1 : std::stoi(position);
            line.erase(static_cast<std::size_t>(match.position()),
                       static_cast<std::size_t>(match.length()));
        }
    }
}

void Game::showChoices(EventRunner& runner, const Json& command, const Json& list,
                       bool preserveMessage) {
    const Json& p = arrayValue(command, "parameters");
    const Json& rawChoices = arrayAt(p, 0);
    Dialogue previous;
    if (preserveMessage && dialogue_.visible &&
        dialogue_.ownerRunner == runner.serial && !dialogue_.choicesVisible) {
        previous = std::move(dialogue_);
    }
    dialogue_ = Dialogue{};
    dialogue_.visible = true;
    dialogue_.choicesVisible = true;
    if (preserveMessage && !previous.lines.empty()) {
        dialogue_.choiceWithMessage = true;
        dialogue_.background = previous.background;
        dialogue_.messagePosition = previous.messagePosition;
        dialogue_.lines = std::move(previous.lines);
        dialogue_.speakerName = std::move(previous.speakerName);
        dialogue_.speakerNamePosition = previous.speakerNamePosition;
    }
    dialogue_.choiceBackground =
        messageBackgroundFromMv(intAt(p, 4, 0), runner, 102);
    dialogue_.choicePosition = std::clamp(intAt(p, 3, 1), 0, 2);
    dialogue_.ownerRunner = runner.serial;
    dialogue_.indent = jInt(command, "indent", 0);
    dialogue_.cancelChoice = intAt(p, 1, -1);
    if (rawChoices.is_array()) {
        for (std::size_t i = 0; i < rawChoices.size(); ++i) {
            std::string label;
            try { label = rawChoices[i].get<std::string>(); } catch (...) { label = "(choice)"; }
            // HIME's plugin command numbers choices from 1; the native menu
            // stores/display-selects them from 0, so translate at this boundary.
            const int pluginChoiceNumber = static_cast<int>(i) + 1;
            auto over = choiceTextOverrides_.find(pluginChoiceNumber);
            if (over != choiceTextOverrides_.end()) label = over->second;
            dialogue_.choices.push_back(label);
            dialogue_.choiceEnabled.push_back(disabledChoices_.count(pluginChoiceNumber) == 0);
        }
    }
    // HIME resets these maps when Game_Message is cleared. Consuming them here
    // provides the same one-choice-list lifetime and prevents stale overrides.
    disabledChoices_.clear();
    choiceTextOverrides_.clear();
    if (dialogue_.choices.empty()) {
        dialogue_.visible = false;
        runner.stack.back().pc = list.size();
        return;
    }
    const int defaultChoice = intAt(p, 2, 0);
    if (defaultChoice >= 0 && static_cast<std::size_t>(defaultChoice) < dialogue_.choiceEnabled.size() && dialogue_.choiceEnabled[static_cast<std::size_t>(defaultChoice)]) {
        dialogue_.selectedChoice = defaultChoice;
    } else {
        for (std::size_t i = 0; i < dialogue_.choiceEnabled.size(); ++i) {
            if (dialogue_.choiceEnabled[i]) { dialogue_.selectedChoice = static_cast<int>(i); break; }
        }
    }
    constexpr int maxVisibleChoiceRows = 8;
    dialogue_.choiceScrollOffset = std::max(0, dialogue_.selectedChoice - maxVisibleChoiceRows + 1);
}

void Game::combineLargeChoices(EventFrame& frame, std::size_t commandIndex) {
    if (!frame.list.is_array() || commandIndex >= frame.list.size()) return;
    const std::size_t originalSize = frame.list.size();
    const int indent = jInt(frame.list[commandIndex], "indent", 0);
    int numChoices = 0;
    std::size_t index = commandIndex + 1;
    while (index < frame.list.size()) {
        Json& command = frame.list[index];
        const int code = jInt(command, "code");
        if (jInt(command, "indent", -1) == indent) {
            if (code == 404) {
                const bool nextIsChoice = index + 1 < frame.list.size() &&
                    jInt(frame.list[index + 1], "code") == 102;
                if (!nextIsChoice) break;
            } else if (code == 102) {
                Json& firstParameters = frame.list[commandIndex]["parameters"];
                Json& nextParameters = command["parameters"];
                if (!firstParameters.is_array() || !nextParameters.is_array() ||
                    !arrayAt(firstParameters, 0).is_array() ||
                    !arrayAt(nextParameters, 0).is_array()) {
                    addDiagnostic("HIME_LargeChoices encountered malformed choice parameters on map " +
                        std::to_string(map_.id) + ".");
                    break;
                }
                const int cancelType = intAt(nextParameters, 1, -1);
                if (cancelType > -1) firstParameters[1] = cancelType + numChoices;
                else if (cancelType == -2) firstParameters[1] = -2;
                const int defaultType = intAt(nextParameters, 2, -1);
                if (defaultType > -1) firstParameters[2] = defaultType + numChoices;
                for (const Json& choice : nextParameters[0]) firstParameters[0].push_back(choice);
                frame.list.erase(frame.list.begin() + static_cast<std::ptrdiff_t>(index - 1),
                                 frame.list.begin() + static_cast<std::ptrdiff_t>(index + 1));
                index -= 2;
            } else if (code == 402) {
                Json& parameters = command["parameters"];
                if (parameters.is_array() && !parameters.empty()) parameters[0] = numChoices;
                ++numChoices;
            }
        }
        ++index;
    }
    if (frame.list.size() != originalSize) frame.rebuildControlFlow();
}

void Game::resumeDialogue(bool cancelled) {
    auto it = std::find_if(runners_.begin(), runners_.end(), [&](const EventRunner& r) { return r.serial == dialogue_.ownerRunner; });
    if (it == runners_.end()) { dialogue_.visible = false; return; }
    if (dialogue_.choicesVisible && !it->stack.empty()) {
        const int wanted = dialogue_.selectedChoice;
        auto& frame = it->stack.back();
        int branchPc = -1;
        int cancelPc = -1;
        const int indent = dialogue_.indent;
        for (std::size_t i = frame.pc; i < frame.list.size(); ++i) {
            const auto& c = frame.list[i];
            if (jInt(c, "indent", -1) != indent) continue;
            const int code = jInt(c, "code");
            if (code == 402 && intAt(c["parameters"], 0, -99) == wanted) branchPc = static_cast<int>(i);
            if (code == 403) cancelPc = static_cast<int>(i);
            if (code == 404) break;
        }
        const int selected = !cancelled && wanted >= 0 &&
            static_cast<std::size_t>(wanted) < dialogue_.choices.size() &&
            dialogue_.choiceEnabled[static_cast<std::size_t>(wanted)] ? branchPc : -1;
        int chosen = selected;
        if (chosen < 0 && dialogue_.cancelChoice == -2) chosen = cancelPc;
        if (chosen < 0 && dialogue_.cancelChoice >= 0) {
            for (std::size_t i = frame.pc; i < frame.list.size(); ++i) {
                const auto& c = frame.list[i];
                if (jInt(c, "code") == 402 && jInt(c, "indent", -1) == indent && intAt(c["parameters"], 0, -99) == dialogue_.cancelChoice) { chosen = static_cast<int>(i); break; }
                if (jInt(c, "code") == 404 && jInt(c, "indent", -1) == indent) break;
            }
        }
        if (chosen >= 0) {
            frame.pc = static_cast<std::size_t>(chosen + 1);
            frame.choiceBranches[indent] = jInt(frame.list[static_cast<std::size_t>(chosen)], "code") == 403 ? -2 :
                intAt(frame.list[static_cast<std::size_t>(chosen)]["parameters"], 0, -2);
        } else {
            // Missing/cancel branch: skip the entire choice block without crashing.
            for (std::size_t i = frame.pc; i < frame.list.size(); ++i) {
                if (jInt(frame.list[i], "code") == 404 && jInt(frame.list[i], "indent", -1) == indent) { frame.pc = i + 1; break; }
            }
        }
    }
    dialogue_.visible = false;
}

void Game::startScreenZoom(double focusX, double focusY, double scale, int duration) {
    scale = std::clamp(scale, 0.5, 2.0);
    const double centerX = kRuntimeViewportWidth * 0.5;
    const double centerY = kRuntimeViewportHeight * 0.5;
    const auto pivotFor = [scale](double focus, double current, double center) {
        if (focus < 0.0) return current;
        if (std::abs(scale - 1.0) < 1e-9) return center;
        if (std::abs(focus - center) < 1e-9) return focus;
        // Galv's Game_Screen.startZoom converts its focus point to a spriteset pivot.
        return focus - (center - focus) / (scale - 1.0);
    };

    zoomTargetScale_ = scale;
    zoomTargetPivotX_ = pivotFor(focusX, zoomPivotX_, centerX);
    zoomTargetPivotY_ = pivotFor(focusY, zoomPivotY_, centerY);
    zoomDurationRemaining_ = std::max(1, duration);
    zoomFrameRemainder_ = 0.0;
}

void Game::updateScreenZoom(double dt) {
    if (zoomDurationRemaining_ <= 0 || dt <= 0.0) return;
    zoomFrameRemainder_ += std::clamp(dt, 0.0, 0.1) * 60.0;
    while (zoomDurationRemaining_ > 0 && zoomFrameRemainder_ >= 1.0 - 1e-9) {
        const double remaining = static_cast<double>(zoomDurationRemaining_);
        // Match Game_Screen.updateZoom's per-MV-frame interpolation.
        zoom_ = (zoom_ * (remaining - 1.0) + zoomTargetScale_) / remaining;
        zoomPivotX_ = (zoomPivotX_ * (remaining - 1.0) +
                       zoomTargetPivotX_) / remaining;
        zoomPivotY_ = (zoomPivotY_ * (remaining - 1.0) +
                       zoomTargetPivotY_) / remaining;
        --zoomDurationRemaining_;
        zoomFrameRemainder_ = std::max(0.0, zoomFrameRemainder_ - 1.0);
        pluginState_["zoom"] = zoom_;
    }
    if (zoomDurationRemaining_ == 0) zoomFrameRemainder_ = 0.0;
}

void Game::update(double dt, int moveX, int moveY, bool action, bool accept, int choiceDelta,
                  bool shiftPressed, bool menuToggle, bool cancelPressed,
                  bool fadeTitleNewGame) {
    if (!initialized_) return;
    if(gameOverActive_) {
        if(gameOverReturning_) {
            gameOverFrames_+=std::max(0.0,dt)*60;
            if(gameOverFrames_>=48) {
                const bool ending=endingLogoAutoReturn_;
                returnToTitle();if(ending)titleReturnFadeFrames_=48;
            }
        } else if(gameOverFrames_<48)gameOverFrames_=std::min(48.0,gameOverFrames_+std::max(0.0,dt)*60);
        else if(action || accept || (endingLogoAutoReturn_ && (endingLogoHoldFrames_+=std::max(0.0,dt)*60)>=120)) {
            gameOverReturning_=true;gameOverFrames_=0;
            AudioCue fade;fade.action="fade";fade.category="me";fade.durationSeconds=0.8;audioCues_.push_back(fade);
        }
        return;
    }
    if (preTitleReturnPending_) {
        returnToTitle();
        // The map's final black frame must not become the title's starting
        // opacity when the user later selects New Game.
        pluginState_["screen"]["fadeAlpha"] = 0;
        addDiagnostic("Title screen requested.");
        return;
    }
    if (fileSceneActive()) {
        playTimeSeconds_ += std::max(0.0,dt);
        updateFileScene(dt,moveY,choiceDelta,action || accept,cancelPressed || menuToggle);
        return;
    }
    if (debug_.open) {
        updateDebugMenu(dt, moveX, moveY != 0 ? moveY : choiceDelta, action || accept, cancelPressed, shiftPressed);
        return;
    }
    if(skillTestActive_ && (menuToggle || (cancelPressed && !battle_.active))) {skillTestActive_=false;returnToTitle();return;}
    if(skillTestActive_ && !battle_.active)return; // Keep isolated result screens inert.
    if (debug_.releaseInput) {
        if (!cancelPressed && !accept && !action && moveX == 0 && moveY == 0)
            debug_.releaseInput = false;
        return;
    }
    if(!titleScreenActive_ && !preTitleActive_)playTimeSeconds_ += std::max(0.0,dt);
    updateBattleGab(dt);
    if(!battle_.active && !titleScreenActive_ && menuPage_==MenuPage::Closed)updateMapGab(dt);
    if (demoActive_ && battle_.active && menuToggle) {
        returnToTitle();
        return;
    }
    // Map/common-event commands run after movement, while menu and battle actions may
    // change page-condition state earlier in this update.
    const bool pageConditionsStableForMovement =
        menuPage_ == MenuPage::Closed && !battle_.active && !battle_.finishing;
    updateAnimations(dt);
    if (battle_.finishing || battle_.actionPlayback || battle_.actionFinishing) resolveBattleRound();
    if(videoTest_ && (menuToggle || (cancelPressed && !dialogue_.visible))) {returnToTitle();return;}
    if(videoTest_)moveX=moveY=0;
    if (demoActive_ && !mode7Demo_ && !endingATest_ && !videoTest_ && !battle_.active && battle_.result >= 0) {
        returnToTitle();
        return;
    }
    updateScreenZoom(dt);
    if (titleScreenActive_) {
        if(titleReturnFadeFrames_>0) {
            titleReturnFadeFrames_=std::max(0.0,titleReturnFadeFrames_-std::max(0.0,dt)*60);
            return;
        }
        if (titleNewGameTransitionPending_) {
            if (!titleNewGameFadeComplete_) {
                Json& screen = pluginState_["screen"];
                advanceScreenFade(screen, std::max(0.0, dt) * 60.0);
                titleNewGameFadeComplete_ =
                    jDouble(screen, "fadeRemaining", 0.0) <= 0.0;
                return;
            }
            titleNewGameTransitionPending_ = false;
            startNewGame();
            Json& screen = pluginState_["screen"];
            screen["fadeAlpha"] = 255;
            startScreenFade(screen, 0.0, 24, 0);
            return;
        }
        const int count = testsMenuActive_ ? 13 : (debugToolsEnabled()?4:3);
        if (cancelPressed && testsMenuActive_) { testsMenuActive_=false;titleSelection_=3;return; }
        if (choiceDelta != 0) titleSelection_ = (titleSelection_ + (choiceDelta > 0 ? 1 : count-1)) % count;
        if (accept) {
            if (!testsMenuActive_ && titleSelection_==3) {testsMenuActive_=true;titleSelection_=0;return;}
            if (testsMenuActive_ && titleSelection_>=5) {startSkillTest(titleSelection_-5);return;}
            const int selected=testsMenuActive_ ? titleSelection_+3 : titleSelection_;
            if (selected == 0) {
                if (fadeTitleNewGame) {
                    titleNewGameTransitionPending_ = true;
                    titleNewGameFadeComplete_ = false;
                    startScreenFade(pluginState_["screen"], 255.0, 24, 0);
                } else {
                    startNewGame();
                }
            } else if (selected == 2) {
                titleScreenActive_=false;titleOptionsActive_=true;
                menuPage_=MenuPage::Options;menuStage_=0;menuSelection_=0;menuOptionCategory_=0;
            } else if (selected == 7) {
                startVideoTest();
            } else if (selected == 6) {
                startEndingATest();
            } else if (selected == 5) {
                startNewGameAtMapForTesting(143, 42, 48);
                refreshEventPages();
                runners_.clear(); pendingRunners_.clear();
                demoActive_=true; mode7Demo_=true;
                saveEnabled_=false;
                playerThrough_=true;
                pluginState_["playerTransparent"]=false;
                pluginState_["screen"]["fadeAlpha"]=0;
            } else if (selected >= 3) {
                startDemo(selected == 4);
            } else if (titleContinueAvailable()) {
                openLoadScene();
            }
        }
        return;
    }
    if(endingATest_ && (menuToggle || (cancelPressed && !battle_.active))) {returnToTitle();return;}
    if (mode7Demo_) {
        if (cancelPressed || menuToggle) { mode7Demo_=false; returnToTitle(); return; }
        // Free camera travel through the real scene, without firing its ending.
        updatePlayerMotion(dt);
        if(!playerMotionActive_ && (moveX || moveY) && playerX_+moveX>=0 && playerX_+moveX<map_.width &&
            playerY_+moveY>=0 && playerY_+moveY<map_.height)movePlayer(moveX,moveY,4.0);
        runners_.clear();pendingRunners_.clear();
        return;
    }
    if (map_.id == 155 && cancelPressed) {
        const auto cancelNameInput = [this](std::vector<EventRunner>& collection) {
            for (EventRunner& runner : collection) {
                if (!runner.active || !runner.autorun ||
                    runner.mapId != 155 || runner.eventId != 1 ||
                    runner.pageIndex != 4) continue;
                runner.active = false;
                if (characterSelectionBeforeName_) {
                    partyActorIds_ = std::move(characterSelectionBeforeName_->party);
                    switches_ = std::move(characterSelectionBeforeName_->switches);
                    // Roll back the chain animation and white portrait as well
                    // as actor state, restoring the exact selector background.
                    screenPictures() = std::move(characterSelectionBeforeName_->pictures);
                    characterSelectionBeforeName_.reset();
                    eventPageConditionsDirty_ = true;
                    partyFollowers_.clear();
                    refreshPartyFollowers();
                }
                setSelfSwitchValue(selfKey(155, 1, "A"), false);
                // Keep the selector's visible character when backing out of
                // name entry; resetting only the variable leaves stale art.
                setVariableValue(1422, std::clamp(variableValue(1422), 1, 8));
                dialogue_ = Dialogue{};
                return true;
            }
            return false;
        };
        if (cancelNameInput(runners_) || cancelNameInput(pendingRunners_)) return;
        if (!dialogue_.visible) {
            returnToTitle();
            return;
        }
    }
    int battleNavigationDelta = 0;
    if (battle_.active && !dialogue_.visible) {
        // Match RPG Maker MV Input.isRepeated's initial wait and repeat cadence.
        constexpr double keyRepeatWaitFrames = 24.0;
        constexpr double keyRepeatIntervalFrames = 6.0;
        const int requestedDirection = choiceDelta != 0
            ? (choiceDelta < 0 ? -1 : 1)
            : moveY != 0 ? (moveY < 0 ? -1 : 1)
            : moveX != 0 ? (moveX < 0 ? -2 : 2) : 0;
        if (requestedDirection == 0) {
            battleNavigationDirection_ = 0;
            battleNavigationFramesUntilRepeat_ = 0.0;
        } else if (requestedDirection != battleNavigationDirection_) {
            battleNavigationDirection_ = requestedDirection;
            battleNavigationFramesUntilRepeat_ = keyRepeatWaitFrames;
            battleNavigationDelta = requestedDirection;
        } else {
            battleNavigationFramesUntilRepeat_ -= std::clamp(dt, 0.0, 0.1) * 60.0;
            if (battleNavigationFramesUntilRepeat_ <= 1e-6) {
                battleNavigationDelta = requestedDirection;
                battleNavigationFramesUntilRepeat_ += keyRepeatIntervalFrames;
            }
        }
    } else {
        battleNavigationDirection_ = 0;
        battleNavigationFramesUntilRepeat_ = 0.0;
    }
    shiftPressed_ = shiftPressed;
    if (!battle_.active) updatePlayerMotion(dt);
    const auto interpreterBusy = [this] {
        const auto blocksPlayer = [](const EventRunner& runner) {
            return runner.active && !runner.parallel;
        };
        return std::any_of(runners_.begin(), runners_.end(), blocksPlayer) ||
            std::any_of(pendingRunners_.begin(), pendingRunners_.end(), blocksPlayer);
    };
    const auto handlesCancelInput = [](const EventRunner& runner) {
        if (!runner.active || !runner.parallel) return false;
        for (const EventFrame& frame : runner.stack) {
            if (!frame.list.is_array()) continue;
            for (const Json& command : frame.list) {
                if (jInt(command, "code") != 111) continue;
                const Json& parameters = arrayValue(command, "parameters");
                if (intAt(parameters, 0, -1) == 11 &&
                    lower(stringAt(parameters, 1)) == "cancel") return true;
            }
        }
        return false;
    };
    const bool parallelHandlesCancel = cancelPressed &&
        (std::any_of(runners_.begin(), runners_.end(), handlesCancelInput) ||
         std::any_of(pendingRunners_.begin(), pendingRunners_.end(), handlesCancelInput));
    if (!battle_.active && menuToggle && menuEnabled_ && !dialogue_.visible &&
        (menuPage_ != MenuPage::Closed || !interpreterBusy()) &&
        !(menuPage_ == MenuPage::Closed && parallelHandlesCancel)) {
        moveAccumulator_ = 0.0;
        playerMovementInputActive_ = false;
        playerMovementStartPending_ = false;
        menuMoveXLast_ = 0;
        menuNavigationDirection_ = 0;
        menuNavigationFramesUntilRepeat_ = 0.0;
        // Backing out of a quantity/list window changes no recipe inputs.
        // Keep the prepared recipe list while navigating within crafting.
        if(menuPage_ != MenuPage::Craft || menuStage_ == 0)
            synthesisMenuCache_.reset();
        if (menuPage_ == MenuPage::Closed) {
            menuPage_ = MenuPage::Root;
            menuSelection_ = 0;
            menuStage_ = 0;
        } else {
            cancelPauseMenu();
        }
        updateSprintStamina(dt);
        return;
    }
    if (menuPage_ != MenuPage::Closed) {
        map_.nameShowFrames = 0.0;
        map_.nameOpacity = 0.0;
        moveAccumulator_ = 0.0;
        playerMovementInputActive_ = false;
        playerMovementStartPending_ = false;
        constexpr double keyRepeatWaitFrames = 24.0;
        constexpr double keyRepeatIntervalFrames = 6.0;
        const int requestedDirection = choiceDelta != 0
            ? (choiceDelta < 0 ? -1 : 1)
            : moveY != 0 ? (moveY < 0 ? -1 : 1)
            : moveX != 0 ? (moveX < 0 ? -2 : 2) : 0;
        int menuNavigationDelta = 0;
        if (requestedDirection == 0) {
            menuNavigationDirection_ = 0;
            menuNavigationFramesUntilRepeat_ = 0.0;
        } else if (requestedDirection != menuNavigationDirection_) {
            menuNavigationDirection_ = requestedDirection;
            menuNavigationFramesUntilRepeat_ = keyRepeatWaitFrames;
            menuNavigationDelta = requestedDirection;
        } else {
            menuNavigationFramesUntilRepeat_ -= std::clamp(dt, 0.0, 0.1) * 60.0;
            if (menuNavigationFramesUntilRepeat_ <= 1e-6) {
                menuNavigationDelta = requestedDirection;
                menuNavigationFramesUntilRepeat_ += keyRepeatIntervalFrames;
            }
        }
        const bool horizontalNavigation = std::abs(menuNavigationDelta) == 2;
        updateMenuInput(
            horizontalNavigation ? (menuNavigationDelta < 0 ? -1 : 1) : 0,
            0, action, accept,
            horizontalNavigation ? 0 : menuNavigationDelta);
        updateSprintStamina(dt);
        return;
    }
    menuNavigationDirection_ = 0;
    menuNavigationFramesUntilRepeat_ = 0.0;
    if (timerRemainingSeconds_ >= 0.0) {
        timerRemainingSeconds_ = std::max(0.0, timerRemainingSeconds_ - std::max(0.0, dt));
        timerFrames_ = static_cast<int>(std::ceil(timerRemainingSeconds_ * 60.0));
    }
    // Advance MV-style screen transitions using event-command frame durations.
    const double frameStep = std::max(0.0, dt) * 60.0;
    if (!battle_.active) {
        const bool showingName = map_.nameShowFrames > 0.0 && jBool(pluginState_, "mapNameDisplay", true);
        map_.nameOpacity = std::clamp(map_.nameOpacity + (showingName ? 16.0 : -16.0)*frameStep, 0.0, 255.0);
        if (showingName) map_.nameShowFrames = std::max(0.0, map_.nameShowFrames-frameStep);
        if (dayTitleActive()) {
            auto& title = pluginState_["dayTitle"];
            const double delay=jDouble(title,"delay");
            title["delay"]=std::max(0.0,delay-frameStep);
            title["frames"] = std::min(24.0, jDouble(title,"frames") + std::max(0.0,frameStep-delay));
            if(jBool(title,"standalone") && jBool(title,"leaving") && jDouble(title,"frames")>=24.0)
                pluginState_.erase("dayTitle");
        }
    } else map_.nameShowFrames = map_.nameOpacity = 0.0;
    if (pluginState_.contains("screen") && pluginState_["screen"].is_object()) {
        Json& screen = pluginState_["screen"];
        if (jDouble(screen, "toneRemaining", 0.0) > 0.0) {
            const double duration = std::max(1.0, jDouble(screen, "toneDuration", 1.0));
            const double remaining = std::max(0.0, jDouble(screen, "toneRemaining") - frameStep);
            const double progress = std::clamp(1.0 - remaining / duration, 0.0, 1.0);
            Json current = Json::array();
            Json zeroTone = Json::array();
            zeroTone.push_back(0); zeroTone.push_back(0); zeroTone.push_back(0); zeroTone.push_back(0);
            const Json from = objectValue(screen, "toneStart", zeroTone);
            const Json to = objectValue(screen, "toneTarget", zeroTone);
            for (int i = 0; i < 4; ++i) {
                const double a = intAt(from, static_cast<std::size_t>(i));
                const double b = intAt(to, static_cast<std::size_t>(i));
                current.push_back(static_cast<int>(std::lround(a + (b - a) * progress)));
            }
            screen["tone"] = std::move(current);
            screen["toneRemaining"] = remaining;
            if (remaining <= 0.0) {
                screen["tone"] = to;
                screen.erase("toneStart"); screen.erase("toneTarget");
            }
        }
        if (jDouble(screen, "flashRemaining", 0.0) > 0.0)
            screen["flashRemaining"] = std::max(0.0, jDouble(screen, "flashRemaining") - frameStep);
        if (screen.contains("shake") && screen["shake"].is_object()) {
            Json& shake = screen["shake"];
            shake["remaining"] = std::max(0.0, jDouble(shake, "remaining") - frameStep);
            if (jDouble(shake, "remaining") <= 0.0) screen.erase("shake");
        }
        advanceScreenFade(screen, frameStep);
        updateRitualCentering();
    }
    if (pluginState_.contains("lighting")) {
        auto& light = pluginState_["lighting"];
        // Older native saves stored Fire radius outside the Terrax player
        // settings. Migrate that state without changing the user's save file.
        auto& fire=pluginState_["fire"];
        if(jBool(fire,"enabled") && fire.contains("radius")) {
            light["radius"]=light["radiusTarget"]=fire["radius"];
            light["enabled"]=true;
            fire.erase("radius");
        }
        const double radius=jDouble(light,"radius",terraxPlayerLightRadius_);
        const double target=jDouble(light,"radiusTarget",radius);
        const double step=jDouble(light,"radiusSpeed")*frameStep;
        if(radius!=target && step>0)light["radius"]=radius<target?std::min(target,radius+step):std::max(target,radius-step);
    }
    auto filtersIt = pluginState_.find("filters");
    if (filtersIt != pluginState_.end() && filtersIt->is_object()) {
        for (auto it = filtersIt->begin(); it != filtersIt->end();) {
            auto& filter = it.value();
            double remaining = jDouble(filter, "duration");
            if (remaining <= 0) {
                auto queue = filter.find("queue");
                if (queue != filter.end() && queue->is_array() && !queue->empty()) {
                    filter["transition"] = queue->front()["values"];
                    remaining = jDouble(queue->front(), "duration");
                    queue->erase(queue->begin());
                } else if (jBool(filter, "eraseAfterMove")) {
                    it = filtersIt->erase(it);
                    continue;
                }
            }
            if (remaining > 0 && objectValue(filter, "transition").is_array()) {
                const double fraction = std::min(1.0, frameStep / remaining);
                auto& values = filter["values"];
                const auto& target = filter["transition"];
                for (std::size_t i = 0; i < values.size() && i < target.size(); ++i) {
                    if (target[i].is_number()) {
                        const double from = values[i].get<double>();
                        values[i] = from + (target[i].get<double>() - from) * fraction;
                    }
                }
                filter["duration"] = std::max(0.0, remaining - frameStep);
            }
            filter["time"] = jDouble(filter, "time") + jDouble(filter, "speed", 0.01) * frameStep;
            ++it;
        }
    }
    // Move Picture is a timed transition in MV. Advance position, scale and
    // opacity independently of whether the issuing event waits for completion.
    for (const char* bank : {"pictures", "battlePictures"}) {
      if (pluginState_.contains(bank) && pluginState_[bank].is_object()) {
        for (auto it = pluginState_[bank].begin(); it != pluginState_[bank].end(); ++it) {
            Json& picture = it.value();
            const double rotationSpeed = jDouble(picture, "rotationSpeed", 0.0);
            if (rotationSpeed != 0.0) picture["angle"] = std::fmod(jDouble(picture, "angle", 0.0) + rotationSpeed * frameStep * 0.5, 360.0);
            const double toneFrames = jDouble(picture, "toneDuration");
            if (toneFrames > 0 && picture.contains("toneTarget")) {
                const double fraction = std::min(1.0, frameStep / toneFrames);
                auto& tone = picture["tone"];
                for (std::size_t i = 0; i < 4; ++i) {
                    const double from = tone[i].get<double>();
                    const double to = intAt(picture["toneTarget"], i);
                    tone[i] = from + (to - from) * fraction;
                }
                picture["toneDuration"] = std::max(0.0, toneFrames - frameStep);
                if (fraction == 1.0) picture.erase("toneTarget");
            }
            const double duration = jDouble(picture, "_moveDuration", 0.0);
            const double remainingNow = jDouble(picture, "_moveRemaining", 0.0);
            if (duration <= 0.0 || remainingNow <= 0.0) continue;
            const double remaining = std::max(0.0, remainingNow - frameStep);
            const double progress = std::clamp(1.0 - remaining / duration, 0.0, 1.0);
            const Json start = objectValue(picture, "_moveStart");
            const Json target = objectValue(picture, "_moveTarget");
            for (const char* field : {"x", "y", "scaleX", "scaleY", "opacity"}) {
                const double from = jDouble(start, field, jDouble(picture, field));
                const double to = jDouble(target, field, from);
                picture[field] = static_cast<int>(std::lround(from + (to - from) * progress));
            }
            picture["_moveRemaining"] = remaining;
            if (remaining <= 0.0) {
                for (const char* field : {"x", "y", "scaleX", "scaleY", "opacity"}) picture[field] = objectValue(target, field, picture[field]);
                picture.erase("_moveStart"); picture.erase("_moveTarget");
                picture.erase("_moveDuration"); picture.erase("_moveRemaining");
            }
        }
      }
    }
    if (mapScrollRemaining_ > 0.0 && dt > 0.0) {
        const double pixelsPerFrame = std::pow(2.0, std::clamp(mapScrollSpeed_, 1, 6)) / 256.0 * 48.0;
        const double step = std::min(mapScrollRemaining_, pixelsPerFrame * 60.0 * dt);
        if (mapScrollDirection_ == 2) mapDisplayOffsetY_ += step;
        else if (mapScrollDirection_ == 4) mapDisplayOffsetX_ -= step;
        else if (mapScrollDirection_ == 6) mapDisplayOffsetX_ += step;
        else if (mapScrollDirection_ == 8) mapDisplayOffsetY_ -= step;
        mapScrollRemaining_ -= step;
    }
    inputPressed_.clear();
    if (action || accept) inputPressed_.insert("ok");
    if (cancelPressed) inputPressed_.insert("cancel");
    if (shiftPressed_ && canStartSprint()) inputPressed_.insert("shift");
    if (moveY < 0) inputPressed_.insert("up");
    if (moveY > 0) inputPressed_.insert("down");
    if (moveX < 0) inputPressed_.insert("left");
    if (moveX > 0) inputPressed_.insert("right");
    if (dialogue_.visible) {
        playerMovementInputActive_ = false;
        playerMovementStartPending_ = false;
        if(dialogue_.scrollMode) {
            const double fast=!dialogue_.scrollNoFast && (shiftPressed || action || accept)?3.0:1.0;
            dialogue_.scrollOffset+=std::max(0.0,dt)*60*dialogue_.scrollSpeed*0.5*fast;
            if(dialogue_.scrollOffset>=dialogue_.lines.size()*dialogue_.scrollLineHeight)resumeDialogue();
            return;
        }
        moveAccumulator_ = 0.0;
        if (dialogue_.inputMode) {
            if (accept) {
                if (dialogue_.numericInput) {
                    try {
                        setVariableValue(dialogue_.inputVariableId,
                            dialogue_.inputText.empty() ? 0 : std::stoi(dialogue_.inputText));
                    } catch (...) {
                        setVariableValue(dialogue_.inputVariableId, 0);
                    }
                } else if (dialogue_.inputActorId > 0 && !dialogue_.inputText.empty()) {
                    ActorRuntime& actor = actorState(dialogue_.inputActorId); actor.name = dialogue_.inputText;
                }
                dialogue_.visible = false;
                if (map_.id == 155 && dialogue_.inputActorId > 0)
                    characterSelectionBeforeName_.reset();
            }
        } else if (dialogue_.choicesVisible) {
            if (choiceDelta != 0 && !dialogue_.choices.empty()) {
                int n = dialogue_.selectedChoice;
                for (std::size_t tries = 0; tries < dialogue_.choices.size(); ++tries) {
                    n = (n + (choiceDelta > 0 ? 1 : -1) + static_cast<int>(dialogue_.choices.size())) % static_cast<int>(dialogue_.choices.size());
                    if (dialogue_.choiceEnabled[static_cast<std::size_t>(n)]) { dialogue_.selectedChoice = n; break; }
                }
                constexpr int maxVisibleChoiceRows = 8;
                if (dialogue_.selectedChoice < dialogue_.choiceScrollOffset)
                    dialogue_.choiceScrollOffset = dialogue_.selectedChoice;
                else if (dialogue_.selectedChoice >= dialogue_.choiceScrollOffset + maxVisibleChoiceRows)
                    dialogue_.choiceScrollOffset = dialogue_.selectedChoice - maxVisibleChoiceRows + 1;
            }
            if (cancelPressed && dialogue_.cancelChoice != -1) resumeDialogue(true);
            else if (accept) resumeDialogue();
        } else if (accept) resumeDialogue();
    } else {
        const bool fallingCutscene=map_.id==162;
        // Restrict map movement, not title/menu/dialogue navigation. The
        // separate free Mode 7 preview intentionally retains both axes.
        if(map_.id==143 && !mode7Demo_)moveX=0;
        if (!fallingCutscene && !battle_.active && !playerRouteActive_ && !interpreterBusy() && action) interact();
        const bool canControlPlayer = !fallingCutscene && !battle_.active && !playerRouteActive_ && !interpreterBusy();
        if (canControlPlayer && (moveX || moveY)) {
            const bool sprintRequested = shiftPressed_ && canStartSprint();
            const double effectiveSpeed = std::clamp(
                moveSpeed_ + (sprintRequested && dashingEnabled_ && !jBool(map_.raw,"disableDashing") ? 1.0 : 0.0),
                1.0, 6.0);
            const double moveInterval = mvMoveInterval(effectiveSpeed);
            const bool freshMovementInput = !playerMovementInputActive_;
            const bool inputChanged = freshMovementInput ||
                moveX != playerMovementInputX_ || moveY != playerMovementInputY_;
            if (inputChanged) moveAccumulator_ = moveInterval;
            else moveAccumulator_ += dt;
            // Give VE diagonal input one update to receive a second axis before starting cardinal motion.
            if (freshMovementInput && diagonalMovementEnabled_ && (moveX == 0 || moveY == 0))
                playerMovementStartPending_ = true;
            const bool deferStartThisFrame = freshMovementInput && playerMovementStartPending_;
            if (!freshMovementInput) playerMovementStartPending_ = false;
            playerMovementInputActive_ = true;
            playerMovementInputX_ = moveX;
            playerMovementInputY_ = moveY;
            if (!deferStartThisFrame && moveAccumulator_ >= moveInterval) {
                if (!playerMotionActive_) {
                    moveAccumulator_ -= moveInterval;
                    movePlayer(moveX, moveY, effectiveSpeed, sprintRequested);
                }
            }
        } else {
            if (canControlPlayer && playerMovementStartPending_ &&
                playerMovementInputActive_ && !playerMotionActive_) {
                const bool sprintRequested = shiftPressed_ && canStartSprint();
                const double effectiveSpeed = std::clamp(
                    moveSpeed_ + (sprintRequested && dashingEnabled_ && !jBool(map_.raw,"disableDashing") ? 1.0 : 0.0),
                    1.0, 6.0);
                movePlayer(playerMovementInputX_, playerMovementInputY_,
                           effectiveSpeed, sprintRequested);
            }
            moveAccumulator_ = 0.0;
            playerMovementInputActive_ = false;
            playerMovementStartPending_ = false;
            playerMovementInputX_ = 0;
            playerMovementInputY_ = 0;
        }
        const bool playerWalking =
            playerMovementInputActive_ || playerMotionActive_;
        const bool playerWalkAnimation = jBool(pluginState_, "playerWalkAnimation", true);
        const bool playerStepAnimation = jBool(pluginState_, "playerStepAnimation", false);
        const double animationWait = (9.0 - playerMotionSpeed_) * 3.0;
        if ((playerWalking && playerWalkAnimation) || playerStepAnimation) {
            // MV increments by 1.5 while moving and by 1 while stopping off-center.
            playerAnimationAccumulator_ += std::max(0.0, dt) *
                (playerWalking && playerWalkAnimation ? 90.0 : 60.0);
            while (playerAnimationAccumulator_ >= animationWait) {
                playerAnimationAccumulator_ -= animationWait;
                playerPattern_ = (playerPattern_ + 1) % 4;
            }
            if (sprintMovementActive_)
                playerSprintAnimationActive_ = true;
        } else if (playerPattern() != 1) {
            playerAnimationAccumulator_ += std::max(0.0, dt) * 60.0;
            if (playerAnimationAccumulator_ >= animationWait) {
                playerAnimationAccumulator_ = 0.0;
                playerPattern_ = 1;
                playerSprintAnimationActive_ = false;
            }
        } else {
            playerAnimationAccumulator_ = 0.0;
            playerSprintAnimationActive_ = false;
        }
    }
    updateSprintStamina(dt);
    if (battle_.active && !dialogue_.visible) {
        updateBattleInput(0, 0, action || accept, battleNavigationDelta, cancelPressed);
    } else if (!dialogue_.visible) {
        updateEventMovement(dt, pageConditionsStableForMovement);
    }
    if (titleScreenActive_) return;
    tickRunners(dt);
    const auto troopEventActive = [](const EventRunner& runner) {
        return runner.active && runner.battleTroopEvent;
    };
    const auto waitingForTroopEvents = [this, &troopEventActive]() {
        return std::any_of(runners_.begin(), runners_.end(), troopEventActive) ||
            std::any_of(pendingRunners_.begin(), pendingRunners_.end(), troopEventActive);
    };
    if (battle_.active && battle_.waitingForBattleStartEvent &&
        !waitingForTroopEvents()) {
        updateBattleEvents();
        battle_.waitingForBattleStartEvent = waitingForTroopEvents();
    }
    if (battle_.active && battle_.waitingForMomentEvent &&
        !waitingForTroopEvents()) {
        updateBattleEvents();
        battle_.waitingForMomentEvent = waitingForTroopEvents();
    }
    if (battle_.active &&
        (battle_.waitingForTurnEvent || battle_.waitingForTurnEndEvent)) {
        if (!waitingForTroopEvents()) resolveBattleRound();
    }
    if (battle_.active && !battle_.finishing && battle_.turnActionsPrepared &&
        !waitingForTroopEvents()) {
        updateBattleEvents();
        if (!waitingForTroopEvents()) resolveBattleRound();
    }
    if (titleScreenActive_ || gameOverActive_) return;
    if(videoTest_ && !interpreterBusy() && !dialogue_.visible) {
        refreshEventPages();
        if(const auto* projector=findRuntimeEvent(174)) {
            const auto* page=activePage(*projector);
            if(page && jInt(*page,"trigger")==3)startEvent(*projector,3);
            else if(action || accept)startEvent(*projector,0);
        }
    }
    if (demoActive_ && !endingATest_) return;
    if(!battle_.active && !preTitleActive_ && !interpreterBusy() && !partyActorIds_.empty() &&
        std::all_of(partyActorIds_.begin(),partyActorIds_.end(),[this](int id){return actorState(id).hp<=0;})) {
        startGameOver();return;
    }
    {
        refreshEventPages();
    }
    {
        startMapEvents();
    }
}

void Game::tickRunners(double dt) {
    for (auto& r : pendingRunners_) runners_.push_back(std::move(r));
    pendingRunners_.clear();
    {
        for (auto& runner : runners_) {
            if (!runner.active || !runner.parallel || runner.commonEventId > 0) continue;
            const MapEvent* event = findRuntimeEvent(runner.eventId);
            const Json* page = event ? activePage(*event) : nullptr;
            if (!page || jInt(*page, "trigger", -1) != 4 || runner.stack.empty() ||
                event->activePageIndex != runner.pageIndex) {
                runner.active = false;
            }
        }
    }
    {
        for (auto& runner : runners_) {
            if (runner.active && (!battle_.active || runner.battleTroopEvent)) tickRunner(runner, dt);
            if (titleScreenActive_) return;
            if (pendingTransfer_ || fileSceneActive()) break;
        }
    }
    runners_.erase(std::remove_if(runners_.begin(), runners_.end(), [this](EventRunner& runner) {
        if (runner.active) return false;
        recycleRunnerFrames(runner);
        return true;
    }), runners_.end());
    if (titleScreenActive_) return;
    for (auto& r : pendingRunners_) runners_.push_back(std::move(r));
    pendingRunners_.clear();
    if (pendingTransfer_) {
        const auto request = *pendingTransfer_;
        const bool hasTransferFade = request.fadeType == 0 || request.fadeType == 1;
        const Json& screen = objectValue(pluginState_, "screen");
        if (!hasTransferFade || jDouble(screen, "fadeRemaining", 0.0) <= 0.0) {
            pendingTransfer_.reset();
            transferPlayer(request.mapId, request.x, request.y, request.direction);
            if (hasTransferFade) {
                startScreenFade(pluginState_["screen"], 0.0, 24, request.fadeType);
            }
        }
    }
}

void Game::tickRunner(EventRunner& runner, double dt) {
    {
        if(runner.waitingForVideo) {
            if(videoActive_ && runner.waitingForVideo==videoSerial_)return;
            runner.waitingForVideo=0;
        }
        if (fileSceneActive()) return;
        if (dialogue_.visible) return;
        if (runner.waitingForBattle && !runner.battleTroopEvent) return;
        if (runner.waitingForTransfer) return;
        if (runner.waitingForForcedAction) {
            if (battle_.active && (battle_.actionPlayback || battle_.actionFinishing || battleTextBusy())) return;
            const auto child = [&runner](const EventRunner& event) {
                return event.active && event.battleTroopEvent && event.serial != runner.serial &&
                    event.serial >= runner.forcedActionSerial;
            };
            if (std::any_of(runners_.begin(), runners_.end(), child) ||
                std::any_of(pendingRunners_.begin(), pendingRunners_.end(), child)) return;
            runner.waitingForForcedAction = false;
        }
        if (runner.waitingForGab) {
            if (gabVisible() || (battle_.active ? !battle_.gabQueue.empty() : !mapGabQueue_.empty())) return;
            runner.waitingForGab = false;
        }
        if (runner.waitingForAnimation) {
            const bool stillPlaying = std::any_of(animations_.begin(),
                animations_.end(), [&runner](const AnimationPlayback& playback) {
                    return playback.serial == runner.animationSerial;
                });
            if (stillPlaying) return;
            runner.waitingForAnimation = false;
            runner.animationSerial = 0;
        }
        if (runner.waitingForMoveRoute) {
            bool moving = false;
            if (runner.moveRouteEventId == 0) moving = playerRouteActive_;
            else if (const auto* ev = findRuntimeEvent(runner.moveRouteEventId)) moving = ev->forcedRouteActive;
            if (moving) return;
            runner.waitingForMoveRoute = false;
        }
    }
    double elapsed = std::max(0.0, dt);
    const bool canConsumeElapsed = runner.waitSeconds > 0.0;
    if (canConsumeElapsed) {
        if (elapsed + 1e-12 < runner.waitSeconds) {
            runner.waitSeconds -= elapsed;
            return;
        }
        elapsed = std::max(0.0, elapsed - runner.waitSeconds);
        runner.waitSeconds = 0.0;
    }
    int budget = 4096;
    while (runner.active && !runner.stack.empty() && budget-- > 0) {
        auto& frame = runner.stack.back();
        if (!frame.list.is_array() || frame.pc >= frame.list.size()) {
            if (runner.parallel && runner.stack.size() == 1) {
                if (runner.commonEventId > 0) {
                    const auto& ce = arrayAt(database("CommonEvents"), static_cast<std::size_t>(runner.commonEventId));
                    if (switchValue(jInt(ce, "switchId")) && ce["list"].is_array()) {
                        frame.pc = 0;
                        return;
                    }
                } else {
                    const MapEvent* ev = findRuntimeEvent(runner.eventId);
                    const Json* page = ev ? activePage(*ev) : nullptr;
                    if (page && ev && activePageIndex(*ev) == runner.pageIndex &&
                        (*page)["list"].is_array()) {
                        frame.pc = 0;
                        return;
                    }
                }
                runner.active = false;
                return;
            }
            recycleCommonEventFrame(runner.stack.back());
            runner.stack.pop_back();
            if (runner.stack.empty()) {
                runner.active = false;
            }
            continue;
        }
        int code = 0;
        int indent = 0;
        const Json* commandReference = nullptr;
        {
            if (largeChoicesPluginEnabled_ && jInt(frame.list[frame.pc], "code") == 102)
                combineLargeChoices(frame, frame.pc);
            commandReference = &frame.list[frame.pc++];
            code = jInt(*commandReference, "code");
            indent = jInt(*commandReference, "indent", 0);
            if (code == 402 || code == 403) {
                const auto selected = frame.choiceBranches.find(indent);
                const int branch = code == 403 ? -2 : intAt((*commandReference)["parameters"], 0, -99);
                if (selected == frame.choiceBranches.end() || selected->second != branch) {
                    while (frame.pc < frame.list.size() &&
                           jInt(frame.list[frame.pc], "indent", -1) > indent) ++frame.pc;
                    continue;
                }
            }
            if (code == 404) frame.choiceBranches.erase(indent);
        }
        executeCommand(runner, frame, *commandReference);
        if(runner.waitingForVideo)return;
        // Playback is submitted to the audio worker after this update. Elapsed
        // time before this cue cannot count toward the wait following it.
        if (code == 250) elapsed = 0.0;
        if (fileSceneActive()) return;
        if (titleScreenActive_ || gameOverActive_) return;
        if (dialogue_.visible) return;
        if (pendingTransfer_) return;
        if (runner.waitingForBattle && !runner.battleTroopEvent) return;
        if (runner.waitingForAnimation) return;
        if (runner.waitingForMoveRoute) return;
        if (runner.waitingForGab) return;
        if (runner.waitingForForcedAction) return;
        if (runner.waitSeconds > 0.0) {
            if (!canConsumeElapsed) return;
            if (elapsed + 1e-12 < runner.waitSeconds) {
                runner.waitSeconds -= elapsed;
                return;
            }
            elapsed = std::max(0.0, elapsed - runner.waitSeconds);
            runner.waitSeconds = 0.0;
        }
    }
    if (budget <= 0) addDiagnostic("Event command budget reached; probable event loop on map " + std::to_string(map_.id) + ".");
}

bool Game::evaluateCondition(const Json& p, int eventId, int mapId) const {
    const int type = intAt(p, 0, -1);
    if (type == 0) return switchValue(intAt(p, 1)) == (intAt(p, 2) == 0);
    if (type == 1) {
        int a = variableValue(intAt(p, 1));
        const int operandType = intAt(p, 2);
        const int b = operandType == 0 ? intAt(p, 3) : operandType == 1 ? variableValue(intAt(p, 3)) : 0;
        const int op = intAt(p, 4);
        switch (op) { case 0: return a == b; case 1: return a >= b; case 2: return a <= b; case 3: return a > b; case 4: return a < b; case 5: return a != b; default: return false; }
    }
    if (type == 2) {
        const int contextMapId = mapId > 0 ? mapId : map_.id;
        const std::string key = selfKey(contextMapId, eventId, stringAt(p, 1, "A"));
        const auto it = selfSwitches_.find(key);
        const bool value = it != selfSwitches_.end() && it->second;
        return value == (intAt(p, 2) == 0);
    }
    if (type == 3) {
        if (timerRemainingSeconds_ < 0.0) return false;
        const int wanted = intAt(p, 1);
        return intAt(p, 2) == 0 ? timerRemainingSeconds_ >= wanted : timerRemainingSeconds_ <= wanted;
    }
    if (type == 4) {
        const int actorId = intAt(p, 1), condition = intAt(p, 2);
        const auto& actor = arrayAt(database("Actors"), static_cast<std::size_t>(std::max(0, actorId)));
        const ActorRuntime* st = findActorState(actorId);
        if (condition == 0) return std::find(partyActorIds_.begin(), partyActorIds_.end(), actorId) != partyActorIds_.end();
        if (condition == 1) return (st ? st->name : jString(actor, "name")) == stringAt(p, 3);
        if (condition == 2) return (st ? st->classId : jInt(actor, "classId")) == intAt(p, 3);
        if (condition == 3) return actorHasSkill(actorId,intAt(p,3));
        if (condition == 4 || condition == 5) {
            const int itemId = intAt(p, 3);
            const auto& inventory = condition == 4 ? database("Weapons") : database("Armors");
            if (itemId <= 0 || static_cast<std::size_t>(itemId) >= inventory.size()) return false;
            const auto slots=menuEquipSlots(actorId);
            for(std::size_t slot=0;slot<slots.size() && slot<8;++slot) {
                if((slots[slot]==1)!=(condition==4)) continue;
                const int equipped=st?st->equips[slot]:intAt(objectValue(actor,"equips"),slot);
                if(equipped==itemId) return true;
            }
            return false;
        }
        if (condition == 6) return st && (intAt(p,3)==1 ? st->hp<=0 : st->states.count(intAt(p,3))!=0);
        return false;
    }
    if (type == 5) {
        const int index = intAt(p, 1), condition = intAt(p, 2);
        if (!battle_.active || index < 0 || static_cast<std::size_t>(index) >= battle_.enemies.size()) return false;
        const BattleEnemy& enemy = battle_.enemies[index];
        if (condition == 0) return !enemy.hidden && !enemy.escaped && enemy.hp > 0;
        if (condition == 1) {
            const int stateId = intAt(p, 3);
            // MV refresh synchronizes Knockout with HP, including event-command
            // damage. Native enemies also store HP directly, so derive it here.
            return stateId == 1 ? enemy.hp <= 0 : enemy.states.count(stateId) != 0;
        }
        return false;
    }
    if (type == 6) {
        const int target = intAt(p, 1), wanted = intAt(p, 2);
        // MV Game_Interpreter.character: negative IDs target the player,
        // zero targets this interpreter's event, and positive IDs name events.
        if (battle_.active) return false;
        if (target < 0) return playerDirection_ == wanted;
        if (mapId != 0 && mapId != map_.id) return false;
        const MapEvent* event = findRuntimeEvent(target == 0 ? eventId : target);
        return event && event->direction == wanted;
    }
    if (type == 7) {
        const int amount = intAt(p, 1), op = intAt(p, 2);
        return op == 0 ? gold_ >= amount : op == 1 ? gold_ <= amount : op == 2 ? gold_ < amount : gold_ > amount;
    }
    if (type == 8) return itemCounts_.count(intAt(p, 1)) && itemCounts_.at(intAt(p, 1)) > 0;
    if (type == 9 || type == 10) {
        const auto& inventory=type==9?weaponCounts_:armorCounts_;
        const int id=intAt(p,1);
        if (inventory.count(id) && inventory.at(id)>0) return true;
        if (p.is_array() && p.size()>2 && (p[2]==true || p[2]==1))
            for (int actor : partyActorIds_)
                if (evaluateCondition(Json::array({4,actor,type==9?4:5,id}),eventId,mapId)) return true;
        return false;
    }
    if (type == 11) return inputPressed_.count(lower(stringAt(p, 1))) != 0;
    if (type == 12) return evaluateScriptCondition(stringAt(p, 1), eventId);
    return false;
}

namespace {
std::size_t skipLoopBreak(const Json& list, std::size_t pc, int indent) {
    int nestedLoops = 0;
    for (std::size_t i = pc; i < list.size(); ++i) {
        const int code = jInt(list[i], "code");
        if (code == 112) ++nestedLoops;
        else if (code == 413) {
            if (jInt(list[i], "indent", -1) < indent) {
                if (nestedLoops == 0) return i + 1;
                --nestedLoops;
            }
        }
    }
    return list.size();
}

std::size_t jumpToLoopStart(const Json& list, std::size_t pc, int indent) {
    for (std::size_t i = pc; i > 0; --i) {
        if (jInt(list[i - 1], "indent", -1) != indent) continue;
        if (jInt(list[i - 1], "code") == 112) return i - 1;
    }
    return list.size();
}

std::size_t skipBattleBranch(const Json& list, std::size_t pc, int indent) {
    for (std::size_t i = pc; i < list.size(); ++i) {
        const int code = jInt(list[i], "code");
        if (jInt(list[i], "indent", -1) == indent &&
            (code == 602 || code == 603 || code == 604)) return i;
    }
    return list.size();
}
}

void Game::updateRitualCentering() {
    auto& screen=pluginState_["screen"];
    if(!screen.contains("ritualCenter"))return;
    const auto pending=screen["ritualCenter"];
    const auto* center=findRuntimeEvent(jInt(pending,"eventId"));
    if(jInt(pending,"mapId")!=map_.id || !center || !center->active || !center->ritualCircleInteraction) {
        screen.erase("ritualCenter");return;
    }
    const auto& tone=arrayValue(screen,"tone");
    const bool blackTone=tone.size()>=3 && intAt(tone,0)<=-255 && intAt(tone,1)<=-255 && intAt(tone,2)<=-255;
    const auto& color=arrayValue(screen,"fadeColor");
    const bool blackFade=jDouble(screen,"fadeAlpha")>=255 && intAt(color,0)==0 && intAt(color,1)==0 && intAt(color,2)==0;
    if(!blackTone && !blackFade)return;
    playerX_=center->x();playerY_=center->y();
    playerMotionFromX_=playerX_;playerMotionFromY_=playerY_;
    playerMotionElapsed_=playerMotionDuration_=0;playerMotionActive_=false;
    playerMovementInputActive_=playerMovementStartPending_=false;
    playerMovementInputX_=playerMovementInputY_=0;
    playerDiagonalDirection_=0;moveAccumulator_=playerAnimationAccumulator_=0;playerPattern_=1;
    refreshPartyFollowers();
    for(auto& follower:partyFollowers_) {
        follower.x=playerX_;follower.y=playerY_;
        follower.motionFromX=playerX_;follower.motionFromY=playerY_;
        follower.motionElapsed=follower.motionDuration=0;follower.direction=playerDirection_;
    }
    screen.erase("ritualCenter");
}

void Game::executeCommand(EventRunner& runner, EventFrame& frame, const Json& c) {
    const int code = jInt(c, "code");
    const int indent = jInt(c, "indent", 0);
    const Json& p = c["parameters"];
    if(code==221 || code==222 || code==223) {
        auto& screen=ensureObject(pluginState_,"screen");
        screen.erase("ritualCenter");
        const auto& tone=arrayAt(p,0);
        const bool black=code==221 || (code==223 && tone.is_array() &&
            intAt(tone,0)==-255 && intAt(tone,1)==-255 && intAt(tone,2)==-255);
        const auto* center=findRuntimeEvent(runner.eventId);
        const Json* page=center ? activePage(*center) : nullptr;
        // The recovered !iki11 footprint identifies old-god sigil circles.
        // New Gods altars have different authored graphics and are excluded.
        if(black && !battle_.active && runner.mapId==map_.id && center && center->active && center->ritualCircleInteraction &&
            page && jInt(*page,"priorityType",1)==0 && jInt(*page,"trigger",-1)==0)
            screen["ritualCenter"]={{"mapId",map_.id},{"eventId",center->id()}};
    }
    switch (code) {
    case 0: return;
    case 101: {
        std::vector<std::string> lines;
        while (frame.pc < frame.list.size() && jInt(frame.list[frame.pc], "code") == 401) {
            lines.push_back(stringAt(frame.list[frame.pc]["parameters"], 0)); ++frame.pc;
        }
        if (!lines.empty()) {
            showMessage(runner, std::move(lines),
                messageBackgroundFromMv(intAt(p, 2, 0), runner, 101));
            dialogue_.messagePosition = std::clamp(intAt(p, 3, 2), 0, 2);
            if (frame.pc < frame.list.size() &&
                jInt(frame.list[frame.pc], "code") == 102 &&
                jInt(frame.list[frame.pc], "indent", -1) == indent) {
                if (largeChoicesPluginEnabled_) combineLargeChoices(frame, frame.pc);
                const Json& choiceCommand = frame.list[frame.pc++];
                showChoices(runner, choiceCommand, frame.list, true);
            }
        }
        return;
    }
    case 105: {
        std::vector<std::string> lines;
        while (frame.pc < frame.list.size() && jInt(frame.list[frame.pc], "code") == 405) {
            lines.push_back(stringAt(frame.list[frame.pc]["parameters"], 0)); ++frame.pc;
        }
        if (!lines.empty()) {
            showMessage(runner,std::move(lines),MessageBackground::Transparent);
            dialogue_.scrollMode=true;
            dialogue_.scrollSpeed=std::clamp(intAt(p,0,2),1,8);
            dialogue_.scrollNoFast=arrayAt(p,1).is_boolean() && arrayAt(p,1).get<bool>();
            dialogue_.scrollOffset=-624.0;
        }
        return;
    }
    case 102: showChoices(runner, c, frame.list); return;
    case 103: { // Number input processing.
        dialogue_ = Dialogue{}; dialogue_.visible = true; dialogue_.inputMode = true; dialogue_.numericInput = true;
        dialogue_.inputVariableId = intAt(p, 0); dialogue_.inputMaxLength = std::clamp(intAt(p, 1, 1), 1, 8);
        dialogue_.lines = {"Enter a number (0-" + std::to_string(dialogue_.inputMaxLength) + " digits):"};
        dialogue_.ownerRunner = runner.serial; return;
    }
    case 111: {
        const bool cond = evaluateCondition(p, runner.eventId, runner.mapId);
        if (!cond) {
            const std::size_t commandIndex = frame.pc > 0 ? frame.pc - 1 : frame.list.size();
            if (frame.conditionalFalseTargets.size() != frame.list.size())
                frame.rebuildControlFlow();
            frame.pc = commandIndex < frame.conditionalFalseTargets.size()
                ? frame.conditionalFalseTargets[commandIndex]
                : frame.list.size();
        }
        return;
    }
    case 112: { // Loop: loop start is a marker; 413 jumps back to it.
        return;
    }
    case 113: { // Break loop: leave the current loop.
        const std::size_t target = skipLoopBreak(frame.list, frame.pc, indent);
        if (target < frame.list.size()) frame.pc = target;
        else frame.pc = frame.list.size();
        return;
    }
    case 115: frame.pc = frame.list.size(); return;
    case 118: return; // Label declaration; Jump to Label scans these markers.
    case 119: {
        const std::string wanted = stringAt(p, 0);
        for (std::size_t i = 0; i < frame.list.size(); ++i) {
            if (jInt(frame.list[i], "code") == 118 && stringAt(frame.list[i]["parameters"], 0) == wanted) {
                // MV's jumpTo clears branch entries for indentation boundaries
                // crossed by the jump. Shops commonly jump back to SHOPPING.
                int previousIndent = indent;
                const std::size_t source = frame.pc - 1;
                for (std::size_t j = std::min(i, source); j <= std::max(i, source); ++j) {
                    const int nextIndent = jInt(frame.list[j], "indent", 0);
                    if (nextIndent != previousIndent) {
                        frame.choiceBranches.erase(previousIndent);
                        previousIndent = nextIndent;
                    }
                }
                frame.pc = i + 1;
                break;
            }
        }
        return;
    }
    case 117: {
        const int id = intAt(p, 0);
        const auto& ces = database("CommonEvents");
        if (id > 0 && static_cast<std::size_t>(id) < ces.size() && ces[static_cast<std::size_t>(id)].is_object()) {
            const auto& list = ces[static_cast<std::size_t>(id)]["list"];
            if (list.is_array()) runner.stack.push_back(takeCommonEventFrame(id));
        }
        return;
    }
    case 124: {
        if (intAt(p, 0) == 0) {
            timerRemainingSeconds_ = std::max(0, intAt(p, 1));
            timerFrames_ = static_cast<int>(timerRemainingSeconds_ * 60.0);
        } else { timerRemainingSeconds_ = -1.0; timerFrames_ = 0; }
        return;
    }
    case 125: { // Change gold.
        const int operation = intAt(p, 0), operandType = intAt(p, 1);
        int amount = intAt(p, 2);
        if (operandType == 1) amount = variableValue(amount);
        gold_ = std::max(0, gold_ + (operation == 0 ? amount : -amount));
        return;
    }
    case 126: case 127: case 128: { // Change items, weapons, or armors.
        const int id = intAt(p, 0), operation = intAt(p, 1), operandType = intAt(p, 2);
        int amount = intAt(p, 3);
        if (operandType == 1) amount = variableValue(amount);
        auto& inventory = code == 126 ? itemCounts_ : code == 127 ? weaponCounts_ : armorCounts_;
        const int previousCount = inventory[id];
        const int nextCount = std::max(0, previousCount + (operation == 0 ? amount : -amount));
        if (code == 126)
            noteItemCountChange(id, previousCount, nextCount);
        else if (previousCount != nextCount)
            synthesisMenuCache_.reset(); // Weapons/armors can provide recipes too.
        inventory[id] = nextCount;
        return;
    }
    case 129: { // Change party member.
        const int actorId = intAt(p, 0), operation = intAt(p, 1);
        const auto member = std::find(partyActorIds_.begin(), partyActorIds_.end(), actorId);
        bool partyChanged = false;
        if (operation == 0 && actorId > 0 && member == partyActorIds_.end()) {
            partyActorIds_.push_back(actorId);
            partyChanged = true;
        } else if (operation != 0 && member != partyActorIds_.end()) {
            partyActorIds_.erase(member);
            partyChanged = true;
        }
        if (partyChanged)
            markEventPageConditionsFor(actorConditionEvents_, actorId);
        refreshPartyFollowers();
        return;
    }
    case 311: case 312: case 315: case 316: case 317: {
        const int targetType = intAt(p, 0), actorId = intAt(p, 1);
        std::vector<int> targets;
        const int targetId = targetType == 0 ? actorId : variableValue(actorId);
        if (targetId == 0) targets = partyActorIds_;
        else targets.push_back(targetId);
        int operand = intAt(p, code == 317 ? 5 : 4);
        const int operandType = intAt(p, code == 317 ? 4 : 3);
        if (operandType == 1) operand = variableValue(operand);
        else if (operandType == 2) { const int lo = intAt(p, code == 317 ? 5 : 4), hi = intAt(p, code == 317 ? 6 : 5); operand = randomRange(lo,hi); }
        for (int id : targets) {
            if (id <= 0) continue;
            auto& a = actorState(id);
            if (code == 311) {
                const int amount = operand * (intAt(p, 2) == 0 ? 1 : -1);
                bool allowDeath = false; try { allowDeath = arrayAt(p, 5).get<bool>(); } catch (...) {}
                a.hp = std::clamp(a.hp + amount, allowDeath ? 0 : 1, actorParam(id, 0));
            } else if (code == 312) {
                const int amount = operand * (intAt(p, 2) == 0 ? 1 : -1);
                a.mp = std::clamp(a.mp + amount, 0, actorParam(id, 1));
            } else if (code == 315) {
                a.exp = std::max(0, a.exp + (intAt(p, 2) == 0 ? operand : -operand));
                const auto& cls = arrayAt(database("Classes"), static_cast<std::size_t>(std::max(0, a.classId)));
                const auto& expParams = cls["expParams"];
                int level = 1;
                for (int lv = 2; lv <= 99; ++lv) {
                    if (a.exp < mvExpForLevel(expParams, lv)) break;
                    level = lv;
                }
                a.level = level;
                a.hp = std::min(a.hp, actorParam(id, 0)); a.mp = std::min(a.mp, actorParam(id, 1));
            } else if (code == 316) {
                a.level = std::clamp(a.level + operand * (intAt(p, 2) == 0 ? 1 : -1), 1, 99);
                a.hp = std::min(a.hp, actorParam(id, 0)); a.mp = std::min(a.mp, actorParam(id, 1));
            } else if (code == 317) {
                const int paramId = intAt(p, 2);
                if (paramId >= 0 && paramId < 8) a.paramPlus[static_cast<std::size_t>(paramId)] += operand * (intAt(p, 3) == 0 ? 1 : -1);
                a.hp = std::min(a.hp, actorParam(id, 0)); a.mp = std::min(a.mp, actorParam(id, 1));
            }
        }
        return;
    }
    case 313: { // Add/remove a state.
        const int targetType = intAt(p, 0), actorId = intAt(p, 1), operation = intAt(p, 2), stateId = intAt(p, 3);
        std::vector<int> targets;
        // MV iterateActorEx resolves a variable actor ID when requested, and
        // actor ID zero means the entire party (used by bonesaw cleanup).
        const int targetId = targetType == 0 ? actorId : variableValue(actorId);
        if (targetId == 0) targets = partyActorIds_;
        else targets.push_back(targetId);
        for (int id : targets) if (id > 0) {
            auto& a = actorState(id);
            if (operation == 0) a.states.insert(stateId);
            else { a.states.erase(stateId); a.stateTurns.erase(stateId); a.freeStateTurns.erase(stateId); }
        }
        return;
    }
    case 314: {
        const int targetType = intAt(p, 0), actorId = intAt(p, 1);
        std::vector<int> targets;
        if (targetType == 0) targets.push_back(actorId); else targets.assign(partyActorIds_.begin(), partyActorIds_.end());
        for (int id : targets) if (id > 0) { auto& a = actorState(id); a.hp = actorParam(id, 0); a.mp = actorParam(id, 1); a.tp = 0; a.states.clear(); }
        return;
    }
    case 318: {
        const int targetType = intAt(p, 0), actorId = intAt(p, 1), operation = intAt(p, 2), skillId = intAt(p, 3);
        std::vector<int> targets;
        const int targetId = targetType == 0 ? actorId : variableValue(actorId);
        if (targetId == 0) targets = partyActorIds_; else targets.push_back(targetId);
        for (int id : targets) if (id > 0) { auto& a = actorState(id); if (operation == 0) a.skills.insert(skillId); else a.skills.erase(skillId); }
        return;
    }
    case 319: {
        const int actorId = intAt(p, 0), etypeId = intAt(p, 1), itemId = intAt(p, 2);
        auto& a = actorState(actorId);
        const int slotId = etypeId - 1;
        if (slotId >= 0 && slotId < static_cast<int>(a.equips.size())) {
            const bool weaponSlot = (etypeId == 1 || (etypeId == 2 && jBool(pluginState_, "dualWield", false)));
            const int old = a.equips[static_cast<std::size_t>(slotId)];
            if (old > 0) { if (weaponSlot) ++weaponCounts_[old]; else ++armorCounts_[old]; }
            a.equips[static_cast<std::size_t>(slotId)] = itemId;
            if (itemId > 0) { if (weaponSlot) weaponCounts_[itemId] = std::max(0, weaponCounts_[itemId] - 1); else armorCounts_[itemId] = std::max(0, armorCounts_[itemId] - 1); }
        }
        return;
    }
    case 320: {
        auto& a = actorState(intAt(p, 0)); a.name = stringAt(p, 1);
        return;
    }
    case 321: {
        auto& a = actorState(intAt(p, 0));
        const int classId = intAt(p, 1);
        if (classId > 0 && static_cast<std::size_t>(classId) < database("Classes").size()) {
            const bool keepExp = (intAt(p, 2) != 0);
            a.classId = classId;
            if (!keepExp) {
                // MV changeClass(..., false) preserves level, not absolute EXP.
                const auto& cls = arrayAt(database("Classes"), static_cast<std::size_t>(classId));
                a.exp = mvExpForLevel(cls["expParams"], a.level);
            }
            a.hp = std::min(a.hp, actorParam(a.id, 0)); a.mp = std::min(a.mp, actorParam(a.id, 1));
        }
        return;
    }
    case 322: {
        auto& a = actorState(intAt(p, 0));
        a.characterName = stringAt(p, 1); a.characterIndex = intAt(p, 2);
        a.faceName = stringAt(p, 3); a.faceIndex = intAt(p, 4); a.battlerName = stringAt(p, 5);
        auto& actors = databases_["Actors"];
        if (actors.is_array() && a.id >= 0 && static_cast<std::size_t>(a.id) < actors.size()) {
            actors[static_cast<std::size_t>(a.id)]["characterName"] = a.characterName;
            actors[static_cast<std::size_t>(a.id)]["characterIndex"] = a.characterIndex;
            actors[static_cast<std::size_t>(a.id)]["faceName"] = a.faceName;
            actors[static_cast<std::size_t>(a.id)]["faceIndex"] = a.faceIndex;
        }
        return;
    }
    case 324: { auto& a = actorState(intAt(p, 0)); a.nickname = stringAt(p, 1); return; }
    case 325: { auto& a = actorState(intAt(p, 0)); a.profile = stringAt(p, 1); return; }
    case 121: {
        const int from = intAt(p, 0), to = intAt(p, 1), operation = intAt(p, 2);
        for (int id = from; id <= to && id - from < 10000; ++id)
            setSwitchValue(id, operation == 0);
        return;
    }
    case 122: {
        const int from = intAt(p, 0), to = intAt(p, 1), operation = intAt(p, 2), operandType = intAt(p, 3);
        int value = intAt(p, 4);
        if (operandType == 1) value = variableValue(value);
        else if (operandType == 2) value = 0; // Each variable rolls independently below, as MV does.
        else if (operandType == 3) value = gameDataOperand(p, runner.eventId);
        else if (operandType == 4) {
            const std::string expression = stringAt(p, 4);
            if (expression == "$gameMap._lastSpawnEventId") value = lastSpawnEventId_;
            else if (expression == "$gameMap._lastSpawnEventX") {
                const auto* ev = findRuntimeEvent(lastSpawnEventId_); value = ev ? ev->x() : 0;
            } else if (expression == "$gameMap._lastSpawnEventY") {
                const auto* ev = findRuntimeEvent(lastSpawnEventId_); value = ev ? ev->y() : 0;
            } else if (expression.find("$gamePlayer.x") != std::string::npos) value = playerX_;
            else if (expression.find("$gamePlayer.y") != std::string::npos) value = playerY_;
            else value = static_cast<int>(std::strtod(expression.c_str(), nullptr));
        }
        for (int id = from; id <= to && id - from < 10000; ++id) {
            if(operandType==2)value=randomRange(intAt(p,4),intAt(p,5));
            int current = variableValue(id);
            switch (operation) {
            case 0: current = value; break;
            case 1: current += value; break;
            case 2: current -= value; break;
            case 3: current *= value; break;
            case 4: if (value) current /= value; break;
            case 5: if (value) current %= value; break;
            default: break;
            }
            setVariableValue(id, current);
        }
        return;
    }
    case 123: {
        const int contextMapId = runner.mapId > 0 ? runner.mapId : map_.id;
        const std::string key = selfKey(contextMapId, runner.eventId, stringAt(p, 0, "A"));
        setSelfSwitchValue(key, intAt(p, 1) == 0); return;
    }
    case 132: pluginState_["battleBgm"] = arrayAt(p, 0); return;
    case 133: pluginState_["victoryMe"] = arrayAt(p, 0); return;
    case 134: saveEnabled_ = intAt(p, 0) != 0; pluginState_["saveEnabled"] = saveEnabled_; return;
    case 135: menuEnabled_ = intAt(p, 0) != 0; pluginState_["menuEnabled"] = menuEnabled_; return;
    case 136: encountersEnabled_ = intAt(p, 0) != 0; pluginState_["encountersEnabled"] = encountersEnabled_; return;
    case 137: formationEnabled_ = intAt(p, 0) != 0; pluginState_["formationEnabled"] = formationEnabled_; return;
    case 138: pluginState_["windowTone"] = arrayAt(p, 0); return;
    case 139: pluginState_["defeatMe"] = arrayAt(p, 0); return;
    case 140: pluginState_["vehicleBgm"][std::to_string(intAt(p, 0))] = arrayAt(p, 1); return;
    case 201: {
        const int mode = intAt(p, 0);
        int mapId = intAt(p, 1), x = intAt(p, 2), y = intAt(p, 3), dir = intAt(p, 4);
        // MV command201's sixth parameter selects black, white, or no transfer fade.
        const int fadeType = intAt(p, 5, 0);
        if (mode == 1) { mapId = variableValue(mapId); x = variableValue(x); y = variableValue(y); }
        if (dir == 0) dir = playerDirection_;
        if (mapId > 0) {
            pendingTransfer_ = PendingTransfer{mapId, x, y, dir, fadeType};
            if (fadeType == 0 || fadeType == 1) {
                Json& screen = pluginState_["screen"];
                const auto& tone = arrayValue(screen,"tone");
                const bool whiteDayHandoff = fadeType == 1 && (mapId == 129 || map_.id == 129) &&
                    tone.size() >= 3 && intAt(tone,0) == 255 && intAt(tone,1) == 255 && intAt(tone,2) == 255;
                // The day events have already tinted the scene fully white.
                // Transfer under that cover, then reveal the destination once.
                startScreenFade(screen, 255.0, whiteDayHandoff ? 0 : 24, fadeType);
                if (whiteDayHandoff) {
                    screen["fadeAlpha"] = 255;
                    screen["tone"] = Json::array({0,0,0,0});
                    screen["toneRemaining"] = 0;
                    screen.erase("toneStart");screen.erase("toneTarget");
                }
            }
            // MV command201 waits for the transfer, then resumes this interpreter list.
            // This authored falling-scene controller has a reveal sequence
            // after its transfer. Preserve that continuation as foreground work
            // so it can show the player and finish the white fade before input.
            if(runner.parallel && map_.id==162 && runner.eventId==86 && mapId==143) {
                runner.parallel=false;runner.waitingForTransfer=true;
            } else if (runner.parallel) runner.active = false;
            else runner.waitingForTransfer = true;
        }
        return;
    }
    case 203: { // Set event/player location.
        const int characterId = intAt(p, 0), mode = intAt(p, 1);
        int x = intAt(p, 2), y = intAt(p, 3);
        const int direction = intAt(p, 4);
        // MV Game_Interpreter.character(): negative IDs select the player,
        // zero selects this event, and positive IDs select a specific event.
        const bool targetIsPlayer = characterId < 0;
        const int targetEventId = characterId == 0 ? runner.eventId : characterId;
        MapEvent* targetEvent = targetIsPlayer ? nullptr : findRuntimeEvent(targetEventId);
        const auto applyFacing=[&] {
            if(direction<=0)return;
            if(targetIsPlayer) {
                if(!jBool(pluginState_,"playerDirectionFix",false))playerDirection_=direction;
            } else if(targetEvent) {
                const Json* page=selectedPage(*targetEvent);
                if(!jBool(targetEvent->data,"_routeDirectionFix",page && jBool(*page,"directionFix")))
                    targetEvent->direction=direction;
            }
        };
        if (mode == 1) { x = variableValue(x); y = variableValue(y); }
        if (mode == 2) {
            const int otherCharacterId = x;
            const bool otherIsPlayer = otherCharacterId < 0;
            const int otherEventId = otherCharacterId == 0 ? runner.eventId : otherCharacterId;
            MapEvent* otherEvent = otherIsPlayer ? nullptr : findRuntimeEvent(otherEventId);
            if ((!targetIsPlayer && !targetEvent) || (!otherIsPlayer && !otherEvent) ||
                (targetIsPlayer && otherIsPlayer)) return;
            const int targetX = targetIsPlayer ? playerX_ : targetEvent->x();
            const int targetY = targetIsPlayer ? playerY_ : targetEvent->y();
            const int otherX = otherIsPlayer ? playerX_ : otherEvent->x();
            const int otherY = otherIsPlayer ? playerY_ : otherEvent->y();
            if (targetIsPlayer) {
                playerX_ = otherX;
                playerY_ = otherY;
                playerMotionActive_ = false;
                playerMotionFromX_ = playerX_;
                playerMotionFromY_ = playerY_;
                playerMotionElapsed_ = playerMotionDuration_ = 0.0;
                playerAnimationAccumulator_ = 0.0;
                playerPattern_ = 1;
                playerSprintAnimationActive_ = false;
            } else {
                targetEvent->setPosition(otherX, otherY);
                saveEventLocation(*targetEvent);
            }
            if (otherIsPlayer) {
                playerX_ = targetX;
                playerY_ = targetY;
                playerMotionActive_ = false;
                playerMotionFromX_ = playerX_;
                playerMotionFromY_ = playerY_;
                playerMotionElapsed_ = playerMotionDuration_ = 0.0;
                playerAnimationAccumulator_ = 0.0;
                playerPattern_ = 1;
                playerSprintAnimationActive_ = false;
            } else {
                otherEvent->setPosition(targetX, targetY);
                saveEventLocation(*otherEvent);
            }
            applyFacing();
            refreshPartyFollowers();
            return;
        }
        if (targetIsPlayer) {
            playerX_ = std::clamp(x, 0, map_.width - 1); playerY_ = std::clamp(y, 0, map_.height - 1);
            playerMotionActive_ = false;
            playerMotionFromX_ = playerX_; playerMotionFromY_ = playerY_;
            playerMotionElapsed_ = playerMotionDuration_ = 0.0;
            playerAnimationAccumulator_ = 0.0;
            playerPattern_ = 1;
            playerSprintAnimationActive_ = false;
            applyFacing();
            refreshPartyFollowers();
        } else if (targetEvent) {
            targetEvent->setPosition(x, y);
            applyFacing();
            saveEventLocation(*targetEvent);
        }
        return;
    }
    case 204: { // Scroll map viewport using MV's speed curve.
        mapScrollDirection_ = intAt(p, 0, 2);
        mapScrollRemaining_ = std::max(0, intAt(p, 1)) * 48.0;
        mapScrollSpeed_ = std::clamp(intAt(p, 2, 4), 1, 6);
        bool wait = false; try { wait = arrayAt(p, 3).get<bool>(); } catch (...) {}
        if (wait && mapScrollRemaining_ > 0.0) {
            const double pixelsPerFrame = std::pow(2.0, mapScrollSpeed_) / 256.0 * 48.0;
            const int durationFrames = std::max(1, static_cast<int>(std::ceil(mapScrollRemaining_ / pixelsPerFrame)));
            runner.waitSeconds = std::max(runner.waitSeconds, mvFramesToSeconds(durationFrames));
        }
        return;
    }
    case 205: { // Set movement route; supports both player and event targets.
        // MV refreshes pending switch/page changes before assigning the route.
        // Otherwise the later page setup cancels the route just assigned to
        // the rat, Levi, and other characters whose pose changes first.
        refreshEventPages();
        const int characterId = intAt(p, 0);
        const Json& route = arrayAt(p, 1);
        const int targetId = characterId < 0 ? 0 : characterId == 0 ? runner.eventId : characterId;
        if (characterId < 0) {
            playerMoveRoute_ = route; playerRouteIndex_ = 0; playerRouteWaitSeconds_ = 0.0;
            playerRouteMoveAccumulator_ = 0.0; playerRouteActive_ = true;
        } else if (auto* ev = findRuntimeEvent(targetId)) {
            if (!ev->forcedRouteActive) ev->originalRouteIndex = ev->routeIndex;
            ev->forcedRoute = route; ev->routeIndex = 0; ev->routeWaitSeconds = 0.0; ev->forcedRouteActive = true;
        } else return;
        if (jBool(route, "wait")) { runner.waitingForMoveRoute = true; runner.moveRouteEventId = targetId; }
        return;
    }
    case 210: { // Wait for the current interpreter's forced route.
        runner.waitingForMoveRoute = true;
        runner.moveRouteEventId = runner.eventId;
        return;
    }
    case 211: pluginState_["playerTransparent"] = intAt(p, 0) == 0 || (map_.id==143 && !mode7Demo_); return;
    case 212: {
        const int characterId = intAt(p, 0);
        double x = 0.0;
        double y = 0.0;
        int targetIndex = -1;
        if (characterId < 0) {
            x = playerRenderX();
            y = playerRenderY();
        } else {
            const int eventId = characterId == 0 ? runner.eventId : characterId;
            const MapEvent* character = findRuntimeEvent(eventId);
            if (!character) return;
            x = character->renderX();
            y = character->renderY();
            targetIndex = eventId;
        }
        const std::string context = "Show Animation command on map " +
            std::to_string(runner.mapId) + ", event " +
            std::to_string(runner.eventId);
        const std::uint64_t serial = startAnimation(intAt(p, 1), false,
            false, targetIndex, x, y, false, 0.0, context);
        if (serial != 0 && arrayAt(p, 2).is_boolean() &&
            arrayAt(p, 2).get<bool>()) {
            runner.waitingForAnimation = true;
            runner.animationSerial = serial;
        }
        return;
    }
    case 213: {
        Json balloon; balloon["character"] = intAt(p, 0); balloon["balloonId"] = intAt(p, 1);
        try { balloon["wait"] = arrayAt(p, 2).get<bool>(); } catch (...) {}
        pluginState_["balloons"].push_back(std::move(balloon)); return;
    }
    case 216: pluginState_["followersVisible"] = intAt(p, 0) == 0; return;
    case 217: pluginState_["gatherFollowers"] = true; return;
    case 214: { // Erase the current event until the map is reloaded.
        if (auto* ev = findRuntimeEvent(runner.eventId)) ev->active = false;
        return;
    }
    case 221: case 222: {
        Json& screen = pluginState_["screen"];
        startScreenFade(screen, code == 221 ? 255.0 : 0.0, 24, 0);
        // MV command221/222 suspend the interpreter for fadeSpeed() frames.
        runner.waitSeconds = std::max(runner.waitSeconds, mvFramesToSeconds(24));
        return;
    }
    case 223: {
        Json& screen = pluginState_["screen"];
        const Json target = arrayAt(p, 0);
        int duration = std::max(0, intAt(p, 1));
        if (dayTitleActive() && intAt(target,0)==255 && intAt(target,1)==255 && intAt(target,2)==255) {
            pluginState_["dayTitle"] = Json{{"frames",0.0},{"leaving",true}};
            duration = std::max(duration,24);
        }
        Json zeroTone = Json::array();
        zeroTone.push_back(0); zeroTone.push_back(0); zeroTone.push_back(0); zeroTone.push_back(0);
        screen["toneStart"] = objectValue(screen, "tone", zeroTone);
        screen["toneTarget"] = target;
        screen["toneDuration"] = duration;
        screen["toneRemaining"] = duration;
        if (duration == 0) screen["tone"] = target;
        if (duration == 0) updateRitualCentering();
        bool wait = false; try { wait = arrayAt(p, 2).get<bool>(); } catch (...) {}
        if (wait && duration > 0) runner.waitSeconds = std::max(runner.waitSeconds, mvFramesToSeconds(duration));
        return;
    }
    case 224: {
        Json& screen = pluginState_["screen"];
        screen["flash"] = arrayAt(p, 0);
        screen["flashDuration"] = intAt(p, 1);
        screen["flashRemaining"] = std::max(0, intAt(p, 1));
        bool wait = false; try { wait = arrayAt(p, 2).get<bool>(); } catch (...) {}
        if (wait) runner.waitSeconds = mvFramesToSeconds(std::max(1, intAt(p, 1)));
        return;
    }
    case 225: {
        pluginState_["screen"]["shake"] = Json{{"power", intAt(p, 0)}, {"speed", intAt(p, 1)}, {"duration", intAt(p, 2)}, {"remaining", std::max(0, intAt(p, 2))}};
        bool wait = false; try { wait = arrayAt(p, 3).get<bool>(); } catch (...) {}
        if (wait) runner.waitSeconds = mvFramesToSeconds(std::max(1, intAt(p, 2)));
        return;
    }
    case 230: { // Wait for N frames (MV command 230).
        runner.waitSeconds = std::max(runner.waitSeconds, mvFramesToSeconds(std::max(0, intAt(p, 0))));
        return;
    }
    case 231: {
        const int id = intAt(p, 0); int x = intAt(p, 4), y = intAt(p, 5);
        if (intAt(p, 3) != 0) { x = variableValue(x); y = variableValue(y); }
        Json picture; picture["id"] = id; picture["name"] = stringAt(p, 1); picture["origin"] = intAt(p, 2);
        picture["x"] = x; picture["y"] = y; picture["scaleX"] = intAt(p, 6, 100);
        picture["scaleY"] = intAt(p, 7, 100); picture["opacity"] = intAt(p, 8, 255); picture["blendMode"] = intAt(p, 9);
        picture["angle"] = 0.0;
        const std::string name = jString(picture,"name");
        if (!battle_.active && map_.id!=129 && name.size()==5 && name.rfind("day_",0)==0 && name[4]>='1' && name[4]<='3' && !dayTitleActive())
            pluginState_["dayTitle"] = Json{{"mapId",map_.id},{"frames",0.0},{"leaving",false},{"standalone",true}};
        screenPictures()[std::to_string(id)] = std::move(picture); return;
    }
    case 232: {
        const int id = intAt(p, 0); const std::string key = std::to_string(id);
        Json& pictures = screenPictures();
        if (!pictures.contains(key)) return;
        int x = intAt(p, 4), y = intAt(p, 5);
        if (intAt(p, 3) != 0) { x = variableValue(x); y = variableValue(y); }
        Json& picture = pictures[key];
        const Json target = Json{{"x", x}, {"y", y}, {"scaleX", intAt(p, 6, 100)},
            {"scaleY", intAt(p, 7, 100)}, {"opacity", intAt(p, 8, 255)}};
        const int duration = std::max(0, intAt(p, 10));
        if (dayTitleActive() && jBool(objectValue(pluginState_,"dayTitle"),"standalone") &&
            jString(picture,"name").rfind("day_",0)==0 && intAt(p,8)==0) {
            pluginState_["dayTitle"]["leaving"]=true;
            pluginState_["dayTitle"]["frames"]=0.0;
            pluginState_["dayTitle"]["delay"]=std::max(0,duration-24);
        }
        picture["origin"] = intAt(p, 2);
        picture["blendMode"] = intAt(p, 9);
        picture["moveDuration"] = duration; picture["moveWait"] = false;
        try { picture["moveWait"] = arrayAt(p, 11).get<bool>(); } catch (...) {}
        if (duration > 0) {
            Json start = Json::object();
            for (const char* field : {"x", "y", "scaleX", "scaleY", "opacity"}) start[field] = objectValue(picture, field, target[field]);
            picture["_moveStart"] = std::move(start);
            picture["_moveTarget"] = target;
            picture["_moveDuration"] = duration;
            picture["_moveRemaining"] = duration;
        } else {
            for (auto it = target.begin(); it != target.end(); ++it) picture[it.key()] = it.value();
            picture.erase("_moveStart"); picture.erase("_moveTarget");
            picture.erase("_moveDuration"); picture.erase("_moveRemaining");
        }
        if (picture["moveWait"].get<bool>() && duration > 0) runner.waitSeconds = mvFramesToSeconds(std::max(1, duration));
        return;
    }
    case 233: {
        const std::string key = std::to_string(intAt(p, 0));
        Json& pictures = screenPictures();
        if (pictures.contains(key)) pictures[key]["rotationSpeed"] = intAt(p, 1);
        return;
    }
    case 234: {
        const std::string key = std::to_string(intAt(p, 0));
        Json& pictures = screenPictures();
        if (pictures.contains(key)) {
            auto& picture = pictures[key];
            const auto& target = arrayAt(p, 1);
            const int duration = std::max(0, intAt(p, 2));
            if (duration > 0) {
                if (!picture.contains("tone")) picture["tone"] = Json::array({0, 0, 0, 0});
                picture["toneTarget"] = target;
            } else {
                picture["tone"] = target;
                picture.erase("toneTarget");
            }
            picture["toneDuration"] = duration;
            bool wait = false; try { wait = arrayAt(p, 3).get<bool>(); } catch (...) {}
            if (wait) runner.waitSeconds = mvFramesToSeconds(std::max(1, intAt(p, 2)));
        }
        return;
    }
    case 235: {
        auto& pictures = screenPictures();
        pictures.erase(std::to_string(intAt(p, 0)));
        return;
    }
    case 236: {
        pluginState_["weather"] = Json{{"type", stringAt(p, 0)}, {"power", intAt(p, 1)}, {"duration", intAt(p, 2)}};
        bool wait = false; try { wait = arrayAt(p, 3).get<bool>(); } catch (...) {}
        if (wait) runner.waitSeconds = mvFramesToSeconds(std::max(1, intAt(p, 2)));
        return;
    }
    case 241: case 245: case 249: case 250: {
        const Json& audio = arrayAt(p, 0);
        const std::string name = jString(audio, "name");
        const std::string category = code == 241 ? "bgm" : code == 245 ? "bgs" : code == 249 ? "me" : "se";
        if (code == 241) pluginState_["currentBgm"] = audio;
        if (code == 245) pluginState_["currentBgs"] = audio;
        if (!name.empty() || code != 250) {
            AudioCue cue;
            cue.category = category;
            cue.name = name;
            cue.volume = std::clamp(jInt(audio, "volume", 90), 0, 100);
            cue.pitch = std::clamp(jInt(audio, "pitch", 100), 50, 150);
            cue.pan = std::clamp(jInt(audio, "pan", 0), -100, 100);
            cue.synchronizeStart = code == 250 && frame.pc < frame.list.size() &&
                jInt(frame.list[frame.pc],"code") == 230 && intAt(frame.list[frame.pc]["parameters"],0)>0;
            if (name.empty()) cue.action = "stop";
            audioCues_.push_back(std::move(cue));
        }
        return;
    }
    case 261: {
        const std::string name=stringAt(p,0);
        if(name.empty())return;
        if(videoActive_) {--frame.pc;runner.waitingForVideo=videoSerial_;return;}
        videoName_=name;videoActive_=true;++videoSerial_;
        runner.waitingForVideo=videoSerial_;return;
    }
    case 281: pluginState_["mapNameDisplay"] = intAt(p,0) == 0; return;
    case 243: pluginState_["savedBgm"] = objectValue(pluginState_, "currentBgm"); return;
    case 244: {
        const Json& saved = pluginState_["savedBgm"];
        if (saved.is_object()) {
            AudioCue cue;
            cue.category = "bgm";
            cue.name = jString(saved, "name");
            cue.volume = jInt(saved, "volume", 90);
            cue.pitch = jInt(saved, "pitch", 100);
            cue.pan = jInt(saved, "pan");
            if (cue.name.empty()) cue.action = "stop";
            pluginState_["currentBgm"]=saved;
            audioCues_.push_back(std::move(cue));
        }
        return;
    }
    case 242: case 246: {
        AudioCue cue;
        cue.action = "fade";
        cue.category = code == 242 ? "bgm" : "bgs";
        cue.durationSeconds = std::max(0.0, static_cast<double>(intAt(p, 0)));
        audioCues_.push_back(std::move(cue));
        return;
    }
    case 251: {
        AudioCue cue; cue.action = "stop"; cue.category = "se"; audioCues_.push_back(std::move(cue));
        return;
    }
    case 282: {
        const int id = intAt(p, 0); map_.tilesetId = id;
        const auto& tileset = arrayAt(tilesets_, static_cast<std::size_t>(std::max(0, id)));
        map_.tilesetFlags.clear();
        if (tileset["flags"].is_array()) for (const auto& f : tileset["flags"]) { try { map_.tilesetFlags.push_back(f.get<int>()); } catch (...) { map_.tilesetFlags.push_back(0); } }
        return;
    }
    case 283: pluginState_["battlebacks"] = Json{{"back1", stringAt(p, 0)}, {"back2", stringAt(p, 1)}}; return;
    case 284: {
        map_.raw["parallaxName"] = stringAt(p, 0); map_.raw["parallaxLoopX"] = intAt(p, 1) != 0; map_.raw["parallaxLoopY"] = intAt(p, 2) != 0;
        map_.raw["parallaxSx"] = intAt(p, 3); map_.raw["parallaxSy"] = intAt(p, 4); return;
    }
    case 285: {
        // RPG Maker MV: [variableId, infoType, designationMode, x, y].
        int x = intAt(p, 3), y = intAt(p, 4);
        if (intAt(p, 2) != 0) { x = variableValue(x); y = variableValue(y); }
        const int infoType = intAt(p, 1);
        int result = 0;
        if (map_.valid(x, y)) {
            if (infoType == 0) {
                for (int z = 3; z >= 0; --z) { const int tileId = map_.tile(x, y, z); if (tileId > 0 && static_cast<std::size_t>(tileId) < map_.tilesetFlags.size()) { result = (map_.tilesetFlags[static_cast<std::size_t>(tileId)] >> 12) & 0x0f; break; } }
            } else if (infoType == 1) {
                for (const auto& ev : map_.runtimeEvents) if (ev.active && ev.x() == x && ev.y() == y) { result = ev.id(); break; }
            } else if (infoType >= 2 && infoType <= 5) result = map_.tile(x, y, infoType - 2);
            else if (infoType >= 6) { const int regionTile = map_.tile(x, y, 5); result = regionTile >= 0x1000 ? regionTile - 0x1000 : 0; }
        }
        setVariableValue(intAt(p, 0), result); return;
    }
    case 351:
        if (!battle_.active) {menuPage_=MenuPage::Root;menuSelection_=0;menuStage_=0;}
        return;
    case 352:
        if (!battle_.active) openSaveScene(true);
        return;
    case 353:
        startGameOver();
        return;
    case 354:
        if (preTitleActive_) {
            // SceneManager applies MV's scene change on the following update.
            // Present the completed warning fade before drawing the title.
            preTitleReturnPending_ = true;
            pluginState_["pictures"] = Json::object();
            pluginState_["screen"]["fadeAlpha"] = 255;
            return;
        }
        preTitleActive_ = false;
        titleScreenActive_ = true;
        titleSelection_ = 0;
        playTitleBgm();
        addDiagnostic("Title screen requested.");
        return;
    case 303: { // Name input processing for an actor.
        dialogue_ = Dialogue{}; dialogue_.visible = true; dialogue_.inputMode = true;
        dialogue_.inputActorId = std::max(1, intAt(p, 0)); dialogue_.inputMaxLength = std::clamp(intAt(p, 1, 12), 1, 16);
        dialogue_.lines = {"Enter a name (" + std::to_string(dialogue_.inputMaxLength) + " characters):"};
        const ActorRuntime& actor = actorState(dialogue_.inputActorId);
        dialogue_.inputText = actor.name;
        dialogue_.inputText = limitedInputText(dialogue_.inputText, dialogue_.inputMaxLength);
        dialogue_.ownerRunner = runner.serial;
        return;
    }
    case 301: {
        if (battle_.active) return;
        int troopId = 0;
        const int designation = intAt(p, 0);
        if (designation == 0) {
            troopId = intAt(p, 1);
        } else if (designation == 1) {
            troopId = variableValue(intAt(p, 1));
        } else {
            const Json& encounters = objectValue(map_.raw, "encounterList");
            int totalWeight = 0;
            for (const Json& encounter : encounters)
                totalWeight += std::max(0, jInt(encounter, "weight"));
            if (totalWeight > 0) {
                int roll = randomInt(totalWeight);
                for (const Json& encounter : encounters) {
                    roll -= std::max(0, jInt(encounter, "weight"));
                    if (roll < 0) {
                        troopId = jInt(encounter, "troopId");
                        break;
                    }
                }
            }
        }
        startBattle(runner, troopId, intAt(p, 2) != 0, intAt(p, 3) != 0);
        return;
    }
    case 601:
        if (runner.battleResult != 0) frame.pc = skipBattleBranch(frame.list, frame.pc, indent);
        return;
    case 602:
        if (runner.battleResult != 1) frame.pc = skipBattleBranch(frame.list, frame.pc, indent);
        return;
    case 603:
        if (runner.battleResult != 2) frame.pc = skipBattleBranch(frame.list, frame.pc, indent);
        return;
    case 604:
        return;
    case 331:
    case 332: {
        if (!battle_.active) {
            addDiagnostic("Enemy HP/MP command used outside battle on map " +
                std::to_string(runner.mapId) + ".");
            return;
        }
        const int targetIndex = intAt(p, 0, -1);
        const int operation = intAt(p, 1);
        const int operandType = intAt(p, 2);
        const int operand = intAt(p, 3);
        const long long rawValue = operandType == 0 ? operand : variableValue(operand);
        const long long value = operation == 0 ? rawValue : -rawValue;
        const Json& allowDeathValue = arrayAt(p, 4);
        const bool allowDeath = allowDeathValue.is_boolean()
            ? allowDeathValue.get<bool>() : intAt(p, 4) != 0;
        if (targetIndex >= static_cast<int>(battle_.enemies.size())) {
            addDiagnostic("Enemy HP/MP command referenced invalid troop index " +
                std::to_string(targetIndex) + " on map " + std::to_string(runner.mapId) + ".");
            return;
        }
        for (std::size_t i = 0; i < battle_.enemies.size(); ++i) {
            if (targetIndex >= 0 && static_cast<int>(i) != targetIndex) continue;
            BattleEnemy& enemy = battle_.enemies[i];
            if (code == 331) {
                if (enemy.hp <= 0) continue;
                const long long nextHp = static_cast<long long>(enemy.hp) + value;
                enemy.hp = static_cast<int>(std::clamp(
                    nextHp, static_cast<long long>(allowDeath ? 0 : 1),
                    static_cast<long long>(enemy.maxHp)));
                // MV Game_BattlerBase.deathStateId() returns 1. System.json
                // has no deathStateId field (reading it silently returned 0).
                constexpr int deathStateId = 1;
                if (enemy.hp == 0) enemy.states.insert(deathStateId);
                else enemy.states.erase(deathStateId);
            } else {
                enemy.mp = static_cast<int>(std::clamp(
                    static_cast<long long>(enemy.mp) + value, 0LL,
                    static_cast<long long>(enemy.maxMp)));
            }
        }
        if (code == 331) checkBattleEnd();
        return;
    }
    case 333: {
        if (!battle_.active) {
            addDiagnostic("Change Enemy State command used outside battle on map " +
                std::to_string(runner.mapId) + ".");
            return;
        }
        const int targetIndex = intAt(p, 0, -1);
        const int operation = intAt(p, 1);
        const int stateId = intAt(p, 2);
        constexpr int deathStateId = 1;
        if (targetIndex >= static_cast<int>(battle_.enemies.size())) {
            addDiagnostic("Change Enemy State command referenced invalid troop index " +
                std::to_string(targetIndex) + " on map " + std::to_string(runner.mapId) + ".");
            return;
        }
        for (std::size_t i = 0; i < battle_.enemies.size(); ++i) {
            if (targetIndex >= 0 && static_cast<int>(i) != targetIndex) continue;
            if (operation == 0) {
                battle_.enemies[i].states.insert(stateId);
                if (stateId == deathStateId) battle_.enemies[i].hp = 0;
            } else {
                battle_.enemies[i].states.erase(stateId);
                if (stateId == deathStateId && battle_.enemies[i].hp <= 0)
                    battle_.enemies[i].hp = 1;
            }
        }
        checkBattleEnd();
        return;
    }
    case 334:
    case 335:
    case 336: {
        if (!battle_.active) {
            addDiagnostic("Enemy battle command " + std::to_string(code) +
                " used outside battle on map " + std::to_string(runner.mapId) + ".");
            return;
        }
        const int targetIndex = intAt(p, 0, -1);
        if (targetIndex >= static_cast<int>(battle_.enemies.size())) {
            addDiagnostic("Enemy battle command " + std::to_string(code) +
                " referenced invalid troop index " + std::to_string(targetIndex) +
                " on map " + std::to_string(runner.mapId) + ".");
            return;
        }
        for (std::size_t i = 0; i < battle_.enemies.size(); ++i) {
            if (targetIndex >= 0 && static_cast<int>(i) != targetIndex) continue;
            BattleEnemy& enemy = battle_.enemies[i];
            if (code == 334) {
                enemy.hp = enemy.maxHp;
                enemy.mp = enemy.maxMp;
                enemy.states.clear();
            } else if (code == 335) {
                enemy.hidden = false;
            } else {
                const int newEnemyId = intAt(p, 1);
                const Json& newEnemy = arrayAt(database("Enemies"),
                    static_cast<std::size_t>(std::max(0, newEnemyId)));
                if (!newEnemy.is_object()) {
                    addDiagnostic("Enemy Transform command referenced invalid enemy " +
                        std::to_string(newEnemyId) + " on map " +
                        std::to_string(runner.mapId) + ".");
                    continue;
                }
                enemy.enemyId = newEnemyId;
                enemy.maxHp = std::max(1, intAt(objectValue(newEnemy, "params"), 0));
                enemy.maxMp = std::max(0, intAt(objectValue(newEnemy, "params"), 1));
                enemy.hp = std::clamp(enemy.hp, 0, enemy.maxHp);
                enemy.mp = std::clamp(enemy.mp, 0, enemy.maxMp);
            }
        }
        if (code != 335) checkBattleEnd();
        return;
    }
    case 337: {
        if (!battle_.active) {
            addDiagnostic("Show Battle Animation command used outside battle on map " +
                std::to_string(runner.mapId) + ".");
            return;
        }
        const int animationId = intAt(p, 1);
        const Json& allParameter = arrayAt(p, 2);
        const bool allEnemies = allParameter.is_boolean() && allParameter.get<bool>();
        const int enemyId = intAt(p, 0, -1);
        for (std::size_t i = 0; i < battle_.enemies.size(); ++i) {
            const BattleEnemy& enemy = battle_.enemies[i];
            if (enemy.hidden || enemy.escaped || enemy.hp <= 0) continue;
            if (!allEnemies && enemyId >= 0 &&
                static_cast<int>(i) != enemyId) continue;
            startAnimation(animationId, true, true, static_cast<int>(i),
                0.0, 0.0, false, 0.0,
                "Show Battle Animation command on map " +
                    std::to_string(runner.mapId) + ", event " +
                    std::to_string(runner.eventId));
            const Json& animation = arrayAt(database("Animations"),
                static_cast<std::size_t>(std::max(0, animationId)));
            if (jInt(animation, "position") == 3) break;
        }
        return;
    }
    case 339: {
        if (!battle_.active) {
            addDiagnostic("Force Action command used outside battle on map " +
                std::to_string(runner.mapId) + ".");
            return;
        }
        const int battlerType = intAt(p, 0);
        const int battlerIndex = intAt(p, 1);
        const int skillId = intAt(p, 2);
        const int targetIndex = intAt(p, 3);
        BattleAction forced;
        forced.skillId = skillId;
        forced.targetIndex = targetIndex;
        if (battlerType == 0) {
            if (battlerIndex < 0 || static_cast<std::size_t>(battlerIndex) >= battle_.enemies.size()) return;
            forced.enemy = true;
            forced.subjectIndex = battlerIndex;
        } else {
            forced.actorId = battlerIndex;
        }
        // MV's command339 waits for the entire forced action, including its
        // finish common event. Do not advance the troop page through its text.
        runner.forcedActionSerial = nextRunnerSerial_;
        battle_.forcedAction = true;
        resolveBattleAction(forced, true);
        runner.waitingForForcedAction = battle_.actionPlayback.has_value();
        if (!runner.waitingForForcedAction) battle_.forcedAction = false;
        return;
    }
    case 340:
        if (battle_.active) finishBattle(1);
        else addDiagnostic("Abort Battle command used outside battle on map " +
            std::to_string(runner.mapId) + ".");
        return;
    case 355: {
        std::string script = stringAt(p, 0);
        while (frame.pc < frame.list.size() && jInt(frame.list[frame.pc], "code") == 655) { script += "\n" + stringAt(frame.list[frame.pc]["parameters"], 0); ++frame.pc; }
        executeScript(runner, script); return;
    }
    case 356: executePluginCommand(runner, stringAt(p, 0)); return;
    case 357: {
        const std::string name = stringAt(p, 1);
        if (lower(name).find("choice") != std::string::npos) executePluginCommand(runner, name);
        else addDiagnostic("Plugin command 357 is not registered: " + (name.empty() ? std::string("(unknown)") : name));
        return;
    }
    case 411: { // A true conditional skips its optional ELSE section.
        const std::size_t commandIndex = frame.pc > 0 ? frame.pc - 1 : frame.list.size();
        if (frame.conditionalElseTargets.size() != frame.list.size())
            frame.rebuildControlFlow();
        if (commandIndex < frame.conditionalElseTargets.size()) {
            const std::size_t target = frame.conditionalElseTargets[commandIndex];
            if (target <= frame.list.size()) frame.pc = target;
        }
        return;
    }
    case 413: { // Repeat the current loop from its matching loop-start marker.
        const std::size_t target = jumpToLoopStart(frame.list, frame.pc, indent);
        if (target < frame.list.size()) frame.pc = target;
        else frame.pc = frame.list.size();
        return;
    }
    case 401: case 402: case 403: case 404: case 412: return;
    case 108: case 408: case 505: return;
    default: {
        // Nonessential visual commands are intentionally ignored with a once-only diagnostic.
        if (code != 108 && code != 408 && code != 205 && code != 208 && code != 209 && code != 210 && code != 211 && code != 212 && code != 213 && code != 216 && code != 217 && code != 221 && code != 222 && code != 223 && code != 224 && code != 225 && code != 231 && code != 232 && code != 233 && code != 234 && code != 241 && code != 242 && code != 245 && code != 246 && code != 249 && code != 250 && code != 251 && code != 261 && code != 281 && code != 282 && code != 283 && code != 284 && code != 285 && code != 0) {
            const std::string key = "command-" + std::to_string(code);
            if (diagnosticOnce_.insert(key).second) addDiagnostic("Unhandled MV command code " + std::to_string(code) + "; interpreter continues.");
        }
        return;
    }
    }
}

void Game::executePluginCommand(EventRunner& runner, const std::string& command) {
    std::istringstream input(command);
    std::string head;
    input >> head;
    if (head.empty()) return;
    std::string remainder;
    std::getline(input, remainder);
    const auto first = remainder.find_first_not_of(" \t");
    if (first == std::string::npos) remainder.clear(); else remainder.erase(0, first);
    const std::string cmd = lower(head);
    auto tokenize = [](const std::string& text) {
        std::vector<std::string> result;
        std::string token;
        char quote = 0;
        bool escaped = false;
        for (char ch : text) {
            if (escaped) { token += ch; escaped = false; continue; }
            if (ch == '\\' && quote) { escaped = true; continue; }
            if (quote) {
                if (ch == quote) quote = 0; else token += ch;
            } else if (ch == '\'' || ch == '"') quote = ch;
            else if (std::isspace(static_cast<unsigned char>(ch))) {
                if (!token.empty()) { result.push_back(token); token.clear(); }
            } else token += ch;
        }
        if (!token.empty()) result.push_back(token);
        return result;
    };
    const auto args = tokenize(remainder);
    auto number = [&](std::size_t i, double fallback = 0.0) {
        if (i >= args.size()) return fallback;
        try { return std::stod(args[i]); } catch (...) { return fallback; }
    };
    auto& state = pluginState_;
    auto ensureStateObject = [&](const char* key) -> Json& { return ensureObject(state, key); };
    if (cmd == "enablefootsteps" || cmd == "disablefootsteps") {
        pluginState_["footstepsEnabled"] = cmd == "enablefootsteps";
    } else if (cmd == "resetalleventlocations") {
        resetEventLocations();
    } else if (cmd.rfind("galv.lg.blayer(", 0) == 0) {
        static const std::regex removeLayer(R"(Galv\.LG\.bLayer\(\s*(\d+)\s*\)\s*;?)", std::regex::icase);
        std::smatch match;
        if (std::regex_match(command, match, removeLayer)) ensureStateObject("battleLayers").erase(std::to_string(std::stoi(match[1])));
        else executeScript(runner, command);
    } else if (cmd == "disable_choice" && !args.empty()) {
        try { disabledChoices_.insert(std::stoi(args[0])); } catch (...) {}
    } else if (cmd == "choice_text" && args.size() >= 2) {
        try {
            const std::size_t idEnd = remainder.find_first_of(" \t");
            std::string label = idEnd == std::string::npos ? std::string() : remainder.substr(remainder.find_first_not_of(" \t", idEnd));
            if (label.size() >= 2 && ((label.front() == '"' && label.back() == '"') || (label.front() == '\'' && label.back() == '\''))) label = label.substr(1, label.size() - 2);
            choiceTextOverrides_[std::stoi(args[0])] = label;
        } catch (...) {}
    } else if (cmd == "gabtext") {
        runner.pendingGabText = remainder;
    } else if (cmd == "showgab" || cmd == "forcegab") {
        if (battle_.active) {
            queueBattleGab(runner.pendingGabText, cmd == "forcegab");
            runner.pendingGabText.clear();
        } else {
            queueMapGab(runner.pendingGabText,cmd=="forcegab");
            runner.pendingGabText.clear();
        }
    } else if (cmd == "cleargab") {
        if (battle_.active) {
            battle_.gabQueue.clear();
            battle_.gabFramesRemaining = 0.0;
            battle_.gabCurrentValid = false;
            // Preserve the current drawing while it fades, as Window_Gab does.
            runner.pendingGabText.clear();
        } else {
            mapGabQueue_.clear();mapGabFramesRemaining_=0;mapGabCurrentValid_=false;
            runner.pendingGabText.clear();
        }
    } else if (cmd == "waitforgab") {
        runner.waitingForGab = gabVisible() || (battle_.active ? !battle_.gabQueue.empty() : !mapGabQueue_.empty());
    } else if (cmd == "disabledashing") {
        dashingEnabled_ = false; state["dashingEnabled"] = false;
    } else if (cmd == "enabledashing") {
        dashingEnabled_ = true; state["dashingEnabled"] = true;
    } else if (cmd == "switchbutton") {
        state["switchButton"] = args.empty() ? "All" : args[0];
    } else if (cmd == "layer" || cmd == "layer_s") {
        if (args.empty()) return;
        if (lower(args[0]) == "refresh") { state["layerRefreshRequested"] = true; }
        else if (lower(args[0]) == "remove") {
            const int mapId = static_cast<int>(number(1, map_.id));
            const int layerId = static_cast<int>(number(2, 0));
            const std::string key = std::to_string(mapId) + ":" + std::to_string(layerId);
            if (layerId == 0) {
                auto& mapLayers = ensureStateObject("mapLayers");
                for (auto it = mapLayers.begin(); it != mapLayers.end();) {
                    if (it.key().rfind(std::to_string(mapId) + ":", 0) == 0) it = mapLayers.erase(it); else ++it;
                }
            } else {
                auto& mapLayers = ensureStateObject("mapLayers");
                mapLayers.erase(key);
            }
        } else if (args.size() >= 3) {
            const int mapId = static_cast<int>(number(0, map_.id));
            const int layerId = static_cast<int>(number(1));
            const std::string key = std::to_string(mapId) + ":" + std::to_string(layerId);
            Json layer = Json::object();
            layer["mapId"] = mapId; layer["id"] = layerId; layer["graphic"] = args[2];
            if (cmd == "layer") {
                const char* keys[] = {"xspeed", "yspeed", "opacity", "z", "xshift", "yshift", "blend"};
                for (std::size_t i = 0; i < 7; ++i) layer[keys[i]] = number(i + 3);
                layer["static"] = false;
            } else {
                const char* keys[] = {"x", "y", "opacity", "z", "blend", "xa", "ya", "character", "rotate"};
                for (std::size_t i = 0; i < 9; ++i) layer[keys[i]] = number(i + 3);
                layer["static"] = true;
            }
            auto& mapLayers = ensureStateObject("mapLayers");
            mapLayers[key] = std::move(layer);
        }
    } else if (cmd == "visrange") {
        const std::string image = args.empty() ? "X" : args[0];
        state["visibilityRange"] = (image == "X" ? "" : image);
    } else if (cmd == "light" || cmd == "fire") {
        map_.terraxLightingAuthored = true;
        state["fire"]["enabled"] = cmd == "fire";
        if (args.empty()) return;
        const std::string action = lower(args[0]);
        if (action == "on" || action == "off") {
            const std::string id = args.size() > 1 ? args[1] : "all";
            const bool enabled = action == "on";
            state["lighting"]["switches"][id] = enabled;
            state["lighting"]["enabled"] = true;
            // Terrax Lighting also drives self-switch D for the tagged event.
            for (const auto& event : map_.runtimeEvents) {
                const Json& tagged = objectValue(event.data, "_terraLight");
                if (tagged.is_object() && jInt(tagged, "id", 0) == std::atoi(id.c_str()))
                    setSelfSwitchValue(selfKey(map_.id, event.id(), "D"), enabled);
            }
        } else if (action == "color" && args.size() > 2) {
            state["lighting"]["colors"][args[1]] = args[2];
        } else if (action == "radius" || action == "radiusgrow") {
            const double radius = number(1, 300.0);
            const double currentRadius = jDouble(objectValue(state,"lighting"),"radius",terraxPlayerLightRadius_);
            if (radius >= 0.0) {
                state["lighting"][action == "radius" ? "radius" : "radiusTarget"] = radius;
                if (action == "radius") state["lighting"]["radiusTarget"] = radius;
            }
            if (args.size() > 2) state["lighting"]["playerColor"] = args[2];
            if (args.size() > 3 && args[3].size() > 1 && (args[3][0] == 'b' || args[3][0] == 'B')) {
                try { state["lighting"]["brightness"] = std::stod(args[3].substr(1)) / 100.0; } catch (...) {}
            }
            if (action == "radiusgrow" && args.size() > 4) state["lighting"]["radiusGrowTime"] = number(4);
            if (action == "radiusgrow") {
                state["lighting"]["radius"] = currentRadius;
                const double time = args.size()>4 ? number(4) : 0;
                state["lighting"]["radiusSpeed"] = time>0 ? std::max(currentRadius,radius)*0.012/time : std::abs(radius-currentRadius)/500.0;
            }
            state["lighting"]["enabled"] = true;
        } else if (action == "flashlight") {
            const bool on = args.size() > 1 && lower(args[1]) == "on";
            state["flashlight"]["enabled"] = on;
            if (args.size() > 2) state["flashlight"]["width"] = number(2);
            if (args.size() > 3) state["flashlight"]["length"] = number(3);
            if (args.size() > 4) state["flashlight"]["density"] = number(4);
            if (args.size() > 5) state["flashlight"]["color"] = args[5];
        } else if (action == "activate" || action == "deactivate") {
            state["lighting"]["enabled"] = action == "activate";
        } else if (action == "switch" && args.size() > 1 && lower(args[1]) == "reset") {
            state["lighting"]["switches"] = Json::object();
            for (const auto& event : map_.runtimeEvents) {
                const Json& tagged = objectValue(event.data, "_terraLight");
                if (tagged.is_object() && jInt(tagged, "id", 0) > 0)
                    setSelfSwitchValue(selfKey(map_.id, event.id(), "D"), false);
            }
        } else {
            state["lighting"]["parameters"] = args;
        }
    } else if (cmd == "setfire") {
        state["fire"]["radiusShift"] = number(0);
        state["fire"]["colorShift"] = number(1);
    } else if (cmd == "flashlight") {
        state["flashlight"]["enabled"] = !args.empty() && lower(args[0]) == "on";
        state["flashlight"]["parameters"] = args;
    } else if (cmd == "horroreffects") {
        if (args.empty()) return;
        std::size_t index = 0;
        const std::string target = lower(args[index++]);
        std::string targetId = "0";
        if (target == "event" || target == "picture" || target == "actor" || target == "follower" || target == "party" || target == "enemy") {
            if (index < args.size()) targetId = args[index++];
            if (target == "event" && targetId == "0") targetId = std::to_string(runner.eventId);
        }
        const std::string action = index < args.size() ? lower(args[index++]) : "";
        const std::string kind = index < args.size() ? lower(args[index++]) : "";
        Json* effect = nullptr;
        if (target == "event") effect = &state["horror"]["events"][targetId];
        else if (target == "picture") effect = &state["horror"]["pictures"][targetId];
        else if (target == "actor") effect = &state["horror"]["actors"][targetId];
        else if (target == "player") effect = &state["horror"]["player"];
        else if (target == "follower") effect = &state["horror"]["followers"][targetId];
        else if (target == "party") effect = &state["horror"]["party"][targetId];
        else if (target == "enemy" || target == "system" || target == "battle") effect = &state["horror"]["system"];
        else effect = &state["horror"]["screen"];
        if (action == "clear") {
            *effect = Json::object();
        } else if ((action == "create" || action == "remove") && (kind == "noise" || kind == "glitch" || kind == "tv")) {
            (*effect)[kind]["enabled"] = action == "create";
        } else if (action == "change" && index < args.size()) {
            const std::string field = lower(args[index++]);
            const std::string value = index < args.size() ? args[index] : "";
            std::string mapped;
            if (kind == "noise") mapped = field == "rate" ? "rate" : field == "animated" ? "animated" : "";
            else if (kind == "glitch") {
                if (field == "max") mapped = "sliceMax";
                else if (field == "min") mapped = "sliceMin";
                else if (field == "slice") mapped = "slices";
                else if (field == "offset") mapped = "offset";
                else if (field == "animated") mapped = "animated";
                else if (field == "frequency") mapped = "frequency";
                else if (field == "strength") mapped = "strength";
                else if (field == "refresh") mapped = "refresh";
            } else if (kind == "tv") {
                if (field == "thickness") mapped = "lineWidth";
                else if (field == "corner") mapped = "vignetting";
                else if (field == "animated") mapped = "animated";
                else if (field == "speed") mapped = "speed";
            }
            if (!mapped.empty()) {
                if (field == "refresh") (*effect)[kind][mapped] = true;
                else if (field == "animated") (*effect)[kind][mapped] = (lower(value) == "true" || value == "1");
                else {
                    try { (*effect)[kind][mapped] = std::stod(value); }
                    catch (...) { (*effect)[kind][mapped] = value; }
                }
                if (kind == "glitch" && field == "slice") {
                    (*effect)[kind]["sliceMin"] = (*effect)[kind]["slices"];
                    (*effect)[kind]["sliceMax"] = (*effect)[kind]["slices"];
                }
            }
        }
    } else if (cmd == "createfilter") {
        if (args.size() >= 3) {
            auto& filters = ensureStateObject("filters");
            const std::string type = lower(args[1]);
            static const std::map<std::string, Json> defaults{
                {"adjustment", {1,1,1,1,1,1,1,1}}, {"oldfilm", {0.5,0.15,0.3}},
                {"motionblur", {0,0}}, {"zoomblur", {0,0,0,0.1}}, {"rgbsplit", {0,0}},
                {"godray", {30,0.5,2.5,1}}, {"godray-np", {0,0,0.5,2.5,1}},
                {"reflection-m", {0.5,0,20,30,100,1,1}},
            };
            const auto entry = defaults.find(type);
            if (entry == defaults.end()) return;
            const int target = static_cast<int>(number(2));
            const int order = jInt(state, "filterOrder") + 1;
            state["filterOrder"] = order;
            filters[args[0]] = {{"type",type},{"target",target},{"values",entry->second},
                {"order",order},{"mapId",map_.id},{"speed",type == "oldfilm" ? 1.0 : 0.01}};
        }
    } else if (cmd == "setfilter" || cmd == "movefilter" || cmd == "movefilterq") {
        if (!args.empty()) {
            auto& filters = ensureStateObject("filters");
            const std::string id = args[0];
            if (!filters.contains(id)) return;
            auto& filter = filters[id];
            auto& values = filter["values"];
            Json params = Json::array();
            const bool moving = cmd != "setfilter";
            const std::size_t end = moving && args.size() > 1 ? args.size() - 1 : args.size();
            for (std::size_t i = 1; i < end && i <= values.size(); ++i) {
                const auto arg = lower(args[i]);
                if (arg == "x") params.push_back(nullptr);
                else if (arg.size() > 1 && arg[0] == 'v')
                    params.push_back(variableValue(std::atoi(arg.c_str() + 1)));
                else params.push_back(number(i));
            }
            if (!moving) {
                for (std::size_t i = 0; i < params.size(); ++i)
                    if (params[i].is_number()) values[i] = params[i];
                filter.erase("queue");
                filter.erase("transition");
                filter["duration"] = 0;
            } else {
                const double duration = std::max(1.0, number(args.size() - 1, 1.0));
                if (cmd == "movefilterq") {
                    if (!filter.contains("queue")) filter["queue"] = Json::array();
                    filter["queue"].push_back({{"values",std::move(params)},{"duration",duration}});
                } else {
                    filter.erase("queue");
                    filter["transition"] = std::move(params);
                    filter["duration"] = duration;
                }
            }
        }
    } else if (cmd == "enablefilter") {
        if (args.size() >= 2) { const std::string id = args[0]; auto& filters = ensureStateObject("filters"); filters[id]["enabled"] = lower(args[1]) == "true" || args[1] == "1"; }
    } else if (cmd == "setfilterspeed") {
        if (args.size() >= 2) { auto& filters = ensureStateObject("filters"); filters[args[0]]["speed"] = number(1); }
    } else if (cmd == "erasefilteraftermove") {
        if (!args.empty()) { auto& filters = ensureStateObject("filters"); filters[args[0]]["eraseAfterMove"] = true; }
    } else if (cmd == "erasefilter") {
        if (args.empty()) state["filters"] = Json::object();
        else { auto& filters = ensureStateObject("filters"); for (const auto& id : args) filters.erase(id); }
    } else {
        const std::string key = "plugin-" + cmd;
        if (diagnosticOnce_.insert(key).second) addDiagnostic("Plugin command not recognized by dispatcher: " + command);
    }
    (void)runner;
}

void Game::executeScript(EventRunner& runner, const std::string& script) {
    if (script.find('\n') != std::string::npos || script.find(';') != std::string::npos) {
        std::string statement; char quote = 0; bool escaped = false; int depth = 0;
        for (char ch : script) {
            if (escaped) { statement += ch; escaped = false; continue; }
            if (ch == '\\' && quote) { statement += ch; escaped = true; continue; }
            if (quote) { statement += ch; if (ch == quote) quote = 0; continue; }
            if (ch == '\'' || ch == '"') { quote = ch; statement += ch; continue; }
            if (ch == '(' || ch == '[' || ch == '{') ++depth;
            if (ch == ')' || ch == ']' || ch == '}') --depth;
            if ((ch == ';' || ch == '\n') && depth <= 0) {
                if (!statement.empty()) executeScript(runner, statement);
                statement.clear();
            } else statement += ch;
        }
        if (!statement.empty()) executeScript(runner, statement);
        return;
    }
    static const std::regex setSelf(R"(\$gameSelfSwitches\.setValue\(\s*\[\s*(\d+)\s*,\s*(\d+)\s*,\s*[\"']([A-D])[\"']\s*\]\s*,\s*(true|false|1|0)\s*\))");
    static const std::regex actorCharacter(R"(\$gameActors\.actor\(\s*(\d+)\s*\)\.setCharacterImage\(\s*[\"']([^\"']+)[\"']\s*,\s*(\d+)\s*\))");
    static const std::regex actorBattler(R"(\$gameActors\.actor\(\s*(\d+)\s*\)\.setBattlerImage\(\s*[\"']([^\"']+)[\"']\s*\))");
    static const std::regex actorFace(R"(\$gameActors\.actor\(\s*(\d+)\s*\)\.setFaceImage\(\s*[\"']([^\"']+)[\"']\s*,\s*(\d+)\s*\))");
    static const std::regex changeEquip(R"(\$gameActors\.actor\(\s*(\d+)\s*\)\.changeEquipById\(\s*(\d+)\s*,\s*(\d+)\s*\))");
    static const std::regex setMaxHp(R"(\$gameActors\.actor\(\s*(\d+)\s*\)\.setMaxHp\(\s*(\d+)\s*\))");
    static const std::regex moveSpeed(R"(\$gamePlayer\.setMoveSpeed\(\s*([0-9]+(?:\.[0-9]+)?)\s*\))");
    static const std::regex eventMoveSpeed(R"(this\.setMoveSpeed\(\s*([0-9]+(?:\.[0-9]+)?)\s*\))");
    static const std::regex eventPriority(R"(\$gameMap\.event\(\s*(\d+|this\._eventId)\s*\)\.setPriorityType\(\s*([0-2](?:\.\d+)?)\s*\))");
    static const std::regex spawn(R"(Galv\.SPAWN\.event\(\s*(\d+)\s*,\s*([^,]+)\s*,\s*([^,)]+)(?:\s*,\s*(true|false))?\s*\))");
    static const std::regex unspawn(R"(Galv\.SPAWN\.unspawn\(this\))");
    static const std::regex battleLayer(R"(Galv\.LG\.bLayer\(\s*(\d+)\s*,\s*[\"']([^\"']*)[\"']\s*,\s*([-0-9.]+)\s*,\s*([-0-9.]+)\s*,\s*([-0-9.]+)\s*,\s*([-0-9.]+)\s*,\s*([-0-9.]+)\s*\))");
    static const std::regex battleLayerRemove(R"(Galv\.LG\.bLayer\(\s*(\d+)\s*\)\s*;?)");
    static const std::regex zoomTarget(
        R"(Galv\.ZOOM\.target\(\s*(-?\d+)\s*,\s*(-?(?:\d+(?:\.\d*)?|\.\d+))\s*(?:,\s*(\d+)\s*)?\))");
    static const std::regex zoomCenter(
        R"(Galv\.ZOOM\.center\(\s*(-?(?:\d+(?:\.\d*)?|\.\d+))\s*(?:,\s*(\d+)\s*)?\))");
    static const std::regex zoomRestore(R"(Galv\.ZOOM\.restore\(\s*(\d+)?\s*\))");
    static const std::regex saveTitle(R"(TH\.setSaveTitle\(\s*["']([^"']+)["']\s*(?:,\s*(true|false))?\s*\))");
    static const std::regex eventChaseSetting(
        R"(this\._(chaseRange|fleeRange|chaseSpeed|fleeSpeed|sightLock|seePlayer|alertCommonEvent|alertBalloon|alertSound|alertSoundVol|alertSoundPitch|alertSoundPan|returnAfter|returnWait)\s*=\s*(true|false|-?[0-9]+(?:\.[0-9]+)?|["'][^"']*["']))",
        std::regex::icase);
    std::smatch m;
    if (eventChasePluginEnabled_ && std::regex_search(script, m, eventChaseSetting)) {
        if (MapEvent* event = findRuntimeEvent(runner.eventId)) {
            const std::string setting = lower(m[1].str());
            const std::string value = m[2].str();
            const bool booleanValue = lower(value) == "true";
            if (setting == "seeplayer") event->seePlayer = booleanValue;
            else if (setting == "returnafter") event->returnAfter = booleanValue;
            else if (setting == "alertsound") {
                event->alertSound = value.size() >= 2 ? value.substr(1, value.size() - 2) : value;
            } else {
                double numericValue = 0.0;
                try { numericValue = std::stod(value); } catch (...) { return; }
                const int numeric = static_cast<int>(numericValue);
                if (setting == "chaserange") event->chaseRange = std::max(0, numeric);
                else if (setting == "fleerange") event->fleeRange = std::max(0, numeric);
                else if (setting == "chasespeed") event->chaseSpeed = std::clamp(numericValue, 1.0, 6.0);
                else if (setting == "fleespeed") event->fleeSpeed = std::clamp(numericValue, 1.0, 6.0);
                else if (setting == "sightlock") event->sightLock = std::max(0, numeric);
                else if (setting == "alertcommonevent") event->alertCommonEvent = std::max(0, numeric);
                else if (setting == "alertballoon") event->alertBalloon = numeric;
                else if (setting == "alertsoundvol") event->alertSoundVolume = std::clamp(numeric, 0, 100);
                else if (setting == "alertsoundpitch") event->alertSoundPitch = std::clamp(numeric, 50, 150);
                else if (setting == "alertsoundpan") event->alertSoundPan = std::clamp(numeric, -100, 100);
                else if (setting == "returnwait") event->returnWait = std::max(0, numeric);
            }
        }
        return;
    }
    if (std::regex_search(script, m, setSelf)) {
        const bool value = m[4] == "true" || m[4] == "1";
        setSelfSwitchValue(selfKey(std::stoi(m[1]), std::stoi(m[2]), m[3]), value);
        return;
    }
    if (std::regex_search(script, m, actorCharacter)) {
        const int id = std::stoi(m[1]); auto& a = actorState(id);
        a.characterName = m[2].str(); a.characterIndex = std::stoi(m[3]);
        auto& actors = databases_["Actors"];
        if (actors.is_array() && static_cast<std::size_t>(id) < actors.size()) { actors[id]["characterName"] = a.characterName; actors[id]["characterIndex"] = a.characterIndex; }
        return;
    }
    if (std::regex_search(script, m, actorBattler)) { actorState(std::stoi(m[1])).battlerName = m[2].str(); return; }
    if (std::regex_search(script, m, actorFace)) {
        const int id = std::stoi(m[1]); auto& a = actorState(id); a.faceName = m[2].str(); a.faceIndex = std::stoi(m[3]);
        auto& actors = databases_["Actors"];
        if (actors.is_array() && static_cast<std::size_t>(id) < actors.size()) { actors[id]["faceName"] = a.faceName; actors[id]["faceIndex"] = a.faceIndex; }
        return;
    }
    if (std::regex_search(script, m, changeEquip)) {
        const int id = std::stoi(m[1]), etype = std::stoi(m[2]), itemId = std::stoi(m[3]);
        auto& a = actorState(id); const int slot = std::clamp(etype - 1, 0, static_cast<int>(a.equips.size()) - 1);
        const bool weaponSlot = etype == 1;
        const int old = a.equips[static_cast<std::size_t>(slot)];
        if (old > 0) { if (weaponSlot) ++weaponCounts_[old]; else ++armorCounts_[old]; }
        a.equips[static_cast<std::size_t>(slot)] = itemId;
        if (itemId > 0) { if (weaponSlot) weaponCounts_[itemId] = std::max(0, weaponCounts_[itemId] - 1); else armorCounts_[itemId] = std::max(0, armorCounts_[itemId] - 1); }
        return;
    }
    if (std::regex_search(script, m, setMaxHp)) {
        auto& a = actorState(std::stoi(m[1])); a.maxHpOverride = std::max(1, std::stoi(m[2])); a.hp = std::min(a.hp, a.maxHpOverride); return;
    }
    if (std::regex_search(script, m, moveSpeed)) { moveSpeed_ = std::clamp(std::stod(m[1]), 1.0, 6.0); return; }
    if (std::regex_search(script, m, eventMoveSpeed)) {
        if (MapEvent* event = findRuntimeEvent(runner.eventId))
            event->moveSpeed = std::clamp(std::stod(m[1]), 1.0, 6.0);
        return;
    }
    if (std::regex_search(script, m, eventPriority)) {
        const int id = m[1] == "this._eventId" ? runner.eventId : std::stoi(m[1]);
        if (auto* ev = findRuntimeEvent(id)) for (auto& pg : ev->data["pages"]) pg["priorityType"] = std::stod(m[2]);
        return;
    }
    if (std::regex_search(script, m, spawn)) {
        auto parseCoord = [&](const std::string& value, int fallback) {
            if (value.find("$gamePlayer.x") != std::string::npos) return playerX_;
            if (value.find("$gamePlayer.y") != std::string::npos) return playerY_;
            static const std::regex var(R"(\$gameVariables\.value\((\d+)\))");
            std::smatch vm; if (std::regex_search(value, vm, var)) return variableValue(std::stoi(vm[1]));
            try { return static_cast<int>(std::stod(value)); } catch (...) { return fallback; }
        };
        const bool persist = m[4].matched && m[4].str() == "true";
        spawnEvent(std::stoi(m[1]), parseCoord(m[2], playerX_), parseCoord(m[3], playerY_), persist); return;
    }
    if (std::regex_search(script, m, unspawn)) { unspawnEvent(runner.eventId); return; }
    if (script.find("Galv.SPAWN.overlap") != std::string::npos) {
        static const std::regex overlap(R"(Galv\.SPAWN\.overlap\s*=\s*[\"']([^\"']+)[\"'])");
        if (std::regex_search(script, m, overlap)) spawnOverlapMode_ = lower(m[1]);
        return;
    }
    if (std::regex_search(script, m, battleLayerRemove)) { auto& battleLayers = ensureObject(pluginState_, "battleLayers"); battleLayers.erase(std::to_string(std::stoi(m[1]))); return; }
    if (std::regex_search(script, m, battleLayer)) {
        auto& battleLayers = ensureObject(pluginState_, "battleLayers");
        Json layer; layer["id"] = std::stoi(m[1]); layer["graphic"] = m[2].str();
        layer["xspeed"] = std::stod(m[3]); layer["yspeed"] = std::stod(m[4]); layer["opacity"] = std::stod(m[5]);
        layer["z"] = std::stod(m[6]); layer["blend"] = std::stod(m[7]);
        if (layer["graphic"].get<std::string>().empty()) battleLayers.erase(std::to_string(std::stoi(m[1])));
        else battleLayers[std::to_string(std::stoi(m[1]))] = std::move(layer);
        return;
    }
    if (script.find("$gamePlayer.refresh") != std::string::npos) return;
    if (script.find("Galv.SPAWN.overlap") != std::string::npos || script.find("TouchInput.update") != std::string::npos) return;
    if (std::regex_search(script, m, zoomTarget)) {
        const int targetId = std::stoi(m[1]);
        const double scale = std::stod(m[2]);
        const int duration = m[3].matched ? std::stoi(m[3]) : 60;
        constexpr double tileSize = 48.0;
        const int cameraX = map_.loopX()?static_cast<int>(std::lround(playerRenderX()*tileSize+tileSize/2-kRuntimeViewportWidth/2.0+mapDisplayOffsetX_)):clampedCameraOffset(
            map_.width * static_cast<int>(tileSize), kRuntimeViewportWidth,
            playerRenderX() * tileSize + tileSize * 0.5,
            mapDisplayOffsetX_, 0.0);
        const int cameraY = map_.loopY()?static_cast<int>(std::lround(playerRenderY()*tileSize+tileSize/2-kRuntimeViewportHeight/2.0+mapDisplayOffsetY_)):clampedCameraOffset(
            map_.height * static_cast<int>(tileSize), kRuntimeViewportHeight,
            playerRenderY() * tileSize + tileSize * 0.5,
            mapDisplayOffsetY_, 0.0);
        double targetX = 0.0;
        double targetY = 0.0;
        const MapEvent* zoomTarget = targetId > 0
            ? findRuntimeEvent(targetId) : nullptr;
        const auto isHeartbeatCharacterTarget = [](int id) {
            switch (id) {
            case 616: case 618: case 619: case 620:
            case 621: case 623: case 624: case 625:
                return true;
            default:
                return false;
            }
        };
        const bool inHeartbeatCommonEvent =
            runner.commonEventId == 456 || runner.commonEventId == 457 ||
            std::any_of(runner.stack.begin(), runner.stack.end(),
                [](const EventFrame& frame) {
                    return frame.commonEventId == 456 ||
                        frame.commonEventId == 457;
                });
        const bool usePlayerForMissingHeartbeatTarget =
            !zoomTarget && targetId > 0 && inHeartbeatCommonEvent &&
            isHeartbeatCharacterTarget(targetId);
        if (targetId <= 0) {
            targetX = playerRenderX() * tileSize + tileSize * 0.5 - cameraX;
            targetY = playerRenderY() * tileSize + tileSize - cameraY;
        } else if (zoomTarget) {
            targetX = map_.nearX(zoomTarget->renderX(),playerRenderX()) * tileSize + tileSize * 0.5 - cameraX;
            targetY = map_.nearY(zoomTarget->renderY(),playerRenderY()) * tileSize + tileSize - cameraY;
        } else if (usePlayerForMissingHeartbeatTarget) {
            targetX = playerRenderX() * tileSize + tileSize * 0.5 - cameraX;
            targetY = playerRenderY() * tileSize + tileSize - cameraY;
            const std::string key = "heartbeat-zoom-player-fallback-" +
                std::to_string(map_.id) + "-" + std::to_string(targetId);
            if (diagnosticOnce_.insert(key).second) {
                addDiagnostic("Heartbeat Galv_ScreenZoom target event " +
                    std::to_string(targetId) + " is not present on map " +
                    std::to_string(map_.id) + "; centering the effect on the player.");
            }
        } else {
            const std::string key = "galv-zoom-target-" +
                std::to_string(map_.id) + "-" + std::to_string(targetId);
            if (diagnosticOnce_.insert(key).second) {
                addDiagnostic("Galv_ScreenZoom target event " +
                    std::to_string(targetId) + " is missing on map " +
                    std::to_string(map_.id) + " (requested by event " +
                    std::to_string(runner.eventId) + "); zoom request ignored.");
            }
            return;
        }
        startScreenZoom(std::round(targetX), std::round(targetY) - 12.0 - scale,
                        scale, duration);
        return;
    }
    if (std::regex_search(script, m, zoomCenter)) {
        const int duration = m[2].matched ? std::stoi(m[2]) : 60;
        startScreenZoom(kRuntimeViewportWidth * 0.5,
                        kRuntimeViewportHeight * 0.5,
                        std::stod(m[1]), duration);
        return;
    }
    if (std::regex_search(script, m, zoomRestore)) {
        const int duration = m[1].matched ? std::stoi(m[1]) : 60;
        startScreenZoom(kRuntimeViewportWidth * 0.5,
                        kRuntimeViewportHeight * 0.5, 1.0, duration);
        return;
    }
    if (std::regex_search(script, m, saveTitle)) {
        pluginState_["saveTitleExpression"] = m[1].str();
        pluginState_["saveTitleIsFormula"] = m[2].matched && m[2].str() == "true";
        if (!jBool(pluginState_, "saveTitleIsFormula", false)) pluginState_["saveTitle"] = m[1].str();
        return;
    }
    if (script.find("Galv.LG.bLayer") != std::string::npos) return;
    if (script.find("ysp.VideoPlayer") != std::string::npos) {
        // Native command261 owns the bounded decoder session. YSP preload and
        // release hints need no decoded-frame cache (and never retain movies).
        if(script.find(".loadVideo(")!=std::string::npos || script.find(".releaseVideo(")!=std::string::npos)return;
        const std::string key = "video-player";
        if (diagnosticOnce_.insert(key).second) addDiagnostic("YSP sprite-video calls are unsupported; native Play Movie is available.");
        return;
    }
    const std::string key = "script-" + script.substr(0, std::min<std::size_t>(40, script.size()));
    if (diagnosticOnce_.insert(key).second) addDiagnostic("Untranslated JavaScript event script: " + script.substr(0, 100));
}

void Game::spawnEvent(int sourceEventId, int x, int y, bool persist) {
    if (!map_.valid(x, y)) return;
    const bool allowChars = spawnOverlapMode_ == "chars" || spawnOverlapMode_ == "all";
    const bool allowTerrain = spawnOverlapMode_ == "terrain" || spawnOverlapMode_ == "all";
    bool occupied = (playerX_ == x && playerY_ == y);
    for (const auto& ev : map_.runtimeEvents) if (ev.active && ev.x() == x && ev.y() == y) occupied = true;
    if (occupied && !allowChars) return;
    if (!allowTerrain) {
        for (int direction : {2, 4, 6, 8}) if (!isTilePassable(x, y, direction)) return;
    }

    Json sourceEvent;
    bool found = false;
    if (spawnMapId_ > 0) {
        std::ostringstream filename; filename << "Map" << std::setw(3) << std::setfill('0') << spawnMapId_ << ".json";
        const fs::path sourcePath = root_ / "data" / filename.str();
        if (fs::exists(sourcePath)) {
            try {
                const Json sourceMap = loadJson(sourcePath);
                const Json& events = sourceMap["events"];
                if (events.is_array() && sourceEventId > 0 && static_cast<std::size_t>(sourceEventId) < events.size() && events[static_cast<std::size_t>(sourceEventId)].is_object()) {
                    sourceEvent = events[static_cast<std::size_t>(sourceEventId)]; found = true;
                }
            } catch (...) {}
        }
    }
    // Fallback keeps the prototype usable if a game has no plugin config or
    // its configured spawn map cannot be found.
    if (!found) {
        if (const MapEvent* source = findRuntimeEvent(sourceEventId)) { sourceEvent = source->data; found = true; }
    }
    if (!found) {
        addDiagnostic("GALV_EventSpawner could not find source event " + std::to_string(sourceEventId) +
                      (spawnMapId_ > 0 ? " on spawn map " + std::to_string(spawnMapId_) : ""));
        return;
    }
    MapEvent clone; clone.data = std::move(sourceEvent); clone.spawned = true;
    clone.runtimeId = -static_cast<int>(nextRunnerSerial_++);
    clone.setPosition(x, y); clone.data["_persistSpawn"] = persist;
    lastSpawnEventId_ = clone.id(); pluginState_["lastSpawnEventId"] = lastSpawnEventId_;
    const int runtimeId = clone.id();
    map_.runtimeEvents.push_back(std::move(clone));
    indexEventPageConditions(map_.runtimeEvents.back());
    dirtyEventPageIds_.insert(runtimeId);
}
void Game::unspawnEvent(int eventId) {
    for (auto& ev : map_.runtimeEvents) if (ev.id() == eventId && ev.spawned) ev.active = false;
}
MapEvent* Game::findRuntimeEvent(int id) {
    return const_cast<MapEvent*>(static_cast<const Game*>(this)->findRuntimeEvent(id));
}
const MapEvent* Game::findRuntimeEvent(int id) const {
    const auto rebuild=[&] {
        runtimeEventLookup_.clear();runtimeEventLookup_.reserve(map_.runtimeEvents.size());
        for(std::size_t i=0;i<map_.runtimeEvents.size();++i)
            runtimeEventLookup_.emplace(map_.runtimeEvents[i].id(),i);
        runtimeEventLookupBase_=map_.runtimeEvents.data();runtimeEventLookupSize_=map_.runtimeEvents.size();
        runtimeEventLookupMap_=map_.id;
    };
    if(runtimeEventLookupBase_!=map_.runtimeEvents.data() || runtimeEventLookupSize_!=map_.runtimeEvents.size() ||
        runtimeEventLookupMap_!=map_.id)rebuild();
    auto found=runtimeEventLookup_.find(id);
    if(found!=runtimeEventLookup_.end()) {
        const auto& event=map_.runtimeEvents[found->second];
        if(event.id()==id)return &event;
        // Same-capacity replacement/reordering can occur during restoration.
        rebuild();found=runtimeEventLookup_.find(id);
        if(found!=runtimeEventLookup_.end())return &map_.runtimeEvents[found->second];
    }
    // Retain correct semantics for an in-place ID replacement or an unknown ID.
    for(std::size_t i=0;i<map_.runtimeEvents.size();++i)if(map_.runtimeEvents[i].id()==id) {
        rebuild();return &map_.runtimeEvents[i];
    }
    return nullptr;
}

} // namespace termina
