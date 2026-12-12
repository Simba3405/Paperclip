// paperclip/src/platform/win/process.cpp
// Child process execution: pipe based runCommand (blocking, timeout), detached
// launches and a long-lived bidirectional ChildProcess used by helper workers.
//
// Console output is frequently NOT UTF-8 (cmd.exe uses the OEM code page), so
// raw bytes are validated as UTF-8 first and otherwise decoded through CP_OEMCP
// / CP_ACP before being exposed as UTF-8.

#include <cstdint>   // process.h uses uint32_t but (as of today) does not include <cstdint>

#include "paperclip/platform/process.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <string>
#include <vector>

#include "paperclip/core/log.h"
#include "paperclip/core/util.h"

namespace pc {
namespace platform {
namespace {

constexpr size_t kReadChunk = 8192;
constexpr size_t kMaxSingleCapture = 4u * 1024 * 1024;   // hard cap before drop

// Strict UTF-8 validation (rejects overlongs/surrogates/out-of-range).
bool validUtf8(const std::string& s) {
    size_t i = 0, n = s.size();
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) {
            i++;
            continue;
        }
        int extra = 0;
        unsigned int cp = 0;
        if ((c & 0xE0) == 0xC0) {
            extra = 1;
            cp = c & 0x1Fu;
        } else if ((c & 0xF0) == 0xE0) {
            extra = 2;
            cp = c & 0x0Fu;
        } else if ((c & 0xF8) == 0xF0) {
            extra = 3;
            cp = c & 0x07u;
        } else {
            return false;
        }
        if (i + (size_t)extra >= n) return false;
        for (int k = 1; k <= extra; k++) {
            unsigned char cc = (unsigned char)s[i + (size_t)k];
            if ((cc & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (cc & 0x3Fu);
        }
        if (extra == 1 && cp < 0x80) return false;
        if (extra == 2 && cp < 0x800) return false;
        if (extra == 3 && cp < 0x10000) return false;
        if (cp > 0x10FFFF) return false;
        if (cp >= 0xD800 && cp <= 0xDFFF) return false;
        i += (size_t)extra + 1;
    }
    return true;
}

std::string cpToUtf8(const std::string& raw, UINT codepage) {
    if (raw.empty()) return std::string();
    int n = MultiByteToWideChar(codepage, 0, raw.c_str(), (int)raw.size(), nullptr, 0);
    if (n <= 0) return std::string();
    std::wstring wide((size_t)n, L'\0');
    MultiByteToWideChar(codepage, 0, raw.c_str(), (int)raw.size(), &wide[0], n);
    return wideToUtf8(wide);
}

// Raw pipe bytes -> UTF-8. Valid UTF-8 is kept untouched, otherwise try the
// Windows console OEM code page (cmd.exe default) and finally the ANSI page.
std::string decodeToUtf8(const std::string& raw) {
    if (raw.empty()) return std::string();
    // `cmd /u` emits UTF-16LE on redirected pipes: detect it by the NUL pattern.
    if (raw.size() >= 4 && (raw.size() % 2) == 0) {
        size_t nul = 0;
        for (size_t i = 1; i < raw.size(); i += 2)
            if (raw[i] == '\0') ++nul;
        if (nul * 5 >= raw.size() / 2 * 3) {  // >=60% of high bytes are NUL
            std::wstring wide(raw.size() / 2, L'\0');
            memcpy(&wide[0], raw.data(), raw.size());
            return wideToUtf8(wide);
        }
    }
    if (validUtf8(raw)) return raw;
    std::string out = cpToUtf8(raw, CP_OEMCP);
    if (!out.empty()) return out;
    out = cpToUtf8(raw, CP_ACP);
    if (!out.empty()) return out;
    return raw;
}

SECURITY_ATTRIBUTES makeInheritableSa() {
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    sa.lpSecurityDescriptor = nullptr;
    return sa;
}

HANDLE openNullInput() {
    SECURITY_ATTRIBUTES sa = makeInheritableSa();
    HANDLE h = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                           OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return nullptr;
    return h;
}

// Non-blocking pipe drain helper. We deliberately poll with PeekNamedPipe
// instead of using reader threads: threads blocked in ReadFile can hang forever
// when a grandchild process inherits the pipe write handle (e.g. `cmd /c ping`),
// which would make a timed-out runCommand wait for the grandchild to exit.
// Polling keeps draining whatever is available, so the child never blocks on a
// full pipe and the timeout stays bounded.
struct PipeDrain {
    HANDLE pipe = nullptr;
    size_t maxBytes = kMaxSingleCapture;
    std::string data;
    bool eof = false;

