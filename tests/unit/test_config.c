#include <string.h>

#include "cg_config.h"
#include "cg_test.h"

static int parse_raw(const char *text, cg_config_t *cfg, char *err)
{
    return cg_config_parse_string(text, cfg, err, 256);
}

/* every config needs the schema line; prepend it for the snippets below */
static int parse(const char *text, cg_config_t *cfg, char *err)
{
    char buf[2048];
    (void)snprintf(buf, sizeof(buf), "[monitor]\nconfig_schema = 1\n%s", text);
    return parse_raw(buf, cfg, err);
}

static void test_durations(void)
{
    uint64_t v = 0;
    int64_t s = 0;
    CHECK(cg_parse_duration_ns("5ms", &v) == 0); CHECK_EQ_U64(v, 5000000);
    CHECK(cg_parse_duration_ns("250us", &v) == 0); CHECK_EQ_U64(v, 250000);
    CHECK(cg_parse_duration_ns("2s", &v) == 0); CHECK_EQ_U64(v, 2000000000);
    CHECK(cg_parse_duration_ns("17", &v) == 0); CHECK_EQ_U64(v, 17);
    CHECK(cg_parse_duration_ns("17ns", &v) == 0); CHECK_EQ_U64(v, 17);
    CHECK(cg_parse_duration_ns("1.5s", &v) != 0);
    CHECK(cg_parse_duration_ns("ms", &v) != 0);
    CHECK(cg_parse_duration_ns("-5ms", &v) != 0);
    CHECK(cg_parse_duration_ns("99999999999999999s", &v) != 0);
    CHECK(cg_parse_signed_duration_ns("-25ms", &s) == 0); CHECK(s == -25000000);
}

static void test_demo_file_loads(void)
{
    cg_config_t cfg;
    char err[256] = "";
    int rc = cg_config_load("config/demo.conf", &cfg, err, sizeof(err));
    if (rc != 0) fprintf(stderr, "demo.conf: %s\n", err);
    CHECK(rc == 0);
    CHECK_EQ_U64(cfg.source_count, 4);
    CHECK_EQ_U64(cfg.group_count, 1);
    CHECK_EQ_U64(cfg.groups[0].member_count, 2);
    CHECK_EQ_U64(cfg.groups[0].member_tolerance_ns[1], 30000000);
    CHECK(cfg.domains[1].kind == CG_CLOCK_LINEAR);
    CHECK(strcmp(cg_config_find_source(&cfg, 2)->name, "RADAR") == 0);
    CHECK(cfg.faults[3].kind == CG_FAULT_DELAY);
    CHECK(cfg.faults[3].value_ns == 150000000);
    rc = cg_config_load("config/normal.conf", &cfg, err, sizeof(err));
    if (rc != 0) fprintf(stderr, "normal.conf: %s\n", err);
    CHECK(rc == 0);
    CHECK_EQ_U64(cfg.fault_count, 0);
}

static void test_errors_are_specific(void)
{
    cg_config_t cfg;
    char err[256];
    CHECK(parse("[monitor]\ntik = 5ms\n", &cfg, err) != 0);
    CHECK(strstr(err, "line 4") != NULL && strstr(err, "tik") != NULL);
    CHECK(parse("[sauce 1]\n", &cfg, err) != 0);
    CHECK(parse("x = 1\n", &cfg, err) != 0);
    CHECK(parse("[domain 1]\nkind = monotonic\n[source 1]\ndomain = 2\n", &cfg, err) != 0);
    CHECK(strstr(err, "domain 2") != NULL);
    CHECK(parse("[domain 1]\nkind = monotonic\n[source 1]\ndomain = 1\nsequence_bits = 12\n", &cfg, err) != 0);
    CHECK(parse("[domain 1]\nkind = monotonic\n[source 1]\ndomain = 1\nsequence_bits = 8\nreorder_window = 64\nstart_seq = 300\n", &cfg, err) != 0);
    /* a source may not sit in two group slots */
    CHECK(parse("[domain 1]\nkind = monotonic\n[source 1]\ndomain = 1\n[source 2]\ndomain = 1\n"
                "[group 1]\nreference = 1\nmembers = 1@5ms\n", &cfg, err) != 0);
    CHECK(parse("[domain 1]\nkind = linear\nscale_den = 0\n", &cfg, err) != 0);
    CHECK(parse("[domain 1]\nkind = monotonic\n[source 1]\ndomain = 1\n[fault 1]\nsource = 1\n", &cfg, err) != 0);
    /* comments and blank lines */
    CHECK(parse("# top\n\n[monitor] \ntick = 10ms   # inline\n; semicolon\n", &cfg, err) == 0);
    CHECK_EQ_U64(cfg.tick_ns, 10000000);
}

