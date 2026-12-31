#ifndef AM_FOCOS_SYS_FILE_H
#define AM_FOCOS_SYS_FILE_H
/* Advisory locks. A focOS file belongs to one program at a time as far as
   these go: flock always succeeds. */
#define LOCK_SH 1
#define LOCK_EX 2
#define LOCK_NB 4
#define LOCK_UN 8
int flock(int fd, int operation);
#endif
