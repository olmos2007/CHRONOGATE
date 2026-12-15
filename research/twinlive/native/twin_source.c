/* Synthetic 20 Hz input for CHRONOGATE host diagnostics. No control or acquisition APIs. */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum scenario { NOMINAL, LOSS, COORDINATED, PAIRED_BIAS, N1_BIAS, DROPOUT,
                ALL_BIAS, LOSS_AND_N1, OMIT, INVENTORY_FAULT, MODE_COUNT };
static const char *const names[MODE_COUNT] = {
    "nominal", "loss", "coordinated", "paired_bias", "n1_bias", "dropout",
    "all_bias", "loss_and_n1", "omit", "inventory_fault"
};

static uint32_t rng = UINT32_C(17);
static double noise(double half_width)
{
    rng = rng * UINT32_C(1664525) + UINT32_C(1013904223);
    return ((double)rng / 2147483648.0 - 1.0) * half_width;
}

static const uint64_t period = UINT64_C(50000000);
static const uint64_t sec = UINT64_C(1000000000);

static int read_ns(uint64_t *out)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) != 0) return -1;
    *out = (uint64_t)t.tv_sec * sec + (uint64_t)t.tv_nsec;
    return 0;
}

static int pace(uint64_t deadline, uint64_t *late)
{
    for (;;) {
        uint64_t now;
        if (read_ns(&now) != 0) return -1;
        if (now >= deadline) {
            *late = now - deadline;
            return 0;
        }
        const uint64_t wait = deadline - now;
        struct timespec ts = {(time_t)(wait / sec), (long)(wait % sec)};
        if (nanosleep(&ts, NULL) != 0 && errno != EINTR) return -1;
    }
}

static int arg_uint(const char *s, uint32_t max, uint32_t *value)
{
    char *end;
    if (*s < '0' || *s > '9') return -1;
    errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    if (errno || *end || v == 0 || v > max) return -1;
    *value = (uint32_t)v;
    return 0;
}

static int usage(void)
{
    fputs("Synthetic experiment only. Usage: twin_source [--case NAME] "
          "[--fast] [--seconds 1..3600] [--seed N] [--no-inventory]\n"
          "cases:", stderr);
    for (int i = 0; i < MODE_COUNT; ++i) fprintf(stderr, " %s", names[i]);
    fputc('\n', stderr);
    return 2;
}

int main(int argc, char **argv)
{
    int mode = NOMINAL, fast = 0, inventory_enabled = 1;
    uint32_t seconds = 20;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--case") && i + 1 < argc) {
            ++i;
            for (mode = 0; mode < MODE_COUNT && strcmp(argv[i], names[mode]); ++mode) {}
            if (mode == MODE_COUNT) return usage();
        } else if (!strcmp(argv[i], "--fast")) fast = 1;
        else if (!strcmp(argv[i], "--no-inventory")) inventory_enabled = 0;
        else if (!strcmp(argv[i], "--seconds") && i+1 < argc) {
            if (arg_uint(argv[++i], 3600, &seconds)) return usage();
        } else if (!strcmp(argv[i], "--seed") && i+1 < argc) {
            if (arg_uint(argv[++i], UINT32_MAX, &rng)) return usage();
        } else return usage();
    }
    const uint32_t planned = seconds * 20 + 1;
    const uint32_t seed = rng;
    uint32_t written = 0, omitted = 0, rejected = 0, late_periods = 0;
    double tank = 0, inventory = 0, previous_flow = 0, previous_meter = 0;
    uint64_t start = 0, max_late = 0;
    int failed = 0;
    signal(SIGPIPE, SIG_IGN);
    if (printf("time_s,n1_pct,fuel_kg_h,egt_c,verdict,n1_check_pct,tank_used_kg%s\n",
               inventory_enabled ? ",inventory_used_kg" : "") < 0 || fflush(stdout)) failed = 1;
    if (!fast && read_ns(&start)) failed = 1;
    for (uint32_t k = 0; k < planned && !failed; ++k) {
        uint64_t late = 0;
        if (!fast && pace(start + k * period, &late)) {
            failed = 1;
            break;
        }
        if (late > max_late) max_late = late;
        if (late >= period) ++late_periods;
        /* Event time is simulated. Wall-clock lateness is reported separately. */
        const double t = k / 20.0;
        const double n = 75 + 6 * sin(fmax(0., t - 10.) * 1.7);
        const double nfrac = n / 100.;
        const double nominal = 2400. * nfrac * nfrac * nfrac;
        const int active = k >= 240;
        const int physical_loss = active && (mode == LOSS || mode == LOSS_AND_N1);
        const int bad_meter = active && (mode == COORDINATED || mode == ALL_BIAS);
        const int bad_inventory = active && (mode == ALL_BIAS || mode == INVENTORY_FAULT);
        const int apparent_loss = physical_loss || bad_meter || (active && mode == PAIRED_BIAS);
        const double flow = physical_loss || bad_inventory ? nominal / .96 : nominal;
        const double meter = physical_loss || bad_meter ? nominal / .96 : nominal;
        /* Independent simulated sensors. Neither mass channel integrates the
           reported primary flow. ALL_BIAS and LOSS intentionally alias. */
        tank += (k ? .025 / 3600. : 0.) * (meter + previous_meter) * (1 + noise(.002));
        inventory += (k ? .025 / 3600. : 0.) * (flow + previous_flow) * (1 + noise(.003));
        previous_flow = flow;
        previous_meter = meter;
        const double n1_error = active && (mode == N1_BIAS || mode == LOSS_AND_N1) ? -.8 : 0.;
        const double rpm = n + n1_error + noise(.06);
        const double fuel = (apparent_loss ? nominal / .96 : nominal) * (1 + noise(.005));
        const double egt = 400 + 5.5 * n + (apparent_loss ? 12.5 : 0.) + noise(1.8);
        const double check = n + noise(.06);
        const int outage = k >= 362 && k <= 366;
        if (mode == OMIT && outage) {
            ++omitted;
            continue;
        }
        const int reject = mode == DROPOUT && outage;
        if (printf("%.2f,%.6f,%.6f,%.6f,%s,%.6f,%.9f", t, rpm, fuel, egt,
                   reject ? "INDETERMINATE" : "PASS", check, tank) < 0 ||
            (inventory_enabled && printf(",%.9f", inventory) < 0) ||
            putchar('\n') == EOF || fflush(stdout)) {
            failed = 1;
            break;
        }
        ++written;
        rejected += (uint32_t)reject;
    }
    fprintf(stderr, "synthetic=1 mode=%s seed=%" PRIu32 " paced=%d inventory=%d planned=%" PRIu32
            " written=%" PRIu32 " omitted=%" PRIu32 " incomplete=%" PRIu32
            " indeterminate=%" PRIu32 " late_frames_50ms=%" PRIu32
            " max_start_late_ns=%" PRIu64 " error=%d\n", names[mode], seed, !fast,
            inventory_enabled, planned, written, omitted, planned-written-omitted,
            rejected, late_periods, max_late, failed);
    return failed;
}
