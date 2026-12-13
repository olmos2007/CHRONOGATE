/* Command dispatch, session rules, SHUTDOWN policy and disconnect handling. */
#include <errno.h>

#include "cg_dispatch.h"
#include "cg_test.h"
#include "cg_test_util.h"

static cg_core_t g_core;
static collector_t g_col;
static cg_server_t g_srv;
static cg_reply_buffer_t g_reply;
static cg_dispatch_result_t g_res;

static uint64_t fake_clock(void *ctx)
{
    uint64_t *t = (uint64_t *)ctx;
    *t += 250u;
    return *t;
}
static uint64_t g_fake_time;
static uint8_t g_digest[CG_DIGEST_BYTES]; /* the client's config digest (P0-10) */
static uint64_t g_request;

static void setup(int allow_shutdown)
{
    cg_config_t cfg;
    CHECK(load_config_or_die(k_three_sensor_config, &cfg) == 0);
    collector_reset(&g_col);
    CHECK(cg_core_init(&g_core, &cfg, collector_sink, &g_col) == 0);
    cg_server_init(&g_srv, &g_core, fake_clock, &g_fake_time, allow_shutdown);
    cg_config_digest(&cfg, g_digest); /* same config as the server unless a test changes it */
    g_request = 0;
}


static void hello(uint64_t client, uint32_t vmin, uint32_t vmax)
{
    cg_hello_msg_wire_t m;
    memset(&m, 0, sizeof(m));
    cg_build_request_header(&m.header, CG_MSG_HELLO, sizeof(m), 0, 0);
    m.hello.min_protocol_version = vmin;
    m.hello.max_protocol_version = vmax;
    memcpy(m.hello.config_digest, g_digest, sizeof(g_digest));
    cg_server_dispatch(&g_srv, &m, sizeof(m), client, T0, &g_reply, &g_res);
}

static void control(uint16_t type, uint64_t client)
{
    cg_control_msg_wire_t m;
    cg_build_request_header(&m.header, type, sizeof(m), 0, 0);
    cg_server_dispatch(&g_srv, &m, sizeof(m), client, T0 + 500 * MS, &g_reply, &g_res);
}


static void batch_req(uint64_t client, uint32_t n, uint64_t first_seq, uint64_t request_id, uint32_t attempt)
{
    cg_frame_batch_wire_t m;
    const size_t bytes = CG_BATCH_PREFIX_BYTES + n * sizeof(cg_frame_wire_t);
    memset(&m, 0, sizeof(m));
    cg_build_request_header(&m.header, CG_MSG_FRAME_BATCH, (uint32_t)bytes, n, sizeof(cg_frame_wire_t));
    m.info.request_id = request_id;
    m.info.attempt = attempt;
    for (uint32_t i = 0; i < n; ++i) m.frames[i] = mkframe(1, 1, 1, first_seq + i, T0 + (first_seq + i) * 10 * MS);
    cg_server_dispatch(&g_srv, &m, bytes, client, T0 + (first_seq + n) * 10 * MS, &g_reply, &g_res);
}

static void batch(uint64_t client, uint32_t n, uint64_t first_seq)
{
    batch_req(client, n, first_seq, ++g_request, 1);
}

