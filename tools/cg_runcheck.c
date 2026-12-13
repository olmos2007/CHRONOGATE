/* cg_runcheck - decides whether a run directory is COMPLETE and seals it with manifest.json.
 * Portable C (host and QNX target): no Python needed on the target.
 *
 *   cg_runcheck RUN_DIR [--host] [--expect-anomalies N]           seal: write manifest.json once
 *   cg_runcheck --verify RUN_DIR [--host] [--expect-anomalies N]  verify a sealed run, write nothing
 *
 * Seal refuses to run if manifest.json already exists: a second call must never re-seal files that
 * were edited after the first one (Swiss-clock P0-02). Verify requires a manifest of the current
 * schema with status COMPLETE, the same run_id and mode, an entry for every expected file and no
 * other, and every file's size, SHA-256 and row count equal to the manifest; then it repeats all
 * the checks below. The hashes prove consistency with the stored manifest only - not who wrote
 * the manifest (no signature).
 *
 * A run is COMPLETE only if: both summaries exist, have the expected schema and mode, report
 * COMPLETE and the same run_id; config.conf / scenario.csv hashes match the summaries; every CSV
 * has the exact header, the expected column count in every row, the run_id in every row and ends
 * with a newline; row counts match what the processes say they wrote; server and client frame
 * counts agree; one ACCEPT event per accepted frame; exactly one session; the window ledger holds
 * (windows.csv: one row per closed window, unique (session, group, window_id), status and reason
 * counts equal to the server summary, exactly one outcome event in events.csv per window with the
 * same close reason and a type matching the status - Swiss-clock P0-04).
 * Exit code: 0 COMPLETE (verified), 1 INCOMPLETE / rejected, 2 usage. Seal writes the manifest in
 * both cases (status COMPLETE or INCOMPLETE with reasons). */
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "cg_config.h"
#include "cg_runio.h"
#include "cg_sha256.h"
#include "cg_summary.h"
#include "cg_types.h"

#define MAX_KEYS 128
#define MANIFEST_SCHEMA "chronogate.run_manifest/2"
#define MAX_VAL 256

typedef struct {
    char key[64];
    char val[MAX_VAL];
    int  kind;            /* JV_STRING, JV_ARRAY or JV_LITERAL (number, true, false, null) */
} kv_t;

enum { JV_STRING = 0, JV_ARRAY, JV_LITERAL };

typedef struct {
    kv_t kv[MAX_KEYS];
    int n;
    int ok;
} jobj_t;

typedef struct {
    const char *name;
    int required;
    int present;
    uint64_t bytes;
    uint64_t rows;
    char sha[CG_SHA256_HEX];
} file_info_t;

static cg_reasons_t g_reasons;
static char g_reason_buf[CG_REASONS_MAX][160];

static void fail(const char *fmt, const char *a, const char *b)
{
    if (g_reasons.n >= CG_REASONS_MAX) return;
    (void)snprintf(g_reason_buf[g_reasons.n], sizeof(g_reason_buf[0]), fmt, a != NULL ? a : "", b != NULL ? b : "");
    cg_reasons_add(&g_reasons, g_reason_buf[g_reasons.n]);
}

/* ---------------- minimal JSON (flat objects written by cg_summary.c) ---------------- */

