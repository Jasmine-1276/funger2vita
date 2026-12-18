#include "termina/game.hpp"

#include <cmath>
#include <regex>
#include <sstream>

namespace termina {
namespace {
const Json& row(const Json& data, int id) {
    return arrayAt(data, static_cast<std::size_t>(std::max(0, id)));
}
int navigate(int selection, int delta, int count) {
    return count > 0 ? std::clamp(selection + delta, 0, count - 1) : 0;
}
}

std::vector<InventoryEntry> Game::menuInventoryEntries() const {
    if (menuCategories_.empty()) return inventoryEntries(inventoryKind_);
    const auto& category = menuCategories_[std::clamp(menuCategoryIndex_, 0, static_cast<int>(menuCategories_.size()) - 1)];
    const auto& counts = category.kind == InventoryKind::Weapons ? weaponCounts_ :
        category.kind == InventoryKind::Armors ? armorCounts_ : itemCounts_;
    std::uint64_t fingerprint = 1469598103934665603ULL;
    fingerprint = (fingerprint ^ static_cast<std::uint64_t>(menuCategoryIndex_)) * 1099511628211ULL;
    for (const auto& pair : counts) {
        fingerprint = (fingerprint ^ static_cast<std::uint64_t>(pair.first)) * 1099511628211ULL;
        fingerprint = (fingerprint ^ static_cast<std::uint64_t>(pair.second)) * 1099511628211ULL;
    }
    if (fingerprint == menuInventoryFingerprint_) return menuInventoryCache_;
    menuInventoryCache_ = menuInventoryEntriesForCategory(menuCategoryIndex_);
    menuInventoryFingerprint_ = fingerprint;
    return menuInventoryCache_;
}

std::vector<InventoryEntry> Game::menuInventoryEntriesForCategory(int categoryIndex) const {
    if (menuCategories_.empty()) return inventoryEntries(inventoryKind_);
    const auto& category = menuCategories_[std::clamp(categoryIndex, 0, static_cast<int>(menuCategories_.size()) - 1)];
    auto entries = inventoryEntries(category.kind);
    if (category.tag.empty()) return entries;
    static const std::regex tags(R"(<Menu Category:\s*([^>]+)>)", std::regex::icase);
    entries.erase(std::remove_if(entries.begin(), entries.end(), [&](const InventoryEntry& entry) {
        const std::string note = jString(row(database("Items"), entry.id), "note");
        for (std::sregex_iterator it(note.begin(), note.end(), tags), end; it != end; ++it) {
            std::string tag = (*it)[1].str();
            tag.erase(tag.find_last_not_of(" \t\r\n") + 1);
            std::istringstream tags(tag);
            std::string name;
            while (std::getline(tags, name, ',')) {
                name.erase(0, name.find_first_not_of(" \t"));
                name.erase(name.find_last_not_of(" \t") + 1);
                if (lower(name) == lower(category.tag)) return false;
            }
        }
        return true;
    }), entries.end());
    return entries;
}

bool Game::bookReadingActive() const {
    const auto& serials = arrayValue(objectValue(pluginState_, "reading"), "activeRunners");
    for (const auto& serial : serials) {
        if (!serial.is_number_unsigned() && !serial.is_number_integer()) continue;
        const auto id = serial.get<std::uint64_t>();
        const auto matches = [id](const EventRunner& runner) { return runner.active && runner.serial == id; };
        if (std::any_of(runners_.begin(), runners_.end(), matches) ||
            std::any_of(pendingRunners_.begin(), pendingRunners_.end(), matches)) return true;
    }
    return false;
}

std::vector<SkillEntry> Game::menuSkillEntries(int actorId) const {
    std::set<int> learned;
    const ActorRuntime* actor = findActorState(actorId);
    if (!actor) return {};
    learned = actor->skills;
    for (const Json& learning : objectValue(row(database("Classes"), actor->classId), "learnings"))
        if (jInt(learning, "level") <= actor->level) learned.insert(jInt(learning, "skillId"));
    for (const Json* object : battleTraitObjects(false, actorId))
        for (const Json& trait : objectValue(*object, "traits"))
            if (jInt(trait, "code") == 43) learned.insert(jInt(trait, "dataId"));
    std::vector<SkillEntry> result;
    for (int id : learned) {
        const Json& skill = row(database("Skills"), id);
        if (id <= 0 || jInt(skill, "stypeId") != 1) continue;
        result.push_back({id, battleSkillMpCost(actorId, skill), jInt(skill, "tpCost"),
            jInt(skill, "iconIndex"), jString(skill, "name"), jString(skill, "description")});
    }
    return result;
}

std::vector<int> Game::menuEquipSlots(int actorId) const {
    const auto* actor = findActorState(actorId);
    const Json& actorData = row(database("Actors"), actorId);
    const Json& klass = row(database("Classes"), actor ? actor->classId : jInt(actorData, "classId"));
    const int classId = actor ? actor->classId : jInt(actorData, "classId");
    const auto cached = equipmentSlotCache_.find(classId);
    if (cached != equipmentSlotCache_.end()) return cached->second;
    const std::string note = jString(klass, "note");
    const std::string folded = lower(note);
    const auto begin = folded.find("<equip slot>");
    const auto end = folded.find("</equip slot>");
    std::vector<int> slots;
    if (begin != std::string::npos && end != std::string::npos) {
        std::istringstream names(note.substr(begin + 12, end - begin - 12));
        std::string name;
        const Json& types = objectValue(system_, "equipTypes");
        while (std::getline(names, name) && slots.size() < 8) {
            name.erase(0, name.find_first_not_of(" \t\r"));
            name.erase(name.find_last_not_of(" \t\r") + 1);
            if (name.empty()) continue;
            for (std::size_t i = 1; i < types.size(); ++i)
                if (lower(stringAt(types, i)) == lower(name)) { slots.push_back(static_cast<int>(i)); break; }
        }
    }
    if (slots.empty()) slots = {1, 2, 3, 4, 5};
    if (slots.size() > 1) {
        for (const Json* object : {&actorData, &klass})
            for (const Json& trait : objectValue(*object, "traits"))
                if (jInt(trait, "code") == 55 && jInt(trait, "dataId") == 1) slots[1] = 1;
    }
    equipmentSlotCache_[classId] = slots;
    return slots;
}

std::vector<InventoryEntry> Game::menuEquipmentEntries(int actorId, int slot) const {
    const auto slots = menuEquipSlots(actorId);
    if (slot < 0 || static_cast<std::size_t>(slot) >= slots.size()) return {};
    const int equipType = slots[slot];
    for (const Json* object : battleTraitObjects(false, actorId))
        for (const Json& trait : objectValue(*object, "traits"))
            if ((jInt(trait, "code") == 53 || jInt(trait, "code") == 54) &&
                jInt(trait, "dataId") == equipType) return {};
    const bool weapon = equipType == 1;
    auto result = inventoryEntries(weapon ? InventoryKind::Weapons : InventoryKind::Armors);
    result.erase(std::remove_if(result.begin(), result.end(), [&](const InventoryEntry& entry) {
        const Json& equip = row(database(weapon ? "Weapons" : "Armors"), entry.id);
        if (jInt(equip, "etypeId") != equipType) return true;
        const int type = jInt(equip, weapon ? "wtypeId" : "atypeId");
        for (const Json* object : battleTraitObjects(false, actorId))
            for (const Json& trait : objectValue(*object, "traits"))
                if (jInt(trait, "code") == (weapon ? 51 : 52) && jInt(trait, "dataId") == type) return false;
        return true;
    }), result.end());
    if (equipType != 10) result.push_back({0, 0, 0, "Remove", ""});
    return result;
}

std::array<int, 8> Game::normalizeMenuEquipment(int actorId, const std::array<int, 8>& original) const {
    const auto slots = menuEquipSlots(actorId);
    std::array<int, 8> result{};
    std::array<bool, 8> used{};
    for (std::size_t slot = 0; slot < slots.size(); ++slot) {
        for (std::size_t source = 0; source < original.size(); ++source) {
            if (used[source] || original[source] <= 0) continue;
            const bool weapon = source == 0 || (source == 1 && slots.size() > 1 && slots[1] == 1);
            const Json& item = row(database(weapon ? "Weapons" : "Armors"), original[source]);
            if (jInt(item, "etypeId") != slots[slot]) continue;
            result[slot] = original[source]; used[source] = true; break;
        }
    }
    return result;
}

bool Game::changeMenuEquipment(int actorId, int slot, int itemId) {
    const auto candidates = menuEquipmentEntries(actorId, slot);
    if (std::none_of(candidates.begin(), candidates.end(), [itemId](const auto& entry) { return entry.id == itemId; })) return false;
    const bool weapon = menuEquipSlots(actorId)[slot] == 1;
    auto& inventory = weapon ? weaponCounts_ : armorCounts_;
    auto& actor = actorState(actorId);
    const int previous = actor.equips[slot];
    if (previous == itemId) return false;
    const bool alive = actor.hp > 0;
    const int previousHp = actor.hp, previousMp = actor.mp;
    const double hpRate = static_cast<double>(actor.hp) / std::max(1, actorParam(actorId, 0));
    const double mpRate = static_cast<double>(actor.mp) / std::max(1, actorParam(actorId, 1));
    if (previous) ++inventory[previous];
    if (itemId && --inventory[itemId] <= 0) inventory.erase(itemId);
    actor.equips[slot] = itemId;
    // YEP_EquipCore Scene_Equip keeps resource percentages after changing gear.
    actor.hp = std::clamp(static_cast<int>(actorParam(actorId, 0) * hpRate), alive ? 1 : 0, actorParam(actorId, 0));
    actor.mp = std::clamp(static_cast<int>(actorParam(actorId, 1) * mpRate), 0, actorParam(actorId, 1));
    if (battle_.active && battle_.mode == BattleMenuMode::Equip) {
        battle_.equipChanged = true;
        // commandequip.onEquipItemOk calls changeEquip directly. Only the
        // Optimize/Clear commands wrap the complete operation in HP/MP ratios.
        actor.hp = std::clamp(previousHp, 0, actorParam(actorId,0));
        actor.mp = std::clamp(previousMp, 0, actorParam(actorId,1));
    }
    audioCues_.push_back({});
    auto& cue = audioCues_.back();
    cue.action = "play"; cue.category = "se";
    const Json& sound = arrayAt(objectValue(system_, "sounds"), 4);
    cue.name = jString(sound, "name"); cue.volume = jInt(sound, "volume", 90);
    cue.pitch = jInt(sound, "pitch", 100); cue.pan = jInt(sound, "pan");
    return true;
}

int Game::menuEquipmentPreview(int actorId, int slot, int itemId, int paramId) const {
    const ActorRuntime* actor = findActorState(actorId);
    if (!actor || paramId < 0 || paramId >= 8) return 0;
    const Json& data = row(database("Actors"), actorId);
    const Json& klass = row(database("Classes"), actor->classId);
    int base = intAt(arrayAt(objectValue(klass, "params"), paramId), std::clamp(actor->level, 1, 99), 1) + actor->paramPlus[paramId];
    double rate = 1.0 + actor->buffs[paramId] * 0.25;
    const auto apply = [&](const Json& object) {
        for (const Json& trait : objectValue(object, "traits"))
            if (jInt(trait, "code") == 21 && jInt(trait, "dataId") == paramId) rate *= jDouble(trait, "value", 1.0);
    };
    apply(data); apply(klass);
    const auto slots = menuEquipSlots(actorId);
    for (std::size_t i = 0; i < slots.size(); ++i) {
        const Json& equip = static_cast<int>(i) == slot
            ? row(database(slots[i] == 1 ? "Weapons" : "Armors"), itemId) : actorEquipData(actorId, i);
        base += intAt(objectValue(equip, "params"), paramId);
        apply(equip);
    }
    for (int state : actor->states) apply(row(database("States"), state));
    return std::max(paramId == 1 ? 0 : 1, static_cast<int>(std::floor(base * rate + 0.5)));
}

const Json& Game::menuSelectedItem() const {
    const auto entries = menuInventoryEntries();
    const int index = menuStage_ >= 2 || (menuPage_ == MenuPage::Party && menuReturnPage_ == MenuPage::Inventory)
        ? menuListSelection_ : menuSelection_;
    const int id = entries.empty() ? 0 : entries[navigate(index, 0, entries.size())].id;
    return row(database(inventoryKind_ == InventoryKind::Weapons ? "Weapons" :
        inventoryKind_ == InventoryKind::Armors ? "Armors" : "Items"), id);
}

bool Game::menuTargetsAll() const {
    if (menuPage_ != MenuPage::Party || menuStage_ != 1) return false;
    const Json& data = menuReturnPage_ == MenuPage::Skills ? row(database("Skills"), menuPendingSkillId_) : row(database("Items"), menuPendingItemId_);
    const int scope = jInt(data, "scope");
    return scope == 8 || scope == 10;
}

int Game::menuSynthesisMaximum(const SynthesisEntry& entry) const {
    int maximum = entry.goldCost > 0 ? gold_ / entry.goldCost : 99;
    for (const auto& ingredient : entry.ingredients) {
        const auto& inventory = ingredient.kind == InventoryKind::Weapons ? weaponCounts_ :
            ingredient.kind == InventoryKind::Armors ? armorCounts_ : itemCounts_;
        const auto found = inventory.find(ingredient.id);
        maximum = std::min(maximum, found == inventory.end() ? 0 : found->second / std::max(1, ingredient.quantity));
    }
    return std::max(1, maximum);
}

bool Game::menuItemUsable(const Json& item) const {
    if (!item.is_object() || item.contains("wtypeId") || item.contains("atypeId")) return false;
    const int occasion = jInt(item, "occasion");
    return occasion == 0 || occasion == 2;
}

bool Game::menuItemDiscardable(const Json& item) const {
    if (!item.is_object()) return false;
    return lower(jString(item, "note")).find("<cannot discard>") == std::string::npos;
}

std::vector<Json> Game::menuOptions() const {
    if (menuOptionCategories_.empty()) return {};
    if (menuOptionCategory_ == 0) {
        std::vector<Json> result;
        for (const auto& category : menuOptionCategories_)
            for (const auto& option : objectValue(category, "options")) result.push_back(option);
        return result;
    }
    const int category=menuOptionCategory_-1;
    if (category < 0 || category >= static_cast<int>(menuOptionCategories_.size())) return {};
    return objectValue(menuOptionCategories_[category], "options").get<std::vector<Json>>();
}

std::string Game::menuOptionValue(const Json& option) const {
    const std::string symbol = jString(option, "Symbol");
    if (symbol == "framerateCap") return std::to_string(framerateCap());
    const std::array<std::string, 5> volumes{"masterVolume", "bgmVolume", "bgsVolume", "meVolume", "seVolume"};
    for (std::size_t i = 0; i < volumes.size(); ++i) if (symbol == volumes[i]) return std::to_string(optionVolumes()[i]) + "%";
    if (symbol == "gamepadConfig" || symbol == "keyConfig" || symbol == "none") return "";
    const auto& config = objectValue(pluginState_, "menuConfig");
    if (symbol == "messageSpeed") return std::to_string(jInt(config, symbol.c_str(), 5));
    const int switchId = symbol == "filterEffects" ? 3400 : symbol == "messageSounds" ? 3397 :
        symbol == "videoFiles" ? 1540 : symbol == "staticEffect" ? 3679 : 0;
    if (switchId && objectValue(metaControls_,"switches").contains(std::to_string(switchId)))
        return switchValue(switchId)?"ON":"OFF";
    return jBool(config, symbol.c_str(), symbol != "commandRemember") ? "ON" : "OFF";
}

void Game::cancelPauseMenu() {
    if(titleOptionsActive_ && menuPage_==MenuPage::Options && menuStage_==0) {
        titleOptionsActive_=false;menuPage_=MenuPage::Closed;titleScreenActive_=true;titleSelection_=2;
        return;
    }
    if (menuPage_ == MenuPage::Root) {
        if (demoActive_) returnToTitle(); else menuPage_ = MenuPage::Closed;
        return;
    }
    if (menuPage_ == MenuPage::Party) {
        if (menuStage_ == 0) { menuPage_ = MenuPage::Root; menuSelection_ = menuReturnSelection_; }
        else { menuPage_ = menuReturnPage_; menuStage_ = 1; menuSelection_ = menuListSelection_; }
        return;
    }
    if (menuPage_ == MenuPage::Inventory && menuStage_ > 0) {
        if (menuStage_ >= 4) { menuStage_ = 2; menuSelection_ = 1; }
        else if (menuStage_ == 2) { menuStage_ = 1; menuSelection_ = menuListSelection_; }
        else { menuStage_ = 0; menuSelection_ = menuCategoryIndex_; }
        return;
    }
    if (menuPage_ == MenuPage::Equip && menuStage_ >= 2) {
        if (menuStage_ == 3) { menuStage_ = 2; menuSelection_ = menuEquipSlot_; }
        else { menuStage_ = 1; menuSelection_ = 0; }
        return;
    }
    if (menuPage_ == MenuPage::Skills && menuStage_ > 0) {
        menuStage_ = 0; menuSelection_ = 0; return;
    }
    if (menuPage_ == MenuPage::Craft && menuStage_ > 0) {
        --menuStage_; menuSelection_ = 0; return;
    }
    if (menuPage_ == MenuPage::Options && menuStage_ > 0) {
        menuStage_ = 0; menuSelection_ = menuOptionCategory_; return;
    }
    if(menuPage_ == MenuPage::Craft) synthesisMenuCache_.reset();
    menuPage_ = MenuPage::Root;
    menuStage_ = 0;
    menuSelection_ = menuReturnSelection_;
}

void Game::updatePauseMenuInput(int moveX, int moveY, bool accept, int choiceDelta) {
    const int delta = choiceDelta ? choiceDelta : moveY;
    if (menuPage_ == MenuPage::Root) {
        menuSelection_ = navigate(menuSelection_, delta, 6);
        if (!accept) return;
        menuReturnSelection_ = menuSelection_;
        const MenuPage pages[] = {MenuPage::Inventory, MenuPage::Skills, MenuPage::Equip,
            MenuPage::Craft, MenuPage::Options, MenuPage::ConfirmTitle};
        menuPage_ = pages[menuSelection_];
        menuStage_ = menuSelection_ = 0;
        if (menuPage_ == MenuPage::Skills || menuPage_ == MenuPage::Equip) {
            menuReturnPage_ = menuPage_; menuPage_ = MenuPage::Party;
        }
        if (menuPage_ == MenuPage::Inventory) { menuCategoryIndex_ = 0; inventoryKind_ = InventoryKind::Items; }
        return;
    }
    if (menuPage_ == MenuPage::ConfirmTitle) {
        menuSelection_ = navigate(menuSelection_, delta, 2);
        if (accept) { if (!menuSelection_) returnToTitle(); else cancelPauseMenu(); }
        return;
    }
    if (menuPage_ == MenuPage::Party) {
        menuSelection_ = navigate(menuSelection_, moveX ? moveX : delta, partyActorIds_.size());
        if (!accept || partyActorIds_.empty()) return;
        menuActorIndex_ = menuSelection_;
        const int actorId = partyActorIds_[menuActorIndex_];
        if (menuStage_ == 0) {
            menuPage_ = menuReturnPage_; menuStage_ = menuPage_ == MenuPage::Equip ? 1 : 0; menuSelection_ = 0;
        } else if (menuReturnPage_ == MenuPage::Inventory) {
            const Json& item = row(database("Items"), menuPendingItemId_);
            const int scope = jInt(item, "scope");
            if ((scope == 9 || scope == 10) != (actorState(actorId).hp <= 0)) return;
            if (useMenuItem(menuPendingItemId_, actorId)) {
                if (!runners_.empty() || !pendingRunners_.empty()) menuPage_ = MenuPage::Closed;
            }
        } else {
            // The skill menu's chosen target is retained for useMenuSkill.
            menuPage_ = MenuPage::Skills; menuStage_ = 3;
            useMenuSkill(partyActorIds_[menuPendingActorIndex_], menuPendingSkillId_);
            if (menuPage_ != MenuPage::Closed) { menuPage_ = MenuPage::Party; menuStage_ = 1; }
        }
        return;
    }
    if (menuPage_ == MenuPage::Inventory) {
        if (menuStage_ == 0) {
            menuCategoryIndex_ = navigate(menuCategoryIndex_, delta, menuCategories_.size());
            menuSelection_ = menuCategoryIndex_;
            if (!menuCategories_.empty()) inventoryKind_ = menuCategories_[menuCategoryIndex_].kind;
            if (accept) { menuStage_ = 1; menuSelection_ = menuListSelection_ = 0; }
            return;
        }
        const auto entries = menuInventoryEntries();
        if (menuStage_ == 1) {
            menuSelection_ = navigate(menuSelection_, delta, entries.size());
            if (accept && !entries.empty()) { menuListSelection_ = menuSelection_; menuStage_ = 2; menuSelection_ = 0; menuQuantity_ = 1; }
            return;
        }
        if (entries.empty()) { cancelPauseMenu(); return; }
        const auto& entry = entries[navigate(menuListSelection_, 0, entries.size())];
        const Json& item = menuSelectedItem();
        if (menuStage_ == 4) {
            menuSelection_ = navigate(menuSelection_, delta, 2);
            if (accept && !menuSelection_) {
                auto& inventory = inventoryKind_ == InventoryKind::Weapons ? weaponCounts_ :
                    inventoryKind_ == InventoryKind::Armors ? armorCounts_ : itemCounts_;
                const int before = inventory[entry.id];
                inventory[entry.id] = std::max(0, before - menuQuantity_);
                if (inventoryKind_ == InventoryKind::Items) noteItemCountChange(entry.id, before, inventory[entry.id]);
                if (!inventory[entry.id]) inventory.erase(entry.id);
                menuStage_ = 1; menuSelection_ = navigate(menuListSelection_, 0, entries.size() - (before <= menuQuantity_));
            } else if (accept) cancelPauseMenu();
            return;
        }
        const bool discard = menuItemDiscardable(item) && entry.count>0;
        menuSelection_ = navigate(menuSelection_, delta, discard ? 3 : 2);
        if (moveX && menuSelection_ == 1 && discard) menuQuantity_ = std::clamp(menuQuantity_ + moveX, 1, entry.count);
        if (!accept) return;
        if (menuSelection_ == (discard ? 2 : 1)) { cancelPauseMenu(); return; }
        if (menuSelection_ == 1 && discard) { menuStage_ = 4; menuSelection_ = 0; return; }
        if (!menuItemUsable(item)) return;
        menuPendingItemId_ = entry.id;
        menuReturnPage_ = MenuPage::Inventory;
        if (jInt(item, "scope") >= 7 && jInt(item, "scope") <= 10) {
            menuPage_ = MenuPage::Party; menuStage_ = 1; menuSelection_ = 0;
        } else if (useMenuItem(entry.id, partyActorIds_.empty() ? 0 : partyActorIds_.front())) {
            if (!runners_.empty() || !pendingRunners_.empty()) menuPage_ = MenuPage::Closed;
        }
        return;
    }
    if (menuPage_ == MenuPage::Skills) {
        if (partyActorIds_.empty()) return;
        const int actorId = partyActorIds_[menuActorIndex_];
        if (menuStage_ == 0) { if (accept) { menuStage_ = 1; menuSelection_ = 0; } return; }
        const auto skills = menuSkillEntries(actorId);
        menuSelection_ = navigate(menuSelection_, moveX ? moveX : delta * 2, skills.size());
        if (!accept || skills.empty()) return;
        const int id = skills[menuSelection_].id;
        const Json& skill = row(database("Skills"), id);
        if (jInt(skill, "occasion") != 0 && jInt(skill, "occasion") != 2) return;
        if (actorState(actorId).mp < battleSkillMpCost(actorId, skill) || actorState(actorId).tp < jInt(skill, "tpCost")) return;
        menuPendingSkillId_ = id; menuPendingActorIndex_ = menuActorIndex_;
        if (jInt(skill, "scope") == 7 || jInt(skill, "scope") == 9) {
            menuReturnPage_ = MenuPage::Skills; menuPage_ = MenuPage::Party; menuStage_ = 1; menuSelection_ = 0;
        } else if (useMenuSkill(actorId, id) && (!runners_.empty() || !pendingRunners_.empty())) menuPage_ = MenuPage::Closed;
        return;
    }
    if (menuPage_ == MenuPage::Equip) {
        if (partyActorIds_.empty()) return;
        const int actorId = partyActorIds_[menuActorIndex_];
        if (moveX && menuStage_ == 1) menuActorIndex_ = (menuActorIndex_ + (moveX > 0 ? 1 : partyActorIds_.size() - 1)) % partyActorIds_.size();
        const auto slots = menuEquipSlots(actorId);
        if (menuStage_ == 1) {
            menuSelection_ = navigate(menuSelection_, delta, 4);
            if (!accept) return;
            if (menuSelection_ == 3) { cancelPauseMenu(); return; }
            if (menuSelection_ == 0) { menuStage_ = 2; menuSelection_ = 0; return; }
            const bool optimize = menuSelection_ == 1;
            auto& actor = actorState(actorId);
            const bool alive = actor.hp > 0;
            const double hpRate = static_cast<double>(actor.hp) / std::max(1, actorParam(actorId, 0));
            const double mpRate = static_cast<double>(actor.mp) / std::max(1, actorParam(actorId, 1));
            // Return all changeable items first, so repeated accessory slots
            // can choose equipment previously held in a later slot (MV).
            for (std::size_t i = 0; i < slots.size(); ++i)
                if (slots[i] != 10) changeMenuEquipment(actorId, i, 0);
            if (optimize) for (std::size_t i = 0; i < slots.size(); ++i) {
                if (slots[i] == 10) continue;
                int bestId = 0, bestScore = -1000;
                const auto candidates = menuEquipmentEntries(actorId, i);
                for (const auto& candidate : candidates) {
                    const auto& equip = row(database(slots[i] == 1 ? "Weapons" : "Armors"), candidate.id);
                    int score = 0;
                    for (const auto& value : objectValue(equip, "params")) if (value.is_number_integer()) score += value.get<int>();
                    if (candidate.id && score > bestScore) { bestScore = score; bestId = candidate.id; }
                }
                if (bestId) changeMenuEquipment(actorId, i, bestId);
            }
            // Restore the percentages from before the complete optimize/clear,
            // avoiding cumulative rounding while several slots are changed.
            actor.hp = std::clamp(static_cast<int>(actorParam(actorId, 0) * hpRate), alive ? 1 : 0, actorParam(actorId, 0));
            actor.mp = std::clamp(static_cast<int>(actorParam(actorId, 1) * mpRate), 0, actorParam(actorId, 1));
        } else if (menuStage_ == 2) {
            menuSelection_ = navigate(menuSelection_, delta, slots.size());
            if (accept && !menuEquipmentEntries(actorId, menuSelection_).empty()) {
                menuEquipSlot_ = menuSelection_; menuStage_ = 3; menuSelection_ = 0;
            }
        } else {
            const auto entries = menuEquipmentEntries(actorId, menuEquipSlot_);
            menuSelection_ = navigate(menuSelection_, delta, entries.size());
            if (accept && !entries.empty()) { changeMenuEquipment(actorId, menuEquipSlot_, entries[menuSelection_].id); menuStage_ = 2; menuSelection_ = menuEquipSlot_; }
        }
        return;
    }
    if (menuPage_ == MenuPage::Craft) {
        if (menuStage_ == 0) {
            menuSelection_ = navigate(menuSelection_, delta, 4);
            if (accept) {
                if (menuSelection_ == 3) cancelPauseMenu();
                else { inventoryKind_ = menuSelection_ == 0 ? InventoryKind::Items : menuSelection_ == 1 ? InventoryKind::Weapons : InventoryKind::Armors;
                    // synthesisEntries checks the selected kind before reuse.
                    menuStage_ = 1; menuSelection_ = 0; }
            }
            return;
        }
        const auto entries = synthesisEntries(inventoryKind_);
        if (menuStage_ == 2) {
            if (entries.empty()) { menuStage_ = 1; return; }
            const auto& entry = entries[navigate(menuListSelection_, 0, entries.size())];
            const int maximum = menuSynthesisMaximum(entry);
            menuQuantity_ = std::clamp(menuQuantity_ + (moveX ? moveX : delta * 10), 1, std::max(1, maximum));
            if (accept) {
                for (int n = 0; n < menuQuantity_; ++n) if (!synthesizeMenuItem(inventoryKind_, entry.id)) break;
                menuStage_ = 1; menuSelection_ = menuListSelection_;
            }
            return;
        }
        menuSelection_ = navigate(menuSelection_, delta, entries.size());
        if (accept && !entries.empty() && entries[menuSelection_].craftable) {
            menuListSelection_ = menuSelection_; menuQuantity_ = 1; menuStage_ = 2;
        }
        return;
    }
    if (menuPage_ == MenuPage::Options) {
        if (menuStage_ == 0) {
            menuSelection_ = navigate(menuSelection_, delta, menuOptionCategories_.size() + 2);
            menuOptionCategory_ = menuSelection_;
            if (accept) {
                if (menuSelection_ == static_cast<int>(menuOptionCategories_.size()) + 1) cancelPauseMenu();
                else { menuStage_ = 1; menuSelection_ = 0; }
            }
            return;
        }
        const auto options = menuOptions();
        menuSelection_ = navigate(menuSelection_, delta, options.size());
        if (options.empty() || (!moveX && !accept)) return;
        const std::string symbol = jString(options[menuSelection_], "Symbol");
        if (symbol == "none") return;
        if (symbol == "framerateCap") {
            setFramerateCap(accept ? (framerateCap()==30?60:30) : (moveX>0?60:30));
            return;
        }
        const std::array<std::string, 5> volumes{"masterVolume", "bgmVolume", "bgsVolume", "meVolume", "seVolume"};
        for (std::size_t i = 0; i < volumes.size(); ++i) if (symbol == volumes[i]) {
            if (moveX) adjustOptionVolume(i, moveX * optionVolumeStep_);
            if (accept) { const int current = optionVolumes()[i]; adjustOptionVolume(i, current + optionVolumeStep_ > 100 ? -current : optionVolumeStep_); }
            return;
        }
        auto& config = pluginState_["menuConfig"];
        if (symbol == "messageSpeed") config[symbol] = std::clamp(jInt(config, symbol.c_str(), 5) + (moveX ? moveX : 1), 1, 10);
        else if (symbol != "gamepadConfig" && symbol != "keyConfig")
            config[symbol] = accept ? menuOptionValue(options[menuSelection_]) != "ON" : moveX > 0;
        const int switchId = symbol == "filterEffects" ? 3400 : symbol == "messageSounds" ? 3397 :
            symbol == "videoFiles" ? 1540 : symbol == "staticEffect" ? 3679 : 0;
        if (switchId) setSwitchValue(switchId, jBool(config,symbol.c_str()));
    }
}
}
