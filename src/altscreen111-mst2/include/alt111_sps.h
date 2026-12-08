/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * alt111_sps: the coded picture size of an H.264 stream, from its SPS (ITU-T H.264
 * 7.3.2.1.1). Header-only so the host test (tools/test-sps-size.c) builds it as is.
 */
#ifndef ALT111_SPS_H
#define ALT111_SPS_H

#include <stddef.h>
#include <stdint.h>

struct v_br { const uint8_t *p; size_t n, bit; };

static int v_br_u(struct v_br *b, unsigned k, unsigned *v)
{
    unsigned r = 0;
    while (k--) {
        if (b->bit >= b->n * 8u) return -1;
        r = (r << 1) | ((b->p[b->bit >> 3] >> (7u - (b->bit & 7u))) & 1u);
        b->bit++;
    }
    *v = r;
    return 0;
}

static int v_br_ue(struct v_br *b, unsigned *v)
{
    unsigned z = 0, bit, r;
    for (;;) {
        if (v_br_u(b, 1, &bit)) return -1;
        if (bit) break;
        if (++z > 31u) return -1;
    }
    if (v_br_u(b, z, &r)) return -1;
    *v = (unsigned)((1ull << z) - 1ull + r);
    return 0;
}

static int v_br_se(struct v_br *b, int *v)
{
    unsigned k;
    if (v_br_ue(b, &k)) return -1;
    *v = (k & 1u) ? (int)((k + 1u) / 2u) : -(int)(k / 2u);
    return 0;
}

/* nal = SPS NAL unit including its one-byte header. 0 = ok. */
static int v_sps_coded_size(const uint8_t *nal, size_t n, unsigned *w, unsigned *h)
{
    uint8_t rbsp[256];
    size_t i, k = 0, zeros = 0;
    struct v_br b;
    unsigned profile, u, x, pw, ph, fmo, chroma = 1;
    int sv;

    if (!nal || n < 5 || (nal[0] & 0x1fu) != 7u) return -1;
    for (i = 1; i < n && k < sizeof(rbsp); ++i) {       /* drop emulation prevention */
        if (zeros >= 2 && nal[i] == 3) { zeros = 0; continue; }
        zeros = nal[i] == 0 ? zeros + 1 : 0;
        rbsp[k++] = nal[i];
    }
    b.p = rbsp; b.n = k; b.bit = 0;
    if (v_br_u(&b, 8, &profile) || v_br_u(&b, 16, &u) || v_br_ue(&b, &u)) return -1;
    if (profile == 100 || profile == 110 || profile == 122 || profile == 244 ||
        profile == 44 || profile == 83 || profile == 86 || profile == 118 ||
        profile == 128 || profile == 138 || profile == 139 || profile == 134 ||
        profile == 135) {
        if (v_br_ue(&b, &chroma)) return -1;
        if (chroma == 3 && v_br_u(&b, 1, &u)) return -1;
        if (v_br_ue(&b, &u) || v_br_ue(&b, &u) || v_br_u(&b, 1, &u)) return -1;
        if (v_br_u(&b, 1, &u)) return -1;                /* seq_scaling_matrix_present */
        if (u) {
            unsigned lists = chroma == 3 ? 12u : 8u, l;
            for (l = 0; l < lists; ++l) {
                if (v_br_u(&b, 1, &x)) return -1;
                if (x) {
                    int last = 8, next = 8, d;
                    unsigned j, size = l < 6 ? 16u : 64u;
                    for (j = 0; j < size; ++j) {
                        if (next) {
                            if (v_br_se(&b, &d)) return -1;
                            next = (last + d + 256) % 256;
                        }
                        if (next) last = next;
                    }
                }
            }
        }
    }
    if (v_br_ue(&b, &u)) return -1;                      /* log2_max_frame_num_minus4 */
    if (v_br_ue(&b, &x)) return -1;                      /* pic_order_cnt_type */
    if (x == 0) {
        if (v_br_ue(&b, &u)) return -1;
    } else if (x == 1) {
        unsigned cnt, j;
        if (v_br_u(&b, 1, &u) || v_br_se(&b, &sv) || v_br_se(&b, &sv) || v_br_ue(&b, &cnt)) return -1;
        if (cnt > 255u) return -1;
        for (j = 0; j < cnt; ++j) if (v_br_se(&b, &sv)) return -1;
    }
    if (v_br_ue(&b, &u) || v_br_u(&b, 1, &u)) return -1; /* max_num_ref_frames, gaps */
    if (v_br_ue(&b, &pw) || v_br_ue(&b, &ph) || v_br_u(&b, 1, &fmo)) return -1;
    if (pw > 511u || ph > 511u) return -1;
    *w = (pw + 1u) * 16u;
    *h = (ph + 1u) * 16u * (fmo ? 1u : 2u);
    return 0;
}

#endif
