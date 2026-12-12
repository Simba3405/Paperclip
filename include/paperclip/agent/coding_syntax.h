#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace pc {

inline constexpr std::size_t kPythonSyntaxMaxSourceBytes = 256 * 1024;

enum class PythonSyntaxStatus {
    Valid,
    InvalidSyntax,
    InvalidEncoding,
    InputTooLarge,
    RuntimeUnavailable,
    TimedOut,
    RuntimeError,
};

struct PythonSyntaxResult {
    PythonSyntaxStatus status;
    int line = 0;
    int column = 0;  // SyntaxError coordinates are 1-based; 0 means absent.
};

// Parse UTF-8 source (optional BOM) with Python's standard ast.parse; do not
// execute it or accept a filename. This is not compilation or static analysis.
// trustedPythonExe must be an operator-configured, absolute local path to a
// directly installed CPython 3.11+ python.exe with its adjacent Lib directory.
// The entire installation must be trusted and outside project control. Do not
// source this path from project/model data, PATH, an embedded distribution,
// or a launcher/venv. With no suitable configured runtime this fails closed.
PythonSyntaxResult checkPythonSyntax(std::string_view source,
                                     const std::wstring& trustedPythonExe);

}  // namespace pc