static const char *ws(const char *p) { while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') ++p; return p; }

static const char *parse_string(const char *p, char *out, size_t n)
{
    size_t k = 0;
    if (*p != '"') return NULL;
    ++p;
    while (*p != '\0' && *p != '"') {
        char c = *p++;
        if (c == '\\') {
            c = *p++;
            if (c == 'u') { /* only \u00XX is produced by our writer */
                unsigned v = 0;
                for (int i = 0; i < 4; ++i, ++p) {
                    const char h = *p;
                    v = v * 16u + (unsigned)(h >= '0' && h <= '9' ? h - '0' : (h | 0x20) - 'a' + 10);
                }
                c = (char)v;
            } else if (c != '"' && c != '\\' && c != '/') {
                return NULL;
            }
        }
        if (k + 1u < n) out[k++] = c;
    }
    if (*p != '"') return NULL;
    out[k] = '\0';
    return p + 1;
}

/* Validation contract J1 (docs/validation_contract.md): an unsigned decimal integer is "0" or a
 * digit 1-9 followed by digits, no sign, space, point or exponent, and fits in 64 bits. */
static int canonical_u64(const char *s, uint64_t *v)
{
    char *end = NULL;
    if (s == NULL || s[0] < '0' || s[0] > '9' || (s[0] == '0' && s[1] != '\0')) return -1;
    for (const char *q = s; *q != '\0'; ++q) if (*q < '0' || *q > '9') return -1;
    errno = 0;
    *v = (uint64_t)strtoull(s, &end, 10);
    return (errno == 0 && end != NULL && *end == '\0') ? 0 : -1;
}

/* Signed: "0" or an optional '-' and a digit 1-9 followed by digits, within int64. */
static int canonical_i64(const char *s)
{
    char *end = NULL;
    const char *d = s != NULL && s[0] == '-' ? s + 1 : s;
    if (d == NULL || d[0] < '1' || d[0] > '9') return s != NULL && strcmp(s, "0") == 0 ? 0 : -1;
    for (const char *q = d; *q != '\0'; ++q) if (*q < '0' || *q > '9') return -1;
    errno = 0;
    (void)strtoll(s, &end, 10);
    return (errno == 0 && end != NULL && *end == '\0') ? 0 : -1;
}

static const char *skip_value(const char *p, char *out, size_t n, int *kind)
{
    *kind = JV_LITERAL;
    if (*p == '"') { *kind = JV_STRING; return parse_string(p, out, n); }
    if (*p == '[') {
        *kind = JV_ARRAY;
        int depth = 0;
        const char *start = p;
        do {
            if (*p == '"') { char tmp[MAX_VAL]; p = parse_string(p, tmp, sizeof(tmp)); if (p == NULL) return NULL; continue; }
            if (*p == '[') depth++;
            if (*p == ']') depth--;
            ++p;
        } while (depth > 0 && *p != '\0');
        (void)snprintf(out, n, "%.*s", (int)(p - start), start);
        return depth == 0 ? p : NULL;
    }
    {
        size_t k = 0;
        while (*p != '\0' && *p != ',' && *p != '}' && *p != '\n') {
            if (k + 1u < n) out[k++] = *p;
            ++p;
        }
        while (k > 0u && out[k - 1u] == ' ') --k;
        out[k] = '\0';
        return k > 0u ? p : NULL;
    }
}

static void load_json(const char *path, jobj_t *o)
{
    char buf[16384];
    size_t n;
    const char *p;
    FILE *fp = fopen(path, "rb");
    o->n = 0;
    o->ok = 0;
    if (fp == NULL) return;
    n = fread(buf, 1, sizeof(buf) - 1u, fp);
    if (ferror(fp) || !feof(fp) || memchr(buf, 0, n) != NULL) { (void)fclose(fp); return; }
    (void)fclose(fp);
    buf[n] = '\0';
    p = ws(buf);
    if (*p++ != '{') return;
    for (;;) {
        p = ws(p);
        if (*p == '}') { o->ok = *ws(p + 1) == '\0'; return; }
        if (o->n >= MAX_KEYS) return;
        p = parse_string(p, o->kv[o->n].key, sizeof(o->kv[0].key));
        if (p == NULL) return;
        for (int i = 0; i < o->n; ++i) if (strcmp(o->kv[i].key, o->kv[o->n].key) == 0) return;
        p = ws(p);
        if (*p++ != ':') return;
        p = skip_value(ws(p), o->kv[o->n].val, sizeof(o->kv[0].val), &o->kv[o->n].kind);
        if (p == NULL) return;
        if (o->kv[o->n].kind == JV_LITERAL) { /* J1: true, false, null or a canonical unsigned integer */
            uint64_t v = 0;
            const char *lit = o->kv[o->n].val;
            if (strcmp(lit, "true") != 0 && strcmp(lit, "false") != 0 && strcmp(lit, "null") != 0 &&
                canonical_u64(lit, &v) != 0) return;
        }
        o->n++;
        p = ws(p);
        if (*p == ',') { ++p; if (*ws(p) == '}') return; continue; }
        if (*p == '}') { o->ok = *ws(p + 1) == '\0'; return; }
        return;
    }
}


/* J2: a counter is a JSON number (not a string, not null) in canonical unsigned form. */
static int get_u64(const jobj_t *o, const char *k, uint64_t *v)
{
    for (int i = 0; i < o->n; ++i) {
        if (strcmp(o->kv[i].key, k) == 0)
            return o->kv[i].kind == JV_LITERAL ? canonical_u64(o->kv[i].val, v) : -1;
    }
    return -1;
}

/* J2: identity fields are JSON strings. */
static const char *get_str(const jobj_t *o, const char *k)
{
    for (int i = 0; i < o->n; ++i) {
        if (strcmp(o->kv[i].key, k) == 0) return o->kv[i].kind == JV_STRING ? o->kv[i].val : NULL;
    }
    return NULL;
}

static uint64_t need_u64(const jobj_t *o, const char *who, const char *k)
{
    uint64_t v = 0;
    if (get_u64(o, k, &v) != 0) fail("%s: missing or invalid '%s'", who, k);
    return v;
}

/* J2 (docs/validation_contract.md): these counters must be present as canonical JSON integers. */
static const char *const k_server_counters[] = {
    "sessions", "batches", "busy_batches", "frames_received", "frames_accepted", "frames_rejected", "events_total",
    "anomalies_total", "log_events_written", "log_batches_written", "log_events_dropped", "log_batches_dropped",
    "log_windows_written", "log_windows_dropped", "windows_closed", "samples_evicted", "ledger_merges",
    "ref_contract_violations"
};
static const char *const k_client_counters[] = {
    "frames_planned", "frames_sent", "frames_accepted", "frames_rejected", "batches", "batch_attempts", "busy_replies",
    "retry_attempts", "dropped_batches", "skipped_operations", "failed_operations"
};

static void check_required_counters(const jobj_t *srv, const jobj_t *cli)
{
    char key[64];
    uint64_t v = 0;
    for (size_t i = 0; i < sizeof(k_server_counters) / sizeof(k_server_counters[0]); ++i)
        (void)need_u64(srv, "server", k_server_counters[i]);
    for (size_t i = 0; i < sizeof(k_client_counters) / sizeof(k_client_counters[0]); ++i)
        (void)need_u64(cli, "client", k_client_counters[i]);
    for (uint32_t k = 0; k < CG_LOSS_REASONS; ++k) {
        (void)snprintf(key, sizeof(key), "samples_lost_%s", cg_loss_reason_name(k));
        if (get_u64(srv, key, &v) != 0) fail("server: missing or invalid '%s'", key, NULL);
    }
}

/* ---------------- CSV ---------------- */

/* Splits a CSV line (no quoting is produced by our writers) in place; returns the field count. */
static int split(char *line, char **f, int max)
{
    int n = 0;
    char *p = line;
    while (n < max) {
        f[n++] = p;
        p = strchr(p, ',');
        if (p == NULL) break;
        *p++ = '\0';
    }
    return n;
}

static int parse_u64_str(const char *s, uint64_t *v)
{
    return canonical_u64(s, v);
}

static int name_index(const char *name, const char *(*fn)(uint32_t), uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i) if (strcmp(fn(i), name) == 0) return (int)i;
    return -1;
}

typedef struct {
    uint64_t session, group, window_id;
    int status, reason;
    int outcomes;
    uint64_t outcome_value;   /* expected value of the outcome event: skew_ns, or missing members */
    /* V3.3 WINDOW_MEMBER events: the selection, re-measured here independently of the core */
    uint64_t ref_source, ref_ns, ref_seq, ref_boot, matched, skew, lower, upper;
    int skew_valid;
    uint32_t nsel, seen_mask;
    uint64_t tmin, tmax, lomax, himin, hmax, lmin, u;   /* u = max over i != j of (h_i - l_j) */
    const cg_group_config_t *gc;
} win_row_t;

static int win_cmp(const void *a, const void *b)
{
    const win_row_t *x = (const win_row_t *)a;
    const win_row_t *y = (const win_row_t *)b;
    if (x->session != y->session) return x->session < y->session ? -1 : 1;
    if (x->group != y->group) return x->group < y->group ? -1 : 1;
    if (x->window_id != y->window_id) return x->window_id < y->window_id ? -1 : 1;
    return 0;
}

static int outcome_status(const char *type)
{
    if (strcmp(type, "ALIGN_OK") == 0) return CG_WSTATUS_OK;
    if (strcmp(type, "SKEW_EXCEEDED") == 0) return CG_WSTATUS_SKEW_EXCEEDED;
    if (strcmp(type, "SKEW_UNCERTAIN") == 0) return CG_WSTATUS_SKEW_UNCERTAIN;
    if (strcmp(type, "ALIGN_INCOMPLETE") == 0) return CG_WSTATUS_INCOMPLETE;
    if (strcmp(type, "WINDOW_ABORTED") == 0) return CG_WSTATUS_ABORTED;
    return -1;
}

/* Window rows contain evidence, not only counters. Check local semantic invariants
 * even if a manifest has not been created yet. Mirrored in check_window_ledger(). */