static void test_session_flow(void)
{
    setup(0);
    /* batch before HELLO is answered, but forbidden */
    batch(7, 2, 0);
    CHECK(g_res.kind == CG_DISPATCH_REPLY);
    CHECK(g_reply.header.message_type == CG_REPLY_BATCH_ACK);
    CHECK(g_reply.header.status == CG_STATUS_FORBIDDEN);
    CHECK_EQ_U64(g_reply.batch.accepted_frames, 0);

    hello(7, 1, 3);
    CHECK(g_res.kind == CG_DISPATCH_REPLY);
    CHECK(g_reply.header.status == CG_STATUS_OK);
    CHECK_EQ_U64(g_res.reply_len, sizeof(cg_hello_ack_wire_t));
    CHECK(g_reply.header.message_type == CG_REPLY_HELLO_ACK);
    CHECK(g_reply.header.status == CG_STATUS_OK);
    CHECK_EQ_U64(g_reply.header.total_bytes, sizeof(cg_hello_ack_wire_t));
    CHECK_EQ_U64(g_reply.hello.negotiated_version, CG_PROTOCOL_VERSION);
    CHECK_EQ_U64(g_reply.hello.max_batch, CG_MAX_BATCH);
    CHECK_EQ_U64(g_reply.hello.capabilities & CG_CAP_DEMO_SHUTDOWN, 0);

    /* a second client is refused while the session is active */
    hello(8, CG_PROTOCOL_VERSION, CG_PROTOCOL_VERSION);
    CHECK(g_reply.header.status == CG_STATUS_FORBIDDEN);

    batch(7, 4, 0);
    CHECK(g_reply.header.status == CG_STATUS_OK);
    CHECK_EQ_U64(g_reply.batch.accepted_frames, 4);
    CHECK_EQ_U64(g_res.reply_len, sizeof(cg_batch_ack_wire_t));
    CHECK(g_reply.batch.core_processing_ns > 0u);
    CHECK(g_res.is_batch && g_res.frames == 4u);

    control(CG_MSG_GET_STATS, 7);
    CHECK(g_reply.header.message_type == CG_REPLY_STATS);
    CHECK_EQ_U64(g_res.reply_len, sizeof(cg_stats_reply_wire_t));
    CHECK_EQ_U64(g_reply.stats.frames_received, 4);
    CHECK(g_reply.stats.state_flags & CG_STATE_SESSION_ACTIVE);

    control(CG_MSG_FLUSH, 7);
    CHECK(g_reply.header.message_type == CG_REPLY_FLUSH_ACK);
    CHECK(g_reply.header.status == CG_STATUS_OK);
    CHECK_EQ_U64(g_res.reply_len, sizeof(cg_flush_ack_wire_t));
    CHECK(g_res.flush_barrier == 1);
    CHECK(g_reply.flush.flush_flags == CG_FLUSH_CORE_DONE);
    cg_server_finish_flush(&g_reply, 1);
    CHECK(g_reply.flush.flush_flags == (CG_FLUSH_CORE_DONE | CG_FLUSH_LOGS_DRAINED));
    cg_server_finish_flush(&g_reply, 0); /* a later failure turns the reply into INTERNAL */
    CHECK(g_reply.header.status == CG_STATUS_INTERNAL);

    /* clean disconnect after FLUSH: no CLIENT_DISCONNECTED event */
    cg_server_client_disconnected(&g_srv, 7, T0 + 600 * MS);
    CHECK_EQ_U64(g_col.by_type[CG_EV_CLIENT_DISCONNECTED], 0);
    CHECK(!g_srv.session_active);

    /* the other client can now start a fresh session */
    hello(8, CG_PROTOCOL_VERSION, CG_PROTOCOL_VERSION);
    CHECK(g_reply.header.status == CG_STATUS_OK);
    CHECK_EQ_U64(g_srv.session_id, 2);
}

static void test_unclean_disconnect_and_version(void)
{
    setup(0);
    hello(3, CG_PROTOCOL_VERSION + 1u, 5);
    CHECK(g_reply.header.status == CG_STATUS_BAD_VERSION);
    CHECK(!g_srv.session_active);
    hello(3, 1, 1); /* protocol 1 (v1 clients) is no longer accepted */
    CHECK(g_reply.header.status == CG_STATUS_BAD_VERSION);
    hello(3, CG_PROTOCOL_VERSION, CG_PROTOCOL_VERSION);
    batch(3, 3, 0);
    /* pulses from someone else's disconnect are ignored */
    cg_server_client_disconnected(&g_srv, 99, T0);
    CHECK(g_srv.session_active);
    cg_server_client_disconnected(&g_srv, 3, T0 + 600 * MS);
    CHECK_EQ_U64(g_col.by_type[CG_EV_CLIENT_DISCONNECTED], 1);
    CHECK(!g_srv.session_active);
}

static void test_shutdown_policy(void)
{
    setup(0);
    hello(1, CG_PROTOCOL_VERSION, CG_PROTOCOL_VERSION);
    control(CG_MSG_SHUTDOWN, 1);
    CHECK(g_reply.header.message_type == CG_REPLY_SHUTDOWN_ACK);
    CHECK(g_reply.header.status == CG_STATUS_FORBIDDEN);
    CHECK(g_res.stop == 0);
    CHECK_EQ_U64(g_res.reply_len, sizeof(cg_shutdown_ack_wire_t));

    setup(1);
    hello(1, CG_PROTOCOL_VERSION, CG_PROTOCOL_VERSION);
    CHECK(g_reply.hello.capabilities & CG_CAP_DEMO_SHUTDOWN);
    control(CG_MSG_SHUTDOWN, 2); /* not the session owner */
    CHECK(g_reply.header.status == CG_STATUS_FORBIDDEN);
    CHECK(g_res.stop == 0);
    control(CG_MSG_SHUTDOWN, 1);
    CHECK(g_reply.header.status == CG_STATUS_OK);
    CHECK_EQ_U64(g_reply.shutdown.server_state, CG_SERVER_STOPPING);
    CHECK(g_res.stop == 1);
}

