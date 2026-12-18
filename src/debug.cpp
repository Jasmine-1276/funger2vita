#include "termina/game.hpp"

namespace termina {
namespace {
constexpr int periodSwitches[3][3] = {{1511,1512,1513}, {1514,1516,1517}, {1518,1519,1520}};
}

void Game::toggleDebugMenu() {
    if(!debugToolsEnabled())return;
    if(gameOverActive_)return;
    if (fileSceneActive()) return;
    if (debug_.open) {
        debug_.open = false; debug_.releaseInput = true;
        return;
    }
    if (((titleScreenActive_ || preTitleActive_ || map_.id <= 0) && !debug_.overdraw && !debug_.combatDisabled) ||
        (dialogue_.visible && dialogue_.inputMode)) return;
    debug_.open = true;
    debug_.selection = 0; debug_.heldDirection = 0; debug_.repeatFrames = 0;
    debug_.targetMap = std::max(1,map_.id); debug_.targetX = playerX_; debug_.targetY = playerY_;
    debug_.day = switchValue(1506) ? 3 : switchValue(1505) ? 2 : 1;
    debug_.time = switchValue(1503) ? 2 : switchValue(1502) ? 1 : 0;
    for (int day = 0; day < 3; ++day)
        for (int time = 0; time < 3; ++time)
            if (switchValue(periodSwitches[day][time])) { debug_.day = day + 1; debug_.time = time; }
    debug_.status = "Changes to target and clock need confirmation.";
}

bool Game::takeDebugSaveRequest() {
    const bool requested = debug_.saveRequested;
    debug_.saveRequested = false;
    return requested;
}

void Game::debugWinBattle() {
    if (!battle_.active) return;
    for (auto* collection : {&runners_, &pendingRunners_})
        for (auto& runner : *collection)
            if (runner.battleTroopEvent) runner.active = false;
    if (dialogue_.visible) {
        const auto troopOwnsMessage = [this](const auto& runners) {
            return std::any_of(runners.begin(), runners.end(), [this](const EventRunner& runner) {
                return runner.battleTroopEvent && runner.serial == dialogue_.ownerRunner;
            });
        };
        if (troopOwnsMessage(runners_) || troopOwnsMessage(pendingRunners_)) dialogue_ = Dialogue{};
    }
    const Json& troop = arrayAt(database("Troops"), static_cast<std::size_t>(battle_.troopId));
    if (jString(troop, "name") == "Mob") {
        // The Mob's individual death pages record both defeated members and
        // the district-specific corpse flags. Its map victory branch alone
        // does not do this, so merely returning victory restarts the pursuit.
        // Replay the original state assignments and their conditions, without
        // executing troop attacks, animations, waits or common-event scenes.
        for (const Json& page : objectValue(troop, "pages")) {
            const Json& conditions = objectValue(page, "conditions");
            if (!jBool(conditions, "enemyValid") || jInt(conditions, "enemyHp", -1) != 0) continue;
            EventRunner bookkeeping;
            bookkeeping.mapId = map_.id;
            EventFrame frame(objectValue(page, "list"));
            for (std::size_t budget = frame.list.size(); frame.pc < frame.list.size() && budget > 0; --budget) {
                const Json& command = frame.list[frame.pc++];
                switch (jInt(command, "code")) {
                case 111: case 121: case 122: case 411: case 412:
                    executeCommand(bookkeeping, frame, command);
                    break;
                default: break;
                }
            }
        }
        refreshEventPages();
    }
    finishBattle(0);
}

void Game::saveDebugGame() {
    if (demoActive_ || titleScreenActive_ || preTitleActive_ || battle_.active) {
        debug_.status = "Save is available during regular map play.";
        return;
    }
    debug_.open = false;
    debug_.releaseInput = false;
    openSaveScene(true);
}

bool Game::debugTeleport() {
    if (titleScreenActive_ || preTitleActive_) { debug_.status = "Start a game before teleporting."; return false; }
    if (battle_.active) { debug_.status = "Finish combat before teleporting."; return false; }
    try {
        const int id = debug_.targetMap;
        const std::string file = "Map" + (id < 10 ? std::string("00") : id < 100 ? std::string("0") : std::string()) + std::to_string(id) + ".json";
        const Json destination = loadJson(root_ / "data" / file);
        if (debug_.targetX < 0 || debug_.targetY < 0 ||
            debug_.targetX >= jInt(destination, "width") || debug_.targetY >= jInt(destination, "height")) {
            debug_.status = "Outside map bounds (" + std::to_string(jInt(destination,"width")) +
                " x " + std::to_string(jInt(destination,"height")) + ").";
            return false;
        }
        // Debug warps intentionally leave the current event/menu. Validate the
        // destination first, so a typo never discards the current interpreter.
        // A same-map locate preserves background interpreters, just as a
        // normal same-map transfer does. Dropping them stopped fog/time and
        // other parallel map systems until the map was loaded again.
        if(id==map_.id) {
            const auto messageOwner=dialogue_.visible?dialogue_.ownerRunner:0;
            const auto blocking=[messageOwner](const EventRunner& runner){return !runner.parallel || (messageOwner!=0 && runner.serial==messageOwner);};
            runners_.erase(std::remove_if(runners_.begin(),runners_.end(),blocking),runners_.end());
            pendingRunners_.erase(std::remove_if(pendingRunners_.begin(),pendingRunners_.end(),blocking),pendingRunners_.end());
        } else {runners_.clear();pendingRunners_.clear();}
        dialogue_ = Dialogue{};
        pendingTransfer_.reset(); playerRouteActive_ = false;
        playerThrough_ = false;
        pluginState_["playerTransparent"] = false;
        pluginState_["playerDirectionFix"] = false;
        pluginState_["playerWalkAnimation"] = true;
        pluginState_["playerStepAnimation"] = false;
        pluginState_["pictures"] = Json::object();
        animations_.clear(); gabVisible_ = false; gabText_.clear();
        menuPage_ = MenuPage::Closed;
        transferPlayer(id, debug_.targetX, debug_.targetY, playerDirection_);
        pluginState_["screen"]["fadeRemaining"] = 0.0;
        pluginState_["screen"]["fadeAlpha"] = 0;
        pluginState_["screen"]["fadeTarget"] = 0.0;
        debug_.status = "Teleported to " + std::to_string(id) + " (" +
            std::to_string(playerX_) + ", " + std::to_string(playerY_) + ").";
        return true;
    } catch (const std::exception& error) {
        debug_.status = "Teleport failed: " + std::string(error.what());
        return false;
    }
}

void Game::debugApplyClock() {
    if (titleScreenActive_ || preTitleActive_) { debug_.status = "Start a game before changing the clock."; return; }
    if (battle_.active) { debug_.status = "Finish combat before changing the clock."; return; }
    const bool dayChanged = !switchValue(1503 + debug_.day);
    // Same nine period flags as original Common Event 511 (choose_day), plus
    // the live day/period flags used by Common Event 303 and map event pages.
    for (int day = 0; day < 3; ++day) {
        setSwitchValue(1504 + day, day + 1 == debug_.day);
        setSwitchValue(1501 + day, day == debug_.time);
        for (int time = 0; time < 3; ++time)
            setSwitchValue(periodSwitches[day][time], day + 1 == debug_.day && time == debug_.time);
    }
    setSwitchValue(1507, false); // TIME_UP
    setSwitchValue(1508, debug_.day > 1 || debug_.time > 0);
    setSwitchValue(1509, debug_.day > 1 || debug_.time > 1);
    if (dayChanged) setSwitchValue(3093, true); // authored day_change refresh
    refreshTimeOfDayAppearance();
    debug_.status = "Day and time applied; scene appearance refreshed.";
}

void Game::refreshTimeOfDayAppearance() {
    // Debug pauses all interpreters. Re-evaluate only self-contained authored
    // time/visibility pages so Apply can show the result while still paused.
    // Do not advance the sleep event, story events, routes, or other timers.
    for(const auto& event:map_.runtimeEvents) {
        if(!event.active)continue;
        const Json* page=activePage(event);
        if(!page)continue;
        const int trigger=jInt(*page,"trigger");
        if(trigger!=3 && trigger!=4)continue;
        const auto& list=arrayValue(*page,"list");
        bool clock=false,visual=false,eligible=true;
        for(const auto& command:list) {
            const int code=jInt(command,"code");
            const auto& parameters=arrayValue(command,"parameters");
            switch(code) {
            case 0:case 108:case 408:case 411:case 412:case 121:case 230:break;
            case 111:
                if(intAt(parameters,0)==0 && intAt(parameters,1)>=1501 && intAt(parameters,1)<=1506)clock=true;
                if(intAt(parameters,0)>1)eligible=false;
                break;
            case 122:
                for(int id=intAt(parameters,0);id<=intAt(parameters,1) && eligible;++id)
                    if(id!=visibilityRangeZoomVariable_ && id!=visibilityRangeOpacityVariable_)eligible=false;
                break;
            case 223:case 283:visual=true;break;
            case 356: {
                std::istringstream input(stringAt(parameters,0));std::string name;input>>name;
                if(lower(name)=="visrange")visual=true;else eligible=false;
                break;
            }
            default:eligible=false;break;
            }
            if(!eligible)break;
        }
        if(!eligible || !clock || !visual)continue;
        EventRunner local;local.mapId=map_.id;local.eventId=event.id();
        EventFrame frame(list);
        for(std::size_t budget=list.size()+1;frame.pc<frame.list.size() && budget>0;--budget) {
            const auto& command=frame.list[frame.pc++];
            const int code=jInt(command,"code");
            // Area flags and waits belong to the real map interpreter; only
            // the visual assignments and their branch control run here.
            if(code==121 || code==230)continue;
            executeCommand(local,frame,command);
        }
        for(auto* collection:{&runners_,&pendingRunners_})for(auto& runner:*collection)
            if(runner.parallel && runner.mapId==map_.id && runner.eventId==event.id() && runner.stack.size()==1) {
                runner.stack.front().pc=0;runner.waitSeconds=0;
            }
    }
}

void Game::updateDebugMenu(double dt, int x, int y, bool accept, bool cancel, bool fast) {
    if (cancel) { toggleDebugMenu(); return; }
    const int direction = y ? (y < 0 ? -1 : 1) : x ? (x < 0 ? -2 : 2) : 0;
    bool repeat = direction != 0 && direction != debug_.heldDirection;
    if (direction == 0) debug_.repeatFrames = 0;
    else if (repeat) debug_.repeatFrames = 20;
    else {
        debug_.repeatFrames -= std::clamp(dt, 0.0, 0.1) * 60;
        if (debug_.repeatFrames <= 0) { repeat = true; debug_.repeatFrames += 4; }
    }
    debug_.heldDirection = direction;
    const auto row = static_cast<DebugRow>(debug_.selection);
    if (repeat && y) {
        const int count = static_cast<int>(DebugRow::Count);
        debug_.selection = (debug_.selection + (y < 0 ? -1 : 1) + count) % count;
    } else if (repeat && x) {
        const int delta = x < 0 ? -1 : 1;
        const int step = debug_.numberStep * (fast ? 10 : 1);
        switch (row) {
        case DebugRow::Map: debug_.targetMap = std::clamp(debug_.targetMap + delta * step, 1, 9999); break;
        case DebugRow::X: debug_.targetX = std::clamp(debug_.targetX + delta * step, 0, 9999); break;
        case DebugRow::Y: debug_.targetY = std::clamp(debug_.targetY + delta * step, 0, 9999); break;
        case DebugRow::Day: debug_.day = std::clamp(debug_.day + delta, 1, 3); break;
        case DebugRow::Time: debug_.time = std::clamp(debug_.time + delta, 0, 2); break;
        default: break;
        }
    }
    if (!accept) return;
    switch (static_cast<DebugRow>(debug_.selection)) {
    case DebugRow::Save:
        if (demoActive_ || battle_.active) debug_.status = "Save is available during regular map play.";
        else { debug_.saveRequested = true; debug_.status = "Opening save slots..."; }
        break;
    case DebugRow::Map: case DebugRow::X: case DebugRow::Y:
        debug_.numberStep = debug_.numberStep == 1 ? 10 : debug_.numberStep == 10 ? 100 : 1;
        break;
    case DebugRow::Teleport: debugTeleport(); break;
    case DebugRow::ApplyClock: debugApplyClock(); break;
    case DebugRow::Combat:
        debug_.combatDisabled = !debug_.combatDisabled;
        if (debug_.combatDisabled) debugWinBattle();
        debug_.status = debug_.combatDisabled ? "Combat bypassed: automatic victory, no attacks." : "Combat enabled.";
        break;
    case DebugRow::Overdraw: debug_.overdraw = !debug_.overdraw; break;
    case DebugRow::Resume: toggleDebugMenu(); break;
    default: break;
    }
}
} // namespace termina
