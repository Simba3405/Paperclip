// paperclip/tests/main.cpp - test runner for pc_tests
#include "test_framework.h"

#include <cstdio>
#include <cstring>
#include <string>

namespace pctest {
// Definitions for the harness state declared in test_framework.h.
std::vector<TestCase>& registry() {
    static std::vector<TestCase> instances;
    return instances;
}
int& failureCount() {
    static int count = 0;
    return count;
}
int& checkCount() {
    static int count = 0;
    return count;
}
}  // namespace pctest

int main(int argc, char** argv) {
    using namespace pctest;
    const char* filter = nullptr;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--filter") && i + 1 < argc) filter = argv[++i];
    }
    auto& tests = registry();
    int run = 0, failed = 0;
    printf("=== paperclip tests (%zu cases) ===\n", tests.size());
    for (auto& tc : tests) {
        std::string full = std::string(tc.module) + "." + tc.name;
        if (filter && full.find(filter) == std::string::npos) continue;
        int before = failureCount();
        int checksBefore = checkCount();
        printf("[ RUN  ] %s\n", full.c_str());
        try {
            tc.fn();
            if (failureCount() == before)
                printf("[  OK  ] %s (%d checks)\n", full.c_str(), checkCount() - checksBefore);
            else
                printf("[ FAIL ] %s\n", full.c_str());
        } catch (const TestFailure& f) {
            printf("[ FAIL ] %s: %s\n", full.c_str(), f.message.c_str());
        } catch (const std::exception& e) {
            failureCount()++;
            printf("[ FAIL ] %s: exception: %s\n", full.c_str(), e.what());
        } catch (...) {
            failureCount()++;
            printf("[ FAIL ] %s: unknown exception\n", full.c_str());
        }
        run++;
        if (failureCount() > before) failed++;
    }
    printf("=== %d run, %d failed, %d checks ===\n", run, failed, checkCount());
    return failed == 0 ? 0 : 1;
}
