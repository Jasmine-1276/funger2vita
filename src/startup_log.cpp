#include "termina/startup_log.hpp"

#include <chrono>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>
#include <condition_variable>
#include <deque>
#include <thread>
#include <system_error>

namespace termina {
namespace {
std::ofstream logFile;
std::mutex logMutex;
std::chrono::steady_clock::time_point logStart;
std::condition_variable logReady;
std::deque<std::string> pendingLines;
bool backgroundLogging = false;
bool logInitialized = false;
bool backgroundLoggingAllowed = true;
bool stopping = false;
struct LogWorker {
    std::thread thread;
    ~LogWorker() {
        {
            std::lock_guard<std::mutex> lock(logMutex);
            stopping = true;
        }
        logReady.notify_one();
        if (thread.joinable()) thread.join();
    }
} worker;

std::string formatLine(const std::string& message) {
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - logStart).count();
    std::ostringstream line;
    line << "[+" << std::setw(8) << std::setfill('0') << elapsed
         << " ms] " << message << '\n';
    return line.str();
}

void writeLine(const std::string& line) {
    logFile << line;
    logFile.flush();
    if (!logFile) {
        std::cerr << "Startup log write failed.\n";
        logFile.clear();
    }
}
}

bool initializeStartupLog(const std::filesystem::path& path,
                          std::string& error) {
    std::lock_guard<std::mutex> lock(logMutex);
    std::error_code filesystemError;
    if (!path.parent_path().empty()) {
        std::filesystem::create_directories(path.parent_path(), filesystemError);
        if (filesystemError) {
            error = "Cannot create startup log directory " +
                path.parent_path().string() + ": " + filesystemError.message();
            return false;
        }
    }

    logFile.open(path, std::ios::out | std::ios::trunc);
    if (!logFile) {
        error = "Cannot open startup log file: " + path.string();
        return false;
    }
    logStart = std::chrono::steady_clock::now();
    // Devkit host0 packet transport is shared with control/TTY traffic and
    // does not tolerate background file writes reliably. Keep that optional
    // transport synchronous; normal ux0 and desktop logs use the worker.
    backgroundLoggingAllowed = path.generic_string().rfind("host0:", 0) != 0;
    logInitialized = true;
    writeLine(formatLine("Startup log opened: " + path.string()));
    return true;
}

void writeStartupLog(const std::string& message) {
    std::lock_guard<std::mutex> lock(logMutex);
    if (!logInitialized) return;
    std::string line = formatLine(message);
    if (!backgroundLogging) { writeLine(line); return; }
    // Bound diagnostic memory without making gameplay wait for a slow device.
    if (pendingLines.size() >= 512) pendingLines.pop_front();
    pendingLines.push_back(std::move(line));
    logReady.notify_one();
}

void startBackgroundLogging() {
    std::lock_guard<std::mutex> lock(logMutex);
    if (!logInitialized || backgroundLogging || !backgroundLoggingAllowed) return;
    try {
        worker.thread = std::thread([] {
            for (;;) {
                std::deque<std::string> lines;
                {
                    std::unique_lock<std::mutex> guard(logMutex);
                    logReady.wait(guard, [] { return stopping || !pendingLines.empty(); });
                    if (pendingLines.empty() && stopping) return;
                    lines.swap(pendingLines);
                }
                for (const auto& line : lines) writeLine(line);
            }
        });
        backgroundLogging = true;
    } catch (const std::system_error&) {
        // If a worker cannot be created, preserve the existing diagnostic path.
    }
}

} // namespace termina
