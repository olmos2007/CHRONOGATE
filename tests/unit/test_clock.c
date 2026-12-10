#include "cg_clock.h"
#include "cg_test.h"

static void test_monotonic_and_unknown(void)
{
    cg_clock_domain_t mono = { 1, CG_CLOCK_MONOTONIC, 1, 1, 0, 100, 0 };
    cg_clock_domain_t unk = { 3, CG_CLOCK_UNKNOWN, 1, 1, 0, 0, 0 };
    uint64_t ns = 0;
    uint32_t unc = 0;
    CHECK(cg_clock_map(&mono, 123456789u, 50, 0, &ns, &unc) == CG_MAP_OK);
    CHECK_EQ_U64(ns, 123456789u);
    CHECK_EQ_U64(unc, 150);
    CHECK(cg_clock_map(&unk, 5, 0, 0, &ns, &unc) == CG_MAP_UNKNOWN_DOMAIN);
    CHECK(cg_clock_map(NULL, 5, 0, 0, &ns, &unc) == CG_MAP_UNKNOWN_DOMAIN);
}

static void test_linear(void)
{
    /* microsecond ticks with +2 ms offset */
    cg_clock_domain_t us = { 2, CG_CLOCK_LINEAR, 1000, 1, 2000000, 500, 1 };
    /* 32768 Hz crystal: ns = ticks * 1e9 / 32768 */
    cg_clock_domain_t xtal = { 4, CG_CLOCK_LINEAR, 1000000000u, 32768u, -1000, 0, 1 };
    uint64_t ns = 0, raw = 0;
    uint32_t unc = 0;
    CHECK(cg_clock_map(&us, 1000, 0, 0, &ns, &unc) == CG_MAP_OK);
    CHECK_EQ_U64(ns, 1000u * 1000u + 2000000u);
    CHECK(cg_clock_map(&xtal, 32768u * 3u, 0, 0, &ns, &unc) == CG_MAP_OK);
    CHECK_EQ_U64(ns, 3000000000u - 1000u);
    /* round trip through the inverse used by the replay client */
    CHECK(cg_clock_raw_from_common(&us, 5000000u, &raw) == 0);
    CHECK_EQ_U64(raw, 3000u);
    /* uncertainty limit */
    CHECK(cg_clock_map(&us, 1000, 600, 1000, &ns, &unc) == CG_MAP_UNCERTAIN);
    CHECK_EQ_U64(unc, 1100);
    CHECK(cg_clock_map(&us, 1000, 400, 1000, &ns, &unc) == CG_MAP_OK);
    /* negative offset below zero */
    xtal.offset_ns = -5000000000;
    CHECK(cg_clock_map(&xtal, 1, 0, 0, &ns, &unc) == CG_MAP_OVERFLOW);
    /* overflow */
    CHECK(cg_clock_map(&us, UINT64_MAX / 10u, 0, 0, &ns, &unc) == CG_MAP_OVERFLOW);
    /* no overflow for large ticks with small scale thanks to q/r split */
    CHECK(cg_mul_div_u64(UINT64_MAX - 1u, 1, 2, &ns) == 0);
    CHECK_EQ_U64(ns, (UINT64_MAX - 1u) / 2u);
}

int main(void)
{
    RUN(test_monotonic_and_unknown);
    RUN(test_linear);
    TEST_MAIN_END("test_clock");
}
