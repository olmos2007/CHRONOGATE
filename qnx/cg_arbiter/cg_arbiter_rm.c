/* cg_arbiter_rm - the command arbiter as a QNX resource manager (docs/avionics.md).
 *
 * NOT yet built or run with a real SDP: TARGET-PENDING in docs/CLAIMS.md. The arbitration itself is the
 * portable core (arbiter/cg_arbiter.c) behind the portable frame conversion (arbiter/cg_arbiter_wire.c),
 * both proven and tested on the host; this file is only the QNX transport around them.
 *
 *   cg_arbiter_rm -c ARBITER.conf [-n /dev/cg_arbiter] [-T monotonic|request] [-p PRIORITY]
 *                 [--allow-reset] [--check-config]
 *
 * A controller opens the device for writing (one writer at a time, EBUSY otherwise) and sends one
 * CG_ARB_DCMD_STEP per control frame; the reply carries the command to apply. Readers may open it
 * read-only for CG_ARB_DCMD_STATUS. The frame time is the arbiter's own CLOCK_MONOTONIC by default;
 * -T request takes it from the request, for replaying recorded frames (qnx/cg_arbiter/target_check.sh).
 * CG_ARB_DCMD_RESET exists only for tests and is refused unless --allow-reset was given, because a
 * reset clears the exposure counters.
 *
 * Message passing gives the handling thread the priority of the sending controller (QNX priority
 * inheritance); -p sets the base priority, SCHED_FIFO, for the time between messages.
 *
 * Structure follows the QNX SDP 8.0 resource manager guide: iofunc_func_init(), resmgr_attach(), a
 * single-threaded dispatch_block()/dispatch_handler() loop; the devctl handler calls
 * iofunc_devctl_default() first, reads the payload with resmgr_msgget() after the io_devctl_t header,
 * answers unknown commands with ENOSYS, and replies with the header and the payload as two parts.
 */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <sys/resmgr.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../common/cg_qnx_util.h"
#include "cg_arbiter_devctl.h"

typedef struct {
    cg_arb_config_t cfg;
    cg_arb_state_t st;
    cg_arb_wire_stats_t stats;
    uint64_t max_step_ns;
    int request_time;
    int allow_reset;
    int writers;
} server_t;

static server_t g_srv;
static resmgr_connect_funcs_t g_connect;
static resmgr_io_funcs_t g_io;
static iofunc_attr_t g_attr;

/* the dispatch loop is single-threaded, so reply payloads can live here until the reply is sent */
static cg_arb_wire_rep_t g_rep;
static cg_arb_devctl_status_t g_status;

static int arb_open(resmgr_context_t *ctp, io_open_t *msg, RESMGR_HANDLE_T *handle, void *extra)
{
    const int wants_write = (msg->connect.ioflag & _IO_FLAG_WR) != 0;
    int status;
    if (wants_write && g_srv.writers > 0) return EBUSY; /* one controller has the arbiter */
    status = iofunc_open_default(ctp, msg, handle, extra);
    if (status == EOK && wants_write) g_srv.writers++;
    return status;
}

static int arb_close_ocb(resmgr_context_t *ctp, void *reserved, RESMGR_OCB_T *ocb)
{
    if ((ocb->ioflag & _IO_FLAG_WR) != 0 && g_srv.writers > 0) g_srv.writers--;
    return iofunc_close_ocb_default(ctp, reserved, ocb);
}

static void serve_step(resmgr_context_t *ctp, const io_devctl_t *msg)
{
    cg_arb_wire_req_t req;
    uint64_t t0 = 0, t1 = 0;
    const int whole = msg->i.nbytes >= sizeof(req) &&
                      resmgr_msgget(ctp, &req, sizeof(req), sizeof(msg->i)) == (ssize_t)sizeof(req);
    if (!whole) {
        /* answered like a malformed text line: a FALLBACK frame without a trusted lane */
        memset(&req, 0, sizeof(req));
        req.version = CG_ARB_WIRE_VERSION;
        req.flags = CG_ARB_WIRE_PROTOCOL_ERROR;
    }
    const int have_clock = cg_qnx_now(&t0) == 0;
    if (!g_srv.request_time && (req.flags & CG_ARB_WIRE_PROTOCOL_ERROR) == 0u) {
        if (have_clock) {
            req.t_ns = (int64_t)t0;
        } else {
            req.flags |= CG_ARB_WIRE_PROTOCOL_ERROR; /* no time of our own: never trust a lane */
        }
    }
    cg_arb_wire_serve(&g_srv.cfg, &g_srv.st, &g_srv.stats, &req, &g_rep);
    if (have_clock && cg_qnx_now(&t1) == 0 && t1 >= t0 && t1 - t0 > g_srv.max_step_ns) g_srv.max_step_ns = t1 - t0;
}

