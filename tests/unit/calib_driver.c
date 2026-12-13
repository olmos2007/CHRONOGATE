/* Trace driver for cg_calib (tests/tools/test_calib.py). stdin lines:
 *   P num den lat_min lat_max ppm target holdover max_holdover   -> init
 *   A raw arrival                                                 -> "A <status>"
 *   M raw                                                         -> "M <lo> <hi>" or "M -"
 *   S now                                                         -> "S <status>"
 *   V                                                             -> "V <vertices> <simplifications>"  */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "cg_calib.h"

int main(void)
{
    char line[256];
    cg_calib_t c;
    memset(&c, 0, sizeof(c));
    while (fgets(line, sizeof(line), stdin) != NULL) {
        cg_calib_params_t p;
        uint64_t a, b;
        if (sscanf(line, "P %" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu32 " %" SCNu64 " %" SCNu64 " %" SCNu64,
                   &p.nominal_num, &p.nominal_den, &p.lat_min_ns, &p.lat_max_ns, &p.max_drift_ppm, &p.target_ns,
                   &p.holdover_ns, &p.max_holdover_ns) == 8) {
            printf("P %d\n", cg_calib_init(&c, &p));
        } else if (sscanf(line, "A %" SCNu64 " %" SCNu64, &a, &b) == 2) {
            printf("A %s\n", cg_calib_status_name(cg_calib_add(&c, a, b)));
        } else if (sscanf(line, "M %" SCNu64, &a) == 1) {
            uint64_t lo, hi;
            if (cg_calib_map(&c, a, &lo, &hi) == 0) printf("M %" PRIu64 " %" PRIu64 "\n", lo, hi);
            else printf("M -\n");
        } else if (sscanf(line, "S %" SCNu64, &a) == 1) {
            printf("S %s\n", cg_calib_status_name(cg_calib_status(&c, a)));
        } else if (line[0] == 'V') {
            printf("V %" PRIu32 " %" PRIu64 "\n", c.n, c.simplifications);
        }
        fflush(stdout);
    }
    return 0;
}
