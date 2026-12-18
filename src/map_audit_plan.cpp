#include "termina/map_audit.hpp"
#include <iomanip>

namespace termina {
namespace {
using Values = std::set<int>;
using Variables = std::map<int, Values>;
int at(const Json& p, std::size_t i, int fallback = 0) {
    return i < p.size() && p[i].is_number_integer() ? p[i].get<int>() : fallback;
}
Json read(const fs::path& path) {
    std::ifstream file(path);
    if (!file) throw std::runtime_error("Cannot open " + path.string());
    Json value; file >> value; return value;
}
struct Planner {
    Json common, cases = Json::array(), unresolved = Json::array();
    std::map<std::pair<int,int>, std::size_t> edges;
    Variables savedMapValues;
    std::set<std::string> gaps;
    bool collect = true;
    void gap(Json provenance, const std::string& reason) {
        if (collect) return;
        provenance["reason"] = reason;
        if (gaps.insert(provenance.dump()).second) unresolved.push_back(provenance);
    }
    void scan(const Json& list, int source, int x, int y, Variables& vars,
              Json provenance, std::set<int> calls = {}) {
        if (!list.is_array()) return;
        // Join branch outputs, rather than letting one alternative overwrite another.
        struct Branch { int indent; Variables incoming, outputs; bool exhaustive = false; };
        std::vector<Branch> branches;
        auto merge = [](Variables& a, const Variables& b) {
            for (const auto& item : b) a[item.first].insert(item.second.begin(), item.second.end());
        };
        for (std::size_t i = 0; i < list.size(); ++i) {
            const auto& command = list[i];
            const int code = jInt(command,"code"), indent = jInt(command,"indent");
            const Json p = command.value("parameters",Json::array());
            Json where = provenance; where["command"] = i;
            if (code == 111 || code == 102) branches.push_back({indent,vars,{},code==102});
            if ((code == 411 || code == 402 || code == 403) && !branches.empty() && branches.back().indent == indent) {
                merge(branches.back().outputs,vars); vars = branches.back().incoming;
                if(code == 411) branches.back().exhaustive = true;
            }
            if ((code == 412 || code == 404) && !branches.empty() && branches.back().indent == indent) {
                auto branch = branches.back(); branches.pop_back();
                merge(vars,branch.outputs); if(!branch.exhaustive) merge(vars,branch.incoming);
            }
            if (code == 122) {
                Values values;
                const int operand = at(p,3);
                if (operand == 0) values.insert(at(p,4));
                if (operand == 1) values = vars[at(p,4)];
                if (operand == 3 && at(p,4) == 7 && at(p,5) == 0) {
                    values = vars[-1];
                    for (int id = at(p,0); id <= at(p,1); ++id) savedMapValues[id].insert(values.begin(),values.end());
                }
                if (operand == 3 && at(p,4) == 5 && at(p,5) == -1 && at(p,6) <= 1)
                    values = vars[at(p,6) == 0 ? -2 : -3];
                for (int id = at(p,0); id <= at(p,1); ++id) {
                    if (at(p,2) == 0) vars[id] = values;
                    else { // Unsupported arithmetic becomes unknown; never guess a map ID.
                        vars[id].clear();
                    }
                }
            }
            if (code == 117) {
                const int id = at(p,0);
                if (!calls.insert(id).second) { gap(where,"recursive common-event call; expansion stopped"); continue; }
                if (id <= 0 || id >= static_cast<int>(common.size()) || !common[id].is_object()) {
                    gap(where,"missing common event " + std::to_string(id)); calls.erase(id); continue;
                }
                Json child = where;
                child["calls"].push_back({{"common_event",id},{"caller_command",i}});
                scan(common[id].value("list",Json::array()),source,x,y,vars,child,calls);
                calls.erase(id);
            }
            if (code == 355 || code == 655) {
                const std::string script = p.empty() ? "" : p[0].get<std::string>();
                if (script.find("reserveTransfer") != std::string::npos || script.find("transferPlayer") != std::string::npos)
                    gap(where,"script-driven transfer requires manual review: " + script);
            }
            if (code != 201) continue;
            const bool variable = at(p,0) == 1;
            Values targets = variable ? vars[at(p,1)] : Values{at(p,1)};
            bool inferred = false;
            if (variable && targets.empty()) { targets = savedMapValues[at(p,1)]; inferred = !targets.empty(); }
            if (targets.empty()) { gap(where,"unresolved destination variable " + std::to_string(at(p,1))); continue; }
            auto coordinate = [&](int n) {
                if (!variable) return at(p,n);
                const auto& v = vars[at(p,n)]; return v.empty() ? 0 : *v.begin();
            };
            const Values sources = vars[-1];
            for (int target : targets) {
                if (target <= 0) { gap(where,"non-positive destination " + std::to_string(target)); continue; }
                if(collect) continue;
                for(int currentMap : sources) {
                Json entry = where;
                entry["source_x"] = vars[-2].empty() ? x : *vars[-2].begin();
                entry["source_y"] = vars[-3].empty() ? y : *vars[-3].begin();
                entry["parameters"] = p;
                entry["x"] = coordinate(2); entry["y"] = coordinate(3);
                entry["direction"] = at(p,4); entry["fade"] = at(p,5);
                entry["destination_inferred_from_saved_map_variable"] = inferred;
                entry["coordinates_unknown"] = variable && (vars[at(p,2)].empty() || vars[at(p,3)].empty());
                const auto key = std::make_pair(currentMap,target);
                const auto found = edges.find(key);
                if (found == edges.end()) {
                    edges[key] = cases.size();
                    cases.push_back({{"kind","transition"},{"source",currentMap},{"target",target},
                                     {"entries",Json::array({entry})}});
                } else cases[found->second]["entries"].push_back(entry);
                }
            }
            // Transfer continuations run on their destination, including when
            // a called common event performs the transfer before returning.
            const int nextX=coordinate(2), nextY=coordinate(3);
            vars[-1]=targets; vars[-2]={nextX}; vars[-3]={nextY};
        }
    }
};
}

Json buildMapAuditPlan(const fs::path& directory) {
    Planner planner;
    planner.common = read(directory / "CommonEvents.json");
    std::map<int,Json> maps;
    std::map<int,std::string> names, failures;
    const Json infos = read(directory / "MapInfos.json");
    for (const auto& info : infos) if (info.is_object()) {
        const int id = jInt(info,"id"); if (id > 0) { maps[id] = nullptr; names[id] = jString(info,"name"); }
    }
    for (const auto& file : fs::directory_iterator(directory)) {
        const auto name = file.path().filename().string();
        if (name.size() < 11 || name.substr(0,3) != "Map" || file.path().extension() != ".json") continue;
        const std::string digits = name.substr(3,name.size()-8);
        if (!digits.empty() && digits.find_first_not_of("0123456789") == std::string::npos) maps[std::stoi(digits)] = nullptr;
    }
    for (auto& map : maps) {
        std::ostringstream name; name << "Map" << std::setfill('0') << std::setw(3) << map.first << ".json";
        try { map.second = read(directory / name.str()); }
        catch (const std::exception& error) { failures[map.first] = error.what(); }
    }
    // Pass one finds map-ID variables saved before entering shared interior maps.
    // Pass two expands their return connections, explicitly marked as inferred.
    for (int pass = 0; pass < 2; ++pass) {
        planner.collect = pass == 0;
        for (const auto& map : maps) {
            if (!map.second.is_object()) continue;
            for (const auto& event : map.second.value("events",Json::array())) {
                if (!event.is_object()) continue;
                const auto pages = event.value("pages",Json::array());
                for (std::size_t page=0; page<pages.size(); ++page) {
                    Variables vars{{-1,{map.first}},{-2,{jInt(event,"x")}},{-3,{jInt(event,"y")}}};
                    planner.scan(pages[page].value("list",Json::array()),map.first,jInt(event,"x"),jInt(event,"y"),vars,
                        {{"authored_map",map.first},{"event",jInt(event,"id")},{"page",page},{"calls",Json::array()}});
                }
            }
        }
    }
    Json cases = Json::array(), nodes = Json::array();
    for (const auto& map : maps) {
        nodes.push_back({{"id",map.first},{"name",names[map.first]},{"plan_load_error",failures[map.first]}});
        cases.push_back({{"kind","visit"},{"source",map.first},{"target",map.first}});
        // Group outgoing edges with the map visit for readable progress/reports.
        for (const auto& edge : planner.cases) if (edge["source"] == map.first) cases.push_back(edge);
    }
    for (std::size_t i=0; i<cases.size(); ++i) cases[i]["index"] = i;
    return {{"schema",1},{"maps",nodes},{"cases",cases},{"unresolved",planner.unresolved},
        {"scope","Every map and every directed connection found across all map event pages and called common-event branches. One representative entrance per directed pair; alternatives retained. Saved-map return destinations are conservative candidates. Story requirements, event execution, collision/walking and fade timing are outside this load/render audit."}};
}
}
