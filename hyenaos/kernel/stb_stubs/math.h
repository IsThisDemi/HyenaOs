#pragma once
/* Minimal math.h stub for stb_image in a freestanding kernel.
 * stb_image uses ldexp() and pow() for JPEG Huffman decoding.
 * Use GCC builtins — these emit x87 instructions (no SSE needed). */

static inline double ldexp(double x, int exp) {
    return __builtin_ldexp(x, exp);
}
static inline double pow(double base, double exponent) {
    return __builtin_pow(base, exponent);
}
static inline double floor(double x) {
    return __builtin_floor(x);
}
static inline double ceil(double x) {
    return __builtin_ceil(x);
}
static inline double fabs(double x) {
    return __builtin_fabs(x);
}
/* stb_truetype: sqrt/fmod usati dal rasterizzatore; cos/acos solo dal path SDF
 * (che non usiamo) ma devono linkare → niente libcall (kernel freestanding). */
static inline double sqrt(double x) {
    return __builtin_sqrt(x);                 /* fsqrt x87, nessuna libcall */
}
static inline double fmod(double x, double y) {
    if (y == 0.0) return 0.0;
    double q = x / y;
    long long n = (long long)q;               /* tronca verso zero */
    return x - (double)n * y;
}
static inline double cos(double x) {
    const double TWOPI = 6.283185307179586;
    x = x - TWOPI * __builtin_floor(x / TWOPI + 0.5);   /* riduci a [-pi,pi] */
    double x2 = x * x, term = 1.0, sum = 1.0;
    for (int n = 1; n < 10; n++) { term *= -x2 / (double)((2*n-1)*(2*n)); sum += term; }
    return sum;
}
static inline double acos(double x) {
    if (x >  1.0) x =  1.0;
    if (x < -1.0) x = -1.0;
    int neg = x < 0.0; double ax = neg ? -x : x;
    double r = __builtin_sqrt(1.0 - ax) * (1.5707963 - 0.2146018 * ax);
    return neg ? 3.14159265 - r : r;
}