    // Bound each pass so continuous output can't starve cancellation.
    void pump() {
        if (!pipe || eof) return;
        for (int chunk = 0; chunk < 64; ++chunk) {
            DWORD avail = 0;
            if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &avail, nullptr)) {
                eof = true;
                return;
            }
            if (avail == 0) return;
            char buf[kReadChunk];
            DWORD toRead = avail < (DWORD)sizeof(buf) ? avail : (DWORD)sizeof(buf);
            DWORD got = 0;
            if (!ReadFile(pipe, buf, toRead, &got, nullptr) || got == 0) {
                eof = true;
                return;
            }
            if (data.size() < maxBytes) {
                data.append(buf, std::min<size_t>(maxBytes - data.size(), (size_t)got));
            }
        }
    }
};

std::vector<wchar_t> mutableCommandLine(const std::string& commandLine) {
    std::wstring wide = utf8ToWide(commandLine);
    std::vector<wchar_t> buf(wide.begin(), wide.end());
    buf.push_back(L'\0');
    return buf;
}

// Collects bytes from a stdout/stderr pipe with a hard cap.
void closeHandleIfValid(HANDLE& h) {
    if (h && h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
        h = nullptr;
    }
}

}  // namespace

// ---------------------------------------------------------------------------
static ProcessResult runManaged(std::vector<wchar_t> cmd, int timeoutMs, int maxOutputBytes,
                                const std::function<bool()>& shouldCancel,
                                const wchar_t* executable = nullptr, const wchar_t* workingDir = nullptr,
                                wchar_t* environment = nullptr) {
    ProcessResult result;
    const double t0 = nowMs();
    if (shouldCancel && shouldCancel()) {
        result.cancelled = true;
        return result;
    }

    if (cmd.size() <= 1) {
        result.error = "empty command line";
        return result;
    }

    SECURITY_ATTRIBUTES sa = makeInheritableSa();
    HANDLE outRead = nullptr, outWrite = nullptr, errRead = nullptr, errWrite = nullptr;
    if (!CreatePipe(&outRead, &outWrite, &sa, 0) || !CreatePipe(&errRead, &errWrite, &sa, 0)) {
        closeHandleIfValid(outRead);
        closeHandleIfValid(outWrite);
        closeHandleIfValid(errRead);
        closeHandleIfValid(errWrite);
        result.error = "CreatePipe failed: " + std::to_string((unsigned long)GetLastError());
        return result;
    }
    // Only the child side is inherited.
    SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(errRead, HANDLE_FLAG_INHERIT, 0);

    HANDLE nullIn = openNullInput();
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nullIn ? nullIn : GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = outWrite;
    si.hStdError = errWrite;

    PROCESS_INFORMATION pi{};
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    const auto launchFailed = [&](const char* stage, DWORD error) {
        if (pi.hProcess) {
            TerminateProcess(pi.hProcess, 1);
            closeHandleIfValid(pi.hThread);
            closeHandleIfValid(pi.hProcess);
        }
        closeHandleIfValid(job);
        closeHandleIfValid(outWrite);
        closeHandleIfValid(errWrite);
        closeHandleIfValid(outRead);
        closeHandleIfValid(errRead);
        closeHandleIfValid(nullIn);
        result.error = std::string(stage) + " failed: " + std::to_string(error);
        result.durationMs = nowMs() - t0;
        return result;
    };
    if (!job) return launchFailed("CreateJobObject", GetLastError());
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
        return launchFailed("SetInformationJobObject", GetLastError());
    // Attach before the shell can start any descendants.
    if (!CreateProcessW(executable, cmd.data(), nullptr, nullptr, TRUE,
                        CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED,
                        environment, workingDir, &si, &pi))
        return launchFailed("CreateProcess", GetLastError());
    if (!AssignProcessToJobObject(job, pi.hProcess))
        return launchFailed("AssignProcessToJobObject", GetLastError());
    closeHandleIfValid(outWrite);
    closeHandleIfValid(errWrite);
    closeHandleIfValid(nullIn);
    if (shouldCancel && shouldCancel()) {
        closeHandleIfValid(job);
        closeHandleIfValid(pi.hThread);
        closeHandleIfValid(pi.hProcess);
        closeHandleIfValid(outRead);
        closeHandleIfValid(errRead);
        result.cancelled = true;
        result.durationMs = nowMs() - t0;
        return result;
    }
    if (ResumeThread(pi.hThread) == (DWORD)-1)
        return launchFailed("ResumeThread", GetLastError());
    result.launched = true;

    PipeDrain outDrain;
    outDrain.pipe = outRead;
    outDrain.maxBytes = (size_t)std::max(1024, maxOutputBytes);
    PipeDrain errDrain;
    errDrain.pipe = errRead;
    errDrain.maxBytes = (size_t)std::max(1024, maxOutputBytes);

    const double timeoutDeadline = timeoutMs > 0 ? t0 + (double)timeoutMs : 0.0;
    bool processExited = false;
    DWORD exitCode = 0;
    double drainDeadline = 0;
    for (;;) {
        outDrain.pump();
        errDrain.pump();
        const bool cancelled = job && shouldCancel && shouldCancel();
        if (!processExited && WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0) {
            processExited = true;
            if (!GetExitCodeProcess(pi.hProcess, &exitCode)) exitCode = (DWORD)-1;
            // Allow a short tail of inherited output before ending the job.
            drainDeadline = nowMs() + 250;
        }
        if (job && (cancelled || (!processExited && timeoutMs > 0 && nowMs() >= timeoutDeadline))) {
            result.cancelled = cancelled;
            result.timedOut = !cancelled;
            closeHandleIfValid(job); // KILL_ON_JOB_CLOSE includes descendants.
            WaitForSingleObject(pi.hProcess, 1000);
            processExited = true;
            exitCode = 1;
            drainDeadline = nowMs() + 150;
        }
        if (processExited && outDrain.eof && errDrain.eof) break;
        if (processExited && nowMs() >= drainDeadline) break;
        Sleep(processExited ? 1 : 3);
    }
    result.exitCode = (int)exitCode;
    result.stdoutText = decodeToUtf8(outDrain.data);
    result.stderrText = decodeToUtf8(errDrain.data);
    result.durationMs = nowMs() - t0;

    closeHandleIfValid(job);
    closeHandleIfValid(outRead);
    closeHandleIfValid(errRead);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return result;
}

