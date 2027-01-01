/* Linear framebuffer driver with three display backends:
 *   1. Bochs VBE DISPI (QEMU / Bochs)
 *   2. VMware SVGA II native (SVGA_REG_* + framebuffer traces)
 *   3. Real-mode VBE 2.0 LFB configured by stage2.asm
 * All three expose the same 32bpp BGRX linear framebuffer. */
#include "subsystem/gfx.h"
#include "subsystem/string.h"
#include "subsystem/mm.h"

#define GFX_INFO_ADDR 0x6000
#define GFX_MAGIC     0x47465831
#define EXTMEM_ADDR   0x6020
#define VBE_INDEX_PORT 0x01CE
#define VBE_DATA_PORT  0x01CF
/* Scratch background buffer starts right after BSS (which lives above 1 MiB). */
extern unsigned char __bss_end[];

unsigned int gfx_w = 0;
unsigned int gfx_h = 0;
unsigned int gfx_pitch = 0;
unsigned char *gfx_fb = 0;
unsigned char *gfx_bg = 0;
unsigned char *gfx_work = 0;

static const unsigned short g_modes[][2] = {
    {7680, 4320}, {5120, 2880}, {4096, 2304}, {3840, 2160},
    {3200, 1800}, {2560, 1600}, {2560, 1440}, {2048, 1536},
    {1920, 1440}, {1920, 1080}, {1600, 1200}, {1440, 900},
    {1280, 1024}, {1280,  720}, {1080,  720}, {1024,  768},
    { 800,  600}, { 640,  480}
};
#define MODE_COUNT (sizeof(g_modes) / sizeof(g_modes[0]))

typedef struct {
    unsigned int w, h, pitch, fb, vram;
} gfx_candidate_t;

