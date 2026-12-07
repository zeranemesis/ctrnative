/* tools/libc: see string.h. fabsf, ldexpf and hypotf are not in ucrtbase.dll (its headers inline them) */
#pragma once

#define NAN __builtin_nanf("")
#define INFINITY __builtin_inff()
#define HUGE_VAL __builtin_huge_val()
#define HUGE_VALF __builtin_huge_valf()
#define isnan(x) __builtin_isnan(x)
#define isinf(x) __builtin_isinf(x)
#define isfinite(x) __builtin_isfinite(x)
#define signbit(x) __builtin_signbit(x)

double fabs(double x);
static inline float fabsf(float x) { return __builtin_fabsf(x); }
double sqrt(double x);       float sqrtf(float x);
double floor(double x);      float floorf(float x);
double ceil(double x);       float ceilf(float x);
double trunc(double x);      float truncf(float x);
double round(double x);      float roundf(float x);
double rint(double x);       float rintf(float x);
double nearbyint(double x);  float nearbyintf(float x);
long lrint(double x);        long lrintf(float x);
long lround(double x);       long lroundf(float x);
double fmod(double x, double y);     float fmodf(float x, float y);
double fmin(double x, double y);     float fminf(float x, float y);
double fmax(double x, double y);     float fmaxf(float x, float y);
double copysign(double x, double y); float copysignf(float x, float y);
double fma(double x, double y, double z); float fmaf(float x, float y, float z);
double sin(double x);        float sinf(float x);
double cos(double x);        float cosf(float x);
double tan(double x);        float tanf(float x);
double asin(double x);       float asinf(float x);
double acos(double x);       float acosf(float x);
double atan(double x);       float atanf(float x);
double atan2(double y, double x); float atan2f(float y, float x);
double exp(double x);        float expf(float x);
double exp2(double x);       float exp2f(float x);
double log(double x);        float logf(float x);
double log2(double x);       float log2f(float x);
double log10(double x);      float log10f(float x);
double pow(double x, double y); float powf(float x, float y);
double cbrt(double x);       float cbrtf(float x);
double hypot(double x, double y);
static inline float hypotf(float x, float y) { return (float)hypot(x, y); }
double ldexp(double x, int e);
static inline float ldexpf(float x, int e) { return (float)ldexp(x, e); }
double frexp(double x, int* e);
double modf(double x, double* whole); float modff(float x, float* whole);
