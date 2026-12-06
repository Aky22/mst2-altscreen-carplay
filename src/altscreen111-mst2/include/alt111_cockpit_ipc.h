/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * alt111_cockpit_ipc: the hand-over between SAL and the cockpit helper process.
 *
 * WHY: everything that drives the cockpit picture -- the mm-renderer context, the decoder
 * pushes (measured blocking up to 2 s), the Screen dump reads, the splash, the watchdog,
 * the USB-stick logging -- used to run inside SAL, on SAL's priority and CPU budget. Any
 * stall there could become SAL's stall, and SAL going down takes the head unit with it.
 * It now runs in its own process, cpvc111d. SAL keeps only what has to be in SAL (the
 * phone's stream: receive, decrypt, parse) and copies each access unit into this shared
 * memory. Rules that keep SAL safe:
 *
 *   - SAL never waits on the helper. No cross-process mutex (a process dying with one
 *     held would block SAL forever). The ring is single-producer/single-consumer and
 *     lock-free; the only call into the kernel is sem_post, which never blocks.
 *   - A full ring drops the frame on SAL's side and asks the phone for a keyframe.
 *   - A dead or hung helper costs the cockpit picture, nothing else.
 *
 * /dev/shmem/mibr-cpvc111. SAL creates and initialises it; the helper only attaches.
 */
#ifndef ALT111_COCKPIT_IPC_H
#define ALT111_COCKPIT_IPC_H

#include <stdint.h>
#include <string.h>
#include <semaphore.h>

#define CK_SHM_NAME   "/mibr-cpvc111"
#define CK_HELPER     "/tsd/lib/mibr/cpvc111d"
#define CK_MAGIC      0x31565043u          /* "CPV1" */
#define CK_VERSION    1u
#define CK_RING       (2u * 1024u * 1024u) /* power of two */
#define CK_REC_MAGIC  0x52454331u          /* "REC1" */
#define CK_PAD_MAGIC  0x50414431u          /* "PAD1" */
#define CK_CFG_MAX    4096u

/* Map gate, published by the helper (see sink_map_gate_code in alt111_vc111.c). */
#define CK_GATE_OPEN          0
#define CK_GATE_NOT_RUNNING   1
#define CK_GATE_ASIDE         2
#define CK_GATE_SPLASH        3
#define CK_GATE_NOT_CAPTURING 4
#define CK_GATE_UNREADABLE    5

struct ck_rec {
    uint32_t magic;       /* CK_REC_MAGIC or CK_PAD_MAGIC */
    uint32_t total;       /* bytes of this record including the header, multiple of 8 */
    uint32_t au_len;
    uint16_t cfg_len;
    uint8_t  nal_len_size;
    uint8_t  idr;
    /* then cfg_len bytes of codec configuration, then au_len bytes of the access unit */
};

struct ck_shm {
    uint32_t magic, version, size;

    /* ring: free-running byte counters, position = counter & (CK_RING - 1) */
    volatile uint32_t head;          /* written by SAL only */
    volatile uint32_t tail;          /* written by the helper only */

    volatile uint32_t gone_seq;      /* SAL: +1 when the CarPlay session ends */
    volatile int32_t  prod_pid;      /* SAL */
    volatile uint32_t prod_hb_ms;    /* SAL, CLOCK_MONOTONIC ms (system-wide on QNX) */
    volatile int32_t  cons_pid;      /* helper */
    volatile uint32_t cons_hb_ms;    /* helper */

    /* published by the helper, about once a second */
    volatile int32_t  sink_state;    /* 0 idle, 1 running, -1 disabled for good */
    volatile int32_t  gate;          /* CK_GATE_* */

    /* published by SAL */
    volatile uint32_t scale_w, scale_h;     /* 0 = not scaled */
    volatile uint32_t cnt_seq;              /* seqlock over the four counters */
    volatile uint32_t cnt[8];               /* aus, idrs, resyncs, dropped: lo/hi words */
    volatile uint32_t ring_drops;           /* frames SAL could not hand over */

    sem_t wake;                      /* process-shared; SAL posts once per record */

    uint8_t ring[CK_RING];
};

#define CK_BARRIER() __sync_synchronize()

static inline uint32_t ck_align8(uint32_t n) { return (n + 7u) & ~7u; }

/* SAL side. 1 = queued, 0 = no room (or too big). Never blocks. */
static inline int ck_ring_put(struct ck_shm *s, const uint8_t *cfg, uint16_t cfg_len,
                              const uint8_t *au, uint32_t au_len,
                              unsigned nal_len_size, unsigned idr)
{
    uint32_t total = ck_align8((uint32_t)sizeof(struct ck_rec) + cfg_len + au_len);
    uint32_t head = s->head, tail = s->tail, pos, contig, freeb;
    struct ck_rec *r;

    CK_BARRIER();                    /* tail read before we overwrite what it freed */
    if (total > CK_RING / 2u) return 0;
    freeb = CK_RING - (head - tail);
    pos = head & (CK_RING - 1u);
    contig = CK_RING - pos;
    if (total > contig) {            /* does not fit before the end: pad to the start */
        if (contig + total > freeb) return 0;
        r = (struct ck_rec *)(s->ring + pos);
        r->magic = CK_PAD_MAGIC;
        r->total = contig;
        head += contig;
        pos = 0;
    } else if (total > freeb) {
        return 0;
    }
    r = (struct ck_rec *)(s->ring + pos);
    r->magic = CK_REC_MAGIC;
    r->total = total;
    r->au_len = au_len;
    r->cfg_len = cfg_len;
    r->nal_len_size = (uint8_t)nal_len_size;
    r->idr = (uint8_t)(idr ? 1 : 0);
    if (cfg_len) memcpy((uint8_t *)(r + 1), cfg, cfg_len);
    memcpy((uint8_t *)(r + 1) + cfg_len, au, au_len);
    CK_BARRIER();                    /* the record is complete before it is published */
    s->head = head + total;
    return 1;
}

/* Helper side: the next record, or NULL when empty (pads are skipped). The caller uses
 * it, then calls ck_ring_done(). A record that makes no sense discards the whole ring:
 * the next keyframe starts the picture again. */
static inline const struct ck_rec *ck_ring_peek(struct ck_shm *s, int *corrupt)
{
    for (;;) {
        uint32_t head = s->head, tail = s->tail, pos;
        const struct ck_rec *r;
        CK_BARRIER();                /* head read before the data it covers */
        if (head == tail) return NULL;
        pos = tail & (CK_RING - 1u);
        r = (const struct ck_rec *)(s->ring + pos);
        if (r->magic == CK_PAD_MAGIC && r->total == CK_RING - pos) {
            CK_BARRIER();
            s->tail = tail + r->total;
            continue;
        }
        if (r->magic != CK_REC_MAGIC || r->total < sizeof(*r) || r->total > head - tail ||
            r->total > CK_RING - pos ||
            (uint32_t)sizeof(*r) + r->cfg_len > r->total ||
            r->au_len > r->total - (uint32_t)sizeof(*r) - r->cfg_len) {
            if (corrupt) ++*corrupt;
            CK_BARRIER();
            s->tail = head;
            return NULL;
        }
        return r;
    }
}

static inline void ck_ring_done(struct ck_shm *s, const struct ck_rec *r)
{
    uint32_t total = r->total;
    CK_BARRIER();                    /* finished reading before SAL may reuse the bytes */
    s->tail = s->tail + total;
}

#endif
