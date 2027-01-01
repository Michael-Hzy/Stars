/* Stars -- photo-matched Milky Way opening animation.
 *
 * Backdrop:
 *   The original unmodified JFIF photograph is embedded byte-for-byte in the
 *   disk image and decoded at startup by an integer baseline JPEG decoder.
 *   The decoded pixels are cover-scaled to the probed VBE resolution (never
 *   a fixed 1080p) with bilinear interpolation and no filters or tinting.
 *
 * Cinematic meteors:
 *   Two separated, slow passes. Each has a white-hot elongated coma, a soft
 *   lens bloom and a gently curved multi-layer wake that continuously cools
 *   from white through ice blue into deep indigo before dissolving to zero.
 *
 * Flicker-free presentation:
 *   All per-frame work (restore + breathing stars + meteor sprite) happens
 *   exclusively in gfx_work, a normal-RAM offscreen framebuffer. Only after
 *   the complete frame is composed are the dirty scanline spans copied from
 *   gfx_work into gfx_fb in one short, interrupt-free commit.
 *
 * Timing: RTC 64 Hz periodic interrupt drives an absolute tick target at
 * 32 fps (2 ticks per frame), giving a 5.0 second, 160-frame presentation. */
#include "subsystem/gfx.h"
#include "subsystem/string.h"
#include "subsystem/mathlib.h"
#include "subsystem/output.h"
#include "subsystem/rtc/rtc.h"
#include "subsystem/jpeg.h"

#define PHOTO_JPEG_ADDR      0x30000u    /* raw JFIF bytes loaded by stage2 */
#define PHOTO_JPEG_SIZE_ADDR 0x6058u
#define PHOTO_MAX_W          1280
#define PHOTO_MAX_H          1024

#define FRAMES          160       /* 160 / 32 fps = 5.0 seconds */
#define TICKS_PER_FRAME 2         /* RTC 64 Hz / 2 = 32 fps */
#define BREATH_STARS    16
#define MAX_METEORS     2
#define MAX_SEGS        1024
#define MAX_DIRTY       4096
#define SPRITE_BYTES    400000
#define ROW_MAX         1024
#define BOX_LIMIT       BREATH_STARS

typedef struct {
    fixed x0, y0, vx, vy;
    fixed start, end;
    int len;
    int ux, uy, px, py;      /* 1024-scaled direction and perpendicular */
    int inv_L, inv_curve;    /* Q16 reciprocals for division-free sampling */
} meteor_t;

typedef struct {
    int x, y, w, h;
} box_t;

typedef struct {
    int x, y, w;
} seg_t;

typedef struct {
    int dy, x0, x1;         /* relative to meteor head */
    int off;                /* offset into g_sprite_rgb */
} sprite_span_t;

typedef struct {
    int x, y;
    unsigned char r, g, b, mag;
} breath_t;

static breath_t      g_breathe[BREATH_STARS];
static meteor_t      g_meteors[MAX_METEORS];
static box_t         g_boxes[BOX_LIMIT];
static seg_t         g_dirty[MAX_DIRTY];
static int           g_dirty_count = 0;
static sprite_span_t g_sprite_spans[MAX_METEORS][MAX_SEGS];
static int           g_sprite_span_count[MAX_METEORS];
static unsigned char g_sprite_rgb[SPRITE_BYTES];
static int           g_sprite_used = 0;
static unsigned char g_photo_rgb[PHOTO_MAX_W * PHOTO_MAX_H * 3];
static int           g_photo_w = 0, g_photo_h = 0;
static int g_inv_core[17];
static int g_inv_halo[17];
static int g_ready = 0;
static unsigned char g_reg_a = 0, g_reg_b = 0;

static void build_meteor_sprite(int idx);