static void test_transport_errors(void)
{
    unsigned char junk[8] = { 0 };
    setup(0);
    cg_server_dispatch(&g_srv, junk, sizeof(junk), 1, T0, &g_reply, &g_res);
    CHECK(g_res.kind == CG_DISPATCH_ERROR && g_res.error == EINVAL);
    {
        cg_control_msg_wire_t m;
        cg_build_request_header(&m.header, 0x4777, sizeof(m), 0, 0);
        cg_server_dispatch(&g_srv, &m, sizeof(m), 1, T0, &g_reply, &g_res);
        CHECK(g_res.kind == CG_DISPATCH_ERROR && g_res.error == ENOSYS);
        CHECK_EQ_U64(g_res.request_type, 0x4777);
    }
    /* protocol 3 shapes: a batch without request_id / attempt, and the old (v2) batch size */
    hello(1, CG_PROTOCOL_VERSION, CG_PROTOCOL_VERSION);
    batch_req(1, 2, 0, 0, 1);
    CHECK(g_res.kind == CG_DISPATCH_ERROR && g_res.error == EINVAL);
    batch_req(1, 2, 0, 1, 0);
    CHECK(g_res.kind == CG_DISPATCH_ERROR && g_res.error == EINVAL);
    {
        cg_frame_batch_wire_t m;
        const size_t v2_bytes = sizeof(cg_message_header_wire_t) + 2u * sizeof(cg_frame_wire_t);
        memset(&m, 0, sizeof(m));
        cg_build_request_header(&m.header, CG_MSG_FRAME_BATCH, (uint32_t)v2_bytes, 2, sizeof(cg_frame_wire_t));
        cg_server_dispatch(&g_srv, &m, v2_bytes, 1, T0, &g_reply, &g_res);
        CHECK(g_res.kind == CG_DISPATCH_ERROR && g_res.error == EINVAL);
    }
}

/* Swiss-clock P0-10 (T09/T10/T34): a client with another configuration never gets a session. */
static void test_config_mismatch_refused_before_data(void)
{
    cg_config_t other;
    setup(0);
    CHECK(load_config_or_die(k_three_sensor_config, &other) == 0);
    other.groups[0].max_skew_ns += 1u;               /* one threshold differs */
    cg_config_digest(&other, g_digest);
    hello(5, CG_PROTOCOL_VERSION, CG_PROTOCOL_VERSION);
    CHECK(g_res.kind == CG_DISPATCH_REPLY);
    CHECK(g_reply.header.status == CG_STATUS_CONFIG_MISMATCH);
    CHECK(!g_srv.session_active);
    CHECK_EQ_U64(g_srv.config_mismatches, 1);
    /* the ACK names the server's configuration, so the client can tell the two apart */
    CHECK(memcmp(g_reply.hello.config_digest, g_srv.config_digest, CG_DIGEST_BYTES) == 0);
    CHECK(memcmp(g_reply.hello.config_digest, g_digest, CG_DIGEST_BYTES) != 0);
    batch(5, 2, 0);                                  /* and no data is processed */
    CHECK(g_reply.header.status == CG_STATUS_FORBIDDEN);
    CHECK_EQ_U64(g_core.stats.frames_received, 0);
    cg_config_digest(&g_core.cfg, g_digest);
    hello(5, CG_PROTOCOL_VERSION, CG_PROTOCOL_VERSION);
    CHECK(g_reply.header.status == CG_STATUS_OK);
    CHECK(memcmp(g_reply.hello.config_digest, g_digest, CG_DIGEST_BYTES) == 0);
}

/* Swiss-clock P1-04: request ids echo; no second commit of the same logical batch. */
static void test_request_ids(void)
{
    setup(0);
    hello(1, CG_PROTOCOL_VERSION, CG_PROTOCOL_VERSION);
    batch_req(1, 2, 0, 10, 1);
    CHECK(g_reply.header.status == CG_STATUS_OK);
    CHECK_EQ_U64(g_reply.batch.request_id, 10);
    CHECK_EQ_U64(g_reply.batch.attempt, 1);
    CHECK_EQ_U64(g_res.request_id, 10);
    batch_req(1, 2, 0, 10, 2);                       /* resend after an unknown outcome */
    CHECK(g_reply.header.status == CG_STATUS_DUPLICATE);
    CHECK_EQ_U64(g_reply.batch.accepted_frames, 0);
    CHECK_EQ_U64(g_core.stats.frames_received, 2);   /* not ingested twice */
    CHECK_EQ_U64(g_srv.duplicate_requests, 1);
    batch_req(1, 2, 2, 9, 1);                        /* going backwards is a protocol error */
    CHECK(g_res.kind == CG_DISPATCH_ERROR && g_res.error == EINVAL);
    batch_req(1, 2, 2, 11, 1);
    CHECK(g_reply.header.status == CG_STATUS_OK);
}

