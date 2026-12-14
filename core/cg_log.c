#include "cg_log.h"

#include <errno.h>
#include <inttypes.h>
#include <string.h>

#if defined(__unix__) || defined(__QNX__) || defined(__APPLE__)
#include <unistd.h>
#define CG_HAVE_FSYNC 1
#endif

#define CG_LOG_STDIO_BUFFER (256u * 1024u)

static void latch(cg_log_t *log)
{
    if (log->io_errno == 0) log->io_errno = errno != 0 ? errno : EIO;
}

void cg_log_write_event_header(FILE *fp)
{
    fputs("run_id,session_id,batch_id,event_type,source_id,group_id,clock_domain,boot_id,sequence,"
          "capture_raw,capture_ns,arrival_ns,map_valid,uncertainty_ns,age_ns,ref_ns,value,window_id,close_reason\n", fp);
}

/* Row formatting. The drain runs on the monitor's receive path (it delays the next MsgReceive), and
 * formatting a row with fprintf parses a format of up to 21 conversions every time. Rows are built
 * here with a bounded appender and written with one fwrite. The bytes are exactly those of the
 * former fprintf formats (unit test `log`, test_row_format_matches_printf, compares them on
 * extreme and random records). A row that would not fit is never truncated: it fails with
 * EOVERFLOW and the log latches the error. */
#define CG_LOG_ROW_MAX 1024u

typedef struct {
    char buf[CG_LOG_ROW_MAX];
    size_t n;
    int overflow;
} cg_row_t;

static void row_mem(cg_row_t *r, const char *s, size_t len)
{
    if (r->overflow || len > sizeof(r->buf) - r->n) {
        r->overflow = 1;
        return;
    }
    memcpy(r->buf + r->n, s, len);
    r->n += len;
}

static void row_str(cg_row_t *r, const char *s) { row_mem(r, s, strlen(s)); }
static void row_sep(cg_row_t *r) { row_mem(r, ",", 1u); }

static void row_u64(cg_row_t *r, uint64_t v)
{
    char t[20]; /* UINT64_MAX has 20 digits */
    size_t i = sizeof(t);
    do {
        t[--i] = (char)('0' + (int)(v % 10u));
        v /= 10u;
    } while (v != 0u);
    row_mem(r, t + i, sizeof(t) - i);
}

static void row_i64(cg_row_t *r, int64_t v)
{
    if (v < 0) {
        row_mem(r, "-", 1u);
        row_u64(r, 0u - (uint64_t)v); /* magnitude, INT64_MIN included */
    } else {
        row_u64(r, (uint64_t)v);
    }
}

/* field followed by a separator */
static void row_u64s(cg_row_t *r, uint64_t v) { row_u64(r, v); row_sep(r); }
static void row_strs(cg_row_t *r, const char *s) { row_str(r, s); row_sep(r); }

static int row_write(cg_row_t *r, FILE *fp)
{
    row_mem(r, "\n", 1u);
    if (r->overflow) {
        errno = EOVERFLOW;
        return -1;
    }
    return fwrite(r->buf, 1u, r->n, fp) == r->n ? 0 : -1;
}

int cg_log_write_event_row(FILE *fp, const char *run_id, const cg_event_t *e)
{
    cg_row_t r;
    r.n = 0u;
    r.overflow = 0;
    row_strs(&r, run_id);
    row_u64s(&r, e->session_id);
    row_u64s(&r, e->batch_id);
    row_strs(&r, cg_event_name(e->type));
    row_u64s(&r, e->source_id);
    row_u64s(&r, e->group_id);
    row_u64s(&r, e->clock_domain_id);
    row_u64s(&r, e->boot_id);
    row_u64s(&r, e->sequence);
    row_u64s(&r, e->capture_raw);
    if (e->map_valid) row_u64(&r, e->capture_ns);
    row_sep(&r);
    row_u64s(&r, e->arrival_ns);
    row_u64s(&r, e->map_valid);
    row_u64s(&r, e->uncertainty_ns);
    if (e->age_ns != CG_AGE_UNKNOWN) row_i64(&r, e->age_ns);
    row_sep(&r);
    if (e->group_id != 0u && e->ref_ns != 0u) row_u64(&r, e->ref_ns); /* window events only */
    row_sep(&r);
    row_u64s(&r, e->value);
    if (e->window_id != 0u) {
        row_u64(&r, e->window_id);
        row_sep(&r);
        row_str(&r, cg_close_reason_name(e->close_reason));
    } else {
        row_sep(&r);
    }
    return row_write(&r, fp);
}

