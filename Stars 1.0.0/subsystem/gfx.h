#ifndef STARS_GFX_H
#define STARS_GFX_H

/* All surfaces (framebuffer, background, work) use 32bpp BGRX */
#define GFX_BYTES 4

/* gfx_info filled by real-mode stage2 at physical 0x6000 */
typedef struct {
    unsigned int magic;        /* 0x47465831 = "GFX1" */
    unsigned int width;
    unsigned int height;
    unsigned int bpp;
    unsigned int pitch;        /* width * 4 for 32bpp */
    unsigned int fb_base;      /* linear framebuffer physical address */
    unsigned int scratch_base; /* reserved */
} gfx_info_t;

extern unsigned int gfx_w;
extern unsigned int gfx_h;
extern unsigned int gfx_pitch;
extern unsigned char *gfx_fb;
extern unsigned char *gfx_bg;
extern unsigned char *gfx_work;

int  gfx_init(void);
void gfx_pixel(unsigned int x, unsigned int y,
               unsigned char r, unsigned char g, unsigned char b);
void gfx_bg_pixel(unsigned int x, unsigned int y,
                  unsigned char r, unsigned char g, unsigned char b);
void gfx_rect(unsigned int x, unsigned int y, unsigned int w, unsigned int h,
              unsigned char r, unsigned char g, unsigned char b);
void gfx_bg_rect(unsigned int x, unsigned int y, unsigned int w, unsigned int h,
                 unsigned char r, unsigned char g, unsigned char b);
void gfx_alpha_pixel(unsigned int x, unsigned int y,
                     unsigned char r, unsigned char g, unsigned char b,
                     unsigned char alpha);
void gfx_present_bg(void);
void gfx_copy_from_bg(unsigned int x, unsigned int y,
                      unsigned int w, unsigned int h);
void gfx_restore_work(unsigned int x, unsigned int y,
                      unsigned int w, unsigned int h);
void gfx_flush_box(unsigned int x, unsigned int y,
                   unsigned int w, unsigned int h);
void gfx_scroll_up(unsigned int start_y, unsigned int lines);

#endif
