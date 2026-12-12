// paperclip/src/core/log.cpp
#include "paperclip/core/log.h"

#include <cstdio>
#include <ctime>
#include <cstring>

#include "paperclip/core/util.h"

namespace pc {

Logger& Logger::instance() {
    static Logger inst;
    return inst;
}

void Logger::initialize(const std::string& dir, LogLevel minLevel) {
    std::lock_guard<std::mutex> lk(mutex_);
    dir_ = dir;
    minLevel_ = minLevel;
    ring_.clear();
    fileDay_ = -1;
    if (!dir_.empty()) ensureDir(dir_);
    if (file_ == nullptr) rotateIfNeeded();
}

void Logger::shutdown() {
    std::lock_guard<std::mutex> lk(mutex_);
    if (file_) {
        fclose((FILE*)file_);
        file_ = nullptr;
    }
    ring_.clear();
}

void Logger::rotateIfNeeded() {
    time_t now = time(nullptr);
    struct tm lt;
    localtime_s(&lt, &now);
    if (file_ != nullptr && fileDay_ == lt.tm_yday) return;
    if (file_ != nullptr) {
        fclose((FILE*)file_);
        file_ = nullptr;
    }
    char name[64];
    snprintf(name, sizeof(name), "%04d%02d%02d.log", lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday);
    currentFile_ = dir_.empty() ? std::string(name) : dir_ + "/" + name;
    file_ = (void*)fopen(currentFile_.c_str(), "ab");
    fileDay_ = lt.tm_yday;
}

void Logger::writeRaw(const LogRecord& rec) {
    static const char* kLevels[] = {"TRACE", "DEBUG", "INFO", "WARN", "ERROR"};
    int li = (int)rec.level;
    if (li < 0) li = 0;
    if (li > 4) li = 4;
    char line[4096];
    snprintf(line, sizeof(line), "[%s] %-5s %-8s %s\n", rec.timestampMs > 0 ? "" : "", kLevels[li],
             rec.tag.c_str(), rec.text.c_str());
    if (file_ != nullptr) {
        fputs(line, (FILE*)file_);
        fflush((FILE*)file_);
        fileBytes_ += strlen(line);
    }
    if (console_) {
        static const char* kColors[] = {"\x1b[90m", "\x1b[36m", "\x1b[37m", "\x1b[33m", "\x1b[31m"};
        fprintf(stdout, "%s%s\x1b[0m", kColors[li], line);
        fflush(stdout);
    }
}

void Logger::log(LogLevel level, const char* tag, const char* fmt, ...) {
    if ((int)level < (int)minLevel_) return;
    char buf[4096];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);

    LogRecord rec;
    rec.timestampMs = wallClockMs();
    rec.level = level;
    rec.tag = tag ? tag : "core";
    rec.text = buf;

    std::lock_guard<std::mutex> lk(mutex_);
    writeRaw(rec);
    ring_.push_back(rec);
    while (ring_.size() > 2000) ring_.pop_front();
}

std::vector<LogRecord> Logger::recent(size_t maxCount) const {
    std::lock_guard<std::mutex> lk(mutex_);
    size_t n = std::min(maxCount, ring_.size());
    std::vector<LogRecord> out(n);
    size_t start = ring_.size() - n;
    for (size_t i = 0; i < n; i++) out[i] = ring_[start + i];
    return out;
}

void Logger::clearRecent() {
    std::lock_guard<std::mutex> lk(mutex_);
    ring_.clear();
}

}  // namespace pc
