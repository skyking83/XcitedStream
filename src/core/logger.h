#pragma once

#include <string>
#include <vector>
#include <mutex>
#include <fstream>
#include <cstdint>

namespace xcited {

enum class LogLevel {
    Debug,
    Info,
    Warn,
    Error,
};

struct LogEntry {
    std::string timestamp;
    LogLevel level = LogLevel::Info;
    std::string category;
    std::string message;
};

class Logger {
public:
    static Logger& instance();

    void init(const std::string& logFilePath);
    void log(LogLevel level, const std::string& category, const std::string& message);

    std::vector<LogEntry> getRecentEntries(size_t maxCount = 500) const;
    void clear();

private:
    Logger() = default;
    mutable std::mutex mutex_;
    std::vector<LogEntry> ring_;
    std::ofstream file_;
    static constexpr size_t kMaxRingSize = 2000;
};

#define LOG_DEBUG(cat, msg) ::xcited::Logger::instance().log(::xcited::LogLevel::Debug, (cat), (msg))
#define LOG_INFO(cat, msg)  ::xcited::Logger::instance().log(::xcited::LogLevel::Info,  (cat), (msg))
#define LOG_WARN(cat, msg)  ::xcited::Logger::instance().log(::xcited::LogLevel::Warn,  (cat), (msg))
#define LOG_ERROR(cat, msg) ::xcited::Logger::instance().log(::xcited::LogLevel::Error, (cat), (msg))

} // namespace xcited