static int window_fields_valid(char **f, int status, int reason)
{
    uint64_t created, closed, members, matched, pressure, nom, lower, upper, flags;
    uint64_t value;
    int evidence, verdict;
    /* V3.3 evidence (docs/protocol.md "Window evidence and verdict"): the verdict follows from
     * status and evidence only, pressure from the flags, COMPLETE iff no flag, ABORTED -> UNKNOWN. */
    evidence = name_index(f[18], cg_evidence_name, CG_EVIDENCE_COUNT);
    verdict = name_index(f[19], cg_verdict_name, CG_VERDICT_COUNT);
    if (evidence < 0 || verdict < 0 || parse_u64_str(f[20], &flags) != 0 || flags > CG_EVF_ALL) return 0;
    if ((uint32_t)verdict != cg_window_verdict((uint32_t)status, (uint32_t)evidence)) return 0;
    if (parse_u64_str(f[17], &pressure) != 0 || pressure != ((flags & (CG_EVF_LOSS | CG_EVF_CONTRACT)) != 0u)) return 0;
    if (status == CG_WSTATUS_ABORTED) {
        if (evidence != CG_EVIDENCE_UNKNOWN || flags != 0u) return 0;
    } else if ((evidence == CG_EVIDENCE_COMPLETE) != (flags == 0u) || evidence == CG_EVIDENCE_UNKNOWN) {
        return 0;
    }
    if ((flags & CG_EVF_EARLY_CLOSE) && reason != CG_CLOSE_OVERFLOW && reason != CG_CLOSE_DISCONNECT) return 0;
    for (unsigned i = 4; i <= 7; ++i)
        if (parse_u64_str(f[i], &value) != 0) return 0;
    if (parse_u64_str(f[8], &created) != 0 || parse_u64_str(f[9], &closed) != 0 || closed < created ||
        parse_u64_str(f[12], &members) != 0 || members == 0 || members > CG_MAX_GROUP_MEMBERS ||
        parse_u64_str(f[13], &matched) != 0 || matched > members ||
        parse_u64_str(f[17], &pressure) != 0 || pressure > 1) return 0;
    if (status == CG_WSTATUS_ABORTED)
        return reason == CG_CLOSE_RESTART && matched == 0 && pressure == 0 && !*f[14] && !*f[15] && !*f[16];
    if (reason == CG_CLOSE_RESTART) return 0;
    if (status == CG_WSTATUS_INCOMPLETE)
        return matched < members && !*f[14] && !*f[15] && !*f[16];
    return matched == members && parse_u64_str(f[14], &nom) == 0 &&
        parse_u64_str(f[15], &lower) == 0 && parse_u64_str(f[16], &upper) == 0 && lower <= nom && nom <= upper;
}

/* Window ledger: windows.csv against the server summary and events.csv. */
/* S32-02: the measurement must follow from the row's own bounds and the group's sealed
 * configuration: reference and member count, OK iff upper <= max_skew, SKEW_EXCEEDED iff
 * lower > max_skew, SKEW_UNCERTAIN otherwise. */
static int window_matches_config(char **f, int status, const cg_config_t *cfg)
{
    uint64_t group = 0, ref = 0, members = 0, lower = 0, upper = 0;
    const cg_group_config_t *gc = NULL;
    if (parse_u64_str(f[2], &group) != 0 || parse_u64_str(f[4], &ref) != 0 || parse_u64_str(f[12], &members) != 0) return 0;
    for (uint32_t i = 0; i < cfg->group_count; ++i) if (cfg->groups[i].id == group) gc = &cfg->groups[i];
    if (gc == NULL || gc->reference_source != ref || gc->member_count != members) return 0;
    if (status == CG_WSTATUS_ABORTED || status == CG_WSTATUS_INCOMPLETE) return 1;
    if (parse_u64_str(f[15], &lower) != 0 || parse_u64_str(f[16], &upper) != 0) return 0;
    if (status == CG_WSTATUS_OK) return upper <= gc->max_skew_ns;
    if (status == CG_WSTATUS_SKEW_EXCEEDED) return lower > gc->max_skew_ns;
    return lower <= gc->max_skew_ns && upper > gc->max_skew_ns;
}

/* One WINDOW_MEMBER event (V3.3): reference first, then distinct group members, all before the
 * outcome; value = |capture - reference|. The bounds are accumulated with a different method from the
 * core's (running max/min instead of the two largest / smallest ends). */
static int add_selected(win_row_t *r, char **f)
{
    uint64_t src = 0, seq = 0, boot = 0, t = 0, unc = 0, ref = 0, value = 0, lo, hi;
    uint32_t bit = 0;
    if (r->outcomes != 0 || r->gc == NULL) return 0;
    if (parse_u64_str(f[4], &src) != 0 || parse_u64_str(f[8], &seq) != 0 || parse_u64_str(f[7], &boot) != 0 ||
        parse_u64_str(f[10], &t) != 0 || parse_u64_str(f[13], &unc) != 0 || parse_u64_str(f[15], &ref) != 0 ||
        parse_u64_str(f[16], &value) != 0 || strcmp(f[12], "1") != 0) return 0;
    if (ref != r->ref_ns || value != (t > ref ? t - ref : ref - t)) return 0;
    if (r->nsel == 0u) {
        if (src != r->ref_source || t != r->ref_ns || seq != r->ref_seq || boot != r->ref_boot) return 0;
    } else {
        uint32_t k = 0;
        while (k < r->gc->member_count && r->gc->member_source[k] != src) k++;
        if (k == r->gc->member_count || value > r->gc->member_tolerance_ns[k]) return 0;
        bit = 1u << k;
        if (r->seen_mask & bit) return 0;
        r->seen_mask |= bit;
    }
    lo = t > unc ? t - unc : 0u;
    hi = t > UINT64_MAX - unc ? UINT64_MAX : t + unc;
    if (r->nsel == 0u) {
        r->tmin = r->tmax = t;
        r->lomax = r->lmin = lo;
        r->himin = r->hmax = hi;
        r->u = 0;
    } else {
        const uint64_t a = hi - (r->lmin < hi ? r->lmin : hi);      /* new sample high, earlier low */
        const uint64_t b = r->hmax - (lo < r->hmax ? lo : r->hmax);  /* earlier high, new sample low */
        if (a > r->u) r->u = a;
        if (b > r->u) r->u = b;
        if (t < r->tmin) r->tmin = t;
        if (t > r->tmax) r->tmax = t;
        if (lo > r->lomax) r->lomax = lo;
        if (lo < r->lmin) r->lmin = lo;
        if (hi < r->himin) r->himin = hi;
        if (hi > r->hmax) r->hmax = hi;
    }
    r->nsel++;
    return 1;
}

static int selection_matches(const win_row_t *r)
{
    if (r->status == CG_WSTATUS_ABORTED) return r->nsel == 0u;
    if (r->nsel != r->matched + 1u) return 0;
    if (r->status == CG_WSTATUS_INCOMPLETE) return 1;
    return r->skew_valid && r->skew == r->tmax - r->tmin && r->upper == r->u &&
           r->lower == (r->lomax > r->himin ? r->lomax - r->himin : 0u);
}

