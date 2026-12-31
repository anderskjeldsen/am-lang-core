#ifndef AM_FOCOS_MATH_H
#define AM_FOCOS_MATH_H
#define M_PI 3.14159265358979323846
#define M_E 2.7182818284590452354
#define HUGE_VAL __builtin_huge_val()
#define INFINITY __builtin_inff()
#define NAN __builtin_nanf("")
#define isnan(x) __builtin_isnan(x)
#define isinf(x) __builtin_isinf_sign(x)
#define isfinite(x) __builtin_isfinite(x)
#define signbit(x) __builtin_signbit(x)
double sqrt(double); float sqrtf(float);
double sin(double); double cos(double); double tan(double);
double asin(double); double acos(double); double atan(double); double atan2(double, double);
double exp(double); double log(double); double log10(double); double log2(double);
double pow(double, double);
double floor(double); double ceil(double); double round(double); double trunc(double);
double fabs(double); double fmod(double, double); double modf(double, double *);
double frexp(double, int *); double ldexp(double, int);
double sinh(double); double cosh(double); double tanh(double);
double hypot(double, double); double cbrt(double);
float floorf(float); float ceilf(float); float fabsf(float); float roundf(float);
float sinf(float); float cosf(float); float tanf(float); float atan2f(float, float);
float powf(float, float); float expf(float); float logf(float); float fmodf(float, float);
long lround(double); long long llround(double);
#endif
