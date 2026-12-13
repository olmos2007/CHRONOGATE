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
} kv_t;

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

static const char *skip_value(const char *p, char *out, size_t n)
{
    if (*p == '"') return parse_string(p, out, n);
    if (*p == '[') {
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
        p = skip_value(ws(p), o->kv[o->n].val, sizeof(o->kv[0].val));
        if (p == NULL) return;
        o->n++;
        p = ws(p);
        if (*p == ',') { ++p; if (*ws(p) == '}') return; continue; }
        if (*p == '}') { o->ok = *ws(p + 1) == '\0'; return; }
        return;
    }
}

static const char *get(const jobj_t *o, const char *k)
{
    for (int i = 0; i < o->n; ++i) if (strcmp(o->kv[i].key, k) == 0) return o->kv[i].val;
    return NULL;
}

static int get_u64(const jobj_t *o, const char *k, uint64_t *v)
{
    const char *s = get(o, k);
    char *end = NULL;
    if (s == NULL || *s < '0' || *s > '9') return -1;
    errno = 0;
    *v = (uint64_t)strtoull(s, &end, 10);
    return (errno == 0 && end != NULL && *end == '\0') ? 0 : -1;
}

static uint64_t need_u64(const jobj_t *o, const char *who, const char *k)
{
    uint64_t v = 0;
    if (get_u64(o, k, &v) != 0) fail("%s: missing or invalid '%s'", who, k);
    return v;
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
    char *end = NULL;
    if (s == NULL || *s < '0' || *s > '9') return -1;
    errno = 0;
    *v = (uint64_t)strtoull(s, &end, 10);
    return (errno == 0 && end != NULL && *end == '\0') ? 0 : -1;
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
static void check_window_ledger(const char *dir, const jobj_t *srv, uint64_t rows)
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
            if (st >= 0) hit->outcomes++;
            if ((st >= 0 && hit->status != st) || strcmp(f[18], cg_close_reason_name((uint32_t)hit->reason)) != 0) {
                fail("events.csv: outcome event disagrees with windows.csv", NULL, NULL);
                bad = 1;
                break;
            }
        }
        (void)fclose(fp);
        for (uint64_t i = 0; !bad && i < n; ++i) {
            if (w[i].outcomes != 1) { fail("events.csv: a window has no or several outcome events", NULL, NULL); bad = 1; }
        }
    }
    free(w);
}