int cg_log_write_batch_row(FILE *fp, const char *run_id, const cg_batch_record_t *b)
{
    cg_row_t r;
    r.n = 0u;
    r.overflow = 0;
    row_strs(&r, run_id);
    row_u64s(&r, b->session_id);
    row_u64s(&r, b->batch_id);
    row_u64s(&r, b->request_id);
    row_u64s(&r, b->attempt);
    row_u64s(&r, b->frames);
    row_u64s(&r, b->accepted);
    row_u64s(&r, b->rejected);
    row_u64s(&r, b->status);
    row_u64s(&r, b->arrival_ns);
    row_u64s(&r, b->core_ns);
    row_u64s(&r, b->handler_ns);
    row_u64s(&r, b->queue_depth);
    row_u64s(&r, b->queue_capacity);
    row_u64s(&r, b->pending_windows);
    row_u64(&r, b->pending_capacity);
    return row_write(&r, fp);
}

void cg_log_write_window_header(FILE *fp)
{
    fputs("run_id,session_id,group_id,window_id,ref_source,ref_ns,ref_sequence,ref_boot_id,created_arrival_ns,"
          "closed_arrival_ns,status,close_reason,members,matched,skew_ns,skew_lower_ns,skew_upper_ns,pressure,"
          "evidence,verdict,evidence_flags\n", fp);
}

int cg_log_write_window_row(FILE *fp, const char *run_id, const cg_window_record_t *w)
{
    cg_row_t r;
    r.n = 0u;
    r.overflow = 0;
    row_strs(&r, run_id);
    row_u64s(&r, w->session_id);
    row_u64s(&r, w->group_id);
    row_u64s(&r, w->window_id);
    row_u64s(&r, w->ref_source);
    row_u64s(&r, w->ref_ns);
    row_u64s(&r, w->ref_sequence);
    row_u64s(&r, w->ref_boot_id);
    row_u64s(&r, w->created_arrival_ns);
    row_u64s(&r, w->closed_arrival_ns);
    row_strs(&r, cg_window_status_name(w->status));
    row_strs(&r, cg_close_reason_name(w->close_reason));
    row_u64s(&r, w->members);
    row_u64s(&r, w->matched);
    if (w->skew_valid) {
        row_u64s(&r, w->skew_ns);
        row_u64s(&r, w->skew_lower_ns);
        row_u64s(&r, w->skew_upper_ns);
    } else {
        row_mem(&r, ",,,", 3u);
    }
    row_u64s(&r, w->pressure);
    row_strs(&r, cg_evidence_name(w->evidence));
    row_strs(&r, cg_verdict_name(w->verdict));
    row_u64(&r, w->evidence_flags);
    return row_write(&r, fp);
}

static FILE *open_csv(const char *dir, const char *name)
{
    char path[512];
    FILE *fp;
    if ((size_t)snprintf(path, sizeof(path), "%s/%s", dir, name) >= sizeof(path)) {
        errno = ENAMETOOLONG;
        return NULL;
    }
    fp = fopen(path, "w");
    if (fp != NULL) (void)setvbuf(fp, NULL, _IOFBF, CG_LOG_STDIO_BUFFER);
    return fp;
}

int cg_log_open(cg_log_t *log, const char *dir, const char *run_id)
{
    memset(log, 0, sizeof(*log));
    (void)snprintf(log->run_id, sizeof(log->run_id), "%s", run_id);
    errno = 0;
    log->events_fp = open_csv(dir, "events.csv");
    if (log->events_fp != NULL) log->batches_fp = open_csv(dir, "batches.csv");
    if (log->batches_fp != NULL) log->windows_fp = open_csv(dir, "windows.csv");
    if (log->events_fp == NULL || log->batches_fp == NULL || log->windows_fp == NULL) {
        latch(log);
        if (log->events_fp != NULL) (void)fclose(log->events_fp);
        if (log->batches_fp != NULL) (void)fclose(log->batches_fp);
        log->events_fp = NULL;
        log->batches_fp = NULL;
        log->windows_fp = NULL;
        return -1;
    }
    cg_log_write_event_header(log->events_fp);
    cg_log_write_window_header(log->windows_fp);
    if (fputs("run_id,session_id,batch_id,request_id,attempt,frames,accepted,rejected,status,arrival_ns,core_ns,"
              "handler_ns,queue_depth,queue_capacity,pending_windows,pending_capacity\n", log->batches_fp) < 0) {
        latch(log);
    }
    return log->io_errno == 0 ? 0 : -1;
}

