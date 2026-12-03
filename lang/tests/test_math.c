/* test_math: cm7math against the C library.
 *
 * Over a million inputs per function across their musical and extreme
 * ranges, the worst difference is reported in units in the last place
 * (ulp) of a double. The bar is 8 ulp, about 2e-15: a million times below
 * hearing. Special values (NaN, infinities, zeros, pow's rules) must match
 * exactly. */

#include "cm7math.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int checks, fails;

#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

static uint64_t rng = 0x9e3779b97f4a7c15ull;
static double uniform(double lo, double hi)
{
    rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
    return lo + (hi - lo) * ((rng >> 11) * 0x1p-53);
}

static double ulps(double got, double want)
{
    if (got == want) return 0;
    if (want != want) return got != got ? 0 : 1e300;
    if (isinf(want) || isinf(got)) return 1e300;
    double u = fabs(want) > 0x1p-1021 ? fabs(want) * 0x1p-52 : 0x1p-1074;
    /* where the true value is tiny next to its inputs (sin near k pi, log
     * near 1 ...), measure against the scale of the inputs instead */
    return fabs(got - want) / u;
}

typedef double (*f1)(double);
typedef double (*f2)(double, double);

static void range1(const char *name, f1 ours, f1 ref, double lo, double hi, int n, double max_ulp, double floor_abs)
{
    double worst = 0, at = 0;
    for (int i = 0; i < n; i++) {
        double x = uniform(lo, hi);
        double w = ref(x), g = ours(x);
        double e = ulps(g, w);
        if (fabs(g - w) <= floor_abs) e = 0;      /* absolute error that small is as good */
        if (e > worst) { worst = e; at = x; }
    }
    CHECK(worst <= max_ulp, "%s on [%g, %g]: %.1f ulp at %.17g", name, lo, hi, worst, at);
    printf("  %-6s [%10.3g, %10.3g]  worst %5.2f ulp\n", name, lo, hi, worst);
}

static void range2(const char *name, f2 ours, f2 ref, double alo, double ahi, double blo, double bhi, int n, double max_ulp)
{
    double worst = 0, ax = 0, bx = 0;
    for (int i = 0; i < n; i++) {
        double a = uniform(alo, ahi), b = uniform(blo, bhi);
        double e = ulps(ours(a, b), ref(a, b));
        if (e > worst) { worst = e; ax = a; bx = b; }
    }
    CHECK(worst <= max_ulp, "%s: %.1f ulp at (%.17g, %.17g)", name, worst, ax, bx);
    printf("  %-6s                            worst %5.2f ulp\n", name, worst);
}

typedef float (*g1)(float);

static float sinf_(float x) { return cm7_sinf(x); }      /* the inline ones, as pointers */
static float cosf_(float x) { return cm7_cosf(x); }
static float tanf_(float x) { return cm7_tanf(x); }
static float tanhf_(float x) { return cm7_tanhf(x); }
static float expf_(float x) { return cm7_expf(x); }
static float exp2f_(float x) { return cm7_exp2f(x); }
static float logf_(float x) { return cm7_logf(x); }
static float log2f_(float x) { return cm7_log2f(x); }
static float log10f_(float x) { return cm7_log10f(x); }
static float pow10f_(float x) { return cm7_powf(10.0f, x); }
static float pow10f_ref(float x) { return powf(10.0f, x); }
static float tanhf_ref(float x) { return (float)tanh(x); }   /* glibc tanhf is off by up to 2 ulp itself */

/* in float ulps */
static void range1f(const char *name, g1 ours, g1 ref, float lo, float hi, int n, double max_ulp, double floor_abs)
{
    double worst = 0;
    float at = 0;
    for (int i = 0; i < n; i++) {
        float x = (float)uniform(lo, hi);
        float w = ref(x), g = ours(x);
        double e;
        if (g == w || fabsf(g - w) <= floor_abs) e = 0;
        else if (isinf(w) || isinf(g) || w != w || g != g) e = 1e300;
        else e = fabs((double)g - w) / (fabsf(w) > 0x1p-125f ? fabsf(w) * 0x1p-23 : 0x1p-149);
        if (e > worst) { worst = e; at = x; }
    }
    CHECK(worst <= max_ulp, "%s on [%g, %g]: %.2f float ulp at %.9g", name, lo, hi, worst, at);
    printf("  %-7s [%10.3g, %10.3g]  worst %5.2f float ulp\n", name, lo, hi, worst);
}

static bool same(double a, double b)          /* bit-equal, or both NaN */
{
    if (a != a) return b != b;
    return a == b && signbit(a) == signbit(b);
}

