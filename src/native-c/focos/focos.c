// focOS: the stack of the program. The system gives 8 KiB and the C library of
// the SDK 64 KiB, too little for AmLang's call depth. Memory is taken when the
// program starts. A project can choose another size with -DAM_FOCOS_STACK=<bytes>,
// a plain number.
#include <focos/module.h>

#ifndef AM_FOCOS_STACK
#define AM_FOCOS_STACK 1048576
#endif
FOCOS_STACK(AM_FOCOS_STACK);
