/* cg_arbiter_client - drives the arbiter resource manager with the text frames of cg_arbiter_host.
 *
 * NOT yet built or run with a real SDP: TARGET-PENDING in docs/CLAIMS.md.
 *
 *   cg_arbiter_client [-d /dev/cg_arbiter] [--reset] [--summary FILE.json] < frames.csv > answers.csv
 *
 * Reads the same request lines as cg_arbiter_host (arbiter/cg_arbiter_host.c), converts each with the
 * shared cg_arb_wire_read_request(), sends it with CG_ARB_DCMD_STEP and prints the answer in the same
 * format, so `cmp` of the two outputs on the target shows that the resource manager decides exactly
 * like the process the host tests check. A line that cannot be parsed is still sent (flagged as a
 * protocol error) and answered with a FALLBACK frame, as by the host process.
 * Exit 0 at end of input without protocol or I/O errors, 1 otherwise, 2 for bad arguments.
 */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cg_arbiter_devctl.h"

int main(int argc, char **argv)
{
    const char *device = CG_ARB_DEVICE, *summary_path = NULL;
    int reset = 0, io_error = 0;
    uint64_t protocol_errors = 0;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) device = argv[++i];
        else if (strcmp(argv[i], "--reset") == 0) reset = 1;
        else if (strcmp(argv[i], "--summary") == 0 && i + 1 < argc) summary_path = argv[++i];
        else {
            fprintf(stderr, "usage: %s [-d DEVICE] [--reset] [--summary FILE.json]\n", argv[0]);
            return 2;
        }
    }
    const int fd = open(device, O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "cg_arbiter_client: open(%s): %s\n", device, strerror(errno));
        return 1;
    }
    if (reset) {
        const int e = devctl(fd, CG_ARB_DCMD_RESET, NULL, 0, NULL);
        if (e != EOK) {
            fprintf(stderr, "cg_arbiter_client: reset: %s (start cg_arbiter_rm with --allow-reset)\n", strerror(e));
            close(fd);
            return 1;
        }
    }

    cg_arb_devctl_step_t step;
    while (cg_arb_wire_read_request(stdin, &step.req) == 1) {
        char text[256];
        if (step.req.flags & CG_ARB_WIRE_PROTOCOL_ERROR) protocol_errors++;
        const int e = devctl(fd, CG_ARB_DCMD_STEP, &step, sizeof(step), NULL);
        if (e != EOK) {
            fprintf(stderr, "cg_arbiter_client: step: %s\n", strerror(e));
            io_error = 1;
            break;
        }
        (void)cg_arb_wire_format_reply(&step.rep, text, sizeof(text));
        if (printf("%s\n", text) < 0 || fflush(stdout) != 0) {
            io_error = 1;
            break;
        }
    }
    if (ferror(stdin)) io_error = 1;

    cg_arb_devctl_status_t status;
    memset(&status, 0, sizeof(status));
    const int e = devctl(fd, CG_ARB_DCMD_STATUS, &status, sizeof(status), NULL);
    if (e != EOK) {
        fprintf(stderr, "cg_arbiter_client: status: %s\n", strerror(e));
        io_error = 1;
    } else {
        fprintf(stderr,
                "cg_arbiter_client: %" PRIu64 " frames, ACCEPT %" PRIu64 " CLAMP %" PRIu64 " FALLBACK %" PRIu64
                ", %" PRIu64 " protocol error(s), slowest frame %" PRIu64 " ns\n",
                status.stats.frames, status.stats.decisions[0], status.stats.decisions[1],
                status.stats.decisions[2], status.stats.protocol_errors, status.max_step_ns);
        if (summary_path != NULL && cg_arb_wire_write_summary(summary_path, &status.stats, !io_error) != 0) {
            fprintf(stderr, "cg_arbiter_client: cannot write %s\n", summary_path);
            io_error = 1;
        }
    }
    close(fd);
    return (io_error || protocol_errors > 0u) ? 1 : 0;
}
