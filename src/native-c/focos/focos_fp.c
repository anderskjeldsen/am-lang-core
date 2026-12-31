#ifdef __m68k__
/* Conversions between ints, floats and doubles from libgcc's fpgnulib.c
   (GCC 16.2, GPL 3 with the GCC Runtime Library Exception). See
   focos_sf_double.S for why they are built here. */
#define __UNORDSF2
#define __UNORDDF2
#define __FLOATUNSIDF
#define __FLOATSIDF
#define __FLOATUNSISF
#define __FLOATSISF
#define __EXTENDSFDF2
#define __TRUNCDFSF2
#define __FIXDFSI
#define __FIXSFSI
#include "fpgnulib.c"

#endif