/* P1-06: formal format and cross-field rules */
static void test_strict_rules(void)
{
    cg_config_t cfg;
    char err[256];
    const char *src2 = "[domain 1]\nkind = monotonic\n[source 1]\ndomain = 1\n[source 2]\ndomain = 1\n";
    char buf[1024];
    /* the schema line is required */
    CHECK(parse_raw("[monitor]\ntick = 10ms\n", &cfg, err) != 0 && strstr(err, "config_schema") != NULL);
    CHECK(parse_raw("[monitor]\nconfig_schema = 2\n", &cfg, err) != 0);
    /* numbers: decimal only, no sign, no hex/octal */
    CHECK(parse("[scenario]\nseed = 010\n", &cfg, err) == 0 && cfg.seed == 10u);
    CHECK(parse("[scenario]\nseed = 0x10\n", &cfg, err) != 0);
    CHECK(parse("[scenario]\nseed = +5\n", &cfg, err) != 0);
    CHECK(parse("[scenario]\nseed = -5\n", &cfg, err) != 0);
    /* duplicate group / fault ids */
    (void)snprintf(buf, sizeof(buf), "%s[group 1]\nreference = 1\nmembers = 2@5ms\n[group 1]\nreference = 2\nmembers = 1@5ms\n", src2);
    CHECK(parse(buf, &cfg, err) != 0);
    (void)snprintf(buf, sizeof(buf), "%s[fault 3]\ntype = drop\nsource = 1\n[fault 3]\ntype = duplicate\nsource = 2\n", src2);
    CHECK(parse(buf, &cfg, err) != 0 && strstr(err, "duplicate [fault 3]") != NULL);
    /* retention must cover tolerance + lateness */
    (void)snprintf(buf, sizeof(buf), "[domain 1]\nkind = monotonic\n[source 1]\ndomain = 1\n[source 2]\ndomain = 1\n"
                   "retention = 30ms\nmax_lateness = 20ms\n[group 1]\nreference = 1\nmembers = 2@15ms\n");
    CHECK(parse(buf, &cfg, err) != 0 && strstr(err, "retention") != NULL);
    /* a window timeout shorter than the tick cannot be honoured */
    (void)snprintf(buf, sizeof(buf), "[monitor]\ntick = 100ms\n%s[group 1]\nreference = 1\nmembers = 2@5ms\ntimeout = 50ms\n", src2);
    CHECK(parse(buf, &cfg, err) != 0 && strstr(err, "timeout") != NULL);
    /* horizon bounds */
    CHECK(parse("[scenario]\nmax_horizon = 2678400s\n", &cfg, err) != 0 && strstr(err, "max_horizon") != NULL); /* 31 days */
    CHECK(parse("[scenario]\nduration = 7200s\nmax_horizon = 3600s\n", &cfg, err) != 0 && strstr(err, "duration") != NULL);
    CHECK(parse("[monitor]\ntick = 100us\n", &cfg, err) != 0);
    /* first_arrival_timeout defaults to silence_timeout */
    CHECK(parse("[domain 1]\nkind = monotonic\n[source 1]\ndomain = 1\nsilence_timeout = 70ms\n", &cfg, err) == 0);
    CHECK_EQ_U64(cg_source_first_arrival_timeout(&cfg.sources[0]), 70000000);
    CHECK(parse("[domain 1]\nkind = monotonic\n[source 1]\ndomain = 1\nfirst_arrival_timeout = 0\n", &cfg, err) == 0);
    CHECK_EQ_U64(cg_source_first_arrival_timeout(&cfg.sources[0]), 0);
    /* restart faults must raise the generation, in frame order (Swiss-clock P0-01) */
    (void)snprintf(buf, sizeof(buf), "%s[fault 1]\ntype = restart\nsource = 1\nat = 10\nnew_boot_id = 1\n", src2);
    CHECK(parse(buf, &cfg, err) != 0 && strstr(err, "new_boot_id") != NULL); /* boot_id defaults to 1 */
    (void)snprintf(buf, sizeof(buf), "%s[fault 1]\ntype = restart\nsource = 1\nat = 10\nnew_boot_id = 5\n"
                   "[fault 2]\ntype = restart\nsource = 1\nat = 20\nnew_boot_id = 4\n", src2);
    CHECK(parse(buf, &cfg, err) != 0 && strstr(err, "frame order") != NULL);
    (void)snprintf(buf, sizeof(buf), "%s[fault 1]\ntype = restart\nsource = 1\nat = 10\nnew_boot_id = 5\n"
                   "[fault 2]\ntype = restart\nsource = 1\nat = 20\nnew_boot_id = 6\n", src2);
    CHECK(parse(buf, &cfg, err) == 0);
    /* capacity envelope: 1 kHz with a 5 ms tolerance needs 12 samples per window x 32 windows > 256 */
    (void)snprintf(buf, sizeof(buf), "[domain 1]\nkind = monotonic\n[source 1]\ndomain = 1\n[source 2]\ndomain = 1\n"
                   "rate_hz = 1000\n[group 1]\nreference = 1\nmembers = 2@5ms\n");
    CHECK(parse(buf, &cfg, err) != 0 && strstr(err, "buffer") != NULL);
    (void)snprintf(buf, sizeof(buf), "[domain 1]\nkind = monotonic\n[source 1]\ndomain = 1\n[source 2]\ndomain = 1\n"
                   "rate_hz = 500\n[group 1]\nreference = 1\nmembers = 2@5ms\n");
    CHECK(parse(buf, &cfg, err) == 0); /* 7 x 32 = 224 */
}

