#include "termina/renderer.hpp"
#include "termina/startup_log.hpp"
#include <functional>
#include <iostream>
#include <regex>
#include <sstream>

namespace termina {
void Renderer::endBattleAssets() {
    // Release the completed battle before allocating title/map textures. Waiting
    // for the next successful allocation to trim cannot recover an exhausted GPU heap.
    for(auto it=textureCache_.begin();it!=textureCache_.end();) {
        if((battleAssetPins_.count(it->first) && !partyAssetPins_.count(it->first)) || !it->second.texture) {
            cachedTextureBytes_-=std::min(cachedTextureBytes_,it->second.estimatedBytes);
            SDL_DestroyTexture(it->second.texture);
            actorAtlases_.erase(it->first);
            it=textureCache_.erase(it);
        } else ++it;
    }
    battleAssetSession_=battlePreparing_=battlePreparationComplete_=false;
    battleAssetPins_.clear();battleAnimationAtlases_.clear();battleWarmupViews_.clear();battleWarmupText_.clear();
    battleResidentImages_.clear();battleActorLastKeys_={};
    battleActorReplacements_.clear();battleActorSpareReadyDraw_=0;waitingForActorSpare_=false;
    battleMissingOptionalImages_=0;
    trimTextureCache(48u*1024u*1024u);
}

void Renderer::beginBattleAssets(const Game& game) {
    battleAssetSession_=battlePreparing_=true;
    battlePreparationComplete_=false;
    battleAudioPreloads_.clear();battleAudioPreloads_.push_back({"preload-reset","se",""});
    std::set<std::string> sounds;
    const auto sound=[&](const Json& value) {
        const std::string name=jString(value,"name");
        if(!name.empty() && sounds.insert(name).second) battleAudioPreloads_.push_back({"preload","se",name});
    };
    const auto& systemSounds=objectValue(game.system(),"sounds");
    if(systemSounds.is_array()) for(const auto& value:systemSounds) sound(value);
    battleAssetSerial_=game.battleState().runnerSerial;
    battleAssetPins_.clear(); battleAnimationAtlases_.clear();
    battleResidentImages_.clear();battleActorLastKeys_={};
    battleActorReplacements_.clear();battleActorSpareReadyDraw_=0;waitingForActorSpare_=false;
    battleMissingOptionalImages_=0;
    battleWarmupViews_.clear(); battleWarmupText_.clear();
    battleWarmupView_=battleWarmupLine_=0;
    std::map<std::string,std::set<int>> sheets;
    std::set<int> skills,common,enemyIds,animations,stateIds;
    std::set<std::string> actionLabelKeys;
    std::vector<BattleLogLine> actionLabels;
    std::set<int> forcedEquipment;
    struct Condition {Json parameters;int indent=0;bool positive=true;};
    struct ConditionalImage {std::string type,name;std::vector<Condition> conditions;};
    std::vector<ConditionalImage> conditionalImages;
    const auto row=[&](const char* table,int id)->const Json& {
        static const Json empty;
        const Json& db=game.database(table);
        return id>0 && db.is_array() && static_cast<std::size_t>(id)<db.size()?db[id]:empty;
    };
    const auto image=[&](const char* type,const std::string& name) {
        if(name.empty()) return;
        const auto path=game.resolveAsset(type,name);
        if(path.empty()) return;
        const std::string key=path.lexically_normal().string();
        battleAssetPins_.insert(key); textureEntryForKey(key);
    };
    std::function<void(int)> animation,skill,enemy,event,state;
    std::function<void(const Json&)> commands;
    animation=[&](int id) {
        if(!animations.insert(id).second) return;
        const auto& data=row("Animations",id);
        const auto& timings=objectValue(data,"timings");
        if(timings.is_array()) for(const auto& timing:timings) sound(objectValue(timing,"se"));
        const auto& frames=objectValue(data,"frames");
        if(!frames.is_array()) return;
        for(const auto& frame:frames) if(frame.is_array()) for(const auto& cell:frame) {
            if(!cell.is_array() || cell.empty()) continue;
            const int pattern=cell[0].is_number()?static_cast<int>(cell[0].get<double>()):-1;
            if(pattern<0 || pattern>=200) continue;
            const std::string name=jString(data,pattern<100?"animation1Name":"animation2Name");
            if(!name.empty()) sheets[game.resolveAsset("animations",name).lexically_normal().string()].insert(pattern%100);
        }
    };
    state=[&](int id) {
        if(!stateIds.insert(id).second) return;
        const std::string note=jString(row("States",id),"note");
        static const std::regex tag(R"(<state(?:[-_ ](?:add|remove))?[-_ ](?:animation|ani):\s*(\d+))",std::regex::icase);
        for(std::sregex_iterator it(note.begin(),note.end(),tag),end;it!=end;++it) animation(std::stoi((*it)[1]));
    };
    const auto effects=[&](const Json& data) {
        const auto& list=objectValue(data,"effects");
        if(list.is_array()) for(const auto& effect:list) {
            if(jInt(effect,"code")==44) event(jInt(effect,"dataId"));
            if(jInt(effect,"code")==21 || jInt(effect,"code")==22) state(jInt(effect,"dataId"));
        }
    };
    const auto actionText=[&](int id,bool item) {
        const auto remember=[&](const BattleAction& action) {
            for(const auto& line:game.battleActionText(action)) {
                const std::string key=std::to_string(line.centered)+":"+std::to_string(line.simple)+":"+
                    std::to_string(line.icon)+":"+line.text;
                if(actionLabelKeys.insert(key).second) actionLabels.push_back(line);
            }
        };
        for(int actor:game.partyActorIds()) {
            BattleAction action;action.actorId=actor;action.skillId=id;action.itemId=id;action.item=item;
            remember(action);
        }
        if(!item) for(std::size_t enemyIndex=0;enemyIndex<game.battleState().enemies.size();++enemyIndex) {
            BattleAction action;action.enemy=true;action.subjectIndex=static_cast<int>(enemyIndex);action.skillId=id;
            remember(action);
        }
    };
    skill=[&](int id) { if(!skills.insert(id).second) return;const auto& data=row("Skills",id);animation(jInt(data,"animationId"));effects(data);actionText(id,false); };
    enemy=[&](int id) {
        if(!enemyIds.insert(id).second) return;
        const auto& data=row("Enemies",id);image("enemies",jString(data,"battlerName"));
        const auto& actions=objectValue(data,"actions");
        if(actions.is_array()) for(const auto& action:actions) skill(jInt(action,"skillId"));
        std::smatch match;const std::string note=jString(data,"note");
        static const std::regex attack(R"(<Attack Animation:\s*(\d+)>)",std::regex::icase);
        if(std::regex_search(note,match,attack)) animation(std::stoi(match[1]));
    };
    commands=[&](const Json& list) {
        if(!list.is_array()) return;
        std::vector<Condition> conditions;
        const auto conditionalImage=[&](const char* type,const std::string& name) {
            conditionalImages.push_back({type,name,conditions});
        };
        for(const auto& command:list) {
            const int code=jInt(command,"code");const auto& p=objectValue(command,"parameters");
            const int indent=jInt(command,"indent");
            if(code==111) {conditions.push_back({p,indent,true});continue;}
            if(code==411) {for(auto& condition:conditions) if(condition.indent==indent) condition.positive=false;continue;}
            if(code==412) {while(!conditions.empty() && conditions.back().indent>=indent) conditions.pop_back();continue;}
            if(code==117) event(intAt(p,0));
            else if(code==337) animation(intAt(p,1));
            else if(code==339) skill(intAt(p,2));
            else if(code==336) enemy(intAt(p,1));
            else if(code==231) conditionalImage("pictures",stringAt(p,1));
            else if(code==101) conditionalImage("faces",stringAt(p,0));
            else if(code==319 && intAt(p,2)>0) forcedEquipment.insert(intAt(p,2));
            else if(code==322 && std::find(game.partyActorIds().begin(),game.partyActorIds().end(),intAt(p,0))!=game.partyActorIds().end())
                conditionalImage("sv_actors",stringAt(p,5));
            else if(code==355 || code==655) {
                // The game's battle common events also switch weapon poses
                // through script calls, rather than Change Actor Images.
                static const std::regex battler(R"(\$gameActors\.actor\(\s*(\d+)\s*\)\.setBattlerImage\(\s*["']([^"']+)["']\s*\))");
                const std::string script=stringAt(p,0);
                for(std::sregex_iterator it(script.begin(),script.end(),battler),end;it!=end;++it)
                    if(std::find(game.partyActorIds().begin(),game.partyActorIds().end(),std::stoi((*it)[1]))!=game.partyActorIds().end())
                        conditionalImage("sv_actors",(*it)[2].str());
            }
            else if(code==313) state(intAt(p,3));
            else if(code==333) state(intAt(p,2));
            else if(code==250 && p.is_array() && !p.empty()) sound(p[0]);
            else if(code==401) battleWarmupText_.push_back(stringAt(p,0));
            else if(code==356) {
                const std::string text=stringAt(p,0);
                if(text.compare(0,8,"GabText ")==0) battleWarmupText_.push_back(text.substr(8));
            }
        }
    };
    event=[&](int id) {if(common.insert(id).second) commands(objectValue(row("CommonEvents",id),"list"));};
    animation(1);animation(game.defaultEnemyAttackAnimation()); skill(1); skill(2);
    for(const auto& member:game.partyStatus()) {
        image("faces",member.faceName);
        skill(game.actorBattleAttackSkill(member.id));
        image("sv_actors",game.actorBattlerName(member.id));
        for(const auto& entry:game.skillEntries(member.id)) {
            const int occasion=jInt(row("Skills",entry.id),"occasion");
            // Never-usable placeholders remain visible, but cannot invoke
            // their editor animations/common events during this battle.
            if(occasion==0 || occasion==1) skill(entry.id);
        }
        for(int slot=0;slot<8;++slot) animation(jInt(game.menuEquippedItem(member.id,slot),"animationId"));
    }
    for(const auto& entry:game.inventoryEntries(InventoryKind::Items)) {
        const auto& item=row("Items",entry.id);
        if(jInt(item,"occasion")==0 || jInt(item,"occasion")==1) {animation(jInt(item,"animationId"));effects(item);actionText(entry.id,true);}
    }
    for(const auto& battler:game.battleState().enemies) enemy(battler.enemyId);
    const auto& pages=objectValue(row("Troops",game.battleState().troopId),"pages");
    if(pages.is_array()) for(const auto& page:pages) commands(objectValue(page,"list"));
    // Event text uses the Gab path; action labels below warm their exact log
    // layout, font/color and cache key rather than duplicating all Gab textures.
    std::sort(battleWarmupText_.begin(),battleWarmupText_.end());
    battleWarmupText_.erase(std::unique(battleWarmupText_.begin(),battleWarmupText_.end()),battleWarmupText_.end());
    for(const auto& request:conditionalImages) {
        bool reachable=true;
        for(const auto& branch:request.conditions) {
            const auto& p=branch.parameters;
            if(intAt(p,0)!=4) continue;
            const int condition=intAt(p,2),id=intAt(p,3);
            const bool holds=game.battleAssetConditionHolds(p);
            // Party membership is fixed for this plan. A currently absent
            // weapon/armor/state cannot appear unless a reachable event/effect
            // supplies it. Existing gear/states may be removed during combat,
            // so their true and false branches both remain reachable.
            if(condition==0) {if(holds!=branch.positive) reachable=false;}
            else if((condition==4 || condition==5) && !holds && !forcedEquipment.count(id)) {
                if(branch.positive) reachable=false;
            } else if(condition==6 && !holds && !stateIds.count(id)) {
                if(branch.positive) reachable=false;
            }
            if(!reachable) break;
        }
        if(reachable) {
            if(request.type=="sv_actors") {
                const auto path=game.resolveAsset("sv_actors",request.name);
                if(!path.empty()) retainBattleImage(path);
                // Current party sprites were queued above. Future variants
                // use the reusable upload buffer instead of extra GPU copies.
            } else image(request.type.c_str(),request.name);
        }
    }
    for(const char* name:{"IconSet","Damage"}) image("system",name);
    textureFor(windowSkinPath(game));
    for(int i=1;i<=2;++i) {
        const std::string name=game.battlebackName(i);
        image(i==1?"battlebacks1":"battlebacks2",name);
    }
    const auto& layers=objectValue(game.pluginState(),"battleLayers");
    if(layers.is_structured()) for(const auto& layer:layers) image("layers",jString(layer,"graphic"));
    for(const auto& sheet:sheets) {
        if(sheet.first.empty()) continue;
        BattleAtlas atlas;atlas.key="@battle-atlas:";int index=0;
        for(int cell:sheet.second) {
            atlas.key+=std::to_string(cell)+",";
            atlas.cells[cell]={index%5*192,index/5*192,192,192};++index;
        }
        atlas.key+=":"+sheet.first;
        battleAssetPins_.insert(atlas.key);textureEntryForKey(atlas.key);
        battleAnimationAtlases_.emplace(sheet.first,std::move(atlas));
    }
    BattleState view=game.battleState();view.waitingForBattleStartEvent=false;view.turnActionsPrepared=false;view.finishing=false;
    for(const auto& line:actionLabels) {
        view.textLines={line};battleWarmupViews_.push_back(view);
    }
    view.textLines.clear();
    for(std::size_t actor=0;actor<game.partyActorIds().size();++actor) {
        view.actorIndex=actor;view.mode=BattleMenuMode::ActorCommand;view.selection=0;
        battleWarmupViews_.push_back(view);view.selection=6;battleWarmupViews_.push_back(view);
        view.mode=BattleMenuMode::Skill;
        const int count=static_cast<int>(game.skillEntries(game.partyActorIds()[actor]).size());
        for(int first=0;first<std::max(1,count);++first) {
            view.selection=first;view.listTopRow=std::max(0,first/2-3);battleWarmupViews_.push_back(view);
        }
        view.mode=BattleMenuMode::Equip;view.equipStage=1;view.selection=0;
        battleWarmupViews_.push_back(view);
        view.equipStage=2;battleWarmupViews_.push_back(view);
        const auto slots=game.menuEquipSlots(game.partyActorIds()[actor]);
        for(std::size_t slot=0;slot<slots.size();++slot) {
            view.equipStage=3;view.equipSlot=static_cast<int>(slot);
            const auto candidates=game.menuEquipmentEntries(game.partyActorIds()[actor],static_cast<int>(slot));
            for(std::size_t entry=0;entry<candidates.size();++entry) {
                view.selection=static_cast<int>(entry);battleWarmupViews_.push_back(view);
            }
        }
    }
    view.actorIndex=0;view.mode=BattleMenuMode::Item;
    const int items=static_cast<int>(game.inventoryEntries(InventoryKind::Items).size());
    for(int first=0;first<std::max(1,items);++first) {
        view.selection=first;view.listTopRow=std::max(0,first/2-3);battleWarmupViews_.push_back(view);
    }
    view.mode=BattleMenuMode::Target;view.pendingSkillId=1;view.pendingItem=false;
    for(std::size_t target=0;target<view.enemies.size();++target) {
        view.targetIndex=static_cast<int>(target);battleWarmupViews_.push_back(view);
    }
    writeStartupLog("[battle-assets] preparing textures="+std::to_string(battleAssetPins_.size())+
        " animation_sheets="+std::to_string(sheets.size())+" views="+std::to_string(battleWarmupViews_.size()));
}

