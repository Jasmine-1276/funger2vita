#include "termina/game.hpp"

#include <cmath>
#include <cctype>
#include <regex>

namespace termina {
namespace {
// MV String.format substitutes once; percent signs in a name are literal.
std::string formatText(const std::string& format, const std::vector<std::string>& values) {
    std::string text;
    for (std::size_t i = 0; i < format.size();) {
        if (format[i] == '%' && i + 1 < format.size() && format[i + 1] >= '1' && format[i + 1] <= '9') {
            const std::size_t index = format[i + 1] - '1';
            if (index < values.size()) text += values[index];
            else text.append(format, i, 2);
            i += 2;
        } else text += format[i++];
    }
    return text;
}
}

void Game::prepareBattleDisplayNames() {
    battleDisplayNames_.clear();
    const auto& enemies=database("Enemies");
    std::vector<std::string> candidates(enemies.size()),raw(enemies.size());
    std::unordered_map<std::string,int> families;
    const auto withoutOrdinal=[](std::string name) {
        auto first=name.size();
        while(first && std::isdigit(static_cast<unsigned char>(name[first-1])))--first;
        if(first==name.size() || !first || !std::isspace(static_cast<unsigned char>(name[first-1])))return name;
        while(first && std::isspace(static_cast<unsigned char>(name[first-1])))--first;
        if(first)name.resize(first);
        return name;
    };
    for(std::size_t i=1;i<enemies.size();++i) {
        raw[i]=jString(enemies[i],"name");if(raw[i].empty())continue;
        const auto bracket=raw[i].rfind('[');
        if(bracket!=std::string::npos && raw[i].back()==']') {
            // Keep creature identities (Gull bro 1/2), only consider a part's
            // trailing variant number. Numeric-only bracket labels stay intact.
            candidates[i]=raw[i].substr(0,bracket+1)+withoutOrdinal(raw[i].substr(bracket+1,raw[i].size()-bracket-2))+"]";
        } else candidates[i]=withoutOrdinal(raw[i]);
        ++families[candidates[i]];
    }
    std::unordered_set<std::string> distinctTargets;
    for(const auto& troop:database("Troops")) {
        std::unordered_map<std::string,std::string> seen;
        for(const auto& member:arrayValue(troop,"members")) {
            const int id=jInt(member,"enemyId");
            if(id<=0 || static_cast<std::size_t>(id)>=raw.size() || raw[id].empty())continue;
            const auto found=seen.find(candidates[id]);
            if(found!=seen.end() && found->second!=raw[id])distinctTargets.insert(candidates[id]);
            seen[candidates[id]]=raw[id];
        }
    }
    for(std::size_t i=1;i<raw.size();++i)
        if(!raw[i].empty() && raw[i]!=candidates[i] && families[candidates[i]]>1 && !distinctTargets.count(candidates[i]))
            battleDisplayNames_.emplace(static_cast<int>(i),std::make_pair(raw[i],candidates[i]));
}

std::string Game::battleBattlerName(bool enemy, int id) const {
    if (!enemy) return actorName(id);
    if (id < 0 || static_cast<std::size_t>(id) >= battle_.enemies.size()) return {};
    const auto originalName = [this](const BattleEnemy& battler) {
        std::string name=jString(arrayAt(database("Enemies"), battler.enemyId), "name");
        const auto alias=battleDisplayNames_.find(battler.enemyId);
        if(alias==battleDisplayNames_.end() || alias->second.first!=name)return name;
        // Transformations/spawns can produce combinations absent from the
        // authored troop members. Never collapse two different live identities.
        for(const auto& other:battle_.enemies) {
            if(other.enemyId==battler.enemyId)continue;
            const auto otherRaw=jString(arrayAt(database("Enemies"),other.enemyId),"name");
            const auto otherAlias=battleDisplayNames_.find(other.enemyId);
            const auto& otherDisplay=otherAlias!=battleDisplayNames_.end() && otherAlias->second.first==otherRaw?otherAlias->second.second:otherRaw;
            if(otherRaw!=name && otherDisplay==alias->second.second)return name;
        }
        name=alias->second.second;
        return name;
    };
    std::string name = originalName(battle_.enemies[id]);
    int count = 0, letter = 0;
    for (std::size_t index = 0; index < battle_.enemies.size(); ++index) {
        if (originalName(battle_.enemies[index]) != name) continue;
        if (index < static_cast<std::size_t>(id)) ++letter;
        ++count;
    }
    if (count > 1) name += std::string(" ") + static_cast<char>('A' + letter % 26);
    return name;
}

std::vector<BattleLogLine> Game::battleActionText(const BattleAction& action) const {
    const Json& item = arrayAt(database(action.item ? "Items" : "Skills"),
        action.item ? action.itemId : action.skillId);
    if (!item.is_object()) return {};
    const std::string name = jString(item, "name");
    std::vector<BattleLogLine> lines;
    if (battleTextOptions_.fullAction) {
        if (action.item) {
            const auto& messages = objectValue(objectValue(system_, "terms"), "messages");
            const std::string text = formatText(jString(messages, "useItem"),
                {battleBattlerName(action.enemy, action.enemy ? action.subjectIndex : action.actorId), name});
            if (!text.empty()) lines.push_back({text});
        } else {
            const std::string first = jString(item, "message1"), second = jString(item, "message2");
            if (!first.empty()) lines.push_back({battleBattlerName(action.enemy,
                action.enemy ? action.subjectIndex : action.actorId) + formatText(first, {name})});
            if (!second.empty()) lines.push_back({formatText(second, {name})});
        }
    } else {
        // YEP_BattleEngineCore.displayAction/displayText/displayIcon. Blank
        // display names are intentional; do not synthesize a "used" sentence.
        std::string display = name;
        int icon = jInt(item, "iconIndex");
        const std::string note = jString(item, "note");
        static const std::regex textTag(R"(<(?:DISPLAY NAME|DISPLAY TEXT): (.*)>)", std::regex::icase);
        static const std::regex iconTag(R"(<DISPLAY ICON: (\d+)>)", std::regex::icase);
        for (std::sregex_iterator it(note.begin(), note.end(), textTag), end; it != end; ++it)
            display = (*it)[1];
        for (std::sregex_iterator it(note.begin(), note.end(), iconTag), end; it != end; ++it)
            icon = std::stoi((*it)[1]);
        lines.push_back({display, true, true, icon});
        const std::string second = jString(item, "message2");
        if (!second.empty()) lines.push_back({formatText(second, {display}), true});
    }
    return lines;
}

void Game::displayBattleAction(const BattleAction& action) {
    battle_.textCommands.push_back({BattleLogOperation::Clear, {}});
    const auto lines = battleActionText(action);
    for (const auto& line : lines) battle_.textCommands.push_back({BattleLogOperation::Add, line});
    if (lines.empty()) battle_.textCommands.push_back({BattleLogOperation::Wait, {}});
}

void Game::queueBattleText(const std::string& text) {
    if (!text.empty()) battle_.textCommands.push_back({BattleLogOperation::Add, {text}});
}

bool Game::battleTextBusy() const {
    return battle_.textWaitFrames > 0 || !battle_.textCommands.empty();
}

void Game::updateBattleText(double dt) {
    if (!battle_.active || dt <= 0.0) return;
    battle_.textFrameRemainder += dt * 60.0;
    // Window_BattleLog calls at most one queued method per MV frame, and an
    // addText holds for messageSpeed() = 16 frames before the next method.
    while (battle_.textFrameRemainder >= 1.0 - 1e-9) {
        battle_.textFrameRemainder = std::max(0.0, battle_.textFrameRemainder - 1.0);
        if (battle_.textWaitFrames > 0) { --battle_.textWaitFrames; continue; }
        if (battle_.textCommands.empty()) { battle_.textFrameRemainder = 0.0; break; }
        auto command = std::move(battle_.textCommands.front());
        battle_.textCommands.erase(battle_.textCommands.begin());
        switch (command.operation) {
        case BattleLogOperation::Add:
            battle_.textLines.push_back(std::move(command.line));
            battle_.textWaitFrames = 16;
            break;
        case BattleLogOperation::Wait: battle_.textWaitFrames = 16; break;
        case BattleLogOperation::Clear:
            battle_.textLines.clear(); battle_.textBases.clear(); break;
        case BattleLogOperation::PushBase: battle_.textBases.push_back(battle_.textLines.size()); break;
        case BattleLogOperation::PopBase:
            if (!battle_.textBases.empty()) {
                battle_.textLines.resize(std::min(battle_.textLines.size(), battle_.textBases.back()));
                battle_.textBases.pop_back();
            }
            break;
        case BattleLogOperation::WaitForNewLine:
            if (battle_.textLines.size() > (battle_.textBases.empty() ? 0 : battle_.textBases.back()))
                battle_.textWaitFrames = 16;
            break;
        }
    }
}

void Game::endBattleActionText() {
    battle_.textCommands.push_back({BattleLogOperation::WaitForNewLine, {}});
    battle_.textCommands.push_back({BattleLogOperation::Clear, {}});
}

void Game::displayBattleResult(bool enemy, int id, const BattleTextResult& result) {
    const auto& options = battleTextOptions_;
    if (!options.critical && !options.miss && !options.evasion && !options.hp &&
        !options.mp && !options.tp && !options.states && !options.buffs && !options.failure) return;
    const auto& terms = objectValue(system_, "terms");
    const auto& messages = objectValue(terms, "messages");
    const std::string name = battleBattlerName(enemy, id);
    const auto message = [&](const char* key, std::vector<std::string> values) {
        queueBattleText(formatText(jString(messages, key), values));
    };
    if (result.critical && options.critical)
        message(enemy ? "criticalToEnemy" : "criticalToActor", {});
    if (result.missed) {
        if (options.miss) message(result.physical ? (enemy ? "enemyNoHit" : "actorNoHit") : "actionFailure", {name});
    } else if (result.evaded) {
        if (options.evasion) message(result.physical ? "evasion" : "magicEvasion", {name});
    } else {
        if (options.hp && result.hpAffected) {
            const int damage = result.hpDamage;
            if (damage > 0 && result.drain) message(enemy ? "enemyDrain" : "actorDrain",
                {name, stringAt(objectValue(terms, "basic"), 2), std::to_string(damage)});
            else if (damage > 0) message(enemy ? "enemyDamage" : "actorDamage", {name, std::to_string(damage)});
            else if (damage < 0) message(enemy ? "enemyRecovery" : "actorRecovery",
                {name, stringAt(objectValue(terms, "basic"), 2), std::to_string(-damage)});
            else message(enemy ? "enemyNoDamage" : "actorNoDamage", {name});
        }
        const bool alive = enemy ? battle_.enemies[id].hp > 0 : actorState(id).hp > 0;
        const auto resource = [&](int damage, int term, bool drain) {
            if (!damage || !alive) return;
            const char* key = damage < 0 ? (enemy ? "enemyRecovery" : "actorRecovery") :
                drain ? (enemy ? "enemyDrain" : "actorDrain") : (enemy ? "enemyLoss" : "actorLoss");
            if (term == 6 && damage < 0) key = enemy ? "enemyGain" : "actorGain";
            message(key, {name, stringAt(objectValue(terms, "basic"), term), std::to_string(std::abs(damage))});
        };
        if (options.mp) resource(result.mpDamage, 4, result.drain);
        if (options.tp) resource(result.tpDamage, 6, false);
    }
    if (options.states || options.buffs) {
        const auto base = [&](BattleLogOperation operation) { battle_.textCommands.push_back({operation, {}}); };
        const auto startStatus = [&]() { base(BattleLogOperation::PopBase); base(BattleLogOperation::PushBase); };
        const bool affected = !result.addedStates.empty() || !result.removedStates.empty() ||
            !result.addedBuffs.empty() || !result.addedDebuffs.empty() || !result.removedBuffs.empty();
        if (affected) base(BattleLogOperation::PushBase);
        if (options.states) {
            for (int state : result.addedStates) {
                const std::string text = jString(arrayAt(database("States"), state), enemy ? "message2" : "message1");
                if (!text.empty()) { startStatus(); queueBattleText(name + text); }
            }
            for (int state : result.removedStates) {
                const std::string text = jString(arrayAt(database("States"), state), "message4");
                if (!text.empty()) { startStatus(); queueBattleText(name + text); }
            }
        }
        if (options.buffs) {
            const auto buffs = [&](const std::vector<int>& ids, const char* key) {
                for (int param : ids) { startStatus(); message(key, {name, stringAt(objectValue(terms, "params"), param)}); }
            };
            buffs(result.addedBuffs, "buffAdd"); buffs(result.addedDebuffs, "debuffAdd"); buffs(result.removedBuffs, "buffRemove");
        }
        if (affected) { base(BattleLogOperation::WaitForNewLine); base(BattleLogOperation::PopBase); }
    }
    if (options.failure && !result.missed && !result.evaded && !result.success) message("actionFailure", {name});
}
} // namespace termina
