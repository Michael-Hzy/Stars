/* Graphical text output with pure C vector glyphs and a ghost-free cursor */
#include "subsystem/output.h"
#include "subsystem/gfx.h"
#include "subsystem/font_vec.h"
#include "subsystem/string.h"
#include "subsystem/rtc/rtc.h"
#include "setting/settings.h"

#define STATUS_MAX   16
#define CURSOR_BYTES 8192

#define BG_R  6
#define BG_G  9
#define BG_B  20
#define BAR_R 10
#define BAR_G 14
#define BAR_B 30
#define LINE_R 42
#define LINE_G 72
#define LINE_B 112
#define CLK_R 140
#define CLK_G 230
#define CLK_B 255

static const unsigned char vga_rgb[16][3] = {
    {  0,   0,   0}, {  0,   0, 170}, {  0, 170,   0}, {  0, 170, 170},
    {170,   0,   0}, {170,   0, 170}, {170,  85,   0}, {170, 170, 170},
    { 85,  85,  85}, { 85,  85, 255}, { 85, 255,  85}, { 85, 255, 255},
    {255,  85,  85}, {255,  85, 255}, {255, 255,  85}, {255, 255, 255}
};

static int gfx_ready = 0;
static int g_cell_w = 35, g_cell_h = 56;
static int g_cols = 1, g_rows = 1;
static unsigned int cursor = 0;   /* character-cell index; row 0 is status bar */
static int g_cursor_on = 1;
static int g_cursor_shown = 0;
static unsigned int g_cursor_x = 0, g_cursor_y = 0;
static unsigned int g_cursor_w = 0, g_cursor_h = 0;
static unsigned char g_cursor_backup[CURSOR_BYTES];
static volatile int g_busy = 0;
static volatile int g_animating = 0;

/* Offscreen composition of the status-clock cells. Only changed cells are
 * copied to the framebuffer, and each cell is composited in one pass so the
 * display never sees a cleared-before-redrawn frame. */
static unsigned char g_status_cache[STATUS_MAX * FONT_CACHE_W * FONT_CACHE_H * GFX_BYTES];
static char g_status_last[STATUS_MAX + 1];
static int g_status_ready = 0;
static int g_status_cells = 0;

void starfield_play(void);

static void ensure_gfx(void)
{
    int h, w;
    if (gfx_ready)
        return;
    if (gfx_init() != 0)
        return;
    h = (int)(gfx_h / 28);
    if (h < 24) h = 24;
    if (h > 36) h = 36;
    w = (h * 62 + 50) / 100;
    if (w < 14) w = 14;
    if (w > FONT_CACHE_W) w = FONT_CACHE_W;
    if (h > FONT_CACHE_H) h = FONT_CACHE_H;

    g_cell_h = h;
    g_cell_w = w;
    g_cols = (int)(gfx_w / (unsigned int)w);
    g_rows = (int)(gfx_h / (unsigned int)h);
    if (g_cols < 1) g_cols = 1;
    if (g_rows < 2) g_rows = 2;
    g_cursor_w = (unsigned int)(w - 2);
    g_cursor_h = (unsigned int)(h / 16 < 2 ? 2 : h / 16);
    font_vec_init(g_cell_w, g_cell_h);
    gfx_ready = 1;
    cursor = (unsigned int)g_cols;
}

static void fg_color(unsigned char *r, unsigned char *g, unsigned char *b)
{
    setting_req_t req = { SETTING_TEXT_COLOR, 0 };
    unsigned char attr = 0x0F;
    if (ssm_call("settings", SETTINGS_CMD_GET, &req) == SS_OK)
        attr = (unsigned char)req.value;
    *r = vga_rgb[attr & 0x0F][0];
    *g = vga_rgb[attr & 0x0F][1];
    *b = vga_rgb[attr & 0x0F][2];
}

