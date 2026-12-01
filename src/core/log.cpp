#include "core/log.hpp"

#include <chrono>
#include <format>
#include <fstream>
#include <mutex>

namespace peek::core {

namespace {

std::mutex g_log_mutex;
std::ofstream g_log_stream;
LogLevel g_min_level = LogLevel::Info;

constexpr std::string_view LevelTag(LogLevel level) noexcept {
    switch (level) {
        case LogLevel::Trace: return "TRACE";
        case LogLevel::Info: return "INFO";
        case LogLevel::Warn: return "WARN";
        case LogLevel::Error: return "ERROR";
    }
    return "INFO";
}

} // namespace

Logger& Logger::Instance() noexcept {
    static Logger instance;
    return instance;
}

void Logger::SetLogFile(const std::string& utf8_path) {
    std::scoped_lock lock(g_log_mutex);
    if (g_log_stream.is_open()) {
        g_log_stream.close();
    }
    g_log_stream.open(utf8_path, std::ios::out | std::ios::app);
}

void Logger::SetMinLevel(LogLevel level) noexcept {
    std::scoped_lock lock(g_log_mutex);
    g_min_level = level;
}

void Logger::Write(LogLevel level, std::string_view message) {
    std::scoped_lock lock(g_log_mutex);
    if (static_cast<std::uint8_t>(level) < static_cast<std::uint8_t>(g_min_level)) {
        return;
    }
    if (!g_log_stream.is_open()) {
        return;
    }
    const auto now = std::chrono::system_clock::now();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    g_log_stream << std::format("[{}][{}] {}\n", ms, LevelTag(level), message);
    g_log_stream.flush();
}

} // namespace peek::core
