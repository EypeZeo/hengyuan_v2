// SPDX-License-Identifier: proprietary
// FUZZ_CHECK: a property of a fuzz target. A failure prints where and aborts, which the driver turns into a crash file (and which ctest reports as failed).
#pragma once

#include <cstdio>
#include <cstdlib>

#define FUZZ_CHECK(condition)                                                                       \
    do {                                                                                            \
        if (!(condition)) {                                                                         \
            std::fprintf(stderr, "fuzz property violated: %s (%s:%d)\n", #condition, __FILE__, __LINE__); \
            std::abort();                                                                           \
        }                                                                                           \
    } while (false)