/* Composite one glyph against a known background into any RGB buffer. */
static void blend_cell(unsigned char *dst, unsigned int stride,
                       unsigned int x0, unsigned int y0,
                       unsigned char ch,
                       unsigned char r, unsigned char g, unsigned char b,
                       unsigned char br, unsigned char bg, unsigned char bb)
{
    const unsigned char *alpha = font_vec_glyph(ch);
    unsigned int ry, rx;
    for (ry = 0; ry < (unsigned int)g_cell_h; ry++) {
        unsigned int off = (y0 + ry) * stride + x0 * GFX_BYTES;
        const unsigned char *row = alpha + ry * FONT_CACHE_W;
        for (rx = 0; rx < (unsigned int)g_cell_w; rx++) {
            int a = row[rx], inv = 255 - a;
            dst[off]     = (unsigned char)((bb * inv + b * a + 128) >> 8);
            dst[off + 1] = (unsigned char)((bg * inv + g * a + 128) >> 8);
            dst[off + 2] = (unsigned char)((br * inv + r * a + 128) >> 8);
            dst[off + 3] = 0;
            off += GFX_BYTES;
        }
    }
}

static void draw_glyph(unsigned char ch, unsigned int col, unsigned int row,
                       unsigned char r, unsigned char g, unsigned char b,
                       unsigned char br, unsigned char bg, unsigned char bb)
{
    unsigned int x0 = col * (unsigned int)g_cell_w;
    unsigned int y0 = row * (unsigned int)g_cell_h;
    blend_cell(gfx_work, gfx_pitch, x0, y0, ch, r, g, b, br, bg, bb);
    gfx_flush_box(x0, y0, (unsigned int)g_cell_w, (unsigned int)g_cell_h);
}

static void cursor_hide(void)
{
    unsigned int y;
    if (!g_cursor_shown)
        return;
    for (y = 0; y < g_cursor_h; y++) {
        unsigned int off = (g_cursor_y + y) * gfx_pitch +
                           g_cursor_x * GFX_BYTES;
        memcpy(gfx_work + off, g_cursor_backup + y * g_cursor_w * GFX_BYTES,
               g_cursor_w * GFX_BYTES);
    }
    gfx_flush_box(g_cursor_x, g_cursor_y, g_cursor_w, g_cursor_h);
    g_cursor_shown = 0;
}

static void cursor_show(void)
{
    unsigned int y, sx, sy;
    if (g_cursor_shown || !g_cursor_on || !gfx_ready)
        return;
    g_cursor_x = (cursor % (unsigned int)g_cols) * (unsigned int)g_cell_w + 1;
    g_cursor_y = (cursor / (unsigned int)g_cols) * (unsigned int)g_cell_h +
                 (unsigned int)(g_cell_h - 4);
    if (g_cursor_x + g_cursor_w > gfx_w ||
        g_cursor_y + g_cursor_h > gfx_h)
        return;
    for (y = 0; y < g_cursor_h; y++) {
        unsigned int off = (g_cursor_y + y) * gfx_pitch +
                           g_cursor_x * GFX_BYTES;
        memcpy(g_cursor_backup + y * g_cursor_w * GFX_BYTES, gfx_work + off,
               g_cursor_w * GFX_BYTES);
    }
    for (sy = 0; sy < g_cursor_h; sy++) {
        for (sx = 0; sx < g_cursor_w; sx++) {
            /* Soft rounded ends instead of a hard rectangle */
            if ((sy == 0 || sy == g_cursor_h - 1) && (sx == 0 ||
                sx == g_cursor_w - 1))
                continue;
            gfx_pixel(g_cursor_x + sx, g_cursor_y + sy, 120, 225, 255);
        }
    }
    gfx_flush_box(g_cursor_x, g_cursor_y, g_cursor_w, g_cursor_h);
    g_cursor_shown = 1;
}

static void cursor_refresh(void)
{
    cursor_hide();
    cursor_show();
}

/* Called from the RTC IRQ8 handler to blink the cursor without leaving ghosts */
void output_tick(void)
{
    if (g_busy || !gfx_ready)
        return;
    cursor_hide();
    g_cursor_on = !g_cursor_on;
    cursor_show();
}

static void scroll_one_line(void)
{
    unsigned int last_y = (unsigned int)(g_rows - 1) * (unsigned int)g_cell_h;
    cursor_hide();
    gfx_scroll_up((unsigned int)g_cell_h, (unsigned int)g_cell_h);
    gfx_rect(0, last_y, gfx_w, (unsigned int)g_cell_h, BG_R, BG_G, BG_B);
    gfx_flush_box(0, last_y, gfx_w, (unsigned int)g_cell_h);
    cursor = (unsigned int)((g_rows - 1) * g_cols);
    cursor_refresh();
}

