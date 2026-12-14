/* Scenario generation is deterministic, faults land where configured, CSV round-trips. */
#include <stdlib.h>
#include <string.h>

#include "cg_scenario.h"
#include "cg_test.h"

#define CAP 4096u
static cg_scenario_frame_t g_a[CAP];
static cg_scenario_frame_t g_b[CAP];

static void load(cg_config_t *cfg)
{
    char err[256];
    if (cg_config_load("config/demo.conf", cfg, err, sizeof(err)) != 0) fprintf(stderr, "%s\n", err);
}

static size_t count_source(const cg_scenario_frame_t *f, size_t n, uint32_t src)
{
    size_t c = 0;
    for (size_t i = 0; i < n; ++i) c += f[i].source_id == src;
    return c;
}

static const cg_scenario_frame_t *find(const cg_scenario_frame_t *f, size_t n, uint32_t src, int fault)
{
    for (size_t i = 0; i < n; ++i) {
        if (f[i].source_id == src && f[i].fault == fault) return &f[i];
    }
    return NULL;
}

static void test_generate_deterministic(void)
{
    cg_config_t cfg;
    size_t na = 0, nb = 0;
    const cg_scenario_frame_t *f;
    load(&cfg);
    CHECK(cg_scenario_generate(&cfg, g_a, CAP, &na) == 0);
    CHECK(cg_scenario_generate(&cfg, g_b, CAP, &nb) == 0);
    CHECK_EQ_U64(na, nb);
    CHECK(memcmp(g_a, g_b, na * sizeof(g_a[0])) == 0);
    /* 10 s: IMU 1000 - 3 dropped + 1 duplicate; radar 200 - 11 dropped; GPS 100; camera 301 (period 33.333333 ms rounds down) */
    CHECK_EQ_U64(count_source(g_a, na, 1), 998);
    CHECK_EQ_U64(count_source(g_a, na, 2), 189);
    CHECK_EQ_U64(count_source(g_a, na, 3), 100);
    CHECK_EQ_U64(count_source(g_a, na, 4), 301);
    for (size_t i = 1; i < na; ++i) CHECK(g_a[i - 1].send_offset_ns <= g_a[i].send_offset_ns);

    /* IMU starts at 65400 and wraps */
    f = find(g_a, na, 1, CG_SCENARIO_NO_FAULT);
    CHECK(f != NULL && f->sequence == 65400u);
    /* drop: the frame after the hole carries the label, sequence jumped by 4 */
    f = find(g_a, na, 1, CG_FAULT_DROP);
    CHECK(f != NULL);
    if (f != NULL) CHECK_EQ_U64(f->sequence, (65400u + 303u) & 0xFFFFu);
    /* restart: radar boot 2 from sequence 0 */
    f = find(g_a, na, 2, CG_FAULT_RESTART);
    CHECK(f != NULL);
    if (f != NULL) { CHECK_EQ_U64(f->boot_id, 2); CHECK_EQ_U64(f->sequence, 0); }
    /* skew: GPS frame 70 capture moved by +25 ms */
    f = find(g_a, na, 3, CG_FAULT_SKEW);
    CHECK(f != NULL);
    if (f != NULL) CHECK(f->capture_offset_ns == 7000000000LL + 25000000LL);
    /* delay: radar frame 60 sent >= 150 ms after capture */
    f = find(g_a, na, 2, CG_FAULT_DELAY);
    CHECK(f != NULL);
    if (f != NULL) CHECK(f->send_offset_ns >= (uint64_t)f->capture_offset_ns + 150000000u);
}

static void test_csv_roundtrip(void)
{
    cg_config_t cfg;
    size_t na = 0, nb = 0;
    char err[128] = "";
    FILE *fp = tmpfile();
    load(&cfg);
    CHECK(fp != NULL);
    if (fp == NULL) return;
    CHECK(cg_scenario_generate(&cfg, g_a, CAP, &na) == 0);
    CHECK(cg_scenario_write_csv(fp, g_a, na) == 0);
    rewind(fp);
    CHECK(cg_scenario_read_csv(fp, g_b, CAP, &nb, err, sizeof(err)) == 0);
    fclose(fp);
    CHECK_EQ_U64(na, nb);
    for (size_t i = 0; i < na && i < nb; ++i) {
        CHECK(g_a[i].send_offset_ns == g_b[i].send_offset_ns && g_a[i].sequence == g_b[i].sequence &&
              g_a[i].capture_offset_ns == g_b[i].capture_offset_ns && g_a[i].fault == g_b[i].fault);
    }
    fp = tmpfile();
    if (fp == NULL) return;
    fputs("send_offset_ns,source_id,boot_id,sequence,capture_offset_ns,uncertainty_ns,fault,fault_id\n"
          "100,1,1,5,90,0,teleport,1\n", fp);
    rewind(fp);
    CHECK(cg_scenario_read_csv(fp, g_b, CAP, &nb, err, sizeof(err)) != 0);
    CHECK(strstr(err, "line 2") != NULL);
    fclose(fp);
}

