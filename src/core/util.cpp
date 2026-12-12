// paperclip/src/core/util.cpp
#include "paperclip/core/util.h"

#include <windows.h>
#include <cstdio>
#include <cstring>
#include <chrono>
#include <ctime>
#include <map>
#include <string>
#include <vector>

namespace pc {

// ------------------------------ string ------------------------------
std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    size_t b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}

std::string toLower(std::string s) {
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

std::string toUpper(std::string s) {
    for (auto& c : s) c = (char)toupper((unsigned char)c);
    return s;
}

bool startsWith(const std::string& s, const std::string& prefix) {
    return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

bool endsWith(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool containsIgnoreCase(const std::string& haystack, const std::string& needle) {
    if (needle.empty()) return true;
    return toLower(haystack).find(toLower(needle)) != std::string::npos;
}

std::vector<std::string> split(const std::string& s, char delim) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == delim) { out.push_back(cur); cur.clear(); }
        else cur.push_back(c);
    }
    out.push_back(cur);
    return out;
}

std::string join(const std::vector<std::string>& parts, const std::string& sep) {
    std::string out;
    for (size_t i = 0; i < parts.size(); i++) {
        if (i) out += sep;
        out += parts[i];
    }
    return out;
}

std::string replaceAll(std::string s, const std::string& from, const std::string& to) {
    if (from.empty()) return s;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
    return s;
}

std::string formatBytes(uint64_t bytes) {
    const char* units[] = {"B", "KB", "MB", "GB"};
    double v = (double)bytes;
    int u = 0;
    while (v >= 1024.0 && u < 3) { v /= 1024.0; u++; }
    char buf[64];
    snprintf(buf, sizeof(buf), "%.1f%s", v, units[u]);
    return buf;
}

double nowMs() {
    using namespace std::chrono;
    static const auto start = steady_clock::now();
    return duration<double, std::milli>(steady_clock::now() - start).count();
}

double wallClockMs() {
    using namespace std::chrono;
    return duration<double, std::milli>(system_clock::now().time_since_epoch()).count();
}

std::string nowString() {
    time_t t = time(nullptr);
    struct tm lt;
    localtime_s(&lt, &t);
    char buf[64];
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &lt);
    return buf;
}

std::string toHex(const uint8_t* data, size_t len) {
    static const char* hex = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; i++) {
        out.push_back(hex[(data[i] >> 4) & 0xF]);
        out.push_back(hex[data[i] & 0xF]);
    }
    return out;
}

// ------------------------------ utf8 <-> wide ------------------------------
std::wstring utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), (int)utf8.size(), nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), (int)utf8.size(), &w[0], n);
    return w;
}

std::string wideToUtf8(const std::wstring& wide) {
    if (wide.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), (int)wide.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), (int)wide.size(), &s[0], n, nullptr, nullptr);
    return s;
}

std::string utf8Truncate(const std::string& s, size_t maxBytes) {
    if (s.size() <= maxBytes) return s;
    size_t cut = maxBytes;
    while (cut > 0 && (s[cut] & 0xC0) == 0x80) cut--;
    return s.substr(0, cut) + "...";
}

size_t utf8Length(const std::string& s) {
    size_t n = 0;
    for (unsigned char c : s)
        if ((c & 0xC0) != 0x80) n++;
    return n;
}

std::string normalizeForMatch(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        unsigned char c = (unsigned char)s[i];
        if (c >= 0xEF && c < 0xF0 && i + 2 < s.size()) {
            // Full-width forms in U+FF01..U+FF5E map to ASCII.
            unsigned int cp = ((c & 0x0F) << 12) | (((unsigned char)s[i + 1] & 0x3F) << 6) |
                              ((unsigned char)s[i + 2] & 0x3F);
            if (cp >= 0xFF01 && cp <= 0xFF5E) out.push_back((char)tolower((int)(cp - 0xFEE0)));
            else if (cp == 0x3000) out.push_back(' ');
            else out.append(s, i, 3);
            i += 3;
            continue;
        }
        if (c < 0x80) {
            if (c == '\n' || c == '\r' || c == '\t') out.push_back(' ');
            else out.push_back((char)tolower(c));
            i++;
            continue;
        }
        out.push_back((char)c);
        i++;
    }
    // Collapse whitespace.
    std::string compact;
    bool lastSpace = false;
    for (char ch : out) {
        if (ch == ' ') {
            if (!lastSpace) compact.push_back(ch);
            lastSpace = true;
        } else {
            compact.push_back(ch);
            lastSpace = false;
        }
    }
    // OCR engines often insert a space between CJK glyphs ("设 置" vs "设置").
    // Drop spaces that sit between two multi-byte (CJK) characters so the text
    // comparison is glyph-level rather than whitespace-level.
    std::string final;
    final.reserve(compact.size());
    for (size_t i = 0; i < compact.size(); i++) {
        if (compact[i] == ' ') {
            const bool prevCjk = !final.empty() && ((unsigned char)final.back() & 0x80) != 0;
            const bool nextCjk = i + 1 < compact.size() && ((unsigned char)compact[i + 1] & 0x80) != 0;
            if (prevCjk && nextCjk) continue;
        }
        final.push_back(compact[i]);
    }
    return trim(final);
}

