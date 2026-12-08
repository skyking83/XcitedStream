#include "core/logger.h"

#include <chrono>
#include <cstddef>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <filesystem>

#ifdef _WIN32
#include <windows.h>
#elif defined(__ANDROID__)
#include <android/log.h>
#endif

namespace xcited {

namespace {
const char* levelToString(LogLevel lvl) {
    switch (lvl) {
        case LogLevel::Debug: return "DBG";
        case LogLevel::Info:  return "INF";
        case LogLevel::Warn:  return "WRN";
        case LogLevel::Error: return "ERR";
    }
    return "INF";
}

std::string nowTimestamp() {
    using namespace std::chrono;
    auto now = system_clock::now();
    auto ms = duration_cast<milliseconds>(now.time_since_epoch()) % 1000;
    std::time_t t = system_clock::to_time_t(now);
    std::tm tmBuf{};
#ifdef _WIN32
    localtime_s(&tmBuf, &t);
#else
    localtime_r(&t, &tmBuf);
#endif
    std::ostringstream oss;
    oss << std::put_time(&tmBuf, "%H:%M:%S")
        << '.' << std::setw(3) << std::setfill('0') << ms.count();
    return oss.str();
}
} // namespace

Logger& Logger::instance() {
    static Logger inst;
    return inst;
}

void Logger::init(const std::string& logFilePath) {
    std::lock_guard<std::mutex> lock(mutex_);
    try {
        std::filesystem::path p(logFilePath);
        if (p.has_parent_path()) {
            std::filesystem::create_directories(p.parent_path());
        }
        file_.open(logFilePath, std::ios::out | std::ios::trunc);
    } catch (...) {
    }
}

void Logger::log(LogLevel level, const std::string& category, const std::string& message) {
    LogEntry entry{nowTimestamp(), level, category, message};
    std::string formatted = "[" + entry.timestamp + "] [" + levelToString(level) + "] [" + category + "] " + message + "\n";

    std::lock_guard<std::mutex> lock(mutex_);
    if (ring_.size() >= kMaxRingSize) {
        ring_.erase(ring_.begin());
    }
    ring_.push_back(std::move(entry));

    if (file_.is_open()) {
        file_ << formatted;
        if (level != LogLevel::Debug) {
            file_.flush();
        }
    }
#ifdef _WIN32
    if (level != LogLevel::Debug) {
        OutputDebugStringA(formatted.c_str());
    }
#elif defined(__ANDROID__)
    int prio = ANDROID_LOG_INFO;
    switch (level) {
        case LogLevel::Debug: prio = ANDROID_LOG_DEBUG; break;
        case LogLevel::Info:  prio = ANDROID_LOG_INFO; break;
        case LogLevel::Warn:  prio = ANDROID_LOG_WARN; break;
        case LogLevel::Error: prio = ANDROID_LOG_ERROR; break;
    }
    __android_log_print(prio, "XcitedStream", "[%s] %s", category.c_str(), message.c_str());
#endif
}

std::vector<LogEntry> Logger::getRecentEntries(size_t maxCount) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (ring_.size() <= maxCount) {
        return ring_;
    }
    return std::vector<LogEntry>(ring_.end() - static_cast<std::ptrdiff_t>(maxCount), ring_.end());
}

void Logger::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    ring_.clear();
}

} // namespace xcited
