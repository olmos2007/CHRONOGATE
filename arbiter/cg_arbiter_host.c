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
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cg_arbiter.h"
#include "cg_arbiter_wire.h"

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
    cg_arb_wire_stats_t stats;
    cg_arb_wire_req_t req;
    int io_error = 0;
    memset(&stats, 0, sizeof(stats));
    cg_arb_init(&st, &cfg);
    while (cg_arb_wire_read_request(stdin, &req) == 1) {
        cg_arb_wire_rep_t rep;
        char text[256];
        cg_arb_wire_serve(&cfg, &st, &stats, &req, &rep);
        (void)cg_arb_wire_format_reply(&rep, text, sizeof(text));
        if (printf("%s\n", text) < 0 || fflush(stdout) != 0) {
            io_error = 1;
            break;
        }
    }
    if (ferror(stdin)) io_error = 1;
    if (summary_path != NULL && cg_arb_wire_write_summary(summary_path, &stats, !io_error) != 0) {
        fprintf(stderr, "cg_arbiter_host: cannot write %s\n", summary_path);
        io_error = 1;
    }
    if (stats.protocol_errors > 0u)
        fprintf(stderr, "cg_arbiter_host: %" PRIu64 " protocol error(s)\n", stats.protocol_errors);
    return (io_error || stats.protocol_errors > 0u) ? 1 : 0;
}
