#include "cg_config.h"
#include "cg_sha256.h"
#include "cg_time.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CG_CONFIG_MAX_BYTES (64u * 1024u)

static const char *const k_fault_names[CG_FAULT_KIND_COUNT] = {
    "drop", "duplicate", "delay", "reorder", "restart", "skew"
};

static void dg_put(cg_sha256_t *h, const char *fmt, ...)
{
    /* All call sites use bounded fields (names <= 31 bytes, integers <= 20 digits). */
    char line[512];
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    cg_sha256_update(h, line, (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1u);
}

static uint64_t double_bits(double d)
{
    uint64_t b;
    memcpy(&b, &d, sizeof(b));
    return b;
}

void cg_config_digest(const cg_config_t *cfg, uint8_t out[CG_CONFIG_DIGEST_BYTES])
{
    cg_sha256_t h;
    cg_sha256_init(&h);
    dg_put(&h, "chronogate.config_digest/1\n");
    dg_put(&h, "monitor schema=%u service=%s tick=%llu overflow=%u max_map_unc=%u drain_budget=%llu\n",
           cfg->config_schema, cfg->service_name, (unsigned long long)cfg->tick_ns, (unsigned)cfg->overflow_policy,
           cfg->max_mapping_uncertainty_ns, (unsigned long long)cfg->drain_budget_ns);
    dg_put(&h, "scenario duration=%llu seed=%llu horizon=%llu\n", (unsigned long long)cfg->duration_ns,
           (unsigned long long)cfg->seed, (unsigned long long)cfg->max_horizon_ns);
    for (uint32_t i = 0; i < cfg->domain_count; ++i) {
        const cg_clock_domain_t *d = &cfg->domains[i];
        dg_put(&h, "domain %u kind=%u num=%llu den=%llu off=%lld unc=%u ver=%u\n", d->id, (unsigned)d->kind,
               (unsigned long long)d->scale_num, (unsigned long long)d->scale_den, (long long)d->offset_ns,
               d->uncertainty_ns, d->mapping_version);
    }
    for (uint32_t i = 0; i < cfg->source_count; ++i) {
        const cg_source_config_t *x = &cfg->sources[i];
        dg_put(&h, "source %u name=%s domain=%u bits=%u reorder=%u", x->id, x->name, x->domain_id,
               x->sequence_bits, x->reorder_window);
        dg_put(&h, " max_age=%llu lateness=%llu retention=%llu\n", (unsigned long long)x->max_age_ns,
               (unsigned long long)x->max_lateness_ns, (unsigned long long)x->retention_ns);
        dg_put(&h, "source %u silence=%llu first=%llu rate=%016llx phase=%llu latency=%llu jitter=%llu\n", x->id,
               (unsigned long long)x->silence_timeout_ns, (unsigned long long)cg_source_first_arrival_timeout(x),
               (unsigned long long)double_bits(x->rate_hz), (unsigned long long)x->phase_ns,
               (unsigned long long)x->latency_ns, (unsigned long long)x->jitter_ns);
        dg_put(&h, "source %u start=%llu boot=%llu unc=%u\n", x->id, (unsigned long long)x->start_seq,
               (unsigned long long)x->boot_id, x->timestamp_uncertainty_ns);
        /* only when set, so that the digest of every configuration without the check is unchanged */
        if (x->age_band_ns != 0u || x->age_learn != 0u)
            dg_put(&h, "source %u age_band=%llu age_learn=%u\n", x->id, (unsigned long long)x->age_band_ns,
                   x->age_learn);
    }
    for (uint32_t i = 0; i < cfg->group_count; ++i) {
        const cg_group_config_t *g = &cfg->groups[i];
        dg_put(&h, "group %u ref=%u skew=%llu timeout=%llu members=%u\n", g->id, g->reference_source,
               (unsigned long long)g->max_skew_ns, (unsigned long long)g->timeout_ns, g->member_count);
        for (uint32_t m = 0; m < g->member_count; ++m) {
            dg_put(&h, "group %u member %u tol=%llu\n", g->id, g->member_source[m],
                   (unsigned long long)g->member_tolerance_ns[m]);
        }
    }
    for (uint32_t i = 0; i < cfg->fault_count; ++i) {
        const cg_fault_config_t *f = &cfg->faults[i];
        dg_put(&h, "fault %u kind=%u source=%u at=%llu count=%llu", f->id,
               (unsigned)f->kind, f->source_id, (unsigned long long)f->at, (unsigned long long)f->count);
        dg_put(&h, " value=%lld boot=%llu seq=%llu\n", (long long)f->value_ns,
               (unsigned long long)f->new_boot_id, (unsigned long long)f->restart_seq);
    }
    cg_sha256_final(&h, out);
}

const char *cg_fault_kind_name(cg_fault_kind_t kind)
{
    if ((unsigned)kind >= (unsigned)CG_FAULT_KIND_COUNT) return "unknown";
    return k_fault_names[kind];
}

static void set_err(char *err, size_t errlen, const char *fmt, ...)
{
    va_list ap;
    if (err == NULL || errlen == 0u) return;
    va_start(ap, fmt);
    (void)vsnprintf(err, errlen, fmt, ap);
    va_end(ap);
}

static void source_defaults(cg_source_config_t *s)
{
    memset(s, 0, sizeof(*s));
    s->sequence_bits = 16u;
    s->reorder_window = 16u;
    s->max_age_ns = 0u;
    s->max_lateness_ns = 20000000u;     /* 20 ms */
    s->retention_ns = 2000000000u;      /* 2 s */
    s->silence_timeout_ns = 500000000u; /* 500 ms */
    s->rate_hz = 10.0;
    s->latency_ns = 1000000u;           /* 1 ms */
    s->boot_id = 1u;
}

void cg_config_defaults(cg_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    (void)snprintf(cfg->service_name, sizeof(cfg->service_name), "%s", "chronogate");
    cfg->tick_ns = 50000000u; /* 50 ms */
    cfg->overflow_policy = CG_OVERFLOW_BACKPRESSURE;
    cfg->max_mapping_uncertainty_ns = 0u;
    cfg->drain_budget_ns = 5000000u;    /* 5 ms: a placeholder until measured on the target */
    cfg->duration_ns = 10000000000u; /* 10 s */
    cfg->seed = 1u;
    cfg->max_horizon_ns = CG_HORIZON_DEFAULT_NS;
}

/* ---------------- value parsers ---------------- */

/* Strict decimal: digits only (no sign, space, hex or octal), so "010" is ten, "+5" is an error. */
static int parse_u64(const char *text, uint64_t *out)
{
    char *end = NULL;
    unsigned long long v;
    if (text == NULL || !isdigit((unsigned char)*text)) return -1;
    errno = 0;
    v = strtoull(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0') return -1;
    *out = (uint64_t)v;
    return 0;
}

static int parse_u32(const char *text, uint32_t *out)
{
    uint64_t v;
    if (parse_u64(text, &v) != 0 || v > UINT32_MAX) return -1;
    *out = (uint32_t)v;
    return 0;
}

int cg_parse_duration_ns(const char *text, uint64_t *out)
{
    char digits[32];
    const char *p = text;
    size_t n = 0;
    uint64_t base;
    uint64_t mult = 1u;

    if (text == NULL || out == NULL) return -1;
    while (isdigit((unsigned char)*p) && n + 1u < sizeof(digits)) digits[n++] = *p++;
    if (n == 0u || isdigit((unsigned char)*p)) return -1;
    digits[n] = '\0';
    if (parse_u64(digits, &base) != 0) return -1;
    if (*p == '\0' || strcmp(p, "ns") == 0) mult = 1u;
    else if (strcmp(p, "us") == 0) mult = 1000u;
    else if (strcmp(p, "ms") == 0) mult = 1000000u;
    else if (strcmp(p, "s") == 0) mult = 1000000000u;
    else return -1;
    if (base > UINT64_MAX / mult) return -1;
    *out = base * mult;
    return 0;
}

int cg_parse_signed_duration_ns(const char *text, int64_t *out)
{
    uint64_t mag;
    int neg = 0;
    if (text == NULL || out == NULL) return -1;
    if (*text == '-') { neg = 1; ++text; }
    else if (*text == '+') { ++text; }
    if (cg_parse_duration_ns(text, &mag) != 0 || mag > (uint64_t)INT64_MAX) return -1;
    *out = neg ? -(int64_t)mag : (int64_t)mag;
    return 0;
}

static int parse_u32_duration(const char *text, uint32_t *out)
{
    uint64_t v;
    if (cg_parse_duration_ns(text, &v) != 0 || v > UINT32_MAX) return -1;
    *out = (uint32_t)v;
    return 0;
}

/* ---------------- line helpers ---------------- */

static char *trim(char *s)
{
    char *end;
    while (isspace((unsigned char)*s)) ++s;
    end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1])) --end;
    *end = '\0';
    return s;
}

