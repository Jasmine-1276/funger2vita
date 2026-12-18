#include "termina/game.hpp"

namespace termina {
void MapData::initializeRitualCircleInteractions() {
    // Termina authors a circle as nine separate !iki11 cells. Only its center
    // has commands. Recover that footprint from the source pages, including
    // circles which have not yet acquired a sigil in the current save.
    const auto hasCell = [](const MapEvent& event, int column, int row) {
        for (const Json& page : objectValue(event.data, "pages")) {
            const Json& image = objectValue(page, "image");
            if (jString(image, "characterName") == "!iki11" &&
                jInt(image, "direction") == 2 + row * 2 &&
                jInt(image, "pattern", -1) == column &&
                jInt(image, "characterIndex", -1) == 1) return true;
        }
        return false;
    };
    for (MapEvent& center : runtimeEvents) {
        center.ritualCircleInteraction = false;
        if (!hasCell(center, 1, 1)) continue;
        bool complete = true;
        for (int y = -1; y <= 1 && complete; ++y) {
            for (int x = -1; x <= 1; ++x) {
                const auto cell = std::find_if(runtimeEvents.begin(), runtimeEvents.end(),
                    [&](const MapEvent& event) {
                        return event.x() == center.x() + x && event.y() == center.y() + y &&
                            hasCell(event, x + 1, y + 1);
                    });
                if (cell == runtimeEvents.end()) { complete = false; break; }
            }
        }
        center.ritualCircleInteraction = complete;
    }
}

int MapData::tile(int x, int y, int z) const {
    x=roundX(x);y=roundY(y);
    if (!valid(x, y) || z < 0 || z >= 6) return 0;
    const std::size_t index = static_cast<std::size_t>(x + width * (y + height * z));
    return index < tiles.size() ? tiles[index] : 0;
}
} // namespace termina
