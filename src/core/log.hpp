#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace peek::core {

enum class LogLevel : std::uint8_t {
    Trace = 0,
    Info,
    Warn,
    Error,
};

class Logger {
public:
    static Logger& Instance() noexcept;

    void SetLogFile(const std::string& utf8_path);
    void SetMinLevel(LogLevel level) noexcept;
    void Write(LogLevel level, std::string_view message);

private:
    Logger() = default;
};

inline void LogInfo(std::string_view msg) { Logger::Instance().Write(LogLevel::Info, msg); }
inline void LogWarn(std::string_view msg) { Logger::Instance().Write(LogLevel::Warn, msg); }
inline void LogError(std::string_view msg) { Logger::Instance().Write(LogLevel::Error, msg); }

} // namespace peek::core
