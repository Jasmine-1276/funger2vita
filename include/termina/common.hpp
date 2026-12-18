#pragma once

#include <nlohmann/json.hpp>
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace termina {
#ifndef TERMINA_LOGICAL_WIDTH
#define TERMINA_LOGICAL_WIDTH 960
#endif
#ifndef TERMINA_LOGICAL_HEIGHT
#define TERMINA_LOGICAL_HEIGHT 544
#endif
inline constexpr int kRuntimeViewportWidth = TERMINA_LOGICAL_WIDTH;
inline constexpr int kRuntimeViewportHeight = TERMINA_LOGICAL_HEIGHT;

struct AudioCue {
    std::string action = "play"; // play, fade, stop
    std::string category;       // bgm, bgs, me, se
    std::string name;
    int volume = 90;
    int pitch = 100;
    int pan = 0;
    double durationSeconds = 0.0;
    double positionSeconds = -1.0; // Explicit seek on load; -1 preserves ordinary playback.
    bool synchronizeStart = false; // Timed event waits begin after the first PCM buffer is ready.
    bool predecode = false; // Preload short sound effects as PCM.
};
using Json = nlohmann::json;
namespace fs = std::filesystem;

inline int jInt(const Json& j, const char* key, int fallback = 0) {
    const auto it = j.find(std::string_view(key));
    if (it == j.end() || it->is_null()) return fallback;
    try { return it->get<int>(); } catch (...) { return fallback; }
}
inline double jDouble(const Json& j, const char* key, double fallback = 0.0) {
    const auto it = j.find(std::string_view(key));
    if (it == j.end() || it->is_null()) return fallback;
    try { return it->get<double>(); } catch (...) { return fallback; }
}
inline std::string jString(const Json& j, const char* key, std::string fallback = {}) {
    const auto it = j.find(std::string_view(key));
    if (it == j.end() || it->is_null()) return fallback;
    try { return it->get<std::string>(); } catch (...) { return fallback; }
}
inline bool jBool(const Json& j, const char* key, bool fallback = false) {
    const auto it = j.find(std::string_view(key));
    if (it == j.end() || it->is_null()) return fallback;
    try { return it->get<bool>(); } catch (...) { return fallback; }
}
inline const Json& arrayAt(const Json& j, std::size_t i) {
    static const Json nullValue;
    if (!j.is_array() || i >= j.size()) return nullValue;
    return j[i];
}
inline const Json& arrayValue(const Json& object, const char* key) {
    static const Json emptyArray = Json::array();
    if (!object.is_object()) return emptyArray;
    const auto it = object.find(std::string_view(key));
    if (it == object.end() || !it->is_array()) return emptyArray;
    return *it;
}
inline const Json& objectValue(const Json& object, const char* key) {
    static const Json emptyObject = Json::object();
    if (object.is_null() || !object.is_object()) return emptyObject;
    const auto it = object.find(std::string_view(key));
    if (it == object.end() || it->is_null()) return emptyObject;
    return *it;
}
inline const Json& objectValue(const Json& object, const char* key, const Json& fallback) {
    if (object.is_null() || !object.is_object()) return fallback;
    const auto it = object.find(std::string_view(key));
    if (it == object.end() || it->is_null()) return fallback;
    return *it;
}
inline Json& ensureObject(Json& object, const char* key) {
    if (object.is_null() || !object.is_object()) object = Json::object();
    auto& child = object[key];
    if (child.is_null() || !child.is_object()) child = Json::object();
    return child;
}
inline int intAt(const Json& j, std::size_t i, int fallback = 0) {
    const auto& v = arrayAt(j, i);
    try { return v.is_null() ? fallback : v.get<int>(); } catch (...) { return fallback; }
}
inline std::string stringAt(const Json& j, std::size_t i, std::string fallback = {}) {
    const auto& v = arrayAt(j, i);
    try { return v.is_null() ? fallback : v.get<std::string>(); } catch (...) { return fallback; }
}
inline Json loadJson(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("Cannot open JSON file: " + path.string());
    Json value;
    in >> value;
    return value;
}
inline std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}
inline bool isDiagonalCharacterName(const std::string& name) {
    const std::size_t prefixEnd = name.find_first_not_of("!%");
    return prefixEnd != 0 && name.substr(0, prefixEnd).find('%') != std::string::npos;
}
inline std::vector<std::string> splitWords(const std::string& line) {
    std::istringstream in(line);
    std::vector<std::string> out;
    std::string s;
    while (in >> s) out.push_back(s);
    return out;
}
inline std::string join(const std::vector<std::string>& values, std::size_t from) {
    std::string result;
    for (std::size_t i = from; i < values.size(); ++i) {
        if (!result.empty()) result += ' ';
        result += values[i];
    }
    return result;
}
} // namespace termina