/* P1-06: strict input format */
static int read_text(const char *text, char *err, size_t errlen)
{
    size_t n = 0;
    int rc;
    FILE *fp = tmpfile();
    if (fp == NULL) return -2;
    fputs(text, fp);
    rewind(fp);
    rc = cg_scenario_read_csv(fp, g_b, CAP, &n, err, errlen);
    fclose(fp);
    return rc;
}

static void test_csv_strict(void)
{
    char err[160] = "";
    const char *h = "send_offset_ns,source_id,boot_id,sequence,capture_offset_ns,uncertainty_ns,fault,fault_id\n";
    char buf[512];
    CHECK(read_text("100,1,1,5,90,0,,0\n", err, sizeof(err)) != 0);                  /* no header */
    CHECK(read_text("send_offset_ns_x,source_id,boot_id,sequence,capture_offset_ns,uncertainty_ns,fault,fault_id\n"
                    "100,1,1,5,90,0,,0\n", err, sizeof(err)) != 0);                    /* header prefix only */
    (void)snprintf(buf, sizeof(buf), "%s100,1,1,5,-90,0,,0\n", h);
    CHECK(read_text(buf, err, sizeof(err)) == 0);                                       /* negative capture ok */
    (void)snprintf(buf, sizeof(buf), "%s 100,1,1,5,90,0,,0\n", h);
    CHECK(read_text(buf, err, sizeof(err)) != 0);                                       /* leading space */
    (void)snprintf(buf, sizeof(buf), "%s+100,1,1,5,90,0,,0\n", h);
    CHECK(read_text(buf, err, sizeof(err)) != 0);                                       /* plus sign */
    (void)snprintf(buf, sizeof(buf), "%s100,1,1,-5,90,0,,0\n", h);
    CHECK(read_text(buf, err, sizeof(err)) != 0);                                       /* negative unsigned */
    (void)snprintf(buf, sizeof(buf), "%s100,1,1,5,--90,0,,0\n", h);
    CHECK(read_text(buf, err, sizeof(err)) != 0);
    (void)snprintf(buf, sizeof(buf), "%s100,1,1,5,90,0,,0\n\n101,1,1,6,91,0,,0\n", h);
    CHECK(read_text(buf, err, sizeof(err)) != 0 && strstr(err, "line 3") != NULL);     /* empty line */
    (void)snprintf(buf, sizeof(buf), "%s100,1,1,5,9223372036854775808,0,,0\n", h);
    CHECK(read_text(buf, err, sizeof(err)) != 0);                                       /* > INT64_MAX */
}

static void test_batcher(void)
{
    cg_scenario_frame_t f[5];
    const cg_scenario_frame_t *out[CG_MAX_BATCH];
    cg_batcher_t b;
    uint64_t t = 0;
    size_t n = 0;
    memset(f, 0, sizeof(f));
    f[0].send_offset_ns = 1; f[1].send_offset_ns = 3; f[2].send_offset_ns = 3; f[3].send_offset_ns = 12; f[4].send_offset_ns = 25;
    CHECK(cg_batcher_init(&b, f, 5, 10, 2) == 0);
    CHECK(cg_batcher_next(&b, &t, out, CG_MAX_BATCH, &n) == CG_BATCH_READY && t == 10u && n == 2u); /* max_batch = 2 */
    CHECK(cg_batcher_next(&b, &t, out, CG_MAX_BATCH, &n) == CG_BATCH_READY && t == 10u && n == 1u); /* f[2] still due */
    CHECK(cg_batcher_next(&b, &t, out, CG_MAX_BATCH, &n) == CG_BATCH_READY && t == 20u && n == 1u);
    CHECK(cg_batcher_next(&b, &t, out, CG_MAX_BATCH, &n) == CG_BATCH_READY && t == 30u && n == 1u);
    CHECK(cg_batcher_next(&b, &t, out, CG_MAX_BATCH, &n) == CG_BATCH_EOF && n == 0u);
    CHECK(cg_batcher_init(&b, f, 5, 10, 0) != 0);
    CHECK(cg_batcher_init(&b, f, 5, 10, CG_MAX_BATCH + 1u) != 0);
}

