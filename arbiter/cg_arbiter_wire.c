/* cg_arbiter_wire.c - text and binary frames of the arbiter; see include/cg_arbiter_wire.h. */
#include "cg_arbiter_wire.h"

#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FIELDS 16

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

/* a measured or commanded value: NaN when empty or not a number (strtod accepts nan / inf) */
static double parse_value(const char *s)
{
    char *end = NULL;
    double v;
    if (*s == '\0') return NAN;
    v = strtod(s, &end);
    return *end == '\0' ? v : NAN;
}

int cg_arb_wire_parse_line(char *line, cg_arb_wire_req_t *req)
{
    char *f[FIELDS + 1];
    int n = 0;
    char *p = line;
    memset(req, 0, sizeof(*req));
    req->version = CG_ARB_WIRE_VERSION;
    for (;;) {
        if (n == FIELDS + 1) break;
        f[n++] = p;
        char *comma = strchr(p, ',');
        if (comma == NULL) break;
        *comma = '\0';
        p = comma + 1;
    }
    if (n != FIELDS || parse_i64(f[0], &req->t_ns) != 0 || parse_u32(f[1], &req->cmd_seq) != 0 ||
        parse_i64(f[2], &req->cmd_t_ns) != 0)
        goto bad;
    req->nz_g = parse_value(f[3]);
    req->p_dps = parse_value(f[4]);
    req->throttle = parse_value(f[5]);
    for (int i = 0; i < CG_ARB_LANES; ++i) {
        char **lf = &f[6 + 5 * i];
        cg_arb_wire_lane_t *l = &req->lane[i];
        const int v = cg_arb_verdict_parse(lf[0]);
        if (v < 0) goto bad;
        l->verdict = v;
        if (*lf[1] == '\0') {
            l->has_window = 0;
        } else if (parse_i64(lf[1], &l->verdict_t_ns) == 0) {
            l->has_window = 1;
        } else {
            goto bad;
        }
        l->alpha_deg = parse_value(lf[2]);
        l->bank_deg = parse_value(lf[3]);
        l->ias_mps = parse_value(lf[4]);
    }
    return 0;
bad:
    memset(req, 0, sizeof(*req));
    req->version = CG_ARB_WIRE_VERSION;
    req->flags = CG_ARB_WIRE_PROTOCOL_ERROR;
    return -1;
}

void cg_arb_wire_to_input(const cg_arb_wire_req_t *req, const cg_arb_state_t *s, cg_arb_input_t *in)
{
    memset(in, 0, sizeof(*in));
    if (req->version != CG_ARB_WIRE_VERSION || (req->flags & CG_ARB_WIRE_PROTOCOL_ERROR) != 0u) {
        in->t_ns = s->have_t ? s->last_t_ns : 0; /* not advancing: CLOCK, and no trusted lane */
        return;
    }
    in->t_ns = req->t_ns;
    in->cmd_seq = req->cmd_seq;
    in->cmd_t_ns = req->cmd_t_ns;
    in->cmd_valid = cg_arb_from_double(req->nz_g, 1000.0, CG_ARB_CMD_NZ_LIMIT_MG, &in->cmd_nz_mg) == 0;
    in->cmd_valid &= cg_arb_from_double(req->p_dps, 1000.0, CG_ARB_CMD_P_LIMIT_MDPS, &in->cmd_p_mdps) == 0;
    in->cmd_valid &= cg_arb_from_double(req->throttle, 1000.0, CG_ARB_CMD_THR_LIMIT_PM, &in->cmd_thr_pm) == 0;
    if (!in->cmd_valid) in->cmd_nz_mg = in->cmd_p_mdps = in->cmd_thr_pm = 0;
    for (int i = 0; i < CG_ARB_LANES; ++i) {
        const cg_arb_wire_lane_t *w = &req->lane[i];
        cg_arb_lane_t *l = &in->lane[i];
        int ok = w->has_window != 0;
        l->verdict = w->verdict;
        l->verdict_t_ns = ok ? w->verdict_t_ns : 0;
        ok &= cg_arb_from_double(w->alpha_deg, 1000.0, CG_ARB_ALPHA_LIMIT_MDEG, &l->alpha_mdeg) == 0;
        ok &= cg_arb_from_double(w->bank_deg, 1000.0, CG_ARB_BANK_LIMIT_MDEG, &l->bank_mdeg) == 0;
        ok &= cg_arb_from_double(w->ias_mps, 100.0, CG_ARB_IAS_LIMIT_CMPS, &l->ias_cmps) == 0;
        if (!ok) l->alpha_mdeg = l->bank_mdeg = l->ias_cmps = 0;
        l->state_valid = ok;
    }
}

