/* cm7math.c: deterministic maths (see cm7math.h).
 *
 * Every function here uses only + - * / and sqrt (rounded exactly by IEEE
 * 754 on every x86-64), exact helpers (fabs, fmod, copysign) and integer
 * bit work. Build with -ffp-contract=off so no compiler fuses a multiply
 * and an add behind our back.
 *
 * Method: reduce the argument to a small range exactly (or almost: Cody-
 * Waite splits of pi/2 and ln 2), then a Taylor polynomial whose dropped
 * terms are below 1e-16 there. Coefficients and constant splits were
 * computed with exact fractions (Python Fraction/Decimal), not typed in. */

#include "cm7math.h"
#include "cm7math_tables.h"
_Static_assert(LOG_OFF == CM7__LOG_OFF, "cm7math.h and the generated tables disagree on LOG_OFF");

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* Speed here means latency: sound code chains these sample by sample, so
 * what counts is how long one call waits on the last, not how many fit in
 * a second. Hence short dependency paths, Estrin's scheme instead of
 * Horner's (independent multiplies overlap), tables instead of a second
 * division, and no branches on the value where it can wander. Helpers are
 * forced inline so nothing waits on a call. */
#define INL inline __attribute__((always_inline))

/* 1/n!, n = 0..14 */
static const double EXP_C[] = {
    1.0, 1.0, 0.5, 0.16666666666666666, 0.041666666666666664, 0.008333333333333333,
    0.001388888888888889, 0.0001984126984126984, 2.48015873015873e-05, 2.7557319223985893e-06,
    2.755731922398589e-07, 2.505210838544172e-08, 2.08767569878681e-09, 1.6059043836821613e-10,
    1.1470745597729725e-11,
};

/* ln 2 = LN2_HI (32 bits, so k * LN2_HI is exact) + LN2_LO */
static const double LN2_HI = 0x1.62e42ff000000p-1;
static const double LN2_LO = -0x1.718432a1b0e26p-35;

static const double LN2 = 0.6931471805599453;
static const double INV_LN2 = 1.4426950408889634;
static const double INV_LN10 = 0.4342944819032518;
static const double PI = 3.141592653589793;
static const double PIO2 = 1.5707963267948966;
static const double PIO4 = 0.7853981633974483;

static INL double horner(const double *c, int n, double x)   /* c[0] + c[1] x + ... + c[n] x^n */
{
    double p = c[n];
    for (int i = n - 1; i >= 0; i--) p = p * x + c[i];
    return p;
}

/* nearest integer (halves away from zero), |v| < 2^62 */
static INL double rnd(double v) { return (double)(int64_t)(v < 0 ? v - 0.5 : v + 0.5); }

static INL double pow2i(int k)                 /* 2^k, -1022 <= k <= 1023 */
{
    uint64_t u = (uint64_t)(k + 1023) << 52;
    double d;
    memcpy(&d, &u, sizeof d);
    return d;
}

static INL double scale(double p, int k)       /* p * 2^k, rounded once */
{
    if (k >= -1022 && k <= 1023) return p * pow2i(k);
    if (k > 1023) return (p * pow2i(k - 1023 > 1023 ? 1023 : k - 1023)) * pow2i(1023);
    return (p * pow2i(k + 1022 < -1022 ? -1022 : k + 1022)) * pow2i(-1022);
}

/* ---- double-doubles ---------------------------------------------------
 * hi + lo, with lo holding what rounding hi lost: exact sums (Dekker's
 * fast two-sum) and products (split into 26-bit halves) without FMA. */
typedef struct { double hi, lo; } dd;

static INL dd fast_two_sum(double a, double b) /* exponent of a >= that of b, or a == 0 */
{
    double s = a + b;
    return (dd){ s, b - (s - a) };
}

/* nearest integer by the 1.5 * 2^52 trick: no branch, round half to even;
 * n is also left in the low bits, |v| < 2^31 */
static INL double shift_round(double v, int *n)
{
    double t = v + 0x1.8p52;
    uint64_t u;
    memcpy(&u, &t, sizeof u);
    *n = (int32_t)(uint32_t)u;
    return t - 0x1.8p52;
}

/* ---- exp: x = (128 k + j) ln2/128 + r, e^x = 2^k 2^(j/128) e^r ------------
 * Written for latency (the time one call waits on the last), since sound
 * code chains them: short dependency paths and Estrin's scheme instead of
 * Horner's, so independent multiplies run side by side. */

