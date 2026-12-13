/* cg_arbiter_host - the command arbiter as its own process, driven over a line protocol (host and any
 * POSIX target). On QNX the same core sits behind a resource manager (qnx/cg_arbiter/cg_arbiter_rm.c).
 *
 *   cg_arbiter_host -c ARBITER.conf [--summary FILE.json]
 *   cg_arbiter_host -c ARBITER.conf --check-config
 *
 * stdin, one request per control frame (CSV, no header, 16 fields):
 *   t_ns,cmd_seq,cmd_t_ns,nz_g,p_dps,throttle,
 *   A_verdict,A_t_ns,A_alpha_deg,A_bank_deg,A_ias_mps,
 *   B_verdict,B_t_ns,B_alpha_deg,B_bank_deg,B_ias_mps
 * Integers are decimal; nz_g .. throttle and the lane values are decimal floating point as produced by
 * the controller and the sensors, converted here once with cg_arb_from_double() (a NaN, an infinity, an
 * empty field or an out-of-range value makes that command or that lane invalid). Verdicts are PASS,
 * FAIL, INDETERMINATE or NONE. A malformed integer field or a wrong field count is a protocol error:
 * the frame is answered with both lanes untrusted, which is a FALLBACK.
 *
 * stdout, one line per request, flushed (lock-step with the caller):
 *   frame,decision,mode,lane,nz_mg,p_mdps,thr_pm,reasons_hex,reasons
 * Exit 0 at end of input if no protocol or I/O error occurred, 1 otherwise, 2 for a bad configuration.
 */
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cg_arbiter.h"

#define FIELDS 16
#define LINE_MAX_BYTES 1024

typedef struct {
    uint64_t frames, protocol_errors, lane_switches;
    uint64_t decisions[3], modes[3];
    uint64_t reason_bits[17];
} stats_t;

static int parse_i64(const char *s, int64_t *out)
{
    char *end = NULL;
    long long v;
    if (*s == '\0') return -1;
    errno = 0;
    v = strtoll(s, &end, 10);
    if (errno != 0 || *end != '\0') return -1;
    *out = (int64_t)v;
    return 0;
}

static int parse_u32(const char *s, uint32_t *out)
{
    char *end = NULL;
    unsigned long long v;
    if (*s == '\0' || *s == '-') return -1;
    errno = 0;
    v = strtoull(s, &end, 10);
    if (errno != 0 || *end != '\0' || v > UINT32_MAX) return -1;
    *out = (uint32_t)v;
    return 0;
}

/* a float field: 0 and *ok = 1 if it converts, 0 and *ok = 0 if empty / NaN / infinite / out of range */
static void parse_value(const char *s, double scale, int32_t limit, int32_t *out, int *ok)
{
    char *end = NULL;
    double v;
    *out = 0;
    if (*s == '\0') {
        *ok = 0;
        return;
    }
    errno = 0;
    v = strtod(s, &end);
    if (*end != '\0' || cg_arb_from_double(v, scale, limit, out) != 0) {
        *out = 0;
        *ok = 0;
    }
}

static int split(char *line, char **f, int max)
{
    int n = 0;
    char *p = line;
    for (;;) {
        if (n == max) return -1;
        f[n++] = p;
        char *comma = strchr(p, ',');
        if (comma == NULL) break;
        *comma = '\0';
        p = comma + 1;
    }
    return n;
}

static int parse_lane(char **f, cg_arb_lane_t *l)
{
    int ok = 1;
    const int v = cg_arb_verdict_parse(f[0]);
    if (v < 0) return -1;
    l->verdict = v;
    if (parse_i64(f[1], &l->verdict_t_ns) != 0) {
        if (*f[1] != '\0') return -1;
        l->verdict_t_ns = 0; /* no window yet */
        ok = 0;
    }
    parse_value(f[2], 1000.0, CG_ARB_ALPHA_LIMIT_MDEG, &l->alpha_mdeg, &ok);
    parse_value(f[3], 1000.0, CG_ARB_BANK_LIMIT_MDEG, &l->bank_mdeg, &ok);
    parse_value(f[4], 100.0, CG_ARB_IAS_LIMIT_CMPS, &l->ias_cmps, &ok);
    l->state_valid = ok;
    return 0;
}

/* 0 = parsed; -1 = protocol error */
static int parse_request(char *line, cg_arb_input_t *in)
{
    char *f[FIELDS + 1];
    int ok = 1;
    memset(in, 0, sizeof(*in));
    if (split(line, f, FIELDS + 1) != FIELDS) return -1;
    if (parse_i64(f[0], &in->t_ns) != 0 || parse_u32(f[1], &in->cmd_seq) != 0 || parse_i64(f[2], &in->cmd_t_ns) != 0)
        return -1;
    parse_value(f[3], 1000.0, CG_ARB_CMD_NZ_LIMIT_MG, &in->cmd_nz_mg, &ok);
    parse_value(f[4], 1000.0, CG_ARB_CMD_P_LIMIT_MDPS, &in->cmd_p_mdps, &ok);
    parse_value(f[5], 1000.0, CG_ARB_CMD_THR_LIMIT_PM, &in->cmd_thr_pm, &ok);
    in->cmd_valid = ok;
    if (parse_lane(&f[6], &in->lane[0]) != 0 || parse_lane(&f[11], &in->lane[1]) != 0) return -1;
    return 0;
}

