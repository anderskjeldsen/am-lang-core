#ifdef __m68k__
/* Soft-float doubles and _fpCCR from GCC's libgcc (lb1sf68.S, GCC 16.2,
   GPL 3 with the GCC Runtime Library Exception). Debian's libgcc.a has
   them position-independent, and focOS loads no GOT, so they are built
   here as GCC builds them: one unit per group of L_ sections. */
#define L_floatex
#define L_double
#define L_eqdf2
#define L_nedf2
#define L_gtdf2
#define L_gedf2
#define L_ltdf2
#define L_ledf2
#include "lb1sf68.S"
        .section .note.GNU-stack,"",@progbits

#endif
