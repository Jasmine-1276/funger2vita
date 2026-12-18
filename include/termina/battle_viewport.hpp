#pragma once

#include <algorithm>
#include <cmath>

namespace termina {

inline constexpr int kBattleViewportWidth = 816;
inline constexpr int kBattleViewportHeight = 612;
inline constexpr int kMvBattleScreenHeight = 624;

struct BattleSpriteRect {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
};

struct BattleSpritePoint {
    int x = 0;
    int y = 0;
};

inline BattleSpritePoint frontViewActorHome(int index) {
    return {
        kBattleViewportWidth / 8 + kBattleViewportWidth / 4 * index,
        kMvBattleScreenHeight - 180
    };
}

inline BattleSpriteRect placeBattleSprite(int anchorX, int anchorY,
                                          int sourceWidth, int sourceHeight,
                                          double xAnchor, double yAnchor) {
    if (sourceWidth <= 0 || sourceHeight <= 0) return {};
    return {
        anchorX - static_cast<int>(std::lround(sourceWidth * xAnchor)),
        anchorY - static_cast<int>(std::lround(sourceHeight * yAnchor)),
        sourceWidth,
        sourceHeight
    };
}

} // namespace termina
