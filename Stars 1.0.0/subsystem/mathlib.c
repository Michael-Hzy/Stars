/* mathlib.c -- hand-written fixed-point math library (freestanding, no libm)
 * Trigonometry uses polynomial approximation; noise uses integer hash with
 * bilinear interpolation; fractal noise sums 3 octaves.
 * All values are Q16.16 fixed-point to avoid floating point and libgcc. */
#include "mathlib.h"

/* 64-bit intermediate product: a*b shifted right by 16 gives Q16.16 */
fixed fx_mul(fixed a, fixed b) {
    long long p = (long long)a * (long long)b;
    return (fixed)(p >> 16);
}

fixed fx_abs(fixed x) { return x < 0 ? -x : x; }

fixed fx_clamp(fixed x, fixed lo, fixed hi) {
    if (x < lo) return lo;
    if (x > hi) return hi;
    return x;
}

/* Smoothstep on [0,1]: clamp x, then 3x^2 - 2x^3 */
fixed fx_smooth01(fixed x) {
    x = fx_clamp(x, 0, FX_ONE);
    fixed x2 = fx_mul(x, x);
    fixed x3 = fx_mul(x2, x);
    return fx_mul(3 * x2 - 2 * x3, FX_ONE);  /* already Q16; scale by ONE is identity */
}

/* General smoothstep: map x from [e0,e1] to 0..1, then cubic smooth.
 * Degenerates to a step when e0==e1. Also works for reversed e0>e1. */
fixed fx_smoothstep(fixed e0, fixed e1, fixed x) {
    fixed d, num, t;
    if (e0 == e1) return x < e0 ? 0 : FX_ONE;
    /* Reversed range: flip the result so only e1>e0 needs handling below */
    if (e1 < e0) return FX_ONE - fx_smoothstep(e1, e0, x);
    /* Saturate outside the interval to avoid large values in interpolation */
    if (x <= e0) return 0;
    if (x >= e1) return FX_ONE;
    d   = e1 - e0;          /* > 0, coordinate scale below 2^18 */
    num = x - e0;           /* 0 < num < d */
    /* t = num/d in (0,1). (num<<16)/d would overflow signed 32-bit int
       when num reaches 2^17 (root cause of hard color bands at flame edges).
       Use a Q8 intermediate: (num*256)/d gives 0..255, then << 8 restores Q16.
       num*256 < 2^31 and the division stays 32-bit, so no __divdi3 from libgcc. */
    t = (fixed)(((num * 256) / d) << 8);
    if (t < 0) t = 0;
    if (t > FX_ONE) t = FX_ONE;
    return fx_smooth01(t);
}

/* sin(x): fold x into [-pi/2, pi/2], then 5th-degree polynomial.
 * Coefficients minimize error on [-pi/2, pi/2] to below 0.5%. */
fixed fx_sin(fixed x) {
    /* Reduce to [-pi, pi] */
    int turn = x / FX_2PI;
    x -= turn * FX_2PI;
    if (x > FX_PI)  x -= FX_2PI;
    if (x < -FX_PI) x += FX_2PI;

    int neg = 0;
    if (x < 0) { x = -x; neg = 1; }   /* sin is odd, take positive first */

    /* Fold to [0, pi/2]: sin(pi-x) = sin(x) */
    if (x > FX_HPI) x = FX_PI - x;

    /* sin(x) ~= x + c3*x^3 + c5*x^5 + c7*x^7, x in [0, pi/2]
       Horner form: x * (1 + x^2 * (c3 + x^2 * (c5 + x^2*c7))) */
    fixed x2  = fx_mul(x, x);
    fixed c3  = F2F(-0.166666667);
    fixed c5  = F2F( 0.008333333);
    fixed c7  = F2F(-0.000198413);
    fixed poly = c7;
    poly = fx_mul(x2, poly) + c5;
    poly = fx_mul(x2, poly) + c3;
    fixed r = fx_mul(x, FX_ONE + fx_mul(x2, poly));
    return neg ? -r : r;
}

fixed fx_cos(fixed x) { return fx_sin(x + FX_HPI); }

/* Integer hash -> [0, 0xFFFF] */
static uint32_t hash2(int x, int y) {
    uint32_t h = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return (h ^ (h >> 16)) & 0xFFFFu;
}

/* Value noise: lattice hash + smoothstep bilinear interpolation, 0..FX_ONE */
fixed fx_noise(fixed x, fixed y) {
    int xi = x >> 16, yi = y >> 16;
    fixed xf = x & 0xFFFF, yf = y & 0xFFFF;

    fixed u = fx_smooth01(xf);
    fixed v = fx_smooth01(yf);

    fixed a = (fixed)hash2(xi,     yi);
    fixed b = (fixed)hash2(xi + 1, yi);
    fixed c = (fixed)hash2(xi,     yi + 1);
    fixed d = (fixed)hash2(xi + 1, yi + 1);

    /* hash returns [0,65535], used directly as Q16 fraction in [0,1) */
    fixed top    = a + fx_mul(b - a, u);
    fixed bottom = c + fx_mul(d - c, u);
    fixed res    = top + fx_mul(bottom - top, v);
    return res;   /* already in 0..FX_ONE as Q16 */
}

/* 3-octave fractal noise: double frequency, halve amplitude, normalize to 0..FX_ONE */
fixed fx_fbm(fixed x, fixed y) {
    fixed sum = 0, amp = FX_HALF, norm = 0;
    for (int i = 0; i < 3; i++) {
        sum  += fx_mul(fx_noise(x, y), amp);
        norm += amp;
        x = x * 2;
        y = y * 2;
        amp >>= 1;
    }
    /* norm = 0.5+0.25+0.125 = 0.875, 1/0.875 = 1.142857 = 74901 in Q16
       Use a constant to avoid 32-bit overflow in FX_ONE*65536 */
    return fx_mul(sum, (fixed)74901);  /* sum / norm */
}
