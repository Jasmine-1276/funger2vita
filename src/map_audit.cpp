#include "termina/map_audit.hpp"
#include "termina/renderer.hpp"
#include "termina/audio.hpp"
#include <algorithm>
#include <chrono>
#include <map>
#include <mutex>
#include <streambuf>
#include <thread>
#if TERMINA_VITA
#include <psp2/kernel/sysmem.h>
#endif

namespace termina {
namespace {
// Keep existing diagnostics visible and attribute decoder/image errors to a case.
class ErrorCapture : public std::streambuf {
    std::streambuf* previous_;
    std::mutex mutex_;
    // std::cerr is unbuffered, so concurrent writers arrive one character at a
    // time. Assemble each thread's line separately and forward whole lines.
    std::map<std::thread::id,std::string> pending_;
    std::vector<std::string> lines_;
    void append(const char* data, std::streamsize count) {
        std::lock_guard<std::mutex> lock(mutex_);
        std::string& line = pending_[std::this_thread::get_id()];
        for (std::streamsize i=0; i<count; ++i) {
            if (data[i] != '\n') { line += data[i]; continue; }
            previous_->sputn(line.data(),static_cast<std::streamsize>(line.size()));
            previous_->sputc('\n');
            lines_.push_back(std::move(line)); line.clear();
        }
    }
    int overflow(int ch) override {
        if (ch == traits_type::eof()) return traits_type::not_eof(ch);
        const char c = static_cast<char>(ch);
        append(&c,1);
        return ch;
    }
    std::streamsize xsputn(const char* data, std::streamsize count) override {
        append(data,count);
        return count;
    }
    int sync() override { std::lock_guard<std::mutex> lock(mutex_); return previous_->pubsync(); }
public:
    ErrorCapture() : previous_(std::cerr.rdbuf(this)) {}
    ~ErrorCapture() override { std::cerr.rdbuf(previous_); }
    std::vector<std::string> take() {
        std::lock_guard<std::mutex> lock(mutex_);
        auto result = std::move(lines_); lines_.clear(); return result;
    }
};
}

int MapTransitionAudit::run(Game& game, const MapAuditOptions& options) {
    std::ifstream input(options.plan);
    if (!input) throw std::runtime_error("Cannot open audit plan: " + options.plan.string());
    Json plan; input >> plan;
    if (plan.value("schema",0) != 1 || !plan.at("cases").is_array()) throw std::runtime_error("Invalid audit plan.");
    if (options.start < 0 || options.count < 1 || options.frames < 1 || options.frames > 600)
        throw std::runtime_error("Invalid audit range/frame count.");
    // host0's append flag can replay buffered data. Seek once, then use ordinary
    // positioned writes, as the startup logger does. Preserve earlier chunks.
    if (!fs::exists(options.results)) { std::ofstream create(options.results); }
    std::fstream output(options.results,std::ios::in|std::ios::out|std::ios::binary|std::ios::ate);
    if (!output) throw std::runtime_error("Cannot append audit results: " + options.results.string());
    if(output.tellp()>0) { output << '\n'; output.flush(); }
    auto emit = [&](Json record) {
        record["ticks_ms"] = SDL_GetTicks();
        output << record.dump(-1,' ',true) << '\n'; output.flush();
        if (!output) throw std::runtime_error("Audit journal write failed.");
    };
    // No gameplay update/input loop runs here: autoruns cannot execute saves or
    // obscure the target by redirecting the player to another map or battle.
    ErrorCapture errors;
    Renderer renderer;
    if (!renderer.initialize(false)) throw std::runtime_error("Audit renderer initialization failed.");
    AudioManager audio;
    if (!audio.initialize() || !audio.available()) throw std::runtime_error("Audit audio initialization failed.");
    const auto& cases = plan.at("cases");
    const int end = static_cast<int>(std::min<std::size_t>(cases.size(),static_cast<std::size_t>(options.start)+options.count));
    emit({{"type","chunk_begin"},{"start",options.start},{"end",end},{"total",cases.size()}});
    for (int index=options.start; index<end; ++index) {
        const Json& test = cases[index];
        Json result = {{"type","result"},{"index",index},{"source",test.at("source")},
            {"target",test.at("target")},{"kind",test.at("kind")},{"status","passed"},
            {"errors",Json::array()},{"diagnostics",Json::array()},{"phases",Json::array()}};
        std::string stage;
        const auto started = std::chrono::steady_clock::now();
        // Attribute captured diagnostics to the stage that was active when they
        // were written, rather than to whichever stage the case finished in.
        auto collect = [&]() {
            for (const auto& line : errors.take()) {
                result["diagnostics"].push_back(line);
                std::string lower=line; std::transform(lower.begin(),lower.end(),lower.begin(),[](unsigned char c){return static_cast<char>(std::tolower(c));});
                if (lower.find("failed")!=std::string::npos || lower.find("could not")!=std::string::npos || lower.find("missing ogg")!=std::string::npos || lower.find("not found")!=std::string::npos || lower.find("cue dropped")!=std::string::npos)
                    result["errors"].push_back({{"stage",stage},{"error",line}});
            }
        };
        auto phase = [&](const std::string& name) {
            collect();
            stage = name;
            emit({{"type","phase"},{"index",index},{"source",test["source"]},{"target",test["target"]},{"stage",stage}});
            result["phases"].push_back({{"stage",stage},{"elapsed_ms",std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-started).count()}});
        };
        errors.take();
        // Retry failed image cache entries independently for each case. Successful
        // textures retain the ordinary renderer cache/eviction behavior.
        for (auto it=renderer.textureCache_.begin(); it!=renderer.textureCache_.end();) {
            if (!it->second.texture && !it->first.empty() && it->first[0]!='@') it=renderer.textureCache_.erase(it);
            else ++it;
        }
        auto render = [&]() {
            for (const auto& cue : game.takeAudioCues()) {
                if(cue.action=="play" && !cue.name.empty()) {
                    fs::path asset=game.assetRoot()/"audio"/cue.category/cue.name;
                    if(!asset.has_extension()) asset += ".ogg";
                    if(!fs::exists(asset)) result["errors"].push_back({{"stage",stage},{"error","audio asset missing"},{"asset",asset.string()}});
                }
                audio.process(cue,game.assetRoot());
            }
            for (int frame=0; frame<options.frames; ++frame) {
                SDL_PumpEvents();
                audio.update(1.0/60.0);
                if (!renderer.draw(game)) throw std::runtime_error(std::string("Renderer draw failed: ")+SDL_GetError());
                if (!renderer.presentationVSync()) SDL_Delay(16);
            }
            for (const auto& item : renderer.textureCache_) {
                if (!item.second.texture && !item.first.empty() && item.first[0]!='@')
                    result["errors"].push_back({{"stage",stage},{"error","image load failed"},{"asset",item.first}});
            }
        };
        try {
            phase("source_load");
            game.resetNewGameState();
            game.demoActive_ = true;
            game.titleScreenActive_ = false;
            const bool transfer = test.at("kind") == "transition";
            const Json entry = transfer ? test.at("entries").at(0) : Json::object();
            game.loadMap(test.at("source").get<int>(),entry.value("source_x",0),entry.value("source_y",0),2);
            game.runners_.clear(); game.pendingRunners_.clear();
            phase("source_render_audio"); render();
            if (transfer) {
                phase("transfer_command");
                const auto p = entry.at("parameters");
                if (p.at(0) == 1) {
                    game.setVariableValue(p.at(1).get<int>(),test.at("target").get<int>());
                    game.setVariableValue(p.at(2).get<int>(),entry.at("x").get<int>());
                    game.setVariableValue(p.at(3).get<int>(),entry.at("y").get<int>());
                }
                EventRunner runner; runner.mapId=game.mapId(); runner.eventId=entry.value("event",0);
                EventFrame frame;
                game.executeCommand(runner,frame,{{"code",201},{"parameters",p}});
                if (!game.pendingTransfer_) throw std::runtime_error("Transfer command did not enqueue a map load.");
                // Test the actual transfer/load path; do not spend the audit waiting
                // for visual fades, or execute any unrelated map event runners.
                game.pluginState_["screen"]["fadeRemaining"] = 0;
                phase("target_load"); game.tickRunners(0.0);
                game.runners_.clear(); game.pendingRunners_.clear();
                game.pluginState_["screen"]["fadeAlpha"] = 0;
                game.pluginState_["screen"]["fadeRemaining"] = 0;
                if (game.mapId() != test.at("target").get<int>()) throw std::runtime_error("Transfer reached the wrong map.");
                result["entry"] = entry;
                result["actual_x"] = game.playerX(); result["actual_y"] = game.playerY();
                phase("target_render_audio"); render();
            }
        } catch (const std::exception& error) {
            result["errors"].push_back({{"stage",stage},{"error",error.what()}});
        }
        collect();
        if (!result["errors"].empty()) result["status"]="failed";
        result["memory"]={{"texture_bytes",renderer.cachedTextureBytes_},{"texture_entries",renderer.textureCache_.size()}};
#if TERMINA_VITA
        SceKernelFreeMemorySizeInfo memory{};memory.size=sizeof(memory);
        if(sceKernelGetFreeMemorySize(&memory)>=0)
            result["memory"].update({{"free_user",memory.size_user},{"free_cdram",memory.size_cdram},{"free_phycont",memory.size_phycont}});
#endif
        result["elapsed_ms"]=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-started).count();
        emit(result);
    }
    emit({{"type","chunk_complete"},{"next_index",end},{"total",cases.size()}});
    return 0;
}
}