/* Catch-up batching: on time it is cg_batcher_next; behind, every due frame goes in one message, in order,
 * never before its own send instant, never above max_batch. */
static void test_batcher_catch_up(void)
{
    cg_scenario_frame_t f[8];
    const cg_scenario_frame_t *out[CG_MAX_BATCH];
    cg_batcher_t a, b;
    uint64_t ta = 0, tb = 0;
    size_t na = 0, nb = 0, extra = 9;
    memset(f, 0, sizeof(f));
    for (int i = 0; i < 8; ++i) f[i].send_offset_ns = (uint64_t)(10 * (i + 1));   /* 10, 20, ..., 80 */
    /* on time (now <= next instant): identical to cg_batcher_next, frame by frame */
    CHECK(cg_batcher_init(&a, f, 8, 0, 32) == 0 && cg_batcher_init(&b, f, 8, 0, 32) == 0);
    for (int i = 0; i < 8; ++i) {
        CHECK(cg_batcher_next(&a, &ta, out, CG_MAX_BATCH, &na) == CG_BATCH_READY);
        CHECK(cg_batcher_next_due(&b, ta, CG_MAX_BATCH, &tb, out, CG_MAX_BATCH, &nb, &extra) == CG_BATCH_READY);
        CHECK(ta == tb && na == nb && extra == 0u && a.next == b.next);
    }
    CHECK(cg_batcher_next_due(&b, 1000, CG_MAX_BATCH, &tb, out, CG_MAX_BATCH, &nb, &extra) == CG_BATCH_EOF && nb == 0u);
    /* behind: at now = 45 the frames due at 10..40 go together, sent at 40 (the last one's instant) */
    CHECK(cg_batcher_init(&b, f, 8, 0, 32) == 0);
    CHECK(cg_batcher_next_due(&b, 45, CG_MAX_BATCH, &tb, out, CG_MAX_BATCH, &nb, &extra) == CG_BATCH_READY);
    CHECK(nb == 4u && extra == 3u && tb == 40u && out[0] == &f[0] && out[3] == &f[3] && b.next == 4u);
    /* the next one is on time again */
    CHECK(cg_batcher_next_due(&b, 45, CG_MAX_BATCH, &tb, out, CG_MAX_BATCH, &nb, &extra) == CG_BATCH_READY);
    CHECK(nb == 1u && extra == 0u && tb == 50u);
    /* max_batch caps a catch-up batch; the rest follows in the next one */
    CHECK(cg_batcher_init(&b, f, 8, 0, 3) == 0);
    CHECK(cg_batcher_next_due(&b, 1000, CG_MAX_BATCH, &tb, out, CG_MAX_BATCH, &nb, &extra) == CG_BATCH_READY);
    CHECK(nb == 3u && extra == 2u && tb == 30u);
    CHECK(cg_batcher_next_due(&b, 1000, CG_MAX_BATCH, &tb, out, CG_MAX_BATCH, &nb, &extra) == CG_BATCH_READY);
    CHECK(nb == 3u && extra == 2u && tb == 60u && out[0] == &f[3]);
    CHECK(cg_batcher_next_due(&b, 1000, CG_MAX_BATCH, &tb, out, CG_MAX_BATCH, &nb, &extra) == CG_BATCH_READY);
    CHECK(nb == 2u && extra == 1u && tb == 80u && b.next == 8u);
    /* with a period the send instant is the last frame's instant rounded up to the period */
    CHECK(cg_batcher_init(&b, f, 8, 25, 32) == 0);
    CHECK(cg_batcher_next_due(&b, 65, CG_MAX_BATCH, &tb, out, CG_MAX_BATCH, &nb, &extra) == CG_BATCH_READY);
    CHECK(nb == 6u && extra == 4u && tb == 75u);   /* 10, 20 by the period (25), then 30..60 due by now; 60 -> 75 */
    /* property: never a frame sent before its own instant, order kept, every frame exactly once */
    {
        size_t seen = 0;
        uint64_t now = 0;
        CHECK(cg_batcher_init(&b, f, 8, 0, 4) == 0);
        while (cg_batcher_next_due(&b, now, CG_MAX_BATCH, &tb, out, CG_MAX_BATCH, &nb, &extra) == CG_BATCH_READY) {
            for (size_t i = 0; i < nb; ++i) {
                CHECK(out[i] == &f[seen + i] && out[i]->send_offset_ns <= tb);
            }
            CHECK(nb >= 1u && nb <= 4u);
            seen += nb;
            now = tb + 27u;   /* each send takes longer than the frame spacing */
        }
        CHECK(seen == 8u);
    }
    /* the backpressure window bounds the extra frames: 0 is the plain schedule, 2 adds at most two */
    CHECK(cg_batcher_init(&a, f, 8, 0, 32) == 0 && cg_batcher_init(&b, f, 8, 0, 32) == 0);
    CHECK(cg_batcher_next(&a, &ta, out, CG_MAX_BATCH, &na) == CG_BATCH_READY);
    CHECK(cg_batcher_next_due(&b, 1000, 0, &tb, out, CG_MAX_BATCH, &nb, &extra) == CG_BATCH_READY);
    CHECK(ta == tb && na == nb && extra == 0u && a.next == b.next);
    CHECK(cg_batcher_next_due(&b, 1000, 2, &tb, out, CG_MAX_BATCH, &nb, &extra) == CG_BATCH_READY);
    CHECK(nb == 3u && extra == 2u && tb == 40u && out[0] == &f[1]);
}