// ---------------------------------------------------------------------------
ProcessResult runCommand(const std::string& commandLine, int timeoutMs, int maxOutputBytes,
                         const std::function<bool()>& shouldCancel) {
    return runManaged(mutableCommandLine(commandLine), timeoutMs, maxOutputBytes, shouldCancel);
}

ProcessResult runExecutable(const std::wstring& executable, const std::vector<std::wstring>& args,
                            const std::wstring& workingDir, int timeoutMs, int maxOutputBytes,
                            const std::function<bool()>& shouldCancel) {
    ProcessResult failure;
    wchar_t windows[MAX_PATH]{};
    const UINT n = GetSystemWindowsDirectoryW(windows, MAX_PATH);
    if (n == 0 || n >= MAX_PATH || executable.empty() || workingDir.empty()) {
        failure.error = "Invalid executable, working directory or SystemRoot";
        return failure;
    }
    const auto quote = [](const std::wstring& value) {
        std::wstring out(1, L'"');
        size_t slashes = 0;
        for (wchar_t ch : value) {
            if (ch == L'\\') { ++slashes; continue; }
            out.append(slashes * (ch == L'"' ? 2 : 1) + (ch == L'"'), L'\\');
            out += ch;
            slashes = 0;
        }
        out.append(slashes * 2, L'\\');
        out += L'"';
        return out;
    };
    std::wstring line = quote(executable);
    for (const auto& arg : args) { line += L' '; line += quote(arg); }
    if (line.size() >= 32767 || line.find(L'\0') != std::wstring::npos) {
        failure.error = "Invalid executable argument list";
        return failure;
    }
    std::vector<wchar_t> cmd(line.begin(), line.end());
    cmd.push_back(L'\0');
    std::wstring environment = std::wstring(L"SystemRoot=") + windows;
    environment.push_back(L'\0');
    return runManaged(std::move(cmd), timeoutMs, maxOutputBytes, shouldCancel,
                      executable.c_str(), workingDir.c_str(), environment.data());
}

