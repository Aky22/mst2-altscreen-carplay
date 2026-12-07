/* Host test for include/alt111_sps.h (coded picture size from an H.264 SPS).
 *
 *   cc -O2 -Wall -I src/altscreen111-mst2/include tools/test-sps-size.c -o /tmp/s && /tmp/s
 *
 * Builds SPS NAL units bit by bit in the order of ITU-T H.264 7.3.2.1.1 -- High and
 * Baseline profile, with and without scaling matrices, all three POC types, frame and
 * field coding -- inserts emulation-prevention bytes as an encoder would, and checks the
 * parser returns the size that went in. */
#include <stdio.h>
#include <string.h>
#include "alt111_sps.h"

struct bw { uint8_t b[256]; unsigned bit; };
static void put(struct bw *w, unsigned v, unsigned k)
{
    while (k--) {
        if ((v >> k) & 1u) w->b[w->bit >> 3] |= (uint8_t)(0x80u >> (w->bit & 7u));
        w->bit++;
    }
}
static void ue(struct bw *w, unsigned v)
{
    unsigned x = v + 1u, n = 0, t = x;
    while (t > 1u) { t >>= 1; ++n; }
    put(w, 0, n); put(w, x, n + 1u);
}
static void se(struct bw *w, int v) { ue(w, v > 0 ? (unsigned)(2 * v - 1) : (unsigned)(-2 * v)); }

/* -> NAL with header and emulation prevention; returns its length */
static size_t make_sps(uint8_t *out, unsigned profile, int scaling, unsigned poc,
                       unsigned wmb, unsigned hmap, int frame_only)
{
    struct bw w;
    size_t i, n, k = 0, zeros = 0;
    memset(&w, 0, sizeof(w));
    put(&w, profile, 8); put(&w, 0, 8); put(&w, 31, 8);   /* profile, constraints, level */
    ue(&w, 0);                                            /* sps id */
    if (profile == 100) {
        ue(&w, 1); ue(&w, 0); ue(&w, 0); put(&w, 0, 1);   /* 4:2:0, 8 bit, no bypass */
        put(&w, scaling ? 1u : 0u, 1);
        if (scaling) {
            int l;
            for (l = 0; l < 8; ++l) {
                put(&w, l == 0 || l == 6 ? 1u : 0u, 1);    /* lists 0 (4x4) and 6 (8x8) */
                if (l == 0 || l == 6) {
                    int j, size = l < 6 ? 16 : 64;
                    for (j = 0; j < size; ++j) se(&w, j % 3 - 1);
                }
            }
        }
    }
    ue(&w, 0);                                            /* log2_max_frame_num - 4 */
    ue(&w, poc);
    if (poc == 0) ue(&w, 2);
    else if (poc == 1) { put(&w, 0, 1); se(&w, -1); se(&w, 2); ue(&w, 2); se(&w, 1); se(&w, -3); }
    ue(&w, 3); put(&w, 0, 1);                             /* refs, gaps */
    ue(&w, wmb - 1u); ue(&w, hmap - 1u); put(&w, frame_only ? 1u : 0u, 1);
    if (!frame_only) put(&w, 0, 1);
    put(&w, 1, 1);                                        /* direct_8x8 */
    put(&w, 1, 1); ue(&w, 0); ue(&w, 7); ue(&w, 0); ue(&w, 4);   /* crop: right 7*2, bottom 4*2 */
    put(&w, 0, 1); put(&w, 1, 1);                         /* no VUI, stop bit */
    n = (w.bit + 7u) / 8u;
    out[k++] = 0x67;
    for (i = 0; i < n; ++i) {
        if (zeros >= 2 && w.b[i] <= 3) { out[k++] = 3; zeros = 0; }
        out[k++] = w.b[i];
        zeros = w.b[i] == 0 ? zeros + 1 : 0;
    }
    return k;
}

int main(void)
{
    static const struct { unsigned profile; int scaling; unsigned poc, wmb, hmap; int frame_only; } c[] = {
        { 100, 0, 0, 64, 24, 1 },   /* native Type-111: 1024x384 */
        { 100, 0, 0, 51, 19, 1 },   /* 80 %: 816x304 */
        { 100, 0, 2, 32, 12, 1 },   /* 50 %: 512x192 */
        { 100, 1, 0, 64, 24, 1 },   /* scaling matrices */
        { 100, 1, 1, 51, 19, 1 },   /* POC type 1 */
        {  66, 0, 2, 50, 30, 1 },   /* Baseline 800x480 */
        { 100, 0, 0, 80, 23, 0 },   /* field coding: 1280x736 */
        {  77, 0, 0,  1,  1, 1 },   /* one macroblock: lots of zero bytes */
    };
    uint8_t nal[300];
    unsigned i, fail = 0;
    for (i = 0; i < sizeof(c) / sizeof(c[0]); ++i) {
        unsigned w = 0, h = 0, ew = c[i].wmb * 16u, eh = c[i].hmap * 16u * (c[i].frame_only ? 1u : 2u);
        size_t n = make_sps(nal, c[i].profile, c[i].scaling, c[i].poc, c[i].wmb, c[i].hmap, c[i].frame_only);
        int rc = v_sps_coded_size(nal, n, &w, &h);
        int ok = rc == 0 && w == ew && h == eh;
        printf("%s profile %3u scaling %d poc %u: %ux%u (want %ux%u, %zu B)\n",
               ok ? "ok  " : "FAIL", c[i].profile, c[i].scaling, c[i].poc, w, h, ew, eh, n);
        if (!ok) ++fail;
    }
    {   /* not an SPS, and truncated input, must be refused */
        uint8_t pps[] = { 0x68, 0xee, 0x3c, 0x80 };
        unsigned w, h;
        size_t n = make_sps(nal, 100, 0, 0, 64, 24, 1);
        if (v_sps_coded_size(pps, sizeof(pps), &w, &h) == 0) { printf("FAIL: PPS accepted\n"); ++fail; }
        if (v_sps_coded_size(nal, 6, &w, &h) == 0) { printf("FAIL: truncated SPS accepted\n"); ++fail; }
        (void)n;
    }
    printf(fail ? "FAIL\n" : "PASS\n");
    return fail ? 1 : 0;
}
