/* Wire fuzzing of both ends of the protocol (hardening). Seeded and deterministic.
 *
 * Monitor side: N rounds (argv[1], default 100000) of requests through cg_server_dispatch, from the
 * session owner and from other clients, at an increasing arrival time:
 *   - valid HELLO, FRAME_BATCH (1..32 frames, plausible and implausible frames, request ids that
 *     repeat or go backwards), GET_STATS, FLUSH, SHUTDOWN;
 *   - the same with 1..4 mutations (bit flip, byte overwrite, truncation, extension with random
 *     bytes, a header field set to a random value);
 *   - pure random bytes of random length;
 *   - every other message misaligned by one byte (the dispatcher must not assume alignment).
 * After every call: the dispatcher agrees with cg_validate_request; a reply has the size, type, schema
 * and total_bytes of its request type; a BATCH_ACK has accepted + rejected == frames when OK and
 * nothing accepted otherwise; the core counted exactly the frames it was given; a HELLO that opened a
 * session left that client as the owner; and the client's own check of every well-formed reply the
 * server built is never INVALID (both ends agree on the contract).
 *
 * Client side: replies the server built, mutated and given a random length, through cg_check_*:
 * a reply whose length, type, total_bytes or echo was damaged is never accepted.
 *
 * Under the host CI's AddressSanitizer/UBSan any out-of-bounds access or undefined behaviour fails
 * the test as well. */
#include <errno.h>
#include <stdlib.h>

#include "cg_client.h"
#include "cg_dispatch.h"
#include "cg_test.h"
#include "cg_test_util.h"

static cg_core_t g_core;
static cg_server_t g_srv;
static cg_reply_buffer_t g_reply;
static cg_dispatch_result_t g_res;
static uint8_t g_digest[CG_DIGEST_BYTES];
static uint64_t g_fake;
static uint64_t g_rng = UINT64_C(0x9E3779B97F4A7C15);

static uint64_t fake_clock(void *ctx)
{
    uint64_t *t = (uint64_t *)ctx;
    *t += 100u;
    return *t;
}

static void null_sink(void *ctx, const cg_event_t *ev)
{
    (void)ctx;
    (void)ev;
}

static uint64_t rnd(void) /* xorshift64* */
{
    g_rng ^= g_rng >> 12;
    g_rng ^= g_rng << 25;
    g_rng ^= g_rng >> 27;
    return g_rng * UINT64_C(2685821657736338717);
}

static uint32_t below(uint32_t n)
{
    return n == 0u ? 0u : (uint32_t)(rnd() % n);
}

#define BUF_BYTES (CG_MAX_WIRE_BYTES + 64u)

typedef union {
    cg_frame_batch_wire_t batch;
    uint8_t raw[BUF_BYTES + 8u];
} msgbuf_t;

static size_t build_hello(uint8_t *b, int good_digest)
{
    cg_hello_msg_wire_t m;
    memset(&m, 0, sizeof(m));
    cg_build_request_header(&m.header, CG_MSG_HELLO, sizeof(m), 0, 0);
    m.hello.min_protocol_version = below(4u) == 0u ? below(5u) : 1u;
    m.hello.max_protocol_version = below(4u) == 0u ? below(5u) : CG_PROTOCOL_VERSION;
    memcpy(m.hello.config_digest, g_digest, sizeof(g_digest));
    if (!good_digest) m.hello.config_digest[below(CG_DIGEST_BYTES)] ^= 0x5au;
    memcpy(b, &m, sizeof(m));
    return sizeof(m);
}

static size_t build_control(uint8_t *b)
{
    static const uint16_t types[] = {CG_MSG_GET_STATS, CG_MSG_FLUSH, CG_MSG_SHUTDOWN};
    cg_control_msg_wire_t m;
    cg_build_request_header(&m.header, types[below(3u)], sizeof(m), 0, 0);
    memcpy(b, &m, sizeof(m));
    return sizeof(m);
}

