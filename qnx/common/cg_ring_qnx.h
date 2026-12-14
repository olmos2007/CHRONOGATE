/* QNX side of the optional "ring" transport (docs/shm_ring.md): the attach request and the pulse codes.
 *
 * Only FRAME_BATCH travels through the shared ring; HELLO, FLUSH, GET_STATS and SHUTDOWN stay on
 * MsgSend. RING_ATTACH is a transport message: cg_monitor answers it itself (only with --shm-ring)
 * and it never reaches the portable dispatcher, so the protocol of cg_protocol.h is unchanged.
 *
 *   client                                   cg_monitor
 *   HELLO (MsgSend)                     ->   session
 *   MsgRegisterEvent(done pulse, coid)
 *   RING_ATTACH {event} (MsgSend)       ->   shm_open(SHM_ANON) + shm_ctl(SHMCTL_ANON|SHMCTL_SEAL),
 *                                            mmap, shm_create_handle(fd, client pid) -> handle
 *   shm_open_handle + mmap              <-   {handle, bytes}; keeps the rcvid and the event
 *   post batch, MsgSendPulse(RING)      ->   (pulse from the session owner) take, dispatch, complete,
 *   MsgReceivePulse (TimerTimeout)      <-   MsgDeliverEvent(rcvid, event)
 *   FLUSH (MsgSend)                     ->   the owner's ring is drained before any of its messages
 */
#ifndef CG_RING_QNX_H
#define CG_RING_QNX_H

#include <stdint.h>
#include <sys/neutrino.h>
#include <sys/siginfo.h>

#define CG_MSG_RING_ATTACH       0x4F01u /* > _IO_MAX; transport only */
#define CG_REPLY_RING_ATTACH     0x4F81u
#define CG_RING_ATTACH_VERSION   1u

#define CG_PULSE_CODE_RING       (_PULSE_CODE_MINAVAIL + 2) /* client -> monitor: a request was posted */
#define CG_PULSE_CODE_RING_DONE  (_PULSE_CODE_MINAVAIL + 3) /* monitor -> client: a reply was published */

typedef struct {
    uint16_t message_type;   /* CG_MSG_RING_ATTACH */
    uint16_t version;        /* CG_RING_ATTACH_VERSION */
    uint32_t magic;          /* CG_WIRE_MAGIC */
    uint32_t total_bytes;    /* sizeof(cg_ring_attach_msg_t) */
    uint32_t reserved0;
    struct sigevent event;   /* registered with MsgRegisterEvent; delivered when a reply is ready */
} cg_ring_attach_msg_t;

typedef struct {
    uint16_t message_type;   /* CG_REPLY_RING_ATTACH */
    uint16_t version;
    uint32_t status;         /* 0 */
    uint64_t handle;         /* shm_handle_t, valid for the requesting pid only */
    uint64_t bytes;          /* size to map: sizeof(cg_ring_t) rounded up to a page */
    uint32_t slots;
    uint32_t reserved0;
} cg_ring_attach_reply_t;

#endif /* CG_RING_QNX_H */