uint32_t launchDetached(const std::string& commandLine, const std::string& workingDir) {
    std::vector<wchar_t> cmd = mutableCommandLine(commandLine);
    if (cmd.size() <= 1) return 0;
    std::wstring wd = utf8ToWide(workingDir);
    const wchar_t* wdPtr = workingDir.empty() ? nullptr : wd.c_str();

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    DWORD flags = DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP;
    BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, flags, nullptr, wdPtr, &si,
                             &pi);
    if (!ok) {
        // Some launch configurations reject DETACHED_PROCESS; retry hidden.
        flags = CREATE_NO_WINDOW;
        ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, flags, nullptr, wdPtr, &si,
                            &pi);
    }
    if (!ok) {
        PC_LOGW("process", "launchDetached failed err=%lu cmd=%s", (unsigned long)GetLastError(),
                commandLine.c_str());
        return 0;
    }
    uint32_t pid = (uint32_t)pi.dwProcessId;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return pid;
}

// ---------------------------------------------------------------------------
struct ChildProcess::Impl {
    HANDLE stdinWrite = nullptr;    // parent -> child stdin
    HANDLE stdoutRead = nullptr;    // child stdout+stderr -> parent
    PROCESS_INFORMATION pi{};
    std::string readBuf;
    bool started = false;
    bool eof = false;

    ~Impl() {
        if (started) {
            DWORD code = 0;
            if (GetExitCodeProcess(pi.hProcess, &code) && code == STILL_ACTIVE) {
                TerminateProcess(pi.hProcess, 1);
                WaitForSingleObject(pi.hProcess, 2000);
            }
        }
        closeHandleIfValid(stdinWrite);
        closeHandleIfValid(stdoutRead);
        if (pi.hThread) CloseHandle(pi.hThread);
        if (pi.hProcess) CloseHandle(pi.hProcess);
    }

    void cleanupIfStarted() { started = false; }

    bool start(const std::string& commandLine, const std::string& workingDir) {
        if (started) return false;
        std::vector<wchar_t> cmd = mutableCommandLine(commandLine);
        if (cmd.size() <= 1) return false;

        SECURITY_ATTRIBUTES sa = makeInheritableSa();
        HANDLE inRead = nullptr, inWrite = nullptr, outRead = nullptr, outWrite = nullptr;
        if (!CreatePipe(&inRead, &inWrite, &sa, 0) || !CreatePipe(&outRead, &outWrite, &sa, 0)) {
            closeHandleIfValid(inRead);
            closeHandleIfValid(inWrite);
            closeHandleIfValid(outRead);
            closeHandleIfValid(outWrite);
            return false;
        }
        SetHandleInformation(inWrite, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0);

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = inRead;
        si.hStdOutput = outWrite;
        si.hStdError = outWrite;   // merged: helper workers report errors on stdout
        std::wstring wd = utf8ToWide(workingDir);
        const wchar_t* wdPtr = workingDir.empty() ? nullptr : wd.c_str();

        PROCESS_INFORMATION pinfo{};
        BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                                 CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, nullptr, wdPtr, &si,
                                 &pinfo);
        closeHandleIfValid(inRead);
        closeHandleIfValid(outWrite);
        if (!ok) {
            closeHandleIfValid(inWrite);
            closeHandleIfValid(outRead);
            return false;
        }
        stdinWrite = inWrite;
        stdoutRead = outRead;
        pi = pinfo;
        started = true;
        eof = false;
        readBuf.clear();
        return true;
    }
};

