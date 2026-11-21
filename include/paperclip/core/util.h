// paperclip/include/paperclip/core/util.h
// Small, dependency-free helpers: utf8/utf16, filesystem, strings, time, hash.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace pc {

// ---------- string ----------
std::string trim(const std::string& s);
std::string toLower(std::string s);
std::string toUpper(std::string s);
bool startsWith(const std::string& s, const std::string& prefix);
bool endsWith(const std::string& s, const std::string& suffix);
bool containsIgnoreCase(const std::string& haystack, const std::string& needle);
std::vector<std::string> split(const std::string& s, char delim);
std::string join(const std::vector<std::string>& parts, const std::string& sep);
std::string replaceAll(std::string s, const std::string& from, const std::string& to);
std::string formatBytes(uint64_t bytes);
double nowMs();                       // monotonic milliseconds
double wallClockMs();                 // epoch milliseconds
std::string nowString();              // "2026-11-15 14:03:22"
std::string toHex(const uint8_t* data, size_t len);

// UTF-8 <-> UTF-16 (Windows wide strings)
std::wstring utf8ToWide(const std::string& utf8);
std::string wideToUtf8(const std::wstring& wide);
// Truncate utf8 safely at a codepoint boundary.
std::string utf8Truncate(const std::string& s, size_t maxBytes);
size_t utf8Length(const std::string& s);

// Normalize full-width punctuation/spaces to ASCII for fuzzy matching.
std::string normalizeForMatch(const std::string& s);

// ---------- filesystem ----------
bool fileExists(const std::string& path);
bool dirExists(const std::string& path);
bool ensureDir(const std::string& path);                     // recursive
bool ensureParentDir(const std::string& filePath);
std::string readTextFile(const std::string& path);           // "" when missing
std::vector<uint8_t> readBinaryFile(const std::string& path);
bool writeTextFile(const std::string& path, const std::string& data);
bool writeBinaryFile(const std::string& path, const std::vector<uint8_t>& data);
bool appendTextFile(const std::string& path, const std::string& data);
std::string moduleDir();                                     // exe directory, trailing '\'
std::string resolveAppPath(const std::string& relative);      // relative to moduleDir, unless already absolute
std::string fileName(const std::string& path);
std::string fileStem(const std::string& path);
std::string fileExt(const std::string& path);                 // lowercase, no dot
void deleteIfExists(const std::string& path);
std::vector<std::string> listFiles(const std::string& dir, const std::string& extFilter = "");

// ---------- hash ----------
uint64_t hashBytes(const void* data, size_t len);            // FNV-1a 64
uint64_t hashString(const std::string& s);

// ---------- misc ----------
void sleepMs(int ms);
std::string getEnv(const std::string& name, const std::string& fallback = "");
void setEnv(const std::string& name, const std::string& value);
// ANSI color helpers for CLI output (disabled on non-console).
std::string colorize(const std::string& text, const char* ansiCode);

}  // namespace pc
