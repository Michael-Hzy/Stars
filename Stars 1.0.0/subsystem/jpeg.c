/* Baseline JPEG decoder for Stars.
 *
 * Decodes the original unmodified 8-bit baseline JFIF photograph (4:2:0,
 * 4:2:2 or 4:4:4) directly inside the kernel with integer-only arithmetic:
 * canonical Huffman tables, exact 8x8 separable IDCT in Q14 fixed point,
 * and bilinear chroma upsampling with Q16 YCbCr to RGB conversion.
 *
 * No floating point, no libc, no compiler auto-vectorization required. */
#include "subsystem/string.h"

#define JPEG_MAX_W      1280
#define JPEG_MAX_H      1024
#define JPEG_MAX_COMP   4
#define JPEG_MAX_BLOCKS  ((JPEG_MAX_W / 8 + 2) * (JPEG_MAX_H / 8 + 2))
#define JPEG_COS_Q14    16384

typedef struct {
    int count[17];
    int value[256];
    int mincode[17];
    int maxcode[17];
    int valptr[17];
} jhuff_t;

typedef struct {
    const unsigned char *data;
    unsigned int size;
    unsigned int pos;
    unsigned int bitbuf;
    int bitcnt;
    int eoi;
} jbits_t;

typedef struct {
    int id;
    int h, v;
    int qt;
    int dc, ac;
    int pred;
    unsigned char *plane;
} jcomp_t;

typedef struct {
    int w, h;
    int comps;
    int restart;
    int mcu_w, mcu_h;
    jcomp_t comp[JPEG_MAX_COMP];
    unsigned int qtab[4][64];
    jhuff_t dc_tab[4], ac_tab[4];
} jinfo_t;

static const unsigned char g_zigzag[64] = {
     0,  1,  8, 16,  9,  2,  3, 10,
    17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63
};

/* A[x][u] = C(u)/2 * cos((2x+1)*u*pi/16) in Q14, exact 2D IDCT kernel. */
static const int g_idct[8][8] = {
    {  5793,   8035,   7568,   6811,   5793,   4551,   3135,   1598},
    {  5793,   6811,   3135,  -1598,  -5793,  -8035,  -7568,  -4551},
    {  5793,   4551,  -3135,  -8035,  -5793,   1598,   7568,   6811},
    {  5793,   1598,  -7568,  -4551,   5793,   6811,  -3135,  -8035},
    {  5793,  -1598,  -7568,   4551,   5793,  -6811,  -3135,   8035},
    {  5793,  -4551,  -3135,   8035,  -5793,  -1598,   7568,  -6811},
    {  5793,  -6811,   3135,   1598,  -5793,   8035,  -7568,   4551},
    {  5793,  -8035,   7568,  -6811,   5793,  -4551,   3135,  -1598}
};

static int get_bit(jbits_t *b)
{
    int v;
    if (b->eoi) return 0;
    while (b->bitcnt == 0) {
        if (b->pos >= b->size) { b->eoi = 1; return 0; }
        v = b->data[b->pos++];
        if (v == 0xFF) {
            int m;
            if (b->pos >= b->size) { b->eoi = 1; return 0; }
            m = b->data[b->pos++];
            while (m == 0xFF) {
                if (b->pos >= b->size) { b->eoi = 1; return 0; }
                m = b->data[b->pos++];
            }
            if (m == 0x00) {
                /* Stuffed 0xFF byte inside entropy data. */
            } else if (m >= 0xD0 && m <= 0xD7) {
                /* Restart marker: treat as end of entropy segment. */
                b->eoi = 1;
                return 0;
            } else {
                b->eoi = 1;
                return 0;
            }
        }
        b->bitbuf = (unsigned int)v;
        b->bitcnt = 8;
    }
    b->bitcnt--;
    return (int)((b->bitbuf >> b->bitcnt) & 1u);
}