/* AIMD window of catch-up batching: doubling, then +1, closed by BUSY, capped by max. */
static void test_catch_up_window(void)
{
    cg_catch_up_window_t w;
    const uint32_t ramp[] = {2, 4, 8, 16, 32, 32};
    cg_catch_up_init(&w, 32);
    CHECK(w.window == 1u && w.threshold == 32u && w.busy == 0u);
    for (size_t i = 0; i < sizeof(ramp) / sizeof(ramp[0]); ++i) {
        cg_catch_up_on_reply(&w, 0);
        CHECK_EQ_U64(w.window, ramp[i]);
    }
    cg_catch_up_on_reply(&w, 1);                       /* BUSY at 32: plain schedule, threshold 16 */
    CHECK(w.window == 0u && w.threshold == 16u && w.busy == 1u);
    cg_catch_up_on_reply(&w, 1);                       /* still BUSY: threshold never below 1 */
    CHECK(w.window == 0u && w.threshold == 1u && w.busy == 2u);
    cg_catch_up_on_reply(&w, 0);
    CHECK_EQ_U64(w.window, 1);
    cg_catch_up_on_reply(&w, 0);                       /* past the threshold: +1 */
    CHECK_EQ_U64(w.window, 2);
    for (int i = 0; i < 100; ++i) cg_catch_up_on_reply(&w, 0);
    CHECK_EQ_U64(w.window, 32);                        /* never above max */
    cg_catch_up_init(&w, 0);
    cg_catch_up_on_reply(&w, 0);
    CHECK_EQ_U64(w.window, 0);                         /* max 0: catch-up stays off */
}

/* P0-02 regression: rounding near UINT64_MAX must not wrap and stall the cursor. */
static void test_batcher_extremes(void)
{
    cg_scenario_frame_t f[2];
    const cg_scenario_frame_t *out[CG_MAX_BATCH];
    cg_batcher_t b;
    uint64_t t = 0;
    size_t n = 7;
    memset(f, 0, sizeof(f));
    f[0].send_offset_ns = UINT64_MAX;
    CHECK(cg_batcher_init(&b, f, 1, 10, 32) == 0);
    CHECK(cg_batcher_next(&b, &t, out, CG_MAX_BATCH, &n) == CG_BATCH_RANGE_ERROR);
    CHECK(n == 0u && b.next == 0u);
    /* without a period the exact time is used: no rounding, the frame is taken */
    CHECK(cg_batcher_init(&b, f, 1, 0, 32) == 0);
    CHECK(cg_batcher_next(&b, &t, out, CG_MAX_BATCH, &n) == CG_BATCH_READY && n == 1u && t == UINT64_MAX);
    /* property: every READY advances the cursor by >= 1 */
    f[0].send_offset_ns = 5; f[1].send_offset_ns = 5;
    CHECK(cg_batcher_init(&b, f, 2, 7, 1) == 0);
    for (int i = 0; i < 2; ++i) {
        const size_t before = b.next;
        CHECK(cg_batcher_next(&b, &t, out, CG_MAX_BATCH, &n) == CG_BATCH_READY);
        CHECK(b.next == before + 1u && t >= f[before].send_offset_ns);
    }
}

