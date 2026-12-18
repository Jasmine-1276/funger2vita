#include "termina/game.hpp"
#include <regex>
#include <chrono>
#include <cstdlib>
#include <iomanip>
#include <limits>
#include <sstream>
#if defined(_WIN32)
#include <windows.h>
#endif

namespace termina {
namespace {
// Prefer atomic replacement. Some device filesystems reject renaming over an
// existing file; preserve a complete backup before vacating that destination.
void writeSaveJson(const fs::path& file, const Json& data) {
    const fs::path temp=file.string()+".tmp";
    if (!file.parent_path().empty()) fs::create_directories(file.parent_path());
    try {
        std::ofstream out(temp,std::ios::binary|std::ios::trunc);
        if (!out) throw std::runtime_error("Cannot create save: "+temp.string());
        out << data.dump();
        out.flush();
        if (!out) throw std::runtime_error("Could not write save: "+temp.string());
        out.close();
        if (!out) throw std::runtime_error("Could not close save: "+temp.string());
#if defined(_WIN32)
        if (!MoveFileExW(temp.c_str(),file.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH))
            throw std::runtime_error("Cannot commit save (Windows error "+std::to_string(GetLastError())+").");
#else
        std::error_code commitError;
        fs::rename(temp,file,commitError);
        const fs::path backup=file.string()+".bak";
        if(commitError && fs::is_regular_file(file)) {
            fs::copy_file(file,backup,fs::copy_options::overwrite_existing);
            fs::remove(file);
            fs::rename(temp,file,commitError);
            if(commitError) {
                std::error_code restoreError;fs::rename(backup,file,restoreError);
                throw std::runtime_error("Cannot replace save: "+commitError.message()+
                    (restoreError?"; prior save retained at "+backup.string():"; prior save restored."));
            }
        } else if(commitError)throw std::runtime_error("Cannot commit save: "+commitError.message());
        std::error_code cleanupError;fs::remove(backup,cleanupError);
#endif
    } catch (...) {std::error_code ec;fs::remove(temp,ec);throw;}
}

Json runnerContents(const EventRunner& runner) {
    Json data;
#define SAVE_RUNNER_FIELD(field) data[#field]=runner.field
    SAVE_RUNNER_FIELD(serial); SAVE_RUNNER_FIELD(mapId); SAVE_RUNNER_FIELD(eventId);
    SAVE_RUNNER_FIELD(selfSwitchKey); SAVE_RUNNER_FIELD(trigger); SAVE_RUNNER_FIELD(commonEventId);
    SAVE_RUNNER_FIELD(parallel); SAVE_RUNNER_FIELD(autorun); SAVE_RUNNER_FIELD(active);
    SAVE_RUNNER_FIELD(pageIndex); SAVE_RUNNER_FIELD(waitingForTransfer);
    SAVE_RUNNER_FIELD(waitingForMoveRoute); SAVE_RUNNER_FIELD(moveRouteEventId);
    SAVE_RUNNER_FIELD(waitSeconds); SAVE_RUNNER_FIELD(battleResult);
    SAVE_RUNNER_FIELD(waitingForVideo);
#undef SAVE_RUNNER_FIELD
    data["stack"]=Json::array();
    for (const auto& frame:runner.stack)
        data["stack"].push_back({{"list",frame.list},{"pc",frame.pc},
            {"commonEventId",frame.commonEventId},{"choiceBranches",frame.choiceBranches}});
    return data;
}
EventRunner restoreRunner(const Json& data) {
    EventRunner runner;
#define LOAD_RUNNER_FIELD(field) if(data.contains(#field))data.at(#field).get_to(runner.field)
    LOAD_RUNNER_FIELD(serial); LOAD_RUNNER_FIELD(mapId); LOAD_RUNNER_FIELD(eventId);
    LOAD_RUNNER_FIELD(selfSwitchKey); LOAD_RUNNER_FIELD(trigger); LOAD_RUNNER_FIELD(commonEventId);
    LOAD_RUNNER_FIELD(parallel); LOAD_RUNNER_FIELD(autorun); LOAD_RUNNER_FIELD(active);
    LOAD_RUNNER_FIELD(pageIndex); LOAD_RUNNER_FIELD(waitingForTransfer);
    LOAD_RUNNER_FIELD(waitingForMoveRoute); LOAD_RUNNER_FIELD(moveRouteEventId);
    LOAD_RUNNER_FIELD(waitSeconds); LOAD_RUNNER_FIELD(battleResult);
    LOAD_RUNNER_FIELD(waitingForVideo);
#undef LOAD_RUNNER_FIELD
    for (const auto& saved:arrayValue(data,"stack")) {
        const auto& list=saved.at("list");
        const auto pc=saved.at("pc").get<std::size_t>();
        if (!list.is_array() || pc>list.size()) throw std::runtime_error("Invalid saved interpreter position.");
        EventFrame frame(list,pc,jInt(saved,"commonEventId"));
        if (saved.contains("choiceBranches")) saved.at("choiceBranches").get_to(frame.choiceBranches);
        else if (const int indent=jInt(saved,"choiceIndent",-1); indent>=0)
            // Older saves already sit inside the selected branch. Skip every
            // subsequent alternative, matching their original continuation.
            frame.choiceBranches[indent]=-3;
        runner.stack.push_back(std::move(frame));
    }
    return runner;
}

// Persist every page/route/chase field of Game_Event, including erased and
// spawned events. Only derived page-condition indexes are rebuilt on load.
#define MAP_SAVE_FIELDS(X) \
    X(data) X(spawned) X(active) X(runtimeId) X(activePageIndex) X(forcedRoute) \
    X(routeIndex) X(originalRouteIndex) X(routeWaitSeconds) X(moveAccumulator) \
    X(motionFromX) X(motionFromY) X(motionElapsed) X(motionDuration) \
    X(animationCount) X(stopCount) X(originalPattern) X(originalPageDirection) X(animationPattern) \
    X(forcedRouteActive) X(chaseRange) X(fleeRange) X(moveSpeed) X(chaseSpeed) X(fleeSpeed) X(defaultSpeed) \
    X(sightLock) X(chaseStaggerFrames) X(sightLockRemainingSeconds) X(alertTimerSeconds) \
    X(alertCooldown) X(alertCommonEvent) X(alertBalloon) X(alertSound) X(alertSoundVolume) X(alertSoundPitch) X(alertSoundPan) \
    X(returnWait) X(returnRemainingSeconds) X(startX) X(startY) X(startDirection) X(initialX) X(initialY) X(initialDirection) \
    X(seePlayer) X(returnAfter) X(chasing) X(fleeing) X(returning) X(alerted) X(direction) X(diagonalDirection) X(diagonalEnabled)
Json eventContents(const MapEvent& event) {
    Json data;
#define SAVE_MAP_FIELD(field) data[#field]=event.field;
    MAP_SAVE_FIELDS(SAVE_MAP_FIELD)
#undef SAVE_MAP_FIELD
    return data;
}
MapEvent restoreEvent(const Json& data) {
    MapEvent event;
#define LOAD_MAP_FIELD(field) if(data.contains(#field))data.at(#field).get_to(event.field);
    MAP_SAVE_FIELDS(LOAD_MAP_FIELD)
#undef LOAD_MAP_FIELD
    if (!event.data.is_object() || !arrayValue(event.data,"pages").is_array())
        throw std::runtime_error("Invalid saved map event.");
    return event;
}
#undef MAP_SAVE_FIELDS

std::string playtimeText(double seconds) {
    const auto total=static_cast<std::uint64_t>(std::max(0.0,seconds));
    std::ostringstream out;
    out<<std::setfill('0')<<std::setw(2)<<total/3600<<':'<<std::setw(2)<<(total/60)%60<<':'<<std::setw(2)<<total%60;
    return out.str();
}
SavefileInfo parseSavefileInfo(const Json& data) {
    SavefileInfo info;
    info.exists=true;info.valid=true;
    info.title=jString(data,"title");info.playtime=jString(data,"playtime");
    info.timestamp=data.value("timestamp",std::int64_t{0});
    for (const auto& face:arrayValue(data,"faces")) {
        if(!face.is_array() || face.size()!=2 || !face[0].is_string() || !face[1].is_number_integer())
            throw std::runtime_error("Invalid save portrait metadata.");
        info.faces.emplace_back(face[0].get<std::string>(),face[1].get<int>());
    }
    for(int i=0;i<4;++i)info.lines[i]=jString(data,("line"+std::to_string(i+1)).c_str());
    return info;
}
}

Json Game::saveContents() const {
    if (demoActive_) throw std::runtime_error("Demo sessions cannot write saves.");
    Json data;
    data["format"] = 3;
    if(videoActive_)data["video"]={{"name",videoName_},{"serial",videoSerial_}};
    data["equipmentSlotLayout"] = 1;
    data["mapId"] = map_.id;
    data["playerX"] = playerX_;
    data["playerY"] = playerY_;
    data["playerDirection"] = playerDirection_;
    data["moveSpeed"] = moveSpeed_;
    data["switches"] = Json::object();
    for (const auto& [id, value] : switches_) data["switches"][std::to_string(id)] = value;
    data["variables"] = Json::object();
    for (const auto& [id, value] : variables_) data["variables"][std::to_string(id)] = value;
    data["selfSwitches"] = Json::object();
    for (const auto& [key, value] : selfSwitches_) data["selfSwitches"][key] = value;
    data["party"] = partyActorIds_;
    data["gold"] = gold_;
    data["stepCount"] = stepCount_; data["playTimeSeconds"] = playTimeSeconds_;
    data["timerRemainingSeconds"] = timerRemainingSeconds_; data["timerFrames"] = timerFrames_;
    auto writeInventory = [](Json& out, const std::map<int, int>& inventory) {
        out = Json::object();
        for (const auto& [id, count] : inventory) out[std::to_string(id)] = count;
    };
    writeInventory(data["items"], itemCounts_);
    writeInventory(data["weapons"], weaponCounts_);
    writeInventory(data["armors"], armorCounts_);
    data["actors"] = Json::object();
    for (const auto& [id, a] : actors_) {
        Json out;
        out["hp"] = a.hp; out["mp"] = a.mp; out["tp"] = a.tp;
        out["level"] = a.level; out["exp"] = a.exp; out["classId"] = a.classId;
        out["maxHpOverride"] = a.maxHpOverride; out["maxMpOverride"] = a.maxMpOverride;
        out["paramPlus"] = a.paramPlus; out["equips"] = a.equips;
        out["states"] = a.states; out["skills"] = a.skills;
        out["stateTurns"] = Json::object();
        for(const auto& [state,turns]:a.stateTurns)out["stateTurns"][std::to_string(state)]=turns;
        out["freeStateTurns"] = a.freeStateTurns;
        out["buffs"] = a.buffs;out["buffTurns"] = a.buffTurns;
        out["name"] = a.name; out["nickname"] = a.nickname; out["profile"] = a.profile;
        out["characterName"] = a.characterName; out["characterIndex"] = a.characterIndex;
        out["faceName"] = a.faceName; out["faceIndex"] = a.faceIndex; out["battlerName"] = a.battlerName;
        data["actors"][std::to_string(id)] = std::move(out);
    }
    data["pluginState"] = pluginState_;
    data["savedEventLocations"] = Json::object();
    for (const auto& [key, location] : savedEventLocations_) {
        data["savedEventLocations"][key] = Json::array({location[0], location[1], location[2]});
    }
    std::string saveTitle = jString(pluginState_, "saveTitle");
    if (jBool(pluginState_, "saveTitleIsFormula", false)) {
        const std::string expression = jString(pluginState_, "saveTitleExpression");
        static const std::regex actorName(R"(\$gameActors\.actor\(\s*(\d+)\s*\)\.name\(\))");
        std::smatch match;
        if (std::regex_search(expression, match, actorName)) {
            const int actorId = std::stoi(match[1]);
            if (const ActorRuntime* actor = findActorState(actorId)) saveTitle = actor->name;
            else saveTitle = jString(arrayAt(database("Actors"), static_cast<std::size_t>(std::max(0, actorId))), "name");
        } else saveTitle = expression;
    }
    data["title"] = saveTitle;
    data["dashingEnabled"] = dashingEnabled_;
    data["sprintStamina"] = sprintStamina_;
    data["recovering"] = false;
    data["saveEnabled"] = saveEnabled_; data["menuEnabled"] = menuEnabled_;
    data["encountersEnabled"] = encountersEnabled_; data["formationEnabled"] = formationEnabled_;
    data["saveCount"]=saveCount_;
    data["mapEvents"]=Json::array();
    for(const auto& event:map_.runtimeEvents)data["mapEvents"].push_back(eventContents(event));
    data["mapEventsMapId"]=map_.id;
    data["runners"]=Json::array();data["pendingRunners"]=Json::array();
    for(const auto& runner:runners_)if(!runner.battleTroopEvent && runner.active)data["runners"].push_back(runnerContents(runner));
    for(const auto& runner:pendingRunners_)if(!runner.battleTroopEvent && runner.active)data["pendingRunners"].push_back(runnerContents(runner));
    data["nextRunnerSerial"]=nextRunnerSerial_;
    data["playerRoute"]={{"route",playerMoveRoute_},{"index",playerRouteIndex_},
        {"waitSeconds",playerRouteWaitSeconds_},{"accumulator",playerRouteMoveAccumulator_},
        {"active",playerRouteActive_},{"through",playerThrough_},{"pattern",playerPattern_},
        {"animationAccumulator",playerAnimationAccumulator_}};
    data["playerMotion"]={{"fromX",playerMotionFromX_},{"fromY",playerMotionFromY_},
        {"elapsed",playerMotionElapsed_},{"duration",playerMotionDuration_},{"speed",playerMotionSpeed_},
        {"active",playerMotionActive_},{"diagonal",playerDiagonalDirection_}};
    data["mapScroll"]={{"x",mapDisplayOffsetX_},{"y",mapDisplayOffsetY_},
        {"remaining",mapScrollRemaining_},{"direction",mapScrollDirection_},{"speed",mapScrollSpeed_}};
    data["zoomState"]={zoom_,zoomPivotX_,zoomPivotY_,zoomTargetScale_,zoomTargetPivotX_,zoomTargetPivotY_,zoomFrameRemainder_,zoomDurationRemaining_};
    data["followers"]=Json::array();
    for(const auto& follower:partyFollowers_)data["followers"].push_back({follower.x,follower.y,follower.direction,
        follower.motionFromX,follower.motionFromY,follower.motionElapsed,follower.motionDuration});
    data["savefileInfo"]=makeSavefileInfo(data);
    return data;
}

void Game::save(const fs::path& file) const { writeSaveJson(file,saveContents()); }

void Game::loadSave(const fs::path& file) {
    if (demoActive_) throw std::runtime_error("Return to title before loading a save from a demo.");
    const Json data = loadJson(file);
    applySaveContents(data);
}

void Game::applySaveContents(const Json& data) {
    const int format = jInt(data, "format");
    if (format < 1 || format > 3) throw std::runtime_error("Unsupported save format");
    // Decode fallible nested structures and check the destination before
    // touching the running game. A damaged slot stays in the file selector.
    const int destinationId=jInt(data,"mapId",jInt(system_,"startMapId",1));
    const std::string mapFile="Map"+(destinationId<10?std::string("00"):destinationId<100?std::string("0"):std::string())+std::to_string(destinationId)+".json";
    {
        const Json destination=loadJson(root_/"data"/mapFile);
        if(destinationId<=0 || jInt(destination,"width")<=0 || jInt(destination,"height")<=0 || !arrayValue(destination,"data").is_array())
            throw std::runtime_error("Invalid map in save.");
    }
    std::vector<MapEvent> savedEvents;
    std::vector<EventRunner> savedRunners,savedPendingRunners;
    const bool restoreMap=format>=3 && jInt(data,"mapEventsMapId")==destinationId;
    const auto& savedVideo=objectValue(data,"video");
    const std::string savedMovie=jString(savedVideo,"name");
    const auto savedMovieSerial=savedVideo.value("serial",std::uint64_t{0});
    if(!savedMovie.empty() && (!savedMovieSerial || fs::path(savedMovie).has_parent_path() || savedMovie.find(':')!=std::string::npos))
        throw std::runtime_error("Invalid saved movie session.");
    if(restoreMap) {
        if(!data.at("mapEvents").is_array())throw std::runtime_error("Invalid saved map events.");
        for(const auto& event:data.at("mapEvents"))savedEvents.push_back(restoreEvent(event));
        for(const auto& runner:arrayValue(data,"runners"))savedRunners.push_back(restoreRunner(runner));
        for(const auto& runner:arrayValue(data,"pendingRunners"))savedPendingRunners.push_back(restoreRunner(runner));
        data.value("nextRunnerSerial",std::uint64_t{1});
        const auto& route=objectValue(data,"playerRoute");
        route.value("index",std::size_t{0});
        for(const auto& follower:arrayValue(data,"followers")) {
            if(!follower.is_array() || follower.size()<3)throw std::runtime_error("Invalid saved follower.");
            for(std::size_t i=0;i<follower.size();++i)follower[i].get<double>();
        }
    }
    const auto& zoom=arrayValue(data,"zoomState");
    if(zoom.size()==8) {for(int i=0;i<7;++i)zoom[i].get<double>();zoom[7].get<int>();}
    for(const char* key:{"switches","variables","selfSwitches","items","weapons","armors","actors","savedEventLocations"}) {
        if(!data.contains(key))continue;
        const auto& values=data.at(key);
        if(!values.is_object())throw std::runtime_error(std::string("Invalid save field: ")+key);
        for(auto it=values.begin();it!=values.end();++it) {
            const std::string kind=key;
            if(kind!="selfSwitches" && kind!="savedEventLocations") {
                std::size_t consumed=0;std::stoi(it.key(),&consumed);
                if(consumed!=it.key().size())throw std::runtime_error("Invalid saved object key.");
            }
            if(kind=="switches" || kind=="selfSwitches")it.value().get<bool>();
            else if(kind=="variables" || kind=="items" || kind=="weapons" || kind=="armors")it.value().get<int>();
            else if(kind=="actors") {
                if(!it.value().is_object())throw std::runtime_error("Invalid saved actor.");
                for(const auto& turn:objectValue(it.value(),"stateTurns").items()) {std::stoi(turn.key());turn.value().get<int>();}
                for(const auto& turn:arrayValue(it.value(),"freeStateTurns"))turn.get<int>();
            } else if(kind=="savedEventLocations") {
                const auto separator=it.key().find(':');
                std::size_t mapLength=0,eventLength=0;
                if(separator==std::string::npos || std::stoi(it.key().substr(0,separator),&mapLength)<=0 || std::stoi(it.key().substr(separator+1),&eventLength)<=0 ||
                    mapLength!=separator || eventLength!=it.key().size()-separator-1 ||
                    !it.value().is_array() || it.value().size()<3)throw std::runtime_error("Invalid saved event location.");
                for(int i=0;i<3;++i)it.value().at(i).get<int>();
            }
        }
    }
    runners_.clear();pendingRunners_.clear();dialogue_=Dialogue{};
    for(const auto* collection:{&savedRunners,&savedPendingRunners})for(const auto& runner:*collection)
        if(runner.waitingForVideo && (savedMovie.empty() || runner.waitingForVideo!=savedMovieSerial))
            throw std::runtime_error("Invalid saved movie wait.");
    battle_=BattleState{};animations_.clear();pendingTransfer_.reset();
    videoActive_=false;videoName_.clear();
    playerRouteActive_=false;playerThrough_=false;
    audioCues_.clear();
    eventPageConditionsDirty_ = true;
    dirtyEventPageIds_.clear();
    synthesisMenuCache_.reset();
    switches_.clear(); variables_.clear(); selfSwitches_.clear(); actors_.clear();
    if (data.contains("switches") && data["switches"].is_object()) {
        for (auto it = data["switches"].begin(); it != data["switches"].end(); ++it) switches_[std::stoi(it.key())] = it.value().get<bool>();
    }
    if (data.contains("variables") && data["variables"].is_object()) {
        for (auto it = data["variables"].begin(); it != data["variables"].end(); ++it) variables_[std::stoi(it.key())] = it.value().get<int>();
    }
    // Global meta values override an older slot; missing entries can migrate
    // previously earned progress from native saves made before meta support.
    applyMetaControls(true);
    sprintStamina_ = data.contains("sprintStamina") &&
            data["sprintStamina"].is_number()
        ? std::clamp(data["sprintStamina"].get<double>(), 0.0,
                     kSprintStaminaMaximum)
        : kSprintStaminaMaximum - std::clamp(
            static_cast<double>(variableValue(2714)), 0.0,
            kSprintStaminaMaximum);
    recovering_ = false;
    sprintMovementActive_ = false;
    sprintMeterFadeRemaining_ = 0.0;
    sprintMeterFadeStartOpacity_ = 200;
    sprintMeterFadeActive_ = false;
    if (data.contains("selfSwitches") && data["selfSwitches"].is_object()) {
        for (auto it = data["selfSwitches"].begin(); it != data["selfSwitches"].end(); ++it) selfSwitches_[it.key()] = it.value().get<bool>();
    }
    partyActorIds_.clear();
    if (data.contains("party") && data["party"].is_array()) for (const auto& id : data["party"]) {
        try {
            const int actorId = id.get<int>();
            if (actorId > 0 && std::find(partyActorIds_.begin(), partyActorIds_.end(), actorId) == partyActorIds_.end())
                partyActorIds_.push_back(actorId);
        } catch (...) {}
    }
    gold_ = jInt(data, "gold");
    stepCount_ = static_cast<std::uint64_t>(std::max(0, jInt(data, "stepCount")));
    playTimeSeconds_ = jDouble(data, "playTimeSeconds");
    saveCount_ = jInt(data,"saveCount");
    timerRemainingSeconds_ = jDouble(data, "timerRemainingSeconds", -1.0); timerFrames_ = jInt(data, "timerFrames");
    auto readInventory = [](const Json& in, std::map<int, int>& inventory) {
        inventory.clear();
        if (in.is_object()) for (auto it = in.begin(); it != in.end(); ++it) inventory[std::stoi(it.key())] = it.value().get<int>();
    };
    if (data.contains("items")) readInventory(data["items"], itemCounts_);
    if (data.contains("weapons")) readInventory(data["weapons"], weaponCounts_);
    if (data.contains("armors")) readInventory(data["armors"], armorCounts_);
    if (data.contains("actors") && data["actors"].is_object()) {
        for (auto it = data["actors"].begin(); it != data["actors"].end(); ++it) {
            const int id = std::stoi(it.key()); const Json& in = it.value();
            const Json& actorData = arrayAt(database("Actors"),
                static_cast<std::size_t>(std::max(0, id)));
            ActorRuntime a; a.id = id;
            a.hp = jInt(in, "hp", 1); a.mp = jInt(in, "mp"); a.tp = jInt(in, "tp");
            a.level = jInt(in, "level", 1); a.exp = jInt(in, "exp"); a.classId = jInt(in, "classId");
            a.maxHpOverride = jInt(in, "maxHpOverride", -1); a.maxMpOverride = jInt(in, "maxMpOverride", -1);
            a.name = jString(in, "name"); a.nickname = jString(in, "nickname"); a.profile = jString(in, "profile");
            a.characterName = jString(in, "characterName"); a.characterIndex = jInt(in, "characterIndex");
            a.faceName = jString(in, "faceName"); a.faceIndex = jInt(in, "faceIndex");
            // Older saves may not contain the actor's battler image override.
            a.battlerName = jString(in, "battlerName",
                                    jString(actorData, "battlerName"));
            if (in.contains("paramPlus") && in["paramPlus"].is_array()) for (std::size_t i = 0; i < std::min<std::size_t>(8, in["paramPlus"].size()); ++i) a.paramPlus[i] = intAt(in["paramPlus"], i);
            if (in.contains("equips") && in["equips"].is_array()) for (std::size_t i = 0; i < std::min<std::size_t>(8, in["equips"].size()); ++i) a.equips[i] = intAt(in["equips"], i);
            if (in.contains("states") && in["states"].is_array()) for (const auto& value : in["states"]) { try { a.states.insert(value.get<int>()); } catch (...) {} }
            if (in.contains("skills") && in["skills"].is_array()) for (const auto& value : in["skills"]) { try { a.skills.insert(value.get<int>()); } catch (...) {} }
            if(in.contains("stateTurns") && in["stateTurns"].is_object())for(auto turn=in["stateTurns"].begin();turn!=in["stateTurns"].end();++turn)a.stateTurns[std::stoi(turn.key())]=turn.value().get<int>();
            if(in.contains("freeStateTurns"))for(const auto& value:arrayValue(in,"freeStateTurns"))a.freeStateTurns.insert(value.get<int>());
            if(in.contains("buffs"))for(std::size_t i=0;i<8 && i<in["buffs"].size();++i)a.buffs[i]=intAt(in["buffs"],i);
            if(in.contains("buffTurns"))for(std::size_t i=0;i<8 && i<in["buffTurns"].size();++i)a.buffTurns[i]=intAt(in["buffTurns"],i);
            actors_[id] = std::move(a);
            if (jInt(data, "equipmentSlotLayout") == 0)
                actors_[id].equips = normalizeMenuEquipment(id, actors_[id].equips);
        }
    }
    pluginState_=objectValue(data,"pluginState");
    if(!pluginState_.is_object())pluginState_=Json::object();
    savedEventLocations_.clear();
    if (data.contains("savedEventLocations")) {
        const Json& locations = data["savedEventLocations"];
        if (!locations.is_object()) throw std::runtime_error("Malformed saved event locations in save.");
        for (auto it = locations.begin(); it != locations.end(); ++it) {
            const std::size_t separator = it.key().find(':');
            if (separator == std::string::npos) throw std::runtime_error("Malformed saved event location key: " + it.key());
            const Json& location = it.value();
            if (!location.is_array() || location.size() < 3)
                throw std::runtime_error("Malformed saved event location: " + it.key());
            std::size_t mapIdLength = 0, eventIdLength = 0;
            const int mapId = std::stoi(it.key().substr(0, separator), &mapIdLength);
            const int eventId = std::stoi(it.key().substr(separator + 1), &eventIdLength);
            if (mapIdLength != separator || eventIdLength != it.key().size() - separator - 1 ||
                mapId <= 0 || eventId <= 0)
                throw std::runtime_error("Malformed saved event location key: " + it.key());
            savedEventLocations_[it.key()] = {
                location[0].get<int>(), location[1].get<int>(), location[2].get<int>()
            };
        }
    }
    dashingEnabled_ = jBool(data, "dashingEnabled", true);
    saveEnabled_ = jBool(data, "saveEnabled", true); menuEnabled_ = jBool(data, "menuEnabled", true);
    encountersEnabled_ = jBool(data, "encountersEnabled", true); formationEnabled_ = jBool(data, "formationEnabled", true);
    moveSpeed_ = jDouble(data, "moveSpeed", 4.0);
    const bool hasSavedBgm=pluginState_.contains("currentBgm"),hasSavedBgs=pluginState_.contains("currentBgs");
    const Json bgmOnSave=objectValue(pluginState_,"currentBgm"),bgsOnSave=objectValue(pluginState_,"currentBgs");
    loadMap(destinationId, jInt(data, "playerX"), jInt(data, "playerY"), jInt(data, "playerDirection", 2));
    if(hasSavedBgm)pluginState_["currentBgm"]=bgmOnSave;
    if(hasSavedBgs)pluginState_["currentBgs"]=bgsOnSave;
    if(restoreMap) {
        map_.runtimeEvents=std::move(savedEvents);
        map_.initializeRitualCircleInteractions();
        switchConditionEvents_.clear();variableConditionEvents_.clear();selfSwitchConditionEvents_.clear();
        actorConditionEvents_.clear();itemConditionEvents_.clear();
        for(const auto& event:map_.runtimeEvents)indexEventPageConditions(event);
        eventPageConditionsDirty_=false;dirtyEventPageIds_.clear();
        runners_=std::move(savedRunners);pendingRunners_=std::move(savedPendingRunners);
        nextRunnerSerial_=data.value("nextRunnerSerial",std::uint64_t{1});
        for(const auto* collection:{&runners_,&pendingRunners_})for(const auto& runner:*collection)
            nextRunnerSerial_=std::max(nextRunnerSerial_,runner.serial+1);
        const auto& route=objectValue(data,"playerRoute");
        playerMoveRoute_=objectValue(route,"route");playerRouteIndex_=route.value("index",std::size_t{0});
        playerRouteWaitSeconds_=jDouble(route,"waitSeconds");playerRouteMoveAccumulator_=jDouble(route,"accumulator");
        playerRouteActive_=jBool(route,"active");playerThrough_=jBool(route,"through");
        playerPattern_=jInt(route,"pattern",1);playerAnimationAccumulator_=jDouble(route,"animationAccumulator");
        const auto& motion=objectValue(data,"playerMotion");
        playerMotionFromX_=jDouble(motion,"fromX",playerX_);playerMotionFromY_=jDouble(motion,"fromY",playerY_);
        playerMotionElapsed_=jDouble(motion,"elapsed");playerMotionDuration_=jDouble(motion,"duration");
        playerMotionSpeed_=jDouble(motion,"speed",4);playerMotionActive_=jBool(motion,"active");playerDiagonalDirection_=jInt(motion,"diagonal");
        const auto& scroll=objectValue(data,"mapScroll");
        mapDisplayOffsetX_=jDouble(scroll,"x");mapDisplayOffsetY_=jDouble(scroll,"y");
        mapScrollRemaining_=jDouble(scroll,"remaining");mapScrollDirection_=jInt(scroll,"direction",2);mapScrollSpeed_=jInt(scroll,"speed",4);
        partyFollowers_.clear();
        for(const auto& follower:arrayValue(data,"followers")) {
            PartyFollowerRuntime runtime;runtime.x=intAt(follower,0);runtime.y=intAt(follower,1);runtime.direction=intAt(follower,2,2);
            runtime.motionFromX=follower.size()>3?follower[3].get<double>():runtime.x;
            runtime.motionFromY=follower.size()>4?follower[4].get<double>():runtime.y;
            runtime.motionElapsed=follower.size()>5?follower[5].get<double>():0;
            runtime.motionDuration=follower.size()>6?follower[6].get<double>():0;
            partyFollowers_.push_back(runtime);
        }
    }
    automaticMapEventIndexDirty_=true;
    if(restoreMap && !savedMovie.empty()) {
        // Decoder/GPU/audio objects are transient. Replay the interrupted clip
        // from its beginning, retaining the interpreter wait until completion.
        videoName_=savedMovie;videoActive_=true;++videoSerial_;
        for(auto* collection:{&runners_,&pendingRunners_})for(auto& runner:*collection)
            if(runner.waitingForVideo==savedMovieSerial)runner.waitingForVideo=videoSerial_;
    }
    const auto& savedZoom=arrayValue(data,"zoomState");
    if(savedZoom.size()==8) {
        zoom_=savedZoom[0].get<double>();zoomPivotX_=savedZoom[1].get<double>();zoomPivotY_=savedZoom[2].get<double>();
        zoomTargetScale_=savedZoom[3].get<double>();zoomTargetPivotX_=savedZoom[4].get<double>();zoomTargetPivotY_=savedZoom[5].get<double>();
        zoomFrameRemainder_=savedZoom[6].get<double>();zoomDurationRemaining_=savedZoom[7].get<int>();
    } else {zoom_=jDouble(pluginState_,"zoom",1.0);zoomTargetScale_=zoom_;zoomDurationRemaining_=0;}
    // Map autoplay is superseded by the exact saved BGM/BGS, as onAfterLoad.
    for(const auto& entry:{std::pair<const char*,const char*>{"currentBgm","bgm"},{"currentBgs","bgs"}}) {
        if(!pluginState_.contains(entry.first))continue;
        const auto& audio=objectValue(pluginState_,entry.first);
        if(!audio.is_object())continue;
        AudioCue cue;cue.category=entry.second;cue.name=jString(audio,"name");
        cue.volume=jInt(audio,"volume",90);cue.pitch=jInt(audio,"pitch",100);cue.pan=jInt(audio,"pan");
        cue.positionSeconds=std::max(0.0,jDouble(audio,"pos"));
        if(cue.name.empty())cue.action="stop";
        audioCues_.push_back(std::move(cue));
    }
    menuPage_=MenuPage::Closed;titleScreenActive_=false;preTitleActive_=false;titleOptionsActive_=false;
    debug_.open=false;debug_.releaseInput=false;resetMapGab();
    updateSprintStamina(0.0);
}
void Game::setSaveDirectory(fs::path directory) {
    if(directory.empty()) {
#if TERMINA_VITA
        directory="ux0:/data/termina/save";
#elif defined(_WIN32)
        if(const char* local=std::getenv("LOCALAPPDATA"))directory=fs::path(local)/"TerminaNative"/"save";
#else
        if(const char* xdg=std::getenv("XDG_DATA_HOME"))directory=fs::path(xdg)/"termina-native"/"save";
        else if(const char* home=std::getenv("HOME"))directory=fs::path(home)/".local"/"share"/"termina-native"/"save";
#endif
        if(directory.empty())directory=fs::current_path()/"user-data"/"save";
    }
    saveDirectory_=std::move(directory);
    framerateCap_=30;
    try {
        const Json settings=loadJson(saveDirectory_/"native-settings.json");
        if (jInt(settings,"framerateCap",30)==60) framerateCap_=60;
    } catch (...) {}
    savefilesScanned_=false;savefiles_.clear();
    if (metaControlsEnabled_) loadMetaControls();
}

void Game::writeMetaControls() {
    if (!metaControlsEnabled_) return;
    try { writeSaveJson(saveDirectory_/"native-meta.json",metaControls_); }
    catch (const std::exception& e) { addDiagnostic(std::string("Could not save meta progress: ")+e.what()); }
}

void Game::loadMetaControls() {
    metaControls_=Json::object();
    for (int id:globalMetaSwitchIds_) switches_[id]=false;
    for (int id:globalMetaVariableIds_) variables_[id]=0;
    try {
        const auto saved=loadJson(saveDirectory_/"native-meta.json");
        if (saved.is_object()) metaControls_=saved;
    } catch (...) {}
    if (!objectValue(metaControls_,"switches").is_object()) metaControls_["switches"]=Json::object();
    if (!objectValue(metaControls_,"variables").is_object()) metaControls_["variables"]=Json::object();
    applyMetaControls();
}

void Game::applyMetaControls(bool adoptMissing) {
    if (!metaControlsEnabled_) return;
    bool changed=false;
    for (int id:globalMetaSwitchIds_) {
        const auto key=std::to_string(id);
        const auto& saved=objectValue(metaControls_,"switches");
        if (saved.contains(key) && saved[key].is_boolean()) switches_[id]=saved[key].get<bool>();
        else if (adoptMissing && switches_.count(id) && switches_[id]) {
            // A locked old slot must not establish an authoritative false
            // value and prevent a later completed old slot being migrated.
            metaControls_["switches"][key]=switches_[id];changed=true;
        }
    }
    for (int id:globalMetaVariableIds_) {
        const auto key=std::to_string(id);
        const auto& saved=objectValue(metaControls_,"variables");
        if (saved.contains(key) && saved[key].is_number_integer()) variables_[id]=saved[key].get<int>();
        else if (adoptMissing && variables_.count(id)) {
            metaControls_["variables"][key]=variables_[id];changed=true;
        }
    }
    if (changed) writeMetaControls();
    eventPageConditionsDirty_=true;
}

void Game::setFramerateCap(int cap) {
    framerateCap_=cap==60?60:30;
    try {
        Json settings=Json::object();
        try { settings=loadJson(saveDirectory_/"native-settings.json"); } catch (...) {}
        if (!settings.is_object()) settings=Json::object();
        settings["framerateCap"]=framerateCap_;
        writeSaveJson(saveDirectory_/"native-settings.json",settings);
    } catch (const std::exception& e) {
        addDiagnostic(std::string("Could not save framerate cap: ")+e.what());
    }
}

void Game::captureSaveAudioState(const Json& state) {
    if(!state.is_object())return;
    for(const auto& channel:{std::pair<const char*,const char*>{"bgm","currentBgm"},{"bgs","currentBgs"}}) {
        if(state.contains(channel.first) && state.at(channel.first).is_object())pluginState_[channel.second]=state.at(channel.first);
    }
}

Json Game::makeSavefileInfo(const Json& contents) const {
    Json info;
    info["title"]=jString(contents,"title");
    info["playtime"]=playtimeText(jDouble(contents,"playTimeSeconds"));
    info["timestamp"]=std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    info["faces"]=Json::array();
    const auto& actors=objectValue(contents,"actors");
    const auto& party=arrayValue(contents,"party");
    for(std::size_t i=0;i<std::min<std::size_t>(4,party.size());++i) {
        const int id=party[i].get<int>();
        const auto key=std::to_string(id);
        const auto& actor=actors.contains(key)?actors.at(key):arrayAt(database("Actors"),static_cast<std::size_t>(std::max(0,id)));
        info["faces"].push_back({jString(actor,"faceName"),jInt(actor,"faceIndex")});
    }
    for(int line=0;line<4;++line) {
        const auto& source=savefileLines_[line];
        std::string text;
        if(source=="time")text=info["playtime"].get<std::string>();
        else if(source=="gold")text=std::to_string(jInt(contents,"gold"));
        else if(source.rfind("variable ",0)==0) {
            try {text=std::to_string(jInt(objectValue(contents,"variables"),std::to_string(std::stoi(source.substr(9))).c_str()));}
            catch (...) {text="0";}
        }
        info["line"+std::to_string(line+1)]=text;
    }
    return info;
}

void Game::refreshSavefiles() const {
    savefiles_.assign(static_cast<std::size_t>(maxSavefiles_),SavefileInfo{});
    Json index=Json::object();
    try {index=loadJson(saveDirectory_/"native-index.json");} catch (...) {}
    for(int id=1;id<=maxSavefiles_;++id) {
        auto& info=savefiles_[static_cast<std::size_t>(id-1)];
        const std::string name="slot"+std::to_string(id)+".json";
        fs::path path=saveDirectory_/name;
        std::error_code ec;
        bool native=fs::is_regular_file(path,ec);
        if(!native) {
            const fs::path backup=path.string()+".bak";ec.clear();
            if(fs::is_regular_file(backup,ec)) {path=backup;native=true;}
        }
        if(!native) {
            path=root_/"save"/name;ec.clear();
            if(!fs::is_regular_file(path,ec))continue;
        }
        info.exists=true;info.path=path;
        try {
            const std::string key=std::to_string(id);
            const auto& entries=objectValue(index,"slots");
            const auto bytes=fs::file_size(path);
            if(native && entries.contains(key) && entries.at(key).value("bytes",std::uintmax_t{0})==bytes &&
                entries.at(key).value("modified",std::int64_t{0})==fs::last_write_time(path).time_since_epoch().count())
                info=parseSavefileInfo(entries.at(key).at("info"));
            else {
                const Json contents=loadJson(path);
                const int format=jInt(contents,"format");
                if(format<1 || format>3)throw std::runtime_error("Unsupported native save format.");
                info=parseSavefileInfo(contents.contains("savefileInfo")?contents.at("savefileInfo"):makeSavefileInfo(contents));
                if(!contents.contains("savefileInfo")) {
                    const auto modified=fs::last_write_time(path);
                    const auto unixTime=std::chrono::time_point_cast<std::chrono::milliseconds>(
                        modified-fs::file_time_type::clock::now()+std::chrono::system_clock::now());
                    info.timestamp=unixTime.time_since_epoch().count();
                }
            }
            info.path=path;
        } catch (...) {info.valid=false;info.path=path;}
    }
    savefilesScanned_=true;
}

void Game::selectSavefileForNewGame() {
    refreshSavefiles();
    int highest=0;
    for(int i=0;i<maxSavefiles_;++i)if(savefiles_[i].exists)highest=i+1;
    lastAccessedSavefile_=1;
    if(highest<maxSavefiles_) {lastAccessedSavefile_=highest+1;return;}
    std::int64_t oldest=std::numeric_limits<std::int64_t>::max();
    for(int i=0;i<maxSavefiles_;++i) {
        if(!savefiles_[i].exists) {lastAccessedSavefile_=i+1;break;}
        if(savefiles_[i].timestamp<oldest) {oldest=savefiles_[i].timestamp;lastAccessedSavefile_=i+1;}
    }
}

void Game::playFileSound(int index) {
    const Json& sound=arrayAt(arrayValue(system_,"sounds"),static_cast<std::size_t>(index));
    AudioCue cue;cue.category="se";cue.name=jString(sound,"name");
    cue.volume=jInt(sound,"volume",90);cue.pitch=jInt(sound,"pitch",100);cue.pan=jInt(sound,"pan");
    if(!cue.name.empty())audioCues_.push_back(std::move(cue));
}

bool Game::openSaveScene(bool eventOrDebug) {
    if(demoActive_ || battle_.active || titleScreenActive_ || preTitleActive_ || fileSceneActive() ||
        (!eventOrDebug && !saveEnabled_))return false;
    refreshSavefiles();
    fileScene_=FileSceneState{};
    fileScene_.returnPage=menuPage_;fileScene_.returnSelection=menuSelection_;fileScene_.returnStage=menuStage_;
    fileScene_.index=std::clamp(lastAccessedSavefile_-1,0,maxSavefiles_-1);
    const int rows=simpleSavefileLayout_?3:5;
    fileScene_.topRow=std::clamp(fileScene_.index-2,0,std::max(0,maxSavefiles_-rows));
    menuPage_=MenuPage::Save;menuStage_=0;
    return true;
}

bool Game::openLoadScene() {
    if(demoActive_ || battle_.active || preTitleActive_ || fileSceneActive() || debug_.open)return false;
    refreshSavefiles();
    fileScene_=FileSceneState{};
    fileScene_.fromTitle=titleScreenActive_;
    fileScene_.returnPage=menuPage_;fileScene_.returnSelection=menuSelection_;fileScene_.returnStage=menuStage_;
    std::int64_t latest=0;
    for(int i=0;i<maxSavefiles_;++i)if(savefiles_[i].valid && savefiles_[i].timestamp>latest) {
        latest=savefiles_[i].timestamp;fileScene_.index=i;
    }
    const int rows=simpleSavefileLayout_?3:5;
    fileScene_.topRow=std::clamp(fileScene_.index-2,0,std::max(0,maxSavefiles_-rows));
    titleScreenActive_=false;menuPage_=MenuPage::Load;menuStage_=0;
    return true;
}

void Game::closeFileScene() {
    menuPage_=fileScene_.returnPage;menuSelection_=fileScene_.returnSelection;menuStage_=fileScene_.returnStage;
    if(fileScene_.fromTitle) {titleScreenActive_=true;titleSelection_=1;}
    debug_.releaseInput=true;
}

void Game::moveFilePage(int delta) {
    if(!fileSceneActive() || !delta)return;
    const int rows=simpleSavefileLayout_?3:5;
    const int previous=fileScene_.index;
    fileScene_.index=std::clamp(fileScene_.index+delta*rows,0,maxSavefiles_-1);
    fileScene_.topRow=std::clamp(fileScene_.topRow+delta*rows,0,std::max(0,maxSavefiles_-rows));
    if(previous!=fileScene_.index)playFileSound(0);
}

void Game::writeSaveSlot(int id) {
    if(id<1 || id>maxSavefiles_ || demoActive_)throw std::runtime_error("Invalid save slot.");
    ++saveCount_; // MV increments on every attempted save.
    Json contents=saveContents();
    const fs::path file=saveDirectory_/("slot"+std::to_string(id)+".json");
    writeSaveJson(file,contents);
    lastAccessedSavefile_=id;
    auto info=parseSavefileInfo(contents.at("savefileInfo"));info.path=file;
    if(savefiles_.size()!=static_cast<std::size_t>(maxSavefiles_))refreshSavefiles();
    savefiles_[static_cast<std::size_t>(id-1)]=std::move(info);
    // Metadata is recoverable from each slot if an interrupted index write
    // follows a successful payload commit. Never report that save as failed.
    try {
        Json index={{"format",1},{"slots",Json::object()}};
        for(int slot=1;slot<=maxSavefiles_;++slot) {
            const auto& saved=savefiles_[static_cast<std::size_t>(slot-1)];
            if(!saved.valid || saved.path.parent_path()!=saveDirectory_)continue;
            Json metadata={{"title",saved.title},{"playtime",saved.playtime},{"timestamp",saved.timestamp},{"faces",saved.faces}};
            for(int line=0;line<4;++line)metadata["line"+std::to_string(line+1)]=saved.lines[line];
            index["slots"][std::to_string(slot)]={{"bytes",fs::file_size(saved.path)},
                {"modified",fs::last_write_time(saved.path).time_since_epoch().count()},{"info",std::move(metadata)}};
        }
        writeSaveJson(saveDirectory_/"native-index.json",index);
    } catch(const std::exception& error) {addDiagnostic("Save metadata will be recovered on next scan: "+std::string(error.what()));}
}

void Game::updateFileScene(double dt,int moveY,int choiceDelta,bool accept,bool cancel) {
    if(cancel) {playFileSound(2);closeFileScene();return;}
    const int direction=moveY?moveY:choiceDelta;
    bool repeat=direction!=0 && direction!=fileScene_.heldDirection;
    const bool wrap=repeat;
    if(direction==0)fileScene_.repeatFrames=0;
    else if(repeat)fileScene_.repeatFrames=24;
    else {
        fileScene_.repeatFrames-=std::clamp(dt,0.0,0.1)*60;
        if(fileScene_.repeatFrames<=0) {repeat=true;fileScene_.repeatFrames+=6;}
    }
    fileScene_.heldDirection=direction;
    if(repeat) {
        const int previous=fileScene_.index;
        int target=previous+(direction>0?1:-1);
        fileScene_.index=wrap?(target+maxSavefiles_)%maxSavefiles_:std::clamp(target,0,maxSavefiles_-1);
        const int rows=simpleSavefileLayout_?3:5;
        if(fileScene_.index<fileScene_.topRow)fileScene_.topRow=fileScene_.index;
        if(fileScene_.index>=fileScene_.topRow+rows)fileScene_.topRow=fileScene_.index-rows+1;
        if(previous!=fileScene_.index)playFileSound(0);
    }
    if(!accept)return;
    try {
        if(menuPage_==MenuPage::Save) {
            writeSaveSlot(fileScene_.index+1);
            playFileSound(5);closeFileScene();
        } else {
            const auto info=savefiles_.at(static_cast<std::size_t>(fileScene_.index));
            if(!info.valid)throw std::runtime_error("No valid native save in this slot.");
            loadSave(info.path);
            debug_.releaseInput=true;
            lastAccessedSavefile_=fileScene_.index+1;
            playFileSound(6);
        }
    } catch(const std::exception& error) {
        fileScene_.error=error.what();playFileSound(3);addDiagnostic("Save/load failed: "+fileScene_.error);
    }
}
} // namespace termina