/* 2^(n/128) e^r, |r| <= ln2/256 (a hair more) */
static INL double exp_finish(double r, int n)
{
    int j = n & 127, k = n >> 7;                  /* floor(n / 128) */
    /* t (e^r - 1) = t r + t r^2 (1/2 + r/6 + r^2/24 + r^3/120): degree 5,
     * the next term is below 1e-18. t r and t r^2 run beside the rest. */
    double r2 = r * r;
    double q = (0.5 + r * 0.16666666666666666) + r2 * (0.041666666666666664 + r * 0.008333333333333333);
    double th = EXP2_TAB[2 * j], tl = EXP2_TAB[2 * j + 1];
    if (k > -1000 && k < 1000) {                  /* scale the table first, off the critical path: */
        double s = pow2i(k);                      /* exact, and the same bits as scaling at the end */
        th *= s;
        tl *= s;
        return th + ((tl + th * r) + (th * r2) * q);
    }
    return scale(th + ((tl + th * r) + (th * r2) * q), k);   /* near overflow or into subnormals */
}

/* e^(x + tail), x in range (no overflow checks), |tail| tiny */
static INL double exp_tab(double x, double tail)
{
    int n;
    double kd = shift_round(x * INV_LN2_128, &n);
    /* tail - kd LO runs beside x - kd HI, not after it */
    return exp_finish((x - kd * LN2_128_HI) + (tail - kd * LN2_128_LO), n);
}

double cm7_exp(double x)
{
    if (x != x) return x + x;
    if (x > 709.782712893384) return INFINITY;
    if (x < -745.1332191019412) return 0.0;
    return exp_tab(x, 0.0);
}

double cm7_exp2(double x)
{
    if (x != x) return x + x;
    if (x >= 1024.0) return INFINITY;
    if (x < -1075.0) return 0.0;
    int n;
    double kd = shift_round(x * 128.0, &n);
    return exp_finish((x - kd * 0x1p-7) * LN2, n);   /* x - kd/128 is exact */
}

double cm7_expm1(double x)
{
    if (x != x) return x + x;
    if (x > 709.782712893384) return INFINITY;
    if (x < -40.0) return -1.0;
    if (fabs(x) < 0.34657359027997264)            /* x (1 + x/2! + x^2/3! + ...) */
        return x * horner(EXP_C + 1, 13, x);
    return cm7_exp(x) - 1.0;
}

/* ---- log: x = 2^k z, z = c (1 + r) with c a table centre -------------------- */

/* For x > 0 finite: k, the table row, and r = (z - c)/c with |r| <= 1/256.
 * All from the bits, no branch on the value (see LOG_OFF in the tables). */
static INL double log_reduce(double x, int *k_out, const double **t)
{
    uint64_t ix;
    memcpy(&ix, &x, sizeof ix);
    int adj = 0;
    if (ix < 0x0010000000000000ull) {             /* subnormal: make it normal */
        x *= 0x1p52;
        memcpy(&ix, &x, sizeof ix);
        adj = 52;
    }
    uint64_t tmp = ix - LOG_OFF;
    *t = LOG_TAB[(tmp >> 45) & 127];
    *k_out = (int)((int64_t)tmp >> 52) - adj;
    uint64_t iz = ix - (tmp & 0xfff0000000000000ull);
    double z;
    memcpy(&z, &iz, sizeof z);
    return (z - (*t)[0]) * (*t)[1];               /* z - c is exact */
}

/* log1p(r) - r = -r^2/2 + r^3/3 - ... + r^7/7: r^8/8 is below 2^-59 of r */
static INL double log1p_tail(double r)
{
    double r2 = r * r, r4 = r2 * r2;
    return r2 * (((-0.5 + r * 0.3333333333333333) + r2 * (-0.25 + r * 0.2))
               + r4 * (-0.16666666666666666 + r * 0.14285714285714285));
}

/* log x as hi + lo, for x > 0 finite: k ln2 + log c + r + tail */
static INL dd log_dd(double x)
{
    int k;
    const double *t;
    double r = log_reduce(x, &k, &t);
    /* each sum has the bigger term first (|k ln2| >= 0.69 > |log c| <= 0.38,
     * |log c| > 2 |r| away from c = 1, or the first term is 0) */
    dd a = fast_two_sum(k * LN2_HI, t[2]);        /* k ln2 (exact hi) + log c */
    dd b = fast_two_sum(a.hi, r);
    return fast_two_sum(b.hi, a.lo + b.lo + (k * LN2_LO + t[3] + log1p_tail(r)));
}

