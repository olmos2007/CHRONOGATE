/* Minimal test harness: no dependencies, works on host and QNX. */
#ifndef CG_TEST_H
#define CG_TEST_H

#include <stdint.h>
#include <stdio.h>

static int cg_test_failures = 0;
static int cg_test_checks = 0;

#define CHECK(cond) do { \
    cg_test_checks++; \
    if (!(cond)) { \
        cg_test_failures++; \
        fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

#define CHECK_EQ_U64(a, b) do { \
    const unsigned long long cg_a_ = (unsigned long long)(a); \
    const unsigned long long cg_b_ = (unsigned long long)(b); \
    cg_test_checks++; \
    if (cg_a_ != cg_b_) { \
        cg_test_failures++; \
        fprintf(stderr, "%s:%d: %s == %s failed: %llu != %llu\n", __FILE__, __LINE__, #a, #b, cg_a_, cg_b_); \
    } \
} while (0)

#define RUN(fn) do { fn(); } while (0)

#define TEST_MAIN_END(name) do { \
    printf("%s: %d checks, %d failures\n", name, cg_test_checks, cg_test_failures); \
    return cg_test_failures == 0 ? 0 : 1; \
} while (0)

#endif /* CG_TEST_H */