static void check_window_ledger(const char *dir, const jobj_t *srv, uint64_t rows, const cg_config_t *cfg)
{
    char path[600];
    char line[2048];
    char *f[24];
    FILE *fp;
    win_row_t *w = NULL;
    uint64_t n = 0;
    uint64_t by_status[CG_WSTATUS_COUNT] = { 0 };
    uint64_t by_reason[CG_CLOSE_COUNT] = { 0 };
    uint64_t by_evidence[CG_EVIDENCE_COUNT] = { 0 };
    uint64_t by_verdict[CG_VERDICT_COUNT] = { 0 };
    int bad = 0;

    if (rows > UINT64_C(10000000)) { fail("windows.csv: too many rows", NULL, NULL); return; }
    if (rows > 0u) {
        w = (win_row_t *)calloc((size_t)rows, sizeof(*w));
        if (w == NULL) { fail("windows.csv: out of memory", NULL, NULL); return; }
    }
    if (cg_path_join(path, sizeof(path), dir, "windows.csv") != 0 || (fp = fopen(path, "rb")) == NULL) {
        free(w);
        return;
    }
    if (fgets(line, sizeof(line), fp) == NULL) bad = 1; /* header, checked by check_csv */
    while (!bad && fgets(line, sizeof(line), fp) != NULL && n < rows) {
        win_row_t *r = &w[n];
        line[strcspn(line, "\n")] = '\0';
        if (split(line, f, 24) != 21 || parse_u64_str(f[1], &r->session) != 0 || parse_u64_str(f[2], &r->group) != 0 ||
            parse_u64_str(f[3], &r->window_id) != 0 || r->window_id == 0u) {
            fail("windows.csv: malformed row", NULL, NULL);
            bad = 1;
            break;
        }
        r->status = name_index(f[10], cg_window_status_name, CG_WSTATUS_COUNT);
        r->reason = name_index(f[11], cg_close_reason_name, CG_CLOSE_COUNT);
        if (r->status < 0 || r->reason < 0) { fail("windows.csv: unknown status or close reason", NULL, NULL); bad = 1; break; }
        if (r->session == 0u || r->group == 0u || !window_fields_valid(f, r->status, r->reason)) {
            fail("windows.csv: inconsistent window fields", NULL, NULL); bad = 1; break;
        }
        if (cfg == NULL || !window_matches_config(f, r->status, cfg)) {
            fail("windows.csv: status contradicts the bounds and the group's max_skew, reference or members", NULL, NULL);
            bad = 1; break;
        }
        {
            uint64_t members = 0, matched = 0, skew = 0;
            (void)parse_u64_str(f[12], &members);
            (void)parse_u64_str(f[13], &matched);
            (void)parse_u64_str(f[4], &r->ref_source);
            (void)parse_u64_str(f[5], &r->ref_ns);
            (void)parse_u64_str(f[6], &r->ref_seq);
            (void)parse_u64_str(f[7], &r->ref_boot);
            r->matched = matched;
            r->skew_valid = f[14][0] != '\0' && parse_u64_str(f[14], &r->skew) == 0 &&
                            parse_u64_str(f[15], &r->lower) == 0 && parse_u64_str(f[16], &r->upper) == 0;
            for (uint32_t g = 0; g < cfg->group_count; ++g) if (cfg->groups[g].id == r->group) r->gc = &cfg->groups[g];
            if (r->status == CG_WSTATUS_INCOMPLETE) r->outcome_value = members - matched;
            else if (r->status != CG_WSTATUS_ABORTED && parse_u64_str(f[14], &skew) == 0) r->outcome_value = skew;
            else r->outcome_value = 0;
        }
        by_status[r->status]++;
        by_reason[r->reason]++;
        by_evidence[name_index(f[18], cg_evidence_name, CG_EVIDENCE_COUNT)]++; /* validated above */
        by_verdict[name_index(f[19], cg_verdict_name, CG_VERDICT_COUNT)]++;
        n++;
    }
    (void)fclose(fp);
    if (!bad) {
        uint64_t closed = 0;
        if (n != rows) fail("windows.csv: rows changed while reading", NULL, NULL);
        if (get_u64(srv, "windows_closed", &closed) != 0 || closed != n) fail("windows.csv rows != windows_closed", NULL, NULL);
        for (uint32_t k = 0; k < (uint32_t)CG_WSTATUS_COUNT; ++k) {
            char key[64];
            uint64_t v = 0;
            (void)snprintf(key, sizeof(key), "windows_status_%s", cg_window_status_name(k));
            if (get_u64(srv, key, &v) != 0 || v != by_status[k]) fail("windows.csv: %s differs from the server summary", key, NULL);
        }
        for (uint32_t k = 0; k < (uint32_t)CG_CLOSE_COUNT; ++k) {
            char key[64];
            uint64_t v = 0;
            (void)snprintf(key, sizeof(key), "windows_reason_%s", cg_close_reason_name(k));
            if (get_u64(srv, key, &v) != 0 || v != by_reason[k]) fail("windows.csv: %s differs from the server summary", key, NULL);
        }
        for (uint32_t k = 0; k < (uint32_t)CG_EVIDENCE_COUNT; ++k) {
            char key[64];
            uint64_t v = 0;
            (void)snprintf(key, sizeof(key), "windows_evidence_%s", cg_evidence_name(k));
            if (get_u64(srv, key, &v) != 0 || v != by_evidence[k]) fail("windows.csv: %s differs from the server summary", key, NULL);
        }
        for (uint32_t k = 0; k < (uint32_t)CG_VERDICT_COUNT; ++k) {
            char key[64];
            uint64_t v = 0;
            (void)snprintf(key, sizeof(key), "windows_verdict_%s", cg_verdict_name(k));
            if (get_u64(srv, key, &v) != 0 || v != by_verdict[k]) fail("windows.csv: %s differs from the server summary", key, NULL);
        }
        if (n > 0u) qsort(w, (size_t)n, sizeof(*w), win_cmp);
        for (uint64_t i = 1; i < n; ++i) {
            if (win_cmp(&w[i - 1u], &w[i]) == 0) { fail("windows.csv: duplicate (session, group, window_id)", NULL, NULL); bad = 1; break; }
        }
    }
    /* one outcome event per window, same reason, type matching the status */
    if (!bad && cg_path_join(path, sizeof(path), dir, "events.csv") == 0 && (fp = fopen(path, "rb")) != NULL) {
        if (fgets(line, sizeof(line), fp) == NULL) bad = 1; /* header */
        while (!bad && fgets(line, sizeof(line), fp) != NULL) {
            win_row_t key;
            win_row_t *hit;
            int st;
            line[strcspn(line, "\n")] = '\0';
            if (split(line, f, 24) != 19) break; /* reported by check_csv */
            st = outcome_status(f[3]);
            if (f[17][0] == '\0') {
                if (f[18][0] != '\0' || st >= 0) { fail("events.csv: invalid missing window reference", NULL, NULL); bad = 1; }
                continue;
            }
            memset(&key, 0, sizeof(key));
            if (parse_u64_str(f[1], &key.session) != 0 || parse_u64_str(f[5], &key.group) != 0 ||
                parse_u64_str(f[17], &key.window_id) != 0) {
                fail("events.csv: malformed window reference", NULL, NULL);
                bad = 1;
                break;
            }
            hit = n > 0u ? (win_row_t *)bsearch(&key, w, (size_t)n, sizeof(*w), win_cmp) : NULL;
            if (hit == NULL) { fail("events.csv: outcome event for a window not in windows.csv", NULL, NULL); bad = 1; break; }
            if (strcmp(f[3], "WINDOW_MEMBER") == 0 && !add_selected(hit, f)) {
                fail("events.csv: WINDOW_MEMBER inconsistent with its window (order, source, reference or distance)", NULL, NULL);
                bad = 1;
                break;
            }
            if (st >= 0) hit->outcomes++;
            if (st >= 0 && st != CG_WSTATUS_ABORTED) {
                uint64_t value = 0;
                if (parse_u64_str(f[16], &value) != 0 || value != hit->outcome_value) {
                    fail("events.csv: outcome event value differs from the window's skew / missing members", NULL, NULL);
                    bad = 1;
                    break;
                }
            }
            if ((st >= 0 && hit->status != st) || strcmp(f[18], cg_close_reason_name((uint32_t)hit->reason)) != 0) {
                fail("events.csv: outcome event disagrees with windows.csv", NULL, NULL);
                bad = 1;
                break;
            }
        }
        (void)fclose(fp);
        for (uint64_t i = 0; !bad && i < n; ++i) {
            if (w[i].outcomes != 1) { fail("events.csv: a window has no or several outcome events", NULL, NULL); bad = 1; }
            else if (!selection_matches(&w[i])) {
                fail("events.csv: the WINDOW_MEMBER selection does not reproduce the window's count, skew or bounds", NULL, NULL);
                bad = 1;
            }
        }
    }
    free(w);
}