static void test_digest_extremes(void)
{
    cg_config_t cfg;
    char err[256];
    uint8_t a[CG_CONFIG_DIGEST_BYTES], b[CG_CONFIG_DIGEST_BYTES];
    CHECK(cg_config_load("config/demo.conf", &cfg, err, sizeof(err)) == 0);
    cfg.faults[0].id = UINT32_MAX;
    cfg.faults[0].source_id = UINT32_MAX;
    cfg.faults[0].at = UINT64_MAX;
    cfg.faults[0].count = UINT64_MAX;
    cfg.faults[0].value_ns = INT64_MIN;
    cfg.faults[0].new_boot_id = UINT64_MAX;
    cfg.faults[0].restart_seq = UINT64_MAX;
    cg_config_digest(&cfg, a);
    cfg.faults[0].restart_seq--;
    cg_config_digest(&cfg, b);
    CHECK(memcmp(a, b, sizeof(a)) != 0);
    CHECK(parse("[domain 1]\nkind = monotonic\n[source 1]\ndomain = 1\n", &cfg, err) == 0);
    CHECK(cfg.sources[0].rate_declared == 0);
    CHECK(parse("[domain 1]\nkind = monotonic\n[source 1]\ndomain = 1\nrate_hz = 10\n", &cfg, err) == 0);
    CHECK(cfg.sources[0].rate_declared == 1);
}

/* S32-01: need = ceil(rate x (retention + tolerance)) + 2 against 256 slots; strict refuses EXCEEDED
 * and UNDECLARED, the other policies accept and report. retention 995 ms + tolerance 5 ms = 1 s. */
static void test_retention_envelope(void)
{
    static const char *const fmt =
        "[monitor]\noverflow_policy = %s\n[domain 1]\nkind = monotonic\n"
        "[source 1]\ndomain = 1\n%sretention = 995ms\nmax_lateness = 0\n"
        "[source 2]\ndomain = 1\nrate_hz = 10\n"
        "[source 3]\ndomain = 1\n"
        "[group 1]\nreference = 3\nmembers = 1@5ms, 2@5ms\ntimeout = 300ms\n";
    static const struct { const char *rate; cg_envelope_status_t status; uint64_t need; } cases[] = {
        { "rate_hz = 254\n", CG_ENVELOPE_VERIFIED, 256 },     /* exactly the buffer */
        { "rate_hz = 254.5\n", CG_ENVELOPE_EXCEEDED, 257 },   /* ceil, not round */
        { "rate_hz = 255\n", CG_ENVELOPE_EXCEEDED, 257 },
        { "", CG_ENVELOPE_UNDECLARED, 0 },
    };
    cg_config_t cfg;
    cg_envelope_t env;
    char text[1024], err[256];
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        (void)snprintf(text, sizeof(text), fmt, "backpressure", cases[i].rate);
        CHECK(parse(text, &cfg, err) == 0);
        cg_config_envelope(&cfg, &env);
        CHECK_EQ_U64(env.count, 2);
        CHECK_EQ_U64(env.members[0].status, cases[i].status);
        CHECK_EQ_U64(env.members[0].need, cases[i].need);
        CHECK_EQ_U64(env.members[1].status, CG_ENVELOPE_VERIFIED);
        CHECK_EQ_U64(env.status, cases[i].status);
        (void)snprintf(text, sizeof(text), fmt, "strict_backpressure", cases[i].rate);
        CHECK_EQ_U64(parse(text, &cfg, err) == 0, cases[i].status == CG_ENVELOPE_VERIFIED);
        if (cases[i].status != CG_ENVELOPE_VERIFIED) CHECK(strstr(err, "RETENTION_ENVELOPE") != NULL);
    }
}

int main(void)
{
    RUN(test_durations);
    RUN(test_demo_file_loads);
    RUN(test_errors_are_specific);
    RUN(test_strict_rules);
    RUN(test_digest_extremes);
    RUN(test_retention_envelope);
    TEST_MAIN_END("test_config");
}
