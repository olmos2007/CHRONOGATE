/* Client reply checks (audit P0-05): length contract, statuses and internal consistency. */
#include <string.h>

#include "cg_client.h"
#include "cg_test.h"

static void hdr(cg_reply_header_wire_t *h, uint16_t type, uint32_t status, uint32_t size)
{
    h->message_type = type;
    h->schema_version = CG_SCHEMA_VERSION;
    h->status = status;
    h->total_bytes = size;
    h->reserved0 = 0;
}

static const uint8_t k_digest[CG_DIGEST_BYTES] = { 1, 2, 3, 4, 5, 6, 7, 8 };

static void test_hello(void)
{
    cg_hello_ack_wire_t a;
    char why[96];
    uint8_t other[CG_DIGEST_BYTES];
    memset(&a, 0, sizeof(a));
    memcpy(a.config_digest, k_digest, sizeof(k_digest));
    hdr(&a.header, CG_REPLY_HELLO_ACK, CG_STATUS_OK, sizeof(a));
    a.negotiated_version = CG_PROTOCOL_VERSION;
    a.max_batch = CG_MAX_BATCH;
    a.max_wire_bytes = (uint32_t)CG_MAX_WIRE_BYTES;
    CHECK(cg_check_hello_ack(&a, sizeof(a), k_digest, why, sizeof(why)) == CG_ACK_OK);
    CHECK(cg_check_hello_ack(&a, sizeof(a) - 4u, k_digest, why, sizeof(why)) == CG_ACK_INVALID); /* short reply */
    CHECK(cg_check_hello_ack(&a, 0, k_digest, why, sizeof(why)) == CG_ACK_INVALID);              /* status 0 = old protocol */
    a.capabilities = 0x80u;
    CHECK(cg_check_hello_ack(&a, sizeof(a), k_digest, why, sizeof(why)) == CG_ACK_INVALID);
    a.capabilities = 0;
    a.negotiated_version = 1;
    CHECK(cg_check_hello_ack(&a, sizeof(a), k_digest, why, sizeof(why)) == CG_ACK_INVALID);
    a.negotiated_version = CG_PROTOCOL_VERSION;
    a.max_batch = 0;
    CHECK(cg_check_hello_ack(&a, sizeof(a), k_digest, why, sizeof(why)) == CG_ACK_INVALID);
    a.max_batch = 8;
    a.header.status = CG_STATUS_BAD_VERSION;
    CHECK(cg_check_hello_ack(&a, sizeof(a), k_digest, why, sizeof(why)) == CG_ACK_REFUSED);
    /* P0-10: a refused config, and an OK that names another config */
    a.header.status = CG_STATUS_CONFIG_MISMATCH;
    CHECK(cg_check_hello_ack(&a, sizeof(a), k_digest, why, sizeof(why)) == CG_ACK_REFUSED);
    CHECK(strstr(why, "config") != NULL);
    a.header.status = CG_STATUS_OK;
    memcpy(other, k_digest, sizeof(other));
    other[31] ^= 1u;
    CHECK(cg_check_hello_ack(&a, sizeof(a), other, why, sizeof(why)) == CG_ACK_INVALID);
}

static void test_batch(void)
{
    cg_batch_ack_wire_t a;
    char why[96];
    memset(&a, 0, sizeof(a));
    hdr(&a.header, CG_REPLY_BATCH_ACK, CG_STATUS_OK, sizeof(a));
    a.accepted_frames = 5;
    a.rejected_frames = 1;
    a.queue_depth = 3;
    a.queue_capacity = 512;
    a.request_id = 9;
    a.attempt = 2;
    CHECK(cg_check_batch_ack(&a, sizeof(a), 6, 9, 2, why, sizeof(why)) == CG_ACK_OK);
    CHECK(cg_check_batch_ack(&a, sizeof(a), 7, 9, 2, why, sizeof(why)) == CG_ACK_INVALID); /* counts do not add up */
    a.queue_depth = 513;
    CHECK(cg_check_batch_ack(&a, sizeof(a), 6, 9, 2, why, sizeof(why)) == CG_ACK_INVALID);
    a.queue_depth = 3;
    a.header.status = CG_STATUS_BUSY;
    CHECK(cg_check_batch_ack(&a, sizeof(a), 6, 9, 2, why, sizeof(why)) == CG_ACK_INVALID); /* BUSY with partial commit */
    a.accepted_frames = 0;
    a.rejected_frames = 0;
    CHECK(cg_check_batch_ack(&a, sizeof(a), 6, 9, 2, why, sizeof(why)) == CG_ACK_BUSY);
    a.header.status = CG_STATUS_FORBIDDEN;
    CHECK(cg_check_batch_ack(&a, sizeof(a), 6, 9, 2, why, sizeof(why)) == CG_ACK_REFUSED);
    a.header.status = 77;
    CHECK(cg_check_batch_ack(&a, sizeof(a), 6, 9, 2, why, sizeof(why)) == CG_ACK_INVALID);
    a.header.status = CG_STATUS_OK;
    a.accepted_frames = 6;
    a.header.total_bytes = 40; /* header disagrees with the received length */
    CHECK(cg_check_batch_ack(&a, sizeof(a), 6, 9, 2, why, sizeof(why)) == CG_ACK_INVALID);
    a.header.total_bytes = sizeof(a);
    CHECK(cg_check_batch_ack(&a, sizeof(a), 6, 9, 2, why, sizeof(why)) == CG_ACK_OK);
    /* P1-04: an ACK for another request or attempt is not ours */
    CHECK(cg_check_batch_ack(&a, sizeof(a), 6, 8, 2, why, sizeof(why)) == CG_ACK_INVALID);
    CHECK(cg_check_batch_ack(&a, sizeof(a), 6, 9, 1, why, sizeof(why)) == CG_ACK_INVALID);
    a.accepted_frames = 0;
    a.rejected_frames = 0;
    a.header.status = CG_STATUS_DUPLICATE;
    CHECK(cg_check_batch_ack(&a, sizeof(a), 6, 9, 2, why, sizeof(why)) == CG_ACK_REFUSED);
}

