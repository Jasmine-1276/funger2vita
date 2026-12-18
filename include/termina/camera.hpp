#pragma once

#include <algorithm>
#include <cmath>

namespace termina {
struct CropRect {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
};

inline CropRect centeredCropForAspect(int sourceWidth, int sourceHeight,
                                      int targetWidth, int targetHeight) {
    CropRect source{0, 0, sourceWidth, sourceHeight};
    if (sourceWidth <= 0 || sourceHeight <= 0 || targetWidth <= 0 || targetHeight <= 0)
        return source;
    const double targetAspect = static_cast<double>(targetWidth) / targetHeight;
    if (static_cast<double>(sourceWidth) / sourceHeight > targetAspect) {
        source.width = static_cast<int>(std::lround(sourceHeight * targetAspect));
        source.x = (sourceWidth - source.width) / 2;
    } else {
        source.height = static_cast<int>(std::lround(sourceWidth / targetAspect));
        source.y = (sourceHeight - source.height) / 2;
    }
    return source;
}

inline int clampedCameraOffset(int mapPixels, int viewportPixels, double playerPixel,
                              double scrollPixels, double shakePixels) {
    const int maximum = mapPixels - viewportPixels;
    // MV setDisplayPos centers a map that is smaller than the screen.
    if (maximum <= 0) return static_cast<int>(std::lround(maximum / 2.0));
    const int centered = static_cast<int>(std::lround(
        playerPixel - static_cast<double>(viewportPixels) / 2.0));
    const int base = std::clamp(centered, 0, maximum);
    const int requested = base + static_cast<int>(std::lround(scrollPixels)) +
        static_cast<int>(std::lround(shakePixels));
    return std::clamp(requested, 0, maximum);
}
} // namespace termina
