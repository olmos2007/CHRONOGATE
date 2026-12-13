#include "cg_generation.h"

#include <string.h>

void cg_generation_init(cg_generation_map_t *m)
{
    memset(m, 0, sizeof(*m));
}

static int is_nil(const uint8_t u[16])
{
    for (int i = 0; i < 16; ++i)
        if (u[i] != 0u) return 0;
    return 1;
}

cg_gen_result_t cg_generation_map(cg_generation_map_t *m, const uint8_t uuid[16], uint64_t *generation)
{
    cg_gen_entry_t *slot;
    cg_gen_result_t r;
    if (is_nil(uuid)) return CG_GEN_INVALID;
    for (uint32_t i = 0; i < m->count; ++i) {
        const cg_gen_entry_t *e = &m->hist[i];
        if (memcmp(e->uuid, uuid, 16) == 0) {
            *generation = e->generation;
            if (e->generation == m->current) return CG_GEN_SAME;
            m->stale++;
            return CG_GEN_STALE;
        }
    }
    if (m->current == UINT64_MAX) return CG_GEN_INVALID;     /* generation space exhausted */
    r = m->current == 0u ? CG_GEN_FIRST : m->forgotten != 0u ? CG_GEN_NEW_UNVERIFIED : CG_GEN_NEW;
    if (r == CG_GEN_NEW_UNVERIFIED) m->unverified++;
    m->current++;
    if (m->count < CG_GEN_HISTORY) {
        slot = &m->hist[m->count++];
    } else {
        slot = &m->hist[m->head];                             /* evict the oldest */
        m->head = (m->head + 1u) % CG_GEN_HISTORY;
        m->forgotten++;
    }
    memcpy(slot->uuid, uuid, 16);
    slot->generation = m->current;
    *generation = m->current;
    return r;
}

static int hexval(char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

int cg_uuid_parse(const char *text, uint8_t out[16])
{
    int k = 0;
    if (strlen(text) != 36u) return -1;
    for (int i = 0; i < 36; ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (text[i] != '-') return -1;
            continue;
        }
        {
            const int hi = hexval(text[i]), lo = i + 1 < 36 ? hexval(text[i + 1]) : -1;
            if (hi < 0 || lo < 0) return -1;
            out[k++] = (uint8_t)(hi * 16 + lo);
            ++i;
        }
    }
    return k == 16 ? 0 : -1;
}

const char *cg_gen_result_name(cg_gen_result_t r)
{
    switch (r) {
    case CG_GEN_FIRST: return "FIRST";
    case CG_GEN_SAME: return "SAME";
    case CG_GEN_NEW: return "NEW";
    case CG_GEN_NEW_UNVERIFIED: return "NEW_UNVERIFIED";
    case CG_GEN_STALE: return "STALE";
    case CG_GEN_INVALID: return "INVALID";
    }
    return "?";
}