static void strip_comment(char *s)
{
    /* '#' or ';' at line start, or preceded by whitespace */
    for (char *p = s; *p != '\0'; ++p) {
        if ((*p == '#' || *p == ';') && (p == s || isspace((unsigned char)p[-1]))) {
            *p = '\0';
            return;
        }
    }
}

typedef enum { SEC_NONE, SEC_MONITOR, SEC_SCENARIO, SEC_DOMAIN, SEC_SOURCE, SEC_GROUP, SEC_FAULT } section_t;

static int parse_members(char *value, cg_group_config_t *g)
{
    char *save = NULL;
    char *tok = strtok_r(value, ",", &save);
    g->member_count = 0;
    while (tok != NULL) {
        char *item = trim(tok);
        char *at = strchr(item, '@');
        uint32_t id;
        uint64_t tol;
        if (at == NULL) return -1;
        *at = '\0';
        if (g->member_count >= CG_MAX_GROUP_MEMBERS) return -1;
        if (parse_u32(trim(item), &id) != 0) return -1;
        if (cg_parse_duration_ns(trim(at + 1), &tol) != 0) return -1;
        g->member_source[g->member_count] = id;
        g->member_tolerance_ns[g->member_count] = tol;
        g->member_count++;
        tok = strtok_r(NULL, ",", &save);
    }
    return g->member_count > 0u ? 0 : -1;
}