static void test_flush_stats_shutdown(void)
{
    cg_flush_ack_wire_t f;
    cg_stats_reply_wire_t s;
    cg_shutdown_ack_wire_t d;
    char why[96];
    memset(&f, 0, sizeof(f));
    hdr(&f.header, CG_REPLY_FLUSH_ACK, CG_STATUS_OK, sizeof(f));
    f.flush_flags = CG_FLUSH_CORE_DONE | CG_FLUSH_LOGS_DRAINED;
    f.windows_closed = 3;
    f.windows_timed_out = 1;
    CHECK(cg_check_flush_ack(&f, sizeof(f), why, sizeof(why)) == CG_ACK_OK);
    f.flush_flags = CG_FLUSH_LOGS_DRAINED;
    CHECK(cg_check_flush_ack(&f, sizeof(f), why, sizeof(why)) == CG_ACK_INVALID); /* OK without CORE_DONE */
    f.flush_flags = CG_FLUSH_CORE_DONE | 0x10u;
    CHECK(cg_check_flush_ack(&f, sizeof(f), why, sizeof(why)) == CG_ACK_INVALID);
    f.flush_flags = CG_FLUSH_CORE_DONE;
    f.header.status = CG_STATUS_INTERNAL;
    CHECK(cg_check_flush_ack(&f, sizeof(f), why, sizeof(why)) == CG_ACK_REFUSED);
    f.header.status = CG_STATUS_OK;
    f.windows_timed_out = 9;
    CHECK(cg_check_flush_ack(&f, sizeof(f), why, sizeof(why)) == CG_ACK_INVALID);

    memset(&s, 0, sizeof(s));
    hdr(&s.header, CG_REPLY_STATS, CG_STATUS_OK, sizeof(s));
    s.frames_received = 10;
    s.frames_rejected = 2;
    s.queue_capacity = 4;
    CHECK(cg_check_stats_reply(&s, sizeof(s), why, sizeof(why)) == CG_ACK_OK);
    s.frames_rejected = 11;
    CHECK(cg_check_stats_reply(&s, sizeof(s), why, sizeof(why)) == CG_ACK_INVALID);
    s.frames_rejected = 0;
    s.state_flags = 0x100u;
    CHECK(cg_check_stats_reply(&s, sizeof(s), why, sizeof(why)) == CG_ACK_INVALID);

    memset(&d, 0, sizeof(d));
    hdr(&d.header, CG_REPLY_SHUTDOWN_ACK, CG_STATUS_OK, sizeof(d));
    d.server_state = CG_SERVER_STOPPING;
    CHECK(cg_check_shutdown_ack(&d, sizeof(d), why, sizeof(why)) == CG_ACK_OK);
    d.server_state = CG_SERVER_RUNNING;
    CHECK(cg_check_shutdown_ack(&d, sizeof(d), why, sizeof(why)) == CG_ACK_INVALID);
    d.header.status = CG_STATUS_FORBIDDEN;
    CHECK(cg_check_shutdown_ack(&d, sizeof(d), why, sizeof(why)) == CG_ACK_REFUSED);
}

int main(void)
{
    RUN(test_hello);
    RUN(test_batch);
    RUN(test_flush_stats_shutdown);
    TEST_MAIN_END("test_client");
}
