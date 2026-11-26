// Minimal test helpers: every tests/test_*.cpp is a standalone program (exit code 0 = pass).
#pragma once
#include <cstdio>

namespace qstest {
inline int& failures() {
    static int f = 0;
    return f;
}
}  // namespace qstest

// QS_CHECK(condition, printf-format, args...) - records a failure and keeps going.
#define QS_CHECK(cond, ...)                                                   \
    do {                                                                      \
        if (!(cond)) {                                                        \
            ++qstest::failures();                                             \
            std::printf("FAIL %s:%d: %s -- ", __FILE__, __LINE__, #cond);     \
            std::printf(__VA_ARGS__);                                         \
            std::printf("\n");                                                \
        }                                                                     \
    } while (0)

#define QS_INFO(...)              \
    do {                          \
        std::printf(__VA_ARGS__); \
        std::printf("\n");        \
    } while (0)

inline int qsTestResult() {
    if (qstest::failures()) std::printf("%d FAILURE(S)\n", qstest::failures());
    else std::printf("ALL PASSED\n");
    return qstest::failures() ? 1 : 0;
}
