/* cm7math.h: maths functions that give the same bits on every x86-64
 * machine.
 *
 * The C library's sin, exp, pow ... differ in their last bits between
 * glibc versions, macOS and Windows, and inside a feedback loop (a reverb,
 * a filter, a string) last bits can grow. These are built only from
 * + - * / and sqrt, which IEEE 754 rounds exactly the same everywhere, so a
 * song renders to the same samples on any machine. They are accurate to a
 * few units in the last place of a double (about 1e-15), far below
 * anything audible; lang/tools/null_test.py checks that against libm.
 *
 * The f versions compute in double and round once, so they are as
 * deterministic as the double ones. floor, ceil, trunc, round, fmod, fabs
 * and sqrt are exact by definition and stay the C library's. */

#ifndef CM7MATH_H
#define CM7MATH_H

double cm7_sin(double x);
double cm7_cos(double x);
double cm7_tan(double x);
double cm7_asin(double x);
double cm7_acos(double x);
double cm7_atan(double x);
double cm7_atan2(double y, double x);
double cm7_sinh(double x);
double cm7_cosh(double x);
double cm7_tanh(double x);
double cm7_exp(double x);
double cm7_exp2(double x);
double cm7_expm1(double x);
double cm7_log(double x);
double cm7_log2(double x);
double cm7_log10(double x);
double cm7_pow(double x, double y);
double cm7_cbrt(double x);
double cm7_hypot(double x, double y);

float cm7_asinf(float x);
float cm7_acosf(float x);
float cm7_atanf(float x);
float cm7_atan2f(float y, float x);
float cm7_sinhf(float x);
float cm7_coshf(float x);
float cm7_cbrtf(float x);
float cm7_hypotf(float x, float y);

/* ---- the sound engine's hot float functions, inline ---------------------
 * A float has 24 bits, so these need far less than the double versions:
 * short polynomials, evaluated in double (truncation error 2e-10 or less,
 * 300 times below a float's last bit) and rounded once to float. Same bits
 * on every x86-64, like the rest. */

#include <math.h>
#include <stdint.h>
#include <string.h>

/* Written for latency, as the engine chains them sample by sample: no
 * branches on the value, and Estrin's scheme so multiplies overlap. */

/* nearest integer by the 1.5 * 2^52 trick (round half to even), and it as
 * an int; |v| < 2^31 */
static inline double cm7__round(double v, int *n)
{
    double t = v + 0x1.8p52;
    uint64_t u;
    memcpy(&u, &t, sizeof u);
    *n = (int32_t)(uint32_t)u;
    return t - 0x1.8p52;
}

/* tables from cm7math.c: 2^(j/128) (hi, lo pairs; the floats use hi) and
 * the log intervals { c, 1/c, log c hi, lo }, picked by the bits of x
 * minus CM7__LOG_OFF (see lang/tools/gen_cm7math_tables.py) */
extern const double cm7_exp2_tab[256];
extern const double cm7_log_tab[128][4];
#define CM7__LOG_OFF 0x3fe5f00000000000ull

/* 2^(t/128) for |t| < 128 * 1000: 2^(j/128) from the table times
 * 2^(u/128), |u| <= 1/2, a cubic (2e-12); the power of two goes straight
 * into the exponent bits */
static inline double cm7__exp2_128(double t)
{
    int n;
    double u = t - cm7__round(t, &n);             /* exact */
    double u2 = u * u;
    double p = (1.0 + u * 0.0054152123481245725) + u2 * (1.4662262387640425e-05 + u * 2.646642144433097e-08);
    uint64_t b;
    memcpy(&b, &cm7_exp2_tab[2 * (n & 127)], sizeof b);
    b += (uint64_t)(int64_t)(n >> 7) << 52;
    double s;
    memcpy(&s, &b, sizeof s);
    return s * p;
}

/* log2 x for a positive normal x: k + log2 c + log2(1 + r), |r| <= 1/256,
 * log1p to r^4 (relative error below 5e-11) */
static inline double cm7__log2_f(double x)
{
    uint64_t ix;
    memcpy(&ix, &x, sizeof ix);
    uint64_t tmp = ix - CM7__LOG_OFF;
    const double *t = cm7_log_tab[(tmp >> 45) & 127];
    uint64_t iz = ix - (tmp & 0xfff0000000000000ull);
    double z;
    memcpy(&z, &iz, sizeof z);
    double r = (z - t[0]) * t[1], r2 = r * r;
    double l = t[2] + (r + r2 * ((-0.5 + r * 0.3333333333333333) + r2 * -0.25));
    return (double)((int64_t)tmp >> 52) + l * 1.4426950408889634;
}

static inline float cm7_expf(float x)
{
    if (x != x) return x;
    double d = x < -150.0f ? -150.0 : x > 150.0f ? 150.0 : x;
    return (float)cm7__exp2_128(d * 184.6649652337873);   /* 128 log2 e */
}

static inline float cm7_exp2f(float x)
{
    if (x != x) return x;
    double d = x < -220.0f ? -220.0 : x > 220.0f ? 220.0 : x;
    return (float)cm7__exp2_128(d * 128.0);
}

