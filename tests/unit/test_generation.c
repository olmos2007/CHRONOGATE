/* V3.3 stage F2: opaque boot UUIDs -> monotonic generation numbers, end to end through the core's
 * generation contract (a STALE UUID is refused as STALE_EPOCH, a NEW one is a restart). */
#include <string.h>

#include "cg_generation.h"
#include "cg_sequence.h"
#include "cg_test.h"

static void uuid_of(uint32_t k, uint8_t u[16])
{
    memset(u, 0, 16);
    u[0] = 0x5a;
    u[12] = (uint8_t)(k >> 24); u[13] = (uint8_t)(k >> 16); u[14] = (uint8_t)(k >> 8); u[15] = (uint8_t)k;
}

static void test_mapping(void)
{
    cg_generation_map_t m;
    uint8_t a[16], b[16], c[16], nil[16];
    uint64_t g = 0;
    cg_generation_init(&m);
    uuid_of(1, a); uuid_of(2, b); uuid_of(3, c);
    memset(nil, 0, sizeof(nil));
    CHECK(cg_generation_map(&m, nil, &g) == CG_GEN_INVALID);
    CHECK(cg_generation_map(&m, a, &g) == CG_GEN_FIRST); CHECK_EQ_U64(g, 1);
    CHECK(cg_generation_map(&m, a, &g) == CG_GEN_SAME);  CHECK_EQ_U64(g, 1);
    CHECK(cg_generation_map(&m, b, &g) == CG_GEN_NEW);   CHECK_EQ_U64(g, 2);
    CHECK(cg_generation_map(&m, a, &g) == CG_GEN_STALE); CHECK_EQ_U64(g, 1);   /* rollback to an old boot */
    CHECK(cg_generation_map(&m, b, &g) == CG_GEN_SAME);  CHECK_EQ_U64(g, 2);
    CHECK(cg_generation_map(&m, c, &g) == CG_GEN_NEW);   CHECK_EQ_U64(g, 3);
    CHECK_EQ_U64(m.stale, 1);
}

static void test_bounded_history(void)
{
    cg_generation_map_t m;
    uint8_t u[16];
    uint64_t g = 0;
    cg_generation_init(&m);
    for (uint32_t k = 1; k <= CG_GEN_HISTORY; ++k) {
        uuid_of(k, u);
        CHECK(cg_generation_map(&m, u, &g) == (k == 1 ? CG_GEN_FIRST : CG_GEN_NEW));
    }
    uuid_of(CG_GEN_HISTORY + 1u, u);
    CHECK(cg_generation_map(&m, u, &g) == CG_GEN_NEW);       /* evicts generation 1 */
    uuid_of(2, u);
    CHECK(cg_generation_map(&m, u, &g) == CG_GEN_STALE);     /* still remembered */
    uuid_of(1, u);                                           /* forgotten: cannot be told from new */
    CHECK(cg_generation_map(&m, u, &g) == CG_GEN_NEW_UNVERIFIED);
    CHECK_EQ_U64(g, CG_GEN_HISTORY + 2u);
    CHECK_EQ_U64(m.unverified, 1);
}

static void test_parse(void)
{
    uint8_t u[16];
    CHECK(cg_uuid_parse("123e4567-e89b-12d3-A456-426614174000", u) == 0);
    CHECK(u[0] == 0x12 && u[15] == 0x00 && u[8] == 0xa4);
    CHECK(cg_uuid_parse("123e4567e89b-12d3-a456-426614174000-", u) == -1);
    CHECK(cg_uuid_parse("123e4567-e89b-12d3-a456-42661417400g", u) == -1);
    CHECK(cg_uuid_parse("123e4567-e89b-12d3-a456-42661417400", u) == -1);
}

/* Through the core's sequence tracker: the adapter's numbers obey the generation contract. */
static void test_through_sequence_contract(void)
{
    cg_generation_map_t m;
    cg_seq_tracker_t t;
    uint8_t a[16], b[16];
    uint64_t g = 0;
    cg_generation_init(&m);
    CHECK(cg_seq_tracker_init(&t, 32, 8) == 0);
    uuid_of(10, a); uuid_of(20, b);
    cg_generation_map(&m, a, &g);
    CHECK(cg_seq_tracker_update(&t, g, 5).outcome == CG_SEQT_FIRST);
    cg_generation_map(&m, b, &g);
    CHECK(cg_seq_tracker_update(&t, g, 0).outcome == CG_SEQT_RESTART);
    CHECK(cg_generation_map(&m, a, &g) == CG_GEN_STALE);
    CHECK(cg_seq_tracker_update(&t, g, 6).outcome == CG_SEQT_STALE_EPOCH);
}

int main(void)
{
    RUN(test_mapping);
    RUN(test_bounded_history);
    RUN(test_parse);
    RUN(test_through_sequence_contract);
    TEST_MAIN_END("test_generation");
}
