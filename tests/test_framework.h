// paperclip/tests/test_framework.h
// Tiny zero-dependency test harness shared by every test_*.cpp file.
//   PC_TEST(module, name) { ... PC_CHECK(cond); ... }
// Tests self-register and are run by tests/main.cpp (`pc_tests` target).
#pragma once

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace pctest {

struct TestCase {
    const char* module;
    const char* name;
    void (*fn)();
};

std::vector<TestCase>& registry();
int& failureCount();
int& checkCount();

struct Registrar {
    Registrar(const char* module, const char* name, void (*fn)()) {
        registry().push_back({module, name, fn});
    }
};

// Throwing is the simplest way to abort one test without aborting the process.
struct TestFailure {
    std::string message;
};

inline void reportCheck(bool ok, const char* expr, const char* file, int line) {
    checkCount()++;
    if (!ok) {
        failureCount()++;
        char buf[1024];
        snprintf(buf, sizeof(buf), "  CHECK FAILED: %s  (%s:%d)", expr, file, line);
        printf("%s\n", buf);
        throw TestFailure{buf};
    }
}

inline void reportNear(double a, double b, double eps, const char* expr, const char* file, int line) {
    reportCheck((a > b ? a - b : b - a) <= eps, expr, file, line);
}

}  // namespace pctest

#define PC_TEST(module, name)                                                    \
    static void pc_test_##module##_##name();                                     \
    static ::pctest::Registrar pc_registrar_##module##_##name(#module, #name,    \
                                                              pc_test_##module##_##name); \
    static void pc_test_##module##_##name()

#define PC_CHECK(expr) ::pctest::reportCheck((expr) ? true : false, #expr, __FILE__, __LINE__)
// Same as PC_CHECK but reports `msg` as the failing expression, for loops over data where
// the index alone would not say which case broke.
#define PC_CHECK_MSG(expr, msg) \
    ::pctest::reportCheck((expr) ? true : false, (msg).c_str(), __FILE__, __LINE__)
#define PC_CHECK_NEAR(a, b, eps) ::pctest::reportNear((a), (b), (eps), #a " ~= " #b, __FILE__, __LINE__)
#define PC_CHECK_STR_EQ(a, b) \
    ::pctest::reportCheck(std::string(a) == std::string(b), #a " == " #b, __FILE__, __LINE__)
#define PC_CHECK_EQ(a, b) \
    ::pctest::reportCheck(static_cast<long long>(a) == static_cast<long long>(b), #a " == " #b, \
                          __FILE__, __LINE__)
