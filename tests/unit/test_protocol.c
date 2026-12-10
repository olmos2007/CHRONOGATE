/* Wire validation: every rejection happens before frames[] is interpreted. */
#include <errno.h>
#include <string.h>

#include "cg_dispatch.h"
#include "cg_test.h"

static unsigned char g_buf[CG_MAX_WIRE_BYTES + 64u];

static size_t make_batch(uint32_t n)
{
    cg_message_header_wire_t h;
    cg_batch_info_wire_t info;
    const size_t bytes = CG_BATCH_PREFIX_BYTES + (size_t)n * sizeof(cg_frame_wire_t);
    memset(g_buf, 0, sizeof(g_buf));
    cg_build_request_header(&h, CG_MSG_FRAME_BATCH, (uint32_t)bytes, n, sizeof(cg_frame_wire_t));
    memcpy(g_buf, &h, sizeof(h));
    memset(&info, 0, sizeof(info));
    info.request_id = 1;
    info.attempt = 1;
    memcpy(g_buf + sizeof(h), &info, sizeof(info));
    return bytes;
}

static void patch_header(size_t off, const void *v, size_t len) { memcpy(g_buf + off, v, len); }

static void test_batch_validation(void)
{
    size_t len;
    uint32_t v32;
    uint16_t v16;

    len = make_batch(1);
    CHECK(cg_validate_request(g_buf, len, NULL) == 0);
    len = make_batch(CG_MAX_BATCH);
    CHECK(cg_validate_request(g_buf, len, NULL) == 0);
    CHECK_EQ_U64(len, CG_MAX_WIRE_BYTES);

    /* short messages */
    CHECK(cg_validate_request(g_buf, 1, NULL) == EINVAL);
    CHECK(cg_validate_request(g_buf, 23, NULL) == EINVAL);
    /* oversized: rejected by length alone */
    CHECK(cg_validate_request(g_buf, CG_MAX_WIRE_BYTES + 1u, NULL) == EMSGSIZE);

    /* total_bytes disagrees with the received length */
    len = make_batch(2);
    CHECK(cg_validate_request(g_buf, len - 1u, NULL) == EINVAL);
    /* frame_count 0 and 33 */
    len = make_batch(1); v32 = 0; patch_header(12, &v32, 4);
    CHECK(cg_validate_request(g_buf, len, NULL) == EINVAL);
    len = make_batch(1); v32 = 33; patch_header(12, &v32, 4);
    CHECK(cg_validate_request(g_buf, len, NULL) == EINVAL);
    /* count says 2, bytes for 1 */
    len = make_batch(1); v32 = 2; patch_header(12, &v32, 4);
    CHECK(cg_validate_request(g_buf, len, NULL) == EINVAL);
    /* wrong stride */
    len = make_batch(1); v32 = 40; patch_header(16, &v32, 4);
    CHECK(cg_validate_request(g_buf, len, NULL) == EINVAL);
    /* magic, schema, flags */
    len = make_batch(1); v32 = 0xDEADBEEFu; patch_header(4, &v32, 4);
    CHECK(cg_validate_request(g_buf, len, NULL) == EINVAL);
    len = make_batch(1); v16 = 2; patch_header(2, &v16, 2);
    CHECK(cg_validate_request(g_buf, len, NULL) == EINVAL);
    len = make_batch(1); v32 = 1; patch_header(20, &v32, 4);
    CHECK(cg_validate_request(g_buf, len, NULL) == EINVAL);
    /* reserved and flags inside a frame */
    len = make_batch(3); v32 = 1; memcpy(g_buf + 40 + 2 * 48 + 44, &v32, 4);
    CHECK(cg_validate_request(g_buf, len, NULL) == EINVAL);
    len = make_batch(3); v32 = 4; memcpy(g_buf + 40 + 1 * 48 + 8, &v32, 4);
    CHECK(cg_validate_request(g_buf, len, NULL) == EINVAL);
    /* protocol 3 batch info: request_id >= 1, attempt >= 1, reserved zero */
    len = make_batch(1); memset(g_buf + 24, 0, 8);
    CHECK(cg_validate_request(g_buf, len, NULL) == EINVAL);
    len = make_batch(1); v32 = 0; memcpy(g_buf + 32, &v32, 4);
    CHECK(cg_validate_request(g_buf, len, NULL) == EINVAL);
    len = make_batch(1); v32 = 1; memcpy(g_buf + 36, &v32, 4);
    CHECK(cg_validate_request(g_buf, len, NULL) == EINVAL);
    /* unknown application type */
    len = make_batch(1); v16 = 0x4999; patch_header(0, &v16, 2);
    CHECK(cg_validate_request(g_buf, len, NULL) == ENOSYS);
}

static void test_control_and_hello_shapes(void)
{
    cg_control_msg_wire_t c;
    cg_hello_msg_wire_t h;
    unsigned char unaligned[sizeof(cg_hello_msg_wire_t) + 1u];

    cg_build_request_header(&c.header, CG_MSG_GET_STATS, sizeof(c), 0, 0);
    CHECK(cg_validate_request(&c, sizeof(c), NULL) == 0);
    c.header.frame_count = 1;
    CHECK(cg_validate_request(&c, sizeof(c), NULL) == EINVAL);
    cg_build_request_header(&c.header, CG_MSG_FLUSH, sizeof(c) + 4u, 0, 0);
    CHECK(cg_validate_request(&c, sizeof(c), NULL) == EINVAL);

    memset(&h, 0, sizeof(h));
    cg_build_request_header(&h.header, CG_MSG_HELLO, sizeof(h), 0, 0);
    h.hello.min_protocol_version = 1;
    h.hello.max_protocol_version = 1;
    CHECK(cg_validate_request(&h, sizeof(h), NULL) == 0);
    /* validation must work on an unaligned buffer (memcpy only) */
    memcpy(unaligned + 1, &h, sizeof(h));
    CHECK(cg_validate_request(unaligned + 1, sizeof(h), NULL) == 0);
    h.hello.reserved0 = 7;
    CHECK(cg_validate_request(&h, sizeof(h), NULL) == EINVAL);
    /* HELLO with the control-message size */
    cg_build_request_header(&h.header, CG_MSG_HELLO, 24, 0, 0);
    CHECK(cg_validate_request(&h, 24, NULL) == EINVAL);
}

static void test_reply_validation(void)
{
    cg_batch_ack_wire_t ack;
    memset(&ack, 0, sizeof(ack));
    ack.header.message_type = CG_REPLY_BATCH_ACK;
    ack.header.schema_version = CG_SCHEMA_VERSION;
    ack.header.total_bytes = sizeof(ack);
    CHECK(cg_validate_reply(&ack, sizeof(ack), CG_REPLY_BATCH_ACK, sizeof(ack)) == 0);
    CHECK(cg_validate_reply(&ack, sizeof(ack), CG_REPLY_STATS, sizeof(ack)) != 0);
    /* the received length (MsgSend return value) must equal the expected size */
    CHECK(cg_validate_reply(&ack, sizeof(ack) - 1u, CG_REPLY_BATCH_ACK, sizeof(ack)) != 0);
    CHECK(cg_validate_reply(&ack, 0, CG_REPLY_BATCH_ACK, sizeof(ack)) != 0);
    ack.header.total_bytes = 16;
    CHECK(cg_validate_reply(&ack, sizeof(ack), CG_REPLY_BATCH_ACK, sizeof(ack)) != 0);
}

int main(void)
{
    RUN(test_batch_validation);
    RUN(test_control_and_hello_shapes);
    RUN(test_reply_validation);
    TEST_MAIN_END("test_protocol");
}
