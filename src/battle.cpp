#include "termina/game.hpp"
#include "termina/random.hpp"

#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <regex>
#include <set>

namespace termina {
namespace {

const Json& dbRow(const Json& database, int id) {
    static const Json empty;
    if (id <= 0 || !database.is_array() || static_cast<std::size_t>(id) >= database.size())
        return empty;
    return database[static_cast<std::size_t>(id)];
}

int enemyParam(const BattleEnemy& enemy, const Json& enemies, int paramId) {
    return intAt(dbRow(enemies, enemy.enemyId)["params"], static_cast<std::size_t>(paramId));
}

struct BattleSequenceInfo {
    bool custom = false;
    bool animation = true;
    bool waitBeforeEffects = true;
    int effectCount = 1;
    int initialWait = 10;
};

const BattleSequenceInfo& battleSequenceInfo(const Json& skill) {
    // BEC replaces its default target sequence when these tags exist.
    static std::map<std::string, BattleSequenceInfo> cache;
    const std::string note = jString(skill, "note");
    const auto found = cache.find(note);
    if (found != cache.end()) return found->second;
    BattleSequenceInfo info;
    std::string lower = note;
    std::transform(lower.begin(), lower.end(), lower.begin(),
        [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    const auto begin = lower.find("<target action>");
    const auto end = lower.find("</target action>", begin);
    if (begin != std::string::npos && end != std::string::npos) {
        const std::string sequence = lower.substr(begin, end - begin);
        info.custom = true;
        info.initialWait = 0;
        info.animation = sequence.find("action animation") != std::string::npos;
        info.effectCount = 0;
        std::size_t position = 0;
        while ((position = sequence.find("action effect", position)) != std::string::npos) {
            ++info.effectCount;
            position += 13;
        }
        info.waitBeforeEffects = sequence.find("wait for animation") < sequence.find("action effect");
    }
    return cache.emplace(note, info).first->second;
}

bool hasBoostTag(const Json& data, const std::string& type) {
    const std::string note = jString(data, "note");
    static const std::regex damage(R"(<\s*(?:BP|Boost)\s+(?:DMG|Damage)\s*>)", std::regex::icase);
    static const std::regex repeats(R"(<\s*(?:BP|Boost)\s+Repeats?\s*>)", std::regex::icase);
    return std::regex_search(note, type == "Damage" ? damage : repeats);
}

// Olivia_OctoBattle applies `<BP tag: x%>` multipliers from every state first,
// then `<BP tag: +x>` additions (setupBattleBPMultiplier/Added,
// bpRegenMultipliers/Added).
double applyStateBpModifiers(double value, const std::set<int>& states,
                             const Json& stateDatabase, const std::string& tag) {
    if (states.empty()) return value;
    static std::map<std::string, std::pair<std::regex, std::regex>> patterns;
    auto found = patterns.find(tag);
    if (found == patterns.end()) found = patterns.emplace(tag, std::make_pair(
        std::regex("<\\s*(?:BP|Boost)\\s+" + tag + ":\\s*(\\d+)\\s*(?:%|\xEF\xBC\x85)", std::regex::icase),
        std::regex("<\\s*(?:BP|Boost)\\s+" + tag + ":\\s*([+-]\\d+)\\s*>", std::regex::icase))).first;
    const auto& percent = found->second.first;
    const auto& flat = found->second.second;
    std::smatch match;
    for (const int id : states) {
        const std::string note = jString(dbRow(stateDatabase, id), "note");
        if (std::regex_search(note, match, percent)) value *= std::stod(match[1]) * 0.01;
    }
    for (const int id : states) {
        const std::string note = jString(dbRow(stateDatabase, id), "note");
        if (std::regex_search(note, match, flat)) value += std::stoi(match[1]);
    }
    return value;
}

// `list[index] || list[0]` from Game_Battler.multiplierForBP/additionForBP.
// The entries are non-empty strings (always truthy), so only an index outside
// the list falls back to the first entry.
template <typename T>
T bpListValue(const std::vector<T>& list, int index) {
    if (list.empty()) return T{};
    if (index >= 0 && static_cast<std::size_t>(index) < list.size())
        return list[static_cast<std::size_t>(index)];
    return list.front();
}

int noteInteger(const Json& data, const std::string& tag, int fallback = 0) {
    const std::string note = jString(data, "note");
    if (note.empty()) return fallback;
    static std::map<std::string, std::regex> expressions;
    auto found = expressions.find(tag);
    if (found == expressions.end()) found = expressions.emplace(tag,
        std::regex("<\\s*" + tag + "\\s*:\\s*([+-]?\\d+)\\s*>", std::regex::icase)).first;
    const auto& expression = found->second;
    std::smatch match;
    if (!std::regex_search(note, match, expression)) return fallback;
    return std::stoi(match[1]);
}

bool meetsRequiredBp(const Json& data, int bp) {
    const std::string note = jString(data, "note");
    static const std::regex requirement(
        R"(<\s*Require\s*(>=|<=|>|=|<)?\s*(\d+)\s*BP\s*>)", std::regex::icase);
    std::smatch match;
    if (!std::regex_search(note, match, requirement)) return true;
    const std::string operation = match[1].str();
    const int value = std::stoi(match[2]);
    if (operation == ">") return bp > value;
    if (operation == "=") return bp == value;
    if (operation == "<=") return bp <= value;
    if (operation == "<") return bp < value;
    return bp >= value;
}

int enemyBoostForAction(const BattleEnemy& enemy, const Json& enemyData,
                        const Json& skill, int maxUse) {
    if (enemy.bp <= 0) return 0;
    const std::string note = jString(enemyData, "note");
    static const std::regex boost(R"(<\s*Boost\s+([^:>]+)\s*:\s*([^>]+)\s*>)",
                           std::regex::icase);
    const std::string skillId = "Skill " + std::to_string(jInt(skill, "id"));
    std::smatch match;
    std::string rule;
    for (std::sregex_iterator it(note.begin(), note.end(), boost), end; it != end; ++it) {
        const std::string action = lower((*it)[1].str());
        if (action == lower(skillId) || action == lower(jString(skill, "name"))) {
            rule = lower((*it)[2].str());
            break;
        }
    }
    int amount = 0;
    if (rule == "all" || rule == "full") {
        amount = enemy.bp;
    } else {
        std::smatch amountMatch;
        static const std::regex atLeast(R"(at least\s+(\d+))");
        static const std::regex atMost(R"(at most\s+(\d+))");
        static const std::regex exactly(R"(exactly\s+(\d+))");
        if (std::regex_search(rule, amountMatch, atLeast)) {
            const int threshold = std::stoi(amountMatch[1]);
            if (enemy.bp >= threshold) amount = enemy.bp;
        } else if (std::regex_search(rule, amountMatch, atMost)) {
            const int threshold = std::stoi(amountMatch[1]);
            if (enemy.bp <= threshold) amount = enemy.bp;
        } else if (std::regex_search(rule, amountMatch, exactly)) {
            const int requested = std::stoi(amountMatch[1]);
            if (enemy.bp == requested) amount = requested;
        }
    }
    return std::clamp(amount, 0, std::min(maxUse, enemy.bp));
}

class FormulaReader {
public:
    FormulaReader(const std::string& formula, const std::function<double(const std::string&)>& variable)
        : formula_(formula), variable_(variable) {}

    double read() {
        const double result = expression();
        whitespace();
        if (position_ != formula_.size()) throw std::runtime_error("unexpected formula token");
        return result;
    }

private:
    const std::string& formula_;
    const std::function<double(const std::string&)>& variable_;
    std::size_t position_ = 0;

    void whitespace() {
        while (position_ < formula_.size() &&
               std::isspace(static_cast<unsigned char>(formula_[position_]))) ++position_;
    }

    bool consume(char c) {
        whitespace();
        if (position_ >= formula_.size() || formula_[position_] != c) return false;
        ++position_;
        return true;
    }

    double expression() {
        double value = term();
        while (true) {
            if (consume('+')) value += term();
            else if (consume('-')) value -= term();
            else return value;
        }
    }

    double term() {
        double value = power();
        while (true) {
            if (consume('*')) value *= power();
            else if (consume('/')) {
                const double divisor = power();
                if (divisor == 0.0) throw std::runtime_error("division by zero");
                value /= divisor;
            } else return value;
        }
    }

    double power() {
        double value = unary();
        if (consume('^')) value = std::pow(value, power());
        return value;
    }

    double unary() {
        if (consume('+')) return unary();
        if (consume('-')) return -unary();
        return primary();
    }

    std::string identifier() {
        whitespace();
        const std::size_t begin = position_;
        while (position_ < formula_.size()) {
            const unsigned char c = static_cast<unsigned char>(formula_[position_]);
            if (!(std::isalnum(c) || c == '_' || c == '.')) break;
            ++position_;
        }
        if (begin == position_) throw std::runtime_error("expected a value");
        return formula_.substr(begin, position_ - begin);
    }

    double primary() {
        whitespace();
        if (consume('(')) {
            const double value = expression();
            if (!consume(')')) throw std::runtime_error("missing closing parenthesis");
            return value;
        }
        if (position_ < formula_.size() &&
            (std::isdigit(static_cast<unsigned char>(formula_[position_])) ||
             formula_[position_] == '.')) {
            char* end = nullptr;
            const double value = std::strtod(formula_.c_str() + position_, &end);
            if (end == formula_.c_str() + position_) throw std::runtime_error("invalid number");
            position_ = static_cast<std::size_t>(end - formula_.c_str());
            return value;
        }

        const std::string name = identifier();
        if (consume('(')) {
            std::vector<double> arguments;
            if (!consume(')')) {
                do {
                    arguments.push_back(expression());
                } while (consume(','));
                if (!consume(')')) throw std::runtime_error("missing function parenthesis");
            }
            if (name == "Math.max" && !arguments.empty())
                return *std::max_element(arguments.begin(), arguments.end());
            if (name == "Math.min" && !arguments.empty())
                return *std::min_element(arguments.begin(), arguments.end());
            if (name == "Math.floor" && arguments.size() == 1) return std::floor(arguments[0]);
            if (name == "Math.ceil" && arguments.size() == 1) return std::ceil(arguments[0]);
            if (name == "Math.round" && arguments.size() == 1) return std::round(arguments[0]);
            if (name == "Math.abs" && arguments.size() == 1) return std::abs(arguments[0]);
            throw std::runtime_error("unsupported formula function " + name);
        }
        if (name == "true") return 1.0;
        if (name == "false") return 0.0;
        return variable_(name);
    }
};

int currentActorId(const Game& game, const BattleState& battle) {
    if (battle.actorIndex >= game.partyActorIds().size()) return 0;
    return game.partyActorIds()[battle.actorIndex];
}

int targetScope(const Json& item) {
    return jInt(item, "scope");
}

bool rollChance(double chance) {
    chance = std::clamp(chance, 0.0, 1.0);
    return chance >= 1.0 ||
        (chance > 0.0 && randomUnit() < chance);
}

bool rollEffectChance(const Json& effect) {
    return rollChance(jDouble(effect, "value1", 1.0));
}

bool menuEffectValid(const Json& effect,const ActorRuntime& actor,int maxHp,int maxMp) {
    const int code=jInt(effect,"code"),id=jInt(effect,"dataId");
    if(code==44)return true;
    if(code==11)return actor.hp<maxHp || jDouble(effect,"value1")<0 || jDouble(effect,"value2")<0;
    if(code==12)return actor.mp<maxMp || jDouble(effect,"value1")<0 || jDouble(effect,"value2")<0;
    if(code==13)return actor.tp<100;
    if(code==21)return id>0 && !actor.states.count(id);
    if(code==22)return actor.states.count(id)!=0;
    return false;
}

int actorSkillFromNotes(const Game& game, int actorId) {
    const Json& actor = dbRow(game.database("Actors"), actorId);
    const std::string note = jString(actor, "note");
    std::smatch match;
    const std::regex idTag(R"(<\s*Replace Attack:\s*(\d+)\s*>)", std::regex::icase);
    if (std::regex_search(note, match, idTag)) return std::stoi(match[1]);
    return 1;
}

} // namespace

std::vector<int> Game::battleStateIcons(bool enemy, int id) const {
    const std::set<int>* states = nullptr;
    const std::array<int, 8>* buffs = nullptr;
    if (enemy) {
        if (id < 0 || static_cast<std::size_t>(id) >= battle_.enemies.size()) return {};
        const auto& actor = battle_.enemies[id];
        if (actor.hp <= 0 || actor.hidden || actor.escaped) return {};
        states = &actor.states; buffs = &actor.buffs;
    } else {
        const auto* actor = findActorState(id);
        if (!actor || actor->hp <= 0) return {};
        states = &actor->states; buffs = &actor->buffs;
    }
    std::vector<int> ordered(states->begin(), states->end()), icons;
    std::sort(ordered.begin(), ordered.end(), [this](int a, int b) {
        const int pa = jInt(dbRow(database("States"), a), "priority");
        const int pb = jInt(dbRow(database("States"), b), "priority");
        return pa != pb ? pa > pb : a < b;
    });
    for (int state : ordered) {
        const int icon = jInt(dbRow(database("States"), state), "iconIndex");
        if (icon > 0) icons.push_back(icon);
    }
    for (std::size_t param = 0; param < buffs->size(); ++param) {
        const int level = (*buffs)[param];
        if (level != 0) icons.push_back((level > 0 ? 32 : 48) + (std::abs(level) - 1) * 8 + static_cast<int>(param));
    }
    return icons;
}

int Game::battleStateIcon(bool enemy, int id) const {
    const auto visual = battle_.stateIconVisuals.find(enemy ? -id - 1 : id);
    return visual == battle_.stateIconVisuals.end() ? 0 : visual->second.icon;
}

const Json& Game::actorEquipData(int actorId, std::size_t slot) const {
    const ActorRuntime* actor = findActorState(actorId);
    const Json& data = dbRow(database("Actors"), actorId);
    const int equipId = actor ? actor->equips.at(slot) : intAt(objectValue(data, "equips"), slot);
    const auto slots = menuEquipSlots(actorId);
    bool weapon = slot < slots.size() && slots[slot] == 1;
    return dbRow(database(weapon ? "Weapons" : "Armors"), equipId);
}

// IDs here are database actor IDs or troop enemy indices, never party indices.
std::vector<const Json*> Game::battleTraitObjects(bool enemy, int id) const {
    std::vector<const Json*> objects;
    objects.reserve(16);
    if (enemy) {
        if (id < 0 || static_cast<std::size_t>(id) >= battle_.enemies.size()) return objects;
        const BattleEnemy& battler = battle_.enemies[id];
        objects.push_back(&dbRow(database("Enemies"), battler.enemyId));
        for (int stateId : battler.states) objects.push_back(&dbRow(database("States"), stateId));
    } else {
        const ActorRuntime* battler = findActorState(id);
        const Json& actor = dbRow(database("Actors"), id);
        objects.push_back(&actor);
        objects.push_back(&dbRow(database("Classes"), battler ? battler->classId : jInt(actor, "classId")));
        for (std::size_t slot = 0; slot < 8; ++slot) {
            const Json& equip = actorEquipData(id, slot);
            if (equip.is_object()) objects.push_back(&equip);
        }
        if (battler) for (int stateId : battler->states)
            objects.push_back(&dbRow(database("States"), stateId));
    }
    return objects;
}

double Game::battleTrait(bool enemy, int id, int code, int dataId, bool multiply) const {
    double value = multiply ? 1.0 : 0.0;
    for (const Json* object : battleTraitObjects(enemy, id)) {
        for (const Json& trait : objectValue(*object, "traits")) {
            if (jInt(trait, "code") != code || jInt(trait, "dataId") != dataId) continue;
            if (multiply) value *= jDouble(trait, "value", 1.0);
            else value += jDouble(trait, "value");
        }
    }
    return value;
}

int Game::battleParam(bool enemy, int id, int paramId) const {
    if (!enemy) return actorParam(id, paramId);
    const BattleEnemy& battler = battle_.enemies.at(id);
    const double value = enemyParam(battler, database("Enemies"), paramId) *
        battleTrait(true, id, 21, paramId, true) * (1.0 + battler.buffs[paramId] * 0.25);
    return std::max(paramId == 1 ? 0 : 1, static_cast<int>(std::floor(value + 0.5)));
}

int Game::battleRestriction(bool enemy, int id) const {
    int result = 0;
    for (const Json* object : battleTraitObjects(enemy, id))
        result = std::max(result, jInt(*object, "restriction"));
    return result;
}

int Game::battleAttackSkill(int actorId) const {
    const Json& weapon = actorEquipData(actorId, 0);
    // WeaponSkill, loaded after WeaponUnleash, gives the first weapon priority.
    const int weaponSkill = noteInteger(weapon, "skill_id", 0);
    if (weaponSkill > 0) return weaponSkill;
    return actorSkillFromNotes(*this, actorId);
}

int Game::battleSkillMpCost(int actorId, const Json& skill) const {
    return static_cast<int>(std::floor(jInt(skill, "mpCost") *
        battleTrait(false, actorId, 23, 4, true)));
}

std::string Game::battlebackName(int layer) const {
    const auto& overrides = objectValue(pluginState_, "battlebacks");
    const char* overrideKey = layer == 1 ? "back1" : "back2";
    if (overrides.contains(overrideKey)) return jString(overrides, overrideKey);
    const char* mapKey = layer == 1 ? "battleback1Name" : "battleback2Name";
    if (jBool(map_.raw, "specifyBattleback", true)) return jString(map_.raw, mapKey);
    // System battlebacks are only used by MV's editor battle test. Normal
    // indoor maps with no specified backdrop deliberately have no image.
    return {};
}

int Game::battleActorPattern(int actorId) const {
    const auto found = battle_.actorVisuals.find(actorId);
    const std::string name = actorBattlerName(actorId);
    const double frames = found != battle_.actorVisuals.end() && found->second.name == name &&
        found->second.motion == battleActorMotionIndex(actorId) ? found->second.frames : 0.0;
    // The authored dodge sheets contain a three-pose movement, not an idle.
    // Hold its final pose until the common event restores the normal sheet.
    if (lower(name).find("_dodge") != std::string::npos)
        return std::min(2, static_cast<int>(frames / 12.0));
    const int phase = static_cast<int>(frames / 12.0) % 4;
    return phase < 3 ? phase : 1;
}

bool Game::canUseBattleAction(int actorId, const Json& data, bool item) const {
    const ActorRuntime* actor = findActorState(actorId);
    if (!actor || actor->hp <= 0 || battleRestriction(false, actorId) >= 4 || !data.is_object()) return false;
    const int occasion = jInt(data, "occasion");
    if (occasion != 0 && occasion != 1) return false;
    if (item) {
        const auto owned = itemCounts_.find(jInt(data, "id"));
        return owned != itemCounts_.end() && owned->second > 0;
    }
    if (actor->mp < battleSkillMpCost(actorId, data) || actor->tp < jInt(data, "tpCost")) return false;
    const int skillId = jInt(data, "id"), type = jInt(data, "stypeId");
    for (const Json* object : battleTraitObjects(false, actorId)) {
        for (const Json& trait : objectValue(*object, "traits")) {
            if ((jInt(trait, "code") == 44 && jInt(trait, "dataId") == skillId) ||
                (jInt(trait, "code") == 42 && jInt(trait, "dataId") == type)) return false;
        }
    }
    const int required1 = jInt(data, "requiredWtypeId1"), required2 = jInt(data, "requiredWtypeId2");
    if (required1 || required2) {
        bool equipped = false;
        for (std::size_t slot = 0; slot < 8; ++slot) {
            const int typeId = jInt(actorEquipData(actorId, slot), "wtypeId", -1);
            equipped = equipped || typeId == required1 || typeId == required2;
        }
        if (!equipped) return false;
    }
    const auto position = std::find(partyActorIds_.begin(), partyActorIds_.end(), actorId);
    const std::size_t index = std::distance(partyActorIds_.begin(), position);
    return meetsRequiredBp(data, index < battle_.actorBoostUse.size() ? battle_.actorBoostUse[index] : 0);
}

void Game::changeBattleState(bool enemy, int id, int stateId, bool add) {
    const Json& data = dbRow(database("States"), stateId);
    if (!data.is_object()) return;
    auto& states = enemy ? battle_.enemies.at(id).states : actorState(id).states;
    auto& turns = enemy ? battle_.enemies.at(id).stateTurns : actorState(id).stateTurns;
    auto& freeTurns = enemy ? battle_.enemies.at(id).freeStateTurns : actorState(id).freeStateTurns;
    int& hp = enemy ? battle_.enemies.at(id).hp : actorState(id).hp;
    if (!add) {
        states.erase(stateId);
        turns.erase(stateId);
        freeTurns.erase(stateId);
        if (stateId == 1 && hp == 0) hp = 1;
        return;
    }
    if (hp <= 0) return;
    for (const Json* object : battleTraitObjects(enemy, id))
        for (const Json& trait : objectValue(*object, "traits"))
            if (jInt(trait, "code") == 14 && jInt(trait, "dataId") == stateId) return;
    if (stateId == 1) {
        states.clear();
        turns.clear();
        freeTurns.clear();
        (enemy ? battle_.enemies.at(id).buffs : actorState(id).buffs).fill(0);
        (enemy ? battle_.enemies.at(id).buffTurns : actorState(id).buffTurns).fill(0);
        hp = 0;
    }
    states.insert(stateId);
    const int minimum = jInt(data, "minTurns", 1);
    turns[stateId] = randomRange(minimum,std::max(minimum,jInt(data,"maxTurns",minimum)));
    // BEC gives self-applied action-end states one free decrement.
    if (jInt(data, "autoRemovalTiming") == 1 && battle_.turnActionsPrepared &&
        battle_.nextTurnAction > 0 && battle_.nextTurnAction <= battle_.turnActions.size()) {
        const auto& action = battle_.turnActions[battle_.nextTurnAction - 1];
        if (enemy == action.enemy && id == (enemy ? action.subjectIndex : action.actorId))
            freeTurns.insert(stateId);
    }
}

void Game::updateBattleStateTurns(bool enemy, int id, int timing) {
    auto& states = enemy ? battle_.enemies.at(id).states : actorState(id).states;
    auto& turns = enemy ? battle_.enemies.at(id).stateTurns : actorState(id).stateTurns;
    auto& freeTurns = enemy ? battle_.enemies.at(id).freeStateTurns : actorState(id).freeStateTurns;
    for (auto it = states.begin(); it != states.end();) {
        const int stateId = *it++;
        const Json& data = dbRow(database("States"), stateId);
        if (jInt(data, "autoRemovalTiming") != timing) continue;
        if (!turns.count(stateId)) {
            const int minimum = jInt(data, "minTurns", 1);
            turns[stateId] = randomRange(minimum,std::max(minimum,jInt(data,"maxTurns",minimum)));
        }
        if (freeTurns.erase(stateId)) continue;
        if (--turns[stateId] <= 0) {
            changeBattleState(enemy, id, stateId, false);
            if (battleTextOptions_.states) {
                BattleTextResult result; result.success = true;
                result.removedStates.push_back(stateId);
                displayBattleResult(enemy, id, result);
            }
        }
    }
}

void Game::regenerateBattleBattlers() {
    const auto regenerate = [this](bool enemy, int id, int popupIndex) {
        int& hp = enemy ? battle_.enemies[id].hp : actorState(id).hp;
        int& mp = enemy ? battle_.enemies[id].mp : actorState(id).mp;
        if (hp > 0) {
            const int maxHp = battleParam(enemy, id, 0), maxMp = battleParam(enemy, id, 1);
            int hpGain = static_cast<int>(std::floor(maxHp * battleTrait(enemy, id, 22, 7, false)));
            if (!jBool(system_, "optSlipDeath")) hpGain = std::max(hpGain, 1 - hp);
            const int mpGain = static_cast<int>(std::floor(maxMp * battleTrait(enemy, id, 22, 8, false)));
            hp = std::clamp(hp + hpGain, 0, maxHp);
            mp = std::clamp(mp + mpGain, 0, maxMp);
            if (hpGain) battle_.damagePopups.push_back({-hpGain, popupIndex, 0.0, enemy, false});
            else if (mpGain) battle_.damagePopups.push_back({-mpGain, popupIndex, 0.0, enemy, true});
            if (!enemy) actorState(id).tp = std::clamp(actorState(id).tp +
                static_cast<int>(std::floor(100 * battleTrait(false, id, 22, 9, false))), 0, 100);
        }
        updateBattleStateTurns(enemy, id, 2);
        auto& buffs = enemy ? battle_.enemies[id].buffs : actorState(id).buffs;
        auto& turns = enemy ? battle_.enemies[id].buffTurns : actorState(id).buffTurns;
        for (std::size_t i = 0; i < buffs.size(); ++i)
            if (turns[i] > 0 && --turns[i] == 0) {
                buffs[i] = 0;
                if (battleTextOptions_.buffs) {
                    BattleTextResult result; result.success = true;
                    result.removedBuffs.push_back(static_cast<int>(i));
                    displayBattleResult(enemy, id, result);
                }
            }
    };
    for (std::size_t i = 0; i < partyActorIds_.size(); ++i) regenerate(false, partyActorIds_[i], i);
    for (std::size_t i = 0; i < battle_.enemies.size(); ++i)
        if (!battle_.enemies[i].hidden && !battle_.enemies[i].escaped) regenerate(true, i, i);
}

std::vector<SkillEntry> Game::skillEntries(int actorId) const {
    std::set<int> learned;
    const ActorRuntime* state = findActorState(actorId);
    if (state) learned = state->skills;
    const Json& actor = arrayAt(database("Actors"), static_cast<std::size_t>(std::max(0, actorId)));
    const int classId = state ? state->classId : jInt(actor, "classId");
    const Json& klass = arrayAt(database("Classes"), static_cast<std::size_t>(std::max(0, classId)));
    const int level = state ? state->level :
        std::max(1, jInt(actor, "initialLevel", 1));
    const Json& learnings = objectValue(klass, "learnings");
    if (learnings.is_array()) for (const Json& learning : learnings) {
        if (jInt(learning, "level", 1) <= level) learned.insert(jInt(learning, "skillId"));
    }
    const auto addTraitSkills = [&learned](const Json& data) {
        const Json& traits = objectValue(data, "traits");
        if (!traits.is_array()) return;
        for (const Json& trait : traits)
            if (jInt(trait, "code") == 43) learned.insert(jInt(trait, "dataId"));
    };
    addTraitSkills(actor);
    addTraitSkills(klass);
    if (state) {
        for (std::size_t slot = 0; slot < state->equips.size(); ++slot)
            addTraitSkills(actorEquipData(actorId, slot));
        for (const int stateId : state->states)
            addTraitSkills(dbRow(database("States"), stateId));
    }

    std::vector<SkillEntry> result;
    const Json& skills = database("Skills");
    for (const int id : learned) {
        if (id <= 0 || static_cast<std::size_t>(id) >= skills.size()) continue;
        const Json& skill = skills[static_cast<std::size_t>(id)];
        if (!skill.is_object()) continue;
        // MV lists known skills even when their occasion prevents use. In
        // particular Wrench toss becomes the never-usable skill 387 after use.
        if (battle_.active && jInt(skill, "stypeId") != 1) continue;
        result.push_back(SkillEntry{
            id, battleSkillMpCost(actorId, skill), jInt(skill, "tpCost"),
            jInt(skill, "iconIndex"), jString(skill, "name"),
            jString(skill, "description")
        });
    }
    return result;
}

bool Game::useMenuItem(int itemId, int actorId) {
    const Json& item = dbRow(database("Items"), itemId);
    const auto owned = itemCounts_.find(itemId);
    const int occasion = jInt(item, "occasion");
    if (!item.is_object() || owned == itemCounts_.end() || owned->second <= 0 ||
        (occasion != 0 && occasion != (battle_.active ? 1 : 2))) {
        return false;
    }

    const Json& effects = objectValue(item, "effects");
    std::vector<int> targetIds;
    const int scope=jInt(item,"scope");
    if(scope==8 || scope==10)targetIds=partyActorIds_;
    else if(actorId>0)targetIds.push_back(actorId);
    bool valid=false;
    for(const auto& effect:effects) {
        if(jInt(effect,"code")==44)valid=true;
        for(int id:targetIds) {
            const auto& target=actorState(id);
            if(scope>=7 && scope<=10 && (target.hp<=0)!=(scope==9 || scope==10))continue;
            valid=valid || menuEffectValid(effect,target,actorParam(id,0),actorParam(id,1));
        }
    }
    if(!valid)return false;
    double pharmacy=0.0;bool pharmacyUser=false;
    for(int id:partyActorIds_)if(actorState(id).hp>0 && battleRestriction(false,id)<4) {
        pharmacyUser=true;
        pharmacy=std::max(pharmacy,battleTrait(false,id,23,3,true));
    }
    if(!pharmacyUser)pharmacy=1.0;
    bool invokesCommonEvent = false;
    Json readingRunners = Json::array();
    bool used = false;
    for (const Json& effect : effects) {
        const int code = jInt(effect, "code");
        if (code == 44) {
            const int commonEventId = jInt(effect, "dataId");
            startReservedCommonEvent(commonEventId);
            if (jInt(item, "itypeId") == 2 && commonEventId > 0) {
                const auto remember = [&](const EventRunner& runner) {
                    if (runner.active && runner.commonEventId == commonEventId)
                        readingRunners.push_back(runner.serial);
                };
                for (const auto& runner : runners_) remember(runner);
                for (const auto& runner : pendingRunners_) remember(runner);
            }
            invokesCommonEvent = true;
            used = true;
        } else if (code == 11 || code == 12 || code == 13 ||
                   code == 21 || code == 22) {
            for (const int targetId : targetIds) {
                ActorRuntime& target = actorState(targetId);
                if(scope>=7 && scope<=10 && (target.hp<=0)!=(scope==9 || scope==10))continue;
                const double value1 = jDouble(effect, "value1");
                const double value2 = jDouble(effect, "value2");
                const double recovery=battleTrait(false,targetId,23,2,true)*pharmacy;
                if (code == 11) target.hp = std::clamp(
                    target.hp + static_cast<int>(std::floor((actorParam(targetId, 0) * value1 + value2)*recovery)),
                    0, actorParam(targetId, 0));
                else if (code == 12) target.mp = std::clamp(
                    target.mp + static_cast<int>(std::floor((actorParam(targetId, 1) * value1 + value2)*recovery)),
                    0, actorParam(targetId, 1));
                else if (code == 13) target.tp = std::clamp(
                    target.tp + static_cast<int>(std::floor(value1)), 0, 100);
                else if (code == 21 && jInt(effect, "dataId") > 0 &&
                         rollEffectChance(effect))
                    changeBattleState(false,targetId,jInt(effect,"dataId"),true);
                else if (code == 22 && rollEffectChance(effect))
                    changeBattleState(false,targetId,jInt(effect,"dataId"),false);
                used = true;
            }
        }
    }

    const bool document = jInt(item, "itypeId") == 2 && invokesCommonEvent;
    if (document) {
        Json& reading = pluginState_["reading"];
        if (!reading.is_object()) reading = Json::object();
        reading["activeRunners"] = std::move(readingRunners);
        Json& readItems = reading["readItems"];
        if (!readItems.is_object()) readItems = Json::object();
        readItems[std::to_string(itemId)] = true;
        const std::string name = lower(jString(item, "name"));
        std::string sigil;
        if (name.find("skin bible - gro-goroth") != std::string::npos) sigil = "grogoroth";
        else if (name.find("skin bible - rher") != std::string::npos) sigil = "rher";
        else if (name.find("skin bible - alll-mer") != std::string::npos) sigil = "alllmer";
        else if (name.find("skin bible - vinushka") != std::string::npos) sigil = "vinushka";
        else if (name.find("skin bible - sylvian") != std::string::npos) sigil = "sylvian";
        else if (name.find("skin bible - god of fear and hunger") != std::string::npos)
            sigil = "fear_and_hunger";
        if (!sigil.empty()) {
            Json& sigils = reading["unlockedSigils"];
            if (!sigils.is_object()) sigils = Json::object();
            sigils[sigil] = true;
        }
    }

    if (!used) return false;
    if (jBool(item, "consumable", false)) {
        const int previousCount = owned->second;
        const int nextCount = previousCount - 1;
        noteItemCountChange(itemId, previousCount, nextCount);
        if (nextCount <= 0) itemCounts_.erase(owned);
        else owned->second = nextCount;
    }
    return true;
}

bool Game::useMenuSkill(int actorId, int skillId) {
    const Json& skill = dbRow(database("Skills"), skillId);
    const int occasion = jInt(skill, "occasion");
    if (!skill.is_object() || (occasion != 0 && occasion != 2)) return false;
    ActorRuntime& actor = actorState(actorId);
    const int mpCost = battleSkillMpCost(actorId, skill);
    const int tpCost = jInt(skill, "tpCost");
    if (actor.mp < mpCost || actor.tp < tpCost) return false;

    std::vector<int> targets;
    const int scope = jInt(skill, "scope");
    if (scope == 8 || scope == 10) targets = partyActorIds_;
    else if (menuPage_ == MenuPage::Skills && menuStage_ == 3 &&
        menuSelection_ >= 0 && static_cast<std::size_t>(menuSelection_) < partyActorIds_.size())
        targets.push_back(partyActorIds_[menuSelection_]);
    else if (actorId > 0) targets.push_back(actorId);
    bool valid=false;
    for(const auto& effect:objectValue(skill,"effects")) {
        if(jInt(effect,"code")==44)valid=true;
        for(int id:targets) {
            const auto& target=actorState(id);
            if(scope>=7 && scope<=10 && (target.hp<=0)!=(scope==9 || scope==10))continue;
            valid=valid || menuEffectValid(effect,target,actorParam(id,0),actorParam(id,1));
        }
    }
    if(!valid)return false;
    actor.mp-=mpCost;actor.tp-=tpCost;
    bool used = false;
    for (const Json& effect : objectValue(skill, "effects")) {
        const int code = jInt(effect, "code");
        if (code == 44) {
            startReservedCommonEvent(jInt(effect, "dataId"));
            used = true;
        } else if (code == 11 || code == 12 || code == 13 || code == 21 || code == 22) {
            for (const int targetId : targets) {
                ActorRuntime& target = actorState(targetId);
                if(scope>=7 && scope<=10 && (target.hp<=0)!=(scope==9 || scope==10))continue;
                const double recovery=battleTrait(false,targetId,23,2,true);
                if (code == 11) target.hp = std::clamp(target.hp + static_cast<int>(std::floor(
                    (actorParam(targetId, 0) * jDouble(effect, "value1") + jDouble(effect, "value2"))*recovery)),
                    0, actorParam(targetId, 0));
                else if (code == 12) target.mp = std::clamp(target.mp + static_cast<int>(std::floor(
                    (actorParam(targetId, 1) * jDouble(effect, "value1") + jDouble(effect, "value2"))*recovery)),
                    0, actorParam(targetId, 1));
                else if (code == 13) target.tp = std::clamp(target.tp +
                    static_cast<int>(std::floor(jDouble(effect, "value1"))), 0, 100);
                else if (code == 21 && jInt(effect, "dataId") > 0 &&
                         rollEffectChance(effect))
                    changeBattleState(false,targetId,jInt(effect,"dataId"),true);
                else if (code == 22 && rollEffectChance(effect))
                    changeBattleState(false,targetId,jInt(effect,"dataId"),false);
                used = true;
            }
        }
    }
    if (!used) {
        actor.mp += mpCost;
        actor.tp += tpCost;
    }
    return used;
}

bool Game::equipMenuItem(int itemId, int actorId, InventoryKind kind) {
    if (actorId <= 0 || (kind != InventoryKind::Weapons && kind != InventoryKind::Armors))
        return false;
    const bool weapon = kind == InventoryKind::Weapons;
    const Json& databaseItems = database(weapon ? "Weapons" : "Armors");
    const Json& item = dbRow(databaseItems, itemId);
    auto& inventory = weapon ? weaponCounts_ : armorCounts_;
    const auto owned = inventory.find(itemId);
    if (!item.is_object() || owned == inventory.end() || owned->second <= 0) return false;
    const int equipType = jInt(item, "etypeId", weapon ? 1 : 0);
    if (equipType <= 0 || equipType > 8) return false;

    ActorRuntime& actor = actorState(actorId);
    const auto slots = menuEquipSlots(actorId);
    const auto position = std::find(slots.begin(), slots.end(), equipType);
    if (position == slots.end()) return false;
    const std::size_t slot = static_cast<std::size_t>(position - slots.begin());
    const Json& actorData = dbRow(database("Actors"), actorId);
    const Json& klass = dbRow(database("Classes"), actor.classId);
    const int typeId = jInt(item, weapon ? "wtypeId" : "atypeId");
    const int equipTraitCode = weapon ? 51 : 52;
    bool allowed = false;
    for (const Json* data : {&actorData, &klass}) {
        const Json& traits = objectValue(*data, "traits");
        if (!traits.is_array()) continue;
        for (const Json& trait : traits) {
            if (jInt(trait, "code") == equipTraitCode && jInt(trait, "dataId") == typeId)
                allowed = true;
        }
    }
    if (!allowed && typeId > 0) {
        addDiagnostic("Cannot equip " + jString(item, "name") + ": actor " +
            std::to_string(actorId) + " is not permitted to use its equipment type.");
        return false;
    }
    if (slot >= actor.equips.size()) return false;
    if (actor.equips[slot] == itemId) return false;

    const int previous = actor.equips[slot];
    if (previous > 0) ++inventory[previous];
    if (--owned->second <= 0) inventory.erase(owned);
    actor.equips[slot] = itemId;
    return true;
}

void Game::updateMenuInput(int moveX, int moveY, bool action, bool accept, int choiceDelta) {
    updatePauseMenuInput(moveX, moveY, action || accept, choiceDelta);
}

void Game::resetMapGab() {
    gabText_.clear();gabVisible_=false;mapGabQueue_.clear();
    mapGabFramesRemaining_=mapGabOpacity_=0;mapGabCurrentValid_=false;
}

void Game::queueMapGab(const std::string& text, bool force) {
    if(text.empty())return;
    if(force) {mapGabQueue_.clear();mapGabCurrentValid_=false;mapGabFramesRemaining_=0;}
    else if(gabAntiRepeat_ && ((mapGabCurrentValid_ && gabText_==text) ||
        std::find(mapGabQueue_.begin(),mapGabQueue_.end(),text)!=mapGabQueue_.end()))return;
    mapGabQueue_.push_back(text);
    updateMapGab(0);
}

void Game::updateMapGab(double dt) {
    if(!gabVisible_ && mapGabQueue_.empty())return;
    double frames=std::max(0.0,dt)*60.0;
    const double elapsed=std::min(frames,mapGabFramesRemaining_);
    mapGabFramesRemaining_-=elapsed;frames-=elapsed;
    if(mapGabFramesRemaining_<=0)mapGabOpacity_=std::max(0.0,mapGabOpacity_-frames*gabFadeRate_);
    if(mapGabOpacity_<=0 && !mapGabQueue_.empty()) {
        gabText_=std::move(mapGabQueue_.front());mapGabQueue_.erase(mapGabQueue_.begin());
        mapGabCurrentValid_=true;
        static const std::regex escape(R"(\\(.*?)\[(.*?)\])",std::regex::icase);
        const auto plain=std::regex_replace(gabText_,escape,"");
        std::size_t length=1; // GabText appends a trailing space in the source plugin.
        for(unsigned char ch:plain){if((ch&0xc0)!=0x80)++length;if(ch>=0xf0)++length;}
        mapGabFramesRemaining_=gabBaseWaitFrames_+length*gabFramesPerCharacter_;
        mapGabOpacity_=255;
        pluginState_["gab"]["text"]=gabText_;
    }
    const bool visible=mapGabOpacity_>0;
    if(visible!=gabVisible_)pluginState_["gab"]["visible"]=visible;
    gabVisible_=visible;
}

void Game::queueBattleGab(const std::string& text, bool force) {
    if (text.empty()) return;
    if (force) {
        battle_.gabQueue.clear();
        battle_.gabCurrentValid = false;
        battle_.gabFramesRemaining = 0.0;
        // ForceGab clears the queue and fades out the current window first.
    } else if (gabAntiRepeat_ && ((battle_.gabCurrentValid && battle_.gabText == text) ||
        std::find(battle_.gabQueue.begin(), battle_.gabQueue.end(), text) != battle_.gabQueue.end())) {
        return;
    }
    battle_.gabQueue.push_back(text);
    updateBattleGab(0.0);
}

void Game::updateBattleGab(double dt) {
    if (!battle_.active) return;
    double frames = std::max(0.0, dt) * 60.0;
    if (battle_.gabFramesRemaining > 0.0) {
        const double elapsed = std::min(frames, battle_.gabFramesRemaining);
        battle_.gabFramesRemaining -= elapsed;
        frames -= elapsed;
    }
    if (battle_.gabFramesRemaining <= 0.0)
        battle_.gabOpacity = std::max(0.0, battle_.gabOpacity - frames * gabFadeRate_);
    if (battle_.gabOpacity > 0.0 || battle_.gabQueue.empty()) return;
    battle_.gabText = std::move(battle_.gabQueue.front());
    battle_.gabCurrentValid = true;
    battle_.gabQueue.erase(battle_.gabQueue.begin());
    // YEP_GabWindow.startCountdown strips bracketed escape codes, then uses
    // JavaScript string length (UTF-16 code units), including GabText's trailing space.
    static const std::regex escape(R"(\\(.*?)\[(.*?)\])", std::regex::icase);
    const std::string text = std::regex_replace(battle_.gabText, escape, "");
    std::size_t length = 1;
    for (unsigned char ch : text) {
        if ((ch & 0xc0) != 0x80) ++length;
        if (ch >= 0xf0) ++length;
    }
    battle_.gabFramesRemaining = gabBaseWaitFrames_ + length * gabFramesPerCharacter_;
    battle_.gabOpacity = 255.0;
}

void Game::startBattle(EventRunner& runner, int troopId, bool canEscape, bool canLose) {
    const Json& troop = dbRow(database("Troops"), troopId);
    const Json& members = objectValue(troop, "members");
    if (troopId <= 0 || !troop.is_object() || !members.is_array()) {
        addDiagnostic("Battle command requested invalid troop " + std::to_string(troopId) +
            " on map " + std::to_string(map_.id) + ".");
        runner.battleResult = 2;
        return;
    }
    battle_ = BattleState{};
    animations_.erase(std::remove_if(animations_.begin(), animations_.end(),
        [](const AnimationPlayback& playback) { return playback.battle; }),
        animations_.end());
    battleAnimationQueueFrames_ = 0.0;
    battle_.active = true;
    battle_.troopId = troopId;
    battle_.canEscape = canEscape;
    battle_.canLose = canLose;
    battle_.runnerSerial = runner.serial;
    // MV Game_Screen.onBattleStart erases the previous battle's picture bank.
    // Map pictures (stamina, ammo, event overlays) remain separate and survive.
    pluginState_["battlePictures"] = Json::object();
    if (debug_.combatDisabled) {
        runner.waitingForBattle = false;
        runner.battleResult = 0;
        debugWinBattle();
        return;
    }
    battle_.actorBoostPoints.resize(partyActorIds_.size(), 0);
    // Game_Battler.setupBattleBP: BP_StartBattle adjusted by current states.
    for (std::size_t i = 0; i < partyActorIds_.size(); ++i) {
        const double start = applyStateBpModifiers(battleBpStart_,
            actorState(partyActorIds_[i]).states, database("States"), "Battle Start");
        battle_.actorBoostPoints[i] = std::clamp(
            static_cast<int>(start), 0, battleBpMaxStored_);
    }
    battle_.actorBoostUse.resize(partyActorIds_.size(), 0);
    battle_.actorUsedBpThisTurn.resize(partyActorIds_.size(), false);
    for (std::size_t i = 0; i < partyActorIds_.size(); ++i) actorState(partyActorIds_[i]);
    for (const Json& member : members) {
        const int enemyId = jInt(member, "enemyId");
        const Json& enemy = dbRow(database("Enemies"), enemyId);
        if (!enemy.is_object()) {
            addDiagnostic("Troop " + std::to_string(troopId) +
                " contains invalid enemy " + std::to_string(enemyId) + ".");
            continue;
        }
        BattleEnemy battler;
        battler.enemyId = enemyId;
        battler.maxHp = std::max(1, enemyParam(battler, database("Enemies"), 0));
        battler.maxMp = std::max(0, enemyParam(battler, database("Enemies"), 1));
        battler.hp = battler.maxHp;
        battler.mp = battler.maxMp;
        battler.x = jInt(member, "x");
        battler.y = jInt(member, "y");
        battler.hidden = jBool(member, "hidden");
        // Game_Battler.setupBattleBP: BP_StartBattle plus the enemy's own tag
        // (no states exist yet at battle start).
        battler.bp = std::clamp(battleBpStart_ +
            noteInteger(enemy, "(?:BP|Boost) Battle Start", 0), 0, battleBpMaxStored_);
        battle_.enemies.push_back(std::move(battler));
    }
    if (battle_.enemies.empty()) {
        addDiagnostic("Battle command troop " + std::to_string(troopId) + " has no valid enemies.");
        finishBattle(2);
        return;
    }
    runner.waitingForBattle = true;
    updateBattleEvents();
    battle_.waitingForBattleStartEvent = std::any_of(
        pendingRunners_.begin(), pendingRunners_.end(), [](const EventRunner& eventRunner) {
            return eventRunner.active && eventRunner.battleTroopEvent;
        });
}

void Game::finishBattle(int result) {
    if (!battle_.active) return;
    for (int id : partyActorIds_) {
        ActorRuntime& actor = actorState(id);
        for (auto it = actor.states.begin(); it != actor.states.end();) {
            const int stateId = *it++;
            if (jBool(dbRow(database("States"), stateId), "removeAtBattleEnd"))
                changeBattleState(false, id, stateId, false);
        }
        actor.buffs.fill(0);
        actor.buffTurns.fill(0);
        actor.freeStateTurns.clear();
        if (result == 2 && battle_.canLose && actor.hp <= 0) {
            actor.hp = 1;
            actor.states.erase(1);
        }
    }
    battle_.active = false;
    battle_.finishing = false;
    battle_.result = result;
    battle_.pendingResult = -1;
    battle_.pendingTitleReturn = false;
    battleAnimationQueueFrames_ = 0.0;
    battle_.actionPlayback.reset();
    animations_.erase(std::remove_if(animations_.begin(), animations_.end(),
        [](const AnimationPlayback& playback) { return playback.battle; }),
        animations_.end());
    const auto resume = [this, result](EventRunner& runner) {
        if (runner.serial == battle_.runnerSerial) {
            runner.waitingForBattle = false;
            runner.battleResult = result;
        }
    };
    for (EventRunner& runner : runners_) resume(runner);
    for (EventRunner& runner : pendingRunners_) resume(runner);
    battle_.mode = BattleMenuMode::Result;
    if (result == 0) battle_.log.push_back("Victory");
    else if (result == 1) battle_.log.push_back("Escaped");
    else battle_.log.push_back("Defeat");
}

void Game::checkBattleEnd() {
    if (!battle_.active) return;
    for (int id : partyActorIds_) {
        ActorRuntime& actor = actorState(id);
        if (actor.hp <= 0 && !actor.states.count(1)) {
            actor.states.clear();
            actor.stateTurns.clear();
            actor.freeStateTurns.clear();
            actor.buffs.fill(0);
            actor.buffTurns.fill(0);
            actor.states.insert(1);
        }
        else if (actor.hp > 0) actor.states.erase(1);
    }
    bool enemyCollapseActive = false;
    for (BattleEnemy& enemy : battle_.enemies) {
        if (enemy.hp > 0) {
            enemy.collapseStarted = false;
            enemy.collapseFramesRemaining = 0.0;
            continue;
        }
        if (enemy.hidden || enemy.escaped) continue;
        if (!enemy.collapseStarted) {
            enemy.collapseStarted = true;
            enemy.collapseType = 0;
            const int index = static_cast<int>(&enemy - battle_.enemies.data());
            for (const Json* object : battleTraitObjects(true, index))
                for (const Json& trait : objectValue(*object, "traits"))
                    if (jInt(trait, "code") == 63)
                        enemy.collapseType = std::max(enemy.collapseType, jInt(trait, "dataId"));
            // The supplied database uses normal (0) and no-collapse (3).
            // MV performs no visual effect or sound for type 3.
            enemy.collapseFramesRemaining = enemy.collapseType == 3 ? 0.0 :
                BattleEnemy::kCollapseDurationFrames;
            const Json& sound = arrayAt(objectValue(system_, "sounds"), 11);
            if (enemy.collapseType != 3 && !jString(sound, "name").empty()) {
                AudioCue cue;
                cue.category = "se"; cue.name = jString(sound, "name");
                cue.volume = jInt(sound, "volume", 90);
                cue.pitch = jInt(sound, "pitch", 100); cue.pan = jInt(sound, "pan");
                audioCues_.push_back(std::move(cue));
            }
        }
        enemyCollapseActive = enemyCollapseActive ||
            enemy.collapseFramesRemaining > 0.0;
    }
    // Olivia_OctoBattle "Death Removal": a battler that dies loses its stored BP
    // (Game_Battler.addState override).
    if (battleBpDeathRemoval_) {
        for (std::size_t i = 0; i < partyActorIds_.size() && i < battle_.actorBoostPoints.size(); ++i)
            if (actorState(partyActorIds_[i]).hp <= 0) battle_.actorBoostPoints[i] = 0;
        for (BattleEnemy& enemy : battle_.enemies)
            if (enemy.hp <= 0) enemy.bp = 0;
    }
    const bool anyEnemyAlive = std::any_of(battle_.enemies.begin(), battle_.enemies.end(),
        [](const BattleEnemy& enemy) {
            return !enemy.hidden && !enemy.escaped && enemy.hp > 0;
        });
    if (!anyEnemyAlive) {
        if (battleAnimationQueueFrames_ > 0.0 || enemyCollapseActive || battleTextBusy() || battle_.actionFinishing) {
            battle_.finishing = true;
            battle_.pendingResult = 0;
            return;
        }
        finishBattle(0);
        return;
    }
    const bool anyActorAlive = std::any_of(partyActorIds_.begin(), partyActorIds_.end(),
        [this](int actorId) { return actorState(actorId).hp > 0; });
    if (!anyActorAlive) {
        if (battleAnimationQueueFrames_ > 0.0 || enemyCollapseActive || battleTextBusy() || battle_.actionFinishing) {
            battle_.finishing = true;
            battle_.pendingResult = 2;
            battle_.pendingTitleReturn = !battle_.canLose;
        } else if (battle_.canLose) finishBattle(2);
        else startGameOver();
    }
}

void Game::updateBattleEvents(int troopPageSpan, bool turnEnding) {
    if (!battle_.active) return;
    if (battle_.actionPlayback || battle_.actionFinishing || battleTextBusy()) return;
    const auto busy = [](const EventRunner& runner) {
        return runner.active && runner.battleTroopEvent;
    };
    if (std::any_of(runners_.begin(), runners_.end(), busy) ||
        std::any_of(pendingRunners_.begin(), pendingRunners_.end(), busy)) return;
    const Json& troop = dbRow(database("Troops"), battle_.troopId);
    const Json& pages = objectValue(troop, "pages");
    if (!pages.is_array()) return;

    for (std::size_t i = 0; i < pages.size(); ++i) {
        const Json& page = pages[i];
        const int span = jInt(page, "span", -1);
        if (troopPageSpan >= 0 && span != troopPageSpan) continue;
        const std::string key = std::to_string(i) + ":" +
            (span == 0 ? "once" : std::to_string(battle_.turn));
        if (span < 2 && battle_.triggeredTroopPages.count(key) != 0) continue;
        const Json& conditions = objectValue(page, "conditions");
        if (!jBool(conditions, "turnEnding") && !jBool(conditions, "turnValid") &&
            !jBool(conditions, "enemyValid") && !jBool(conditions, "actorValid") &&
            !jBool(conditions, "switchValid")) continue;
        bool met = true;
        if (jBool(conditions, "turnEnding") && !turnEnding) met = false;
        const int turnA = jInt(conditions, "turnA");
        const int turnB = jInt(conditions, "turnB");
        if (jBool(conditions, "turnValid")) {
            met = met && (turnB > 0 ? (battle_.turn >= 1 && battle_.turn >= turnA &&
                battle_.turn % turnB == turnA % turnB) : battle_.turn == turnA);
        }
        if (met && jBool(conditions, "switchValid"))
            met = switchValue(jInt(conditions, "switchId"));
        if (met && jBool(conditions, "enemyValid")) {
            const int index = jInt(conditions, "enemyIndex");
            met = index >= 0 && static_cast<std::size_t>(index) < battle_.enemies.size() &&
                battle_.enemies[static_cast<std::size_t>(index)].hp * 100 <=
                battle_.enemies[static_cast<std::size_t>(index)].maxHp *
                    jInt(conditions, "enemyHp");
        }
        if (met && jBool(conditions, "actorValid")) {
            const int actorId = jInt(conditions, "actorId");
            const ActorRuntime& actor = actorState(actorId);
            met = actor.hp * 100 <= actorParam(actorId, 0) * jInt(conditions, "actorHp");
        }
        if (!met) continue;

        const Json& list = objectValue(page, "list");
        if (!list.is_array() || list.empty()) continue;
        EventRunner runner;
        runner.serial = nextRunnerSerial_++;
        runner.mapId = map_.id;
        runner.battleTroopEvent = true;
        runner.battleTroopPageIndex = static_cast<int>(i);
        runner.stack.push_back(EventFrame{list, 0});
        pendingRunners_.push_back(std::move(runner));
        if (span < 2) battle_.triggeredTroopPages.insert(key);
        return;
    }
}

void Game::updateBattleInput(int moveX, int moveY, bool accept, int choiceDelta, bool cancelPressed) {
    if (!battle_.active || battle_.finishing || dialogue_.visible) return;
    if (battle_.actionPlayback || battle_.actionFinishing || battleTextBusy()) return;
    const int navigation = choiceDelta != 0 ? choiceDelta :
        moveY != 0 ? moveY : moveX * 2;
    const int delta = navigation < 0 ? -1 : navigation > 0 ? 1 : 0;
    const bool troopEventRunning =
        std::any_of(runners_.begin(), runners_.end(), [](const EventRunner& runner) {
            return runner.active && runner.battleTroopEvent;
        }) ||
        std::any_of(pendingRunners_.begin(), pendingRunners_.end(), [](const EventRunner& runner) {
            return runner.active && runner.battleTroopEvent;
        });
    if (troopEventRunning || battle_.waitingForBattleStartEvent ||
        battle_.waitingForTurnEvent || battle_.waitingForTurnEndEvent ||
        battle_.waitingForMomentEvent || battle_.turnActionsPrepared) return;
    const auto& party = partyActorIds_;
    if (party.empty()) {
        if (battle_.canLose) finishBattle(2);
        else startGameOver();
        return;
    }
    const auto findNextLivingActor = [this]() {
        while (battle_.actorIndex < partyActorIds_.size() &&
               (actorState(partyActorIds_[battle_.actorIndex]).hp <= 0 ||
                battleRestriction(false, partyActorIds_[battle_.actorIndex]) >= 4 ||
                (battle_.extraTurn && !battle_.extraTurnActors.count(partyActorIds_[battle_.actorIndex]))))
            ++battle_.actorIndex;
        if (battle_.actorIndex >= partyActorIds_.size()) resolveBattleRound();
    };
    if (battle_.mode == BattleMenuMode::Equip) {
        // Reuse the equipment rules without opening a separate pause scene or
        // allowing actor switching. Commit a changed loadout as this actor's action.
        if ((cancelPressed || (accept && battle_.selection == 3)) && battle_.equipStage == 1) {
            battle_.mode = BattleMenuMode::ActorCommand;
            battle_.selection = 6;
            if (battle_.equipChanged) {
                BattleAction action;
                action.actorId = party[battle_.actorIndex];
                action.equipment = true;
                battle_.actions.push_back(action);
                // Equipment cannot be boosted; return any reserved rev points.
                const auto index = battle_.actorIndex;
                if (index < battle_.actorBoostUse.size() && index < battle_.actorBoostPoints.size()) {
                    battle_.actorBoostPoints[index] = std::min(battleBpMaxStored_,
                        battle_.actorBoostPoints[index] + battle_.actorBoostUse[index]);
                    battle_.actorBoostUse[index] = 0;
                }
                battle_.equipChanged = false;
                ++battle_.actorIndex;
                battle_.selection = 0;
                findNextLivingActor();
            }
            return;
        }
        const auto savedPage = menuPage_;
        const int savedStage = menuStage_, savedSelection = menuSelection_;
        const int savedActor = menuActorIndex_, savedSlot = menuEquipSlot_;
        menuPage_ = MenuPage::Equip; menuStage_ = battle_.equipStage;
        menuSelection_ = battle_.selection; menuActorIndex_ = static_cast<int>(battle_.actorIndex);
        menuEquipSlot_ = battle_.equipSlot;
        if (cancelPressed) cancelPauseMenu();
        else updatePauseMenuInput(0, 0, accept, delta);
        battle_.equipStage = menuStage_; battle_.selection = menuSelection_;
        battle_.equipSlot = menuEquipSlot_;
        menuPage_ = savedPage; menuStage_ = savedStage; menuSelection_ = savedSelection;
        menuActorIndex_ = savedActor; menuEquipSlot_ = savedSlot;
        return;
    }
    if (cancelPressed) {
        const auto refundBoost = [this](std::size_t index) {
            if (index >= battle_.actorBoostUse.size() || index >= battle_.actorBoostPoints.size()) return false;
            const int reserved = battle_.actorBoostUse[index];
            battle_.actorBoostPoints[index] = std::clamp(battle_.actorBoostPoints[index] + reserved, 0, battleBpMaxStored_);
            battle_.actorBoostUse[index] = 0;
            return reserved > 0;
        };
        const bool refundedCurrent = refundBoost(battle_.actorIndex);
        if (battle_.mode == BattleMenuMode::Target) {
            battle_.mode = battle_.targetMenuMode;
            battle_.selection = battle_.targetMenuSelection;
            battle_.listTopRow = battle_.targetMenuTopRow;
            battle_.pendingItem = false;
            battle_.pendingSkillId = 0;
            battle_.pendingItemId = 0;
            return;
        } else if (battle_.mode != BattleMenuMode::ActorCommand) {
            const bool wasItem = battle_.mode == BattleMenuMode::Item;
            battle_.mode = BattleMenuMode::ActorCommand;
            battle_.pendingItem = false;
            battle_.pendingSkillId = 0;
            battle_.pendingItemId = 0;
            battle_.selection = wasItem ? 4 : 1;
            battle_.listTopRow = 0;
            return;
        }
        // Cancelling uncommitted revs belongs to the current actor. A second
        // cancel can then return to a previously selected action.
        if (refundedCurrent) return;
        if (!battle_.actions.empty()) {
            const BattleAction previous = battle_.actions.back();
            battle_.actions.pop_back();
            const auto actor = std::find(party.begin(), party.end(), previous.actorId);
            battle_.actorIndex = std::distance(party.begin(), actor);
            refundBoost(battle_.actorIndex);
            battle_.selection = 0;
            if (previous.equipment) {
                // Gear changed immediately, so rewinding input must retain
                // its action cost rather than permitting a free attack.
                battle_.mode = BattleMenuMode::Equip;
                battle_.equipStage = 1;
                battle_.equipChanged = true;
            }
            return;
        }
    }

    findNextLivingActor();
    if (!battle_.active || battle_.actorIndex >= party.size()) return;
    const auto setTargetSelection = [this, &findNextLivingActor](const Json& actionData, bool isItem) {
        battle_.pendingItem = isItem;
        battle_.pendingItemId = isItem ? jInt(actionData, "id") : 0;
        battle_.pendingSkillId = isItem ? 0 : jInt(actionData, "id");
        const int scope = targetScope(actionData);
        if (scope == 0 || (!battleSelectHelpWindowEnabled_ && scope != 1 && scope != 7 && scope != 9)) {
            BattleAction action;
            action.actorId = currentActorId(*this, battle_);
            action.skillId = battle_.pendingSkillId;
            action.itemId = battle_.pendingItemId;
            action.item = isItem;
            action.targetIndex = 0;
            action.boostPoints = battle_.actorBoostUse[battle_.actorIndex];
            battle_.actions.push_back(action);
            battle_.mode = BattleMenuMode::ActorCommand;
            battle_.selection = 0;
            ++battle_.actorIndex;
            findNextLivingActor();
        } else {
            battle_.targetMenuMode = battle_.mode;
            battle_.targetMenuSelection = battle_.selection;
            battle_.targetMenuTopRow = battle_.listTopRow;
            battle_.mode = BattleMenuMode::Target;
            battle_.selection = 0;
            const auto targets = battleTargetIndices();
            if (!targets.empty()) {
                if (battleTargetsEnemies() && battleVisualEnemySelectEnabled_)
                    battle_.selection = static_cast<int>(targets.size()) - 1;
                else if (scope == 11) battle_.selection = static_cast<int>(battle_.actorIndex);
                else if(isItem && scope==7) {
                    const auto user=std::find(targets.begin(),targets.end(),static_cast<int>(battle_.actorIndex));
                    if(user!=targets.end())battle_.selection=static_cast<int>(std::distance(targets.begin(),user));
                }
                else if (scope == 9) {
                    for (std::size_t i = 0; i < partyActorIds_.size(); ++i)
                        if (actorState(partyActorIds_[i]).hp <= 0) { battle_.selection = i; break; }
                }
            }
            battle_.targetIndex = targets.empty() ? 0 : targets[battle_.selection];
        }
    };

    if (battle_.mode == BattleMenuMode::Target) {
        const auto targets = battleTargetIndices();
        if (targets.empty()) {
            battle_.mode = BattleMenuMode::ActorCommand;
            battle_.pendingItem = false;
            battle_.pendingItemId = 0;
            battle_.pendingSkillId = 0;
            battle_.selection = 0;
            battle_.log.push_back("No valid targets.");
            return;
        }
        const Json& pending = dbRow(database(battle_.pendingItem ? "Items" : "Skills"),
            battle_.pendingItem ? battle_.pendingItemId : battle_.pendingSkillId);
        const int scope = targetScope(pending);
        const bool locked = scope != 1 && scope != 7 && scope != 9;
        if (!locked) battle_.selection = std::clamp(battle_.selection + delta, 0,
            static_cast<int>(targets.size()) - 1);
        battle_.targetIndex =
            targets[static_cast<std::size_t>(battle_.selection)];
        if (accept) {
            if (scope == 9 && actorState(partyActorIds_[battle_.targetIndex]).hp > 0) return;
            BattleAction action;
            action.actorId = currentActorId(*this, battle_);
            action.skillId = battle_.pendingSkillId;
            action.itemId = battle_.pendingItemId;
            action.item = battle_.pendingItem;
            action.targetIndex =
                targets[static_cast<std::size_t>(battle_.selection)];
            action.boostPoints = battle_.actorBoostUse[battle_.actorIndex];
            battle_.actions.push_back(action);
            battle_.mode = BattleMenuMode::ActorCommand;
            battle_.pendingItem = false;
            battle_.pendingItemId = 0;
            battle_.pendingSkillId = 0;
            battle_.selection = 0;
            ++battle_.actorIndex;
            findNextLivingActor();
        }
        return;
    }

    if (battle_.mode == BattleMenuMode::Skill) {
        const auto skills = skillEntries(currentActorId(*this, battle_));
        const int selectionDelta = std::abs(navigation) == 2 ? delta : delta * 2;
        const int next = battle_.selection + selectionDelta;
        if (next >= 0 && next < static_cast<int>(skills.size())) battle_.selection = next;
        battle_.listTopRow = std::clamp(battle_.listTopRow,
            std::max(0, battle_.selection / 2 - 3), battle_.selection / 2);
        if (accept && !skills.empty()) {
            const SkillEntry& choice = skills[static_cast<std::size_t>(battle_.selection)];
            const Json& skill = dbRow(database("Skills"), choice.id);
            if (!canUseBattleAction(currentActorId(*this, battle_), skill)) return;
            setTargetSelection(skill, false);
        }
        return;
    }

    if (battle_.mode == BattleMenuMode::Item) {
        const auto items = inventoryEntries(InventoryKind::Items);
        std::vector<InventoryEntry> usable;
        for (const InventoryEntry& item : items) {
            const Json& data = dbRow(database("Items"), item.id);
            const int occasion = jInt(data, "occasion");
            if (occasion == 0 || occasion == 1) usable.push_back(item);
        }
        const int selectionDelta = std::abs(navigation) == 2 ? delta : delta * 2;
        const int next = battle_.selection + selectionDelta;
        if (next >= 0 && next < static_cast<int>(usable.size())) battle_.selection = next;
        battle_.listTopRow = std::clamp(battle_.listTopRow,
            std::max(0, battle_.selection / 2 - 3), battle_.selection / 2);
        if (accept && !usable.empty()) {
            const Json& item = dbRow(database("Items"), usable[static_cast<std::size_t>(battle_.selection)].id);
            setTargetSelection(item, true);
        }
        return;
    }

    battle_.selection = std::clamp(battle_.selection + delta, 0, 6);
    if (!accept) return;
    const int actorId = currentActorId(*this, battle_);
    if (actorId <= 0) return;
    if (battle_.selection == 0) {
        const Json& attack = dbRow(database("Skills"), battleAttackSkill(actorId));
        if (canUseBattleAction(actorId, attack)) setTargetSelection(attack, false);
    } else if (battle_.selection == 1) {
        battle_.mode = BattleMenuMode::Skill;
        battle_.selection = 0;
        battle_.listTopRow = 0;
    } else if (battle_.selection == 2) {
        if (battle_.actorIndex < battle_.actorBoostPoints.size() &&
            battle_.actorIndex < battle_.actorBoostUse.size() &&
            battle_.actorBoostPoints[battle_.actorIndex] > 0 &&
            battle_.actorBoostUse[battle_.actorIndex] < battleBpMaxUse_) {
            --battle_.actorBoostPoints[battle_.actorIndex];
            ++battle_.actorBoostUse[battle_.actorIndex];
            battle_.selection=0;
        }
    } else if (battle_.selection == 3) {
        BattleAction action;
        action.actorId = actorId;
        action.skillId = 2;
        action.targetIndex = static_cast<int>(battle_.actorIndex);
        action.boostPoints = battle_.actorBoostUse[battle_.actorIndex];
        if (!canUseBattleAction(actorId, dbRow(database("Skills"), 2))) return;
        battle_.actions.push_back(action);
        ++battle_.actorIndex;
        battle_.selection = 0;
        findNextLivingActor();
    } else if (battle_.selection == 4) {
        battle_.mode = BattleMenuMode::Item;
        battle_.selection = 0;
        battle_.listTopRow = 0;
    } else if (battle_.selection == 6) {
        battle_.mode = BattleMenuMode::Equip;
        battle_.equipStage = 1; battle_.equipSlot = 0; battle_.selection = 0;
        battle_.equipChanged = false;
    } else {
        if (!battle_.canEscape) return;
        BattleAction action;
        action.actorId = actorId;
        action.escape = true;
        battle_.actions.push_back(action);
        ++battle_.actorIndex;
        battle_.selection = 0;
        findNextLivingActor();
    }
}

int Game::battleActorMotionIndex(int actorId) const {
    const auto motion=[](BattleActorMotion value) {return static_cast<int>(value);};
    const auto found = actors_.find(actorId);
    if (found == actors_.end()) return motion(BattleActorMotion::Walk);
    const ActorRuntime& actor = found->second;
    const auto party = std::find(partyActorIds_.begin(), partyActorIds_.end(), actorId);
    const std::size_t index = static_cast<std::size_t>(std::distance(partyActorIds_.begin(), party));
    // Sprite_Actor.refreshMotion and YEP_BattleEngineCore's idle/wait motions.
    const bool inputting = !battle_.turnActionsPrepared && battle_.actorIndex == index;
    if (inputting && actor.hp > 0) return motion(BattleActorMotion::Walk);
    int stateMotion = 0;
    int priority = -1;
    for (int id : actor.states) {
        const Json& state = dbRow(database("States"), id);
        if (jInt(state, "priority") > priority) {
            priority = jInt(state, "priority");
            stateMotion = jInt(state, "motion");
        }
    }
    if (actor.hp <= 0 || stateMotion == 3) return motion(BattleActorMotion::Dead);
    if (stateMotion == 2) return motion(BattleActorMotion::Sleep);
    if (std::any_of(battle_.actions.begin(), battle_.actions.end(),
            [actorId](const BattleAction& action) {
                return action.actorId == actorId && (action.guard || action.skillId == 2);
            })) return motion(BattleActorMotion::Guard);
    if (stateMotion == 1) return motion(BattleActorMotion::Abnormal);
    if (actor.hp < actorParam(actorId, 0) / 4) return motion(BattleActorMotion::Dying);
    // Actors awaiting input use 'walk'; actors with a selected action use 'wait'.
    return motion(index >= battle_.actorIndex && !battle_.turnActionsPrepared ? BattleActorMotion::Walk : BattleActorMotion::Wait);
}

void Game::resolveBattleRound() {
    if (!battle_.active) return;
    // YEP's default sequence waits for the action animation before ACTION
    // EFFECT, then waits for collapse before advancing to the next subject.
    if (battle_.actionPlayback) {
        auto& pending = *battle_.actionPlayback;
        if (!pending.animationsStarted) {
            if (battleTextBusy()) return;
            battleAnimationQueueFrames_ += pending.initialWait;
            queueBattleAnimations(pending.animations, pending.targets, pending.enemyTargets);
            pending.animationsStarted = true;
        }
        if (pending.waitBeforeEffects && battleAnimationQueueFrames_ > 0.0) return;
        if (!pending.effectsApplied) {
            applyBattleActionEffects(pending.action, pending.targets,
                pending.enemyTargets, pending.boostPoints, true);
            pending.effectsApplied = true;
        }
        if (pending.repeatsRemaining > 1) {
            // numRepeats duplicates BEC target-sequence visits. Each visit has
            // its own ACTION ANIMATION / WAIT / ACTION EFFECT, not just damage.
            if (battleAnimationQueueFrames_ > 0.0) return;
            // BEC's setup keeps targets immortal through the target list and
            // releases them in finish. A lethal first hit must still show the
            // second swing; native damage handling already ignores zero-HP parts.
            pending.targets.erase(std::remove_if(pending.targets.begin(), pending.targets.end(),
                [this, &pending](int target) {
                    if (pending.enemyTargets) {
                        const auto& enemy = battle_.enemies[target];
                        return enemy.hidden || enemy.escaped;
                    }
                    return false;
                }), pending.targets.end());
            const bool subjectAlive = pending.action.enemy ? battle_.enemies[pending.action.subjectIndex].hp > 0 :
                actorState(pending.action.actorId).hp > 0;
            if (subjectAlive) {
                --pending.repeatsRemaining;
                pending.animationsStarted = false;
                pending.effectsApplied = false;
                return;
            }
        }
        const BattleActionPlayback playback = std::move(*battle_.actionPlayback);
        battle_.actionPlayback.reset();
        finishBattleActionEffects(playback.action);
        if(!battle_.extraTurn)updateBattleStateTurns(playback.action.enemy,
            playback.action.enemy ? playback.action.subjectIndex : playback.action.actorId, 1);
        if (battleTextOptions_.states) {
            const auto& states = playback.action.enemy ? battle_.enemies[playback.action.subjectIndex].states :
                actorState(playback.action.actorId).states;
            int priority = -1;
            std::string text;
            for (int id : states) {
                const auto& state = dbRow(database("States"), id);
                const auto message = jString(state, "message3");
                if (!message.empty() && jInt(state, "priority") > priority) {
                    priority = jInt(state, "priority"); text = message;
                }
            }
            if (!text.empty()) queueBattleText(battleBattlerName(playback.action.enemy,
                playback.action.enemy ? playback.action.subjectIndex : playback.action.actorId) + text);
        }
        endBattleActionText();
        checkBattleEnd();
        updateBattleEvents();
        return;
    }
    if (battle_.actionFinishing) {
        if (battleTextBusy() || battleAnimationQueueFrames_ > 0.0 || std::any_of(
            battle_.enemies.begin(), battle_.enemies.end(), [](const BattleEnemy& enemy) {
                return enemy.collapseStarted && enemy.collapseFramesRemaining > 0.0;
            })) return;
        battle_.actionFinishing = false;
        const auto commonEvents = std::move(battle_.actionCommonEvents);
        battle_.actionCommonEvents.clear();
        for (int id : commonEvents) startReservedCommonEvent(id);
        battle_.forcedAction = false;
        updateBattleEvents();
        return;
    }
    if (battleTextBusy()) return;
    if (battle_.finishing) {
        // HIME_EndPhaseTriggers checks eligible troop pages before allowing a
        // lethal action to leave battle. Their Show Text/GabText must survive.
        updateBattleEvents();
        const auto activeEvent = [](const EventRunner& runner) {
            return runner.active && runner.battleTroopEvent;
        };
        if (dialogue_.visible || std::any_of(runners_.begin(), runners_.end(), activeEvent) ||
            std::any_of(pendingRunners_.begin(), pendingRunners_.end(), activeEvent)) return;
        const bool enemyCollapseActive = std::any_of(
            battle_.enemies.begin(), battle_.enemies.end(),
            [](const BattleEnemy& enemy) {
                return !enemy.hidden && !enemy.escaped &&
                    enemy.collapseStarted &&
                    enemy.collapseFramesRemaining > 0.0;
            });
        if (battleAnimationQueueFrames_ <= 0.0 && !enemyCollapseActive) {
            if (battle_.pendingTitleReturn) {
                battle_.finishing = false;
                battle_.pendingTitleReturn = false;
                startGameOver();
            } else {
                finishBattle(battle_.pendingResult);
            }
        }
        return;
    }
    const auto troopEventActive = [](const EventRunner& runner) {
        return runner.active && runner.battleTroopEvent;
    };
    const auto waitingForTroopEvents = [this, &troopEventActive]() {
        return std::any_of(runners_.begin(), runners_.end(), troopEventActive) ||
            std::any_of(pendingRunners_.begin(), pendingRunners_.end(), troopEventActive);
    };

    if (!battle_.waitingForTurnEvent && !battle_.waitingForTurnEndEvent &&
        !battle_.turnActionsResolved && !battle_.turnActionsPrepared && !battle_.extraTurn) {
        ++battle_.turn;
        updateBattleEvents(-1, false);
        battle_.waitingForTurnEvent = true;
    }
    if (battle_.waitingForTurnEvent) {
        if (waitingForTroopEvents()) return;
        updateBattleEvents(-1, false);
        if (waitingForTroopEvents()) return;
        battle_.waitingForTurnEvent = false;
    }

    if (!battle_.turnActionsResolved && !battle_.turnActionsPrepared) {
        std::vector<BattleAction> ordered = battle_.actions;
        for (std::size_t enemyIndex = 0; enemyIndex < battle_.enemies.size(); ++enemyIndex) {
            const BattleEnemy& enemy = battle_.enemies[enemyIndex];
            if (battle_.extraTurn || enemy.hidden || enemy.escaped || enemy.hp <= 0 ||
                battleRestriction(true, static_cast<int>(enemyIndex)) >= 4) continue;
            const Json& enemyData = dbRow(database("Enemies"), enemy.enemyId);
            const Json& actions = objectValue(enemyData, "actions");
            int maxRating = 0;
            std::vector<const Json*> available;
            for (const Json& candidate : actions) {
                const int skillId = jInt(candidate, "skillId");
                const int rating = jInt(candidate, "rating");
                const int conditionType = jInt(candidate, "conditionType");
                bool condition = true;
                if (conditionType == 1) {
                    const int turnA = jInt(candidate, "conditionParam1");
                    const int turnB = jInt(candidate, "conditionParam2");
                    condition = turnB > 0
                        ? battle_.turn >= turnA && (battle_.turn - turnA) % turnB == 0
                        : battle_.turn == turnA;
                } else if (conditionType == 2) {
                    const double rate = static_cast<double>(enemy.hp) / std::max(1, enemy.maxHp);
                    condition = rate >= jDouble(candidate, "conditionParam1") &&
                        rate <= jDouble(candidate, "conditionParam2");
                } else if (conditionType == 3) {
                    const double rate = enemy.maxMp > 0 ? static_cast<double>(enemy.mp) / enemy.maxMp : 0.0;
                    condition = rate >= jDouble(candidate, "conditionParam1") &&
                        rate <= jDouble(candidate, "conditionParam2");
                } else if (conditionType == 4) {
                    condition = enemy.states.count(jInt(candidate, "conditionParam1")) != 0;
                } else if (conditionType == 5) {
                    const int highestLevel = std::accumulate(partyActorIds_.begin(), partyActorIds_.end(), 0,
                        [this](int level, int actorId) {
                            const ActorRuntime& actor = actorState(actorId);
                            return std::max(level, actor.level);
                        });
                    condition = highestLevel >= jInt(candidate, "conditionParam1");
                } else if (conditionType == 6) {
                    condition = switchValue(jInt(candidate, "conditionParam1"));
                }
                const Json& skill = dbRow(database("Skills"), skillId);
                if (!condition || !skill.is_object() || enemy.mp < jInt(skill, "mpCost"))
                    continue;
                const int actionBp = enemyBoostForAction(enemy, enemyData, skill, 3);
                if (!meetsRequiredBp(skill, actionBp)) continue;
                available.push_back(&candidate);
                maxRating = std::max(maxRating, rating);
            }

            if (available.empty()) continue; // MV leaves the action empty.
            int chosenSkill = 1;
            if (!available.empty()) {
                const int threshold = maxRating - 3;
                int totalWeight = 0;
                for (const Json* candidate : available) {
                    const int rating = jInt(*candidate, "rating");
                    if (rating > threshold) totalWeight += rating - threshold;
                }
                if (totalWeight > 0) {
                    int roll = randomInt(totalWeight);
                    for (const Json* candidate : available) {
                        const int rating = jInt(*candidate, "rating");
                        if (rating <= threshold) continue;
                        roll -= rating - threshold;
                        if (roll < 0) {
                            chosenSkill = jInt(*candidate, "skillId");
                            break;
                        }
                    }
                }
            }

            BattleAction enemyAction;
            enemyAction.enemy = true;
            enemyAction.subjectIndex = static_cast<int>(enemyIndex);
            enemyAction.skillId = chosenSkill;
            enemyAction.targetIndex = -1;
            ordered.push_back(enemyAction);
        }

        std::string actionSpeedFormula = battleActionSpeedFormula_;
        std::transform(actionSpeedFormula.begin(), actionSpeedFormula.end(),
            actionSpeedFormula.begin(), [](unsigned char ch) {
                return static_cast<char>(std::tolower(ch));
            });
        actionSpeedFormula.erase(std::remove_if(actionSpeedFormula.begin(),
            actionSpeedFormula.end(), [](unsigned char ch) {
                return std::isspace(ch) != 0;
            }), actionSpeedFormula.end());
        const bool usesYanflyAgilityFormula = actionSpeedFormula == "agi";
        if (!actionSpeedFormula.empty() && !usesYanflyAgilityFormula) {
            const std::string key = "battle-action-speed-formula:" +
                actionSpeedFormula;
            if (diagnosticOnce_.insert(key).second) {
                addDiagnostic("YEP_BattleEngineCore Action Speed formula '" +
                    battleActionSpeedFormula_ +
                    "' is not translated; using RPG Maker MV's default action speed.");
            }
        }
        const auto attackSpeedTraits = [](const Json& data) {
            double total = 0.0;
            for (const Json& trait : objectValue(data, "traits")) {
                if (jInt(trait, "code") == 33)
                    total += jDouble(trait, "value");
            }
            return total;
        };
        for (BattleAction& action : ordered) {
            if (action.speed != 0.0) continue;

            const Json& item = action.item ? dbRow(database("Items"), action.itemId) :
                dbRow(database("Skills"), action.skillId);
            const bool isAttack = !action.item &&
                (action.enemy ? action.skillId == 1 :
                    action.actorId > 0 &&
                    action.skillId == battleAttackSkill(action.actorId));
            double agility = 0.0;
            double attackSpeed = 0.0;
            if (action.enemy) {
                const BattleEnemy& subject =
                    battle_.enemies[static_cast<std::size_t>(action.subjectIndex)];
                const Json& enemyData = dbRow(database("Enemies"), subject.enemyId);
                agility = battleParam(true, action.subjectIndex, 6);
                attackSpeed += attackSpeedTraits(enemyData);
                for (const int stateId : subject.states)
                    attackSpeed += attackSpeedTraits(
                        dbRow(database("States"), stateId));
            } else if (action.actorId > 0) {
                const ActorRuntime& subject = actorState(action.actorId);
                const Json& actorData = dbRow(database("Actors"), action.actorId);
                const Json& classData = dbRow(database("Classes"), subject.classId);
                agility = actorParam(action.actorId, 6);
                attackSpeed += attackSpeedTraits(actorData) +
                    attackSpeedTraits(classData);
                for (std::size_t slot = 0; slot < subject.equips.size(); ++slot)
                    attackSpeed += attackSpeedTraits(actorEquipData(action.actorId, slot));
                for (const int stateId : subject.states)
                    attackSpeed += attackSpeedTraits(
                        dbRow(database("States"), stateId));
            }

            // YEP_BattleEngineCore uses this project's configured `agi` formula,
            // which omits MV's default random agility variance.
            if (usesYanflyAgilityFormula) {
                action.speed = agility;
            } else {
                const int randomRange = static_cast<int>(
                    std::floor(5.0 + agility / 4.0));
                action.speed = agility + (randomRange > 0
                    ? randomInt(randomRange) : 0);
            }
            if (item.is_object()) action.speed += jInt(item, "speed");
            if (isAttack) action.speed += attackSpeed;
        }
        std::stable_sort(ordered.begin(), ordered.end(),
            [](const BattleAction& left, const BattleAction& right) {
                return left.speed > right.speed;
            });

        battle_.turnActions = std::move(ordered);
        battle_.nextTurnAction = 0;
        battle_.turnActionsPrepared = true;
    }

    if (!battle_.turnActionsResolved) {
        if (battleAnimationQueueFrames_ > 0.0 || std::any_of(
                battle_.enemies.begin(), battle_.enemies.end(),
                [](const BattleEnemy& enemy) {
                    return enemy.collapseStarted && enemy.collapseFramesRemaining > 0.0;
                })) return;
        while (battle_.nextTurnAction < battle_.turnActions.size()) {
            if (!battle_.active) break;
            updateBattleEvents();
            if (waitingForTroopEvents()) return;
            checkBattleEnd();
            if (battle_.finishing || !battle_.active) return;

            const BattleAction action = battle_.turnActions[battle_.nextTurnAction++];
            resolveBattleAction(action, true);
            if (battle_.actionPlayback) return;
            if (!action.escape && !battle_.extraTurn) updateBattleStateTurns(action.enemy,
                action.enemy ? action.subjectIndex : action.actorId, 1);
            checkBattleEnd();
            if (battle_.finishing || !battle_.active) return;
            updateBattleEvents();
            if (waitingForTroopEvents()) return;
            // Keep the action boundary even for an immediate-effect sequence.
            // The next update waits for its animation/collapse before advancing.
            return;
        }
        if (!battle_.active) return;
        updateBattleEvents();
        if (waitingForTroopEvents()) return;
        checkBattleEnd();
        if (battle_.finishing || !battle_.active) return;

        battle_.turnActionsPrepared = false;
        battle_.nextTurnAction = 0;
        battle_.turnActions.clear();
        if (battle_.extraTurn) {
            battle_.extraTurn=false; battle_.extraTurnActors.clear();
            battle_.actions.clear(); battle_.actorIndex=0;
            battle_.selection=0; battle_.mode=BattleMenuMode::ActorCommand;
            battle_.turnActionsResolved=false;
            return;
        }
        battle_.turnActionsResolved = true;
        updateBattleEvents(-1, true);
        battle_.waitingForTurnEndEvent = true;
    }

    if (battle_.waitingForTurnEndEvent) {
        if (waitingForTroopEvents()) return;
        updateBattleEvents(-1, true);
        if (waitingForTroopEvents()) return;
        battle_.waitingForTurnEndEvent = false;
        battle_.turnActionsResolved = false;
        for (std::size_t i = 0; i < partyActorIds_.size(); ++i) {
            battle_.actorUsedBpThisTurn[i] =
                battle_.actorUsedBpThisTurn[i] || battle_.actorBoostUse[i] > 0;
            // Game_Battler.regenerateBp runs from regenerateTp, i.e. only for
            // living battlers; "Always Regen" ignores whether BP was spent.
            const ActorRuntime& actor = actorState(partyActorIds_[i]);
            if (actor.hp > 0 && (battleBpAlwaysRegen_ || !battle_.actorUsedBpThisTurn[i])) {
                const double regen = applyStateBpModifiers(battleBpRegen_, actor.states,
                    database("States"), "Regen");
                battle_.actorBoostPoints[i] = std::clamp(
                    battle_.actorBoostPoints[i] + static_cast<int>(regen), 0, battleBpMaxStored_);
            }
            battle_.actorBoostUse[i] = 0;
            battle_.actorUsedBpThisTurn[i] = false;
        }
        for (BattleEnemy& enemy : battle_.enemies) {
            if (!enemy.hidden && !enemy.escaped && enemy.hp > 0 &&
                (battleBpAlwaysRegen_ || !enemy.usedBpThisTurn)) {
                const double regen = applyStateBpModifiers(battleBpRegen_, enemy.states,
                    database("States"), "Regen");
                enemy.bp = std::clamp(enemy.bp + static_cast<int>(regen), 0, battleBpMaxStored_);
            }
            enemy.usedBpThisTurn = false;
        }
        regenerateBattleBattlers();
        checkBattleEnd();
        if (!battle_.active || battle_.finishing) return;
        battle_.actions.clear();
        battle_.actorIndex = 0;
        battle_.selection = 0;
        battle_.mode = BattleMenuMode::ActorCommand;
        battle_.extraTurnActors.clear();
        for(int id:partyActorIds_)if(actorState(id).hp>0 && battleRestriction(false,id)<4 && actorParam(id,6)>=20)
            battle_.extraTurnActors.insert(id);
        battle_.extraTurn=!battle_.extraTurnActors.empty();
        if(battle_.extraTurn)while(battle_.actorIndex<partyActorIds_.size() &&
            !battle_.extraTurnActors.count(partyActorIds_[battle_.actorIndex]))++battle_.actorIndex;
        updateBattleEvents();
        battle_.waitingForMomentEvent = waitingForTroopEvents();
    }
}

void Game::resolveBattleAction(const BattleAction& action, bool deferEffects) {
    if (!battle_.active) return;
    if (action.equipment) return; // Already changed in the equipment windows.
    if (action.escape) {
        if (!battle_.canEscape) {
            battle_.log.push_back("Escape is not possible.");
            return;
        }
        const double partyAgility = std::accumulate(partyActorIds_.begin(), partyActorIds_.end(), 0.0,
            [this](double total, int actorId) { return total + actorParam(actorId, 6); });
        const double troopAgility = std::accumulate(battle_.enemies.begin(), battle_.enemies.end(), 0.0,
            [this](double total, const BattleEnemy& enemy) {
                return total + (enemy.hp > 0 ? enemyParam(enemy, database("Enemies"), 6) : 0);
            });
        const double ratio = troopAgility > 0.0 ? 0.5 * partyAgility / troopAgility : 1.0;
        const double chance = std::clamp(ratio + (battle_.escapeFailed ? 0.1 : 0.0), 0.0, 1.0);
        if (randomUnit() < chance) finishBattle(1);
        else {
            battle_.escapeFailed = true;
            battle_.log.push_back("The party could not escape.");
        }
        return;
    }
    if (action.guard) {
        BattleAction guard = action;
        guard.guard = false;
        guard.skillId = 2;
        guard.targetIndex = static_cast<int>(std::distance(partyActorIds_.begin(),
            std::find(partyActorIds_.begin(), partyActorIds_.end(), action.actorId)));
        resolveBattleAction(guard, deferEffects);
        return;
    }

    const Json& databaseAction = action.item ? dbRow(database("Items"), action.itemId) :
        dbRow(database("Skills"), action.skillId);
    if (!databaseAction.is_object()) {
        addDiagnostic("Battle action referenced missing " +
            std::string(action.item ? "item " : "skill ") +
            std::to_string(action.item ? action.itemId : action.skillId) + ".");
        return;
    }
    const Json& damage = objectValue(databaseAction, "damage");
    constexpr double configuredDamageCap = 9999.0;
    const std::string formula = jString(damage, "formula", "0");
    try {
        FormulaReader(formula, [](const std::string& name) -> double {
            static const std::set<std::string> properties{
                "a.atk", "a.def", "a.mat", "a.mdf", "a.agi", "a.luk",
                "a.mhp", "a.mmp", "a.hp", "a.mp", "a.level",
                "b.atk", "b.def", "b.mat", "b.mdf", "b.agi", "b.luk",
                "b.mhp", "b.mmp", "b.hp", "b.mp", "b.level"
            };
            if (properties.count(name) == 0)
                throw std::runtime_error("unsupported formula variable " + name);
            return 1.0;
        }).read();
    } catch (const std::exception& e) {
        addDiagnostic("Unsupported battle damage formula for " + jString(databaseAction, "name") +
            ": " + e.what() + " (" + formula + ").");
        return;
    }
    const int subjectActorId = action.enemy ? 0 : action.actorId;
    const auto actorPosition = std::find(partyActorIds_.begin(), partyActorIds_.end(), action.actorId);
    const std::size_t actionActorIndex = actorPosition == partyActorIds_.end()
        ? battle_.actorBoostPoints.size()
        : static_cast<std::size_t>(std::distance(partyActorIds_.begin(), actorPosition));
    BattleEnemy* subjectEnemy = action.enemy && action.subjectIndex >= 0 &&
        static_cast<std::size_t>(action.subjectIndex) < battle_.enemies.size()
        ? &battle_.enemies[static_cast<std::size_t>(action.subjectIndex)] : nullptr;
    if (action.enemy && (!subjectEnemy || subjectEnemy->hidden || subjectEnemy->escaped || subjectEnemy->hp <= 0)) return;
    if (!action.enemy && (subjectActorId <= 0 || actionActorIndex >= partyActorIds_.size())) return;
    if (battleRestriction(action.enemy, action.enemy ? action.subjectIndex : action.actorId) >= 4) return;
    if (!action.enemy && !battle_.forcedAction && !canUseBattleAction(action.actorId, databaseAction, action.item)) return;
    const Json& skill = databaseAction;
    const int availableBp = action.enemy && subjectEnemy ? subjectEnemy->bp :
        actionActorIndex < battle_.actorBoostPoints.size()
            ? battle_.actorBoostUse[actionActorIndex] : 0;
    if (!battle_.forcedAction && !meetsRequiredBp(skill, availableBp)) {
        battle_.log.push_back(jString(skill, "name") + " cannot be used with the current BP.");
        return;
    }
    if (!action.enemy && !battle_.forcedAction) {
        const ActorRuntime& user = actorState(action.actorId);
        const int mpCost = action.item ? 0 : battleSkillMpCost(action.actorId, databaseAction);
        const int tpCost = action.item ? 0 : jInt(databaseAction, "tpCost");
        if (user.mp < mpCost || user.tp < tpCost) return;
    }

    int bp = action.boostPoints;
    if (!action.enemy && action.actorId > 0 && actionActorIndex < battle_.actorBoostPoints.size()) {
        bp = std::min(bp, battle_.actorBoostUse[actionActorIndex]);
        if (bp > 0) battle_.actorUsedBpThisTurn[actionActorIndex] = true;
    } else if (action.enemy && subjectEnemy) {
        bp = enemyBoostForAction(*subjectEnemy,
            dbRow(database("Enemies"), subjectEnemy->enemyId), skill, battleBpMaxUse_);
        subjectEnemy->bp -= bp;
        subjectEnemy->usedBpThisTurn = bp > 0;
    }
    if (!action.enemy) {
        ActorRuntime& user = actorState(action.actorId);
        const int mpCost = action.item ? 0 : battleSkillMpCost(action.actorId, skill);
        const int tpCost = action.item ? 0 : jInt(skill, "tpCost");
        user.mp -= mpCost;
        user.tp -= tpCost;
    } else if (subjectEnemy) {
        const int cost = static_cast<int>(std::floor(jInt(skill, "mpCost") *
            battleTrait(true, action.subjectIndex, 23, 4, true)));
        if (subjectEnemy->mp < cost) return;
        subjectEnemy->mp -= cost;
    }

    const int scope = jInt(skill, "scope");
    const bool enemyTargets = (scope >= 1 && scope <= 6)
        ? !action.enemy
        : ((scope >= 7 && scope <= 11) && action.enemy);
    const bool allTargets = scope == 2 || scope == 8 || scope == 10;
    const bool deadTarget = scope == 9 || scope == 10;
    std::vector<int> targets;
    if (enemyTargets) {
        if (scope == 11 && action.enemy && subjectEnemy) {
            targets.push_back(action.subjectIndex);
        } else {
            for (std::size_t i = 0; i < battle_.enemies.size(); ++i) {
                const BattleEnemy& target = battle_.enemies[i];
                if (!target.hidden && !target.escaped && (deadTarget ? target.hp <= 0 : target.hp > 0))
                    targets.push_back(static_cast<int>(i));
            }
        }
        if (!allTargets && scope != 3 && scope != 4 && scope != 5 && scope != 6 &&
            !targets.empty()) {
            if (action.targetIndex >= 0 &&
                std::find(targets.begin(), targets.end(), action.targetIndex) != targets.end()) {
                targets = {action.targetIndex};
            } else if (action.targetIndex < 0) {
                targets = {targets[static_cast<std::size_t>(randomInt(static_cast<int>(targets.size())))]};
            } else {
                targets.resize(1);
            }
        }
        if (scope >= 3 && scope <= 6 && !targets.empty()) {
            const int hits = scope - 2;
            std::vector<int> randomTargets;
            for (int i = 0; i < hits; ++i)
                randomTargets.push_back(targets[static_cast<std::size_t>(randomInt(static_cast<int>(targets.size())))]);
            targets = std::move(randomTargets);
        }
    } else {
        if (scope >= 1 && scope <= 6) {
            for (std::size_t i = 0; i < partyActorIds_.size(); ++i)
                if (actorState(partyActorIds_[i]).hp > 0) targets.push_back(static_cast<int>(i));
            if (scope == 1 && !targets.empty()) {
                if (action.targetIndex >= 0 &&
                    std::find(targets.begin(), targets.end(), action.targetIndex) != targets.end())
                    targets = {action.targetIndex};
                else targets = {targets[static_cast<std::size_t>(randomInt(static_cast<int>(targets.size())))]};
            } else if (scope >= 3 && !targets.empty()) {
                const int hits = scope - 2;
                std::vector<int> randomTargets;
                for (int i = 0; i < hits; ++i)
                    randomTargets.push_back(targets[static_cast<std::size_t>(randomInt(static_cast<int>(targets.size())))]);
                targets = std::move(randomTargets);
            }
        } else if (scope == 11) {
            if (action.enemy && subjectEnemy) targets.push_back(action.subjectIndex);
            else if (actorPosition != partyActorIds_.end())
                targets.push_back(static_cast<int>(std::distance(partyActorIds_.begin(), actorPosition)));
        } else if (scope == 8 || scope == 10) {
            if (action.enemy) {
                for (std::size_t i = 0; i < battle_.enemies.size(); ++i)
                    if (!battle_.enemies[i].hidden && !battle_.enemies[i].escaped &&
                        (deadTarget ? battle_.enemies[i].hp <= 0 : battle_.enemies[i].hp > 0))
                        targets.push_back(static_cast<int>(i));
            } else {
                for (std::size_t i = 0; i < partyActorIds_.size(); ++i)
                    if (deadTarget ? actorState(partyActorIds_[i]).hp <= 0 :
                        actorState(partyActorIds_[i]).hp > 0) targets.push_back(static_cast<int>(i));
            }
        } else if (scope == 7 || scope == 9) {
            const int targetCount = action.enemy ? static_cast<int>(battle_.enemies.size()) :
                static_cast<int>(partyActorIds_.size());
            if (action.targetIndex >= 0 &&
                action.targetIndex < targetCount) targets.push_back(action.targetIndex);
            else if (targetCount > 0)
                targets.push_back(randomInt(targetCount));
        }
    }

    std::vector<std::pair<int, bool>> animationIds;
    const int animationId = jInt(skill, "animationId");
    if (animationId < 0 && !action.enemy) {
        std::vector<int> weaponAnimationIds;
        const ActorRuntime& actor = actorState(action.actorId);
        for (std::size_t slot = 0; slot < actor.equips.size(); ++slot) {
            const Json& weapon = actorEquipData(action.actorId, slot);
            if (weapon.is_object() && weapon.contains("wtypeId"))
                weaponAnimationIds.push_back(jInt(weapon, "animationId"));
        }
        if (weaponAnimationIds.empty()) {
            animationIds.emplace_back(1, false);
        } else {
            animationIds.emplace_back(weaponAnimationIds[0], false);
            if (weaponAnimationIds.size() > 1)
                animationIds.emplace_back(weaponAnimationIds[1], true);
        }
    } else if (animationId < 0 && action.enemy && action.skillId == 1 &&
        action.subjectIndex >= 0 &&
        static_cast<std::size_t>(action.subjectIndex) < battle_.enemies.size()) {
        const BattleEnemy& subject =
            battle_.enemies[static_cast<std::size_t>(action.subjectIndex)];
        const Json& enemyData = dbRow(database("Enemies"), subject.enemyId);
        const int attackAnimationId = noteInteger(enemyData,
            "Attack Animation", enemyAttackAnimationId_);
        if (attackAnimationId > 0)
            animationIds.emplace_back(attackAnimationId, false);
    } else if (animationId > 0) {
        animationIds.emplace_back(animationId, false);
    }
    const BattleSequenceInfo& sequence = battleSequenceInfo(skill);
    displayBattleAction(action);
    if (deferEffects) {
        battle_.actionFinishing = true;
        BattleActionPlayback playback{action, targets, bp, enemyTargets};
        if (sequence.animation) playback.animations = std::move(animationIds);
        playback.initialWait = sequence.initialWait;
        playback.waitBeforeEffects = sequence.waitBeforeEffects;
        playback.repeatsRemaining = battleSequenceRepeats(skill, bp);
        battle_.actionPlayback = std::move(playback);
        return;
    }
    if (sequence.animation) for (int repeat = 0; repeat < battleSequenceRepeats(skill, bp); ++repeat)
        queueBattleAnimations(animationIds, targets, enemyTargets);
    applyBattleActionEffects(action, targets, enemyTargets, bp);
    endBattleActionText();
}

int Game::battleSequenceRepeats(const Json& skill, int bp) const {
    if (!hasBoostTag(skill, "Repeats")) return 1;
    return std::max(1, static_cast<int>(std::floor(bpListValue(battleBpRepeatMultipliers_, bp) + 0.5)) +
        bpListValue(battleBpRepeatAdditions_, bp));
}

void Game::applyBattleActionEffects(const BattleAction& action,
    const std::vector<int>& targets, bool originalEnemyTargets, int bp,
    bool singleSequence, bool counterStrike) {
    const Json& databaseAction = dbRow(database(action.item ? "Items" : "Skills"),
        action.item ? action.itemId : action.skillId);
    const Json& skill = databaseAction;
    const Json& damage = objectValue(skill, "damage");
    constexpr double configuredDamageCap = 9999.0;
    const std::string formula = jString(damage, "formula", "0");
    const int scope = jInt(skill, "scope");
    const bool deadTarget = scope == 9 || scope == 10;
    const auto actorPosition = std::find(partyActorIds_.begin(), partyActorIds_.end(), action.actorId);
    const std::size_t actionActorIndex = static_cast<std::size_t>(std::distance(partyActorIds_.begin(), actorPosition));
    BattleEnemy* subjectEnemy = action.enemy ? &battle_.enemies.at(action.subjectIndex) : nullptr;
    const int damageType = jInt(damage, "type");
    const auto evaluateFormula = [this, &action](
        const std::string& expression, bool targetIsEnemy, int targetIndex) {
        const auto battlerValue = [this](bool enemy, int index, const std::string& property) -> double {
            if (enemy) {
                if (index < 0 || static_cast<std::size_t>(index) >= battle_.enemies.size())
                    throw std::runtime_error("enemy formula target is out of range");
                const BattleEnemy& battler = battle_.enemies[static_cast<std::size_t>(index)];
                if (property == "mhp") return battler.maxHp;
                if (property == "mmp") return battler.maxMp;
                if (property == "hp") return battler.hp;
                if (property == "mp") return battler.mp;
                if (property == "level") return 1.0;
                static const std::map<std::string, int> parameters{
                    {"atk", 2}, {"def", 3}, {"mat", 4}, {"mdf", 5},
                    {"agi", 6}, {"luk", 7}
                };
                const auto param = parameters.find(property);
                if (param != parameters.end())
                    return battleParam(true, index, param->second);
            } else {
                const ActorRuntime& battler = actorState(index);
                if (property == "mhp") return actorParam(index, 0);
                if (property == "mmp") return actorParam(index, 1);
                if (property == "hp") return battler.hp;
                if (property == "mp") return battler.mp;
                if (property == "level") return battler.level;
                static const std::map<std::string, int> parameters{
                    {"atk", 2}, {"def", 3}, {"mat", 4}, {"mdf", 5},
                    {"agi", 6}, {"luk", 7}
                };
                const auto param = parameters.find(property);
                if (param != parameters.end()) return actorParam(index, param->second);
            }
            throw std::runtime_error("unsupported battler property " + property);
        };
        const int targetActorId = targetIsEnemy ? 0 :
            partyActorIds_.at(static_cast<std::size_t>(targetIndex));
        return FormulaReader(expression, [&](const std::string& name) {
            const bool user = name.size() > 2 && name[0] == 'a' && name[1] == '.';
            const std::string property = name.substr(2);
            const bool enemy = user ? action.enemy : targetIsEnemy;
            const int index = user
                ? (action.enemy ? action.subjectIndex : action.actorId)
                : (targetIsEnemy ? targetIndex : targetActorId);
            return battlerValue(enemy, index, property);
        }).read();
    };
    // BEC consumes database repeats when building its default ACTION EFFECT
    // commands, then resets item.repeats to 1. A custom target block replaces
    // those commands. Boost Repeats repeats visits to that entire sequence.
    const BattleSequenceInfo& sequence = battleSequenceInfo(skill);
    int repeatCount = sequence.custom ? sequence.effectCount : std::max(1, jInt(skill, "repeats", 1));
    if (!singleSequence) repeatCount *= battleSequenceRepeats(skill, bp);
    if (counterStrike) repeatCount = 1;
    const auto battlerTraitObjects = [this](bool enemy, int index) {
        return battleTraitObjects(enemy, index);
    };
    const std::vector<int> elements = [&] {
        std::vector<int> ids;
        const int elementId = jInt(damage, "elementId");
        if (elementId > 0) {
            ids.push_back(elementId);
        } else if (elementId < 0) {
            const auto subjectTraits = battlerTraitObjects(
                action.enemy, action.enemy ? action.subjectIndex : action.actorId);
            for (const Json* data : subjectTraits) {
                for (const Json& trait : objectValue(*data, "traits")) {
                    if (jInt(trait, "code") == 31 && jInt(trait, "dataId") > 0) {
                        const int attackElement = jInt(trait, "dataId");
                        if (std::find(ids.begin(), ids.end(), attackElement) == ids.end()) {
                            ids.push_back(attackElement);
                        }
                    }
                }
            }
        }
        return ids;
    }();
    const auto calculateElementRate = [&](bool targetIsEnemy, int targetIndex) {
        if (elements.empty()) return 1.0;

        double rate = 1.0;
        const auto targetTraits = battlerTraitObjects(targetIsEnemy, targetIndex);
        for (const int element : elements) {
            double elementRate = 1.0;
            for (const Json* data : targetTraits) {
                for (const Json& trait : objectValue(*data, "traits")) {
                    if (jInt(trait, "code") == 11 &&
                        jInt(trait, "dataId") == element) {
                        elementRate *= jDouble(trait, "value", 1.0);
                    }
                }
            }
            // The supplied YEP_ElementCore configuration uses multiplicative multi-element rates.
            rate *= elementRate;
        }
        return rate;
    };
    const auto calculateTargetTraitRate = [this](
        bool targetIsEnemy, int targetIndex, int specialParam) {
        return battleTrait(targetIsEnemy, targetIndex, 23, specialParam, true);
    };
    // HIME_StateDamageModifiers wraps YEP_DamageCore's final damage value.
    const auto applyStateDamageModifiers = [this](
        bool targetIsEnemy, int targetIndex, double value, int targetHp) {
        const std::set<int>* states = nullptr;
        if (targetIsEnemy) {
            if (targetIndex >= 0 &&
                static_cast<std::size_t>(targetIndex) < battle_.enemies.size()) {
                states = &battle_.enemies[static_cast<std::size_t>(targetIndex)].states;
            }
        } else if (targetIndex > 0) {
            states = &actorState(targetIndex).states;
        }
        if (!states) return value;

        for (const int stateId : *states) {
            const Json& state = dbRow(database("States"), stateId);
            const std::string note = jString(state, "note");
            if (note.find("state damage modifier") == std::string::npos) continue;

            const std::string openTag = "<state damage modifier: defender>";
            const std::string closeTag = "</state damage modifier>";
            const std::size_t tagStart = note.find(openTag);
            const std::size_t bodyStart = tagStart == std::string::npos
                ? std::string::npos : tagStart + openTag.size();
            const std::size_t tagEnd = bodyStart == std::string::npos
                ? std::string::npos : note.find(closeTag, bodyStart);
            if (tagEnd == std::string::npos) {
                const std::string key = "state-damage-modifier:" +
                    std::to_string(stateId);
                if (diagnosticOnce_.insert(key).second) {
                    addDiagnostic("Unsupported HIME_StateDamageModifiers formula in state " +
                        std::to_string(stateId) + " (" + jString(state, "name") + ").");
                }
                continue;
            }

            std::string formula = note.substr(bodyStart, tagEnd - bodyStart);
            formula.erase(std::remove_if(formula.begin(), formula.end(),
                [](unsigned char ch) { return std::isspace(ch) != 0; }),
                formula.end());
            if (formula == "returnb.hp-1" || formula == "returnb.hp-1;") {
                value = std::max(0, targetHp - 1);
            } else {
                const std::string key = "state-damage-modifier:" +
                    std::to_string(stateId);
                if (diagnosticOnce_.insert(key).second) {
                    addDiagnostic("Unsupported HIME_StateDamageModifiers formula in state " +
                        std::to_string(stateId) + " (" + jString(state, "name") + ").");
                }
            }
        }
        return value;
    };
    const auto applyDamageVariance = [](double value, int variance) {
        const int amplitude = static_cast<int>(std::floor(
            std::abs(value) * std::max(0, variance) / 100.0));
        if (amplitude <= 0) return value;
        const int variation = randomInt(amplitude + 1) +
            randomInt(amplitude + 1) - amplitude;
        return value + (value >= 0.0 ? variation : -variation);
    };
    BattleTextResult* textResult = nullptr;
    const auto applyStateEffect = [this, &action, &battlerTraitObjects, &textResult](
        bool targetIsEnemy, int targetIndex, const Json& effect, bool addState) {
        const int requestedId = jInt(effect, "dataId");
        std::vector<std::pair<int, double>> states;
        if (addState && requestedId == 0) {
            std::map<int, double> attackStates;
            const auto subjectTraits = battlerTraitObjects(
                action.enemy, action.enemy ? action.subjectIndex : action.actorId);
            for (const Json* data : subjectTraits) {
                for (const Json& trait : objectValue(*data, "traits")) {
                    if (jInt(trait, "code") == 32 && jInt(trait, "dataId") > 0)
                        attackStates[jInt(trait, "dataId")] += jDouble(trait, "value");
                }
            }
            for (const auto& [stateId, rate] : attackStates)
                states.emplace_back(stateId, rate);
        } else if (requestedId > 0) {
            states.emplace_back(requestedId, 1.0);
        }

        for (const auto& [stateId, attackRate] : states) {
            double chance = jDouble(effect, "value1", 1.0) * attackRate;
            bool resisted = false;
            const int targetId = targetIsEnemy ? targetIndex : partyActorIds_.at(targetIndex);
            const auto targetTraits = battlerTraitObjects(targetIsEnemy, targetId);
            if (addState) {
                for (const Json* data : targetTraits) {
                    for (const Json& trait : objectValue(*data, "traits")) {
                        if (jInt(trait, "code") == 14 && jInt(trait, "dataId") == stateId)
                            resisted = true;
                        if (jInt(trait, "code") == 13 && jInt(trait, "dataId") == stateId &&
                            (requestedId == 0 || jInt(dbRow(database(action.item ? "Items" : "Skills"),
                                action.item ? action.itemId : action.skillId), "hitType") != 0))
                            chance *= jDouble(trait, "value", 1.0);
                    }
                }
            }
            if (addState && (requestedId == 0 || jInt(dbRow(database(action.item ? "Items" : "Skills"),
                action.item ? action.itemId : action.skillId), "hitType") != 0)) {
                chance *= std::max(1.0 + (battleParam(action.enemy,
                    action.enemy ? action.subjectIndex : action.actorId, 7) -
                    battleParam(targetIsEnemy, targetId, 7)) * 0.001, 0.0);
            }
            if (resisted || !rollChance(chance)) continue;
            const bool hadState = (targetIsEnemy ? battle_.enemies[targetId].states : actorState(targetId).states).count(stateId) != 0;
            changeBattleState(targetIsEnemy, targetId, stateId, addState);
            const bool hasState = (targetIsEnemy ? battle_.enemies[targetId].states : actorState(targetId).states).count(stateId) != 0;
            if (textResult && ((addState && hasState) || (!addState && hadState && !hasState))) {
                textResult->success = true;
                auto& list = addState ? textResult->addedStates : textResult->removedStates;
                if (battleTextOptions_.states && std::find(list.begin(), list.end(), stateId) == list.end()) list.push_back(stateId);
            }
        }
    };
    const auto applyBuffEffect = [this, &action, &textResult](bool enemy, int id, const Json& effect) {
        const int code = jInt(effect, "code"), param = jInt(effect, "dataId");
        if (param < 0 || param >= 8 || code < 31 || code > 34) return;
        auto& buffs = enemy ? battle_.enemies[id].buffs : actorState(id).buffs;
        auto& turns = enemy ? battle_.enemies[id].buffTurns : actorState(id).buffTurns;
        if (code == 32) {
            const double luck = std::max(0.0, 1.0 + (battleParam(action.enemy,
                action.enemy ? action.subjectIndex : action.actorId, 7) - battleParam(enemy, id, 7)) * 0.001);
            if (!rollChance(battleTrait(enemy, id, 12, param, true) * luck)) return;
        }
        if ((code == 33 && buffs[param] <= 0) || (code == 34 && buffs[param] >= 0)) return;
        if (code == 31 || code == 32) {
            buffs[param] = std::clamp(buffs[param] + (code == 31 ? 1 : -1), -2, 2);
            turns[param] = std::max(turns[param], static_cast<int>(jDouble(effect, "value1")));
        } else { buffs[param] = 0; turns[param] = 0; }
        if (textResult) {
            textResult->success = true;
            auto& ids = code == 31 ? textResult->addedBuffs : code == 32 ? textResult->addedDebuffs : textResult->removedBuffs;
            if (battleTextOptions_.buffs && std::find(ids.begin(), ids.end(), param) == ids.end()) ids.push_back(param);
        }
    };

    bool criticalHit = false;
    const auto enqueueDamagePopup = [this, &criticalHit](bool enemyTarget, int targetIndex,
                                           int value, bool mpDamage) {
        battle_.damagePopups.push_back(
            BattleDamagePopup{value, targetIndex, 0.0, enemyTarget, mpDamage, false, criticalHit});
    };

    const int subjectId = action.enemy ? action.subjectIndex : action.actorId;
    const double hitRate = jDouble(skill, "successRate", 100) * 0.01 *
        (jInt(skill, "hitType") == 1 ? battleTrait(action.enemy, subjectId, 22, 0, false) : 1.0);
    const auto criticalDamage = [this, &action, subjectId, &criticalHit](double value) {
        if (!criticalHit) return value;
        if (!battleCriticalControlEnabled_) return value * 3.0;
        return value * 1.5;
    };
    const auto flatCriticalDamage = [this, &action, subjectId, &criticalHit](double value) {
        if (!criticalHit || !battleCriticalControlEnabled_) return value;
        return value + (value >= 0 ? 1 : -1) * 1.5 * battleParam(action.enemy, subjectId, 7);
    };
    const auto guardDamage = [this](double value, bool enemy, int id) {
        if (value <= 0 || battleRestriction(enemy, id) >= 4) return value;
        for (const Json* object : battleTraitObjects(enemy, id))
            for (const Json& trait : objectValue(*object, "traits"))
                if (jInt(trait, "code") == 62 && jInt(trait, "dataId") == 1)
                    return value / (2.0 * battleTrait(enemy, id, 23, 1, true));
        return value;
    };
    const auto recoveryValue = [this, &action, subjectId](bool enemy, int id,
        int maximum, const Json& effect) {
        double value = (maximum * jDouble(effect, "value1") + jDouble(effect, "value2")) *
            battleTrait(enemy, id, 23, 2, true);
        if (action.item) value *= battleTrait(action.enemy, subjectId, 23, 3, true);
        return static_cast<int>(std::floor(value));
    };

    const std::string actionNote = jString(skill, "note");
    static const std::regex bypassReflect(R"(<Bypass Element Reflect>)", std::regex::icase);
    const bool elementReflect = !elements.empty() && !std::regex_search(actionNote, bypassReflect);
    const auto reflectionRate = [&](bool enemy, int id, int hitType) {
        double rate = hitType == 2 ? battleTrait(enemy, id, 22, 5, false) : 0.0;
        if (!elementReflect) return rate;
        static const std::regex reflectTag(R"(<Element Reflect ([^:>]+): ([+-]\d+)%>)", std::regex::icase);
        for (const Json* trait : battlerTraitObjects(enemy, id)) {
            const auto note = jString(*trait, "note");
            if (note.find('<') == std::string::npos) continue;
            for (auto it = std::sregex_iterator(note.begin(), note.end(), reflectTag);
                 it != std::sregex_iterator(); ++it) {
                const auto element = (*it)[1].str();
                const bool applies = std::any_of(elements.begin(), elements.end(), [&](int e) {
                    const auto& names = objectValue(system_, "elements");
                    return std::atoi(element.c_str()) == e || lower(element) == lower(stringAt(names, e));
                });
                if (applies) rate += std::atoi((*it)[2].str().c_str()) * 0.01;
            }
        }
        return rate;
    };
    const int attackerIndex = action.enemy ? action.subjectIndex : static_cast<int>(actionActorIndex);
    const auto displayReaction = [&](bool enemy, int id, bool reflected) {
        const auto& messages = objectValue(objectValue(system_, "terms"), "messages");
        auto text = jString(messages, reflected ? "magicReflection" : "counterAttack");
        const auto name = battleBattlerName(enemy, id);
        if (text.empty()) text = name + (reflected ? " reflects the attack!" : " counterattacks!");
        else if (const auto position = text.find("%1"); position != std::string::npos)
            text.replace(position, 2, name);
        queueBattleText(text);
        const auto& sound = arrayAt(objectValue(system_, "sounds"), reflected ? 20 : 18);
        const auto soundName = jString(sound, "name");
        if (!soundName.empty()) {
            AudioCue cue;
            cue.category = "se";
            cue.name = soundName;
            cue.volume = jInt(sound, "volume", 90);
            cue.pitch = jInt(sound, "pitch", 100);
            cue.pan = jInt(sound, "pan");
            audioCues_.push_back(std::move(cue));
        }
    };
    for (int originalTarget : targets) {
        for (int repeat = 0; repeat < repeatCount; ++repeat) {
            const int originalId = originalEnemyTargets ? originalTarget : partyActorIds_.at(originalTarget);
            const int hitType = jInt(skill, "hitType");
            const bool targetAlive = originalEnemyTargets ? battle_.enemies[originalId].hp > 0 :
                actorState(originalId).hp > 0;
            if (!counterStrike && hitType == 1 && targetAlive &&
                battleRestriction(originalEnemyTargets, originalId) < 4 &&
                rollChance(battleTrait(originalEnemyTargets, originalId, 22, 6, false))) {
                BattleAction counter;
                counter.enemy = originalEnemyTargets;
                counter.actorId = counter.enemy ? 0 : originalId;
                counter.subjectIndex = counter.enemy ? originalId : 0;
                counter.skillId = counter.enemy ? 1 : battleAttackSkill(originalId);
                displayReaction(originalEnemyTargets, originalId, false);
                applyBattleActionEffects(counter, {attackerIndex}, action.enemy, 0, true, true);
                continue;
            }
            const bool reflected = !counterStrike && rollChance(reflectionRate(originalEnemyTargets, originalId, hitType));
            if (reflected) displayReaction(originalEnemyTargets, originalId, true);
            const bool enemyTargets = reflected ? action.enemy : originalEnemyTargets;
            const int targetIndex = reflected ? attackerIndex : originalTarget;
            const int targetId = enemyTargets ? targetIndex : partyActorIds_.at(targetIndex);
            const auto applyDrain = [&](int amount, int& hpPopup, int& mpPopup) {
                if (damageType != 5 && damageType != 6) return;
                const bool mp = damageType == 6;
                const bool recipientEnemy = reflected ? originalEnemyTargets : action.enemy;
                const int recipientIndex = reflected ? originalTarget : attackerIndex;
                if (recipientEnemy) {
                    auto& user = battle_.enemies[recipientIndex];
                    if (mp) user.mp = std::clamp(user.mp + amount, 0, user.maxMp);
                    else user.hp = std::clamp(user.hp + amount, 0, user.maxHp);
                } else {
                    const int id = partyActorIds_.at(recipientIndex);
                    auto& user = actorState(id);
                    if (mp) user.mp = std::clamp(user.mp + amount, 0, actorParam(id, 1));
                    else user.hp = std::clamp(user.hp + amount, 0, actorParam(id, 0));
                }
                if (recipientEnemy == enemyTargets && recipientIndex == targetIndex)
                    (mp ? mpPopup : hpPopup) -= amount;
                else if (amount != 0)
                    enqueueDamagePopup(recipientEnemy, recipientIndex, -amount, mp);
            };
            BattleTextResult result;
            textResult = &result;
            result.physical = hitType == 1;
            result.drain = damageType == 5 || damageType == 6;
            const double evasion = hitType == 1 ? battleTrait(enemyTargets, targetId, 22, 1, false) :
                hitType == 2 ? battleTrait(enemyTargets, targetId, 22, 4, false) : 0.0;
            result.missed = !rollChance(hitRate);
            result.evaded = !result.missed && rollChance(evasion);
            if (result.missed || result.evaded) {
                battle_.damagePopups.push_back({0, targetIndex, 0.0, enemyTargets, false, true});
                displayBattleResult(enemyTargets, targetId, result);
                continue;
            }
            criticalHit = damageType > 0 && jBool(damage, "critical") &&
                rollChance(battleTrait(action.enemy, subjectId, 22, 2, false) *
                    (1.0 - battleTrait(enemyTargets, targetId, 22, 3, false)));
            if (jBool(damage, "critical")) {
                for (const Json* object : battleTraitObjects(enemyTargets, targetId))
                    if (jString(*object, "note").find("BattleManager.actionForceCritical()") != std::string::npos)
                        criticalHit = true;
            }
            result.critical = criticalHit;
            result.success = damageType > 0;
            if (enemyTargets) {
                if (targetIndex < 0 || static_cast<std::size_t>(targetIndex) >= battle_.enemies.size()) continue;
                BattleEnemy& target = battle_.enemies[static_cast<std::size_t>(targetIndex)];
                if (target.hp <= 0 && !deadTarget && scope != 11) continue;
                double value = 0.0;
                try {
                    value = evaluateFormula(formula, enemyTargets, targetIndex);
                } catch (const std::exception& e) {
                    addDiagnostic("Unsupported battle damage formula for " + jString(skill, "name") +
                        ": " + e.what() + " (" + formula + ").");
                    return;
                }
                value = damageType == 3 || damageType == 4
                    ? -std::max(0.0, value) : std::max(0.0, value);
                value *= calculateElementRate(true, targetIndex);
                value = criticalDamage(value);
                const int hitType = jInt(databaseAction, "hitType");
                if (hitType == 1)
                    value *= calculateTargetTraitRate(true, targetIndex, 6);
                else if (hitType == 2)
                    value *= calculateTargetTraitRate(true, targetIndex, 7);
                if (damageType == 3 || damageType == 4)
                    value *= calculateTargetTraitRate(true, targetIndex, 2);
                // YEP_DamageCore rate/variance steps precede Olivia's BP multiplier.
                value = flatCriticalDamage(value);
                value = applyDamageVariance(value, jInt(damage, "variance"));
                value = guardDamage(value, true, targetIndex);
                if (hasBoostTag(skill, "Damage")) {
                    // Game_Action.applyBPDamage (Olivia_OctoBattle).
                    value = std::floor(value * bpListValue(battleBpDamageMultipliers_, bp) + 0.5) +
                        bpListValue(battleBpDamageAdditions_, bp);
                }
                value = std::clamp(value, -configuredDamageCap, configuredDamageCap);
                value = applyStateDamageModifiers(true, targetIndex, value, target.hp);
                int amount = static_cast<int>(std::floor(value + 0.5));
                if (damageType == 5) amount = std::min(target.hp, amount);
                if (damageType == 2 || damageType == 6) amount = std::min(target.mp, amount);
                int hpPopupValue = 0;
                int mpPopupValue = 0;
                bool hpPopupRequested =
                    damageType == 1 || damageType == 3 || damageType == 5;
                bool mpPopupRequested = false;
                if (hpPopupRequested) hpPopupValue = amount;
                else if (damageType == 2 || damageType == 4 || damageType == 6) {
                    mpPopupValue = amount;
                    mpPopupRequested = amount != 0;
                }
                if (damageType == 1 || damageType == 3 || damageType == 5)
                    target.hp = std::clamp(target.hp - amount, 0, target.maxHp);
                else if (damageType == 2 || damageType == 4 || damageType == 6)
                    target.mp = std::clamp(target.mp - amount, 0, target.maxMp);
                applyDrain(amount, hpPopupValue, mpPopupValue);
                for (const Json& effect : objectValue(skill, "effects")) {
                    const int code = jInt(effect, "code");
                    if (code == 21) applyStateEffect(true, targetIndex, effect, true);
                    else if (code == 22) applyStateEffect(true, targetIndex, effect, false);
                    else if (code >= 31 && code <= 34) applyBuffEffect(true, targetIndex, effect);
                    else if (code == 11) {
                        const int recovery = recoveryValue(true, targetIndex, target.maxHp, effect);
                        target.hp = std::clamp(target.hp + recovery, 0, target.maxHp);
                        hpPopupValue -= recovery;
                        hpPopupRequested = hpPopupRequested || recovery != 0;
                    } else if (code == 12) {
                        const int recovery = recoveryValue(true, targetIndex, target.maxMp, effect);
                        target.mp = std::clamp(target.mp + recovery, 0, target.maxMp);
                        mpPopupValue -= recovery;
                        mpPopupRequested = mpPopupRequested || recovery != 0;
                    }
                }
                result.hpAffected = hpPopupRequested;
                result.hpDamage = hpPopupValue;
                result.mpDamage = mpPopupValue;
                mpPopupRequested = mpPopupRequested && mpPopupValue != 0;
                if (hpPopupRequested)
                    enqueueDamagePopup(true, targetIndex, hpPopupValue, false);
                else if (mpPopupRequested && target.hp > 0)
                    enqueueDamagePopup(true, targetIndex, mpPopupValue, true);
                if (target.hp <= 0) battle_.log.push_back(battleEnemyDisplayName(targetIndex) + " is defeated.");
            } else {
                if (targetIndex < 0 || static_cast<std::size_t>(targetIndex) >= partyActorIds_.size()) continue;
                const int targetId = partyActorIds_[static_cast<std::size_t>(targetIndex)];
                ActorRuntime& target = actorState(targetId);
                const int maxHp = actorParam(targetId, 0);
                const int maxMp = actorParam(targetId, 1);
                if (target.hp <= 0 && !deadTarget && scope != 11) continue;
                double value = 0.0;
                try {
                    value = evaluateFormula(formula, enemyTargets, targetIndex);
                } catch (const std::exception& e) {
                    addDiagnostic("Unsupported battle damage formula for " + jString(skill, "name") +
                        ": " + e.what() + " (" + formula + ").");
                    return;
                }
                value = damageType == 3 || damageType == 4
                    ? -std::max(0.0, value) : std::max(0.0, value);
                value *= calculateElementRate(false, targetId);
                value = criticalDamage(value);
                const int hitType = jInt(databaseAction, "hitType");
                if (hitType == 1)
                    value *= calculateTargetTraitRate(false, targetId, 6);
                else if (hitType == 2)
                    value *= calculateTargetTraitRate(false, targetId, 7);
                if (damageType == 3 || damageType == 4)
                    value *= calculateTargetTraitRate(false, targetId, 2);
                value = flatCriticalDamage(value);
                value = applyDamageVariance(value, jInt(damage, "variance"));
                value = guardDamage(value, false, targetId);
                if (hasBoostTag(skill, "Damage")) {
                    // Game_Action.applyBPDamage (Olivia_OctoBattle).
                    value = std::floor(value * bpListValue(battleBpDamageMultipliers_, bp) + 0.5) +
                        bpListValue(battleBpDamageAdditions_, bp);
                }
                value = std::clamp(value, -configuredDamageCap, configuredDamageCap);
                value = applyStateDamageModifiers(false, targetId, value, target.hp);
                int amount = static_cast<int>(std::floor(value + 0.5));
                if (damageType == 5) amount = std::min(target.hp, amount);
                if (damageType == 2 || damageType == 6) amount = std::min(target.mp, amount);
                int hpPopupValue = 0;
                int mpPopupValue = 0;
                bool hpPopupRequested =
                    damageType == 1 || damageType == 3 || damageType == 5;
                bool mpPopupRequested = false;
                if (hpPopupRequested) hpPopupValue = amount;
                else if (damageType == 2 || damageType == 4 || damageType == 6) {
                    mpPopupValue = amount;
                    mpPopupRequested = amount != 0;
                }
                if (damageType == 1 || damageType == 3 || damageType == 5)
                    target.hp = std::clamp(target.hp - amount, 0, maxHp);
                else if (damageType == 2 || damageType == 4 || damageType == 6)
                    target.mp = std::clamp(target.mp - amount, 0, maxMp);
                applyDrain(amount, hpPopupValue, mpPopupValue);
                for (const Json& effect : objectValue(skill, "effects")) {
                    const int code = jInt(effect, "code");
                    if (code == 11) {
                        const int recovery = recoveryValue(false, targetId, maxHp, effect);
                        target.hp = std::clamp(target.hp + recovery, 0, maxHp);
                        hpPopupValue -= recovery;
                        hpPopupRequested = hpPopupRequested || recovery != 0;
                    } else if (code == 12) {
                        const int recovery = recoveryValue(false, targetId, maxMp, effect);
                        target.mp = std::clamp(target.mp + recovery, 0, maxMp);
                        mpPopupValue -= recovery;
                        mpPopupRequested = mpPopupRequested || recovery != 0;
                    } else if (code == 13) {
                        const int gain = static_cast<int>(std::floor(jDouble(effect, "value1")));
                        target.tp = std::clamp(target.tp + gain, 0, 100);
                        result.tpDamage -= gain;
                        result.success = result.success || gain != 0;
                    }
                    else if (code == 21) applyStateEffect(false, targetIndex, effect, true);
                    else if (code == 22) applyStateEffect(false, targetIndex, effect, false);
                    else if (code >= 31 && code <= 34) applyBuffEffect(false, targetId, effect);
                }
                result.hpAffected = hpPopupRequested;
                result.hpDamage = hpPopupValue;
                result.mpDamage = mpPopupValue;
                mpPopupRequested = mpPopupRequested && mpPopupValue != 0;
                if (hpPopupRequested)
                    enqueueDamagePopup(false, targetIndex, hpPopupValue, false);
                else if (mpPopupRequested && target.hp > 0)
                    enqueueDamagePopup(false, targetIndex, mpPopupValue, true);
                if (target.hp <= 0) battle_.log.push_back(actorName(targetId) + " is down.");
            }
            result.success = result.success || result.hpDamage != 0 || result.mpDamage != 0;
            const int targetHp = enemyTargets ? battle_.enemies[targetId].hp : actorState(targetId).hp;
            if (battleTextOptions_.states && targetHp <= 0 && std::find(result.addedStates.begin(), result.addedStates.end(), 1) == result.addedStates.end())
                result.addedStates.push_back(1);
            displayBattleResult(enemyTargets, targetId, result);
        }
    }

    if (!singleSequence) finishBattleActionEffects(action);
}

void Game::finishBattleActionEffects(const BattleAction& action) {
    const Json& databaseAction = dbRow(database(action.item ? "Items" : "Skills"),
        action.item ? action.itemId : action.skillId);
    const Json& skill = databaseAction;
    const auto position = std::find(partyActorIds_.begin(), partyActorIds_.end(), action.actorId);
    const std::size_t actionActorIndex = static_cast<std::size_t>(std::distance(partyActorIds_.begin(), position));
    for (const Json& effect : objectValue(skill, "effects"))
        if (jInt(effect, "code") == 44) {
            if (battle_.actionFinishing) battle_.actionCommonEvents.push_back(jInt(effect, "dataId"));
            else startReservedCommonEvent(jInt(effect, "dataId"));
        }
    if (action.item && jBool(databaseAction, "consumable", false)) {
        auto item = itemCounts_.find(action.itemId);
        if (item != itemCounts_.end()) {
            const int previousCount = item->second;
            const int nextCount = previousCount - 1;
            noteItemCountChange(action.itemId, previousCount, nextCount);
            if (nextCount <= 0) itemCounts_.erase(item);
            else item->second = nextCount;
        }
    }
    if (action.actorId > 0) {
        const std::string note = jString(skill, "note");
        std::smatch match;
        if (std::regex_search(note, match, std::regex(R"(<\s*User BP:\s*([+-]\d+)\s*>)", std::regex::icase))) {
            if (actionActorIndex < battle_.actorBoostPoints.size())
                battle_.actorBoostPoints[actionActorIndex] =
                    std::clamp(battle_.actorBoostPoints[actionActorIndex] + std::stoi(match[1]), 0,
                        battleBpMaxStored_);
        }
    }
    battle_.log.push_back(actorName(action.actorId) + " used " + jString(skill, "name") + ".");
}

} // namespace termina