void cg_arb_wire_reply(const cg_arb_output_t *out, uint64_t frame, cg_arb_wire_rep_t *rep)
{
    memset(rep, 0, sizeof(*rep));
    rep->version = CG_ARB_WIRE_VERSION;
    rep->reasons = out->reasons;
    rep->decision = out->decision;
    rep->mode = out->mode;
    rep->lane = out->lane;
    rep->nz_mg = out->nz_mg;
    rep->p_mdps = out->p_mdps;
    rep->thr_pm = out->thr_pm;
    rep->frame = frame;
}

int cg_arb_wire_format_reply(const cg_arb_wire_rep_t *rep, char *buf, size_t n)
{
    char rtext[160];
    return snprintf(buf, n, "%" PRIu64 ",%s,%s,%d,%d,%d,%d,0x%05x,%s", rep->frame, cg_arb_decision_name(rep->decision),
                    cg_arb_mode_name(rep->mode), rep->lane, rep->nz_mg, rep->p_mdps, rep->thr_pm, rep->reasons,
                    cg_arb_reasons_text(rep->reasons, rtext, sizeof(rtext)));
}

int cg_arb_wire_read_request(FILE *f, cg_arb_wire_req_t *req)
{
    char line[CG_ARB_WIRE_LINE_MAX + 2];
    while (fgets(line, sizeof(line), f) != NULL) {
        size_t len = strlen(line);
        int too_long = 0;
        if (len > 0u && line[len - 1u] == '\n') {
            line[--len] = '\0';
        } else if (!feof(f)) {
            int ch;
            too_long = 1;
            while ((ch = fgetc(f)) != EOF && ch != '\n') {
            }
        }
        if (len > 0u && line[len - 1u] == '\r') line[--len] = '\0';
        if (len == 0u && !too_long) continue;
        if (too_long) {
            memset(req, 0, sizeof(*req));
            req->version = CG_ARB_WIRE_VERSION;
            req->flags = CG_ARB_WIRE_PROTOCOL_ERROR;
        } else {
            (void)cg_arb_wire_parse_line(line, req);
        }
        return 1;
    }
    return 0;
}

void cg_arb_wire_serve(const cg_arb_config_t *c, cg_arb_state_t *s, cg_arb_wire_stats_t *st,
                       const cg_arb_wire_req_t *req, cg_arb_wire_rep_t *rep)
{
    cg_arb_input_t in;
    cg_arb_output_t out;
    if (req->version != CG_ARB_WIRE_VERSION || (req->flags & CG_ARB_WIRE_PROTOCOL_ERROR) != 0u)
        st->protocol_errors++;
    cg_arb_wire_to_input(req, s, &in);
    cg_arb_step(c, s, &in, &out);
    st->frames++;
    st->decisions[out.decision]++;
    st->modes[out.mode]++;
    if (out.reasons & CG_ARB_R_LANE_SWITCH) st->lane_switches++;
    for (int b = 0; b < CG_ARB_WIRE_REASON_BITS; ++b)
        if (out.reasons & (1u << b)) st->reason_bits[b]++;
    cg_arb_wire_reply(&out, s->frames, rep);
}

int cg_arb_wire_write_summary(const char *path, const cg_arb_wire_stats_t *st, int complete)
{
    static const char *const reason_names[CG_ARB_WIRE_REASON_BITS] = {
        "BOX", "ALPHA", "SPEED", "BANK", "EXPOSURE", "SLEW", NULL, NULL, "NO_STATE", "CMD_INVALID",
        "CMD_STALE", "CMD_REPLAY", "DWELL", "CLOCK", NULL, NULL, "LANE_SWITCH"};
    char tmp[4096];
    FILE *f;
    int first = 1;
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
    for (int b = 0; b < CG_ARB_WIRE_REASON_BITS; ++b) {
        if (reason_names[b] == NULL) continue;
        fprintf(f, "%s\"%s\": %" PRIu64, first ? "" : ", ", reason_names[b], st->reason_bits[b]);
        first = 0;
    }
    fprintf(f, "}\n}\n");
    if (fclose(f) != 0) {
        (void)remove(tmp);
        return -1;
    }
    return rename(tmp, path) == 0 ? 0 : -1;
}