static size_t build_batch(uint8_t *b, uint64_t *next_request, uint64_t *seq, uint64_t arrival)
{
    cg_frame_batch_wire_t m;
    const uint32_t n = 1u + below(CG_MAX_BATCH);
    const size_t bytes = CG_BATCH_PREFIX_BYTES + n * sizeof(cg_frame_wire_t);
    memset(&m, 0, sizeof(m));
    cg_build_request_header(&m.header, CG_MSG_FRAME_BATCH, (uint32_t)bytes, n, sizeof(cg_frame_wire_t));
    switch (below(8u)) {
    case 0: m.info.request_id = *next_request > 1u ? *next_request - 1u : 1u; break; /* repeat */
    case 1: m.info.request_id = 1u + below(4u); break;                                /* far back */
    default: m.info.request_id = ++*next_request; break;
    }
    m.info.attempt = 1u + below(3u);
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t src = below(10u) == 0u ? 1u + below(9u) : 1u + below(3u); /* mostly configured */
        const uint32_t dom = below(20u) == 0u ? 9u : 1u;
        const uint64_t age = (uint64_t)below(60u) * MS;
        m.frames[i] = mkframe(src, dom, below(50u) == 0u ? 2u : 1u, (*seq)++, arrival > age ? arrival - age : arrival);
        if (below(100u) == 0u) m.frames[i].capture_timestamp_raw = rnd();
        if (below(100u) == 0u) m.frames[i].sequence = rnd();
    }
    memcpy(b, &m, bytes);
    return bytes;
}

static size_t mutate(uint8_t *b, size_t len)
{
    const uint32_t k = 1u + below(4u);
    for (uint32_t i = 0; i < k; ++i) {
        switch (below(6u)) {
        case 0: if (len > 0u) b[below((uint32_t)len)] ^= (uint8_t)(1u << below(8u)); break;
        case 1: if (len > 0u) b[below((uint32_t)len)] = (uint8_t)rnd(); break;
        case 2: len = below((uint32_t)len + 1u); break;
        case 3: {
            const size_t add = 1u + below(200u);
            const size_t to = len + add > BUF_BYTES ? BUF_BYTES : len + add;
            for (size_t j = len; j < to; ++j) b[j] = (uint8_t)rnd();
            len = to;
            break;
        }
        case 4: { /* one header field (offsets 0, 2, 4, 8, 12, 16, 20) */
            static const size_t off[] = {0, 2, 4, 8, 12, 16, 20};
            const size_t o = off[below(7u)];
            const uint32_t v = (uint32_t)rnd();
            if (o + (o < 4u ? 2u : 4u) <= len) memcpy(b + o, &v, o < 4u ? 2u : 4u);
            break;
        }
        default: { /* make total_bytes agree with the (possibly changed) length */
            const uint32_t v = (uint32_t)len;
            if (len >= 12u) memcpy(b + 8, &v, sizeof(v));
            break;
        }
        }
    }
    return len;
}

static size_t expected_reply_size(uint16_t type)
{
    switch (type) {
    case CG_MSG_HELLO: return sizeof(cg_hello_ack_wire_t);
    case CG_MSG_FRAME_BATCH: return sizeof(cg_batch_ack_wire_t);
    case CG_MSG_GET_STATS: return sizeof(cg_stats_reply_wire_t);
    case CG_MSG_FLUSH: return sizeof(cg_flush_ack_wire_t);
    case CG_MSG_SHUTDOWN: return sizeof(cg_shutdown_ack_wire_t);
    default: return 0;
    }
}

typedef struct {
    uint64_t calls, replies, errors, batches_ok, busy, forbidden, duplicate, sessions, random_only;
    uint64_t client_checks, client_rejects;
} stats_t;