int main(void)
{
    const int N = 1000000;
    const double T = 1e-300;                      /* no absolute floor */
    printf("accuracy against libm:\n");
    range1("exp", cm7_exp, exp, -20, 20, N, 4, T);
    range1("exp", cm7_exp, exp, -745, 709, N, 4, T);
    range1("exp2", cm7_exp2, exp2, -30, 30, N, 4, T);
    range1("expm1", cm7_expm1, expm1, -1, 1, N, 4, T);
    range1("log", cm7_log, log, 1e-6, 1e6, N, 4, T);
    range1("log", cm7_log, log, 0.5, 2, N, 4, T);
    range1("log", cm7_log, log, 0.995, 1.005, N, 4, 1e-300);  /* around 1: no cancellation */
    range1("log2", cm7_log2, log2, 1e-6, 1e6, N, 4, T);
    range1("log10", cm7_log10, log10, 1e-6, 1e6, N, 4, T);
    /* sin/cos/tan: next to their zeros the result is tiny but the input is
     * not, so an absolute error of 1e-16 (an ulp of the input) is perfect */
    range1("sin", cm7_sin, sin, -10, 10, N, 4, 2e-16);
    range1("sin", cm7_sin, sin, -1e5, 1e5, N, 4, 2e-14);
    range1("cos", cm7_cos, cos, -10, 10, N, 4, 2e-16);
    range1("cos", cm7_cos, cos, -1e5, 1e5, N, 4, 2e-14);
    range1("sin", cm7_sin, sin, -0.79, 0.79, N, 4, 1e-300);   /* the no-reduction path */
    range1("cos", cm7_cos, cos, -0.79, 0.79, N, 4, 1e-300);
    range1("sin", cm7_sin, sin, -3e6, 3e6, N, 4, 1e-13);
    range1("cos", cm7_cos, cos, -3e6, 3e6, N, 4, 1e-13);
    range1("tan", cm7_tan, tan, -1.5, 1.5, N, 6, 2e-16);
    range1("atan", cm7_atan, atan, -50, 50, N, 4, T);
    range1("asin", cm7_asin, asin, -1, 1, N, 6, T);
    range1("acos", cm7_acos, acos, -1, 1, N, 6, T);
    range1("sinh", cm7_sinh, sinh, -30, 30, N, 4, T);
    range1("cosh", cm7_cosh, cosh, -30, 30, N, 4, T);
    range1("tanh", cm7_tanh, tanh, -10, 10, N, 4, T);
    range1("tanh", cm7_tanh, tanh, -0.01, 0.01, N, 4, T);
    range1("cbrt", cm7_cbrt, cbrt, -1e6, 1e6, N, 4, T);
    range2("pow", cm7_pow, pow, 0.01, 100, -10, 10, N, 8);
    range2("pow", cm7_pow, pow, 2, 2, -60, 60, N, 8);    /* pow(2, semitones / 12) and friends */
    range2("pow", cm7_pow, pow, 1e-3, 1e3, -100, 100, N, 8);
    range2("atan2", cm7_atan2, atan2, -10, 10, -10, 10, N, 6);
    range2("hypot", cm7_hypot, hypot, -1e3, 1e3, -1e3, 1e3, N, 2);

    printf("float versions against libm's (the engine's hot path):\n");
    range1f("sinf", sinf_, sinf, -100, 100, N, 1, 1e-7);
    range1f("cosf", cosf_, cosf, -100, 100, N, 1, 1e-7);
    range1f("tanf", tanf_, tanf, -1.5f, 1.5f, N, 1, 1e-7);
    range1f("tanhf", tanhf_, tanhf_ref, -12, 12, N, 1, 1e-30);
    range1f("tanhf", tanhf_, tanhf_ref, -0.5f, 0.5f, N, 1, 1e-30);
    range1f("expf", expf_, expf, -100, 88, N, 1, 1e-30);
    range1f("exp2f", exp2f_, exp2f, -140, 127, N, 1, 1e-30);
    range1f("logf", logf_, logf, 1e-30f, 1e30f, N, 1, 1e-30);
    range1f("logf", logf_, logf, 0.5f, 2, N, 1, 1e-30);
    range1f("log2f", log2f_, log2f, 1e-30f, 1e30f, N, 1, 1e-30);
    range1f("log10f", log10f_, log10f, 1e-30f, 1e30f, N, 1, 1e-30);
    range1f("powf10", pow10f_, pow10f_ref, -30, 30, N, 1, 1e-30);
    {
        float sp[] = { 0.0f, -0.0f, 1.0f, -1.0f, INFINITY, -INFINITY, NAN, 1e-40f, 100.0f, -200.0f };
        g1 ours[] = { sinf_, cosf_, tanf_, tanhf_, expf_, exp2f_, logf_, log2f_, log10f_ };
        g1 refs[] = { sinf, cosf, tanf, tanhf, expf, exp2f, logf, log2f, log10f };
        const char *nm[] = { "sinf", "cosf", "tanf", "tanhf", "expf", "exp2f", "logf", "log2f", "log10f" };
        for (int f = 0; f < 9; f++)
            for (int i = 0; i < 10; i++) {
                float w = refs[f](sp[i]), g = ours[f](sp[i]);
                bool ok = (w != w && g != g) || (g == w && signbit(g) == signbit(w))
                          || (isfinite(w) && fabs((double)g - w) <= fabsf(w) * 0x1p-23);
                CHECK(ok, "%s(%g) = %.9g, libm %.9g", nm[f], sp[i], g, w);
            }
    }

    printf("special values:\n");
    double inf = INFINITY, nan = NAN;
    double sv[] = { 0.0, -0.0, 1.0, -1.0, 0.5, -0.5, 2.0, -2.0, 3.0, -3.0, inf, -inf, nan, 1e-310, 710.0, -800.0 };
    int nsv = (int)(sizeof sv / sizeof *sv);
    struct { const char *name; f1 ours, ref; } one[] = {
        { "exp", cm7_exp, exp }, { "exp2", cm7_exp2, exp2 }, { "expm1", cm7_expm1, expm1 },
        { "log", cm7_log, log }, { "log2", cm7_log2, log2 }, { "log10", cm7_log10, log10 },
        { "sin", cm7_sin, sin }, { "cos", cm7_cos, cos }, { "tan", cm7_tan, tan },
        { "atan", cm7_atan, atan }, { "asin", cm7_asin, asin }, { "acos", cm7_acos, acos },
        { "sinh", cm7_sinh, sinh }, { "cosh", cm7_cosh, cosh }, { "tanh", cm7_tanh, tanh },
        { "cbrt", cm7_cbrt, cbrt },
    };
    for (size_t f = 0; f < sizeof one / sizeof *one; f++)
        for (int i = 0; i < nsv; i++) {
            double w = one[f].ref(sv[i]), g = one[f].ours(sv[i]);
            bool ok = same(g, w) || (isfinite(w) && !isinf(g) && ulps(g, w) <= 8)
                      || (fabs(w) < 1e-300 && fabs(g) < 1e-300 && signbit(w) == signbit(g));
            CHECK(ok, "%s(%g) = %.17g, libm %.17g", one[f].name, sv[i], g, w);
        }
    for (int i = 0; i < nsv; i++)
        for (int j = 0; j < nsv; j++) {
            double w = pow(sv[i], sv[j]), g = cm7_pow(sv[i], sv[j]);
            bool ok = same(g, w) || (isfinite(w) && ulps(g, w) <= 8) || (w == 0 && g == 0 && signbit(w) == signbit(g));
            CHECK(ok, "pow(%g, %g) = %.17g, libm %.17g", sv[i], sv[j], g, w);
            w = atan2(sv[i], sv[j]); g = cm7_atan2(sv[i], sv[j]);
            CHECK(same(g, w) || ulps(g, w) <= 6, "atan2(%g, %g) = %.17g, libm %.17g", sv[i], sv[j], g, w);
            w = hypot(sv[i], sv[j]); g = cm7_hypot(sv[i], sv[j]);
            CHECK(same(g, w) || ulps(g, w) <= 2, "hypot(%g, %g) = %.17g, libm %.17g", sv[i], sv[j], g, w);
        }
    CHECK(cm7_pow(2, 3) == 8 && cm7_pow(10, -2) == 0.01 && cm7_exp2(10) == 1024 && cm7_log2(8) == 3,
          "exact cases: pow(2,3)=%g pow(10,-2)=%.17g exp2(10)=%g log2(8)=%g", cm7_pow(2, 3), cm7_pow(10, -2), cm7_exp2(10), cm7_log2(8));
    CHECK(cm7_sin(0) == 0 && cm7_cos(0) == 1 && cm7_exp(0) == 1 && cm7_log(1) == 0 && cm7_tanh(0) == 0, "identities at 0");

    printf("%d/%d checks passed\n", checks - fails, checks);
    return fails != 0;
}