void cg_log_event_sink(void *ctx, const cg_event_t *ev)
{
    cg_log_t *log = (cg_log_t *)ctx;
    uint32_t idx;
    if (log->ev_count >= CG_LOG_EVENT_CAPACITY) {
        log->ev_dropped++;
        return;
    }
    idx = (log->ev_head + log->ev_count) % CG_LOG_EVENT_CAPACITY;
    log->events[idx] = *ev;
    log->ev_count++;
}

void cg_log_window_sink(void *ctx, const cg_window_record_t *w)
{
    cg_log_t *log = (cg_log_t *)ctx;
    uint32_t idx;
    if (log->w_count >= CG_LOG_WINDOW_CAPACITY) {
        log->w_dropped++;
        return;
    }
    idx = (log->w_head + log->w_count) % CG_LOG_WINDOW_CAPACITY;
    log->windows[idx] = *w;
    log->w_count++;
}

void cg_log_batch(cg_log_t *log, const cg_batch_record_t *rec)
{
    uint32_t idx;
    if (log->b_count >= CG_LOG_BATCH_CAPACITY) {
        log->b_dropped++;
        return;
    }
    idx = (log->b_head + log->b_count) % CG_LOG_BATCH_CAPACITY;
    log->batches[idx] = *rec;
    log->b_count++;
}

int cg_log_failed(const cg_log_t *log)
{
    return log->io_errno != 0;
}

int cg_log_drain(cg_log_t *log)
{
    while (log->ev_count > 0u) {
        const cg_event_t *e = &log->events[log->ev_head];
        if (log->events_fp == NULL || cg_log_write_event_row(log->events_fp, log->run_id, e) != 0) latch(log);
        else log->ev_written++;
        log->ev_head = (log->ev_head + 1u) % CG_LOG_EVENT_CAPACITY;
        log->ev_count--;
    }
    while (log->b_count > 0u) {
        const cg_batch_record_t *b = &log->batches[log->b_head];
        if (log->batches_fp == NULL || cg_log_write_batch_row(log->batches_fp, log->run_id, b) != 0) {
            latch(log);
        } else {
            log->b_written++;
        }
        log->b_head = (log->b_head + 1u) % CG_LOG_BATCH_CAPACITY;
        log->b_count--;
    }
    while (log->w_count > 0u) {
        const cg_window_record_t *w = &log->windows[log->w_head];
        if (log->windows_fp == NULL || cg_log_write_window_row(log->windows_fp, log->run_id, w) != 0) latch(log);
        else log->w_written++;
        log->w_head = (log->w_head + 1u) % CG_LOG_WINDOW_CAPACITY;
        log->w_count--;
    }
    if ((log->events_fp != NULL && ferror(log->events_fp)) || (log->batches_fp != NULL && ferror(log->batches_fp)) ||
        (log->windows_fp != NULL && ferror(log->windows_fp))) {
        latch(log);
    }
    return log->io_errno == 0 ? 0 : -1;
}

int cg_log_barrier(cg_log_t *log)
{
    (void)cg_log_drain(log);
    if (log->events_fp != NULL && fflush(log->events_fp) != 0) latch(log);
    if (log->batches_fp != NULL && fflush(log->batches_fp) != 0) latch(log);
    if (log->windows_fp != NULL && fflush(log->windows_fp) != 0) latch(log);
    return log->io_errno == 0 ? 0 : -1;
}

static void close_one(cg_log_t *log, FILE **fpp, int do_fsync)
{
    if (*fpp == NULL) return;
    if (fflush(*fpp) != 0) latch(log);
#ifdef CG_HAVE_FSYNC
    if (do_fsync && fsync(fileno(*fpp)) != 0) latch(log);
#else
    (void)do_fsync;
#endif
    if (fclose(*fpp) != 0) latch(log);
    *fpp = NULL;
}

int cg_log_close(cg_log_t *log, int do_fsync)
{
    (void)cg_log_drain(log);
    close_one(log, &log->events_fp, do_fsync);
    close_one(log, &log->batches_fp, do_fsync);
    close_one(log, &log->windows_fp, do_fsync);
    return log->io_errno == 0 ? 0 : -1;
}
