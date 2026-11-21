// paperclip/include/paperclip/core/log.h
// Thread-safe logger with console + rotating file sinks and an in-memory ring
// buffer that the Studio UI can display live.
#pragma once

#include <cstdint>
#include <cstdarg>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

namespace pc {

enum class LogLevel : int { Trace = 0, Debug = 1, Info = 2, Warn = 3, Error = 4, None = 5 };

struct LogRecord {
    double timestampMs = 0;
    LogLevel level = LogLevel::Info;
    std::string tag;    // "core", "vision", "agent", ...
    std::string text;
};

class Logger {
public:
    static Logger& instance();

    // dir: log directory, e.g. "UserData/logs". Creates it if missing.
    void initialize(const std::string& dir = "UserData/logs", LogLevel minLevel = LogLevel::Debug);
    void shutdown();
    void setMinLevel(LogLevel level) { minLevel_ = level; }
    LogLevel minLevel() const { return minLevel_; }
    void setConsoleEnabled(bool on) { console_ = on; }

    void log(LogLevel level, const char* tag, const char* fmt, ...)
#if defined(__GNUC__)
        __attribute__((format(printf, 4, 5)))
#endif
        ;

    // Recent records (newest last), copied under lock.
    std::vector<LogRecord> recent(size_t maxCount = 500) const;
    void clearRecent();

private:
    Logger() = default;
    void writeRaw(const LogRecord& rec);   // caller holds mutex_
    void rotateIfNeeded();

    mutable std::mutex mutex_;
    std::deque<LogRecord> ring_;
    std::string dir_ = "UserData/logs";
    std::string currentFile_;
    void* file_ = nullptr;      // FILE*
    int fileDay_ = -1;
    size_t fileBytes_ = 0;
    LogLevel minLevel_ = LogLevel::Debug;
    bool console_ = true;
};

#define PC_LOGT(tag, ...) ::pc::Logger::instance().log(::pc::LogLevel::Trace, tag, __VA_ARGS__)
#define PC_LOGD(tag, ...) ::pc::Logger::instance().log(::pc::LogLevel::Debug, tag, __VA_ARGS__)
#define PC_LOGI(tag, ...) ::pc::Logger::instance().log(::pc::LogLevel::Info, tag, __VA_ARGS__)
#define PC_LOGW(tag, ...) ::pc::Logger::instance().log(::pc::LogLevel::Warn, tag, __VA_ARGS__)
#define PC_LOGE(tag, ...) ::pc::Logger::instance().log(::pc::LogLevel::Error, tag, __VA_ARGS__)

}  // namespace pc