typedef struct { uint64_t request_id, attempt; } req_key_t;

static int req_cmp(const void *a, const void *b)
{
    const req_key_t *x = (const req_key_t *)a;
    const req_key_t *y = (const req_key_t *)b;
    if (x->request_id != y->request_id) return x->request_id < y->request_id ? -1 : 1;
    if (x->attempt != y->attempt) return x->attempt < y->attempt ? -1 : 1;
    return 0;
}

/* C2: (request_id, attempt) is the correlation key of batches.csv and ipc.csv: unique, both >= 1. */
/* R32-02: a retry is a sent attempt after the first, a BUSY reply is counted when received.
 * retry_attempts <= busy_replies; every attempt is a first attempt of a batch or a retry; on a COMPLETE
 * client every BUSY reply was followed by a retry or by giving the batch up. */
static void check_client_attempts(const jobj_t *cli, int complete)
{
    uint64_t batches = 0, attempts = 0, busy = 0, retries = 0, dropped = 0;
    if (get_u64(cli, "batches", &batches) != 0 || get_u64(cli, "batch_attempts", &attempts) != 0 ||
        get_u64(cli, "busy_replies", &busy) != 0 || get_u64(cli, "retry_attempts", &retries) != 0 ||
        get_u64(cli, "dropped_batches", &dropped) != 0) return; /* reported as missing counters */
    if (retries > busy || retries > attempts || attempts - retries > batches)
        fail("client: batch_attempts, retry_attempts and busy_replies are inconsistent", NULL, NULL);
    else if (complete && (dropped > busy || busy - dropped != retries))
        fail("client: busy_replies != retry_attempts + dropped_batches", NULL, NULL);
    if (complete) {
        uint64_t skipped = 0, failed = 0;
        const char *o = get_str(cli, "outcome");
        if (get_u64(cli, "skipped_operations", &skipped) == 0 && get_u64(cli, "failed_operations", &failed) == 0 &&
            (skipped != 0u || failed != 0u || o == NULL || strcmp(o, "COMPLETE") != 0))
            fail("client: COMPLETE with a skipped or failed operation, or another automaton outcome", NULL, NULL);
    }
}

/* rows of a CSV file whose column col equals value (QNX ipc.csv: BUSY replies) */
static uint64_t count_column_value(const char *dir, const char *name, int col, const char *value, int columns)
{
    char path[600];
    char line[2048];
    char *f[32];
    uint64_t n = 0;
    FILE *fp;
    if (cg_path_join(path, sizeof(path), dir, name) != 0 || (fp = fopen(path, "rb")) == NULL) return 0;
    if (fgets(line, sizeof(line), fp) != NULL) {
        while (fgets(line, sizeof(line), fp) != NULL) {
            line[strcspn(line, "\n")] = '\0';
            if (split(line, f, 32) == columns && strcmp(f[col], value) == 0) n++;
        }
    }
    (void)fclose(fp);
    return n;
}

static void check_request_keys(const char *dir, const char *name, int col_req, int col_att, int columns)
{
    char path[600];
    char line[2048];
    char *f[32];
    req_key_t *keys = NULL;
    size_t n = 0, cap = 0;
    FILE *fp;
    if (cg_path_join(path, sizeof(path), dir, name) != 0 || (fp = fopen(path, "rb")) == NULL) return;
    if (fgets(line, sizeof(line), fp) == NULL) { (void)fclose(fp); return; }
    while (fgets(line, sizeof(line), fp) != NULL) {
        req_key_t k;
        line[strcspn(line, "\n")] = '\0';
        if (split(line, f, 32) != columns || parse_u64_str(f[col_req], &k.request_id) != 0 ||
            parse_u64_str(f[col_att], &k.attempt) != 0) break; /* reported by check_csv */
        if (k.request_id == 0u || k.attempt == 0u) { fail("%s: request_id and attempt must be >= 1", name, NULL); break; }
        if (n == cap) {
            req_key_t *grown;
            cap = cap ? cap * 2u : 1024u;
            grown = (req_key_t *)realloc(keys, cap * sizeof(*keys));
            if (grown == NULL) { fail("%s: out of memory", name, NULL); break; }
            keys = grown;
        }
        keys[n++] = k;
    }
    (void)fclose(fp);
    if (n > 0u) qsort(keys, n, sizeof(*keys), req_cmp);
    for (size_t i = 1; i < n; ++i) {
        if (req_cmp(&keys[i - 1u], &keys[i]) == 0) { fail("%s: (request_id, attempt) is not unique", name, NULL); break; }
    }
    free(keys);
}

/* Validation contract C1 (docs/validation_contract.md): one type code per column.
 *   r run_id   u unsigned   U optional unsigned   i signed   I optional signed   b 0 or 1
 *   E event type name   C close reason or empty   t text checked elsewhere (window ledger) */
static int field_ok(char code, const char *v)
{
    uint64_t x = 0;
    switch (code) {
    case 'r': case 't': return 1;
    case 'u': return canonical_u64(v, &x) == 0;
    case 'U': return *v == '\0' || canonical_u64(v, &x) == 0;
    case 'i': return canonical_i64(v) == 0;
    case 'I': return *v == '\0' || canonical_i64(v) == 0;
    case 'b': return strcmp(v, "0") == 0 || strcmp(v, "1") == 0;
    case 'E': return cg_event_from_name(v) >= 0;
    case 'C': return *v == '\0' || name_index(v, cg_close_reason_name, CG_CLOSE_COUNT) >= 0;
    default: return 0;
    }
}