static int apply_key(section_t sec, void *obj, cg_config_t *cfg, const char *key, char *value)
{
    if (sec == SEC_MONITOR) {
        if (strcmp(key, "config_schema") == 0) return parse_u32(value, &cfg->config_schema);
        if (strcmp(key, "service_name") == 0) {
            if (strlen(value) == 0u || strlen(value) >= sizeof(cfg->service_name)) return -1;
            (void)snprintf(cfg->service_name, sizeof(cfg->service_name), "%s", value);
            return 0;
        }
        if (strcmp(key, "tick") == 0) return cg_parse_duration_ns(value, &cfg->tick_ns);
        if (strcmp(key, "max_mapping_uncertainty") == 0) return parse_u32_duration(value, &cfg->max_mapping_uncertainty_ns);
        if (strcmp(key, "drain_budget") == 0) return cg_parse_duration_ns(value, &cfg->drain_budget_ns);
        if (strcmp(key, "overflow_policy") == 0) {
            if (strcmp(value, "backpressure") == 0) cfg->overflow_policy = CG_OVERFLOW_BACKPRESSURE;
            else if (strcmp(value, "drop_oldest") == 0) cfg->overflow_policy = CG_OVERFLOW_DROP_OLDEST;
            else if (strcmp(value, "strict_backpressure") == 0) cfg->overflow_policy = CG_OVERFLOW_STRICT_BACKPRESSURE;
            else return -1;
            return 0;
        }
        return -2;
    }
    if (sec == SEC_SCENARIO) {
        if (strcmp(key, "duration") == 0) return cg_parse_duration_ns(value, &cfg->duration_ns);
        if (strcmp(key, "seed") == 0) return parse_u64(value, &cfg->seed);
        if (strcmp(key, "max_horizon") == 0) return cg_parse_duration_ns(value, &cfg->max_horizon_ns);
        return -2;
    }
    if (sec == SEC_DOMAIN) {
        cg_clock_domain_t *d = (cg_clock_domain_t *)obj;
        if (strcmp(key, "kind") == 0) {
            if (strcmp(value, "monotonic") == 0) d->kind = CG_CLOCK_MONOTONIC;
            else if (strcmp(value, "linear") == 0) d->kind = CG_CLOCK_LINEAR;
            else if (strcmp(value, "unknown") == 0) d->kind = CG_CLOCK_UNKNOWN;
            else return -1;
            return 0;
        }
        if (strcmp(key, "scale_num") == 0) return parse_u64(value, &d->scale_num);
        if (strcmp(key, "scale_den") == 0) return parse_u64(value, &d->scale_den);
        if (strcmp(key, "offset") == 0) return cg_parse_signed_duration_ns(value, &d->offset_ns);
        if (strcmp(key, "uncertainty") == 0) return parse_u32_duration(value, &d->uncertainty_ns);
        if (strcmp(key, "mapping_version") == 0) return parse_u32(value, &d->mapping_version);
        return -2;
    }
    if (sec == SEC_SOURCE) {
        cg_source_config_t *s = (cg_source_config_t *)obj;
        if (strcmp(key, "name") == 0) {
            if (strlen(value) == 0u || strlen(value) >= sizeof(s->name)) return -1;
            (void)snprintf(s->name, sizeof(s->name), "%s", value);
            return 0;
        }
        if (strcmp(key, "domain") == 0) return parse_u32(value, &s->domain_id);
        if (strcmp(key, "sequence_bits") == 0) return parse_u32(value, &s->sequence_bits);
        if (strcmp(key, "reorder_window") == 0) return parse_u32(value, &s->reorder_window);
        if (strcmp(key, "max_age") == 0) return cg_parse_duration_ns(value, &s->max_age_ns);
        if (strcmp(key, "max_lateness") == 0) return cg_parse_duration_ns(value, &s->max_lateness_ns);
        if (strcmp(key, "retention") == 0) return cg_parse_duration_ns(value, &s->retention_ns);
        if (strcmp(key, "silence_timeout") == 0) return cg_parse_duration_ns(value, &s->silence_timeout_ns);
        if (strcmp(key, "first_arrival_timeout") == 0) {
            s->first_arrival_set = 1;
            return cg_parse_duration_ns(value, &s->first_arrival_timeout_ns);
        }
        if (strcmp(key, "rate_hz") == 0) {
            char *end = NULL;
            double v = strtod(value, &end);
            if (end == value || *end != '\0' || !(v > 0.0) || v > 1e6) return -1;
            s->rate_hz = v;
            s->rate_declared = 1;
            return 0;
        }
        if (strcmp(key, "phase") == 0) return cg_parse_duration_ns(value, &s->phase_ns);
        if (strcmp(key, "latency") == 0) return cg_parse_duration_ns(value, &s->latency_ns);
        if (strcmp(key, "jitter") == 0) return cg_parse_duration_ns(value, &s->jitter_ns);
        if (strcmp(key, "start_seq") == 0) return parse_u64(value, &s->start_seq);
        if (strcmp(key, "boot_id") == 0) return parse_u64(value, &s->boot_id);
        if (strcmp(key, "timestamp_uncertainty") == 0) return parse_u32_duration(value, &s->timestamp_uncertainty_ns);
        if (strcmp(key, "age_band") == 0) return cg_parse_duration_ns(value, &s->age_band_ns);
        if (strcmp(key, "age_learn") == 0) return parse_u32(value, &s->age_learn);
        return -2;
    }
    if (sec == SEC_GROUP) {
        cg_group_config_t *g = (cg_group_config_t *)obj;
        if (strcmp(key, "reference") == 0) return parse_u32(value, &g->reference_source);
        if (strcmp(key, "members") == 0) return parse_members(value, g);
        if (strcmp(key, "max_skew") == 0) return cg_parse_duration_ns(value, &g->max_skew_ns);
        if (strcmp(key, "timeout") == 0) return cg_parse_duration_ns(value, &g->timeout_ns);
        return -2;
    }
    if (sec == SEC_FAULT) {
        cg_fault_config_t *f = (cg_fault_config_t *)obj;
        if (strcmp(key, "type") == 0) {
            for (unsigned i = 0; i < (unsigned)CG_FAULT_KIND_COUNT; ++i) {
                if (strcmp(value, k_fault_names[i]) == 0) { f->kind = (cg_fault_kind_t)i; return 0; }
            }
            return -1;
        }
        if (strcmp(key, "source") == 0) return parse_u32(value, &f->source_id);
        if (strcmp(key, "at") == 0) return parse_u64(value, &f->at);
        if (strcmp(key, "count") == 0) return parse_u64(value, &f->count);
        if (strcmp(key, "value") == 0) return cg_parse_signed_duration_ns(value, &f->value_ns);
        if (strcmp(key, "new_boot_id") == 0) return parse_u64(value, &f->new_boot_id);
        if (strcmp(key, "restart_seq") == 0) return parse_u64(value, &f->restart_seq);
        return -2;
    }
    return -2;
}