double cm7_log(double x)
{
    if (x != x) return x + x;
    if (x < 0) return NAN;
    if (x == 0) return -INFINITY;
    if (x == INFINITY) return x;
    int k;
    const double *t;
    double r = log_reduce(x, &k, &t);
    /* no cancellation to fear: for k != 0, |k ln2| > 1.8 |log z| */
    return (k * LN2_HI + t[2]) + ((r + (k * LN2_LO + t[3])) + log1p_tail(r));
}

double cm7_log2(double x)
{
    if (x != x) return x + x;
    if (x < 0) return NAN;
    if (x == 0) return -INFINITY;
    if (x == INFINITY) return x;
    int k;
    const double *t;
    double r = log_reduce(x, &k, &t);
    double lz = t[2] + (r + (t[3] + log1p_tail(r)));   /* log z */
    return k + lz * INV_LN2;                      /* exact for powers of two */
}

double cm7_log10(double x)
{
    if (x != x) return x + x;
    if (x < 0) return NAN;
    if (x == 0) return -INFINITY;
    if (x == INFINITY) return x;
    dd l = log_dd(x);
    return l.hi * INV_LN10 + l.lo * INV_LN10;
}

/* ---- pow, cbrt, hypot ------------------------------------------------- */

/* pow needs y log x to about 2^-100: y log x can be hundreds, and every bit
 * lost there is lost from the result */
static INL double top26(double v)              /* v with only its top 26 bits */
{
    uint64_t u;
    memcpy(&u, &v, sizeof u);
    u &= ~(uint64_t)0x7ffffff;
    memcpy(&v, &u, sizeof v);
    return v;
}

/* y (a.hi + a.lo) as hi + lo, hi = y_26 a_26 exact (26 x 26 bits). Not
 * normalised (|lo| up to 2^-25 |hi|), which exp_tab takes as it is. */
static INL dd mul_dd(double y, dd a)
{
    double yh = top26(y), ah = top26(a.hi);
    double al = (a.hi - ah) + a.lo;
    return (dd){ yh * ah, (y - yh) * ah + y * al };  /* y a = yh ah + yl ah + y al */
}

static INL double exp_dd(dd a)
{
    if (a.hi > 709.782712893384) return INFINITY;
    if (a.hi < -745.1332191019412) return 0.0;
    return exp_tab(a.hi, a.lo);
}

double cm7_pow(double x, double y)
{
    /* the usual case first: x > 0 finite, y finite and not a small whole
     * number (those go by squaring below, exactly) */
    if (x > 0 && x < INFINITY && fabs(y) < 0x1p62 && (fabs(y) > 64 || (double)(int64_t)y != y)) {
        if (x == 1.0) return 1.0;
        return exp_dd(mul_dd(y, log_dd(x)));
    }
    if (y == 0) return 1.0;
    if (x == 1.0) return 1.0;
    if (x != x || y != y) return x + y;
    bool yint = isfinite(y) && y == floor(y);
    bool yodd = yint && fabs(y) < 0x1p53 && fmod(y, 2.0) != 0;
    if (x == 0) {
        if (y < 0) return yodd ? copysign(INFINITY, x) : INFINITY;
        return yodd ? x : 0.0;
    }
    if (isinf(x)) {
        if (x > 0) return y < 0 ? 0.0 : INFINITY;
        if (y < 0) return yodd ? -0.0 : 0.0;
        return yodd ? -INFINITY : INFINITY;
    }
    if (isinf(y)) {
        double ax = fabs(x);
        if (ax == 1.0) return 1.0;
        return (ax < 1.0) == (y < 0) ? INFINITY : 0.0;
    }
    double sign = 1.0, ax = x;
    if (x < 0) {
        if (!yint) return NAN;
        if (yodd) sign = -1.0;
        ax = -x;
    }
    if (yint && fabs(y) <= 64) {                  /* small whole powers: by squaring */
        unsigned n = (unsigned)fabs(y);
        double r = 1.0, b = ax;
        while (n) {
            if (n & 1) r *= b;
            n >>= 1;
            if (n) b *= b;
        }
        return sign * (y < 0 ? 1.0 / r : r);
    }
    return sign * exp_dd(mul_dd(y, log_dd(ax)));
}