static int arb_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb)
{
    const void *payload = NULL;
    size_t payload_size = 0;
    int status = iofunc_devctl_default(ctp, msg, ocb);
    if (status != _RESMGR_DEFAULT) return status;

    switch ((unsigned)msg->i.dcmd) {
    case (unsigned)CG_ARB_DCMD_STEP:
        if ((ocb->ioflag & _IO_FLAG_WR) == 0) return EPERM;
        if ((size_t)ctp->info.dstmsglen < sizeof(msg->o) + sizeof(g_rep)) return EMSGSIZE;
        serve_step(ctp, msg);
        payload = &g_rep;
        payload_size = sizeof(g_rep);
        break;
    case (unsigned)CG_ARB_DCMD_STATUS:
        if ((size_t)ctp->info.dstmsglen < sizeof(msg->o) + sizeof(g_status)) return EMSGSIZE;
        memset(&g_status, 0, sizeof(g_status));
        g_status.version = CG_ARB_WIRE_VERSION;
        g_status.mode = g_srv.st.mode;
        g_status.lane = g_srv.st.lane;
        g_status.time_source = g_srv.request_time ? 1u : 0u;
        g_status.max_step_ns = g_srv.max_step_ns;
        g_status.stats = g_srv.stats;
        payload = &g_status;
        payload_size = sizeof(g_status);
        break;
    case (unsigned)CG_ARB_DCMD_RESET:
        if (!g_srv.allow_reset || (ocb->ioflag & _IO_FLAG_WR) == 0) return EPERM;
        cg_arb_init(&g_srv.st, &g_srv.cfg);
        memset(&g_srv.stats, 0, sizeof(g_srv.stats));
        g_srv.max_step_ns = 0;
        break;
    default:
        return ENOSYS;
    }

    memset(&msg->o, 0, sizeof(msg->o));
    msg->o.ret_val = EOK;
    msg->o.nbytes = (uint32_t)payload_size;
    SETIOV(&ctp->iov[0], &msg->o, sizeof(msg->o));
    if (payload_size == 0u) return _RESMGR_NPARTS(1);
    SETIOV(&ctp->iov[1], (void *)(uintptr_t)payload, payload_size);
    return _RESMGR_NPARTS(2);
}

static int usage(const char *prog)
{
    fprintf(stderr,
            "usage: %s -c ARBITER.conf [-n PATH] [-T monotonic|request] [-p PRIORITY] [--allow-reset] "
            "[--check-config]\n",
            prog);
    return 2;
}

int main(int argc, char **argv)
{
    const char *config_path = NULL, *path = CG_ARB_DEVICE;
    int check_only = 0, priority = 0;
    char err[256];
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) config_path = argv[++i];
        else if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) path = argv[++i];
        else if (strcmp(argv[i], "-T") == 0 && i + 1 < argc) {
            ++i;
            if (strcmp(argv[i], "request") == 0) g_srv.request_time = 1;
            else if (strcmp(argv[i], "monotonic") == 0) g_srv.request_time = 0;
            else return usage(argv[0]);
        } else if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
            priority = atoi(argv[++i]);
            if (priority <= 0) return usage(argv[0]);
        } else if (strcmp(argv[i], "--allow-reset") == 0) g_srv.allow_reset = 1;
        else if (strcmp(argv[i], "--check-config") == 0) check_only = 1;
        else return usage(argv[0]);
    }
    if (config_path == NULL) return usage(argv[0]);
    if (cg_arb_config_load(config_path, &g_srv.cfg, err, sizeof(err)) != 0) {
        fprintf(stderr, "cg_arbiter_rm: %s\n", err);
        return 2;
    }
    if (check_only) {
        printf("cg_arbiter_rm: configuration OK\n");
        return 0;
    }
    if (priority > 0) {
        struct sched_param sp;
        memset(&sp, 0, sizeof(sp));
        sp.sched_priority = priority;
        const int e = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
        if (e != EOK) {
            fprintf(stderr, "cg_arbiter_rm: SCHED_FIFO priority %d: %s\n", priority, strerror(e));
            return 1;
        }
    }
    uint64_t probe;
    if (cg_qnx_now(&probe) != 0) {
        fprintf(stderr, "cg_arbiter_rm: CLOCK_MONOTONIC unavailable\n");
        return 1;
    }
    cg_arb_init(&g_srv.st, &g_srv.cfg);

    dispatch_t *dpp = dispatch_create();
    if (dpp == NULL) {
        fprintf(stderr, "cg_arbiter_rm: dispatch_create: %s\n", strerror(errno));
        return 1;
    }
    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof(rattr));
    rattr.nparts_max = 2;
    rattr.msg_max_size = 2048;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &g_connect, _RESMGR_IO_NFUNCS, &g_io);
    g_connect.open = arb_open;
    g_io.devctl = arb_devctl;
    g_io.close_ocb = arb_close_ocb;
    iofunc_attr_init(&g_attr, S_IFCHR | 0660, NULL, NULL);
    if (resmgr_attach(dpp, &rattr, path, _FTYPE_ANY, 0, &g_connect, &g_io, &g_attr) == -1) {
        fprintf(stderr, "cg_arbiter_rm: resmgr_attach(%s): %s\n", path, strerror(errno));
        return 1;
    }
    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    if (ctp == NULL) {
        fprintf(stderr, "cg_arbiter_rm: dispatch_context_alloc: %s\n", strerror(errno));
        return 1;
    }
    fprintf(stderr, "cg_arbiter_rm: serving %s, frame time from %s%s\n", path,
            g_srv.request_time ? "the request" : "CLOCK_MONOTONIC", g_srv.allow_reset ? ", reset allowed" : "");
    for (;;) {
        dispatch_context_t *next = dispatch_block(ctp);
        if (next == NULL) {
            if (errno == EINTR) continue;
            fprintf(stderr, "cg_arbiter_rm: dispatch_block: %s\n", strerror(errno));
            return 1;
        }
        ctp = next;
        (void)dispatch_handler(ctp);
    }
}