/* client-side: a damaged copy of a good reply must never be accepted */
static void client_side(const cg_reply_buffer_t *good, size_t good_len, uint16_t req_type, uint32_t frames,
                        uint64_t request_id, uint32_t attempt, stats_t *st)
{
    cg_reply_buffer_t r;
    size_t len = good_len;
    int damaged = 0;
    cg_ack_kind_t k;
    memcpy(&r, good, sizeof(r));
    switch (below(5u)) {
    case 0: len = below((uint32_t)sizeof(r) + 1u); damaged = len != good_len; break;
    case 1: r.header.message_type = (uint16_t)(r.header.message_type ^ (1u << below(16u))); damaged = 1; break;
    case 2: r.header.total_bytes ^= 1u << below(32u); damaged = 1; break;
    case 3:
        if (req_type == CG_MSG_FRAME_BATCH) { r.batch.request_id ^= UINT64_C(1) << below(64u); damaged = 1; }
        break;
    default: break; /* undamaged */
    }
    switch (req_type) {
    case CG_MSG_HELLO: k = cg_check_hello_ack(&r.hello, len, g_digest, NULL, 0); break;
    case CG_MSG_FRAME_BATCH: k = cg_check_batch_ack(&r.batch, len, frames, request_id, attempt, NULL, 0); break;
    case CG_MSG_GET_STATS: k = cg_check_stats_reply(&r.stats, len, NULL, 0); break;
    case CG_MSG_FLUSH: k = cg_check_flush_ack(&r.flush, len, NULL, 0); break;
    case CG_MSG_SHUTDOWN: k = cg_check_shutdown_ack(&r.shutdown, len, NULL, 0); break;
    default: return;
    }
    st->client_checks++;
    if (damaged) {
        CHECK(k == CG_ACK_INVALID);
        st->client_rejects++;
    } else if (!(req_type == CG_MSG_HELLO && good->header.status == CG_STATUS_CONFIG_MISMATCH)) {
        /* the server's own well-formed reply: the client must not call it a protocol violation
         * (a HELLO refused for a config mismatch carries the server's digest, which the client checks) */
        CHECK(k != CG_ACK_INVALID);
    }
}

static void one_round(stats_t *st, uint64_t *arrival, uint64_t *next_request, uint64_t *seq)
{
    static msgbuf_t buf;
    const int misalign = (int)(st->calls & 1u);
    uint8_t *b = buf.raw + misalign;
    uint64_t client;
    size_t len;
    int mutated = 0;
    const uint32_t pick = below(100u);
    cg_message_header_wire_t vh;
    int verr;
    uint64_t frames_before;
    uint64_t session_before;
    uint16_t type = 0;
    uint32_t frames = 0;
    uint64_t request_id = 0;
    uint32_t attempt = 0;

    *arrival += (uint64_t)below(20u) * MS;
    client = below(20u) != 0u ? 7u : 8u + below(2u); /* 7 is the replay client; 8 and 9 intrude */
    memset(buf.raw, 0, sizeof(buf.raw));
    if (pick < 5u) {
        len = below(BUF_BYTES + 1u);
        for (size_t i = 0; i < len; ++i) b[i] = (uint8_t)rnd();
        st->random_only++;
    } else {
        if (pick < 12u) len = build_hello(b, below(8u) != 0u);
        else if (pick < 22u) len = build_control(b);
        else len = build_batch(b, next_request, seq, *arrival);
        if (below(3u) == 0u) { len = mutate(b, len); mutated = 1; }
    }
    if (len >= sizeof(uint16_t)) memcpy(&type, b, sizeof(type));
    if (type == CG_MSG_FRAME_BATCH && len >= CG_BATCH_PREFIX_BYTES) {
        cg_batch_info_wire_t info;
        cg_message_header_wire_t h;
        memcpy(&h, b, sizeof(h));
        memcpy(&info, b + sizeof(h), sizeof(info));
        frames = h.frame_count;
        request_id = info.request_id;
        attempt = info.attempt;
    }
    verr = cg_validate_request(b, len, &vh);
    frames_before = g_core.stats.frames_received;
    session_before = g_srv.session_id;
    memset(&g_reply, 0xa5, sizeof(g_reply));
    cg_server_dispatch(&g_srv, b, len, client, *arrival, &g_reply, &g_res);
    st->calls++;
    (void)mutated;

    if (verr != 0) {
        CHECK(g_res.kind == CG_DISPATCH_ERROR && g_res.error == verr);
        CHECK(g_core.stats.frames_received == frames_before);
        st->errors++;
        return;
    }
    if (g_res.kind == CG_DISPATCH_ERROR) {
        /* the only refusal of a valid request: a session's request id going backwards */
        CHECK(type == CG_MSG_FRAME_BATCH && g_res.error == EINVAL && client == g_srv.session_client);
        CHECK(g_core.stats.frames_received == frames_before);
        st->errors++;
        return;
    }
    st->replies++;
    CHECK(g_res.reply_len == expected_reply_size(type));
    CHECK(g_reply.header.message_type == (uint16_t)(type + 0x100u));
    CHECK(g_reply.header.schema_version == CG_SCHEMA_VERSION);
    CHECK(g_reply.header.total_bytes == g_res.reply_len);
    if (type == CG_MSG_FRAME_BATCH) {
        const uint32_t s = g_reply.header.status;
        CHECK(g_res.is_batch && g_res.frames == frames);
        CHECK(g_reply.batch.request_id == request_id && g_reply.batch.attempt == attempt);
        if (s == CG_STATUS_OK) {
            CHECK(g_reply.batch.accepted_frames + g_reply.batch.rejected_frames == frames);
            CHECK(g_core.stats.frames_received == frames_before + frames);
            st->batches_ok++;
        } else {
            CHECK(s == CG_STATUS_BUSY || s == CG_STATUS_FORBIDDEN || s == CG_STATUS_DUPLICATE);
            CHECK(g_reply.batch.accepted_frames == 0u && g_reply.batch.rejected_frames == 0u);
            CHECK(g_core.stats.frames_received == frames_before);
            if (s == CG_STATUS_BUSY) st->busy++;
            else if (s == CG_STATUS_FORBIDDEN) st->forbidden++;
            else st->duplicate++;
        }
    } else {
        CHECK(g_core.stats.frames_received == frames_before);
    }
    if (type == CG_MSG_HELLO && g_reply.header.status == CG_STATUS_OK) {
        CHECK(g_srv.session_active && g_srv.session_client == client);
        st->sessions++;
        /* a new session starts its request ids again; a HELLO inside the session changes nothing */
        if (client == 7u && g_srv.session_id != session_before) *next_request = 0;
    }
    /* a mutated request id that the server took moves its "last request" forward: follow it, so
     * that the valid batches after it are not all refused as going backwards */
    if (type == CG_MSG_FRAME_BATCH && client == 7u && request_id > *next_request) *next_request = request_id;
    if (type == CG_MSG_FLUSH) cg_server_finish_flush(&g_reply, 1);
    client_side(&g_reply, g_res.reply_len, type, frames, request_id, attempt, st);
}

