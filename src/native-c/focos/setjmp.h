#ifndef AM_FOCOS_SETJMP_H
#define AM_FOCOS_SETJMP_H
/* d2-d7, a2-a7 and the return address. Soft float keeps no FPU state. */
#ifdef __aarch64__
/* x19-x30, sp and the preserved halves of v8-v15. */
typedef long jmp_buf[21];
#else
typedef long jmp_buf[13];
#endif
int setjmp(jmp_buf) __attribute__((returns_twice));
void longjmp(jmp_buf, int) __attribute__((noreturn));
#define _setjmp setjmp
#define _longjmp longjmp
#endif
