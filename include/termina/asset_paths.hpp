#pragma once
#include <filesystem>

namespace termina {
// The converter's termina folder can be copied directly into ux0:/data.
// Keep the older termina/www installation working; an explicit --root still wins.
inline std::filesystem::path defaultVitaGameRoot(const std::filesystem::path& directory) {
    std::error_code error;
    if (std::filesystem::is_regular_file(directory / "data" / "System.json", error) && !error)
        return directory;
    return directory / "www";
}
}