static int get_bits(jbits_t *b, int n)
{
    int v = 0;
    while (n-- > 0)
        v = (v << 1) | get_bit(b);
    return v;
}

static int huff_decode(jbits_t *b, const jhuff_t *h)
{
    int code = 0, len;
    for (len = 1; len <= 16; len++) {
        code = (code << 1) | get_bit(b);
        if (b->eoi) return -1;
        if (code <= h->maxcode[len])
            return h->value[h->valptr[len] + code - h->mincode[len]];
    }
    return -1;
}

static int extend_bits(int v, int n)
{
    if (n == 0) return 0;
    if (v < (1 << (n - 1)))
        v -= (1 << n) - 1;
    return v;
}

static void build_huff(jhuff_t *h, const unsigned char *p)
{
    int len, i, code = 0, k = 0;
    memset(h, 0, sizeof(*h));
    for (len = 1; len <= 16; len++) {
        h->count[len] = p[len - 1];
        code <<= 1;
        h->mincode[len] = code;
        h->valptr[len] = k;
        k += h->count[len];
        h->maxcode[len] = code + h->count[len] - 1;
        code += h->count[len];
    }
    for (i = 0; i < k; i++)
        h->value[i] = p[16 + i];
}

static void idct_8x8(const int *in, unsigned char *out, int stride)
{
    int tmp[64], x, y, u, v;
    for (x = 0; x < 8; x++) {
        for (v = 0; v < 8; v++) {
            int s = 0;
            for (u = 0; u < 8; u++)
                s += g_idct[x][u] * in[v * 8 + u];
            tmp[v * 8 + x] = (s + (JPEG_COS_Q14 >> 1)) >> 14;
        }
    }
    for (y = 0; y < 8; y++) {
        for (x = 0; x < 8; x++) {
            int s = 0;
            for (v = 0; v < 8; v++)
                s += g_idct[y][v] * tmp[v * 8 + x];
            s = (s + (JPEG_COS_Q14 >> 1)) >> 14;
            s += 128;
            if (s < 0) s = 0;
            if (s > 255) s = 255;
            out[y * stride + x] = (unsigned char)s;
        }
    }
}

static int decode_block(jbits_t *b, jinfo_t *j, jcomp_t *c,
                        int *out, int dc_only)
{
    int k = 1, s, diff, t, z, n;
    unsigned int *q = j->qtab[c->qt];
    memset(out, 0, 64 * sizeof(int));
    s = huff_decode(b, &j->dc_tab[c->dc]);
    if (s < 0) return -1;
    t = get_bits(b, s);
    if (b->eoi) return -1;
    diff = extend_bits(t, s);
    c->pred += diff;
    out[0] = c->pred * (int)q[0];
    if (dc_only) return 0;
    while (k < 64) {
        int rs = huff_decode(b, &j->ac_tab[c->ac]);
        int run, size;
        if (rs < 0) return -1;
        run = rs >> 4;
        size = rs & 15;
        if (size == 0) {
            if (run == 15) { k += 16; continue; }
            return 0;
        }
        k += run;
        if (k >= 64) return -1;
        n = get_bits(b, size);
        if (b->eoi) return -1;
        z = g_zigzag[k];
        out[z] = extend_bits(n, size) * (int)q[z];
        k++;
    }
    return 0;
}

/* Chroma plane sizes are rounded up to whole MCU blocks. */
static int plane_stride(const jinfo_t *j, const jcomp_t *c)
{
    int mcus_x = (j->w + j->mcu_w * 8 - 1) / (j->mcu_w * 8);
    return mcus_x * c->h * 8;
}

static int plane_height(const jinfo_t *j, const jcomp_t *c)
{
    int mcus_y = (j->h + j->mcu_h * 8 - 1) / (j->mcu_h * 8);
    return mcus_y * c->v * 8;
}

