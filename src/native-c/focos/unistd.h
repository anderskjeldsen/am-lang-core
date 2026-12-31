#ifndef AM_FOCOS_UNISTD_H
#define AM_FOCOS_UNISTD_H
#include <sys/types.h>
#define STDIN_FILENO 0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2
#define F_OK 0
#define X_OK 1
#define W_OK 2
#define R_OK 4
#define _SC_PAGESIZE 30
#define _SC_NPROCESSORS_ONLN 84
ssize_t read(int, void *, size_t);
ssize_t write(int, const void *, size_t);
int close(int);
off_t lseek(int, off_t, int);
int access(const char *, int);
int unlink(const char *);
int rmdir(const char *);
int chdir(const char *);
char *getcwd(char *, size_t);
int fsync(int);
int ftruncate(int, off_t);
int dup(int);
int dup2(int, int);
int pipe(int[2]);
pid_t fork(void);
pid_t getpid(void);
int execl(const char *, const char *, ...);
int execvp(const char *, char *const[]);
unsigned sleep(unsigned);
int usleep(unsigned long);
long sysconf(int);
int isatty(int);
#endif