static int open_section(const char *header, cg_config_t *cfg, section_t *sec, void **obj,
                        char *err, size_t errlen, unsigned line_no)
{
    char name[32];
    unsigned long id = 0;
    char extra = '\0';
    int n = sscanf(header, "%31s %lu %c", name, &id, &extra);

    if (n == 1) {
        if (strcmp(name, "monitor") == 0) { *sec = SEC_MONITOR; *obj = NULL; return 0; }
        if (strcmp(name, "scenario") == 0) { *sec = SEC_SCENARIO; *obj = NULL; return 0; }
    } else if (n == 2 && id > 0u && id <= UINT32_MAX) {
        if (strcmp(name, "domain") == 0) {
            if (cfg->domain_count >= CG_MAX_DOMAINS) { set_err(err, errlen, "line %u: too many domains", line_no); return -1; }
            cg_clock_domain_t *d = &cfg->domains[cfg->domain_count++];
            memset(d, 0, sizeof(*d));
            d->id = (uint32_t)id;
            d->kind = CG_CLOCK_UNKNOWN;
            d->scale_num = 1u;
            d->scale_den = 1u;
            *sec = SEC_DOMAIN; *obj = d; return 0;
        }
        if (strcmp(name, "source") == 0) {
            if (cfg->source_count >= CG_MAX_SOURCES) { set_err(err, errlen, "line %u: too many sources", line_no); return -1; }
            cg_source_config_t *s = &cfg->sources[cfg->source_count++];
            source_defaults(s);
            s->id = (uint32_t)id;
            (void)snprintf(s->name, sizeof(s->name), "src%lu", id);
            *sec = SEC_SOURCE; *obj = s; return 0;
        }
        if (strcmp(name, "group") == 0) {
            if (cfg->group_count >= CG_MAX_GROUPS) { set_err(err, errlen, "line %u: too many groups", line_no); return -1; }
            cg_group_config_t *g = &cfg->groups[cfg->group_count++];
            memset(g, 0, sizeof(*g));
            g->id = (uint32_t)id;
            g->timeout_ns = 300000000u;
            *sec = SEC_GROUP; *obj = g; return 0;
        }
        if (strcmp(name, "fault") == 0) {
            if (cfg->fault_count >= CG_MAX_FAULTS) { set_err(err, errlen, "line %u: too many faults", line_no); return -1; }
            cg_fault_config_t *f = &cfg->faults[cfg->fault_count++];
            memset(f, 0, sizeof(*f));
            f->id = (uint32_t)id;
            f->count = 1u;
            f->kind = CG_FAULT_KIND_COUNT; /* must be set explicitly */
            *sec = SEC_FAULT; *obj = f; return 0;
        }
    }
    set_err(err, errlen, "line %u: unknown section [%s]", line_no, header);
    return -1;
}