static void newline(void)
{
    unsigned int row = cursor / (unsigned int)g_cols + 1;
    if (row >= (unsigned int)g_rows)
        scroll_one_line();
    else {
        cursor = row * (unsigned int)g_cols;
        cursor_refresh();
    }
}

void printchar(char c)
{
    unsigned char r, g, b;
    ensure_gfx();
    if (!gfx_ready)
        return;
    g_busy++;
    fg_color(&r, &g, &b);
    cursor_hide();

    if (c == '\r') {
        cursor = (cursor / (unsigned int)g_cols) * (unsigned int)g_cols;
        cursor_refresh();
        g_busy--;
        return;
    }
    if (c == '\n') {
        newline();
        g_busy--;
        return;
    }
    if (c == '\b') {
        if (cursor > (unsigned int)g_cols) {
            unsigned int col = (cursor - 1) % (unsigned int)g_cols;
            unsigned int row = (cursor - 1) / (unsigned int)g_cols;
            cursor--;
            gfx_rect(col * (unsigned int)g_cell_w, row * (unsigned int)g_cell_h,
                     (unsigned int)g_cell_w, (unsigned int)g_cell_h,
                     BG_R, BG_G, BG_B);
            gfx_flush_box(col * (unsigned int)g_cell_w,
                          row * (unsigned int)g_cell_h,
                          (unsigned int)g_cell_w, (unsigned int)g_cell_h);
        }
        cursor_refresh();
        g_busy--;
        return;
    }
    if (cursor >= (unsigned int)(g_rows * g_cols))
        scroll_one_line();

    draw_glyph((unsigned char)c, cursor % (unsigned int)g_cols,
               cursor / (unsigned int)g_cols, r, g, b, BG_R, BG_G, BG_B);
    cursor++;
    if (cursor % (unsigned int)g_cols == 0)
        newline();
    else
        cursor_refresh();
    g_busy--;
}

void print(const char *s)
{
    while (*s != '\0') {
        printchar(*s);
        s++;
    }
}

void output_clear(void)
{
    ensure_gfx();
    if (!gfx_ready)
        return;
    g_busy++;
    cursor_hide();
    gfx_rect(0, 0, gfx_w, (unsigned int)g_cell_h, BAR_R, BAR_G, BAR_B);
    gfx_rect(0, (unsigned int)g_cell_h - 1, gfx_w, 1, LINE_R, LINE_G, LINE_B);
    gfx_rect(0, (unsigned int)g_cell_h, gfx_w,
             gfx_h - (unsigned int)g_cell_h, BG_R, BG_G, BG_B);
    gfx_flush_box(0, 0, gfx_w, gfx_h);
    cursor = (unsigned int)g_cols;
    g_status_ready = 0;
    g_status_cells = 0;
    g_status_last[0] = '\0';
    cursor_refresh();
    g_busy--;
}

/* Refresh only the clock cells of the top status row, without ever showing
 * an intermediate cleared frame on the display. */
