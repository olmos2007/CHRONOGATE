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

int cg_log_write_event_row(FILE *fp, const char *run_id, const cg_event_t *e)
{
    char capture[24] = "";
    char age[24] = "";
    char ref[24] = "";
    char wid[24] = "";
    const char *reason = "";
    if (e->map_valid) (void)snprintf(capture, sizeof(capture), "%" PRIu64, e->capture_ns);
    if (e->age_ns != CG_AGE_UNKNOWN) (void)snprintf(age, sizeof(age), "%" PRId64, e->age_ns);
    if (e->group_id != 0u && e->ref_ns != 0u) (void)snprintf(ref, sizeof(ref), "%" PRIu64, e->ref_ns); /* window events only */
    if (e->window_id != 0u) {
        (void)snprintf(wid, sizeof(wid), "%" PRIu64, e->window_id);
        reason = cg_close_reason_name(e->close_reason);
    }
    return fprintf(fp, "%s,%" PRIu64 ",%" PRIu64 ",%s,%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%" PRIu64 ",%" PRIu64
                       ",%" PRIu64 ",%s,%" PRIu64 ",%" PRIu32 ",%" PRIu32 ",%s,%s,%" PRIu64 ",%s,%s\n",
                   run_id, e->session_id, e->batch_id, cg_event_name(e->type), e->source_id, e->group_id,
                   e->clock_domain_id, e->boot_id, e->sequence, e->capture_raw, capture, e->arrival_ns,
                   e->map_valid, e->uncertainty_ns, age, ref, e->value, wid, reason) < 0 ? -1 : 0;
}

void cg_log_write_window_header(FILE *fp)
{
    fputs("run_id,session_id,group_id,window_id,ref_source,ref_ns,ref_sequence,ref_boot_id,created_arrival_ns,"
          "closed_arrival_ns,status,close_reason,members,matched,skew_ns,skew_lower_ns,skew_upper_ns,pressure,"
          "evidence,verdict,evidence_flags\n", fp);
}

int cg_log_write_window_row(FILE *fp, const char *run_id, const cg_window_record_t *w)
{
    char skew[3][24] = { "", "", "" };
    if (w->skew_valid) {
        (void)snprintf(skew[0], sizeof(skew[0]), "%" PRIu64, w->skew_ns);
        (void)snprintf(skew[1], sizeof(skew[1]), "%" PRIu64, w->skew_lower_ns);
        (void)snprintf(skew[2], sizeof(skew[2]), "%" PRIu64, w->skew_upper_ns);
    }
    return fprintf(fp, "%s,%" PRIu64 ",%" PRIu32 ",%" PRIu64 ",%" PRIu32 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
                       ",%" PRIu64 ",%s,%s,%" PRIu32 ",%" PRIu32 ",%s,%s,%s,%" PRIu32 ",%s,%s,%" PRIu32 "\n",
                   run_id, w->session_id, w->group_id, w->window_id, w->ref_source, w->ref_ns, w->ref_sequence,
                   w->ref_boot_id, w->created_arrival_ns, w->closed_arrival_ns, cg_window_status_name(w->status),
                   cg_close_reason_name(w->close_reason), w->members, w->matched, skew[0], skew[1], skew[2],
                   w->pressure, cg_evidence_name(w->evidence), cg_verdict_name(w->verdict),
                   w->evidence_flags) < 0 ? -1 : 0;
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
        if (log->batches_fp == NULL ||
            fprintf(log->batches_fp,
                    "%s,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32
                    ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32 "\n",
                    log->run_id, b->session_id, b->batch_id, b->request_id, b->attempt, b->frames, b->accepted,
                    b->rejected, b->status,
                    b->arrival_ns, b->core_ns, b->handler_ns, b->queue_depth, b->queue_capacity,
                    b->pending_windows, b->pending_capacity) < 0) {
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
