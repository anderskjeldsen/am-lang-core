#ifndef AM_FOCOS_COMPAT_H
#define AM_FOCOS_COMPAT_H
/* Force-included into every focos compile (-include, see package.yml).
   focOS has no C library. The headers in this folder declare the part of
   one that AmLang uses, and focos_libc.c implements it on the focOS SDK. */
#define PATH_MAX 96          /* DOS_PATH of <focos/dos.h> */
#define AM_FOCOS 1
#endif