static void test_validate(void)
{
    cg_config_t cfg;
    cg_scenario_frame_t f;
    cg_scenario_bounds_t bounds;
    char err[256] = "";
    load(&cfg);
    memset(&f, 0, sizeof(f));
    f.source_id = 1; f.boot_id = 1; f.sequence = 3; f.fault = CG_SCENARIO_NO_FAULT;
    f.send_offset_ns = 5; f.capture_offset_ns = -4;
    CHECK(cg_scenario_validate(&cfg, &f, 1, &bounds, err, sizeof(err)) == 0);
    CHECK(bounds.min_capture_offset_ns == -4);
    f.capture_offset_ns = INT64_MAX;
    CHECK(cg_scenario_validate(&cfg, &f, 1, &bounds, err, sizeof(err)) != 0 && strstr(err, "capture_offset") != NULL);
    f.capture_offset_ns = INT64_MIN;
    CHECK(cg_scenario_validate(&cfg, &f, 1, &bounds, err, sizeof(err)) != 0);
    f.capture_offset_ns = 0; f.send_offset_ns = UINT64_MAX;
    CHECK(cg_scenario_validate(&cfg, &f, 1, &bounds, err, sizeof(err)) != 0 && strstr(err, "send_offset") != NULL);
    f.send_offset_ns = cfg.max_horizon_ns; /* boundary is inclusive */
    CHECK(cg_scenario_validate(&cfg, &f, 1, &bounds, err, sizeof(err)) == 0);
    f.send_offset_ns = cfg.max_horizon_ns + 1u;
    CHECK(cg_scenario_validate(&cfg, &f, 1, &bounds, err, sizeof(err)) != 0);
    f.send_offset_ns = 0; f.sequence = 70000; /* IMU is 16-bit */
    CHECK(cg_scenario_validate(&cfg, &f, 1, &bounds, err, sizeof(err)) != 0);
    f.sequence = 1; f.fault = CG_FAULT_SKEW; f.fault_id = 1; /* fault 1 in demo.conf is an IMU drop */
    CHECK(cg_scenario_validate(&cfg, &f, 1, &bounds, err, sizeof(err)) != 0 && strstr(err, "fault") != NULL);
    f.fault = CG_FAULT_DROP;
    CHECK(cg_scenario_validate(&cfg, &f, 1, &bounds, err, sizeof(err)) == 0);
    f.fault = CG_SCENARIO_NO_FAULT; f.fault_id = 4;
    CHECK(cg_scenario_validate(&cfg, &f, 1, &bounds, err, sizeof(err)) != 0);
    CHECK(cg_scenario_validate(&cfg, &f, 0, &bounds, err, sizeof(err)) != 0);
}

static void test_wire_frame_domains(void)
{
    cg_config_t cfg;
    cg_scenario_frame_t sf;
    cg_frame_wire_t w;
    load(&cfg);
    memset(&sf, 0, sizeof(sf));
    sf.source_id = 2; /* radar: microsecond ticks */
    sf.capture_offset_ns = 1234567;
    CHECK(cg_build_wire_frame(&cfg, &sf, 5001234567u, &w) == 0);
    CHECK_EQ_U64(w.clock_domain_id, 2);
    CHECK_EQ_U64(w.capture_timestamp_raw, 5001234u);
    sf.source_id = 1; /* IMU: monotonic */
    CHECK(cg_build_wire_frame(&cfg, &sf, 5001234567u, &w) == 0);
    CHECK_EQ_U64(w.capture_timestamp_raw, 5001234567u);
    sf.source_id = 99;
    CHECK(cg_build_wire_frame(&cfg, &sf, 1, &w) != 0);
}

int main(void)
{
    RUN(test_generate_deterministic);
    RUN(test_csv_roundtrip);
    RUN(test_csv_strict);
    RUN(test_batcher);
    RUN(test_batcher_catch_up);
    RUN(test_catch_up_window);
    RUN(test_batcher_extremes);
    RUN(test_validate);
    RUN(test_wire_frame_domains);
    TEST_MAIN_END("test_scenario");
}
