#pragma once
#include <SDL.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace termina {
inline constexpr int kCursorHaloX = 12;
inline constexpr int kCursorHaloY = 4;
// Each MV Window owns its animation counter, including when another window
// becomes active. Inactive selections stay visible at contentsOpacity.
enum class CursorWindow : std::size_t {
    Title, Choices, NameInput, NumberInput, MenuCommand, MenuActors,
    ItemCategory, ItemList, ItemAction, ItemDiscard, SkillType, SkillList,
    EquipCommand, EquipSlot, EquipItem, CraftCommand, CraftList, CraftNumber,
    OptionsCategory, OptionsList, GameEnd, BattleCommand, BattleSkills,
    BattleItems, BattleStatus, BattleActors, BattleEnemies, SavefileList, Count
};
struct WindowCursorClock {
    std::uint64_t frames = 0, lastDraw = 0;
    double remainder = 0;
    void advance(double seconds, bool active) {
        if (!active || !std::isfinite(seconds) || seconds <= 0 || seconds > 2) return;
        remainder += seconds * 60;
        const auto whole = static_cast<std::uint64_t>(remainder + 1e-9);
        frames = (frames + whole) % 40;
        remainder -= static_cast<double>(whole);
    }
    Uint8 opacity(bool active, Uint8 contentsOpacity = 255) const {
        const int phase = static_cast<int>(frames % 40);
        const int offset = active ? std::min(phase, 40 - phase) * 8 : 0;
        return static_cast<Uint8>(std::max(0, static_cast<int>(contentsOpacity) - offset));
    }
};
// Window_Selectable.itemRect, including GALV_BustMenu's global spacing = 0.
inline SDL_Rect windowCursorItemRect(int contentsWidth, int columns, int rowHeight,
    int index, int spacing = 0, int scrollX = 0, int scrollY = 0) {
    columns = std::max(1, columns);
    const int width = static_cast<int>(std::floor(
        static_cast<double>(contentsWidth + spacing) / columns - spacing));
    return {index % columns * (width + spacing) - scrollX,
        index / columns * rowHeight - scrollY, width, rowHeight};
}
struct CursorSlice { SDL_Rect source, destination; };
struct BattlerSelectionClock {
    double frames = 0;
    bool flashing(double seconds, bool selected) {
        if (!selected) { frames = 0; return false; }
        if (std::isfinite(seconds) && seconds > 0 && seconds <= 2)
            frames = std::fmod(frames + seconds * 60, 30.0);
        return static_cast<int>(frames + 1e-9) < 15;
    }
};
inline std::array<CursorSlice, 9> windowCursorSlices(int width, int height) {
    // Literal Window._refreshCursor blit order: center, edges, then corners.
    return {{{{100,100,40,40},{4,4,width-8,height-8}},
        {{100,96,40,4},{4,0,width-8,4}}, {{100,140,40,4},{4,height-4,width-8,4}},
        {{96,100,4,40},{0,4,4,height-8}}, {{140,100,4,40},{width-4,4,4,height-8}},
        {{96,96,4,4},{0,0,4,4}}, {{140,96,4,4},{width-4,0,4,4}},
        {{96,140,4,4},{0,height-4,4,4}}, {{140,140,4,4},{width-4,height-4,4,4}}}};
}
// Canvas drawImage filtering and source-over composition, followed by an
// ordinary nearest-filtered MV Bitmap sprite at the scene's scale.
SDL_Surface* composeWindowCursor(SDL_Surface* skin, int width, int height);
SDL_Surface* composeWindowCursorArtwork(SDL_Surface* skin, int width, int height, bool fallback);
}
