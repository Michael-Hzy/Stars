/* Pure C vector stroke font (ASCII 32..126).
 * Stroke coordinates come from the public-domain Hershey Roman Simplex
 * (futural) glyph set, decoded into compact signed-byte polylines.
 * The Hershey Fonts were originally created by Dr. A. V. Hershey at the
 * U. S. National Bureau of Standards. */
#ifndef STARS_FONT_VEC_H
#define STARS_FONT_VEC_H

#define FONT_FIRST 32
#define FONT_LAST  126
#define FONT_COUNT 95

/* Cache geometry; actual cell size is chosen at runtime from the mode. */
#define FONT_CACHE_W 64
#define FONT_CACHE_H 96
#define FONT_PEN_UP  -128

typedef struct {
    unsigned short off;
    signed char    left;
    signed char    right;
    unsigned char  pairs;
} vec_glyph_t;

extern const vec_glyph_t g_vec_glyphs[FONT_COUNT];
extern const signed char g_vec_strokes[2374];

void font_vec_init(int cell_w, int cell_h);
const unsigned char *font_vec_glyph(unsigned char ch);

#endif
