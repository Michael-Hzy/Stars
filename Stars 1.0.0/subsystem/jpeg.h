#ifndef STARS_JPEG_H
#define STARS_JPEG_H

/* Decode an 8-bit baseline JFIF image into an RGB24 buffer.
 * Returns 0 on success, -1 on unsupported or malformed data. */
int jpeg_decode_rgb(const unsigned char *data, unsigned int size,
                    unsigned char *rgb, int *out_w, int *out_h);

#endif
