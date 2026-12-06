/* Host test for the SAL -> cpvc111d shared ring (include/alt111_cockpit_ipc.h).
 *
 *   cc -O2 -pthread -I src/altscreen111-mst2/include tools/test-cockpit-ring.c -o /tmp/t && /tmp/t
 *
 * One producer thread, one consumer thread, random record sizes (up to ~300 KB, so the
 * ring wraps and fills constantly), a consumer that sometimes stalls. Every record carries
 * a sequence number and a byte pattern derived from it; the consumer checks both, and that
 * nothing it receives is out of order. Dropped records (ring full) are allowed and counted. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>
#include "alt111_cockpit_ipc.h"

static struct ck_shm *s;
static volatile int done;
static unsigned long produced, dropped, consumed, bad;
#define N_RECORDS 200000u

static uint32_t rnd(uint32_t *st) { *st = *st * 1103515245u + 12345u; return *st >> 8; }

static void *producer(void *a)
{
    static uint8_t buf[400000], cfg[64];
    uint32_t st = 1, seq;
    (void)a;
    for (seq = 0; seq < N_RECORDS; ++seq) {
        uint32_t n = 8 + rnd(&st) % ((rnd(&st) % 20 == 0) ? 300000u : 20000u), i;
        uint16_t cl = (uint16_t)(rnd(&st) % 48);
        memcpy(buf, &seq, 4); memcpy(buf + 4, &n, 4);
        for (i = 8; i < n; ++i) buf[i] = (uint8_t)(seq * 31u + i);
        for (i = 0; i < cl; ++i) cfg[i] = (uint8_t)(seq + i);
        if (ck_ring_put(s, cfg, cl, buf, n, 4, seq & 1)) ++produced; else ++dropped;
    }
    done = 1;
    return NULL;
}

static void *consumer(void *a)
{
    uint32_t st = 7, last = 0;
    int first = 1, corrupt = 0;
    (void)a;
    for (;;) {
        const struct ck_rec *r = ck_ring_peek(s, &corrupt);
        if (!r) {
            if (done && s->head == s->tail) break;
            continue;
        }
        {
            const uint8_t *cfg = (const uint8_t *)(r + 1), *au = cfg + r->cfg_len;
            uint32_t seq, n, i;
            memcpy(&seq, au, 4); memcpy(&n, au + 4, 4);
            if (n != r->au_len || (r->idr != (seq & 1)) || r->nal_len_size != 4) ++bad;
            if (!first && seq <= last) ++bad;
            for (i = 8; i < n; ++i) if (au[i] != (uint8_t)(seq * 31u + i)) { ++bad; break; }
            for (i = 0; i < r->cfg_len; ++i) if (cfg[i] != (uint8_t)(seq + i)) { ++bad; break; }
            last = seq; first = 0;
        }
        ck_ring_done(s, r);
        ++consumed;
        if (rnd(&st) % 5000 == 0) usleep(2000);   /* a decoder hiccup */
    }
    if (corrupt) { printf("corrupt=%d\n", corrupt); bad += (unsigned long)corrupt; }
    return NULL;
}

int main(void)
{
    pthread_t p, c;
    s = calloc(1, sizeof(*s));
    s->magic = CK_MAGIC; s->version = CK_VERSION; s->size = sizeof(*s);
    s->head = s->tail = 0xFFFF0000u;              /* counters wrap during the run */
    pthread_create(&c, NULL, consumer, NULL);
    pthread_create(&p, NULL, producer, NULL);
    pthread_join(p, NULL); pthread_join(c, NULL);
    printf("produced=%lu dropped=%lu consumed=%lu bad=%lu\n", produced, dropped, consumed, bad);
    if (bad || consumed != produced || produced == 0 || dropped == 0) { printf("FAIL\n"); return 1; }
    printf("PASS\n");
    return 0;
}
