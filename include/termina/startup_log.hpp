#pragma once

#include <filesystem>
#include <string>

namespace termina {

bool initializeStartupLog(const std::filesystem::path& path,
                          std::string& error);
void writeStartupLog(const std::string& message);
// Keep startup failures synchronous, then queue runtime writes off the frame loop.
void startBackgroundLogging();

} // namespace termina