static inline unsigned char inb(unsigned short port)
{
    unsigned char v;
    __asm__ volatile ("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static inline unsigned short inw(unsigned short port)
{
    unsigned short v;
    __asm__ volatile ("inw %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static inline unsigned int inl(unsigned short port)
{
    unsigned int v;
    __asm__ volatile ("inl %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static inline void outb(unsigned short port, unsigned char val)
{
    __asm__ volatile ("outb %0, %1" : : "a"(val), "Nd"(port));
}

static inline void outw(unsigned short port, unsigned short val)
{
    __asm__ volatile ("outw %0, %1" : : "a"(val), "Nd"(port));
}

static inline void outl(unsigned short port, unsigned int val)
{
    __asm__ volatile ("outl %0, %1" : : "a"(val), "Nd"(port));
}

static void dispi_set(unsigned short idx, unsigned short val)
{
    outw(VBE_INDEX_PORT, idx);
    outw(VBE_DATA_PORT, val);
}

static unsigned short dispi_get(unsigned short idx)
{
    outw(VBE_INDEX_PORT, idx);
    return inw(VBE_DATA_PORT);
}

static unsigned int pci_conf_read(unsigned int addr)
{
    outl(0xCF8, addr);
    return inl(0xCFC);
}

static void pci_conf_write(unsigned int addr, unsigned int val)
{
    outl(0xCF8, addr);
    outl(0xCFC, val);
}

static void write_phys32(unsigned int addr, unsigned int val)
{
    __asm__ volatile ("movl %1, (%0)" : : "r"(addr), "r"(val) : "memory");
}

static unsigned int read_phys32(unsigned int addr)
{
    unsigned int val;
    __asm__ volatile ("movl (%1), %0" : "=r"(val) : "r"(addr) : "memory");
    return val;
}

/* A framebuffer near 4 GiB wraps the 32-bit address space; skip those modes. */
static int bar_fits_frame(unsigned int bar, unsigned int need)
{
    return bar <= 0xFFFFFFFFu && need <= (0xFFFFFFFFu - bar);
}

/* Exponential scanline fill using word/dword copies: fast on every 32-bit
 * CPU without depending on SSE2 or XMM register state. */
static void fill_rgb_row(unsigned char *dst, unsigned int pixels,
                         unsigned char r, unsigned char g, unsigned char b)
{
    unsigned int total = pixels * GFX_BYTES, filled, copy;
    if (total == 0)
        return;
    dst[0] = b; dst[1] = g; dst[2] = r; dst[3] = 0;
    filled = GFX_BYTES;
    while (filled < total) {
        copy = filled;
        if (copy > total - filled)
            copy = total - filled;
        memcpy(dst + filled, dst, copy);
        filled += copy;
    }
}

/* Find a display controller's linear framebuffer BAR and size it.
 * QEMU/Bochs uses BAR0, VMware SVGA uses BAR1 and virtio-vga uses BAR2. */
static int pci_vga_probe(unsigned int *bar_out, unsigned int *size_out,
                         unsigned int *vendor_out, unsigned int *dev_out)
{
    unsigned int dev, base, id, bar, orig, mask;
    for (dev = 0; dev < 32; dev++) {
        base = 0x80000000u | (dev << 11);
        id = pci_conf_read(base);
        if ((id & 0xFFFF) == 0xFFFF || (id >> 16) == 0xFFFF)
            continue;
        /* Class code occupies bits 31:8 of config dword 2; >>16 yields
         * 0x0300 for a display controller (base class 0x03). */
        if ((pci_conf_read(base + 8) >> 16) != 0x0300)
            continue;
        switch (id & 0xFFFF) {
        case 0x1234: bar = base + 0x10; break;  /* Bochs / QEMU stdvga */
        case 0x15AD: bar = base + 0x14; break;  /* VMware SVGA */
        case 0x1AF4: bar = base + 0x18; break;  /* virtio-vga */
        default: continue;
        }
        orig = pci_conf_read(bar) & 0xFFFFFFF0u;
        if (orig == 0)
            continue;
        pci_conf_write(bar, 0xFFFFFFF0u);
        mask = pci_conf_read(bar) & 0xFFFFFFF0u;
        pci_conf_write(bar, orig);
        if (mask == 0 || mask == 0xFFFFFFF0u)
            continue;
        *bar_out = orig;
        *size_out = (~mask) + 1;
        *vendor_out = id & 0xFFFF;
        *dev_out = base;
        return 0;
    }
    return -1;
}

static int dispi_try_mode(unsigned int w, unsigned int h)
{
    unsigned int i;
    dispi_set(0x04, 0x0000);
    dispi_set(0x01, (unsigned short)w);
    dispi_set(0x02, (unsigned short)h);
    dispi_set(0x03, 32);
    dispi_set(0x06, (unsigned short)w);
    dispi_set(0x07, (unsigned short)h);
    dispi_set(0x08, 0);
    dispi_set(0x09, 0);
    dispi_set(0x04, 0x0041);
    for (i = 0; i < 64; i++)
        outb(0x80, 0);
    return dispi_get(0x01) == w && dispi_get(0x02) == h &&
           dispi_get(0x03) == 32;
}

/* Backend 1: Bochs VBE DISPI I/O ports (QEMU -vga std, Bochs) */
static int gfx_try_dispi(gfx_candidate_t *out)
{
    unsigned short dispi_id;
    unsigned int fb = 0, bar_size = 0, vendor = 0, pci_dev = 0;
    unsigned int i, w, h, need, vram;

    dispi_id = dispi_get(0);
    if (dispi_id < 0xB0C0 || dispi_id > 0xB0C5)
        return -1;
    if (pci_vga_probe(&fb, &bar_size, &vendor, &pci_dev) != 0)
        return -1;
    if (vendor != 0x1234)
        return -1;
    vram = (unsigned int)dispi_get(0x0A) * 65536u;
    if (vram == 0 || vram > bar_size)
        vram = bar_size;

    for (i = 0; i < MODE_COUNT; i++) {
        w = g_modes[i][0]; h = g_modes[i][1];
        need = w * h * GFX_BYTES;
        if (need > vram || !bar_fits_frame(fb, need))
            continue;
        if (!dispi_try_mode(w, h))
            continue;
        out->w = w; out->h = h; out->pitch = w * GFX_BYTES;
        out->fb = fb; out->vram = vram;
        return 0;
    }
    return -1;
}

/* VMware SVGA II register indices (svga_reg.h) */
#define SVGA_REG_ID              0
#define SVGA_REG_ENABLE          1
#define SVGA_REG_WIDTH           2
#define SVGA_REG_HEIGHT          3
#define SVGA_REG_MAX_WIDTH       4
#define SVGA_REG_MAX_HEIGHT      5
#define SVGA_REG_BITS_PER_PIXEL  7
#define SVGA_REG_FB_OFFSET      14
#define SVGA_REG_VRAM_SIZE      15
#define SVGA_REG_FB_SIZE        16
#define SVGA_REG_CONFIG_DONE    20
#define SVGA_REG_TRACES         45
#define SVGA_ID_2               0x90000002u
#define SVGA_ID_1               0x90000001u
#define SVGA_ID_0               0x90000000u

static unsigned short g_svga_idx = 0;
static unsigned short g_svga_val = 0;

static void svga_write(unsigned int idx, unsigned int val)
{
    outl(g_svga_idx, idx);
    outl(g_svga_val, val);
}

static unsigned int svga_read(unsigned int idx)
{
    outl(g_svga_idx, idx);
    return inl(g_svga_val);
}

/* Backend 2: VMware SVGA II native mode, no FIFO needed. With CONFIG_DONE=0
 * the device enables automatic framebuffer traces: every CPU write to the
 * guest framebuffer is picked up and displayed without FIFO commands. */
static int gfx_try_vmware(gfx_candidate_t *out)
{
    unsigned int dev, base, id, io_bar, fb_bar, cmd, ver, i;
    unsigned int max_w, max_h, fb_off, vram, fb_size;

    for (dev = 0; dev < 32; dev++) {
        base = 0x80000000u | (dev << 11);
        id = pci_conf_read(base);
        if ((id & 0xFFFF) != 0x15AD)
            continue;
        if ((id >> 16) != 0x0405 && (id >> 16) != 0x0710)
            continue;
        if ((pci_conf_read(base + 8) >> 16) != 0x0300)
            continue;
        io_bar = pci_conf_read(base + 0x10);
        fb_bar = pci_conf_read(base + 0x14) & 0xFFFFFFF0u;
        if ((io_bar & 1) == 0 || fb_bar == 0)
            continue;
        g_svga_idx = (unsigned short)(io_bar & 0xFFFCu);
        g_svga_val = (unsigned short)((io_bar & 0xFFFCu) + 1);

        cmd = pci_conf_read(base + 4);
        pci_conf_write(base + 4, cmd | 0x7);

        ver = SVGA_ID_2;
        svga_write(SVGA_REG_ID, ver);
        if (svga_read(SVGA_REG_ID) != ver) {
            ver = SVGA_ID_1;
            svga_write(SVGA_REG_ID, ver);
            if (svga_read(SVGA_REG_ID) != ver) {
                ver = SVGA_ID_0;
                svga_write(SVGA_REG_ID, ver);
                if (svga_read(SVGA_REG_ID) != ver)
                    return -1;
            }
        }

        max_w = svga_read(SVGA_REG_MAX_WIDTH);
        max_h = svga_read(SVGA_REG_MAX_HEIGHT);
        vram  = svga_read(SVGA_REG_VRAM_SIZE);
        fb_size = svga_read(SVGA_REG_FB_SIZE);
        fb_off  = svga_read(SVGA_REG_FB_OFFSET);
        if (max_w < 640 || max_h < 480)
            return -1;
        if (fb_size == 0 || fb_size > vram)
            fb_size = vram;
        if (fb_size == 0)
            fb_size = 0x01000000u;

        for (i = 0; i < MODE_COUNT; i++) {
            unsigned int w = g_modes[i][0], h = g_modes[i][1];
            unsigned int need = w * h * GFX_BYTES;
            if (w > max_w || h > max_h || need > fb_size)
                continue;
            if (!bar_fits_frame(fb_bar + fb_off, need))
                continue;
            /* With the FIFO disabled (CONFIG_DONE=0) the SVGA device enables
             * framebuffer traces automatically: CPU writes to the GFB act as
             * if an SVGA_CMD_UPDATE had been issued. */
            svga_write(SVGA_REG_CONFIG_DONE, 0);
            svga_write(SVGA_REG_BITS_PER_PIXEL, 32);
            svga_write(SVGA_REG_WIDTH, w);
            svga_write(SVGA_REG_HEIGHT, h);
            svga_write(SVGA_REG_ENABLE, 1);
            svga_write(SVGA_REG_TRACES, 1);
            if (svga_read(SVGA_REG_WIDTH) != w ||
                svga_read(SVGA_REG_HEIGHT) != h ||
                svga_read(SVGA_REG_BITS_PER_PIXEL) != 32)
                continue;
            fb_off = svga_read(SVGA_REG_FB_OFFSET);
            if (!bar_fits_frame(fb_bar + fb_off, need))
                continue;
            out->w = w; out->h = h; out->pitch = w * GFX_BYTES;
            out->fb = fb_bar + fb_off;
            out->vram = fb_size;
            return 0;
        }
        return -1;
    }
    return -1;
}

/* VMware SVGA can leave CONFIG_DONE=1 after the VBE BIOS sets a mode, so
 * direct CPU writes to the linear framebuffer never reach the host display.
 * Clearing CONFIG_DONE and enabling TRACES makes every framebuffer write
 * automatically visible without changing the BIOS-selected geometry. */
static void svga_enable_traces(void)
{
    unsigned int dev, base, id, io_bar;
    for (dev = 0; dev < 32; dev++) {
        base = 0x80000000u | (dev << 11);
        id = pci_conf_read(base);
        if ((id & 0xFFFF) != 0x15AD)
            continue;
        if ((pci_conf_read(base + 8) >> 16) != 0x0300)
            continue;
        io_bar = pci_conf_read(base + 0x10);
        if ((io_bar & 1) == 0)
            continue;
        g_svga_idx = (unsigned short)(io_bar & 0xFFFCu);
        g_svga_val = (unsigned short)((io_bar & 0xFFFCu) + 1);
        svga_write(SVGA_REG_CONFIG_DONE, 0);
        svga_write(SVGA_REG_ENABLE, 1);
        svga_write(SVGA_REG_TRACES, 1);
        return;
    }
}

/* Backend 3: use the VBE 2.0 LFB mode already selected by stage2.asm */
static int gfx_try_vbe(gfx_candidate_t *out)
{
    unsigned int magic = read_phys32(GFX_INFO_ADDR + 0);
    if (magic != GFX_MAGIC)
        return -1;
    out->w = read_phys32(GFX_INFO_ADDR + 4);
    out->h = read_phys32(GFX_INFO_ADDR + 8);
    out->pitch = read_phys32(GFX_INFO_ADDR + 16);
    if (read_phys32(GFX_INFO_ADDR + 12) != 32)
        return -1;
    if (out->pitch < out->w * GFX_BYTES || out->pitch > 65535u)
        return -1;
    out->fb = read_phys32(GFX_INFO_ADDR + 20);
    out->vram = out->w * out->h * GFX_BYTES;
    if (out->w < 640 || out->h < 480 || out->fb == 0)
        return -1;
    return 0;
}

#define E820_COUNT_ADDR 0x7000
#define E820_DATA_ADDR  0x7004

/* Compute the absolute top of usable RAM from the real-mode E820 map.
 * Parsing in C avoids 16-bit mode 32-bit immediate/address pitfalls and
 * works identically across Legacy USB, VMware, QEMU and physical BIOSes. */
static unsigned int e820_ram_top(void)
{
    unsigned int count = read_phys32(E820_COUNT_ADDR);
    unsigned int i, top = 0;
    if (count == 0 || count > 32)
        return 0;
    for (i = 0; i < count; i++) {
        unsigned int base = E820_DATA_ADDR + i * 20;
        unsigned int end;
        if (read_phys32(base + 16) != 1)      /* Type 1 = usable RAM */
            continue;
        if (read_phys32(base + 4) != 0)       /* BaseAddr >= 4 GiB */
            continue;
        if (read_phys32(base + 12) != 0)      /* Length >= 4 GiB */
            continue;
        end = read_phys32(base) + read_phys32(base + 8);
        if (end > top)
            top = end;
    }
    return top;
}

static int commit_mode(const gfx_candidate_t *c)
{
    unsigned int pitch = c->pitch ? c->pitch : c->w * GFX_BYTES;
    unsigned int need = c->h * pitch;
    unsigned int pages = (need + 4095u) >> 12;
    unsigned int ram_top = e820_ram_top();
    unsigned char *bg, *work;

    if (ram_top == 0)
        ram_top = read_phys32(EXTMEM_ADDR);
    if (ram_top < 0x01000000u)
        ram_top = 0x01000000u;
    if (ram_top > 0xFFF00000u)
        ram_top = 0x3F000000u;

    /* Allocate both software surfaces from the E820 page allocator instead of
     * carving them past BSS by hand. The allocator never returns BIOS, kernel,
     * stack or PCI framebuffer pages. */
    bg = (unsigned char *)mm_alloc_pages(pages);
    if (!bg || (unsigned int)bg + need > ram_top) {
        if (bg)
            mm_free_pages(bg, pages);
        return -1;
    }
    work = (unsigned char *)mm_alloc_pages(pages);
    if (!work || (unsigned int)work + need > ram_top) {
        if (work)
            mm_free_pages(work, pages);
        work = bg;
    }
    /* Never let the software surfaces overlap the hardware framebuffer. */
    if ((unsigned int)c->fb < (unsigned int)bg + need &&
        (unsigned int)c->fb + c->vram > (unsigned int)bg) {
        mm_free_pages(bg, pages);
        if (work != bg)
            mm_free_pages(work, pages);
        return -1;
    }
    if (work != bg &&
        (unsigned int)c->fb < (unsigned int)work + need &&
        (unsigned int)c->fb + c->vram > (unsigned int)work) {
        mm_free_pages(bg, pages);
        mm_free_pages(work, pages);
        return -1;
    }

    gfx_w = c->w;
    gfx_h = c->h;
    gfx_pitch = pitch;
    gfx_fb = (unsigned char *)c->fb;
    gfx_bg = bg;
    gfx_work = work;

    write_phys32(GFX_INFO_ADDR + 0, GFX_MAGIC);
    write_phys32(GFX_INFO_ADDR + 4, c->w);
    write_phys32(GFX_INFO_ADDR + 8, c->h);
    write_phys32(GFX_INFO_ADDR + 12, 32);
    write_phys32(GFX_INFO_ADDR + 16, pitch);
    write_phys32(GFX_INFO_ADDR + 20, c->fb);
    write_phys32(GFX_INFO_ADDR + 24, (unsigned int)bg);
    return 0;
}

int gfx_init(void)
{
    gfx_candidate_t c;
    if (gfx_w != 0)
        return 0;
    /* DISPI sets its own mode; VBE uses the real-mode BIOS mode already
     * selected by stage2.asm, so the host display surface is guaranteed to
     * match the framebuffer geometry. Native SVGA registers come last:
     * some SVGA hosts only resize their display surface via FIFO commands. */
    if (gfx_try_dispi(&c) == 0 && commit_mode(&c) == 0)
        return 0;
    if (gfx_try_vbe(&c) == 0 && commit_mode(&c) == 0) {
        svga_enable_traces();
        return 0;
    }
    if (gfx_try_vmware(&c) == 0 && commit_mode(&c) == 0)
        return 0;
    return -1;
}

/* All normal drawing happens in gfx_work (normal RAM). Completed regions are
 * published to gfx_fb with gfx_flush_box so the display never sees a partially
 * composed frame or stale data read back from the LFB. */
void gfx_pixel(unsigned int x, unsigned int y,
               unsigned char r, unsigned char g, unsigned char b)
{
    unsigned int off = y * gfx_pitch + x * GFX_BYTES;
    gfx_work[off] = b;
    gfx_work[off + 1] = g;
    gfx_work[off + 2] = r;
    gfx_work[off + 3] = 0;
}

void gfx_bg_pixel(unsigned int x, unsigned int y,
                  unsigned char r, unsigned char g, unsigned char b)
{
    unsigned int off = y * gfx_pitch + x * GFX_BYTES;
    gfx_bg[off] = b;
    gfx_bg[off + 1] = g;
    gfx_bg[off + 2] = r;
    gfx_bg[off + 3] = 0;
}

void gfx_rect(unsigned int x, unsigned int y, unsigned int w, unsigned int h,
              unsigned char r, unsigned char g, unsigned char b)
{
    unsigned int row, n;
    if (x >= gfx_w || y >= gfx_h)
        return;
    n = w;
    if (x + n > gfx_w)
        n = gfx_w - x;
    for (row = 0; row < h && y + row < gfx_h; row++)
        fill_rgb_row(gfx_work + (y + row) * gfx_pitch + x * GFX_BYTES, n,
                     r, g, b);
}

void gfx_bg_rect(unsigned int x, unsigned int y, unsigned int w, unsigned int h,
                 unsigned char r, unsigned char g, unsigned char b)
{
    unsigned int row, n;
    if (x >= gfx_w || y >= gfx_h)
        return;
    n = w;
    if (x + n > gfx_w)
        n = gfx_w - x;
    for (row = 0; row < h && y + row < gfx_h; row++)
        fill_rgb_row(gfx_bg + (y + row) * gfx_pitch + x * GFX_BYTES, n, r, g, b);
}

void gfx_alpha_pixel(unsigned int x, unsigned int y,
                     unsigned char r, unsigned char g, unsigned char b,
                     unsigned char alpha)
{
    unsigned int off;
    int a = alpha, inv = 255 - alpha;
    if (x >= gfx_w || y >= gfx_h)
        return;
    off = y * gfx_pitch + x * GFX_BYTES;
    gfx_work[off]     = (unsigned char)((gfx_work[off] * inv + b * a + 128) >> 8);
    gfx_work[off + 1] = (unsigned char)((gfx_work[off + 1] * inv + g * a + 128) >> 8);
    gfx_work[off + 2] = (unsigned char)((gfx_work[off + 2] * inv + r * a + 128) >> 8);
}

static void copy_rect(unsigned char *dst, const unsigned char *src,
                      unsigned int x, unsigned int y,
                      unsigned int w, unsigned int h)
{
    unsigned int row, n;
    if (x >= gfx_w || y >= gfx_h || w == 0 || h == 0)
        return;
    n = w;
    if (x + n > gfx_w)
        n = gfx_w - x;
    for (row = 0; row < h && y + row < gfx_h; row++) {
        unsigned int off = (y + row) * gfx_pitch + x * GFX_BYTES;
        memcpy(dst + off, src + off, n * GFX_BYTES);
    }
}

void gfx_present_bg(void)
{
    unsigned int bytes = gfx_h * gfx_pitch;
    /* gfx_work holds the last fully composed frame. Animation is rendered
     * there first, then only the completed dirty spans are committed to the
     * display, so the framebuffer never shows a half-erased meteor. */
    if (gfx_work != gfx_bg)
        memcpy(gfx_work, gfx_bg, bytes);
    memcpy(gfx_fb, gfx_bg, bytes);
}

void gfx_copy_from_bg(unsigned int x, unsigned int y,
                      unsigned int w, unsigned int h)
{
    copy_rect(gfx_fb, gfx_bg, x, y, w, h);
}

void gfx_restore_work(unsigned int x, unsigned int y,
                      unsigned int w, unsigned int h)
{
    copy_rect(gfx_work, gfx_bg, x, y, w, h);
}

void gfx_flush_box(unsigned int x, unsigned int y,
                   unsigned int w, unsigned int h)
{
    copy_rect(gfx_fb, gfx_work, x, y, w, h);
}

void gfx_scroll_up(unsigned int start_y, unsigned int lines)
{
    unsigned int y, bytes = lines * gfx_pitch;
    unsigned int start = start_y * gfx_pitch;
    unsigned int total = gfx_h * gfx_pitch;
    if (start_y >= gfx_h || bytes == 0)
        return;
    if (start + bytes > total)
        bytes = total - start;
    /* Scroll entirely in normal RAM; reading the LFB back as a memcpy source
     * returns stale or undefined bytes on physical VBE cards and is the direct
     * cause of the snow and tearing seen after a warm reboot. */
    for (y = start; y + bytes < total; y += bytes)
        memcpy(gfx_work + y, gfx_work + y + bytes, bytes);
    copy_rect(gfx_fb, gfx_work, 0, start_y, gfx_w, gfx_h - start_y);
}