double cm7_cbrt(double x)
{
    if (x == 0 || x != x || isinf(x)) return x;
    double ax = fabs(x), back = 1.0;
    if (ax < 0x1p-900) { ax *= 0x1p300; back = 0x1p-100; }   /* keep the Newton step out of subnormals */
    double y = cm7_exp(cm7_log(ax) / 3.0);
    y = y - (y * y * y - ax) / (3.0 * y * y);     /* one Newton step */
    return copysign(y * back, x);
}

double cm7_hypot(double x, double y)
{
    if (isinf(x) || isinf(y)) return INFINITY;
    if (x != x || y != y) return x + y;
    double a = fabs(x), b = fabs(y);
    if (a < b) { double t = a; a = b; b = t; }
    if (a == 0) return 0.0;
    double r = b / a;
    return a * sqrt(1.0 + r * r);
}

/* ---- sin, cos, tan --------------------------------------------------- */

/* |x| <= pi/4: Taylor to x^17 (sin) and x^16 (cos), the next terms below
 * 1e-17. No reduction, no table; Estrin's scheme so the multiplies overlap. */
static INL double sin_small(double x)
{
    double z = x * x, z2 = z * z, z4 = z2 * z2;
    double q = ((-0.16666666666666666 + z * 0.008333333333333333) + z2 * (-0.0001984126984126984 + z * 2.7557319223985893e-06))
             + z4 * ((-2.505210838544172e-08 + z * 1.6059043836821613e-10) + z2 * (-7.647163731819816e-13 + z * 2.8114572543455206e-15));
    return x + (x * z) * q;
}

static INL double cos_small(double x)
{
    double z = x * x, z2 = z * z, z4 = z2 * z2;
    double q = ((-0.5 + z * 0.041666666666666664) + z2 * (-0.001388888888888889 + z * 2.48015873015873e-05))
             + z4 * ((-2.755731922398589e-07 + z * 2.08767569878681e-09) + z2 * (-1.1470745597729725e-11 + z * 4.779477332387385e-14));
    return 1.0 + z * q;
}

/* x = n pi/64 + r, |r| <= pi/128 (a hair more); returns n mod 128. Exact
 * pieces up to |x| ~ 3e6; past 5e7 the phase is first taken mod 2 pi (it
 * has no digits left to be precise with anyway). */
static INL int reduce64(double x, double *r)
{
    if (!(fabs(x) < 5e7)) x = fmod(x, 2 * PI);
    int n;
    double kd = shift_round(x * INV_PI64, &n);
    *r = ((x - kd * PI64_1) - kd * PI64_2) - kd * PI64_3;
    return n & 127;
}

/* sin(a + r), a = j pi/64: sin a + (sin a (cos r - 1) + cos a sin r).
 * |r| <= 0.025, so both polynomials stop below 1e-20. */
static INL double sin_core(int j, double r)
{
    double z = r * r, z2 = z * z;
    double sr = r + (r * z) * ((-0.16666666666666666 + z * 0.008333333333333333) + z2 * -0.0001984126984126984);
    double cm = z * ((-0.5 + z * 0.041666666666666664) + z2 * (-0.001388888888888889 + z * 2.48015873015873e-05));
    double sh = SIN_TAB[2 * j], sl = SIN_TAB[2 * j + 1];
    double ch = SIN_TAB[2 * ((j + 32) & 127)];
    return sh + (sl + (sh * cm + ch * sr));
}

double cm7_sin(double x)
{
    if (x != x || isinf(x)) return x - x;
    if (fabs(x) <= PIO4) return fabs(x) < 0x1p-26 ? x : sin_small(x);   /* below 2^-26, x^3/6 is under half an ulp */
    double r;
    int j = reduce64(x, &r);
    return sin_core(j, r);
}

double cm7_cos(double x)
{
    if (x != x || isinf(x)) return x - x;
    if (fabs(x) <= PIO4) return cos_small(x);
    double r;
    int j = reduce64(x, &r);
    return sin_core((j + 32) & 127, r);           /* cos x = sin(x + pi/2) */
}

double cm7_tan(double x)
{
    if (x != x || isinf(x)) return x - x;
    if (fabs(x) <= PIO4) return fabs(x) < 0x1p-26 ? x : sin_small(x) / cos_small(x);
    double r;
    int j = reduce64(x, &r);
    return sin_core(j, r) / sin_core((j + 32) & 127, r);
}

