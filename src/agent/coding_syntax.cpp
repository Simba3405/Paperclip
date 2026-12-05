#include "paperclip/agent/coding_syntax.h"

#include <windows.h>
#include <objbase.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <iterator>

namespace pc {
namespace {

using Status = PythonSyntaxStatus;
using Clock = std::chrono::steady_clock;
constexpr auto kProcessTimeout = std::chrono::seconds(3);
constexpr std::size_t kReplyLimit = 64;

// All arguments are fixed except argv[0] (operator configuration). Source
// goes on stdin, never on the command line. Do not return any source text or
// interpreter error messages to the caller.
constexpr wchar_t kWorkerCommand[] = LR"worker( -I -S -B -Wignore -X utf8 -c "
import sys
if sys.implementation.name != 'cpython' or sys.version_info < (3, 11):
    sys.exit(2)
if not (sys.flags.isolated and sys.flags.ignore_environment and sys.flags.no_site and sys.flags.safe_path):
    sys.exit(2)
import ast
raw = sys.stdin.buffer.read(262145)
if len(raw) > 262144:
    sys.exit(3)
try:
    source = raw.decode('utf-8-sig')
except UnicodeDecodeError:
    reply = b'E\n'
else:
    try:
        ast.parse(source, filename='<syntax-check>', mode='exec')
    except SyntaxError as error:
        reply = ('S %d %d\n' % (max(0, error.lineno or 0), max(0, error.offset or 0))).encode('ascii')
    else:
        reply = b'V\n'
sys.stdout.buffer.write(reply)
")worker";
static_assert(kPythonSyntaxMaxSourceBytes == 262144, "Update the worker input limit too");

struct Handle {
    HANDLE value = nullptr;
    bool valid() const { return value && value != INVALID_HANDLE_VALUE; }
    void close() {
        if (valid()) CloseHandle(value);
        value = nullptr;
    }
    ~Handle() { close(); }
    explicit Handle(HANDLE h = nullptr) : value(h) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
};

struct ProcessAttributes {
    LPPROC_THREAD_ATTRIBUTE_LIST list = nullptr;
    ~ProcessAttributes() {
        if (!list) return;
        DeleteProcThreadAttributeList(list);
        HeapFree(GetProcessHeap(), 0, list);
    }
    bool restrictHandles(HANDLE (&handles)[3]) {
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        if (!size) return false;
        void* memory = HeapAlloc(GetProcessHeap(), 0, size);
        if (!memory) return false;
        auto* attributes = static_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(memory);
        if (!InitializeProcThreadAttributeList(attributes, 1, 0, &size)) {
            HeapFree(GetProcessHeap(), 0, memory);
            return false;
        }
        list = attributes;
        return UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                         handles, sizeof(handles), nullptr, nullptr) != FALSE;
    }
};

bool missingPath(const std::wstring& path) {
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return false;
    const DWORD error = GetLastError();
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

bool plainEntry(const std::wstring& path, bool directory) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
           ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) == directory;
}

bool isDirectInstallation(const std::wstring& exe) {
    const auto slash = exe.find_last_of(L'\\');
    const auto directory = exe.substr(0, slash + 1);
    if (slash != 2) {
        const auto parent = exe.substr(0, exe.find_last_of(L'\\', slash - 1) + 1);
        if (!missingPath(parent + L"pyvenv.cfg")) return false;
    }
    // CPython checks these before executing the worker. In particular,
    // ._pth may replace the isolated import path and re-enable site.
    if (!missingPath(directory + L"pyvenv.cfg") || !missingPath(directory + L"pybuilddir.txt")) {
        return false;
    }
    WIN32_FIND_DATAW item{};
    const HANDLE overrides = FindFirstFileW((directory + L"python*._pth").c_str(), &item);
    if (overrides != INVALID_HANDLE_VALUE) {
        FindClose(overrides);
        return false;
    }
    if (GetLastError() != ERROR_FILE_NOT_FOUND) return false;
    // Require the adjacent library rather than letting CPython search upward.
    return plainEntry(directory + L"Lib", true) && plainEntry(directory + L"Lib\\os.py", false) &&
           plainEntry(directory + L"Lib\\ast.py", false) && plainEntry(directory + L"Lib\\encodings", true) &&
           plainEntry(directory + L"Lib\\encodings\\__init__.py", false);
}