ChildProcess::ChildProcess() : impl_(new Impl()) {}

ChildProcess::~ChildProcess() = default;

bool ChildProcess::start(const std::string& commandLine, const std::string& workingDir) {
    return impl_ && impl_->start(commandLine, workingDir);
}

bool ChildProcess::running() const {
    if (!impl_ || !impl_->started) return false;
    DWORD code = 0;
    if (!GetExitCodeProcess(impl_->pi.hProcess, &code)) return false;
    return code == STILL_ACTIVE;
}

bool ChildProcess::writeLine(const std::string& line) {
    if (!impl_ || !impl_->stdinWrite) return false;
    std::string data = line;
    data.push_back('\n');
    DWORD written = 0;
    return WriteFile(impl_->stdinWrite, data.data(), (DWORD)data.size(), &written, nullptr) != 0;
}

bool ChildProcess::readLine(std::string& outLine, int timeoutMs) {
    if (!impl_ || !impl_->stdoutRead) return false;
    const double deadline = nowMs() + (timeoutMs > 0 ? (double)timeoutMs : 0.0);

    for (;;) {
        size_t pos = impl_->readBuf.find('\n');
        if (pos != std::string::npos) {
            outLine = impl_->readBuf.substr(0, pos);
            impl_->readBuf.erase(0, pos + 1);
            if (!outLine.empty() && outLine.back() == '\r') outLine.pop_back();
            return true;
        }
        if (impl_->eof) {
            if (!impl_->readBuf.empty()) {
                outLine = impl_->readBuf;
                impl_->readBuf.clear();
                if (!outLine.empty() && outLine.back() == '\r') outLine.pop_back();
                return true;
            }
            return false;
        }

        DWORD waitMs = INFINITE;
        if (timeoutMs > 0) {
            double remain = deadline - nowMs();
            if (remain <= 0) return false;
            waitMs = (DWORD)remain;
        }
        DWORD wr = WaitForSingleObject(impl_->stdoutRead, waitMs);
        if (wr == WAIT_TIMEOUT) return false;
        if (wr != WAIT_OBJECT_0) return false;

        DWORD avail = 0;
        if (!PeekNamedPipe(impl_->stdoutRead, nullptr, 0, nullptr, &avail, nullptr)) {
            impl_->eof = true;   // broken pipe == child side closed
            continue;
        }
        if (avail == 0) {
            // Signaled without data: writer may be closing. Give it a tick; the
            // next loop iteration's PeekNamedPipe turns this into EOF.
            Sleep(1);
            if (timeoutMs > 0 && nowMs() > deadline) return false;
            continue;
        }
        char buf[4096];
        DWORD got = 0;
        if (!ReadFile(impl_->stdoutRead, buf, (DWORD)sizeof(buf), &got, nullptr) || got == 0) {
            impl_->eof = true;
            continue;
        }
        impl_->readBuf.append(buf, got);
        if (impl_->readBuf.size() > 4u * 1024 * 1024) impl_->readBuf.resize(4u * 1024 * 1024);
    }
}

void ChildProcess::terminate() {
    if (!impl_ || !impl_->started) return;
    DWORD code = 0;
    if (GetExitCodeProcess(impl_->pi.hProcess, &code) && code == STILL_ACTIVE) {
        TerminateProcess(impl_->pi.hProcess, 1);
    }
    WaitForSingleObject(impl_->pi.hProcess, 3000);
    impl_->eof = true;
}

int ChildProcess::exitCode() const {
    if (!impl_ || !impl_->started) return -1;
    DWORD code = 0;
    if (!GetExitCodeProcess(impl_->pi.hProcess, &code)) return -1;
    if (code == STILL_ACTIVE) return -1;
    return (int)code;
}

}  // namespace platform
}  // namespace pc
