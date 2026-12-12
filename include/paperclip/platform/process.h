// paperclip/include/paperclip/platform/process.h
// Child process execution used by the `<run>` tool and by the agent container.
#pragma once

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace pc {
namespace platform {

struct ProcessResult {
    bool launched = false;
    int exitCode = -1;
    std::string stdoutText;
    std::string stderrText;
    double durationMs = 0;
    bool timedOut = false;
    bool cancelled = false;
    std::string error;
};

// Run a command in a managed process tree and capture UTF-8 output.
// For intentionally persistent processes, use launchDetached instead.
ProcessResult runCommand(const std::string& commandLine, int timeoutMs = 30000,
                         int maxOutputBytes = 64 * 1024,
                         const std::function<bool()>& shouldCancel = {});

// Run a preselected executable directly, with a fixed working directory and no
// inherited environment other than SystemRoot. This is not a sandbox.
ProcessResult runExecutable(const std::wstring& executable, const std::vector<std::wstring>& args,
                            const std::wstring& workingDir, int timeoutMs, int maxOutputBytes,
                            const std::function<bool()>& shouldCancel = {});

// Launch a detached process (returns pid or 0).
uint32_t launchDetached(const std::string& commandLine, const std::string& workingDir = "");

// A long lived child process with line based stdin/stdout (for helper workers,
// e.g. an OCR/automation broker process).
class ChildProcess {
public:
    ChildProcess();
    ~ChildProcess();
    ChildProcess(const ChildProcess&) = delete;
    ChildProcess& operator=(const ChildProcess&) = delete;

    bool start(const std::string& commandLine, const std::string& workingDir = "");
    bool running() const;
    bool writeLine(const std::string& line);
    bool readLine(std::string& outLine, int timeoutMs);
    void terminate();
    int exitCode() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace platform
}  // namespace pc
