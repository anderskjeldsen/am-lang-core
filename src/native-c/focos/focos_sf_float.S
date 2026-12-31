#ifdef __m68k__
/* Soft-float singles from lb1sf68.S. See focos_sf_double.S. */
#define L_float
#define L_eqsf2
#define L_nesf2
#define L_gtsf2
#define L_gesf2
#define L_ltsf2
#define L_lesf2
#include "lb1sf68.S"
        .section .note.GNU-stack,"",@progbits

#endif
