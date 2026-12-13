/* Source generation adapter (V3.3 stage F2).
 *
 * The core's generation contract (cg_sequence.h) needs source_boot_id to be a MONOTONIC generation
 * number: a greater one is a restart, a smaller one is refused as STALE_EPOCH. Real sources often
 * identify a boot by an opaque random 128-bit UUID instead. This adapter, on the producer side of the
 * monitor (replay client or source gateway), turns UUIDs into generation numbers:
 *   FIRST           the first UUID of the session: generation 1;
 *   SAME            the current UUID: the current generation;
 *   NEW             a UUID never seen: the next generation (a restart);
 *   NEW_UNVERIFIED  a UUID not in the bounded history after the history overflowed: it is given the
 *                   next generation, but an old generation evicted from the history cannot be told
 *                   from a new one (trust status, counted in `unverified`);
 *   STALE           a UUID of an earlier generation (rollback or replay): its OLD number is returned,
 *                   so the core refuses the frame as STALE_EPOCH;
 *   INVALID         the nil UUID.
 * Bounded (CG_GEN_HISTORY entries), no allocation, portable. */
#ifndef CG_GENERATION_H
#define CG_GENERATION_H

#include <stdint.h>

#define CG_GEN_HISTORY 16

typedef enum {
    CG_GEN_FIRST = 0,
    CG_GEN_SAME,
    CG_GEN_NEW,
    CG_GEN_NEW_UNVERIFIED,
    CG_GEN_STALE,
    CG_GEN_INVALID
} cg_gen_result_t;

typedef struct {
    uint8_t uuid[16];
    uint64_t generation;
} cg_gen_entry_t;

typedef struct {
    cg_gen_entry_t hist[CG_GEN_HISTORY];   /* ring of the most recent generations */
    uint32_t count, head;
    uint64_t current;                      /* 0 before the first UUID */
    uint64_t forgotten;                    /* generations evicted from the history */
    uint64_t unverified, stale;            /* counters */
} cg_generation_map_t;

void cg_generation_init(cg_generation_map_t *m);
cg_gen_result_t cg_generation_map(cg_generation_map_t *m, const uint8_t uuid[16], uint64_t *generation);
/* Parses "xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx" (hex, either case). Returns 0 or -1. */
int cg_uuid_parse(const char *text, uint8_t out[16]);
const char *cg_gen_result_name(cg_gen_result_t r);

#endif /* CG_GENERATION_H */
