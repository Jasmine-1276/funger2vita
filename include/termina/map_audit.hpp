#pragma once
#include "termina/common.hpp"

namespace termina {
// Diagnostic coverage is all authored pages/branches, independent of story state.
Json buildMapAuditPlan(const fs::path& dataDirectory);
struct MapAuditOptions {
    fs::path plan, results;
    int start = 0, count = 20, frames = 30;
};
class Game;
class MapTransitionAudit {
public:
    static int run(Game& game, const MapAuditOptions& options);
};
}
