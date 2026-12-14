/* Diagnostic log kept OUT of the measured path:
 *   - the event sink only copies a fixed-size record into a preallocated ring (no formatting, no I/O);
 *   - cg_log_drain() formats and writes CSV; the monitor calls it AFTER MsgReply() (client already
 *     unblocked) and on timer pulses, and measures how long it takes (drain_ns in the server summary);
 *   - a full ring drops the newest record and counts it;
 *   - every write/flush/close error is latched in io_errno; the monitor treats it as a fatal,
 *     INCOMPLETE run (it does not keep serving without a log).
 * cg_log_barrier() = drain + fflush: data handed to the OS. It is NOT a durability guarantee;
 * cg_log_close(log, 1) additionally fsync()s (where the platform has it).
 * Files: events.csv (one row per event), batches.csv (one row per FRAME_BATCH) and windows.csv (one
 * row per terminally closed alignment window, Swiss-clock P0-04). */
#ifndef CG_LOG_H
#define CG_LOG_H

#include <stdint.h>
#include <stdio.h>

#include "cg_types.h"

#define CG_LOG_EVENT_CAPACITY 16384u
#define CG_LOG_BATCH_CAPACITY 4096u
#define CG_LOG_WINDOW_CAPACITY 4096u
#define CG_RUN_ID_MAX 64u

typedef struct {
    uint64_t batch_id;        /* server-side counter */
    uint64_t session_id;
    uint64_t request_id;      /* client's (protocol 3): correlation key with ipc.csv, with attempt */
    uint32_t attempt;
    uint64_t arrival_ns;
    uint64_t core_ns;
    uint64_t handler_ns;      /* receive -> just before MsgReply; host: not measured (0, see summary) */
    uint32_t frames;
    uint32_t accepted;
    uint32_t rejected;
    uint32_t status;
    uint32_t queue_depth;     /* buffered member samples */
    uint32_t queue_capacity;
    uint32_t pending_windows; /* open alignment windows */
    uint32_t pending_capacity;
} cg_batch_record_t;

typedef struct cg_log_s {
    cg_event_t events[CG_LOG_EVENT_CAPACITY];
    uint32_t ev_head;
    uint32_t ev_count;
    uint64_t ev_dropped;
    uint64_t ev_written;
    cg_batch_record_t batches[CG_LOG_BATCH_CAPACITY];
    uint32_t b_head;
    uint32_t b_count;
    uint64_t b_dropped;
    uint64_t b_written;
    cg_window_record_t windows[CG_LOG_WINDOW_CAPACITY];
    uint32_t w_head;
    uint32_t w_count;
    uint64_t w_dropped;
    uint64_t w_written;
    FILE *events_fp;
    FILE *batches_fp;
    FILE *windows_fp;
    int   io_errno;           /* first I/O error (errno value), 0 = none */
    char  run_id[CG_RUN_ID_MAX];
} cg_log_t;

/* Opens <dir>/events.csv, batches.csv and windows.csv and writes headers. Returns 0 on success. */
int  cg_log_open(cg_log_t *log, const char *dir, const char *run_id);
void cg_log_event_sink(void *ctx, const cg_event_t *ev);
void cg_log_window_sink(void *ctx, const cg_window_record_t *w);
void cg_log_batch(cg_log_t *log, const cg_batch_record_t *rec);
/* Writes buffered records to stdio. Returns 0, or -1 once any I/O error has been seen. */
int  cg_log_drain(cg_log_t *log);
/* Drain + fflush both files. Returns 0, or -1 on any I/O error. */
int  cg_log_barrier(cg_log_t *log);
/* Drain, fflush, optional fsync, fclose. Returns 0 only if every step succeeded. */
int  cg_log_close(cg_log_t *log, int do_fsync);
int  cg_log_failed(const cg_log_t *log);

/* Writers usable without the ring (host tools). */
void cg_log_write_event_header(FILE *fp);
int  cg_log_write_event_row(FILE *fp, const char *run_id, const cg_event_t *ev);
void cg_log_write_window_header(FILE *fp);
int  cg_log_write_window_row(FILE *fp, const char *run_id, const cg_window_record_t *w);
int  cg_log_write_batch_row(FILE *fp, const char *run_id, const cg_batch_record_t *b);

#endif /* CG_LOG_H */