/* Counts data rows; checks header, column count, run_id in column 1 (unless run_id is NULL), every
 * field's type and the final newline. */
static int check_csv(const char *dir, file_info_t *fi, const char *header, int columns, const char *run_id,
                     uint64_t *accept_rows, int host, const char *types)
{
    char path[600];
    char line[2048];
    FILE *fp;
    uint64_t rows = 0;
    int last_nl = 1;
    int first = 1;
    int bad = 0;
    if (cg_path_join(path, sizeof(path), dir, fi->name) != 0) { fail("%s: path too long", fi->name, NULL); return -1; }
    fp = fopen(path, "rb");
    if (fp == NULL) { fail("%s: cannot read", fi->name, NULL); return -1; }
    while (fgets(line, sizeof(line), fp) != NULL) {
        size_t len = strlen(line);
        int commas = 0;
        last_nl = len > 0u && line[len - 1u] == '\n';
        if (!last_nl && !feof(fp)) { fail("%s: over-long row", fi->name, NULL); bad = 1; break; }
        if (last_nl) line[--len] = '\0';
        if (first) {
            first = 0;
            if (strcmp(line, header) != 0) { fail("%s: unexpected header", fi->name, NULL); bad = 1; break; }
            continue;
        }
        for (size_t i = 0; i < len; ++i) commas += line[i] == ',';
        if (commas + 1 != columns) { fail("%s: row with a wrong column count", fi->name, NULL); bad = 1; break; }
        if (run_id != NULL && (strncmp(line, run_id, strlen(run_id)) != 0 || line[strlen(run_id)] != ',')) {
            fail("%s: row with another run_id", fi->name, NULL);
            bad = 1;
            break;
        }
        {
            char copy[2048];
            char *fields[32];
            int nf;
            (void)snprintf(copy, sizeof(copy), "%s", line);
            nf = split(copy, fields, 32);
            for (int k = 0; k < nf && k < columns; ++k) {
                if (!field_ok(types[k], fields[k])) {
                    fail("%s: invalid value '%s'", fi->name, fields[k]);
                    bad = 1;
                    break;
                }
            }
            if (bad) break;
        }
        if (host && strcmp(fi->name, "batches.csv") == 0) {
            char *fields[16];
            uint64_t handler = 0;
            if (split(line, fields, 16) != 16 || parse_u64_str(fields[11], &handler) != 0 || handler != 0u) {
                fail("host run with invalid or non-zero handler_ns", NULL, NULL); bad = 1; break;
            }
        }
        if (accept_rows != NULL && strstr(line, ",ACCEPT,") != NULL) (*accept_rows)++;
        rows++;
    }
    if (ferror(fp)) { fail("%s: read error", fi->name, NULL); bad = 1; }
    (void)fclose(fp);
    if (first) { fail("%s: empty file", fi->name, NULL); bad = 1; }
    if (!last_nl) { fail("%s: last line is truncated", fi->name, NULL); bad = 1; }
    fi->rows = rows;
    return bad ? -1 : 0;
}

static void usage(void)
{
    fprintf(stderr, "usage: cg_runcheck [--verify] RUN_DIR [--host] [--expect-anomalies N]\n");
}

/* Verify mode: the manifest against the files (sizes, hashes, the exact file set). */
static void verify_manifest(const jobj_t *man, const file_info_t *files, size_t nfiles, int host, const char *run_id)
{
    const char *mode = host ? "host" : "qnx";
    if (!man->ok) { fail("manifest.json is missing or not valid JSON", NULL, NULL); return; }
    if (get_str(man, "schema") == NULL || strcmp(get_str(man, "schema"), MANIFEST_SCHEMA) != 0) fail("manifest schema is not %s", MANIFEST_SCHEMA, NULL);
    if (get_str(man, "status") == NULL || strcmp(get_str(man, "status"), "COMPLETE") != 0) fail("manifest status is not COMPLETE", NULL, NULL);
    if (get_str(man, "mode") == NULL || strcmp(get_str(man, "mode"), mode) != 0) fail("manifest mode is not %s", mode, NULL);
    if (run_id == NULL || get_str(man, "run_id") == NULL || strcmp(get_str(man, "run_id"), run_id) != 0) fail("manifest run_id differs from the summaries", NULL, NULL);
    /* only expected files may be listed */
    for (int k = 0; k < man->n; ++k) {
        const char *key = man->kv[k].key;
        int known = 0;
        if (strncmp(key, "file.", 5) != 0) continue;
        for (size_t i = 0; i < nfiles; ++i) {
            const size_t len = strlen(files[i].name);
            if (strncmp(key + 5, files[i].name, len) == 0 && key[5 + len] == '.' && files[i].required) known = 1;
        }
        if (!known) fail("manifest lists an unexpected entry %s", key, NULL);
    }
    for (size_t i = 0; i < nfiles; ++i) {
        char k[96];
        const char *sha;
        uint64_t bytes = 0;
        if (!files[i].required) continue;
        (void)snprintf(k, sizeof(k), "file.%s.sha256", files[i].name);
        sha = get_str(man, k);
        (void)snprintf(k, sizeof(k), "file.%s.bytes", files[i].name);
        if (sha == NULL || get_u64(man, k, &bytes) != 0) { fail("manifest has no entry for %s", files[i].name, NULL); continue; }
        if (!files[i].present) continue; /* reported already */
        if (bytes != files[i].bytes) fail("%s: size differs from the manifest", files[i].name, NULL);
        if (strcmp(sha, files[i].sha) != 0) fail("%s: SHA-256 differs from the manifest", files[i].name, NULL);
    }
}

static void verify_rows(const jobj_t *man, const file_info_t *files, size_t nfiles)
{
    for (size_t i = 0; i < nfiles; ++i) {
        char k[96];
        uint64_t rows = 0;
        if (!files[i].required || !files[i].present || strstr(files[i].name, ".csv") == NULL ||
            strcmp(files[i].name, "scenario.csv") == 0) {
            continue;
        }
        (void)snprintf(k, sizeof(k), "file.%s.rows", files[i].name);
        if (get_u64(man, k, &rows) != 0 || rows != files[i].rows) fail("%s: row count differs from the manifest", files[i].name, NULL);
    }
}