static int jpeg_marker_len(const unsigned char *d, unsigned int size,
                           unsigned int pos)
{
    if (pos + 2 > size) return -1;
    return (int)((d[pos] << 8) | d[pos + 1]);
}

/* Decode a baseline JPEG into an RGB24 buffer of width * height * 3.
 * Returns 0 on success, -1 on unsupported or malformed input. */
int jpeg_decode_rgb(const unsigned char *d, unsigned int size,
                    unsigned char *rgb, int *out_w, int *out_h)
{
    jinfo_t j;
    jbits_t b;
    unsigned int pos = 2;
    int ci, i, mx, my;
    int max_h = 1, max_v = 1;
    int coeff[64];
    unsigned char block[64];

    memset(&j, 0, sizeof(j));
    if (size < 4 || d[0] != 0xFF || d[1] != 0xD8)
        return -1;

    while (pos + 1 < size) {
        int marker, len;
        if (d[pos] != 0xFF) { pos++; continue; }
        while (pos < size && d[pos] == 0xFF) pos++;
        if (pos >= size) break;
        marker = d[pos++];
        if (marker == 0xD9) break;
        if (marker == 0xD8 || (marker >= 0xD0 && marker <= 0xD7))
            continue;
        len = jpeg_marker_len(d, size, pos);
        if (len < 2 || pos + len > size) return -1;

        if (marker == 0xDB) {                  /* DQT */
            unsigned int p = pos + 2;
            while (p < pos + len) {
                int pq = d[p] >> 4, tq = d[p] & 15;
                int k;
                p++;
                if (tq >= 4) return -1;
                if (pq == 0) {
                    for (k = 0; k < 64; k++)
                        j.qtab[tq][g_zigzag[k]] = d[p + k];
                    p += 64;
                } else {
                    for (k = 0; k < 64; k++)
                        j.qtab[tq][g_zigzag[k]] =
                            (d[p + k * 2] << 8) | d[p + k * 2 + 1];
                    p += 128;
                }
            }
        } else if (marker == 0xC4) {           /* DHT */
            unsigned int p = pos + 2;
            while (p < pos + len) {
                int tc = d[p] >> 4, th = d[p] & 15;
                int cnt = 0, k;
                p++;
                if (tc > 1 || th >= 4) return -1;
                for (k = 0; k < 16; k++) cnt += d[p + k];
                if (cnt > 256 || p + 16 + cnt > pos + len) return -1;
                build_huff(tc ? &j.ac_tab[th] : &j.dc_tab[th], d + p);
                p += 16 + cnt;
            }
        } else if (marker == 0xDD) {           /* DRI */
            if (len >= 4)
                j.restart = (d[pos + 2] << 8) | d[pos + 3];
        } else if (marker == 0xC0 || marker == 0xC1) { /* SOF0/SOF1 */
            int p = pos + 2;
            if (d[p] != 8) return -1;
            j.h = (d[p + 1] << 8) | d[p + 2];
            j.w = (d[p + 3] << 8) | d[p + 4];
            j.comps = d[p + 5];
            if (j.w <= 0 || j.h <= 0 || j.w > JPEG_MAX_W ||
                j.h > JPEG_MAX_H || j.comps < 1 || j.comps > JPEG_MAX_COMP)
                return -1;
            p += 6;
            for (ci = 0; ci < j.comps; ci++) {
                jcomp_t *c = &j.comp[ci];
                c->id = d[p];
                c->h = d[p + 1] >> 4;
                c->v = d[p + 1] & 15;
                c->qt = d[p + 2];
                if (c->h < 1 || c->h > 4 || c->v < 1 || c->v > 4 ||
                    c->qt >= 4) return -1;
                if (c->h > max_h) max_h = c->h;
                if (c->v > max_v) max_v = c->v;
                p += 3;
            }
            j.mcu_w = max_h;
            j.mcu_h = max_v;
        } else if (marker == 0xDA) {           /* SOS */
            int p = pos + 2;
            int ns = d[p++];
            if (ns > j.comps) return -1;
            for (i = 0; i < ns; i++) {
                int id = d[p], td = d[p + 1];
                p += 2;
                for (ci = 0; ci < j.comps; ci++) {
                    if (j.comp[ci].id == id) {
                        j.comp[ci].dc = td >> 4;
                        j.comp[ci].ac = td & 15;
                        break;
                    }
                }
            }
            if (p + 3 > (int)(pos + len)) return -1;
            if (d[p] != 0 || d[p + 1] != 63 || d[p + 2] != 0)
                return -1;
            pos += len;
            break;
        }
        pos += len;
    }

    if (j.w == 0 || j.h == 0) return -1;
    /* Allocate component planes in BSS only (no extra kernel image bytes). */
    for (ci = 0; ci < j.comps; ci++) {
        j.comp[ci].plane = (unsigned char *)0;
    }
    {
        /* Static planes sized for the supported JPEG envelope. */
        static unsigned char g_plane0[JPEG_MAX_BLOCKS * 64];
        static unsigned char g_plane1[JPEG_MAX_BLOCKS * 64];
        static unsigned char g_plane2[JPEG_MAX_BLOCKS * 64];
        static unsigned char g_plane3[JPEG_MAX_BLOCKS * 64];
        unsigned char *planes[4] = { g_plane0, g_plane1, g_plane2, g_plane3 };
        for (ci = 0; ci < j.comps; ci++)
            j.comp[ci].plane = planes[ci];
    }

    b.data = d;
    b.size = size;
    b.pos = pos;
    b.bitbuf = 0;
    b.bitcnt = 0;
    b.eoi = 0;

    mx = (j.w + j.mcu_w * 8 - 1) / (j.mcu_w * 8);
    my = (j.h + j.mcu_h * 8 - 1) / (j.mcu_h * 8);

    for (i = 0; i < mx * my; i++) {
        int ci2, vy, vx, dy, dx, y;
        if (j.restart && i && (i % j.restart) == 0) {
            /* Restart markers realign to the next byte boundary. */
            b.bitcnt = 0;
            b.eoi = 0;
            while (b.pos + 1 < size) {
                if (d[b.pos] == 0xFF && d[b.pos + 1] >= 0xD0 &&
                    d[b.pos + 1] <= 0xD7) {
                    b.pos += 2;
                    break;
                }
                b.pos++;
            }
            for (ci2 = 0; ci2 < j.comps; ci2++)
                j.comp[ci2].pred = 0;
        }
        for (ci2 = 0; ci2 < j.comps; ci2++) {
            jcomp_t *c = &j.comp[ci2];
            int stride = plane_stride(&j, c);
            for (vy = 0; vy < c->v; vy++) {
                for (vx = 0; vx < c->h; vx++) {
                    if (decode_block(&b, &j, c, coeff, 0) < 0)
                        return -1;
                    idct_8x8(coeff, block, 8);
                    dx = (i % mx) * c->h * 8 + vx * 8;
                    dy = (i / mx) * c->v * 8 + vy * 8;
                    for (y = 0; y < 8; y++) {
                        int py = dy + y;
                        if (py >= plane_height(&j, c)) continue;
                        memcpy(c->plane + py * stride + dx,
                               block + y * 8, 8);
                    }
                }
            }
        }
    }

    /* Bilinear chroma upsampling (centered on the luma grid) and exact
     * integer YCbCr -> RGB conversion. Coordinates are clamped before
     * floor/fraction so edge pixels never mix in the wrong chroma row. */
    if (j.comps < 3 || j.comp[0].h != j.mcu_w || j.comp[0].v != j.mcu_h)
        return -1;
    {
        jcomp_t *cy = &j.comp[0], *cb = &j.comp[1], *cr = &j.comp[2];
        int sy = plane_stride(&j, cy);
        int scb = plane_stride(&j, cb), scr = plane_stride(&j, cr);
        int hcb = plane_height(&j, cb), hcr = plane_height(&j, cr);
        int yq_max = (hcb - 1) << 16, yq_max_r = (hcr - 1) << 16;
        int xq_max = (scb - 1) << 16, xq_max_r = (scr - 1) << 16;
        int y, x;
        for (y = 0; y < j.h; y++) {
            unsigned char *dst = rgb + (unsigned int)y * j.w * 3;
            int yq = ((2 * y + 1) * cb->v * 32768) / j.mcu_h - 32768;
            int yrq = ((2 * y + 1) * cr->v * 32768) / j.mcu_h - 32768;
            int cby, cby1, fy, rby, rby1, rfy;
            if (yq < 0) yq = 0;
            if (yq > yq_max) yq = yq_max;
            if (yrq < 0) yrq = 0;
            if (yrq > yq_max_r) yrq = yq_max_r;
            cby = yq >> 16; fy = (yq & 65535) >> 12;
            cby1 = cby + 1 < hcb ? cby + 1 : cby;
            rby = yrq >> 16; rfy = (yrq & 65535) >> 12;
            rby1 = rby + 1 < hcr ? rby + 1 : rby;
            for (x = 0; x < j.w; x++) {
                int xq = ((2 * x + 1) * cb->h * 32768) / j.mcu_w - 32768;
                int xrq = ((2 * x + 1) * cr->h * 32768) / j.mcu_w - 32768;
                int cbx, cbx1, fx, rbx, rbx1, rfx;
                int yy = cy->plane[y * sy + x];
                int w00, w10, w01, w11, rw00, rw10, rw01, rw11;
                int cbv, crv, r, g, bl;
                if (xq < 0) xq = 0;
                if (xq > xq_max) xq = xq_max;
                if (xrq < 0) xrq = 0;
                if (xrq > xq_max_r) xrq = xq_max_r;
                cbx = xq >> 16; fx = (xq & 65535) >> 12;
                cbx1 = cbx + 1 < scb ? cbx + 1 : cbx;
                rbx = xrq >> 16; rfx = (xrq & 65535) >> 12;
                rbx1 = rbx + 1 < scr ? rbx + 1 : rbx;
                w00 = (16 - fx) * (16 - fy); w10 = fx * (16 - fy);
                w01 = (16 - fx) * fy;        w11 = fx * fy;
                rw00 = (16 - rfx) * (16 - rfy); rw10 = rfx * (16 - rfy);
                rw01 = (16 - rfx) * rfy;        rw11 = rfx * rfy;
                cbv = (cb->plane[cby * scb + cbx] * w00 +
                       cb->plane[cby * scb + cbx1] * w10 +
                       cb->plane[cby1 * scb + cbx] * w01 +
                       cb->plane[cby1 * scb + cbx1] * w11 + 128) >> 8;
                crv = (cr->plane[rby * scr + rbx] * rw00 +
                       cr->plane[rby * scr + rbx1] * rw10 +
                       cr->plane[rby1 * scr + rbx] * rw01 +
                       cr->plane[rby1 * scr + rbx1] * rw11 + 128) >> 8;
                cbv -= 128;
                crv -= 128;
                r  = yy + ((91881 * crv + 32768) >> 16);
                g  = yy - ((22553 * cbv + 46802 * crv + 32768) >> 16);
                bl = yy + ((116130 * cbv + 32768) >> 16);
                dst[x * 3]     = r  < 0 ? 0 : (r  > 255 ? 255 : (unsigned char)r);
                dst[x * 3 + 1] = g  < 0 ? 0 : (g  > 255 ? 255 : (unsigned char)g);
                dst[x * 3 + 2] = bl < 0 ? 0 : (bl > 255 ? 255 : (unsigned char)bl);
            }
        }
    }
    *out_w = j.w;
    *out_h = j.h;
    return 0;
}