static inline float cm7_log2f(float x)
{
    if (!(x > 0) || x == INFINITY) return (float)cm7_log2(x);   /* NaN, <= 0, inf: the rules */
    return (float)cm7__log2_f(x);
}

static inline float cm7_logf(float x)
{
    if (!(x > 0) || x == INFINITY) return (float)cm7_log(x);
    return (float)(cm7__log2_f(x) * 0.6931471805599453);
}

static inline float cm7_log10f(float x)
{
    if (!(x > 0) || x == INFINITY) return (float)cm7_log10(x);
    return (float)(cm7__log2_f(x) * 0.3010299956639812);
}

static inline float cm7_powf(float x, float y)
{
    /* the plain case, x > 0: 2^(y log2 x), all in double */
    if (x > 0 && x != INFINITY && y == y && y != INFINITY && y != -INFINITY && y != 0 && x != 1) {
        double t = (double)y * cm7__log2_f(x);
        return (float)cm7__exp2_128((t < -220.0 ? -220.0 : t > 220.0 ? 220.0 : t) * 128.0);
    }
    return (float)cm7_pow(x, y);                  /* zeros, negatives, infinities: C's rules */
}

/* x = n pi/2 + r, |r| <= pi/4; both pi/2 pieces have 33 bits, so n pi/2 is
 * exact for |x| < 1e6 (a float past that has no phase digits left) */
static inline int cm7__reduce_f(double x, double *r)
{
    int n;
    double kd = cm7__round(x * 0.6366197723675814, &n);
    *r = (x - kd * 0x1.921fb54400000p+0) - kd * 0x1.0b4611a626331p-34;   /* pi/2 - first piece, to 53 bits */
    return n;
}

/* sin r (to r^11, 7e-12) and cos r (to r^12, 4e-13), |r| <= pi/4 */
static inline void cm7__sincos_poly(double r, double *s, double *c)
{
    double z = r * r, z2 = z * z, z4 = z2 * z2;
    *s = r + (r * z) * (((-0.16666666666666666 + z * 0.008333333333333333) + z2 * (-0.0001984126984126984
         + z * 2.7557319223985893e-06)) + z4 * -2.505210838544172e-08);
    *c = 1.0 + z * (((-0.5 + z * 0.041666666666666664) + z2 * (-0.001388888888888889 + z * 2.48015873015873e-05))
         + z4 * (-2.755731922398589e-07 + z * 2.08767569878681e-09));
}

/* sin(pi f), |f| <= 1/2: odd Taylor to f^15 (6e-12) */
static inline double cm7__sinpi(double f)
{
    double z = f * f, z2 = z * z, z4 = z2 * z2;
    return f * (((3.141592653589793 + z * -5.16771278004997) + z2 * (2.5501640398773455 + z * -0.5992645293207921))
              + z4 * ((0.08214588661112823 + z * -0.0073704309457143504) + z2 * (0.00046630280576761255 + z * -2.1915353447830217e-05)));
}

/* sin(pi t) = (-1)^n sin(pi f), n the nearest integer to t, f = t - n
 * exact. t = x/pi is rounded once, an absolute error of |x| 1e-16: below
 * 1e-10 for any |x| < 1e6. No branch on the quadrant. */
static inline float cm7__sin_turns(double t)
{
    int n;
    double f = t - cm7__round(t, &n);
    double sign = (double)(1 - 2 * (n & 1));      /* ready long before the polynomial */
    return (float)(cm7__sinpi(f) * sign);
}

static inline float cm7_sinf(float x)
{
    if (!(x > -1e6f && x < 1e6f)) return (float)cm7_sin(x);   /* NaN, inf, huge */
    return cm7__sin_turns(x * 0.3183098861837907);
}

static inline float cm7_cosf(float x)
{
    if (!(x > -1e6f && x < 1e6f)) return (float)cm7_cos(x);
    return cm7__sin_turns(x * 0.3183098861837907 + 0.5);      /* cos x = sin(x + pi/2) */
}

static inline float cm7_tanf(float x)
{
    if (!(x > -1e9f && x < 1e9f)) return (float)cm7_tan(x);
    double r, s, c;
    int n = cm7__reduce_f(x, &r);
    cm7__sincos_poly(r, &s, &c);
    double sc[2] = { s, -c }, cs[2] = { c, s };   /* odd n: -c / s */
    return (float)(sc[n & 1] / cs[n & 1]);
}

static inline float cm7_tanhf(float x)
{
    if (x != x) return x;
    double ax = x < 0 ? -(double)x : (double)x, t;
    if (ax < 0.3) {                               /* Taylor: x - x^3/3 + 2x^5/15 ... */
        double z = ax * ax;
        t = ax * (1.0 + z * (-0.3333333333333333 + z * (0.13333333333333333 + z * (-0.05396825396825397
          + z * (0.021869488536155203 + z * (-0.008863235529902197 + z * 0.003592128036572481))))));
    } else if (ax > 10.0) {
        t = 1.0;
    } else {
        t = 1.0 - 2.0 / (cm7__exp2_128(ax * 369.3299304675746) + 1.0);   /* e^(2 ax) */
    }
    return (float)(signbit(x) ? -t : t);
}

#endif