static inline unsigned char inb(unsigned short port)
{
    unsigned char v;
    __asm__ volatile ("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static inline void outb(unsigned short port, unsigned char val)
{
    __asm__ volatile ("outb %0, %1" : : "a"(val), "Nd"(port));
}

static inline unsigned char cmos_read(unsigned char reg)
{
    outb(0x70, reg);
    return inb(0x71);
}

static inline void cmos_write(unsigned char reg, unsigned char val)
{
    outb(0x70, reg);
    outb(0x71, val);
}

/* RTC rate select 0x0A = 64 Hz PIE. One tick is ~15.6 ms. */
static void anim_pie_start(void)
{
    while (cmos_read(0x8A) & 0x80)
        ;
    g_reg_a = cmos_read(0x8A);
    g_reg_b = cmos_read(0x8B);
    cmos_write(0x8A, (unsigned char)((g_reg_a & 0xF0) | 0x0A));
    cmos_write(0x8B, (unsigned char)((g_reg_b & ~0x40) | 0x40));
    (void)cmos_read(0x0C);
    __asm__ volatile ("sti");
}

static void anim_pie_stop(void)
{
    __asm__ volatile ("cli");
    cmos_write(0x8B, g_reg_b);
    cmos_write(0x8A, g_reg_a);
    (void)cmos_read(0x0C);
    /* Restore IF so callers never inherit a disabled interrupt flag. */
    __asm__ volatile ("sti");
}

static int isqrt_int(int v)
{
    int lo = 0, hi = 65536;
    if (v <= 1)
        return v;
    while (lo < hi) {
        int mid = (lo + hi + 1) >> 1;
        if (mid * mid <= v)
            lo = mid;
        else
            hi = mid - 1;
    }
    return lo;
}

/* Record one horizontal span of the offscreen frame that differs from the
 * previously submitted frame. All dirty spans are committed together. */
static void mark_dirty(int x, int y, int w)
{
    if (w <= 0 || y < 0 || y >= (int)gfx_h)
        return;
    if (x < 0) { w += x; x = 0; }
    if (x + w > (int)gfx_w) w = (int)gfx_w - x;
    if (w <= 0 || g_dirty_count >= MAX_DIRTY)
        return;
    g_dirty[g_dirty_count].x = x;
    g_dirty[g_dirty_count].y = y;
    g_dirty[g_dirty_count].w = w;
    g_dirty_count++;
}

/* Write the final composed frame into normal RAM, never into display VRAM. */
static void add_pixel(int x, int y, unsigned char r, unsigned char g,
                      unsigned char b, int add)
{
    unsigned int off;
    int v;
    if (x < 0 || x >= (int)gfx_w || y < 0 || y >= (int)gfx_h || add <= 0)
        return;
    off = (unsigned int)y * gfx_pitch + (unsigned int)x * GFX_BYTES;
    v = gfx_work[off] + ((b * add) >> 8);
    gfx_work[off] = v > 255 ? 255 : (unsigned char)v;
    v = gfx_work[off + 1] + ((g * add) >> 8);
    gfx_work[off + 1] = v > 255 ? 255 : (unsigned char)v;
    v = gfx_work[off + 2] + ((r * add) >> 8);
    gfx_work[off + 2] = v > 255 ? 255 : (unsigned char)v;
}

/* Atomically publish every completed dirty span to the display. The dirty
 * list is kept intact for the next frame's restore_spans() pass. */
static void commit_dirty(void)
{
    int i;
    for (i = 0; i < g_dirty_count; i++) {
        seg_t *s = &g_dirty[i];
        unsigned int off = (unsigned int)s->y * gfx_pitch +
                           (unsigned int)s->x * GFX_BYTES;
        memcpy(gfx_fb + off, gfx_work + off, (unsigned int)s->w * GFX_BYTES);
    }
}

/* Decode the original unmodified JFIF photograph and cover-scale it to
 * the probed VBE resolution without cropping the aspect ratio. Bilinear
 * interpolation only resamples for display; the decoded source pixels are
 * exact, with no filters, tinting or procedural overlays. */
static void paint_photo(void)
{
    unsigned int jpeg_size = *(volatile unsigned int *)PHOTO_JPEG_SIZE_ADDR;
    int pw = 0, ph = 0, scale, off_x, off_y, inv_scale;
    unsigned int y, x;

    if (jpeg_size < 1000 || jpeg_size > 0x100000u)
        return;
    if (jpeg_decode_rgb((const unsigned char *)PHOTO_JPEG_ADDR, jpeg_size,
                        g_photo_rgb, &pw, &ph) != 0)
        return;
    if (pw < 2 || ph < 2)
        return;
    g_photo_w = pw;
    g_photo_h = ph;

    scale = ((int)gfx_w * 65536) / pw;
    if (((int)gfx_h * 65536) / ph > scale)
        scale = ((int)gfx_h * 65536) / ph;
    off_x = ((int)gfx_w - ((pw * scale) >> 16)) >> 1;
    off_y = ((int)gfx_h - ((ph * scale) >> 16)) >> 1;
    inv_scale = 16777216 / (scale >> 8);   /* Q16 source pixels per output pixel */

    for (y = 0; y < gfx_h; y++) {
        int syq = ((int)y - off_y) * inv_scale;
        int sy = syq >> 16, fy = syq & 65535;
        int sy1 = sy + 1;
        unsigned int *dst = (unsigned int *)(gfx_bg + y * gfx_pitch);
        if (sy < 0) sy = 0;
        if (sy >= ph) sy = ph - 1;
        if (sy1 >= ph) sy1 = ph - 1;
        for (x = 0; x < gfx_w; x++) {
            int sxq = ((int)x - off_x) * inv_scale;
            int sx = sxq >> 16, fx = sxq & 65535;
            int sx1 = sx + 1;
            const unsigned char *p00, *p10, *p01, *p11;
            int r0, g0, b0, r1, g1, b1, r, g, b;
            if (sx < 0) sx = 0;
            if (sx >= pw) sx = pw - 1;
            if (sx1 >= pw) sx1 = pw - 1;
            p00 = g_photo_rgb + ((unsigned int)(sy * pw + sx) * 3);
            p10 = g_photo_rgb + ((unsigned int)(sy * pw + sx1) * 3);
            p01 = g_photo_rgb + ((unsigned int)(sy1 * pw + sx) * 3);
            p11 = g_photo_rgb + ((unsigned int)(sy1 * pw + sx1) * 3);
            r0 = p00[0] + (((p10[0] - p00[0]) * fx) >> 16);
            g0 = p00[1] + (((p10[1] - p00[1]) * fx) >> 16);
            b0 = p00[2] + (((p10[2] - p00[2]) * fx) >> 16);
            r1 = p01[0] + (((p11[0] - p01[0]) * fx) >> 16);
            g1 = p01[1] + (((p11[1] - p01[1]) * fx) >> 16);
            b1 = p01[2] + (((p11[2] - p01[2]) * fx) >> 16);
            r = r0 + (((r1 - r0) * fy) >> 16);
            g = g0 + (((g1 - g0) * fy) >> 16);
            b = b0 + (((b1 - b0) * fy) >> 16);
            dst[x] = (unsigned int)(unsigned char)b |
                     ((unsigned int)(unsigned char)g << 8) |
                     ((unsigned int)(unsigned char)r << 16);
        }
    }
}

/* Select the brightest isolated stars from the decoded photograph as
 * subtle breathing accents; their positions match the source exactly. */
static void pick_breath(void)
{
    int x, y, b, found = 0;
    int pw = g_photo_w, ph = g_photo_h;
    for (b = 0; b < BREATH_STARS; b++) {
        g_breathe[b].x = -1000;
        g_breathe[b].mag = 0;
    }
    if (pw < 8 || ph < 8) return;
    for (y = 3; y < ph - 3 && found < BREATH_STARS; y += 2) {
        for (x = 3; x < pw - 3 && found < BREATH_STARS; x += 2) {
            const unsigned char *p = g_photo_rgb + (unsigned int)(y * pw + x) * 3;
            const unsigned char *l = p - 6, *r = p + 6;
            const unsigned char *u = p - pw * 6, *d = p + pw * 6;
            int lum = p[0] * 3 + p[1] * 6 + p[2];
            int lum_l = l[0] * 3 + l[1] * 6 + l[2];
            int lum_r = r[0] * 3 + r[1] * 6 + r[2];
            int lum_u = u[0] * 3 + u[1] * 6 + u[2];
            int lum_d = d[0] * 3 + d[1] * 6 + d[2];
            int rep = -1, k, min_mag = 255;
            if (lum < 480) continue;
            if (lum <= lum_l || lum <= lum_r || lum <= lum_u || lum <= lum_d)
                continue;
            for (k = 0; k < found; k++) {
                if (g_breathe[k].mag < min_mag) min_mag = g_breathe[k].mag;
                if ((int)g_breathe[k].mag * 10 < lum / 10) { rep = k; break; }
            }
            if (rep < 0 && found < BREATH_STARS) rep = found++;
            if (rep < 0) continue;
            g_breathe[rep].x = (int)(((unsigned long)x * gfx_w) / (unsigned long)pw);
            g_breathe[rep].y = (int)(((unsigned long)y * gfx_h) / (unsigned long)ph);
            g_breathe[rep].r = p[0];
            g_breathe[rep].g = p[1];
            g_breathe[rep].b = p[2];
            g_breathe[rep].mag = (unsigned char)min_mag;
        }
    }
}

/* A breathing star adds a tiny pulsing aura over its baked position. */
static void draw_breath(const breath_t *s, fixed t, box_t *box)
{
    int cx = s->x, cy = s->y;
    fixed arg = fx_mul(t, (fixed)(FX_2PI * 3)) +
                (fixed)(((cx * 13 + cy * 29) & 0xFFFF) << 4);
    int wave = (int)((fx_sin(arg) + FX_ONE) >> 9);   /* 0..255 */
    int a = 25 + ((wave * 45) >> 8);
    int dx, dy;
    if (cx < 0 || cy < 0) return;
    for (dy = -3; dy <= 3; dy++) {
        for (dx = -3; dx <= 3; dx++) {
            int d2 = dx * dx + dy * dy;
            int fall, glow;
            if (d2 > 9) continue;
            fall = ((9 - d2) * 256) / 9;
            glow = (fall * fall) >> 8;
            add_pixel(cx + dx, cy + dy, s->r, s->g, s->b, (a * glow) >> 8);
        }
    }
    box->x = cx - 4;
    box->y = cy - 4;
    box->w = 9;
    box->h = 9;
    for (dy = 0; dy < 9; dy++)
        mark_dirty(box->x, box->y + dy, 9);
}

/* Exact floor/ceil division for positive divisor (C truncates toward zero). */
static int div_floor(int a, int b)
{
    return a >= 0 ? a / b : -((-a + b - 1) / b);
}

static int div_ceil(int a, int b)
{
    return a >= 0 ? ((a + b - 1) / b) : -((-a) / b);
}

/* Narrow [lo,hi] by the integer constraint a <= dx * coef <= b. */
static void constrain_span(int *lo, int *hi, int a, int b, int coef)
{
    int t0, t1;
    if (coef == 0) {
        if (a > 0 || b < 0) {
            *lo = 1;
            *hi = 0;
        }
        return;
    }
    if (coef < 0) {
        /* a <= x*coef <= b with coef < 0 becomes -b <= x*|coef| <= -a */
        int tmp = a;
        a = -b;
        b = -tmp;
        coef = -coef;
    }
    t0 = div_ceil(a, coef);
    t1 = div_floor(b, coef);
    if (t0 > *lo) *lo = t0;
    if (t1 < *hi) *hi = t1;
}

/* Continuous luminous field of the cinematic meteor at a point relative to
 * its head. along runs from -30 (ahead of the coma) to L (tail tip), across
 * is perpendicular distance from the gently curved centerline. Returns 1
 * and fills the pre-scaled additive RGB contribution when lit. */
static int meteor_sample(int along, int across, const meteor_t *m,
                         unsigned char *rr, unsigned char *gg, unsigned char *bb)
{
    int L = m->len;
    int u, inv, env, d2, core, halo, v, slot;
    int head_a, bloom, r, g, b;
    int curve = along > 0 ? ((along * along * m->inv_curve) >> 16) : 0;

    across -= curve;
    if (along < -30 || along > L)
        return 0;

    if (along < 0) {
        u = 0;
        inv = 256;
    } else {
        u = (along * m->inv_L) >> 8;
        if (u > 256) u = 256;
        inv = 256 - u;
    }

    /* Smooth broad parabolic decay: the coma and upper wake carry the
     * energy, while the lower tail dissolves continuously into the sky. */
    env = (inv * (inv + 256)) >> 9;
    if (env > 256) env = 256;
    if (along < 0)
        env = (env * (256 + along * 7)) >> 8;
    if (env <= 0)
        return 0;

    /* Two Gaussian cross-sections: a sharp bright ridge inside a broad,
     * velvety halo. Both taper from the coma toward a fine tail. */
    slot = inv >> 4;
    if (slot > 16) slot = 16;
    d2 = across * across;
    core = 256 - ((d2 * g_inv_core[slot]) >> 8);
    halo = 256 - ((d2 * g_inv_halo[slot]) >> 8);
    if (core < 0) core = 0;
    if (halo < 0) halo = 0;
    core = (core * core) >> 8;
    halo = (halo * halo * halo) >> 16;
    v = ((env * core * 210) >> 16) + ((env * halo * 115) >> 16);

    /* White-hot elongated coma aligned with the direction of flight. */
    head_a = 0;
    {
        int ha = along + 3;
        int e2 = (ha * ha * 2) + (across * across * 16);
        if (e2 <= 256) {
            int f = 256 - e2;
            head_a = (f * f) >> 8;
            v += head_a;
        }
    }

    /* Wide soft lens bloom around the coma, giving a cinema-camera glow
     * without turning the wake into a solid stripe. */
    bloom = 0;
    {
        int ha = along + 3;
        d2 = ha * ha + across * across;
        if (d2 < 900) {
            int f = 900 - d2;
            bloom = (f * f) >> 14;
            v += bloom;
        }
    }
    if (v <= 0)
        return 0;
    if (v > 255) v = 255;

    /* Continuous temperature ramp: white-hot -> ice white -> ice blue ->
     * deep indigo, with the warm-white core reserved for the coma. */
    if (u < 48) {
        int k = (u * 256) / 48;
        r = 255;
        g = 252 - ((k * 12) >> 8);
        b = 248 + ((k * 7) >> 8);
    } else if (u < 140) {
        int k = ((u - 48) * 256) / 92;
        r = 255 - ((k * 85) >> 8);
        g = 240 - ((k * 35) >> 8);
        b = 255;
    } else {
        int k = ((u - 140) * 256) / 116;
        r = 170 - ((k * 110) >> 8);
        g = 205 - ((k * 105) >> 8);
        b = 255 - ((k * 45) >> 8);
    }
    if (head_a > 60 || along < 2) {
        r = 255; g = 250; b = 244;
    }
    *rr = (unsigned char)((r * v) >> 8);
    *gg = (unsigned char)((g * v) >> 8);
    *bb = (unsigned char)((b * v) >> 8);
    return 1;
}

/* Render one meteor's full graded wake once relative to its head at (0,0).
 * Each scanline stores only the lit span, so playback is a tiny additive
 * blit plus exact span restoration on the following frame. */
static void build_meteor_sprite(int idx)
{
    meteor_t *m = &g_meteors[idx];
    int L = m->len, ux = m->ux, uy = m->uy, px = m->px, py = m->py;
    int tx = -(ux * L) / 1024;
    int ty = -(uy * L) / 1024;
    int minx = (tx < 0 ? tx : 0) - 112;
    int maxx = (tx > 0 ? tx : 0) + 112;
    int miny = (ty < 0 ? ty : 0) - 112;
    int maxy = (ty > 0 ? ty : 0) + 112;
    int dy, used = g_sprite_used, count = 0;
    static unsigned char row[ROW_MAX * 3];

    if (minx < -100000) minx = -100000;
    if (maxx > 100000) maxx = 100000;
    if (miny < -100000) miny = -100000;
    if (maxy > 100000) maxy = 100000;

    for (dy = miny; dy <= maxy; dy++) {
        int lo = -100000, hi = 100000;
        int x0, x1, scan_x0, scan_x1, x, row_used = 0, first = 0, last = 0;
        int has = 0;

        constrain_span(&lo, &hi,
                       -(L + 2) * 1024 - dy * uy,
                       34 * 1024 - dy * uy, ux);
        constrain_span(&lo, &hi,
                       -112 * 1024 - dy * py,
                       112 * 1024 - dy * py, px);
        x0 = lo; x1 = hi;
        if (x0 < minx) x0 = minx;
        if (x1 > maxx) x1 = maxx;
        if (x0 > x1) continue;
        if (x1 - x0 + 1 > ROW_MAX) x1 = x0 + ROW_MAX - 1;
        scan_x0 = x0;
        scan_x1 = x1;

        for (x = scan_x0; x <= scan_x1; x++) {
            int along = -((x * ux + dy * uy) >> 10);
            int across = (x * px + dy * py) >> 10;
            unsigned char r = 0, g = 0, b = 0;
            if (!meteor_sample(along, across, m, &r, &g, &b)) {
                /* Clear the skipped slot: row is static and would otherwise
                 * carry bright pixels from the previous scanline into the
                 * thin wake, producing a jagged streak along the tail. */
                row[row_used++] = 0;
                row[row_used++] = 0;
                row[row_used++] = 0;
                continue;
            }
            row[row_used++] = r;
            row[row_used++] = g;
            row[row_used++] = b;
            if (!has) {
                first = x;
                has = 1;
            }
            last = x;
        }
        if (!has || count >= MAX_SEGS)
            continue;
        /* Two zero pixels of padding on each side keep the span edges soft */
        if (first - 2 > minx) first -= 2;
        if (last + 2 < maxx) last += 2;
        x0 = first; x1 = last;
        if (used + (x1 - x0 + 1) * 3 > SPRITE_BYTES)
            break;
        g_sprite_spans[idx][count].dy = dy;
        g_sprite_spans[idx][count].x0 = x0;
        g_sprite_spans[idx][count].x1 = x1;
        g_sprite_spans[idx][count].off = used;
        count++;
        for (x = x0; x <= x1; x++) {
            int p = (x - scan_x0) * 3;
            if (x < scan_x0 || x > scan_x1 ||
                p < 0 || p + 2 >= row_used || p + 2 >= ROW_MAX * 3) {
                g_sprite_rgb[used++] = 0;
                g_sprite_rgb[used++] = 0;
                g_sprite_rgb[used++] = 0;
            } else {
                g_sprite_rgb[used++] = row[p];
                g_sprite_rgb[used++] = row[p + 1];
                g_sprite_rgb[used++] = row[p + 2];
            }
        }
    }
    g_sprite_span_count[idx] = count;
    g_sprite_used = used;
}

/* Add the precomputed meteor spans for one frame and record their absolute
 * positions so the next frame can restore just those pixels. */
static void draw_meteor_sprite(int idx, fixed t)
{
    meteor_t *m = &g_meteors[idx];
    fixed span = m->end - m->start;
    fixed prog = span > 0
        ? (fixed)((((int)(t - m->start) >> 8) << 16) / ((int)span >> 8))
        : FX_ONE;
    int hx, hy, fade_in, fade_out, fade, k;

    if (prog < 0) prog = 0;
    if (prog > FX_ONE) prog = FX_ONE;
    hx = (int)((m->x0 + fx_mul(m->vx, prog)) >> 16);
    hy = (int)((m->y0 + fx_mul(m->vy, prog)) >> 16);
    fade_in  = (int)(fx_smoothstep(0, (fixed)5243, prog) >> 8);
    fade_out = (int)((FX_ONE - fx_smoothstep((fixed)52428, FX_ONE, prog)) >> 8);
    fade = (fade_in * fade_out) >> 8;
    if (fade <= 0)
        return;

    for (k = 0; k < g_sprite_span_count[idx]; k++) {
        sprite_span_t *sp = &g_sprite_spans[idx][k];
        int y = hy + sp->dy;
        int x0 = hx + sp->x0, x1 = hx + sp->x1;
        int crop = 0, w, j;
        unsigned char *p, *s;
        if (y < 0 || y >= (int)gfx_h)
            continue;
        if (x1 < 0 || x0 >= (int)gfx_w)
            continue;
        if (x0 < 0) { crop = -x0; x0 = 0; }
        if (x1 >= (int)gfx_w) x1 = (int)gfx_w - 1;
        w = x1 - x0 + 1;
        if (w <= 0)
            continue;
        mark_dirty(x0, y, w);
        p = gfx_work + (unsigned int)y * gfx_pitch + (unsigned int)x0 * GFX_BYTES;
        s = g_sprite_rgb + sp->off + crop * 3;
        /* Sprite stores RGB; the 32bpp framebuffer is BGRX. */
        for (j = 0; j < w; j++) {
            int v = p[0] + ((s[2] * fade) >> 8);
            p[0] = v > 255 ? 255 : (unsigned char)v;
            v = p[1] + ((s[1] * fade) >> 8);
            p[1] = v > 255 ? 255 : (unsigned char)v;
            v = p[2] + ((s[0] * fade) >> 8);
            p[2] = v > 255 ? 255 : (unsigned char)v;
            p += GFX_BYTES;
            s += 3;
        }
    }
}

/* All restoration happens in gfx_work, never in display VRAM. */
static void restore_spans(void)
{
    int i;
    for (i = 0; i < g_dirty_count; i++) {
        seg_t *s = &g_dirty[i];
        unsigned int off = (unsigned int)s->y * gfx_pitch +
                           (unsigned int)s->x * GFX_BYTES;
        memcpy(gfx_work + off, gfx_bg + off, (unsigned int)s->w * GFX_BYTES);
    }
}

/* Two clearly separated slow meteor passes with a dark gap between them.
 * Each wake stays compact enough not to blanket the sky or touch the other
 * meteor, with a luminous coma and smooth cinematic falloff. */
static void build_meteors(void)
{
    int i;
    g_meteors[0].x0 = (fixed)(14 * (int)gfx_w / 100) << 16;
    g_meteors[0].y0 = (fixed)( 4 * (int)gfx_h / 100) << 16;
    g_meteors[0].vx = (fixed)(38 * (int)gfx_w / 100) << 16;
    g_meteors[0].vy = (fixed)(34 * (int)gfx_h / 100) << 16;
    g_meteors[0].start = (fixed)(  8 << 16) / FRAMES;
    g_meteors[0].end   = (fixed)( 78 << 16) / FRAMES;
    g_meteors[0].len   = 150 + (int)(gfx_w / 8);

    g_meteors[1].x0 = (fixed)(88 * (int)gfx_w / 100) << 16;
    g_meteors[1].y0 = (fixed)( 6 * (int)gfx_h / 100) << 16;
    g_meteors[1].vx = (fixed)(-38 * (int)gfx_w / 100) << 16;
    g_meteors[1].vy = (fixed)(34 * (int)gfx_h / 100) << 16;
    g_meteors[1].start = (fixed)( 86 << 16) / FRAMES;
    g_meteors[1].end   = (fixed)(156 << 16) / FRAMES;
    g_meteors[1].len   = 150 + (int)(gfx_w / 8);

    for (i = 0; i < MAX_METEORS; i++) {
        meteor_t *m = &g_meteors[i];
        int vx = (int)(m->vx >> 16), vy = (int)(m->vy >> 16);
        int norm = isqrt_int(vx * vx + vy * vy);
        if (m->len > 480) m->len = 480;
        m->ux = norm ? vx * 1024 / norm : 1024;
        m->uy = norm ? vy * 1024 / norm : 0;
        m->px = -m->uy;
        m->py = m->ux;
        m->inv_L = 65536 / m->len + 1;
        m->inv_curve = 65536 / (m->len * 10 + 1);
    }
    /* Reciprocal cross-section tables: a sharp ridge inside a soft wide
     * halo that narrows continuously from the coma to the tail tip. */
    for (i = 0; i <= 16; i++) {
        int inv = i * 16;
        int wc = 2 + ((inv * 7) >> 8);
        int wh = 8 + ((inv * 20) >> 8);
        g_inv_core[i] = 65536 / (wc * wc + 1);
        g_inv_halo[i] = 65536 / (wh * wh + 1);
    }
    g_sprite_used = 0;
    for (i = 0; i < MAX_METEORS; i++)
        build_meteor_sprite(i);
}

void starfield_play(void)
{
    int f, i, drawn = 0;
    unsigned int target;

    if (!g_ready) {
        paint_photo();
        pick_breath();
        build_meteors();
        g_ready = 1;
    }
    gfx_present_bg();
    g_dirty_count = 0;

    anim_pie_start();
    target = rtc_ticks() + TICKS_PER_FRAME;
    for (f = 0; f < FRAMES; f++) {
        fixed t, env;
        unsigned int spin = 0;

        /* Absolute tick target eliminates cumulative pacing drift. A bounded
         * spin guards against a lost RTC interrupt so the animation can never
         * freeze permanently on a single frame. */
        while ((int)(rtc_ticks() - target) < 0 && spin < 0x10000000u) {
            __asm__ volatile ("pause");
            spin++;
        }
        if ((int)(rtc_ticks() - target) > (int)TICKS_PER_FRAME)
            target = rtc_ticks();
        target += TICKS_PER_FRAME;

        t = (fixed)(((f + 1) << 16) / FRAMES);
        if (t > FX_ONE) t = FX_ONE;
        env = fx_mul(fx_smoothstep(0, (fixed)9830, t),
                     FX_ONE - fx_smoothstep((fixed)58982, FX_ONE, t));

        /* Compose the entire frame offscreen, then publish only the finished
         * spans inside one short interrupt-free window. */
        __asm__ volatile ("cli");
        restore_spans();
        g_dirty_count = 0;
        drawn = 0;

        if (env > (fixed)2000) {
            for (i = 0; i < BREATH_STARS && drawn < BOX_LIMIT; i++) {
                draw_breath(&g_breathe[i], t, &g_boxes[drawn]);
                drawn++;
            }
        }
        for (i = 0; i < MAX_METEORS; i++) {
            if (t >= g_meteors[i].start && t < g_meteors[i].end)
                draw_meteor_sprite(i, t);
        }
        commit_dirty();
        __asm__ volatile ("sti");
    }
    __asm__ volatile ("cli");
    restore_spans();
    g_dirty_count = 0;
    memcpy(gfx_fb, gfx_bg, gfx_h * gfx_pitch);
    __asm__ volatile ("sti");
    anim_pie_stop();
}
