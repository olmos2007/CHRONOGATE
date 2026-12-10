/* Input format for cg_replay (REPLAY mode). Deliberately separate from the monitor's output log:
 * it holds only what the client sends and when, plus the fault label used for TP/FP/FN scoring. */
#include "cg_scenario.h"

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

static const char *const k_header =
    "send_offset_ns,source_id,boot_id,sequence,capture_offset_ns,uncertainty_ns,fault,fault_id";

int cg_scenario_write_csv(FILE *fp, const cg_scenario_frame_t *frames, size_t count)
{
    if (fprintf(fp, "%s\n", k_header) < 0) return -1;
    for (size_t i = 0; i < count; ++i) {
        const cg_scenario_frame_t *f = &frames[i];
        const char *fault = f->fault >= 0 ? cg_fault_kind_name((cg_fault_kind_t)f->fault) : "";
        if (fprintf(fp, "%" PRIu64 ",%" PRIu32 ",%" PRIu64 ",%" PRIu64 ",%" PRId64 ",%" PRIu32 ",%s,%" PRIu32 "\n",
                    f->send_offset_ns, f->source_id, f->boot_id, f->sequence, f->capture_offset_ns,
                    f->uncertainty_ns, fault, f->fault >= 0 ? f->fault_id : 0u) < 0) {
            return -1;
        }
    }
    return 0;
}

static void set_err(char *err, size_t errlen, const char *fmt, ...)
{
    va_list ap;
    if (err == NULL || errlen == 0u) return;
    va_start(ap, fmt);
    (void)vsnprintf(err, errlen, fmt, ap);
    va_end(ap);
}

/* Splits a CSV line in place (no quoting: the format has no free text). */
static int split(char *line, char **fields, int max)
{
    int n = 0;
    char *p = line;
    while (n < max) {
        char *comma = strchr(p, ',');
        fields[n++] = p;
        if (comma == NULL) break;
        *comma = '\0';
        p = comma + 1;
    }
    return n;
}

/* strict: digits only (no sign, no space) */
static int to_u64(const char *s, uint64_t *out)
{
    char *end = NULL;
    unsigned long long v;
    if (!isdigit((unsigned char)*s)) return -1;
    errno = 0;
    v = strtoull(s, &end, 10);
    if (errno != 0 || *end != '\0') return -1;
    *out = (uint64_t)v;
    return 0;
}

/* strict: optional '-' followed by digits */
static int to_i64(const char *s, int64_t *out)
{
    char *end = NULL;
    long long v;
    if (!isdigit((unsigned char)(*s == '-' ? s[1] : *s))) return -1;
    errno = 0;
    v = strtoll(s, &end, 10);
    if (errno != 0 || *end != '\0') return -1;
    *out = (int64_t)v;
    return 0;
}

int cg_scenario_read_csv(FILE *fp, cg_scenario_frame_t *frames, size_t cap, size_t *count, char *err, size_t errlen)
{
    char line[512];
    size_t n = 0;
    unsigned line_no = 0;

    *count = 0;
    while (fgets(line, sizeof(line), fp) != NULL) {
        char *fields[9];
        int nf;
        size_t len = strlen(line);
        cg_scenario_frame_t f;
        uint64_t u = 0;

        ++line_no;
        if (len > 0u && line[len - 1u] != '\n' && !feof(fp)) { set_err(err, errlen, "line %u: too long", line_no); return -1; }
        while (len > 0u && (line[len - 1u] == '\n' || line[len - 1u] == '\r')) line[--len] = '\0';
        if (line_no == 1u) {
            /* the exact header is required: a different column set must not be read as data */
            if (strcmp(line, k_header) != 0) { set_err(err, errlen, "line 1: expected the header '%s'", k_header); return -1; }
            continue;
        }
        if (len == 0u) { set_err(err, errlen, "line %u: empty line", line_no); return -1; }
        nf = split(line, fields, 9);
        if (nf != 8) { set_err(err, errlen, "line %u: expected 8 fields, got %d", line_no, nf); return -1; }
        if (n >= cap) { set_err(err, errlen, "line %u: more than %zu frames", line_no, cap); return -1; }

        memset(&f, 0, sizeof(f));
        if (to_u64(fields[0], &f.send_offset_ns) != 0) { set_err(err, errlen, "line %u: bad send_offset_ns", line_no); return -1; }
        if (to_u64(fields[1], &u) != 0 || u == 0u || u > UINT32_MAX) { set_err(err, errlen, "line %u: bad source_id", line_no); return -1; }
        f.source_id = (uint32_t)u;
        if (to_u64(fields[2], &f.boot_id) != 0) { set_err(err, errlen, "line %u: bad boot_id", line_no); return -1; }
        if (to_u64(fields[3], &f.sequence) != 0) { set_err(err, errlen, "line %u: bad sequence", line_no); return -1; }
        if (to_i64(fields[4], &f.capture_offset_ns) != 0) { set_err(err, errlen, "line %u: bad capture_offset_ns", line_no); return -1; }
        if (to_u64(fields[5], &u) != 0 || u > UINT32_MAX) { set_err(err, errlen, "line %u: bad uncertainty_ns", line_no); return -1; }
        f.uncertainty_ns = (uint32_t)u;
        f.fault = CG_SCENARIO_NO_FAULT;
        if (fields[6][0] != '\0') {
            for (int k = 0; k < (int)CG_FAULT_KIND_COUNT; ++k) {
                if (strcmp(fields[6], cg_fault_kind_name((cg_fault_kind_t)k)) == 0) f.fault = k;
            }
            if (f.fault < 0) { set_err(err, errlen, "line %u: unknown fault '%s'", line_no, fields[6]); return -1; }
        }
        if (to_u64(fields[7], &u) != 0 || u > UINT32_MAX) { set_err(err, errlen, "line %u: bad fault_id", line_no); return -1; }
        f.fault_id = (uint32_t)u;
        f.order = n;
        frames[n++] = f;
    }
    if (ferror(fp)) { set_err(err, errlen, "read error"); return -1; }
    cg_scenario_sort(frames, n);
    *count = n;
    return 0;
}