// ------------------------------ filesystem ------------------------------
bool fileExists(const std::string& path) {
    DWORD attr = GetFileAttributesW(utf8ToWide(path).c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

bool dirExists(const std::string& path) {
    DWORD attr = GetFileAttributesW(utf8ToWide(path).c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
}

bool ensureDir(const std::string& path) {
    if (path.empty()) return false;
    if (dirExists(path)) return true;
    std::wstring w = utf8ToWide(path);
    // Recursively create parents.
    for (size_t i = 1; i <= w.size(); i++) {
        if (i == w.size() || w[i] == L'/' || w[i] == L'\\') {
            std::wstring sub = w.substr(0, i);
            if (sub.empty()) continue;
            CreateDirectoryW(sub.c_str(), nullptr);
        }
    }
    return dirExists(path);
}

bool ensureParentDir(const std::string& filePath) {
    size_t pos = filePath.find_last_of("/\\");
    if (pos == std::string::npos) return true;
    return ensureDir(filePath.substr(0, pos));
}

std::string readTextFile(const std::string& path) {
    FILE* f = _wfopen(utf8ToWide(path).c_str(), L"rb");
    if (!f) return std::string();
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    std::string out;
    if (size > 0) {
        out.resize((size_t)size);
        size_t rd = fread(&out[0], 1, (size_t)size, f);
        out.resize(rd);
    }
    fclose(f);
    return out;
}

std::vector<uint8_t> readBinaryFile(const std::string& path) {
    std::string s = readTextFile(path);
    return std::vector<uint8_t>(s.begin(), s.end());
}

bool writeTextFile(const std::string& path, const std::string& data) {
    ensureParentDir(path);
    FILE* f = _wfopen(utf8ToWide(path).c_str(), L"wb");
    if (!f) return false;
    bool ok = data.empty() || fwrite(data.data(), 1, data.size(), f) == data.size();
    fclose(f);
    return ok;
}

bool writeBinaryFile(const std::string& path, const std::vector<uint8_t>& data) {
    return writeTextFile(path, std::string(data.begin(), data.end()));
}

bool appendTextFile(const std::string& path, const std::string& data) {
    ensureParentDir(path);
    FILE* f = _wfopen(utf8ToWide(path).c_str(), L"ab");
    if (!f) return false;
    bool ok = data.empty() || fwrite(data.data(), 1, data.size(), f) == data.size();
    fclose(f);
    return ok;
}

std::string moduleDir() {
    static std::string cached;
    if (!cached.empty()) return cached;
    wchar_t buf[MAX_PATH * 2] = {0};
    DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof(buf) / sizeof(wchar_t)));
    std::wstring w(buf, n);
    size_t pos = w.find_last_of(L"/\\");
    if (pos != std::wstring::npos) w = w.substr(0, pos + 1);
    cached = wideToUtf8(w);
    return cached;
}

std::string resolveAppPath(const std::string& relative) {
    if (relative.empty()) return relative;
    bool absolute = (relative.size() > 1 && relative[1] == ':') || relative[0] == '/' || relative[0] == '\\';
    if (absolute) return relative;
    return moduleDir() + relative;
}

std::string fileName(const std::string& path) {
    size_t pos = path.find_last_of("/\\");
    return pos == std::string::npos ? path : path.substr(pos + 1);
}

std::string fileStem(const std::string& path) {
    std::string name = fileName(path);
    size_t pos = name.find_last_of('.');
    return pos == std::string::npos ? name : name.substr(0, pos);
}

std::string fileExt(const std::string& path) {
    std::string name = fileName(path);
    size_t pos = name.find_last_of('.');
    if (pos == std::string::npos) return std::string();
    return toLower(name.substr(pos + 1));
}

void deleteIfExists(const std::string& path) {
    DeleteFileW(utf8ToWide(path).c_str());
}

std::vector<std::string> listFiles(const std::string& dir, const std::string& extFilter) {
    std::vector<std::string> out;
    std::wstring pattern = utf8ToWide(dir) + L"\\*";
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::string name = wideToUtf8(fd.cFileName);
        if (extFilter.empty() || fileExt(name) == extFilter) out.push_back(name);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return out;
}

// ------------------------------ hash ------------------------------
uint64_t hashBytes(const void* data, size_t len) {
    const uint8_t* p = (const uint8_t*)data;
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

uint64_t hashString(const std::string& s) { return hashBytes(s.data(), s.size()); }

// ------------------------------ misc ------------------------------
void sleepMs(int ms) {
    if (ms > 0) Sleep((DWORD)ms);
}

std::string getEnv(const std::string& name, const std::string& fallback) {
    std::wstring wname = utf8ToWide(name);
    DWORD n = GetEnvironmentVariableW(wname.c_str(), nullptr, 0);
    if (n == 0) return fallback;
    std::wstring buf(n, L'\0');
    GetEnvironmentVariableW(wname.c_str(), &buf[0], n);
    if (!buf.empty() && buf.back() == L'\0') buf.pop_back();
    return wideToUtf8(buf);
}

void setEnv(const std::string& name, const std::string& value) {
    SetEnvironmentVariableW(utf8ToWide(name).c_str(), utf8ToWide(value).c_str());
}

std::string colorize(const std::string& text, const char* ansiCode) {
    return std::string(ansiCode) + text + "\x1b[0m";
}

}  // namespace pc
