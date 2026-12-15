/* Exercise actual worker, flush ordering, overflow and latched write failure. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cg_async_log.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "failed line %d: %s\n", __LINE__, #x); return 1; } } while (0)
static cg_async_log_t writer;
static cg_log_t src;

int main(void)
{
    cg_batch_record_t b = {0};
    cg_event_t ev = {0};
    cg_window_record_t w = {0};
    src.events_fp = tmpfile();
    src.batches_fp = tmpfile();
    src.windows_fp = tmpfile();
    CHECK(src.events_fp && src.batches_fp && src.windows_fp);
    strcpy(src.run_id, "async");
    CHECK(cg_async_start(&writer, &src) == 0);
    writer.profile = 1;
    for (unsigned i = 1; i <= 20000; i++) {
        b.batch_id = i;
        cg_log_batch(&src, &b);
        cg_log_event_sink(&src, &ev);
        cg_log_window_sink(&src, &w);
        CHECK(cg_async_accumulate(&writer, &src) == 0);
        if (i == 7) CHECK(src.w_count == 7 && writer.coalesced == 7);
        if (i == 8) CHECK(src.w_count == 0);
        if (i % 31 == 0) CHECK(cg_async_submit(&writer, &src, 0) == 0);
    }
    CHECK(cg_async_submit(&writer, &src, 1) == 0);
    CHECK(ftell(src.windows_fp) > 0 && ftell(src.events_fp) > 0 && ftell(src.batches_fp) > 0);
    CHECK(cg_async_stop(&writer, &src) == 0);
    CHECK(writer.writes < 4000 && writer.copy_ns && writer.flush_ns);
    CHECK(src.b_written == 20000 && src.ev_written == 20000 && src.w_written == 20000);
    CHECK(!src.ev_dropped && !src.w_dropped && !src.b_dropped);
    CHECK(cg_log_close(&src, 0) == 0);

    memset(&src, 0, sizeof(src));
    src.batches_fp = tmpfile();
    CHECK(src.batches_fp && cg_async_start(&writer, &src) == 0);
    for (unsigned i = 0; i < CG_LOG_BATCH_CAPACITY + 3; i++) cg_log_batch(&src, &b);
    CHECK(cg_async_submit(&writer, &src, 1) != 0);
    CHECK(cg_async_stop(&writer, &src) != 0);
    CHECK(src.b_dropped == 3 && src.b_written == CG_LOG_BATCH_CAPACITY);
    CHECK(cg_log_close(&src, 0) == 0);

    memset(&src, 0, sizeof(src));
    CHECK(cg_async_start(&writer, &src) == 0);
    cg_log_event_sink(&src, &ev); /* missing output stream */
    CHECK(cg_async_submit(&writer, &src, 1) != 0);
    CHECK(cg_async_stop(&writer, &src) != 0 && cg_log_failed(&src));
    puts("async logging checks passed");
    return 0;
}