bool usableRuntimePath(const std::wstring& path) {
    // No UNC/device paths, alternate streams, drive-relative paths, or
    // ambiguous components. The caller still has to trust the installation.
    if (path.size() < 4 || path.size() >= MAX_PATH || path[1] != L':' || path[2] != L'\\' ||
        !((path[0] >= L'A' && path[0] <= L'Z') || (path[0] >= L'a' && path[0] <= L'z'))) {
        return false;
    }
    if (GetDriveTypeW(path.substr(0, 3).c_str()) != DRIVE_FIXED) return false;
    for (std::size_t start = 3; start < path.size();) {
        const auto slash = path.find(L'\\', start);
        const auto end = slash == std::wstring::npos ? path.size() : slash;
        if (start == end || path[end - 1] == L'.' || path[end - 1] == L' ') return false;
        for (std::size_t i = start; i < end; ++i) {
            if (path[i] < 32 || std::wstring_view(L"\"<>|:*?/").find(path[i]) != std::wstring_view::npos) {
                return false;
            }
        }
        const bool last = end == path.size();
        if (last && CompareStringOrdinal(path.c_str() + start, -1, L"python.exe", -1, TRUE) != CSTR_EQUAL) {
            return false;
        }
        if (!last && end + 1 == path.size()) return false;
        if (!plainEntry(path.substr(0, end), !last)) return false;
        if (last) return isDirectInstallation(path);
        start = end + 1;
    }
    return false;
}

bool openInputPipe(Handle& writer, Handle& reader, SECURITY_ATTRIBUTES& inheritable) {
    GUID guid{};
    wchar_t suffix[40]{};
    if (FAILED(CoCreateGuid(&guid)) || !StringFromGUID2(guid, suffix, std::size(suffix))) return false;
    const std::wstring name = std::wstring(L"\\\\.\\pipe\\paperclip-python-syntax-") + suffix;
    // Unlike an anonymous pipe, the byte-mode producer can use PIPE_NOWAIT.
    // It won't block if the child stalls before (or during) its stdin read.
    writer.value = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_OUTBOUND | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                    PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_NOWAIT |
                                        PIPE_REJECT_REMOTE_CLIENTS,
                                    1, 4096, 0, 0, nullptr);
    if (!writer.valid()) return false;
    reader.value = CreateFileW(name.c_str(), GENERIC_READ, 0, &inheritable, OPEN_EXISTING,
                               SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    if (!reader.valid()) return false;
    // The client is already connected by CreateFileW. PIPE_NOWAIT also keeps
    // ConnectNamedPipe from blocking in the event of a platform error.
    return ConnectNamedPipe(writer.value, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED;
}

PythonSyntaxResult parseReply(std::string_view reply) {
    if (reply == "V\n") return {Status::Valid};
    if (reply == "E\n") return {Status::InvalidEncoding};
    if (reply.size() < 6 || reply.substr(0, 2) != "S " || reply.back() != '\n') {
        return {Status::RuntimeError};
    }
    int line = 0;
    int column = 0;
    const char* const end = reply.data() + reply.size() - 1;
    const auto first = std::from_chars(reply.data() + 2, end, line);
    if (first.ec != std::errc{} || first.ptr == end || *first.ptr != ' ' || line < 0) {
        return {Status::RuntimeError};
    }
    const auto second = std::from_chars(first.ptr + 1, end, column);
    if (second.ec != std::errc{} || second.ptr != end || column < 0) return {Status::RuntimeError};
    return {Status::InvalidSyntax, line, column};
}

// With one writer and PeekNamedPipe, ReadFile consumes only available bytes.
// Limit how much output we read even if a broken runtime floods the pipe.
bool collectReply(HANDLE output, std::string& reply) {
    DWORD available = 0;
    if (!PeekNamedPipe(output, nullptr, 0, nullptr, &available, nullptr)) {
        return GetLastError() == ERROR_BROKEN_PIPE;
    }
    if (available > kReplyLimit - reply.size()) return false;
    if (!available) return true;
    char data[kReplyLimit];
    DWORD size = 0;
    if (!ReadFile(output, data, available, &size, nullptr)) return false;
    reply.append(data, size);
    return true;
}

}  // namespace