int cg_config_parse_string(const char *text, cg_config_t *cfg, char *err, size_t errlen)
{
    char *copy;
    char *line;
    section_t sec = SEC_NONE;
    void *obj = NULL;
    unsigned line_no = 0;
    size_t len;
    int rc = 0;

    if (text == NULL || cfg == NULL) return -1;
    len = strlen(text);
    if (len > CG_CONFIG_MAX_BYTES) { set_err(err, errlen, "config larger than %u bytes", CG_CONFIG_MAX_BYTES); return -1; }
    cg_config_defaults(cfg);
    copy = (char *)malloc(len + 1u);
    if (copy == NULL) { set_err(err, errlen, "out of memory"); return -1; }
    memcpy(copy, text, len + 1u);

    /* split manually (not strtok) so empty lines keep line numbers exact */
    line = copy;
    while (line != NULL && rc == 0) {
        char *next = strchr(line, '\n');
        char *s;
        if (next != NULL) *next++ = '\0';
        ++line_no;
        strip_comment(line);
        s = trim(line);
        if (*s == '\0') { line = next; continue; }
        if (*s == '[') {
            char *close = strchr(s, ']');
            if (close == NULL || close[1] != '\0') { set_err(err, errlen, "line %u: bad section header", line_no); rc = -1; break; }
            *close = '\0';
            rc = open_section(trim(s + 1), cfg, &sec, &obj, err, errlen, line_no);
        } else {
            char *eq = strchr(s, '=');
            char *key;
            char *value;
            int r;
            if (eq == NULL) { set_err(err, errlen, "line %u: expected key = value", line_no); rc = -1; break; }
            *eq = '\0';
            key = trim(s);
            value = trim(eq + 1);
            if (sec == SEC_NONE) { set_err(err, errlen, "line %u: key outside of a section", line_no); rc = -1; break; }
            r = apply_key(sec, obj, cfg, key, value);
            if (r == -2) { set_err(err, errlen, "line %u: unknown key '%s'", line_no, key); rc = -1; }
            else if (r != 0) { set_err(err, errlen, "line %u: bad value for '%s'", line_no, key); rc = -1; }
        }
        line = next;
    }
    free(copy);
    if (rc != 0) return rc;
    return cg_config_validate(cfg, err, errlen);
}

int cg_config_load(const char *path, cg_config_t *cfg, char *err, size_t errlen)
{
    FILE *fp;
    char *buf;
    size_t n;
    int rc;

    fp = fopen(path, "rb");
    if (fp == NULL) { set_err(err, errlen, "cannot open %s: %s", path, strerror(errno)); return -1; }
    buf = (char *)malloc(CG_CONFIG_MAX_BYTES + 1u);
    if (buf == NULL) { fclose(fp); set_err(err, errlen, "out of memory"); return -1; }
    n = fread(buf, 1u, CG_CONFIG_MAX_BYTES + 1u, fp);
    if (ferror(fp)) {
        (void)fclose(fp);
        free(buf);
        set_err(err, errlen, "read error on %s", path);
        return -1;
    }
    if (fclose(fp) != 0) {
        free(buf);
        set_err(err, errlen, "close error on %s", path);
        return -1;
    }
    if (n > CG_CONFIG_MAX_BYTES) { free(buf); set_err(err, errlen, "%s is larger than %u bytes", path, CG_CONFIG_MAX_BYTES); return -1; }
    buf[n] = '\0';
    rc = cg_config_parse_string(buf, cfg, err, errlen);
    free(buf);
    return rc;
}

uint64_t cg_source_first_arrival_timeout(const cg_source_config_t *s)
{
    return s->first_arrival_set ? s->first_arrival_timeout_ns : s->silence_timeout_ns;
}