/* A digest is canonical: formatting does not change it, values do. */
static void test_config_digest_is_canonical(void)
{
    cg_config_t a, b;
    uint8_t da[CG_DIGEST_BYTES], db[CG_DIGEST_BYTES];
    char text[4096];
    CHECK(load_config_or_die(k_three_sensor_config, &a) == 0);
    (void)snprintf(text, sizeof(text), "# a comment\n%s\n\n# trailing\n", k_three_sensor_config);
    CHECK(load_config_or_die(text, &b) == 0);
    cg_config_digest(&a, da);
    cg_config_digest(&b, db);
    CHECK(memcmp(da, db, sizeof(da)) == 0);
    b.sources[0].retention_ns += 1u;
    cg_config_digest(&b, db);
    CHECK(memcmp(da, db, sizeof(da)) != 0);
    b = a;
    b.sources[0].rate_hz = 100.0000001;
    cg_config_digest(&b, db);
    CHECK(memcmp(da, db, sizeof(da)) != 0);
}

#ifdef __linux__
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

/* Blocking request/reply with message boundaries. Linux only, no QNX scheduling claims. */
static int exchange(int fd, const void *msg, size_t len, uint16_t type, size_t size)
{
    if (send(fd, msg, len, MSG_NOSIGNAL) != (ssize_t)len) return 0;
    ssize_t got = recv(fd, &g_reply, sizeof(g_reply), MSG_TRUNC);
    return got == (ssize_t)size && cg_validate_reply(&g_reply, size, type, size) == 0
        && g_reply.header.status == CG_STATUS_OK;
}

static void test_linux_ipc(void)
{
    int fd[2], status = 0;
    setup(0);
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, fd) != 0) { CHECK(0); return; }
    pid_t child = fork();
    if (child < 0) { close(fd[0]); close(fd[1]); CHECK(0); return; }
    if (child == 0) {
        close(fd[0]);
        alarm(30);
        unsigned count = 0;
        for (;;) {
            cg_frame_batch_wire_t buf;
            ssize_t n = recv(fd[1], &buf, sizeof(buf), MSG_TRUNC);
            if (n == 0) break;
            if (n < 0 || (size_t)n > sizeof(buf)) _exit(2);
            uint64_t now = T0 + (count == 0u ? 0u : 40u * MS);
            cg_server_dispatch(&g_srv, &buf, (size_t)n, 7, now, &g_reply, &g_res);
            if (g_res.kind != CG_DISPATCH_REPLY ||
                send(fd[1], &g_reply, g_res.reply_len, MSG_NOSIGNAL) != (ssize_t)g_res.reply_len) _exit(3);
            ++count;
        }
        cg_server_client_disconnected(&g_srv, 7, T0 + 50u * MS);
        close(fd[1]);
        _exit(count == 10002u ? 0 : 4);
    }
    close(fd[1]);
    cg_hello_msg_wire_t h = {0};
    cg_build_request_header(&h.header, CG_MSG_HELLO, sizeof(h), 0, 0);
    h.hello.min_protocol_version = CG_PROTOCOL_VERSION;
    h.hello.max_protocol_version = CG_PROTOCOL_VERSION;
    memcpy(h.hello.config_digest, g_digest, sizeof(g_digest));
    int ok = exchange(fd[0], &h, sizeof(h), CG_REPLY_HELLO_ACK, sizeof(cg_hello_ack_wire_t));
    cg_frame_batch_wire_t b = {0};
    const size_t bytes = CG_BATCH_PREFIX_BYTES + 4u * sizeof(cg_frame_wire_t);
    cg_build_request_header(&b.header, CG_MSG_FRAME_BATCH, (uint32_t)bytes, 4, sizeof(cg_frame_wire_t));
    b.info.request_id = 1;
    b.info.attempt = 1;
    for (uint32_t i = 0; i < 4u; ++i) b.frames[i] = mkframe(1,1,1,i,T0+i*10u*MS);
    ok = ok && exchange(fd[0], &b, bytes, CG_REPLY_BATCH_ACK, sizeof(cg_batch_ack_wire_t))
        && g_reply.batch.accepted_frames == 4u;
    cg_control_msg_wire_t q = {0};
    cg_build_request_header(&q.header, CG_MSG_GET_STATS, sizeof(q), 0, 0);
    for (unsigned i = 0; ok && i < 10000u; ++i)
        ok = exchange(fd[0], &q, sizeof(q), CG_REPLY_STATS, sizeof(cg_stats_reply_wire_t))
            && g_reply.stats.frames_received == 4u;
    close(fd[0]);
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(ok);
}
#endif

int main(void)
{
#ifdef __linux__
    RUN(test_linux_ipc);
#endif
    RUN(test_session_flow);
    RUN(test_unclean_disconnect_and_version);
    RUN(test_shutdown_policy);
    RUN(test_transport_errors);
    RUN(test_config_mismatch_refused_before_data);
    RUN(test_request_ids);
    RUN(test_config_digest_is_canonical);
    TEST_MAIN_END("test_dispatch");
}
