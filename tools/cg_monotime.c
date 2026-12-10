/* Portable CLOCK_MONOTONIC seconds for the shell supervisor. No calendar clock. */
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

int main(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0 || ts.tv_sec < 0) {
        perror("cg_monotime");
        return 1;
    }
    if (printf("%" PRIuMAX "\n", (uintmax_t)ts.tv_sec) < 0 || fflush(stdout) != 0) return 1;
    return 0;
}
