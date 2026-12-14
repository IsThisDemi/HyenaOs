#pragma once
/* math.h for nanosvg in the kernel: float accuracy is plenty for icons. */
#define M_PI 3.14159265358979323846
#define isnan(x) __builtin_isnan(x)
static inline float  fabsf(float x)  { return __builtin_fabsf(x); }
static inline double fabs(double x)  { return __builtin_fabs(x); }
static inline float  sqrtf(float x)  { return __builtin_sqrtf(x); }
static inline double sqrt(double x)  { return __builtin_sqrt(x); }
static inline float  floorf(float x) { return __builtin_floorf(x); }   /* frintm */
static inline float  ceilf(float x)  { return __builtin_ceilf(x); }    /* frintp */
static inline float  roundf(float x) { return __builtin_roundf(x); }   /* frinta */
static inline float  fmodf(float x, float y) { if (y == 0) return 0; float q = __builtin_truncf(x / y); return x - q * y; }
/* x^n for the integer exponents nanosvg's number parser uses (10^k). */
static inline double pow(double b, double e) {
    long n = (long)e; double r = 1; int neg = n < 0; if (neg) n = -n;
    while (n) { if (n & 1) r *= b; b *= b; n >>= 1; }
    return neg ? 1 / r : r;
}
/* sin/cos: reduce to [-pi, pi], then to [-pi/2, pi/2], odd/even Taylor series. */
static inline float k_sin_red(float x) {          /* |x| <= pi/2 */
    float x2 = x * x;
    return x * (1 - x2 / 6 * (1 - x2 / 20 * (1 - x2 / 42 * (1 - x2 / 72 * (1 - x2 / 110)))));
}
static inline float sinf(float x) {
    const float pi = 3.14159265f, tp = 6.28318531f;
    x = x - tp * __builtin_floorf((x + pi) / tp);   /* [-pi, pi) */
    if (x > pi / 2) x = pi - x; else if (x < -pi / 2) x = -pi - x;
    return k_sin_red(x);
}
static inline float cosf(float x) { return sinf(x + 1.57079633f); }
static inline float tanf(float x) { float c = cosf(x); return c == 0 ? 1e30f : sinf(x) / c; }
static inline float k_atan01(float x) {           /* 0 <= x <= 1, max error ~1e-5 */
    float x2 = x * x;
    return x * (0.99997726f + x2 * (-0.33262347f + x2 * (0.19354346f + x2 * (-0.11643287f + x2 * (0.05265332f + x2 * -0.01172120f)))));
}
static inline float atan2f(float y, float x) {
    const float pi = 3.14159265f;
    float ax = fabsf(x), ay = fabsf(y);
    if (ax == 0 && ay == 0) return 0;
    float a = ay <= ax ? k_atan01(ay / ax) : pi / 2 - k_atan01(ax / ay);
    if (x < 0) a = pi - a;
    return y < 0 ? -a : a;
}
static inline float acosf(float x) {
    if (x >= 1) return 0; if (x <= -1) return 3.14159265f;
    return atan2f(sqrtf(1 - x * x), x);
}
