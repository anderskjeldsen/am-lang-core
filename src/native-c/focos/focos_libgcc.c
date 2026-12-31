#ifdef __m68k__
/* The 64-bit helpers of libgcc that a focOS module needs, on top of the
   32-bit ones in focos_fp.c. Written so that none of them calls itself:
   every conversion goes through 32-bit halves. */
#include <stdint.h>

long __fixdfsi(double);
double __floatunsidf(unsigned long);

static uint64_t divide(uint64_t n, uint64_t d, uint64_t *rest)
{
    if (!d) { *rest = 0; return 0; }
    if (!(n >> 32) && !(d >> 32)) {
        *rest = (uint32_t)n % (uint32_t)d;
        return (uint32_t)n / (uint32_t)d;
    }
    /* Shifts by one only: a variable shift would call __ashldi3. */
    uint64_t q = 0, r = 0;
    for (int i = 0; i < 64; i++) {
        r = r << 1 | n >> 63;
        n <<= 1;
        q <<= 1;
        if (r >= d) { r -= d; q |= 1; }
    }
    *rest = r;
    return q;
}
uint64_t __udivdi3(uint64_t n, uint64_t d) { uint64_t r; return divide(n, d, &r); }
uint64_t __umoddi3(uint64_t n, uint64_t d) { uint64_t r; divide(n, d, &r); return r; }
int64_t __divdi3(int64_t n, int64_t d)
{
    uint64_t r, q = divide(n < 0 ? -(uint64_t)n : (uint64_t)n, d < 0 ? -(uint64_t)d : (uint64_t)d, &r);
    return (n < 0) != (d < 0) ? -(int64_t)q : (int64_t)q;
}
int64_t __moddi3(int64_t n, int64_t d)
{
    uint64_t r;
    divide(n < 0 ? -(uint64_t)n : (uint64_t)n, d < 0 ? -(uint64_t)d : (uint64_t)d, &r);
    return n < 0 ? -(int64_t)r : (int64_t)r;
}

/* Shifts by a variable count, on 32-bit halves. */
typedef union { uint64_t all; struct { uint32_t high, low; } half; } words;
uint64_t __ashldi3(uint64_t a, int n)
{
    words w = { a };
    if (n >= 32) { w.half.high = w.half.low << (n - 32); w.half.low = 0; }
    else if (n) { w.half.high = w.half.high << n | w.half.low >> (32 - n); w.half.low <<= n; }
    return w.all;
}
uint64_t __lshrdi3(uint64_t a, int n)
{
    words w = { a };
    if (n >= 32) { w.half.low = w.half.high >> (n - 32); w.half.high = 0; }
    else if (n) { w.half.low = w.half.low >> n | w.half.high << (32 - n); w.half.high >>= n; }
    return w.all;
}
int64_t __ashrdi3(int64_t a, int n)
{
    words w = { (uint64_t)a };
    int32_t high = (int32_t)w.half.high;
    if (n >= 32) { w.half.low = (uint32_t)(high >> (n - 32)); w.half.high = (uint32_t)(high >> 31); }
    else if (n) { w.half.low = w.half.low >> n | w.half.high << (32 - n); w.half.high = (uint32_t)(high >> n); }
    return (int64_t)w.all;
}

unsigned long __fixunsdfsi(double a)
{
    if (!(a >= 0)) return 0;
    if (a >= 4294967296.0) return 0xffffffffu;
    if (a >= 2147483648.0) return (unsigned long)__fixdfsi(a - 2147483648.0) + 0x80000000u;
    return (unsigned long)__fixdfsi(a);
}
uint64_t __fixunsdfdi(double a)
{
    if (!(a >= 0)) return 0;
    if (a >= 18446744073709551616.0) return ~0ull;
    uint32_t high = (uint32_t)__fixunsdfsi(a / 4294967296.0);
    double low = a - __floatunsidf(high) * 4294967296.0;
    if (low < 0) { high--; low += 4294967296.0; }
    return (uint64_t)high << 32 | __fixunsdfsi(low);
}
int64_t __fixdfdi(double a)
{
    if (a >= 9223372036854775807.0) return INT64_MAX;
    if (a <= -9223372036854775808.0) return INT64_MIN;
    return a < 0 ? -(int64_t)__fixunsdfdi(-a) : (int64_t)__fixunsdfdi(a);
}
unsigned long __fixunssfsi(float a) { return __fixunsdfsi(a); }
uint64_t __fixunssfdi(float a) { return __fixunsdfdi(a); }
int64_t __fixsfdi(float a) { return __fixdfdi(a); }

double __floatundidf(uint64_t u)
{
    return __floatunsidf((uint32_t)(u >> 32)) * 4294967296.0 + __floatunsidf((uint32_t)u);
}
double __floatdidf(int64_t s) { return s < 0 ? -__floatundidf(-(uint64_t)s) : __floatundidf((uint64_t)s); }
float __floatundisf(uint64_t u) { return (float)__floatundidf(u); }
float __floatdisf(int64_t s) { return (float)__floatdidf(s); }

#endif