int main(int argc, char **argv)
{
    const uint64_t rounds = argc > 1 ? strtoull(argv[1], NULL, 10) : 100000u;
    cg_config_t cfg;
    stats_t st;
    uint64_t arrival = T0;
    uint64_t next_request = 0;
    uint64_t seq = 0;
    memset(&st, 0, sizeof(st));
    CHECK(load_config_or_die(k_three_sensor_config, &cfg) == 0);
    CHECK(cg_core_init(&g_core, &cfg, null_sink, NULL) == 0);
    cg_server_init(&g_srv, &g_core, fake_clock, &g_fake, 1);
    cg_config_digest(&cfg, g_digest);
    for (uint64_t i = 0; i < rounds && cg_test_failures < 20; ++i) {
        one_round(&st, &arrival, &next_request, &seq);
        if (below(2000u) == 0u) cg_server_tick(&g_srv, arrival);
        if (below(5000u) == 0u) cg_server_client_disconnected(&g_srv, 7u, arrival);
        /* an intruder that took the session goes away (or crashes) after a while */
        if (g_srv.session_active && g_srv.session_client != 7u && below(50u) == 0u)
            cg_server_client_disconnected(&g_srv, g_srv.session_client, arrival);
    }
    printf("test_wire_fuzz: %llu requests (%llu pure random): %llu replies, %llu refused; batches OK %llu, "
           "BUSY %llu, FORBIDDEN %llu, DUPLICATE %llu; %llu sessions; %llu client checks, %llu damaged replies "
           "rejected\n",
           (unsigned long long)st.calls, (unsigned long long)st.random_only, (unsigned long long)st.replies,
           (unsigned long long)st.errors, (unsigned long long)st.batches_ok, (unsigned long long)st.busy,
           (unsigned long long)st.forbidden, (unsigned long long)st.duplicate, (unsigned long long)st.sessions,
           (unsigned long long)st.client_checks, (unsigned long long)st.client_rejects);
    CHECK(st.batches_ok > 0u && st.sessions > 0u && st.errors > 0u);
    TEST_MAIN_END("test_wire_fuzz");
}