const cg_source_config_t *cg_config_find_source(const cg_config_t *cfg, uint32_t id)
{
    for (uint32_t i = 0; i < cfg->source_count; ++i) {
        if (cfg->sources[i].id == id) return &cfg->sources[i];
    }
    return NULL;
}

const cg_clock_domain_t *cg_config_find_domain(const cg_config_t *cfg, uint32_t id)
{
    for (uint32_t i = 0; i < cfg->domain_count; ++i) {
        if (cfg->domains[i].id == id) return &cfg->domains[i];
    }
    return NULL;
}

/* ceil(rate x (retention + tolerance) / 1 s) + reserve, saturated far above any buffer size */
static uint64_t envelope_need(double rate_hz, uint64_t retention_ns, uint64_t tolerance_ns)
{
    const double horizon = (double)retention_ns + (double)tolerance_ns;
    const double n = rate_hz * horizon / 1e9;
    double c;
    if (!(n < 1e15)) return UINT64_MAX;
    c = (double)(uint64_t)n;
    if (c < n) c += 1.0;
    return (uint64_t)c + CG_ENVELOPE_RESERVE;
}

void cg_config_envelope(const cg_config_t *cfg, cg_envelope_t *out)
{
    memset(out, 0, sizeof(*out));
    for (uint32_t gi = 0; gi < cfg->group_count; ++gi) {
        const cg_group_config_t *g = &cfg->groups[gi];
        for (uint32_t m = 0; m < g->member_count && out->count < CG_MAX_GROUPS * CG_MAX_GROUP_MEMBERS; ++m) {
            const cg_source_config_t *ms = cg_config_find_source(cfg, g->member_source[m]);
            cg_envelope_member_t *e = &out->members[out->count++];
            e->group_id = g->id;
            e->source_id = g->member_source[m];
            if (ms == NULL || !ms->rate_declared || !(ms->rate_hz > 0.0)) {
                e->status = CG_ENVELOPE_UNDECLARED;
            } else {
                e->need = envelope_need(ms->rate_hz, ms->retention_ns, g->member_tolerance_ns[m]);
                e->status = e->need > CG_SOURCE_BUFFER_CAPACITY ? CG_ENVELOPE_EXCEEDED : CG_ENVELOPE_VERIFIED;
            }
            if (e->status == CG_ENVELOPE_EXCEEDED || (e->status == CG_ENVELOPE_UNDECLARED && out->status == CG_ENVELOPE_VERIFIED))
                out->status = e->status;
        }
    }
}

cg_envelope_status_t cg_config_report_envelope(const cg_config_t *cfg, const char *prefix, void *stream)
{
    cg_envelope_t env;
    FILE *fp = (FILE *)stream;
    cg_config_envelope(cfg, &env);
    for (uint32_t i = 0; i < env.count && fp != NULL; ++i) {
        const cg_envelope_member_t *e = &env.members[i];
        if (e->status == CG_ENVELOPE_UNDECLARED)
            fprintf(fp, "%s: warning: RETENTION_ENVELOPE [source %u] in [group %u]: rate_hz not declared, "
                    "the retention envelope is unverified\n", prefix, e->source_id, e->group_id);
        else if (e->status == CG_ENVELOPE_EXCEEDED)
            fprintf(fp, "%s: warning: RETENTION_ENVELOPE [source %u] in [group %u] needs %llu of %u buffer slots; "
                    "under %s samples will be lost (recorded in the loss ledger)\n", prefix, e->source_id, e->group_id,
                    (unsigned long long)e->need, CG_SOURCE_BUFFER_CAPACITY,
                    cfg->overflow_policy == CG_OVERFLOW_DROP_OLDEST ? "drop_oldest" : "backpressure");
    }
    return env.status;
}

const char *cg_envelope_status_name(cg_envelope_status_t s)
{
    switch (s) {
    case CG_ENVELOPE_VERIFIED: return "VERIFIED";
    case CG_ENVELOPE_UNDECLARED: return "UNDECLARED";
    case CG_ENVELOPE_EXCEEDED: return "EXCEEDED";
    default: return "UNKNOWN";
    }
}