static int write_summary(const char *path, const stats_t *st, int complete)
{
    static const char *const reason_names[17] = {"BOX", "ALPHA", "SPEED", "BANK", "EXPOSURE", "SLEW", NULL, NULL,
                                                 "NO_STATE", "CMD_INVALID", "CMD_STALE", "CMD_REPLAY", "DWELL",
                                                 "CLOCK", NULL, NULL, "LANE_SWITCH"};
    char tmp[4096];
    FILE *f;
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp)) return -1;
    f = fopen(tmp, "w");
    if (f == NULL) return -1;
    fprintf(f, "{\n \"schema\": \"chronogate.arbiter_summary/1\",\n \"status\": \"%s\",\n",
            complete ? "COMPLETE" : "INCOMPLETE");
    fprintf(f, " \"frames\": %" PRIu64 ",\n \"protocol_errors\": %" PRIu64 ",\n \"lane_switches\": %" PRIu64 ",\n",
            st->frames, st->protocol_errors, st->lane_switches);
    fprintf(f, " \"decisions\": {\"ACCEPT\": %" PRIu64 ", \"CLAMP\": %" PRIu64 ", \"FALLBACK\": %" PRIu64 "},\n",
            st->decisions[0], st->decisions[1], st->decisions[2]);
    fprintf(f, " \"modes\": {\"NORMAL\": %" PRIu64 ", \"ALTERNATE\": %" PRIu64 ", \"FALLBACK\": %" PRIu64 "},\n",
            st->modes[0], st->modes[1], st->modes[2]);
    fprintf(f, " \"reasons\": {");
    int first = 1;
    for (int b = 0; b < 17; ++b) {
        if (reason_names[b] == NULL) continue;
        fprintf(f, "%s\"%s\": %" PRIu64, first ? "" : ", ", reason_names[b], st->reason_bits[b]);
        first = 0;
    }
    fprintf(f, "}\n}\n");
    if (fclose(f) != 0) return -1;
    return rename(tmp, path);
}

int main(int argc, char **argv)
{
    const char *config_path = NULL, *summary_path = NULL;
    int check_only = 0;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) config_path = argv[++i];
        else if (strcmp(argv[i], "--summary") == 0 && i + 1 < argc) summary_path = argv[++i];
        else if (strcmp(argv[i], "--check-config") == 0) check_only = 1;
        else {
            fprintf(stderr, "usage: %s -c ARBITER.conf [--summary FILE.json] [--check-config]\n", argv[0]);
            return 2;
        }
    }
    if (config_path == NULL) {
        fprintf(stderr, "cg_arbiter_host: -c ARBITER.conf is required\n");
        return 2;
    }
    cg_arb_config_t cfg;
    char err[256];
    if (cg_arb_config_load(config_path, &cfg, err, sizeof(err)) != 0) {
        fprintf(stderr, "cg_arbiter_host: %s\n", err);
        return 2;
    }
    if (check_only) {
        printf("cg_arbiter_host: configuration OK: box nz [%d, %d] mg, p +/-%d mdeg/s; reduced nz <= %d mg, "
               "p +/-%d mdeg/s; verdict age <= %" PRId64 " ns\n",
               cfg.nz_min_mg, cfg.nz_max_mg, cfg.p_max_mdps, cfg.alt_nz_max_mg, cfg.alt_p_max_mdps,
               cfg.verdict_max_age_ns);
        return 0;
    }

    cg_arb_state_t st;
    stats_t stats;
    char line[LINE_MAX_BYTES + 2];
    int io_error = 0;
    memset(&stats, 0, sizeof(stats));
    cg_arb_init(&st, &cfg);
    while (fgets(line, sizeof(line), stdin) != NULL) {
        size_t len = strlen(line);
        int too_long = 0;
        if (len > 0u && line[len - 1u] == '\n') line[--len] = '\0';
        else if (!feof(stdin)) {
            int ch;
            too_long = 1;
            while ((ch = fgetc(stdin)) != EOF && ch != '\n') {
            }
        }
        if (len > 0u && line[len - 1u] == '\r') line[--len] = '\0';
        if (len == 0u && !too_long) continue;

        cg_arb_input_t in;
        cg_arb_output_t out;
        if (too_long || parse_request(line, &in) != 0) {
            stats.protocol_errors++;
            memset(&in, 0, sizeof(in));
            in.t_ns = st.have_t ? st.last_t_ns : 0; /* not advancing: CLOCK, and no trusted lane */
        }
        cg_arb_step(&cfg, &st, &in, &out);
        stats.frames++;
        stats.decisions[out.decision]++;
        stats.modes[out.mode]++;
        if (out.reasons & CG_ARB_R_LANE_SWITCH) stats.lane_switches++;
        for (int b = 0; b < 17; ++b)
            if (out.reasons & (1u << b)) stats.reason_bits[b]++;
        char rtext[160];
        if (printf("%" PRIu64 ",%s,%s,%d,%d,%d,%d,0x%05x,%s\n", st.frames, cg_arb_decision_name(out.decision),
                   cg_arb_mode_name(out.mode), out.lane, out.nz_mg, out.p_mdps, out.thr_pm, out.reasons,
                   cg_arb_reasons_text(out.reasons, rtext, sizeof(rtext))) < 0 ||
            fflush(stdout) != 0) {
            io_error = 1;
            break;
        }
    }
    if (ferror(stdin)) io_error = 1;
    if (summary_path != NULL && write_summary(summary_path, &stats, !io_error) != 0) {
        fprintf(stderr, "cg_arbiter_host: cannot write %s\n", summary_path);
        io_error = 1;
    }
    if (stats.protocol_errors > 0u)
        fprintf(stderr, "cg_arbiter_host: %" PRIu64 " protocol error(s)\n", stats.protocol_errors);
    return (io_error || stats.protocol_errors > 0u) ? 1 : 0;
}
