#ifndef AM_FOCOS_H
#define AM_FOCOS_H
/* The focOS calls that focos_libc.c uses. These mirror <focos/exec.h>,
   <focos/dos.h> and <focos/module.h> of the focOS SDK, so that a build needs
   nothing from it. The library tables only ever grow at the end. */
#include <stdint.h>
#include <stddef.h>

typedef uint32_t ExecTask;
typedef int (*ExecEntry)(void *argument);
typedef struct {
    uint32_t ticks, ticks_per_second, switches, preemptions, idle_ticks;
    uint32_t tasks, free_bytes, heap_bytes;
} ExecStats;
enum { EXEC_OK = 0, EXEC_INVALID = -1, EXEC_AGAIN = -3, EXEC_UNSUPPORTED = -6, EXEC_CANCELLED = -13 };

/* The calls a command module may import. */
void *exec_program_alloc(uint32_t bytes);
int exec_program_free(void *memory);
int exec_free(void *memory);
int exec_unix_time(int64_t *seconds);
/* Caller owns the returned NUL-terminated buffer. */
char *am_focos_capture(const char *command, const char *directory, int *code, size_t *length);
int exec_spawn(ExecEntry entry, void *argument, ExecTask *out);
/* At least stack bytes, never less than the system default (focOS 2026-12-22+). */
int exec_spawn_stack(ExecEntry entry, void *argument, uint32_t stack, ExecTask *out);
#define EXEC_STACK_MAX (16u << 20)
int exec_join(ExecTask child, int *result);
int exec_try_join(ExecTask child, int *result);
int exec_cancel(ExecTask child);
int exec_cancelled(void);
void exec_yield(void);
ExecTask exec_self(void);
uint32_t exec_ticks(void);
int exec_sleep(uint32_t ticks);
int exec_stats(ExecStats *out);
const void *exec_open_library(const char *name, unsigned min_version);
int exec_close_library(const void *table);

#define FOCOS_DOS_PATH 96
#define FOCOS_DOS_BLOCK 256u
enum { DOS_READ = 1, DOS_WRITE = 2, DOS_CREATE = 4, DOS_TRUNCATE = 8 };
enum { DOS_IN = 1, DOS_OUT, DOS_ERR };
enum {
    DOS_INVALID = -1, DOS_NOT_FOUND = -2, DOS_EXISTS = -3, DOS_READ_ONLY = -4,
    DOS_FULL = -5, DOS_BUSY = -6, DOS_BAD_HANDLE = -7, DOS_NOT_DIR = -8,
    DOS_IS_DIR = -9, DOS_NOT_EMPTY = -10, DOS_LIMIT = -11, DOS_BAD_IMAGE = -12,
    DOS_CANCELLED = -13, DOS_IO = -14, DOS_OFFLINE = -15, DOS_NO_MEMORY = -16
};
typedef struct { char name[32]; uint32_t size; int directory; } DosInfo;
typedef struct {
    ExecTask task;
    unsigned number;
    int priority, stopping;
    uint32_t stack;
    char program[FOCOS_DOS_PATH], args[FOCOS_DOS_PATH];
} DosProgram;
/* A byte queue between two tasks. Closed has bit 1 once the writer has ended. */
typedef struct {
    char *data;
    unsigned size;
    volatile unsigned head, count;
    volatile int closed;
} FocosStream;
typedef struct { FocosStream *in, *out, *err; } FocosStdio;
/* The CLI window of a program in the foreground. A stream that belongs to one has
   CONSOLE in closed. */
enum { FOCOS_STREAM_ENDED = 1, FOCOS_STREAM_CONSOLE = 4 };
enum { DOS_CONSOLE_LINES, DOS_CONSOLE_HIDDEN, DOS_CONSOLE_KEYS, DOS_CONSOLE_ASK };
typedef struct { unsigned mode, columns, rows; } DosConsole;
typedef struct {
    int (*Path)(const char *, const char *, char *);
    int (*Open)(const char *, unsigned);
    int (*Close)(int);
    int (*Read)(int, void *, unsigned);
    int (*Write)(int, const void *, unsigned);
    int (*Seek)(int, uint32_t);
    int (*Stat)(const char *, DosInfo *);
    int (*Next)(const char *, unsigned *, DosInfo *);
    int (*MakeDir)(const char *);
    int (*Rename)(const char *, const char *);
    int (*Remove)(const char *);
    /* Slots 11 through 25 are unused here, through Volume in v5. */
    void (*reserved[15])(void);
    int (*StatTime)(const char *, DosInfo *, int64_t *);
    int (*Reboot)(int);
    int (*AbortWrite)(int);
    /* Slots 29 through 37, unused here. */
    void (*reserved2[9])(void);
    /* Version 12 */
    int (*Locate)(const char *, unsigned, char *);
    void (*reserved3[2])(void);
    /* Version 13 */
    int (*Program)(unsigned, DosProgram *);
    void (*reserved4[2])(void);
    /* Version 14 */
    int (*Stdio)(FocosStdio *);
    /* Version 15: check with exec_open_library first. */
    int (*Console)(unsigned mode, DosConsole *);
} FocosDosLibrary;
int am_focos_abort_write(int fd);
/* The drawer that holds the running program, FOCOS_DOS_PATH bytes. LaunchPad
   starts programs without a current directory. Zero, or a DOS error. */
int am_focos_program_drawer(char *out);
typedef struct {
    const FocosDosLibrary *dos;
    const void *(*OpenLibrary)(const char *, unsigned);
    int (*CloseLibrary)(const void *);
    void (*Yield)(void);
    const char *args;
    char *result;
    unsigned capacity;
    const volatile unsigned *cancelled;
    const void *reserved;
    const char *line, *cwd;
} FocosLaunch;

/* The launch of the running program, and its dos.library. */
extern const FocosLaunch *am_focos_launch;
extern const FocosDosLibrary *am_focos_dos;
#endif
