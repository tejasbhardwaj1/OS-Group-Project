/*
 * test_util.h - tiny assert-style test helpers shared by the unit tests.
 *
 * CHECK(cond)      records a failure (with file:line) but keeps going.
 * CHECK_EQ_INT / CHECK_EQ_STR  print both values on failure.
 * TEST_SUMMARY()   prints the totals and yields the process exit code.
 */
#ifndef TEST_UTIL_H
#define TEST_UTIL_H

#include <stdio.h>
#include <string.h>

static int t_checks, t_failed;

#define CHECK(cond)                                                          \
    do {                                                                     \
        t_checks++;                                                          \
        if (!(cond)) {                                                       \
            t_failed++;                                                      \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
        }                                                                    \
    } while (0)

#define CHECK_EQ_INT(got, want)                                              \
    do {                                                                     \
        long long g_ = (long long)(got), w_ = (long long)(want);             \
        t_checks++;                                                          \
        if (g_ != w_) {                                                      \
            t_failed++;                                                      \
            printf("  FAIL %s:%d: %s == %lld (expected %lld)\n", __FILE__,   \
                   __LINE__, #got, g_, w_);                                  \
        }                                                                    \
    } while (0)

#define CHECK_EQ_STR(got, want)                                              \
    do {                                                                     \
        const char *g_ = (got), *w_ = (want);                                \
        t_checks++;                                                          \
        if (g_ == NULL || strcmp(g_, w_) != 0) {                             \
            t_failed++;                                                      \
            printf("  FAIL %s:%d: %s == \"%s\" (expected \"%s\")\n",         \
                   __FILE__, __LINE__, #got, g_ ? g_ : "(null)", w_);        \
        }                                                                    \
    } while (0)

/* Announce a test case. */
#define TEST(name) printf("- %s\n", name)

/* Print totals; evaluates to the exit code (0 = all passed). */
#define TEST_SUMMARY()                                                       \
    (printf("%s: %d checks, %d failed\n", t_failed ? "FAIL" : "PASS",        \
            t_checks, t_failed),                                             \
     t_failed ? 1 : 0)

#endif /* TEST_UTIL_H */
