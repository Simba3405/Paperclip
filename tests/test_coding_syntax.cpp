#include "test_framework.h"

#include "paperclip/agent/coding_syntax.h"

#include <windows.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>

namespace {

using pc::checkPythonSyntax;
using Status = pc::PythonSyntaxStatus;
namespace fs = std::filesystem;

std::wstring environmentValue(const wchar_t* key) {
    const DWORD size = GetEnvironmentVariableW(key, nullptr, 0);
    if (!size) return {};
    std::wstring value(size, L'\0');
    const DWORD written = GetEnvironmentVariableW(key, value.data(), size);
    if (!written || written >= size) return {};
    value.resize(written);
    return value;
}

// The default suite does not discover or otherwise depend on Python. Set this
// test-only variable to the absolute path of a trusted CPython installation to
// exercise the real subprocess.
std::wstring testRuntime() {
    auto path = environmentValue(L"PAPERCLIP_TEST_PYTHON_EXE");
    if (path.empty()) std::puts("  Subprocess checks skipped: PAPERCLIP_TEST_PYTHON_EXE is not set.");
    return path;
}

struct TestDirectory {
    fs::path root;
    fs::path previous;

    TestDirectory() : root(fs::temp_directory_path() /
                           (L"paperclip_python_syntax_" + std::to_wstring(GetCurrentProcessId()) +
                            L"_" + std::to_wstring(GetTickCount64()))),
                      previous(fs::current_path()) {
        if (!fs::create_directory(root)) throw pctest::TestFailure{"Cannot create isolated test directory"};
    }
    ~TestDirectory() {
        std::error_code ignored;
        fs::current_path(previous, ignored);
        fs::remove_all(root, ignored);
    }
};

struct ScopedVariable {
    const wchar_t* key;
    std::wstring previous;

    ScopedVariable(const wchar_t* key, const wchar_t* value)
        : key(key), previous(environmentValue(key)) {
        PC_CHECK(SetEnvironmentVariableW(key, value));
    }
    ~ScopedVariable() { SetEnvironmentVariableW(key, previous.empty() ? nullptr : previous.c_str()); }
};

}  // namespace

PC_TEST(coding_syntax, bounds_and_runtime_selection) {
    PC_CHECK_EQ(checkPythonSyntax("pass", L"").status, Status::RuntimeUnavailable);
    PC_CHECK_EQ(checkPythonSyntax("pass", L"python.exe").status, Status::RuntimeUnavailable);
    PC_CHECK_EQ(checkPythonSyntax("pass", L"C:python.exe").status, Status::RuntimeUnavailable);
    PC_CHECK_EQ(checkPythonSyntax("pass", L"\\\\localhost\\c$\\python.exe").status, Status::RuntimeUnavailable);
    PC_CHECK_EQ(checkPythonSyntax("pass", L"C:\\Windows\\..\\python.exe").status, Status::RuntimeUnavailable);
    const std::string huge(pc::kPythonSyntaxMaxSourceBytes + 1, 'x');
    PC_CHECK_EQ(checkPythonSyntax(huge, L"").status, Status::InputTooLarge);
}

PC_TEST(coding_syntax, parses_without_execution) {
    const auto runtime = testRuntime();
    if (runtime.empty()) return;
    PC_CHECK_EQ(checkPythonSyntax("", runtime).status, Status::Valid);
    PC_CHECK_EQ(checkPythonSyntax("raise RuntimeError('must never run')\n", runtime).status, Status::Valid);
    PC_CHECK_EQ(checkPythonSyntax("import nonexistent_paperclip_syntax_test_module\n", runtime).status,
                Status::Valid);
    const auto invalid = checkPythonSyntax("a = 1\r\n  b = 2\r\n", runtime);
    PC_CHECK_EQ(invalid.status, Status::InvalidSyntax);
    PC_CHECK_EQ(invalid.line, 2);
    PC_CHECK(invalid.column > 0);
    PC_CHECK_EQ(checkPythonSyntax("\xEF\xBB\xBF" u8"gr\u00F6\u00DFe = 1\n", runtime).status, Status::Valid);
    PC_CHECK_EQ(checkPythonSyntax("# coding: latin-1\nvalue = '\xE9'\n", runtime).status,
                Status::InvalidEncoding);
    PC_CHECK_EQ(checkPythonSyntax(std::string_view("a\0b", 3), runtime).status, Status::InvalidSyntax);
    std::string maxSource(pc::kPythonSyntaxMaxSourceBytes, 'x');
    maxSource[0] = '#';
    maxSource.replace(maxSource.size() - 5, 5, "\na=F\n");
    PC_CHECK_EQ(checkPythonSyntax(maxSource, runtime).status, Status::Valid);
    maxSource[maxSource.size() - 2] = ')';
    PC_CHECK_EQ(checkPythonSyntax(maxSource, runtime).status, Status::InvalidSyntax);
}

PC_TEST(coding_syntax, ignores_project_and_python_environment) {
    const auto runtime = testRuntime();
    if (runtime.empty()) return;
    TestDirectory dir;
    for (const auto* name : {L"ast.py", L"sitecustomize.py", L"usercustomize.py"}) {
        std::ofstream poison(dir.root / name);
        poison << "raise RuntimeError('must not be imported')\n";
        PC_CHECK(poison.good());
    }
    fs::current_path(dir.root);
    ScopedVariable pythonPath(L"PYTHONPATH", dir.root.c_str());
    ScopedVariable pythonHome(L"PYTHONHOME", dir.root.c_str());
    ScopedVariable pythonStartup(L"PYTHONSTARTUP", (dir.root / L"ast.py").c_str());
    PC_CHECK_EQ(checkPythonSyntax("import ast\n", runtime).status, Status::Valid);
}
