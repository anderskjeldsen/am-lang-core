#ifndef AM_FOCOS_SIGNAL_H
#define AM_FOCOS_SIGNAL_H
#include <sys/types.h>
typedef void (*sighandler_t)(int);
#define SIG_DFL ((sighandler_t)0)
#define SIG_IGN ((sighandler_t)1)
#define SIG_ERR ((sighandler_t)-1)
enum { SIGHUP = 1, SIGINT = 2, SIGQUIT = 3, SIGABRT = 6, SIGKILL = 9, SIGSEGV = 11,
       SIGPIPE = 13, SIGALRM = 14, SIGTERM = 15, SIGCHLD = 17 };
sighandler_t signal(int, sighandler_t);
int kill(pid_t, int);
int raise(int);
#endif