/* ---- atan, atan2, asin, acos ------------------------------------------ */

/* q = n/d in [0, 1] (the smaller over the bigger), c = k/64 the nearest:
 * atan q = atan c + d (a1 + a2 d + ... + a8 d^7), d = q - c exact,
 * |d| <= 1/128, from a Taylor table: one division, no second. The quadrant
 * is folded into the other table (pi/2 - atan c, pi - atan c ...), so the
 * answer is one sum. */
double cm7_atan2(double y, double x)
{
    if (x != x || y != y) return x + y;
    if (y == 0) {
        if (x > 0 || (x == 0 && !signbit(x))) return y;          /* +-0 */
        return copysign(PI, y);
    }
    if (isinf(x) && isinf(y)) return copysign(x > 0 ? PIO4 : 3 * PIO4, y);
    if (x == 0) return copysign(PIO2, y);
    double ax = fabs(x), ay = fabs(y);
    bool swap = ay > ax;
    double q = swap ? ax / ay : ay / ax;
    int k;
    double u = q * 64.0, kd = shift_round(u, &k);
    double dl = (u - kd) * 0x1p-6;                /* q - c: exact (Sterbenz), then exact scaling */
    const double *a = ATAN_POLY[k];
    double d2 = dl * dl, d4 = d2 * d2;
    double pp = ((a[0] + dl * a[1]) + d2 * (a[2] + dl * a[3])) + d4 * ((a[4] + dl * a[5]) + d2 * (a[6] + dl * a[7]));
    double p = dl * pp;
    int v = x > 0 ? (swap ? 1 : 0) : (swap ? 3 : 2);
    const double *e = ATAN_TAB[v][k];
    double r = e[0] + (e[1] + (v == 0 || v == 3 ? p : -p));
    return signbit(y) ? -r : r;
}

double cm7_atan(double x)
{
    if (x != x) return x + x;
    if (fabs(x) < 0x1p-27) return x;              /* atan x = x - x^3/3: below half an ulp */
    return cm7_atan2(x, 1.0);
}

double cm7_asin(double x)
{
    if (x != x) return x + x;
    if (fabs(x) > 1.0) return NAN;
    if (fabs(x) < 0x1p-27) return x;
    return cm7_atan2(x, sqrt((1.0 - x) * (1.0 + x)));
}

double cm7_acos(double x)
{
    if (x != x) return x + x;
    if (fabs(x) > 1.0) return NAN;
    return cm7_atan2(sqrt((1.0 - x) * (1.0 + x)), x);
}

/* ---- sinh, cosh, tanh ------------------------------------------------- */

double cm7_sinh(double x)
{
    if (x != x) return x + x;
    double ax = fabs(x), r;
    if (ax > 22.0) {
        double h = cm7_exp(0.5 * ax);             /* no overflow before the end */
        r = 0.5 * h * h;
    } else {
        double t = cm7_expm1(ax);
        r = 0.5 * (t + t / (t + 1.0));
    }
    return copysign(r, x);
}

double cm7_cosh(double x)
{
    if (x != x) return x + x;
    double ax = fabs(x);
    if (ax > 22.0) {
        double h = cm7_exp(0.5 * ax);
        return 0.5 * h * h;
    }
    double t = cm7_exp(ax);
    return 0.5 * (t + 1.0 / t);
}

double cm7_tanh(double x)
{
    if (x != x) return x + x;
    double ax = fabs(x);
    if (ax > 22.0) return copysign(1.0, x);
    double t = cm7_expm1(2.0 * ax);
    return copysign(t / (t + 2.0), x);
}

/* ---- float versions: compute in double, round once (the hot ones are
 * inline in cm7math.h) ----------------------------------------------------- */

float cm7_asinf(float x) { return (float)cm7_asin(x); }
float cm7_acosf(float x) { return (float)cm7_acos(x); }
float cm7_atanf(float x) { return (float)cm7_atan(x); }
float cm7_atan2f(float y, float x) { return (float)cm7_atan2(y, x); }
float cm7_sinhf(float x) { return (float)cm7_sinh(x); }
float cm7_coshf(float x) { return (float)cm7_cosh(x); }
float cm7_cbrtf(float x) { return (float)cm7_cbrt(x); }
float cm7_hypotf(float x, float y) { return (float)cm7_hypot(x, y); }
