/* Checked time arithmetic (audit P0-01/P0-02): extremes and properties. */
#include "cg_test.h"
#include "cg_time.h"

static uint64_t rng(uint64_t *s)
{
    uint64_t x = *s;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    *s = x;
    return x * UINT64_C(2685821657736338717);
}

static void test_add_sub_mul(void)
{
    uint64_t v = 7;
    CHECK(cg_u64_add(UINT64_MAX - 1u, 1u, &v) == 0); CHECK_EQ_U64(v, UINT64_MAX);
    v = 7;
    CHECK(cg_u64_add(UINT64_MAX, 1u, &v) != 0); CHECK_EQ_U64(v, 7); /* untouched on failure */
    CHECK(cg_u64_sub(5u, 6u, &v) != 0);
    CHECK(cg_u64_sub(6u, 6u, &v) == 0); CHECK_EQ_U64(v, 0);
    CHECK(cg_u64_mul(UINT64_C(1) << 32, UINT64_C(1) << 31, &v) == 0);
    CHECK(cg_u64_mul(UINT64_C(1) << 32, UINT64_C(1) << 32, &v) != 0);
    CHECK(cg_u64_mul(0u, UINT64_MAX, &v) == 0); CHECK_EQ_U64(v, 0);
}

static void test_add_signed_extremes(void)
{
    uint64_t v = 0;
    CHECK(cg_u64_add_signed(10u, INT64_MIN, &v) != 0);
    CHECK(cg_u64_add_signed((uint64_t)INT64_MAX + 1u, INT64_MIN, &v) == 0); CHECK_EQ_U64(v, 0);
    CHECK(cg_u64_add_signed(UINT64_MAX, 1, &v) != 0);
    CHECK(cg_u64_add_signed(UINT64_MAX - (uint64_t)INT64_MAX, INT64_MAX, &v) == 0); CHECK_EQ_U64(v, UINT64_MAX);
    CHECK(cg_u64_add_signed(10u, -10, &v) == 0); CHECK_EQ_U64(v, 0);
    CHECK(cg_u64_add_signed(10u, -11, &v) != 0);
}

static void test_round_up(void)
{
    uint64_t v = 0;
    uint64_t s = 0x1234567u;
    CHECK(cg_u64_round_up(UINT64_MAX, 10u, &v) != 0); /* the audit's reproduction */
    CHECK(cg_u64_round_up(UINT64_MAX - 5u, 10u, &v) == 0); CHECK_EQ_U64(v, UINT64_MAX - 5u);
    CHECK(cg_u64_round_up(0u, 10u, &v) == 0); CHECK_EQ_U64(v, 0);
    CHECK(cg_u64_round_up(1u, 0u, &v) != 0);
    /* properties: r >= t, r % p == 0, r - t < p, monotone in t */
    for (int i = 0; i < 20000; ++i) {
        const uint64_t p = 1u + rng(&s) % UINT64_C(1000000000);
        const uint64_t t1 = rng(&s) % (UINT64_MAX / 2u);
        const uint64_t t2 = t1 + rng(&s) % UINT64_C(5000000000);
        uint64_t r1 = 0, r2 = 0;
        CHECK(cg_u64_round_up(t1, p, &r1) == 0);
        CHECK(cg_u64_round_up(t2, p, &r2) == 0);
        if (r1 < t1 || r1 % p != 0u || r1 - t1 >= p || r2 < r1) { CHECK(0); break; }
    }
}

static void test_scale_and_rebase(void)
{
    uint64_t v = 0;
    CHECK(cg_speed_valid(0.0) && cg_speed_valid(1.0) && cg_speed_valid(CG_SPEED_MAX));
    CHECK(!cg_speed_valid(0.001) && !cg_speed_valid(-1.0) && !cg_speed_valid(1000.0));
    CHECK(cg_scale_offset(1000u, 2.0, &v) == 0); CHECK_EQ_U64(v, 500);
    CHECK(cg_scale_offset(1000u, 0.0, &v) == 0); CHECK_EQ_U64(v, 1000);
    CHECK(cg_scale_offset(UINT64_MAX, 0.5, &v) != 0); /* would exceed 2^64: never converted */
    CHECK(cg_scale_offset(10u, 1e-9, &v) != 0);       /* speed out of range */
    CHECK(cg_rebase_signed(UINT64_C(10000000000), -2000000000, 1.0, &v) == 0); CHECK_EQ_U64(v, 8000000000u);
    CHECK(cg_rebase_signed(UINT64_C(10000000000), -20000000000, 1.0, &v) != 0); /* before the epoch */
    CHECK(cg_rebase_signed(UINT64_C(10000000000), INT64_MAX, 1.0, &v) == 0);
    CHECK(cg_rebase_signed(UINT64_MAX, 1, 1.0, &v) != 0);
    CHECK(cg_rebase_signed(UINT64_C(10000000000), INT64_MIN, 1.0, &v) != 0);
    CHECK(cg_rebase_signed(UINT64_C(10000000000), 3000000000, 2.0, &v) == 0); CHECK_EQ_U64(v, 11500000000u);
}

int main(void)
{
    RUN(test_add_sub_mul);
    RUN(test_add_signed_extremes);
    RUN(test_round_up);
    RUN(test_scale_and_rebase);
    TEST_MAIN_END("test_time");
}
