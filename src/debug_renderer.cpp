#include "termina/renderer.hpp"
#include <iomanip>
#include <sstream>

namespace termina {
namespace { constexpr int kLogicalWidth=960,kLogicalHeight=544; }
void Renderer::drawDebugMenu(const Game& game) {
    const auto& debug=game.debugMenu();
    SDL_RenderSetLogicalSize(renderer_,kLogicalWidth,kLogicalHeight);
    SDL_RenderSetScale(renderer_,1,1);SDL_RenderSetClipRect(renderer_,nullptr);
    fillRect(0,0,kLogicalWidth,kLogicalHeight,{0,0,0,160});
    drawPanel(100,16,760,512,{16,20,24,248});
    drawText("DEBUG",122,24,2,{235,225,200,255},700,26,false);
    const char* periods[]={"Afternoon","Dusk","Evening"};
    const std::array<std::string,11> labels{{
        "Save game", "Target map: " + std::to_string(debug.targetMap),
        "Target X: " + std::to_string(debug.targetX), "Target Y: " + std::to_string(debug.targetY),
        "Confirm teleport", "Target day: " + std::to_string(debug.day),
        std::string("Target time: ")+periods[debug.time], "Apply day / time",
        std::string("Combat: ")+(debug.combatDisabled?"OFF (automatic victory)":"ON"),
        std::string("Overdraw display: ")+(debug.overdraw?"ON":"OFF"), "Resume game"
    }};
    for(std::size_t row=0;row<labels.size();++row) {
        const int y=62+int(row)*29;
        if(int(row)==debug.selection)fillRect(116,y-1,728,29,{45,65,87,255});
        drawText((int(row)==debug.selection?"> ":"  ")+labels[row],124,y,2,
            {235,230,219,255},704,23,false);
    }
    drawText(debug.status,122,391,1,{180,215,190,255},714,18,true);
    drawText("Up / Down: select   Left / Right: change value",122,447,1,{190,190,185,255},714,18,false);
    drawText("Cross / Enter on map/X/Y: step " + std::to_string(debug.numberStep) +
        "   Hold L / Shift: x10",122,471,1,{190,190,185,255},714,18,false);
    drawText("Circle / Escape / R: close   Changes apply only when confirmed",122,495,1,{190,190,185,255},714,17,false);
}

void Renderer::drawOverdrawLegend() {
    SDL_RenderSetLogicalSize(renderer_,kLogicalWidth,kLogicalHeight);
    SDL_RenderSetScale(renderer_,1,1);SDL_RenderSetClipRect(renderer_,nullptr);
    const auto& stats=overdraw_.stats();
    fillRect(6,5,948,68,{0,0,0,224});
    std::ostringstream text;
    int width=0,height=0;SDL_GetRendererOutputSize(renderer_,&width,&height);
    text<<"OVERDRAW   draws "<<stats.draws<<"   peak "<<stats.peak<<"   average "
        <<std::fixed<<std::setprecision(2)<<(width>0 && height>0?double(stats.fragments)/width/height:0);
    drawText(text.str(),16,9,1,{235,235,225,255},925,18,false);
    drawText("Black 0   Green 1   Yellow 4   Red 8+   R / F5: debug menu",16,32,1,{235,235,225,255},925,18,false);
    drawText("Geometric coverage; alpha included. Cache passes / debug UI excluded.",16,52,1,{180,185,190,255},925,15,false);
}
} // namespace termina
