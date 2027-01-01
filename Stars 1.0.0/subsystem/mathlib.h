#ifndef STARS_MATHLIB_H
#define STARS_MATHLIB_H
#include <stdint.h>

/* Q16.16 fixed-point: 16 bits integer, 16 bits fractional.
 * Hand-written, no libm (freestanding kernels cannot link libm). */
typedef int32_t fixed;

#define FX_ONE  ((fixed)0x00010000)   /* 1.0 */
#define FX_HALF ((fixed)0x00008000)   /* 0.5 */
#define FX_PI   ((fixed)205887)       /* 3.14159265 */
#define FX_2PI  ((fixed)411775)       /* 6.28318531 */
#define FX_HPI  ((fixed)102944)       /* 1.57079633 */
#define F2F(v)  ((fixed)((int)((v) * 65536.0 + 0.5)))  /* float constant -> fixed (compile-time only) */

fixed fx_mul(fixed a, fixed b);
fixed fx_sin(fixed x);              /* x: radians Q16.16, returns Q16.16 */
fixed fx_cos(fixed x);
fixed fx_abs(fixed x);
fixed fx_clamp(fixed x, fixed lo, fixed hi);
fixed fx_smooth01(fixed x);         /* cubic smoothstep on 0..1 */
fixed fx_smoothstep(fixed e0, fixed e1, fixed x);  /* general smoothstep */
fixed fx_noise(fixed x, fixed y);   /* value noise, returns 0..FX_ONE */
fixed fx_fbm(fixed x, fixed y);     /* 3-octave fractal noise, 0..FX_ONE */

#endif
