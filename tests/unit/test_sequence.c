#include "cg_sequence.h"
#include "cg_test.h"

static void test_spec_matrix16(void)
{
    uint16_t m = 99;
    CHECK(cg_check_sequence16(100, 101, &m) == CG_SEQ_IN_ORDER); CHECK_EQ_U64(m, 0);
    CHECK(cg_check_sequence16(100, 100, &m) == CG_SEQ_DUPLICATE);
    CHECK(cg_check_sequence16(100, 103, &m) == CG_SEQ_GAP_PENDING); CHECK_EQ_U64(m, 2);
    CHECK(cg_check_sequence16(65535, 0, &m) == CG_SEQ_IN_ORDER);
    CHECK(cg_check_sequence16(65534, 2, &m) == CG_SEQ_GAP_PENDING); CHECK_EQ_U64(m, 3);
    CHECK(cg_check_sequence16(103, 100, &m) == CG_SEQ_OUT_OF_ORDER);
    CHECK(cg_check_sequence16(0, 0x8000, &m) == CG_SEQ_AMBIGUOUS);
    CHECK(cg_check_sequence16(1, 2, NULL) == CG_SEQ_INVALID_ARGUMENT);
}

static void test_other_widths(void)
{
    uint8_t m8 = 0;
    uint64_t m = 0;
    CHECK(cg_check_sequence8(254, 255, &m8) == CG_SEQ_IN_ORDER);
    CHECK(cg_check_sequence8(255, 0, &m8) == CG_SEQ_IN_ORDER);
    CHECK(cg_check_sequence8(0, 128, &m8) == CG_SEQ_AMBIGUOUS);
    CHECK(cg_check_sequence8(250, 3, &m8) == CG_SEQ_GAP_PENDING); CHECK_EQ_U64(m8, 8);
    CHECK(cg_seq_classify(32, UINT32_MAX, 0, &m) == CG_SEQ_IN_ORDER);
    CHECK(cg_seq_classify(32, 5, 3, &m) == CG_SEQ_OUT_OF_ORDER);
    CHECK(cg_seq_classify(64, UINT64_MAX, 0, &m) == CG_SEQ_IN_ORDER);
    CHECK(cg_seq_classify(64, UINT64_MAX - 1u, 1, &m) == CG_SEQ_GAP_PENDING); CHECK_EQ_U64(m, 2);
    CHECK(cg_seq_classify(64, 0, UINT64_C(1) << 63, &m) == CG_SEQ_AMBIGUOUS);
    CHECK(cg_seq_classify(16, 70000, 1, &m) == CG_SEQ_INVALID_ARGUMENT);
    CHECK(cg_seq_classify(12, 1, 2, &m) == CG_SEQ_INVALID_ARGUMENT);
}

static void test_tracker_wrap_and_gap(void)
{
    cg_seq_tracker_t t;
    cg_seq_update_t u;
    CHECK(cg_seq_tracker_init(&t, 16, 8) == 0);
    u = cg_seq_tracker_update(&t, 7, 65534); CHECK(u.outcome == CG_SEQT_FIRST);
    u = cg_seq_tracker_update(&t, 7, 65535); CHECK(u.outcome == CG_SEQT_IN_ORDER);
    u = cg_seq_tracker_update(&t, 7, 0);     CHECK(u.outcome == CG_SEQT_IN_ORDER);
    u = cg_seq_tracker_update(&t, 7, 1);     CHECK(u.outcome == CG_SEQT_IN_ORDER);
    CHECK_EQ_U64(t.pending_missing, 0);
    /* gap 10, 11, 14 style: 1 -> 4 misses 2 and 3 */
    u = cg_seq_tracker_update(&t, 7, 4);     CHECK(u.outcome == CG_SEQT_GAP); CHECK_EQ_U64(u.missing, 2);
    CHECK_EQ_U64(t.pending_missing, 2);
    /* 3 arrives late inside the window: fills the gap */
    u = cg_seq_tracker_update(&t, 7, 3);     CHECK(u.outcome == CG_SEQT_REORDERED);
    CHECK_EQ_U64(t.pending_missing, 1);
    /* 3 again: duplicate, not reordered */
    u = cg_seq_tracker_update(&t, 7, 3);     CHECK(u.outcome == CG_SEQT_DUPLICATE);
    /* advance 8 more: sequence 2 leaves the 8-wide window and is confirmed */
    for (uint64_t s = 5; s <= 11; ++s) {
        u = cg_seq_tracker_update(&t, 7, s);
        CHECK(u.outcome == CG_SEQT_IN_ORDER);
        if (s < 10) CHECK_EQ_U64(u.confirmed, 0);
        if (s == 10) CHECK_EQ_U64(u.confirmed, 1); /* position of 2 is hw-8 -> dropped */
    }
    CHECK_EQ_U64(t.pending_missing, 0);
    CHECK_EQ_U64(t.confirmed_total, 1);
    /* very old packet: stale */
    u = cg_seq_tracker_update(&t, 7, 1);     CHECK(u.outcome == CG_SEQT_STALE);
}