int main(int argc, char **argv)
{
    const char *dir = NULL;
    int host = 0;
    int verify = 0;
    int expect_anomalies = 0;
    uint64_t anomalies_expected = 0;
    char path[600];
    jobj_t srv;
    jobj_t cli;
    jobj_t man;
    const char *run_id;
    uint64_t accept_rows = 0;
    file_info_t files[] = {
        { "config.conf", 1, 0, 0, 0, "" },        { "scenario.csv", 1, 0, 0, 0, "" },
        { "events.csv", 1, 0, 0, 0, "" },         { "batches.csv", 1, 0, 0, 0, "" },
        { "ipc.csv", 1, 0, 0, 0, "" },            { "server_summary.json", 1, 0, 0, 0, "" },
        { "client_summary.json", 1, 0, 0, 0, "" }, { "windows.csv", 1, 0, 0, 0, "" },
    };
    const size_t nfiles = sizeof(files) / sizeof(files[0]);
    const char *status;
    cg_json_t j;
    static cg_config_t cfg;
    int cfg_ok = 0;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--host") == 0) host = 1;
        else if (strcmp(argv[i], "--verify") == 0) verify = 1;
        else if (strcmp(argv[i], "--expect-anomalies") == 0 && i + 1 < argc) {
            expect_anomalies = 1;
            anomalies_expected = strtoull(argv[++i], NULL, 10);
        } else if (dir == NULL && argv[i][0] != '-') dir = argv[i];
        else { usage(); return 2; }
    }
    if (dir == NULL) { usage(); return 2; }
    if (host) {
        struct stat st;
        files[4].required = 0;
        if (cg_path_join(path, sizeof(path), dir, "ipc.csv") != 0 || lstat(path, &st) == 0)
            fail("host run with an ipc.csv: mixed artefacts", NULL, NULL);
    }

    (void)cg_path_join(path, sizeof(path), dir, "manifest.json");
    if (!verify) {
        struct stat st;
        if (lstat(path, &st) == 0) {
            fprintf(stderr, "cg_runcheck: %s already has a manifest.json; it is never rewritten (use --verify)\n", dir);
            return 1;
        }
        man.ok = 0;
        man.n = 0;
    } else {
        struct stat st;
        if (lstat(path, &st) == 0 && !S_ISREG(st.st_mode)) {
            man.ok = 0;
            man.n = 0;
        } else {
            load_json(path, &man);
        }
    }

    for (size_t i = 0; i < nfiles; ++i) {
        struct stat st;
        if (cg_path_join(path, sizeof(path), dir, files[i].name) != 0) continue;
        /* only regular files: a link to /dev/full or a FIFO would never end */
        if (lstat(path, &st) == 0 && !S_ISREG(st.st_mode)) {
            fail("%s is not a regular file", files[i].name, NULL);
            continue;
        }
        if (lstat(path, &st) == 0 && (uint64_t)st.st_size > UINT64_C(4294967296)) {
            fail("%s is larger than 4 GiB", files[i].name, NULL);
            continue;
        }
        files[i].present = cg_sha256_file(path, files[i].sha, &files[i].bytes) == 0;
        if (files[i].required && !files[i].present) fail("missing or unreadable file %s", files[i].name, NULL);
    }

    /* S32-02: the sealed configuration defines what a window's status must be */
    if (files[0].present) {
        char err[160];
        (void)cg_path_join(path, sizeof(path), dir, "config.conf");
        cfg_ok = cg_config_load(path, &cfg, err, sizeof(err)) == 0;
        if (!cfg_ok) fail("config.conf does not parse: %s", err, NULL);
    }
    (void)cg_path_join(path, sizeof(path), dir, "server_summary.json");
    srv.ok = 0; srv.n = 0;
    if (files[5].present) load_json(path, &srv);
    (void)cg_path_join(path, sizeof(path), dir, "client_summary.json");
    cli.ok = 0; cli.n = 0;
    if (files[6].present) load_json(path, &cli);
    if (!srv.ok) fail("server_summary.json is not valid JSON", NULL, NULL);
    if (!cli.ok) fail("client_summary.json is not valid JSON", NULL, NULL);

    run_id = get_str(&srv, "run_id");
    if (srv.ok && cli.ok) {
        const char *mode = host ? "host" : "qnx";
        const char *cs = get_str(&cli, "status");
        const char *ss = get_str(&srv, "status");
        uint64_t v_srv;
        uint64_t v_cli;
        if (get_str(&srv, "schema") != NULL && strcmp(get_str(&srv, "schema"), "chronogate.server_summary/2") == 0)
            fail("legacy server summary schema /2 (V3.2): window evidence was not recorded; "
                 "regenerate the run with tools/rerun_legacy.py", NULL, NULL);
        else if (get_str(&srv, "schema") == NULL || strcmp(get_str(&srv, "schema"), "chronogate.server_summary/3") != 0) fail("server summary schema", NULL, NULL);
        if (get_str(&cli, "schema") == NULL || strcmp(get_str(&cli, "schema"), "chronogate.client_summary/3") != 0) fail("client summary schema", NULL, NULL);
        if (run_id == NULL || !cg_run_id_valid(run_id)) { fail("server summary run_id invalid", NULL, NULL); run_id = NULL; }
        if (run_id != NULL && (get_str(&cli, "run_id") == NULL || strcmp(get_str(&cli, "run_id"), run_id) != 0)) fail("run_id differs between summaries", NULL, NULL);
        if (get_str(&srv, "mode") == NULL || strcmp(get_str(&srv, "mode"), mode) != 0) fail("server summary mode is not %s", mode, NULL);
        if (get_str(&cli, "mode") == NULL || strcmp(get_str(&cli, "mode"), mode) != 0) fail("client summary mode is not %s", mode, NULL);
        if (ss == NULL || strcmp(ss, "COMPLETE") != 0) fail("server status is %s", ss != NULL ? ss : "missing", NULL);
        if (cs == NULL || strcmp(cs, "COMPLETE") != 0) fail("client status is %s", cs != NULL ? cs : "missing", NULL);
        check_required_counters(&srv, &cli);
        check_client_attempts(&cli, cs != NULL && strcmp(cs, "COMPLETE") == 0);
        if (need_u64(&srv, "server", "sessions") != 1u) fail("expected exactly one session", NULL, NULL);
        v_srv = need_u64(&srv, "server", "frames_received");
        v_cli = need_u64(&cli, "client", "frames_sent");
        if (v_srv != v_cli) fail("frames: server received != client sent", NULL, NULL);
        if (need_u64(&srv, "server", "frames_accepted") != need_u64(&cli, "client", "frames_accepted")) fail("frames accepted differ", NULL, NULL);
        if (need_u64(&srv, "server", "frames_rejected") != need_u64(&cli, "client", "frames_rejected")) fail("frames rejected differ", NULL, NULL);
        if (expect_anomalies && need_u64(&srv, "server", "anomalies_total") != anomalies_expected) fail("anomaly count differs from the expected value", NULL, NULL);
        if (files[0].present) {
            const char *h1 = get_str(&srv, "config_sha256");
            const char *h2 = get_str(&cli, "config_sha256");
            if (h1 == NULL || h2 == NULL || strcmp(h1, files[0].sha) != 0 || strcmp(h2, files[0].sha) != 0) fail("config.conf hash differs from the summaries", NULL, NULL);
        }
        if (files[1].present) {
            const char *h = get_str(&cli, "scenario_sha256");
            if (h == NULL || strcmp(h, files[1].sha) != 0) fail("scenario.csv hash differs from the client summary", NULL, NULL);
            (void)check_csv(dir, &files[1], "send_offset_ns,source_id,boot_id,sequence,capture_offset_ns,uncertainty_ns,fault,fault_id",
                            8, NULL, NULL, host, "uuuuiutu");
        }
        /* S32-01: the retention envelope reported by the server follows from the sealed configuration */
        if (cfg_ok) {
            cg_envelope_t env;
            const char *e = get_str(&srv, "capacity_envelope");
            cg_config_envelope(&cfg, &env);
            if (e == NULL || strcmp(e, cg_envelope_status_name(env.status)) != 0)
                fail("server: capacity_envelope differs from the config.conf snapshot", NULL, NULL);
        }
        /* P0-10: both processes ran the configuration of the snapshot (canonical digest) */
        if (files[0].present) {
            const char *d1 = get_str(&srv, "config_digest");
            const char *d2 = get_str(&cli, "config_digest");
            if (cfg_ok) {
                uint8_t dg[CG_CONFIG_DIGEST_BYTES];
                char hex[CG_SHA256_HEX];
                cg_config_digest(&cfg, dg);
                cg_sha256_hex(dg, hex);
                if (d1 == NULL || d2 == NULL || strcmp(d1, hex) != 0 || strcmp(d2, hex) != 0) {
                    fail("config_digest of a summary differs from the config.conf snapshot", NULL, NULL);
                }
            }
        }
    }

    if (run_id != NULL) {
        if (files[2].present) {
            if (check_csv(dir, &files[2], "run_id,session_id,batch_id,event_type,source_id,group_id,clock_domain,boot_id,sequence,"
                          "capture_raw,capture_ns,arrival_ns,map_valid,uncertainty_ns,age_ns,ref_ns,value,window_id,close_reason",
                          19, run_id, &accept_rows, host, "ruuEuuuuuuUubuIUuUC") == 0) {
                uint64_t v = 0;
                if (get_u64(&srv, "log_events_written", &v) != 0 || v != files[2].rows) fail("events.csv rows != log_events_written", NULL, NULL);
                if (get_u64(&srv, "frames_accepted", &v) != 0 || v != accept_rows) fail("ACCEPT rows != frames_accepted", NULL, NULL);
            }
        }
        if (files[3].present) {
            if (check_csv(dir, &files[3], "run_id,session_id,batch_id,request_id,attempt,frames,accepted,rejected,status,"
                          "arrival_ns,core_ns,handler_ns,queue_depth,queue_capacity,pending_windows,pending_capacity",
                          16, run_id, NULL, host, "ruuuuuuuuuuuuuuu") == 0) {
                check_request_keys(dir, "batches.csv", 3, 4, 16);
                uint64_t v = 0;
                if (get_u64(&srv, "log_batches_written", &v) != 0 || v != files[3].rows) fail("batches.csv rows != log_batches_written", NULL, NULL);
            }
        }
        if (files[7].present) {
            if (check_csv(dir, &files[7], "run_id,session_id,group_id,window_id,ref_source,ref_ns,ref_sequence,ref_boot_id,"
                          "created_arrival_ns,closed_arrival_ns,status,close_reason,members,matched,skew_ns,skew_lower_ns,"
                          "skew_upper_ns,pressure,evidence,verdict,evidence_flags", 21, run_id, NULL, host,
                          "ruuuuuuuuuttuuUUUbttu") == 0) {
                uint64_t v = 0;
                if (get_u64(&srv, "log_windows_written", &v) != 0 || v != files[7].rows) fail("windows.csv rows != log_windows_written", NULL, NULL);
                if (files[2].present) check_window_ledger(dir, &srv, files[7].rows, cfg_ok ? &cfg : NULL);
            }
        }
        if (files[4].present && !host) {
            if (check_csv(dir, &files[4], "run_id,request_id,frames,attempt,status,send_offset_ns,round_trip_ns,"
                          "server_core_ns,server_receive_ns,accepted,rejected,queue_depth", 12, run_id, NULL, host,
                          "ruuuiuuuuuuu") == 0) {
                check_request_keys(dir, "ipc.csv", 1, 3, 12);
                uint64_t v = 0;
                if (get_u64(&cli, "batch_attempts", &v) != 0 || v != files[4].rows) fail("ipc.csv rows != batch_attempts", NULL, NULL);
                if (get_u64(&cli, "busy_replies", &v) != 0 || v != count_column_value(dir, "ipc.csv", 4, "2", 12))
                    fail("ipc.csv BUSY rows != busy_replies", NULL, NULL);
            }
        }
    }

    if (verify) {
        verify_manifest(&man, files, nfiles, host, run_id);
        if (man.ok) verify_rows(&man, files, nfiles);
        status = g_reasons.n == 0u ? "VERIFIED" : "REJECTED";
        printf("cg_runcheck: %s %s\n", status, dir);
        for (size_t i = 0; i < g_reasons.n; ++i) printf("  - %s\n", g_reasons.items[i]);
        return g_reasons.n == 0u ? 0 : 1;
    }

    status = g_reasons.n == 0u ? "COMPLETE" : "INCOMPLETE";
    cg_json_begin(&j);
    cg_json_str(&j, "schema", MANIFEST_SCHEMA);
    cg_json_str(&j, "run_id", run_id != NULL ? run_id : "");
    cg_json_str(&j, "mode", host ? "host" : "qnx");
    cg_json_str(&j, "status", status);
    cg_json_str_array(&j, "reasons", g_reasons.items, g_reasons.n);
    for (size_t i = 0; i < nfiles; ++i) {
        char k[96];
        if (!files[i].present || !files[i].required) continue;
        (void)snprintf(k, sizeof(k), "file.%s.bytes", files[i].name);
        cg_json_u64(&j, k, files[i].bytes);
        (void)snprintf(k, sizeof(k), "file.%s.sha256", files[i].name);
        cg_json_str(&j, k, files[i].sha);
        if (strstr(files[i].name, ".csv") != NULL && strcmp(files[i].name, "scenario.csv") != 0) {
            (void)snprintf(k, sizeof(k), "file.%s.rows", files[i].name);
            cg_json_u64(&j, k, files[i].rows);
        }
    }
    cg_json_end(&j);
    if (cg_path_join(path, sizeof(path), dir, "manifest.json") != 0 || cg_json_write_file(&j, path, 0) != 0) {
        fprintf(stderr, "cg_runcheck: cannot write manifest.json in %s\n", dir);
        return 1;
    }
    printf("cg_runcheck: %s %s\n", status, dir);
    for (size_t i = 0; i < g_reasons.n; ++i) printf("  - %s\n", g_reasons.items[i]);
    return g_reasons.n == 0u ? 0 : 1;
}