int cg_config_validate(const cg_config_t *cfg, char *err, size_t errlen)
{
    uint32_t used[CG_MAX_SOURCES];
    if (cfg->config_schema != CG_CONFIG_SCHEMA) {
        set_err(err, errlen, "[monitor] config_schema must be %u (got %u; missing?)", CG_CONFIG_SCHEMA, cfg->config_schema);
        return -1;
    }
    if (cfg->overflow_policy != CG_OVERFLOW_BACKPRESSURE && cfg->overflow_policy != CG_OVERFLOW_DROP_OLDEST &&
        cfg->overflow_policy != CG_OVERFLOW_STRICT_BACKPRESSURE) {
        set_err(err, errlen, "[monitor] unknown overflow policy");
        return -1;
    }
    if (cfg->tick_ns < 1000000u || cfg->tick_ns > 10000000000u) {
        set_err(err, errlen, "[monitor] tick must be between 1ms and 10s");
        return -1;
    }
    if (cfg->max_horizon_ns == 0u || cfg->max_horizon_ns > CG_HORIZON_LIMIT_NS) {
        set_err(err, errlen, "[scenario] max_horizon must be > 0 and <= 30 days");
        return -1;
    }
    if (cfg->duration_ns == 0u || cfg->duration_ns > cfg->max_horizon_ns) {
        set_err(err, errlen, "[scenario] duration must be > 0 and <= max_horizon");
        return -1;
    }

    for (uint32_t i = 0; i < cfg->domain_count; ++i) {
        const cg_clock_domain_t *d = &cfg->domains[i];
        for (uint32_t j = 0; j < i; ++j) {
            if (cfg->domains[j].id == d->id) { set_err(err, errlen, "duplicate [domain %u]", d->id); return -1; }
        }
        if (d->kind == CG_CLOCK_LINEAR && (d->scale_num == 0u || d->scale_den == 0u)) {
            set_err(err, errlen, "[domain %u] linear needs scale_num and scale_den > 0", d->id); return -1;
        }
    }
    for (uint32_t i = 0; i < cfg->source_count; ++i) {
        const cg_source_config_t *s = &cfg->sources[i];
        uint64_t half;
        for (uint32_t j = 0; j < i; ++j) {
            if (cfg->sources[j].id == s->id) { set_err(err, errlen, "duplicate [source %u]", s->id); return -1; }
        }
        if (cg_config_find_domain(cfg, s->domain_id) == NULL) {
            set_err(err, errlen, "[source %u] domain %u is not defined", s->id, s->domain_id); return -1;
        }
        if (s->sequence_bits != 8u && s->sequence_bits != 16u && s->sequence_bits != 32u && s->sequence_bits != 64u) {
            set_err(err, errlen, "[source %u] sequence_bits must be 8, 16, 32 or 64", s->id); return -1;
        }
        half = UINT64_C(1) << (s->sequence_bits - 1u);
        if (s->reorder_window == 0u || s->reorder_window > CG_SEQ_MAX_REORDER_WINDOW || (uint64_t)s->reorder_window >= half) {
            set_err(err, errlen, "[source %u] reorder_window must be 1..64 and below half the sequence range", s->id); return -1;
        }
        if (s->sequence_bits < 64u && s->start_seq >= (UINT64_C(1) << s->sequence_bits)) {
            set_err(err, errlen, "[source %u] start_seq does not fit sequence_bits", s->id); return -1;
        }
        if (s->retention_ns == 0u) { set_err(err, errlen, "[source %u] retention must be > 0", s->id); return -1; }
        if (s->age_band_ns > CG_AGE_BAND_MAX_NS) {
            set_err(err, errlen, "[source %u] age_band must be <= 10s", s->id); return -1;
        }
        if (s->age_learn != 0u && (s->age_band_ns == 0u || s->age_learn > 1000000u)) {
            set_err(err, errlen, "[source %u] age_learn needs age_band and must be <= 1000000", s->id); return -1;
        }
    }
    for (uint32_t i = 0; i < cfg->source_count; ++i) used[i] = 0u;
    for (uint32_t gi = 0; gi < cfg->group_count; ++gi) {
        const cg_group_config_t *g = &cfg->groups[gi];
        uint32_t ids[CG_MAX_GROUP_MEMBERS + 1u];
        uint32_t nids = 0;
        for (uint32_t j = 0; j < gi; ++j) {
            if (cfg->groups[j].id == g->id) { set_err(err, errlen, "duplicate [group %u]", g->id); return -1; }
        }
        if (g->member_count == 0u) { set_err(err, errlen, "[group %u] needs members", g->id); return -1; }
        if (g->timeout_ns < cfg->tick_ns) {
            set_err(err, errlen, "[group %u] timeout must be >= [monitor] tick (timeouts are checked on ticks)", g->id);
            return -1;
        }
        for (uint32_t m = 0; m < g->member_count; ++m) {
            const cg_source_config_t *ms = cg_config_find_source(cfg, g->member_source[m]);
            /* a sample must outlive the window that may still need it */
            uint64_t need = 0;
            if (ms != NULL && (cg_u64_add(g->member_tolerance_ns[m], ms->max_lateness_ns, &need) != 0 ||
                               ms->retention_ns < need)) {
                set_err(err, errlen, "[source %u] retention must be >= tolerance + max_lateness of [group %u]",
                        ms->id, g->id);
                return -1;
            }
            /* retention envelope (S32-01): strict_backpressure never evicts, so a member whose declared
             * rate x horizon cannot fit its buffer, or whose rate is not declared, would stop the run */
            if (ms != NULL && cfg->overflow_policy == CG_OVERFLOW_STRICT_BACKPRESSURE) {
                uint64_t env_need = 0;
                if (!ms->rate_declared || !(ms->rate_hz > 0.0)) {
                    set_err(err, errlen, "RETENTION_ENVELOPE: strict_backpressure requires rate_hz for [source %u] "
                            "(member of [group %u])", ms->id, g->id);
                    return -1;
                }
                env_need = envelope_need(ms->rate_hz, ms->retention_ns, g->member_tolerance_ns[m]);
                if (env_need > CG_SOURCE_BUFFER_CAPACITY) {
                    char msg[200];
                    (void)snprintf(msg, sizeof(msg), "RETENTION_ENVELOPE: [source %u] in [group %u] needs %llu of %u "
                                   "buffer slots (rate_hz x (retention + tolerance) + %u); strict_backpressure would stop",
                                   ms->id, g->id, (unsigned long long)env_need, CG_SOURCE_BUFFER_CAPACITY,
                                   CG_ENVELOPE_RESERVE);
                    set_err(err, errlen, "%s", msg);
                    return -1;
                }
            }
            /* capacity envelope (Swiss-clock P0-03): the samples every open window may hold on to must
             * fit the buffer, or backpressure could not make progress. Per window at most
             * floor(2 * tolerance * rate) + 1 samples, +1 for jitter. */
            if (ms != NULL && ms->rate_hz > 0.0) {
                /* This is a design envelope, never a runtime rate guarantee. */
                const double per_window = (double)(uint64_t)(2.0 * (double)g->member_tolerance_ns[m] * ms->rate_hz / 1e9) + 2.0;
                if (per_window * (double)CG_MAX_PENDING_WINDOWS > (double)CG_SOURCE_BUFFER_CAPACITY) {
                    set_err(err, errlen, "[group %u] member %u: rate_hz x tolerance needs more than the %u-sample "
                            "buffer for %u open windows", g->id, ms->id, CG_SOURCE_BUFFER_CAPACITY,
                            CG_MAX_PENDING_WINDOWS);
                    return -1;
                }
            }
        }
        ids[nids++] = g->reference_source;
        for (uint32_t m = 0; m < g->member_count; ++m) ids[nids++] = g->member_source[m];
        for (uint32_t k = 0; k < nids; ++k) {
            uint32_t idx = CG_MAX_SOURCES;
            for (uint32_t s = 0; s < cfg->source_count; ++s) {
                if (cfg->sources[s].id == ids[k]) idx = s;
            }
            if (idx == CG_MAX_SOURCES) { set_err(err, errlen, "[group %u] source %u is not defined", g->id, ids[k]); return -1; }
            if (used[idx] != 0u) {
                set_err(err, errlen, "source %u appears in more than one group slot (one group per source in MVP)", ids[k]);
                return -1;
            }
            used[idx] = g->id;
        }
    }
    for (uint32_t i = 0; i < cfg->fault_count; ++i) {
        const cg_fault_config_t *f = &cfg->faults[i];
        for (uint32_t j = 0; j < i; ++j) {
            if (cfg->faults[j].id == f->id) { set_err(err, errlen, "duplicate [fault %u]", f->id); return -1; }
        }
        if ((unsigned)f->kind >= (unsigned)CG_FAULT_KIND_COUNT) { set_err(err, errlen, "[fault %u] needs type", f->id); return -1; }
        if (cg_config_find_source(cfg, f->source_id) == NULL) {
            set_err(err, errlen, "[fault %u] source %u is not defined", f->id, f->source_id); return -1;
        }
        if (f->count == 0u) { set_err(err, errlen, "[fault %u] count must be > 0", f->id); return -1; }
        if (f->kind == CG_FAULT_RESTART) {
            /* generations are monotonic (cg_sequence.h): every restart must raise the generation */
            const cg_source_config_t *src = cg_config_find_source(cfg, f->source_id);
            if (f->new_boot_id <= src->boot_id) {
                set_err(err, errlen, "[fault %u] new_boot_id must be greater than boot_id of source %u", f->id,
                        f->source_id);
                return -1;
            }
            for (uint32_t j = 0; j < cfg->fault_count; ++j) {
                const cg_fault_config_t *o = &cfg->faults[j];
                if (j == i || o->kind != CG_FAULT_RESTART || o->source_id != f->source_id) continue;
                if (o->at == f->at || (o->at < f->at && o->new_boot_id >= f->new_boot_id)) {
                    set_err(err, errlen, "[fault %u] restarts of source %u must raise new_boot_id in frame order",
                            f->id, f->source_id);
                    return -1;
                }
            }
        }
    }
    return 0;
}