/* Counts data rows; checks header, column count, run_id in column 1 and the final newline. */
static int check_csv(const char *dir, file_info_t *fi, const char *header, int columns, const char *run_id,
                     uint64_t *accept_rows, int host)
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
        if (strncmp(line, run_id, strlen(run_id)) != 0 || line[strlen(run_id)] != ',') {
            fail("%s: row with another run_id", fi->name, NULL);
            bad = 1;
            break;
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
    if (get(man, "schema") == NULL || strcmp(get(man, "schema"), MANIFEST_SCHEMA) != 0) fail("manifest schema is not %s", MANIFEST_SCHEMA, NULL);
    if (get(man, "status") == NULL || strcmp(get(man, "status"), "COMPLETE") != 0) fail("manifest status is not COMPLETE", NULL, NULL);
    if (get(man, "mode") == NULL || strcmp(get(man, "mode"), mode) != 0) fail("manifest mode is not %s", mode, NULL);
    if (run_id == NULL || get(man, "run_id") == NULL || strcmp(get(man, "run_id"), run_id) != 0) fail("manifest run_id differs from the summaries", NULL, NULL);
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
        sha = get(man, k);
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

    (void)cg_path_join(path, sizeof(path), dir, "server_summary.json");
    srv.ok = 0; srv.n = 0;
    if (files[5].present) load_json(path, &srv);
    (void)cg_path_join(path, sizeof(path), dir, "client_summary.json");
    cli.ok = 0; cli.n = 0;
    if (files[6].present) load_json(path, &cli);
    if (!srv.ok) fail("server_summary.json is not valid JSON", NULL, NULL);
    if (!cli.ok) fail("client_summary.json is not valid JSON", NULL, NULL);

    run_id = get(&srv, "run_id");
    if (srv.ok && cli.ok) {
        const char *mode = host ? "host" : "qnx";
        const char *cs = get(&cli, "status");
        const char *ss = get(&srv, "status");
        uint64_t v_srv;
        uint64_t v_cli;
        if (get(&srv, "schema") != NULL && strcmp(get(&srv, "schema"), "chronogate.server_summary/2") == 0)
            fail("legacy server summary schema /2 (V3.2): window evidence was not recorded; "
                 "regenerate the run with tools/rerun_legacy.py", NULL, NULL);
        else if (get(&srv, "schema") == NULL || strcmp(get(&srv, "schema"), "chronogate.server_summary/3") != 0) fail("server summary schema", NULL, NULL);
        if (get(&cli, "schema") == NULL || strcmp(get(&cli, "schema"), "chronogate.client_summary/2") != 0) fail("client summary schema", NULL, NULL);
        if (run_id == NULL || !cg_run_id_valid(run_id)) { fail("server summary run_id invalid", NULL, NULL); run_id = NULL; }
        if (run_id != NULL && (get(&cli, "run_id") == NULL || strcmp(get(&cli, "run_id"), run_id) != 0)) fail("run_id differs between summaries", NULL, NULL);
        if (get(&srv, "mode") == NULL || strcmp(get(&srv, "mode"), mode) != 0) fail("server summary mode is not %s", mode, NULL);
        if (get(&cli, "mode") == NULL || strcmp(get(&cli, "mode"), mode) != 0) fail("client summary mode is not %s", mode, NULL);
        if (ss == NULL || strcmp(ss, "COMPLETE") != 0) fail("server status is %s", ss != NULL ? ss : "missing", NULL);
        if (cs == NULL || strcmp(cs, "COMPLETE") != 0) fail("client status is %s", cs != NULL ? cs : "missing", NULL);
        if (need_u64(&srv, "server", "sessions") != 1u) fail("expected exactly one session", NULL, NULL);
        v_srv = need_u64(&srv, "server", "frames_received");
        v_cli = need_u64(&cli, "client", "frames_sent");
        if (v_srv != v_cli) fail("frames: server received != client sent", NULL, NULL);
        if (need_u64(&srv, "server", "frames_accepted") != need_u64(&cli, "client", "frames_accepted")) fail("frames accepted differ", NULL, NULL);
        if (need_u64(&srv, "server", "frames_rejected") != need_u64(&cli, "client", "frames_rejected")) fail("frames rejected differ", NULL, NULL);
        if (expect_anomalies && need_u64(&srv, "server", "anomalies_total") != anomalies_expected) fail("anomaly count differs from the expected value", NULL, NULL);
        if (files[0].present) {
            const char *h1 = get(&srv, "config_sha256");
            const char *h2 = get(&cli, "config_sha256");
            if (h1 == NULL || h2 == NULL || strcmp(h1, files[0].sha) != 0 || strcmp(h2, files[0].sha) != 0) fail("config.conf hash differs from the summaries", NULL, NULL);
        }
        if (files[1].present) {
            const char *h = get(&cli, "scenario_sha256");
            if (h == NULL || strcmp(h, files[1].sha) != 0) fail("scenario.csv hash differs from the client summary", NULL, NULL);
        }
        /* P0-10: both processes ran the configuration of the snapshot (canonical digest) */
        if (files[0].present) {
            cg_config_t cfg;
            char err[160];
            const char *d1 = get(&srv, "config_digest");
            const char *d2 = get(&cli, "config_digest");
            (void)cg_path_join(path, sizeof(path), dir, "config.conf");
            if (cg_config_load(path, &cfg, err, sizeof(err)) != 0) {
                fail("config.conf does not load: %s", err, NULL);
            } else {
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
                          19, run_id, &accept_rows, host) == 0) {
                uint64_t v = 0;
                if (get_u64(&srv, "log_events_written", &v) != 0 || v != files[2].rows) fail("events.csv rows != log_events_written", NULL, NULL);
                if (get_u64(&srv, "frames_accepted", &v) != 0 || v != accept_rows) fail("ACCEPT rows != frames_accepted", NULL, NULL);
            }
        }
        if (files[3].present) {
            if (check_csv(dir, &files[3], "run_id,session_id,batch_id,request_id,attempt,frames,accepted,rejected,status,"
                          "arrival_ns,core_ns,handler_ns,queue_depth,queue_capacity,pending_windows,pending_capacity",
                          16, run_id, NULL, host) == 0) {
                uint64_t v = 0;
                if (get_u64(&srv, "log_batches_written", &v) != 0 || v != files[3].rows) fail("batches.csv rows != log_batches_written", NULL, NULL);
            }
        }
        if (files[7].present) {
            if (check_csv(dir, &files[7], "run_id,session_id,group_id,window_id,ref_source,ref_ns,ref_sequence,ref_boot_id,"
                          "created_arrival_ns,closed_arrival_ns,status,close_reason,members,matched,skew_ns,skew_lower_ns,"
                          "skew_upper_ns,pressure,evidence,verdict,evidence_flags", 21, run_id, NULL, host) == 0) {
                uint64_t v = 0;
                if (get_u64(&srv, "log_windows_written", &v) != 0 || v != files[7].rows) fail("windows.csv rows != log_windows_written", NULL, NULL);
                if (files[2].present) check_window_ledger(dir, &srv, files[7].rows);
            }
        }
        if (files[4].present && !host) {
            if (check_csv(dir, &files[4], "run_id,request_id,frames,attempt,status,send_offset_ns,round_trip_ns,"
                          "server_core_ns,server_receive_ns,accepted,rejected,queue_depth", 12, run_id, NULL, host) == 0) {
                uint64_t v = 0;
                if (get_u64(&cli, "batch_attempts", &v) != 0 || v != files[4].rows) fail("ipc.csv rows != batch_attempts", NULL, NULL);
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