void output_status(const char *s)
{
    unsigned int i, cells, stride, slen;
    int rebuild = 0;
    if (g_animating)
        return;
    ensure_gfx();
    if (!gfx_ready)
        return;
    slen = s ? (unsigned int)strlen(s) : 0;
    cells = slen + 2;
    if (cells > STATUS_MAX) cells = STATUS_MAX;
    if (cells > (unsigned int)g_cols) cells = (unsigned int)g_cols;
    stride = cells * (unsigned int)g_cell_w * GFX_BYTES;
    g_busy++;

    if (!g_status_ready || (int)cells != g_status_cells)
        rebuild = 1;
    else {
        for (i = 0; i < cells; i++) {
            char want = i < slen ? s[i] : ' ';
            if (g_status_last[i] != want) {
                rebuild = 2;
                break;
            }
        }
    }

    if (rebuild == 1) {
        /* Compose the whole clock strip offscreen, then copy once */
        unsigned int x, y;
        for (y = 0; y < (unsigned int)g_cell_h; y++) {
            unsigned char cr = (y == (unsigned int)(g_cell_h - 1)) ?
                               LINE_R : BAR_R;
            unsigned char cg = (y == (unsigned int)(g_cell_h - 1)) ?
                               LINE_G : BAR_G;
            unsigned char cb = (y == (unsigned int)(g_cell_h - 1)) ?
                               LINE_B : BAR_B;
            unsigned char *row = g_status_cache + y * stride;
            for (x = 0; x < cells * (unsigned int)g_cell_w; x++) {
                row[x * GFX_BYTES] = cb;
                row[x * GFX_BYTES + 1] = cg;
                row[x * GFX_BYTES + 2] = cr;
                row[x * GFX_BYTES + 3] = 0;
            }
        }
        for (i = 0; i < cells; i++)
            blend_cell(g_status_cache, stride, i * (unsigned int)g_cell_w, 0,
                       (unsigned char)(i < slen ? s[i] : ' '),
                       CLK_R, CLK_G, CLK_B, BAR_R, BAR_G, BAR_B);
        for (y = 0; y < (unsigned int)g_cell_h; y++)
            memcpy(gfx_work + y * gfx_pitch, g_status_cache + y * stride,
                   stride);
        gfx_flush_box(0, 0, cells * (unsigned int)g_cell_w,
                      (unsigned int)g_cell_h);
        g_status_cells = (int)cells;
        g_status_ready = 1;
    } else if (rebuild == 2) {
        /* Update only the changed character cells in place */
        for (i = 0; i < cells; i++) {
            char want = i < slen ? s[i] : ' ';
            if (g_status_last[i] == want)
                continue;
            blend_cell(g_status_cache, stride, i * (unsigned int)g_cell_w, 0,
                       (unsigned char)want, CLK_R, CLK_G, CLK_B,
                       BAR_R, BAR_G, BAR_B);
            {
                unsigned int y, x0 = i * (unsigned int)g_cell_w;
                for (y = 0; y < (unsigned int)g_cell_h; y++) {
                    unsigned int off = y * gfx_pitch + x0 * GFX_BYTES;
                    memcpy(gfx_work + off,
                           g_status_cache + y * stride + x0 * GFX_BYTES,
                           (unsigned int)g_cell_w * GFX_BYTES);
                }
                gfx_flush_box(x0, 0, (unsigned int)g_cell_w,
                              (unsigned int)g_cell_h);
            }
            g_status_last[i] = want;
        }
    }
    for (i = 0; i < cells; i++)
        g_status_last[i] = i < slen ? s[i] : ' ';
    g_status_last[cells] = '\0';
    g_busy--;
}

/* Full-screen starfield animation driven by the fixed-point math library */
int output_is_animating(void)
{
    return g_animating;
}

static void restore_status_clock(void)
{
    rtc_time_t t;
    char buf[16];
    if (ssm_call("rtc", RTC_CMD_GET_TIME, &t) != SS_OK)
        return;
    rtc_format_clock(&t, buf);
    output_status(buf);
}

void output_boot_anim(void)
{
    ensure_gfx();
    if (!gfx_ready)
        return;
    /* Claim the display immediately after the mode is set. Baking the deep
     * sky takes a moment, so paint the base color now; no shell background,
     * status bar or cursor can ever flash before the animation begins. */
    g_animating = 1;
    cursor_hide();
    gfx_rect(0, 0, gfx_w, gfx_h, 4, 6, 16);
    gfx_flush_box(0, 0, gfx_w, gfx_h);
    if (settings_get(SETTING_BOOTANIM))
        starfield_play();
    g_animating = 0;
    output_clear();
    restore_status_clock();
}

static int output_dispatch(int cmd, void *arg)
{
    ensure_gfx();
    switch (cmd) {
    case OUTPUT_CMD_PRINT:
        if (!arg)
            return SS_ERR_BAD_ARG;
        print((const char *)arg);
        return SS_OK;
    case OUTPUT_CMD_CLEAR:
        output_clear();
        return SS_OK;
    case OUTPUT_CMD_PUTCHAR:
        printchar((char)(unsigned int)arg);
        return SS_OK;
    case OUTPUT_CMD_STATUS:
        output_status((const char *)arg);
        return SS_OK;
    case OUTPUT_CMD_BOOTANIM:
        output_boot_anim();
        return SS_OK;
    default:
        return SS_ERR_BAD_CMD;
    }
}

const subsystem_t output_subsystem = { "output", output_dispatch };