PythonSyntaxResult checkPythonSyntax(std::string_view source, const std::wstring& trustedPythonExe) {
    if (source.size() > kPythonSyntaxMaxSourceBytes) return {Status::InputTooLarge};
    if (!usableRuntimePath(trustedPythonExe)) return {Status::RuntimeUnavailable};

    wchar_t windowsPath[MAX_PATH]{};
    wchar_t systemPath[MAX_PATH]{};
    const UINT windowsLength = GetSystemWindowsDirectoryW(windowsPath, std::size(windowsPath));
    const UINT systemLength = GetSystemDirectoryW(systemPath, std::size(systemPath));
    if (!windowsLength || windowsLength >= std::size(windowsPath) ||
        !systemLength || systemLength >= std::size(systemPath)) return {Status::RuntimeError};
    // Windows expects a double NUL. Do not forward PATH, PYTHON*, or any other
    // parent variables to the parser. Its working directory is not the project.
    std::wstring environment = std::wstring(L"SystemRoot=") + windowsPath;
    environment.push_back(L'\0');

    SECURITY_ATTRIBUTES inheritable{sizeof(inheritable), nullptr, TRUE};
    Handle inputWriter, inputReader;
    if (!openInputPipe(inputWriter, inputReader, inheritable)) return {Status::RuntimeError};
    Handle outputReader, outputWriter;
    if (!CreatePipe(&outputReader.value, &outputWriter.value, &inheritable, 4096) ||
        !SetHandleInformation(outputReader.value, HANDLE_FLAG_INHERIT, 0)) {
        return {Status::RuntimeError};
    }
    Handle nullError(CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 &inheritable, OPEN_EXISTING, 0, nullptr));
    if (!nullError.valid()) return {Status::RuntimeError};
    HANDLE handles[] = {inputReader.value, outputWriter.value, nullError.value};
    ProcessAttributes attributes;
    if (!attributes.restrictHandles(handles)) return {Status::RuntimeError};

    Handle job(CreateJobObjectW(nullptr, nullptr));
    if (!job.valid()) return {Status::RuntimeError};
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE |
                                              JOB_OBJECT_LIMIT_ACTIVE_PROCESS |
                                              JOB_OBJECT_LIMIT_PROCESS_MEMORY;
    limits.BasicLimitInformation.ActiveProcessLimit = 1;
    limits.ProcessMemoryLimit = 192 * 1024 * 1024;
    if (!SetInformationJobObject(job.value, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
        return {Status::RuntimeError};
    }

    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = inputReader.value;
    startup.StartupInfo.hStdOutput = outputWriter.value;
    startup.StartupInfo.hStdError = nullError.value;
    startup.lpAttributeList = attributes.list;
    std::wstring command = L"\"" + trustedPythonExe + L"\"" + kWorkerCommand;
    PROCESS_INFORMATION pi{};
    const auto deadline = Clock::now() + kProcessTimeout;
    if (!CreateProcessW(trustedPythonExe.c_str(), command.data(), nullptr, nullptr, TRUE,
                        CREATE_NO_WINDOW | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT |
                            EXTENDED_STARTUPINFO_PRESENT,
                        environment.data(), systemPath, &startup.StartupInfo, &pi)) {
        return {Status::RuntimeUnavailable};
    }
    Handle process(pi.hProcess), thread(pi.hThread);
    if (!AssignProcessToJobObject(job.value, process.value)) {
        // The process is still suspended and cannot run outside the job.
        TerminateProcess(process.value, 1);
        return {Status::RuntimeError};
    }
    inputReader.close();
    outputWriter.close();
    nullError.close();
    if (ResumeThread(thread.value) == static_cast<DWORD>(-1)) return {Status::RuntimeError};
    thread.close();

    std::string reply;
    while (true) {
        if (Clock::now() >= deadline) return {Status::TimedOut};
        if (!collectReply(outputReader.value, reply)) return {Status::RuntimeError};
        if (inputWriter.valid()) {
            if (source.empty()) {
                inputWriter.close();  // EOF, also for an empty source document.
            } else {
                DWORD written = 0;
                const auto chunk = static_cast<DWORD>(std::min(source.size(), std::size_t{4096}));
                if (!WriteFile(inputWriter.value, source.data(), chunk, &written, nullptr)) {
                    const DWORD error = GetLastError();
                    if (error != ERROR_NO_DATA && error != ERROR_PIPE_BUSY && error != ERROR_BROKEN_PIPE) {
                        return {Status::RuntimeError};
                    }
                } else if (written) {
                    source.remove_prefix(written);
                    continue;
                }
            }
        }
        const DWORD wait = WaitForSingleObject(process.value, 5);
        if (wait == WAIT_TIMEOUT) continue;
        if (wait != WAIT_OBJECT_0) return {Status::RuntimeError};
        break;
    }
    DWORD exitCode = 0;
    if (!GetExitCodeProcess(process.value, &exitCode)) return {Status::RuntimeError};
    if (exitCode == 2) return {Status::RuntimeUnavailable};
    if (exitCode || !source.empty() || !collectReply(outputReader.value, reply)) return {Status::RuntimeError};
    return parseReply(reply);
}

}  // namespace pc