static void test_tracker_big_jump_and_flush(void)
{
    cg_seq_tracker_t t;
    cg_seq_update_t u;
    CHECK(cg_seq_tracker_init(&t, 16, 4) == 0);
    (void)cg_seq_tracker_update(&t, 1, 100);
    u = cg_seq_tracker_update(&t, 1, 200); /* 99 missing, window 4: 3 tracked, 96 confirmed */
    CHECK(u.outcome == CG_SEQT_GAP); CHECK_EQ_U64(u.missing, 99);
    CHECK_EQ_U64(u.confirmed, 96);
    CHECK_EQ_U64(t.pending_missing, 3);
    CHECK_EQ_U64(cg_seq_tracker_confirm_all(&t), 3);
    CHECK_EQ_U64(t.confirmed_total, 99);
    /* a confirmed-missing number arriving later is stale, not "reordered" */
    u = cg_seq_tracker_update(&t, 1, 199);
    CHECK(u.outcome == CG_SEQT_STALE);
    /* jump larger than 64 */
    u = cg_seq_tracker_update(&t, 1, 300);
    CHECK(u.outcome == CG_SEQT_GAP); CHECK_EQ_U64(u.missing, 99); CHECK_EQ_U64(u.confirmed, 96);
}

static void test_tracker_restart_and_range(void)
{
    cg_seq_tracker_t t;
    cg_seq_update_t u;
    CHECK(cg_seq_tracker_init(&t, 8, 16) == 0);
    (void)cg_seq_tracker_update(&t, 1, 10);
    (void)cg_seq_tracker_update(&t, 1, 13);          /* 2 pending */
    u = cg_seq_tracker_update(&t, 2, 0);             /* new boot */
    CHECK(u.outcome == CG_SEQT_RESTART);
    CHECK_EQ_U64(u.confirmed, 2);
    u = cg_seq_tracker_update(&t, 2, 1);             CHECK(u.outcome == CG_SEQT_IN_ORDER);
    u = cg_seq_tracker_update(&t, 2, 256);           CHECK(u.outcome == CG_SEQT_OUT_OF_RANGE);
    /* 8-bit wrap 254,255,0,1 */
    CHECK(cg_seq_tracker_init(&t, 8, 16) == 0);
    CHECK(cg_seq_tracker_update(&t, 1, 254).outcome == CG_SEQT_FIRST);
    CHECK(cg_seq_tracker_update(&t, 1, 255).outcome == CG_SEQT_IN_ORDER);
    CHECK(cg_seq_tracker_update(&t, 1, 0).outcome == CG_SEQT_IN_ORDER);
    CHECK(cg_seq_tracker_update(&t, 1, 1).outcome == CG_SEQT_IN_ORDER);
    /* ambiguous: exactly half range ahead */
    CHECK(cg_seq_tracker_update(&t, 1, 129).outcome == CG_SEQT_AMBIGUOUS);
    /* invalid configs */
    CHECK(cg_seq_tracker_init(&t, 8, 0) != 0);
    CHECK(cg_seq_tracker_init(&t, 8, 65) != 0);
    CHECK(cg_seq_tracker_init(&t, 24, 8) != 0);
    /* 64-bit counter with full window */
    CHECK(cg_seq_tracker_init(&t, 64, 64) == 0);
    CHECK(cg_seq_tracker_update(&t, 1, UINT64_MAX).outcome == CG_SEQT_FIRST);
    CHECK(cg_seq_tracker_update(&t, 1, 0).outcome == CG_SEQT_IN_ORDER);
}

int main(void)
{
    RUN(test_spec_matrix16);
    RUN(test_other_widths);
    RUN(test_tracker_wrap_and_gap);
    RUN(test_tracker_big_jump_and_flush);
    RUN(test_tracker_restart_and_range);
    TEST_MAIN_END("test_sequence");
}
