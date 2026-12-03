/* cosf and log from IEEE double arithmetic alone (see portable_math.h):
   argument reduction and polynomials evaluated in a fixed order, accurate
   to a few units in the last place of a double. */
#include "portable_math.h"

#include <float.h>

/* Taylor series of sin and cos for |r| <= pi/4, Horner form. */
static double sin_kernel(double r) {
    const double z = r * r;
    return r * (1.0 + z * (-1.6666666666666666e-01 + z * (8.3333333333333332e-03 + z * (-1.9841269841269841e-04 +
               z * (2.7557319223985893e-06 + z * (-2.5052108385441720e-08 + z * (1.6059043836821613e-10 +
               z * (-7.6471637318198164e-13 + z * 2.8114572543455206e-15))))))));
}

static double cos_kernel(double r) {
    const double z = r * r;
    return 1.0 + z * (-0.5 + z * (4.1666666666666664e-02 + z * (-1.3888888888888889e-03 + z * (2.4801587301587302e-05 +
           z * (-2.7557319223985888e-07 + z * (2.0876756987868100e-09 + z * (-1.1470745597729725e-11 +
           z * 4.7794773323873853e-14)))))));
}

float packer_flac_cosf(float x) {
    const double pio2_hi = 1.57079632673412561417e+00, pio2_lo = 6.07710050650619224932e-11;
    const double d = x;
    if (!(d == d) || d > FLT_MAX || d < -FLT_MAX) return (float)(d - d);
    const double k = floor(d * 6.36619772367581382433e-01 + 0.5); /* nearest multiple of pi/2 */
    const double r = (d - k * pio2_hi) - k * pio2_lo;
    switch ((int)fmod(k, 4.0) & 3) {
    case 0: return (float)cos_kernel(r);
    case 1: return (float)-sin_kernel(r);
    case 2: return (float)-cos_kernel(r);
    default: return (float)sin_kernel(r);
    }
}

double packer_flac_log(double x) {
    if (!(x > 0.0) || x > DBL_MAX) return x == 0.0 ? -HUGE_VAL : x > 0.0 ? x : (x - x) / (x - x);
    int e;
    double m = frexp(x, &e); /* x = m * 2^e, 0.5 <= m < 1 */
    if (m < 7.07106781186547524401e-01) {
        m *= 2.0;
        --e;
    }
    /* log(m) = 2 atanh(s) with s = (m - 1) / (m + 1), |s| < 0.1716 */
    const double s = (m - 1.0) / (m + 1.0), z = s * s;
    const double series = 1.0 + z * (3.3333333333333331e-01 + z * (2.0000000000000001e-01 + z * (1.4285714285714285e-01 +
                          z * (1.1111111111111111e-01 + z * (9.0909090909090912e-02 + z * (7.6923076923076927e-02 +
                          z * (6.6666666666666666e-02 + z * (5.8823529411764705e-02 + z * (5.2631578947368418e-02 +
                          z * 4.7619047619047616e-02)))))))));
    return e * 6.93147180559945286227e-01 + 2.0 * s * series;
}