void Renderer::warmBattleAssets(const Game& game) {
    if(imageLoadsPending()) return;
    if(battleWarmupView_<battleWarmupViews_.size()) {
        // Construction is confined to entry preparation. Let this pass finish
        // each label/window instead of starving it behind the frame budget.
        const bool asynchronous=asyncAssetsEnabled_;
        asyncAssetsEnabled_=false;
        battlePreview_=&battleWarmupViews_[battleWarmupView_];
        drawBattle(game);battlePreview_=nullptr;
        asyncAssetsEnabled_=asynchronous;
        if(!deferredTextThisFrame_ && !imageLoadsPending()) ++battleWarmupView_;
        if(battleWarmupView_%8==0) writeStartupLog("[battle-assets] warmed view="+std::to_string(battleWarmupView_));
        return;
    }
    if(battleWarmupLine_<battleWarmupText_.size()) {
        const bool asynchronous=asyncAssetsEnabled_;asyncAssetsEnabled_=false;
        if(setNativeSceneViewport(816,612,"battle text preparation")) {
            drawMessageText(game,battleWarmupText_[battleWarmupLine_],18,18,780,180,{245,245,245,255},game.gabFontSize(),std::max(20,game.gabFontSize()+8));
            restoreNativeSceneViewport("battle text preparation");
        }
        if(!deferredTextThisFrame_) ++battleWarmupLine_;
        asyncAssetsEnabled_=asynchronous;
        return;
    }
    const std::vector<std::string> images(battleAssetPins_.begin(),battleAssetPins_.end());
    for(const auto& key:images) if(!key.empty() && key[0]!='@') {
        const std::string path=fs::path(key).generic_string();
        if(path.find("/enemies/")!=std::string::npos || path.find("/sv_actors/")!=std::string::npos)
            selectedBattlerTexture(key,SDL_Rect{-1,0,0,0});
        if(path.find("/enemies/")!=std::string::npos)collapseTextureFor(key);
    }
    if(imageLoadsPending()) return;
    reserveBattleActorSpare();
    if(game.dialogue().visible || game.gabVisible()) {
        const bool asynchronous=asyncAssetsEnabled_;asyncAssetsEnabled_=false;
        if(setNativeSceneViewport(816,612,"battle HUD preparation")) {drawHud(game);restoreNativeSceneViewport("battle HUD preparation");}
        asyncAssetsEnabled_=asynchronous;
    }
    for(const auto& item:textureCache_) if(item.first.compare(0,1,"@")==0) battleAssetPins_.insert(item.first);
    std::size_t failures=0;
    for(const auto& key:battleAssetPins_) {
        const auto found=textureCache_.find(key);
        if(found==textureCache_.end() || !found->second.texture) {
            ++failures;writeStartupLog("[battle-asset-failure] "+key);
        }
    }
    const auto retained=retainedBattleImageStatus();failures+=retained.second;
    battlePreparationComplete_=true;
    writeStartupLog("[battle-assets] ready resident_bytes="+std::to_string(cachedTextureBytes_)+
        " resident_png_bytes="+std::to_string(retained.first)+" failures="+std::to_string(failures)+
        " optional_missing="+std::to_string(battleMissingOptionalImages_));
    std::cout<<"[battle-assets] ready resident_bytes="<<cachedTextureBytes_<<" failures="<<failures<<std::endl;
}
}
