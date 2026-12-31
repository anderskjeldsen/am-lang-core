/* The C library of the focos platforms, on the focOS SDK.

   focOS has no C library. This one covers what am-lang-core and the code
   amlc generates use: memory, threads, files and standard streams, text
   formatting and parsing, maths and time. A program is one command module,
   so everything here ends up inside it and calls only the Exec functions
   that the module loader lets a command import (see focos.h).

   - Memory comes from Exec in chunks and is shared by all threads of the
     program. Exec charges these chunks to the program root, so workers
     can allocate and free on one another's behalf.
   - Paths are focOS paths such as RAM:Note or WORK:Docs/A. A relative name
     is relative to the directory the program was started in.
   - Real time falls back to uptime on boards without a clock.
   - Blocking commands use shell.library. POSIX fork and signals are absent. */
#include "focos.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <setjmp.h>
#include <time.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <signal.h>
#include <pthread.h>

const FocosLaunch *am_focos_launch;
const FocosDosLibrary *am_focos_dos;

/* ---- Locks ------------------------------------------------------------ */

static int take_word(volatile unsigned *word, unsigned old, unsigned value)
{
    return __atomic_compare_exchange_n(word, &old, value, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

/* The program's stack: the build target's requiredStack, which amlc passes
   as AMLC_REQUIRED_STACK, or -DAM_FOCOS_STACK, or 64 KiB. */
#ifndef AM_FOCOS_STACK
#ifdef AMLC_REQUIRED_STACK
#define AM_FOCOS_STACK AMLC_REQUIRED_STACK
#else
#define AM_FOCOS_STACK 65536
#endif
#endif
#ifndef AM_FOCOS_THREAD_STACK
#define AM_FOCOS_THREAD_STACK AM_FOCOS_STACK
#endif

/* Sleep, or only yield on a machine without a timer, where Exec refuses
   to sleep. Returns Exec's result, so cancellation still shows. */
static int nap(uint32_t ticks)
{
    int rc = exec_sleep(ticks);
    if (rc == EXEC_UNSUPPORTED) { exec_yield(); rc = EXEC_OK; }
    return rc;
}

/* Let others run. Sleep a tick once yielding has not been enough. */
static void back_off(unsigned *tries)
{
    /* A cancelled sleep returns immediately. Keep giving a lock holder
       or a worker being joined a chance to finish during shutdown. */
    if (++*tries < 16 || exec_cancelled()) exec_yield();
    else nap(1);
}

static volatile unsigned big_lock;
static void lock_all(void)
{
    unsigned tries = 0;
    while (!take_word(&big_lock, 0, 1)) back_off(&tries);
}
static void unlock_all(void) { __atomic_store_n(&big_lock, 0, __ATOMIC_RELEASE); }

/* ---- Memory ----------------------------------------------------------- */

/* Small blocks come in sizes of 16 bytes up to SMALL and are kept on a free
   list each. Larger ones come from Exec. A header in front holds the size. */
enum { GRAIN = 16, SMALL = 1024, CLASSES = SMALL / GRAIN, CHUNK = 32768 };
typedef struct block { size_t size; struct block *next; } block;
#define HEADER sizeof(block)
static block *free_small[CLASSES];
static char *chunk_at, *chunk_end;

static void *take_small(size_t bytes)
{
    unsigned c = (unsigned)((bytes + GRAIN - 1) / GRAIN) - 1;
    size_t size = (c + 1) * GRAIN;
    block *b = free_small[c];
    if (b) {
        free_small[c] = b->next;
        return (char *)b + HEADER;
    }
    if ((size_t)(chunk_end - chunk_at) < size + HEADER) {
        char *chunk = exec_program_alloc(CHUNK);
        if (!chunk) return 0;
        /* What remains of the old chunk goes to the free lists. */
        while (chunk_end - chunk_at >= (long)(GRAIN + HEADER)) {
            size_t left = (size_t)(chunk_end - chunk_at) - HEADER;
            unsigned k = (unsigned)(left / GRAIN) - 1;
            if (k >= CLASSES) k = CLASSES - 1;
            block *rest = (block *)chunk_at;
            rest->size = (k + 1) * GRAIN;
            rest->next = free_small[k];
            free_small[k] = rest;
            chunk_at += rest->size + HEADER;
        }
        chunk_at = chunk;
        chunk_end = chunk + CHUNK;
    }
    b = (block *)chunk_at;
    b->size = size;
    chunk_at += size + HEADER;
    return (char *)b + HEADER;
}

void *malloc(size_t bytes)
{
    if (!bytes) bytes = 1;
    if (bytes > 0x7fffff00u) { errno = ENOMEM; return 0; }
    lock_all();
    void *p = 0;
    if (bytes <= SMALL) p = take_small(bytes);
    else {
        block *b = exec_program_alloc((uint32_t)(bytes + HEADER));
        if (b) {
            b->size = bytes;
            p = (char *)b + HEADER;
        }
    }
    unlock_all();
    if (!p) errno = ENOMEM;
    return p;
}

void free(void *p)
{
    if (!p) return;
    block *b = (block *)((char *)p - HEADER);
    lock_all();
    if (b->size <= SMALL) {
        unsigned c = (unsigned)(b->size / GRAIN) - 1;
        b->next = free_small[c];
        free_small[c] = b;
    } else {
        exec_program_free(b);
    }
    unlock_all();
}

void *calloc(size_t n, size_t size)
{
    if (size && n > 0x7fffff00u / size) { errno = ENOMEM; return 0; }
    void *p = malloc(n * size);
    if (p) memset(p, 0, n * size);
    return p;
}

void *realloc(void *p, size_t bytes)
{
    if (!p) return malloc(bytes);
    if (!bytes) { free(p); return 0; }
    size_t have = ((block *)((char *)p - HEADER))->size;
    if (bytes <= have && (have <= SMALL || bytes > have / 2)) return p;
    void *q = malloc(bytes);
    if (!q) return 0;
    memcpy(q, p, have < bytes ? have : bytes);
    free(p);
    return q;
}

/* ---- Strings ---------------------------------------------------------- */

int memcmp(const void *a, const void *b, size_t n)
{
    const unsigned char *x = a, *y = b;
    for (; n; n--, x++, y++) if (*x != *y) return *x - *y;
    return 0;
}
void *memchr(const void *s, int c, size_t n)
{
    const unsigned char *p = s;
    for (; n; n--, p++) if (*p == (unsigned char)c) return (void *)p;
    return 0;
}
size_t strlen(const char *s) { const char *p = s; while (*p) p++; return (size_t)(p - s); }
size_t strnlen(const char *s, size_t n) { size_t i = 0; while (i < n && s[i]) i++; return i; }
int strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}
int strncmp(const char *a, const char *b, size_t n)
{
    for (; n; n--, a++, b++) {
        if (*a != *b) return (unsigned char)*a - (unsigned char)*b;
        if (!*a) break;
    }
    return 0;
}
int strcasecmp(const char *a, const char *b)
{
    while (*a && tolower((unsigned char)*a) == tolower((unsigned char)*b)) { a++; b++; }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}
int strncasecmp(const char *a, const char *b, size_t n)
{
    for (; n; n--, a++, b++) {
        int x = tolower((unsigned char)*a), y = tolower((unsigned char)*b);
        if (x != y) return x - y;
        if (!x) break;
    }
    return 0;
}
char *strcpy(char *d, const char *s) { char *r = d; while ((*d++ = *s++)) {} return r; }
char *strncpy(char *d, const char *s, size_t n)
{
    size_t i = 0;
    for (; i < n && s[i]; i++) d[i] = s[i];
    for (; i < n; i++) d[i] = 0;
    return d;
}
char *strcat(char *d, const char *s) { strcpy(d + strlen(d), s); return d; }
char *strncat(char *d, const char *s, size_t n)
{
    char *e = d + strlen(d);
    while (n-- && *s) *e++ = *s++;
    *e = 0;
    return d;
}
char *strchr(const char *s, int c)
{
    for (;; s++) {
        if (*s == (char)c) return (char *)s;
        if (!*s) return 0;
    }
}
char *strrchr(const char *s, int c)
{
    const char *last = 0;
    for (;; s++) {
        if (*s == (char)c) last = s;
        if (!*s) return (char *)last;
    }
}
char *strstr(const char *h, const char *n)
{
    size_t len = strlen(n);
    if (!len) return (char *)h;
    for (; *h; h++) if (*h == *n && !strncmp(h, n, len)) return (char *)h;
    return 0;
}
size_t strspn(const char *s, const char *set)
{
    size_t i = 0;
    while (s[i] && strchr(set, s[i])) i++;
    return i;
}
size_t strcspn(const char *s, const char *set)
{
    size_t i = 0;
    while (s[i] && !strchr(set, s[i])) i++;
    return i;
}
char *strtok(char *s, const char *set)
{
    static char *next;
    if (!s) s = next;
    if (!s) return 0;
    s += strspn(s, set);
    if (!*s) { next = 0; return 0; }
    char *end = s + strcspn(s, set);
    if (*end) *end++ = 0;
    else end = 0;
    next = end;
    return s;
}
char *strndup(const char *s, size_t n)
{
    n = strnlen(s, n);
    char *d = malloc(n + 1);
    if (d) { memcpy(d, s, n); d[n] = 0; }
    return d;
}
char *strdup(const char *s) { return strndup(s, (size_t)-1 >> 1); }

char *strerror(int e)
{
    switch (e) {
    case 0: return "Success";
    case EPERM: return "Operation not permitted";
    case ENOENT: return "No such file or directory";
    case EIO: return "Input/output error";
    case EBADF: return "Bad file descriptor";
    case EAGAIN: return "Resource temporarily unavailable";
    case ENOMEM: return "Not enough memory";
    case EACCES: return "Permission denied";
    case EBUSY: return "Device or resource busy";
    case EEXIST: return "File exists";
    case ENOTDIR: return "Not a directory";
    case EISDIR: return "Is a directory";
    case EINVAL: return "Invalid argument";
    case EMFILE: return "Too many open files";
    case ENOSPC: return "No space left on device";
    case EROFS: return "Read-only file system";
    case ERANGE: return "Result too large";
    case ENOSYS: return "Not supported on focOS";
    case ENOTEMPTY: return "Directory not empty";
    case ETIMEDOUT: return "Timed out";
    default: return "Unknown error";
    }
}

int abs(int x) { return x < 0 ? -x : x; }
long labs(long x) { return x < 0 ? -x : x; }
long long llabs(long long x) { return x < 0 ? -x : x; }

static unsigned long rand_state = 1;
int rand(void)
{
    rand_state = rand_state * 1103515245ul + 12345ul;
    return (int)((rand_state >> 1) & RAND_MAX);
}
void srand(unsigned seed) { rand_state = seed; }

void qsort(void *base, size_t n, size_t size, int (*cmp)(const void *, const void *))
{
    /* Insertion sort. Lists here are short. */
    char *a = base, *tmp = malloc(size);
    if (!tmp) return;
    for (size_t i = 1; i < n; i++) {
        memcpy(tmp, a + i * size, size);
        size_t j = i;
        for (; j && cmp(a + (j - 1) * size, tmp) > 0; j--)
            memcpy(a + j * size, a + (j - 1) * size, size);
        memcpy(a + j * size, tmp, size);
    }
    free(tmp);
}

/* ---- Threads ---------------------------------------------------------- */

enum { IDLE, RUNNING, DONE };
struct am_focos_thread {
    ExecTask task;
    size_t stack;
    struct am_focos_thread *next;
    void *(*entry)(void *);
    void *argument, *result;
    volatile int state;
    int detached, error;
    /* DOS handles belong to the task that opened them. */
    struct open_file *descriptors;
    int descriptor_count;
    jmp_buf leave;
    const void *values[PTHREAD_KEYS_MAX];
};
static struct am_focos_thread main_thread, *threads = &main_thread;
static void (*destructors[PTHREAD_KEYS_MAX])(void *);
static volatile unsigned keys;

static struct am_focos_thread *find_thread(ExecTask task)
{
    for (struct am_focos_thread *t = threads; t; t = t->next)
        if (t->task == task) return t;
    return 0;
}

pthread_t pthread_self(void)
{
    ExecTask task = exec_self();
    struct am_focos_thread *t = find_thread(task);
    if (t) return t;
    /* A task that the program started without pthreads. */
    t = calloc(1, sizeof *t);
    if (!t) return &main_thread;
    t->task = task;
    t->state = RUNNING;
    lock_all();
    t->next = threads;
    threads = t;
    unlock_all();
    return t;
}
int pthread_equal(pthread_t a, pthread_t b) { return a == b; }

int *__errno_location(void) { return &pthread_self()->error; }

static void end_values(struct am_focos_thread *t)
{
    for (unsigned round = 0; round < 4; round++) {
        int again = 0;
        for (unsigned k = 0; k < keys; k++) {
            void *v = (void *)t->values[k];
            if (v && destructors[k]) {
                t->values[k] = 0;
                destructors[k](v);
                again = 1;
            }
        }
        if (!again) break;
    }
    memset(t->values, 0, sizeof t->values);
}

static int thread_task(void *argument)
{
    struct am_focos_thread *t = argument;
    for (;;) {
        if (!setjmp(t->leave)) t->result = t->entry(t->argument);
        end_values(t);
        /* Joined or detached threads are free for the next create. */
        __atomic_store_n(&t->state, t->detached ? IDLE : DONE, __ATOMIC_RELEASE);
        unsigned tries = 0;
        while (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) != RUNNING) {
            if (exec_cancelled()) return 0;
            back_off(&tries);
        }
    }
}

int pthread_create(pthread_t *out, const pthread_attr_t *attr, void *(*entry)(void *), void *argument)
{
    struct am_focos_thread *t = 0;
    size_t stack = attr && attr->stacksize ? attr->stacksize : AM_FOCOS_THREAD_STACK;
    if (stack > EXEC_STACK_MAX) return EINVAL;
    lock_all();
    /* A parked thread is reused only when its stack is big enough. */
    for (struct am_focos_thread *f = threads; f; f = f->next)
        if (f != &main_thread && f->entry && f->state == IDLE && f->stack >= stack) { t = f; break; }
    if (t) {
        t->entry = entry;
        t->argument = argument;
        t->detached = attr && attr->detached;
        __atomic_store_n(&t->state, RUNNING, __ATOMIC_RELEASE);
    }
    unlock_all();
    if (!t) {
        t = calloc(1, sizeof *t);
        if (!t) return EAGAIN;
        t->entry = entry;
        t->argument = argument;
        t->detached = attr && attr->detached;
        t->state = RUNNING;
        t->stack = stack;
        lock_all();
        int rc = exec_spawn_stack(thread_task, t, (uint32_t)stack, &t->task);
        if (!rc) {
            t->next = threads;
            threads = t;
        }
        unlock_all();
        if (rc) { free(t); return EAGAIN; }
    }
    *out = t;
    return 0;
}

int pthread_join(pthread_t t, void **result)
{
    if (!t || t == pthread_self()) return EINVAL;
    unsigned tries = 0;
    while (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == RUNNING) back_off(&tries);
    if (result) *result = t->result;
    __atomic_store_n(&t->state, IDLE, __ATOMIC_RELEASE);
    return 0;
}

int pthread_detach(pthread_t t)
{
    lock_all();
    t->detached = 1;
    if (t->state == DONE) t->state = IDLE;
    unlock_all();
    return 0;
}

void pthread_exit(void *result)
{
    struct am_focos_thread *t = pthread_self();
    t->result = result;
    if (t == &main_thread) exit(0);
    longjmp(t->leave, 1);
}

/* Exec rounds a small stack up to its default. */
int pthread_attr_init(pthread_attr_t *a) { a->stacksize = 0; a->detached = 0; return 0; }
int pthread_attr_destroy(pthread_attr_t *a) { (void)a; return 0; }
int pthread_attr_setstacksize(pthread_attr_t *a, size_t size)
{
    if (!size || size > EXEC_STACK_MAX) return EINVAL;
    a->stacksize = size;
    return 0;
}
int pthread_attr_getstacksize(const pthread_attr_t *a, size_t *size) { *size = a->stacksize ? a->stacksize : AM_FOCOS_THREAD_STACK; return 0; }
int pthread_attr_setdetachstate(pthread_attr_t *a, int state) { a->detached = state == PTHREAD_CREATE_DETACHED; return 0; }

int pthread_mutexattr_init(pthread_mutexattr_t *a) { a->type = 0; return 0; }
int pthread_mutexattr_destroy(pthread_mutexattr_t *a) { (void)a; return 0; }
int pthread_mutexattr_settype(pthread_mutexattr_t *a, int type) { a->type = type; return 0; }
int pthread_mutex_init(pthread_mutex_t *m, const pthread_mutexattr_t *a)
{
    m->owner = 0;
    m->count = 0;
    m->type = a ? a->type : 0;
    return 0;
}
int pthread_mutex_destroy(pthread_mutex_t *m) { (void)m; return 0; }

/* Owners are the task plus one, so that zero means free. */
int pthread_mutex_trylock(pthread_mutex_t *m)
{
    unsigned me = exec_self() + 1;
    if (take_word(&m->owner, 0, me)) { m->count = 1; return 0; }
    if (m->owner == me && m->type == PTHREAD_MUTEX_RECURSIVE) { m->count++; return 0; }
    return EBUSY;
}
int pthread_mutex_lock(pthread_mutex_t *m)
{
    unsigned tries = 0, me = exec_self() + 1;
    if (m->owner == me && m->type != PTHREAD_MUTEX_RECURSIVE) return EDEADLK;
    while (pthread_mutex_trylock(m)) back_off(&tries);
    return 0;
}
int pthread_mutex_unlock(pthread_mutex_t *m)
{
    if (m->owner != exec_self() + 1) return EPERM;
    if (--m->count) return 0;
    __atomic_store_n(&m->owner, 0, __ATOMIC_RELEASE);
    return 0;
}

int pthread_cond_init(pthread_cond_t *c, const pthread_condattr_t *a) { (void)a; c->seq = 0; return 0; }
int pthread_cond_destroy(pthread_cond_t *c) { (void)c; return 0; }
int pthread_cond_signal(pthread_cond_t *c) { __atomic_add_fetch(&c->seq, 1, __ATOMIC_RELEASE); return 0; }
int pthread_cond_broadcast(pthread_cond_t *c) { return pthread_cond_signal(c); }

static uint32_t ticks_per_second(void)
{
    static uint32_t rate;
    if (!rate) {
        ExecStats s;
        rate = !exec_stats(&s) && s.ticks_per_second ? s.ticks_per_second : 50;
    }
    return rate;
}

int pthread_cond_timedwait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *until)
{
    unsigned seq = __atomic_load_n(&c->seq, __ATOMIC_ACQUIRE), tries = 0, count = m->count;
    int rc = 0;
    m->count = 1;
    pthread_mutex_unlock(m);
    while (__atomic_load_n(&c->seq, __ATOMIC_ACQUIRE) == seq) {
        if (until) {
            struct timespec now;
            clock_gettime(CLOCK_REALTIME, &now);
            if (now.tv_sec > until->tv_sec ||
                (now.tv_sec == until->tv_sec && now.tv_nsec >= until->tv_nsec)) {
                rc = ETIMEDOUT;
                break;
            }
        }
        if (exec_cancelled()) {
            /* Mailbox users can wait again after a spurious wakeup.
               Yield with the mutex released so the sender can post. */
            exec_yield();
            break;
        }
        back_off(&tries);
    }
    pthread_mutex_lock(m);
    m->count = count;
    return rc;
}
int pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m) { return pthread_cond_timedwait(c, m, 0); }

int pthread_key_create(pthread_key_t *key, void (*destructor)(void *))
{
    unsigned k = __atomic_fetch_add(&keys, 1, __ATOMIC_ACQ_REL);
    if (k >= PTHREAD_KEYS_MAX) return EAGAIN;
    destructors[k] = destructor;
    *key = k;
    return 0;
}
int pthread_key_delete(pthread_key_t key) { destructors[key] = 0; return 0; }
void *pthread_getspecific(pthread_key_t key) { return (void *)pthread_self()->values[key]; }
int pthread_setspecific(pthread_key_t key, const void *value)
{
    pthread_self()->values[key] = value;
    return 0;
}

int pthread_once(pthread_once_t *once, void (*run)(void))
{
    if (take_word((volatile unsigned *)&once->state, 0, 1)) {
        run();
        __atomic_store_n(&once->state, 2, __ATOMIC_RELEASE);
        return 0;
    }
    unsigned tries = 0;
    while (__atomic_load_n(&once->state, __ATOMIC_ACQUIRE) != 2) back_off(&tries);
    return 0;
}
int sched_yield(void) { exec_yield(); return 0; }

/* ---- setjmp ----------------------------------------------------------- */

#ifdef __aarch64__
__asm__(
    ".text\n"
    ".globl setjmp\n"
    "setjmp:\n"
    "stp x19, x20, [x0, #0]\n"
    "stp x21, x22, [x0, #16]\n"
    "stp x23, x24, [x0, #32]\n"
    "stp x25, x26, [x0, #48]\n"
    "stp x27, x28, [x0, #64]\n"
    "stp x29, x30, [x0, #80]\n"
    "stp d8, d9, [x0, #104]\n"
    "stp d10, d11, [x0, #120]\n"
    "stp d12, d13, [x0, #136]\n"
    "stp d14, d15, [x0, #152]\n"
    "mov x2, sp\n"
    "str x2, [x0, #96]\n"
    "mov w0, wzr\n"
    "ret\n"
    ".globl longjmp\n"
    "longjmp:\n"
    "ldp x19, x20, [x0, #0]\n"
    "ldp x21, x22, [x0, #16]\n"
    "ldp x23, x24, [x0, #32]\n"
    "ldp x25, x26, [x0, #48]\n"
    "ldp x27, x28, [x0, #64]\n"
    "ldp x29, x30, [x0, #80]\n"
    "ldp d8, d9, [x0, #104]\n"
    "ldp d10, d11, [x0, #120]\n"
    "ldp d12, d13, [x0, #136]\n"
    "ldp d14, d15, [x0, #152]\n"
    "ldr x2, [x0, #96]\n"
    "mov sp, x2\n"
    "cmp w1, #0\n"
    "csinc w0, w1, wzr, ne\n"
    "ret\n");
#else
__asm__(
    "    .text\n"
    "    .globl setjmp\n"
    "    .type setjmp,@function\n"
    "setjmp:\n"
    "    move.l 4(%sp),%a0\n"
    "    movem.l %d2-%d7/%a2-%a7,(%a0)\n"
    "    move.l (%sp),48(%a0)\n"
    "    moveq #0,%d0\n"
    "    rts\n"
    "    .globl longjmp\n"
    "    .type longjmp,@function\n"
    "longjmp:\n"
    "    move.l 4(%sp),%a0\n"
    "    move.l 8(%sp),%d0\n"
    "    bne.s 1f\n"
    "    moveq #1,%d0\n"
    "1:  movem.l (%a0),%d2-%d7/%a2-%a7\n"
    "    move.l 48(%a0),(%sp)\n"
    "    rts\n");

#endif

/* ---- Time ------------------------------------------------------------- */

long timezone;
int daylight;
void tzset(void) {}

int clock_gettime(clockid_t clock, struct timespec *ts)
{
    uint32_t t = exec_ticks(), rate = ticks_per_second();
    ts->tv_sec = (time_t)(t / rate);
    int64_t utc;
    if (clock == CLOCK_REALTIME && !exec_unix_time(&utc)) ts->tv_sec = (time_t)utc;
    ts->tv_nsec = (long)((uint64_t)(t % rate) * 1000000000u / rate);
    return 0;
}
int gettimeofday(struct timeval *tv, void *zone)
{
    struct timespec ts;
    (void)zone;
    clock_gettime(CLOCK_REALTIME, &ts);
    tv->tv_sec = ts.tv_sec;
    tv->tv_usec = ts.tv_nsec / 1000;
    return 0;
}
time_t time(time_t *out)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    if (out) *out = ts.tv_sec;
    return ts.tv_sec;
}
clock_t clock(void) { return (clock_t)((uint64_t)exec_ticks() * CLOCKS_PER_SEC / ticks_per_second()); }
double difftime(time_t a, time_t b) { return (double)(a - b); }

int nanosleep(const struct timespec *req, struct timespec *rem)
{
    uint32_t rate = ticks_per_second();
    uint64_t ticks = (uint64_t)req->tv_sec * rate + ((uint64_t)req->tv_nsec * rate + 999999999u) / 1000000000u;
    if (rem) rem->tv_sec = rem->tv_nsec = 0;
    if (!ticks) { exec_yield(); return 0; }
    if (nap(ticks > 0xffffffu ? 0xffffffu : (uint32_t)ticks) == EXEC_CANCELLED) { errno = EINTR; return -1; }
    return 0;
}
unsigned sleep(unsigned s) { struct timespec t = { (time_t)s, 0 }; nanosleep(&t, 0); return 0; }
int usleep(unsigned long us) { struct timespec t = { (time_t)(us / 1000000), (long)(us % 1000000) * 1000 }; return nanosleep(&t, 0); }

/* Days from 1970-01-01 to a date and back (Howard Hinnant's algorithms). */
static long days_from_civil(long y, unsigned m, unsigned d)
{
    y -= m <= 2;
    long era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (long)doe - 719468;
}
struct tm *gmtime_r(const time_t *t, struct tm *tm)
{
    long s = (long)*t, days = s / 86400, rem = s % 86400;
    if (rem < 0) { rem += 86400; days--; }
    tm->tm_hour = (int)(rem / 3600);
    tm->tm_min = (int)(rem % 3600 / 60);
    tm->tm_sec = (int)(rem % 60);
    tm->tm_wday = (int)((days % 7 + 11) % 7);
    long z = days + 719468, era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long y = (long)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153, d = doy - (153 * mp + 2) / 5 + 1;
    unsigned m = mp < 10 ? mp + 3 : mp - 9;
    y += m <= 2;
    tm->tm_year = (int)(y - 1900);
    tm->tm_mon = (int)m - 1;
    tm->tm_mday = (int)d;
    tm->tm_yday = (int)(days - days_from_civil(y, 1, 1));
    tm->tm_isdst = 0;
    tm->tm_gmtoff = 0;
    tm->tm_zone = "UTC";
    return tm;
}
struct tm *gmtime(const time_t *t) { static struct tm tm; return gmtime_r(t, &tm); }
struct tm *localtime_r(const time_t *t, struct tm *tm) { return gmtime_r(t, tm); }
struct tm *localtime(const time_t *t) { return gmtime(t); }
time_t timegm(struct tm *tm)
{
    long y = tm->tm_year + 1900L + tm->tm_mon / 12;
    int mon = tm->tm_mon % 12;
    if (mon < 0) { mon += 12; y--; }
    long days = days_from_civil(y, (unsigned)mon + 1, 1) + tm->tm_mday - 1;
    time_t t = (time_t)(days * 86400 + tm->tm_hour * 3600L + tm->tm_min * 60L + tm->tm_sec);
    gmtime_r(&t, tm);
    return t;
}
time_t mktime(struct tm *tm) { return timegm(tm); }

/* ---- Maths ------------------------------------------------------------ */

typedef union { double d; uint64_t u; } bits;
static double from_bits(uint64_t u) { bits b; b.u = u; return b.d; }
static uint64_t to_bits(double d) { bits b; b.d = d; return b.u; }

double fabs(double x) { return from_bits(to_bits(x) & ~(1ull << 63)); }
float fabsf(float x) { return (float)fabs(x); }
double frexp(double x, int *e)
{
    uint64_t u = to_bits(x);
    int ex = (int)(u >> 52 & 0x7ff);
    if (!ex) {
        if (x == 0) { *e = 0; return x; }
        x *= 18014398509481984.0; /* 2^54 */
        u = to_bits(x);
        ex = (int)(u >> 52 & 0x7ff) - 54;
    } else if (ex == 0x7ff) { *e = 0; return x; }
    *e = ex - 1022;
    return from_bits((u & ~(0x7ffull << 52)) | (1022ull << 52));
}
double ldexp(double x, int e)
{
    while (e > 1000) { x *= 1.0715086071862673e301; e -= 1000; }
    while (e < -1000) { x *= 9.332636185032189e-302; e += 1000; }
    int half = e / 2;
    return x * from_bits((uint64_t)(1023 + half) << 52) * from_bits((uint64_t)(1023 + e - half) << 52);
}
double trunc(double x)
{
    if (fabs(x) >= 4503599627370496.0 || x != x) return x;
    return (double)(long long)x;
}
double floor(double x) { double t = trunc(x); return t > x ? t - 1 : t; }
double ceil(double x) { double t = trunc(x); return t < x ? t + 1 : t; }
double round(double x) { return x < 0 ? -floor(-x + 0.5) : floor(x + 0.5); }
float floorf(float x) { return (float)floor(x); }
float ceilf(float x) { return (float)ceil(x); }
float roundf(float x) { return (float)round(x); }
long lround(double x) { return (long)round(x); }
long long llround(double x) { return (long long)round(x); }
double modf(double x, double *i) { *i = trunc(x); return x - *i; }
double fmod(double x, double y)
{
    if (y == 0 || x != x || y != y) return 0.0 / 0.0;
    double q = trunc(x / y), r = x - q * y;
    if (fabs(r) >= fabs(y)) r = fmod(r, y);
    return r;
}
float fmodf(float x, float y) { return (float)fmod(x, y); }

double sqrt(double x)
{
    if (x <= 0 || x != x || x > 1.7976931348623157e308) return x < 0 ? 0.0 / 0.0 : x;
    int e;
    double m = frexp(x, &e);
    if (e & 1) { m *= 2; e--; }
    double r = ldexp(0.5 + 0.5 * m, e / 2);
    for (int i = 0; i < 6; i++) r = 0.5 * (r + x / r);
    return r;
}
float sqrtf(float x) { return (float)sqrt(x); }
double hypot(double x, double y) { return sqrt(x * x + y * y); }

static const double LN2 = 0.69314718055994530942;
double exp(double x)
{
    if (x != x) return x;
    if (x > 709.8) return 1.0 / 0.0;
    if (x < -745.2) return 0;
    double k = round(x / LN2), r = x - k * 0.6931471803691238 - k * 1.9082149292705877e-10;
    double term = 1, sum = 1;
    for (int i = 1; i < 18; i++) { term *= r / i; sum += term; }
    return ldexp(sum, (int)k);
}
double log(double x)
{
    if (x < 0 || x != x) return 0.0 / 0.0;
    if (x == 0) return -1.0 / 0.0;
    if (x > 1.7976931348623157e308) return x;
    int e;
    double m = frexp(x, &e);
    if (m < 0.70710678118654752) { m *= 2; e--; }
    double z = (m - 1) / (m + 1), z2 = z * z, term = z, sum = 0;
    for (int i = 1; i < 40; i += 2) { sum += term / i; term *= z2; }
    return 2 * sum + e * LN2;
}
double log10(double x) { return log(x) / 2.30258509299404568402; }
double log2(double x) { return log(x) / LN2; }
double pow(double x, double y)
{
    if (y == 0) return 1;
    if (x != x || y != y) return 0.0 / 0.0;
    if (y == trunc(y) && fabs(y) < 2147483648.0) {
        long long n = (long long)y;
        double r = 1, b = x;
        unsigned long long k = n < 0 ? -(unsigned long long)n : (unsigned long long)n;
        for (; k; k >>= 1, b *= b) if (k & 1) r *= b;
        return n < 0 ? 1 / r : r;
    }
    if (x < 0) return 0.0 / 0.0;
    if (x == 0) return y > 0 ? 0 : 1.0 / 0.0;
    return exp(y * log(x));
}
double cbrt(double x) { return x < 0 ? -pow(-x, 1.0 / 3) : pow(x, 1.0 / 3); }
double sinh(double x) { double e = exp(x); return (e - 1 / e) / 2; }
double cosh(double x) { double e = exp(x); return (e + 1 / e) / 2; }
double tanh(double x)
{
    if (x > 20) return 1;
    if (x < -20) return -1;
    double e = exp(2 * x);
    return (e - 1) / (e + 1);
}

/* Sine and cosine of |r| <= pi/4. */
static double sin_part(double r)
{
    double r2 = r * r, term = r, sum = r;
    for (int i = 2; i < 22; i += 2) { term *= -r2 / (i * (i + 1)); sum += term; }
    return sum;
}
static double cos_part(double r)
{
    double r2 = r * r, term = 1, sum = 1;
    for (int i = 1; i < 21; i += 2) { term *= -r2 / (i * (i + 1)); sum += term; }
    return sum;
}
/* x = k pi/2 + r with |r| <= pi/4. Returns the quadrant k mod 4. */
static int reduce(double x, double *r)
{
    double k = round(x / 1.57079632679489661923);
    *r = x - k * 1.5707963267341256 - k * 6.077100506506192e-11;
    return (int)((long long)fmod(k, 4.0) & 3);
}
double sin(double x)
{
    if (x != x || fabs(x) > 1e15) return 0.0 / 0.0;
    double r;
    switch (reduce(x, &r)) {
    case 0: return sin_part(r);
    case 1: return cos_part(r);
    case 2: return -sin_part(r);
    default: return -cos_part(r);
    }
}
double cos(double x)
{
    if (x != x || fabs(x) > 1e15) return 0.0 / 0.0;
    double r;
    switch (reduce(x, &r)) {
    case 0: return cos_part(r);
    case 1: return -sin_part(r);
    case 2: return -cos_part(r);
    default: return sin_part(r);
    }
}
double tan(double x) { return sin(x) / cos(x); }
float sinf(float x) { return (float)sin(x); }
float cosf(float x) { return (float)cos(x); }
float tanf(float x) { return (float)tan(x); }

double atan(double x)
{
    if (x != x) return x;
    if (x < 0) return -atan(-x);
    if (x > 1) return 1.57079632679489661923 - atan(1 / x);
    if (x > 0.26794919243112270) /* tan(pi/12) */
        return 0.52359877559829887308 + atan((x * 1.73205080756887729 - 1) / (1.73205080756887729 + x));
    double x2 = x * x, term = x, sum = 0;
    for (int i = 1; i < 40; i += 2) { sum += term / i; term *= -x2; }
    return sum;
}
double atan2(double y, double x)
{
    if (x > 0) return atan(y / x);
    if (x < 0) return y < 0 ? atan(y / x) - 3.14159265358979323846 : atan(y / x) + 3.14159265358979323846;
    return y > 0 ? 1.57079632679489661923 : y < 0 ? -1.57079632679489661923 : 0;
}
float atan2f(float y, float x) { return (float)atan2(y, x); }
double asin(double x) { return fabs(x) > 1 ? 0.0 / 0.0 : atan2(x, sqrt(1 - x * x)); }
double acos(double x) { return fabs(x) > 1 ? 0.0 / 0.0 : atan2(sqrt(1 - x * x), x); }
float powf(float x, float y) { return (float)pow(x, y); }
float expf(float x) { return (float)exp(x); }
float logf(float x) { return (float)log(x); }

/* ---- Numbers from text ------------------------------------------------ */

static unsigned long long parse_unsigned(const char *s, char **end, int base, int *negative, int *overflow)
{
    const char *p = s;
    while (isspace((unsigned char)*p)) p++;
    *negative = 0;
    *overflow = 0;
    if (*p == '-' || *p == '+') *negative = *p++ == '-';
    if ((base == 0 || base == 16) && p[0] == '0' && (p[1] | 32) == 'x' && isxdigit((unsigned char)p[2])) { p += 2; base = 16; }
    else if (base == 0) base = *p == '0' ? 8 : 10;
    unsigned long long v = 0;
    const char *digits = p;
    for (;; p++) {
        int c = *p, d = isdigit(c) ? c - '0' : isalpha(c) ? (c | 32) - 'a' + 10 : 99;
        if (d >= base) break;
        if (v > (ULLONG_MAX - (unsigned)d) / (unsigned)base) *overflow = 1;
        v = v * (unsigned)base + (unsigned)d;
    }
    if (end) *end = (char *)(p == digits ? s : p);
    return v;
}
long long strtoll(const char *s, char **end, int base)
{
    int neg, over;
    unsigned long long v = parse_unsigned(s, end, base, &neg, &over);
    if (over || v > (unsigned long long)LLONG_MAX + neg) { errno = ERANGE; return neg ? LLONG_MIN : LLONG_MAX; }
    return neg ? -(long long)v : (long long)v;
}
unsigned long long strtoull(const char *s, char **end, int base)
{
    int neg, over;
    unsigned long long v = parse_unsigned(s, end, base, &neg, &over);
    if (over) { errno = ERANGE; return ULLONG_MAX; }
    return neg ? -v : v;
}
long strtol(const char *s, char **end, int base)
{
    long long v = strtoll(s, end, base);
    if (v > LONG_MAX) { errno = ERANGE; return LONG_MAX; }
    if (v < LONG_MIN) { errno = ERANGE; return LONG_MIN; }
    return (long)v;
}
unsigned long strtoul(const char *s, char **end, int base)
{
    unsigned long long v = strtoull(s, end, base);
    if (v > ULONG_MAX && v < -(unsigned long long)ULONG_MAX) { errno = ERANGE; return ULONG_MAX; }
    return (unsigned long)v;
}
int atoi(const char *s) { return (int)strtol(s, 0, 10); }
long atol(const char *s) { return strtol(s, 0, 10); }

/* 10^n, accurate to the last bit for the usual range. */
static double power10(int n)
{
    static const double big[] = { 1e1, 1e2, 1e4, 1e8, 1e16, 1e32, 1e64, 1e128, 1e256 };
    double r = 1;
    unsigned k = (unsigned)(n < 0 ? -n : n);
    if (k > 511) return n < 0 ? 0 : 1.0 / 0.0;
    for (int i = 0; k; i++, k >>= 1) if (k & 1) r *= big[i];
    return n < 0 ? 1 / r : r;
}

double strtod(const char *s, char **end)
{
    const char *p = s;
    while (isspace((unsigned char)*p)) p++;
    int neg = 0;
    if (*p == '-' || *p == '+') neg = *p++ == '-';
    if (!strncasecmp(p, "inf", 3)) {
        p += strncasecmp(p, "infinity", 8) ? 3 : 8;
        if (end) *end = (char *)p;
        return neg ? -1.0 / 0.0 : 1.0 / 0.0;
    }
    if (!strncasecmp(p, "nan", 3)) {
        if (end) *end = (char *)(p + 3);
        return 0.0 / 0.0;
    }
    unsigned long long m = 0;
    int digits = 0, scale = 0, any = 0;
    for (; isdigit((unsigned char)*p); p++, any = 1) {
        if (digits < 19) { m = m * 10 + (unsigned)(*p - '0'); if (m) digits++; }
        else scale++;
    }
    if (*p == '.') {
        p++;
        for (; isdigit((unsigned char)*p); p++, any = 1)
            if (digits < 19) { m = m * 10 + (unsigned)(*p - '0'); if (m) digits++; scale--; }
    }
    if (!any) {
        if (end) *end = (char *)s;
        return 0;
    }
    if ((*p | 32) == 'e') {
        const char *q = p + 1;
        int eneg = 0, e = 0;
        if (*q == '-' || *q == '+') eneg = *q++ == '-';
        if (isdigit((unsigned char)*q)) {
            for (; isdigit((unsigned char)*q); q++) if (e < 10000) e = e * 10 + (*q - '0');
            scale += eneg ? -e : e;
            p = q;
        }
    }
    if (end) *end = (char *)p;
    double v = (double)m;
    if (scale < -300) { v *= power10(-300); scale += 300; }
    v = scale < 0 ? v / power10(-scale) : v * power10(scale);
    return neg ? -v : v;
}
float strtof(const char *s, char **end) { return (float)strtod(s, end); }
double atof(const char *s) { return strtod(s, 0); }

/* ---- Formatting ------------------------------------------------------- */

typedef struct {
    char *buffer;
    size_t size, length;      /* Length counts every byte, even those cut off */
    FILE *file;
} sink;
static void put_bytes(sink *o, const char *p, size_t n);

/* Up to 17 significant digits of v > 0 and the exponent of the first. */
static int decimal(double v, int count, char *out, int *exponent)
{
    int e = 0;
    if (v >= 10) {
        int k = (int)(log10(v));
        v /= power10(k);
        e = k;
    } else if (v < 1) {
        int k = (int)(-log10(v)) + 1;
        v *= power10(k);
        e = -k;
    }
    while (v >= 10) { v /= 10; e++; }
    while (v < 1) { v *= 10; e--; }
    unsigned long long m = (unsigned long long)(v * power10(count - 1) + 0.5);
    unsigned long long limit = 1;
    for (int i = 0; i < count; i++) limit *= 10;
    if (m >= limit) { m /= 10; e++; }
    for (int i = count - 1; i >= 0; i--) { out[i] = (char)('0' + m % 10); m /= 10; }
    *exponent = e;
    return count;
}

enum { LEFT = 1, PLUS = 2, SPACE = 4, ALT = 8, ZERO = 16 };
static void pad(sink *o, int n, char c) { while (n-- > 0) put_bytes(o, &c, 1); }
static void field(sink *o, const char *sign, const char *body, size_t n, int width, int flags)
{
    int len = (int)(strlen(sign) + n);
    if (!(flags & LEFT) && !(flags & ZERO)) pad(o, width - len, ' ');
    put_bytes(o, sign, strlen(sign));
    if (!(flags & LEFT) && (flags & ZERO)) pad(o, width - len, '0');
    put_bytes(o, body, n);
    if (flags & LEFT) pad(o, width - len, ' ');
}

static void format_double(sink *o, double v, int conv, int prec, int width, int flags)
{
    char out[400], digits[20];
    const char *sign = to_bits(v) >> 63 ? "-" : flags & PLUS ? "+" : flags & SPACE ? " " : "";
    int upper = isupper(conv), n = 0;
    v = fabs(v);
    if (v != v || v > 1.7976931348623157e308) {
        const char *word = v != v ? (upper ? "NAN" : "nan") : (upper ? "INF" : "inf");
        field(o, sign, word, 3, width, flags & ~ZERO);
        return;
    }
    if (prec < 0) prec = 6;
    conv |= 32;
    int e = 0, count;
    if (conv == 'g') {
        if (!prec) prec = 1;
        count = prec > 17 ? 17 : prec;
        if (v) decimal(v, count, digits, &e);
        else { memset(digits, '0', (size_t)count); e = 0; }
        conv = e < -4 || e >= prec ? 'e' : 'f';
        prec = conv == 'e' ? prec - 1 : prec - 1 - e;
        if (!(flags & ALT)) {
            /* Leave out trailing zeros. */
            int keep = count;
            while (keep > 1 && digits[keep - 1] == '0') keep--;
            int needed = conv == 'e' ? keep - 1 : keep - 1 - e;
            if (needed < prec) prec = needed < 0 ? 0 : needed;
        }
    }
    if (conv == 'e') {
        count = prec + 1 > 17 ? 17 : prec + 1;
        if (v) decimal(v, count, digits, &e);
        else { memset(digits, '0', (size_t)count); e = 0; }
        out[n++] = digits[0];
        if (prec || flags & ALT) out[n++] = '.';
        for (int i = 1; i <= prec; i++) out[n++] = i < count ? digits[i] : '0';
        out[n++] = upper ? 'E' : 'e';
        out[n++] = e < 0 ? '-' : '+';
        int a = e < 0 ? -e : e;
        if (a >= 100) out[n++] = (char)('0' + a / 100);
        out[n++] = (char)('0' + a / 10 % 10);
        out[n++] = (char)('0' + a % 10);
    } else {
        if (prec > 300) prec = 300;
        /* Digits at positions e .. -prec, as many as there are. */
        if (v) {
            int first;
            decimal(v, 1, digits, &first);
            count = first + 1 + prec;
            if (count > 17) count = 17;
            if (count < 1) {
                /* Everything rounds to zero or to one in the last place. */
                e = -prec - 1;
                digits[0] = v * power10(prec) >= 0.5 ? '1' : '0';
                if (digits[0] == '1') e = -prec;
                count = 1;
            } else decimal(v, count, digits, &e);
        } else { digits[0] = '0'; count = 1; e = 0; }
        int top = e > 0 ? e : 0;
        for (int i = top; i >= -prec; i--) {
            int at = e - i;
            out[n++] = at >= 0 && at < count ? digits[at] : '0';
            if (i == 0 && (prec || flags & ALT)) out[n++] = '.';
            if (n > (int)sizeof out - 8) break;
        }
    }
    field(o, sign, out, (size_t)n, width, flags);
}

static int format(sink *o, const char *f, va_list ap)
{
    for (; *f; f++) {
        if (*f != '%') {
            const char *s = f;
            while (f[1] && f[1] != '%') f++;
            put_bytes(o, s, (size_t)(f - s + 1));
            continue;
        }
        int flags = 0, width = 0, prec = -1, size = 0;
        for (;; f++) {
            char c = f[1];
            if (c == '-') flags |= LEFT;
            else if (c == '+') flags |= PLUS;
            else if (c == ' ') flags |= SPACE;
            else if (c == '#') flags |= ALT;
            else if (c == '0') flags |= ZERO;
            else break;
        }
        f++;
        if (*f == '*') { width = va_arg(ap, int); if (width < 0) { flags |= LEFT; width = -width; } f++; }
        else while (isdigit((unsigned char)*f)) width = width * 10 + *f++ - '0';
        if (*f == '.') {
            f++;
            prec = 0;
            if (*f == '*') { prec = va_arg(ap, int); f++; }
            else while (isdigit((unsigned char)*f)) prec = prec * 10 + *f++ - '0';
        }
        for (;; f++) {
            if (*f == 'h') size = size == -1 ? -2 : -1;
            else if (*f == 'l') size = size == 1 ? 2 : 1;
            else if (*f == 'z' || *f == 't') size = 1;
            else if (*f == 'j' || *f == 'q') size = 2;
            else if (*f == 'L') size = 3;
            else break;
        }
        char conv = *f, num[70];
        if (!conv) break;
        switch (conv) {
        case '%': put_bytes(o, "%", 1); break;
        case 'c': {
            char c = (char)va_arg(ap, int);
            field(o, "", &c, 1, width, flags & ~ZERO);
            break;
        }
        case 's': {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            size_t n = prec < 0 ? strlen(s) : strnlen(s, (size_t)prec);
            field(o, "", s, n, width, flags & ~ZERO);
            break;
        }
        case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': case 'p': {
            unsigned long long v;
            int negative = 0, base = conv == 'o' ? 8 : conv == 'x' || conv == 'X' || conv == 'p' ? 16 : 10;
            if (conv == 'p') { v = (uintptr_t)va_arg(ap, void *); flags |= ALT; }
            else if (conv == 'd' || conv == 'i') {
                long long s = size == 2 ? va_arg(ap, long long) : size == 1 ? va_arg(ap, long) : va_arg(ap, int);
                if (size == -1) s = (short)s;
                if (size == -2) s = (signed char)s;
                negative = s < 0;
                v = negative ? -(unsigned long long)s : (unsigned long long)s;
            } else {
                v = size == 2 ? va_arg(ap, unsigned long long) : size == 1 ? va_arg(ap, unsigned long) : va_arg(ap, unsigned);
                if (size == -1) v = (unsigned short)v;
                if (size == -2) v = (unsigned char)v;
            }
            const char *set = conv == 'X' ? "0123456789ABCDEF" : "0123456789abcdef";
            int n = sizeof num;
            if (v || prec) do { num[--n] = set[v % (unsigned)base]; v /= (unsigned)base; } while (v);
            while ((int)sizeof num - n < prec) num[--n] = '0';
            if (prec >= 0) flags &= ~ZERO;
            if (conv == 'o' && flags & ALT && num[n] != '0') num[--n] = '0';
            const char *sign = negative ? "-" : (conv == 'd' || conv == 'i') && flags & PLUS ? "+" :
                               (conv == 'd' || conv == 'i') && flags & SPACE ? " " :
                               base == 16 && flags & ALT ? (conv == 'X' ? "0X" : "0x") : "";
            field(o, sign, num + n, sizeof num - (size_t)n, width, flags);
            break;
        }
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G':
            /* Long doubles (%Lf) are not supported: nothing here uses them. */
            format_double(o, va_arg(ap, double), conv, prec, width, flags);
            break;
        case 'n': *va_arg(ap, int *) = (int)o->length; break;
        default: put_bytes(o, f - 1, 2); break;
        }
    }
    return (int)o->length;
}

int vsnprintf(char *buffer, size_t size, const char *f, va_list ap)
{
    sink o = { buffer, size, 0, 0 };
    format(&o, f, ap);
    if (size) buffer[o.length < size ? o.length : size - 1] = 0;
    return (int)o.length;
}
int vsprintf(char *buffer, const char *f, va_list ap) { return vsnprintf(buffer, (size_t)INT_MAX, f, ap); }
int snprintf(char *buffer, size_t size, const char *f, ...)
{
    va_list ap;
    va_start(ap, f);
    int n = vsnprintf(buffer, size, f, ap);
    va_end(ap);
    return n;
}
int sprintf(char *buffer, const char *f, ...)
{
    va_list ap;
    va_start(ap, f);
    int n = vsnprintf(buffer, (size_t)INT_MAX, f, ap);
    va_end(ap);
    return n;
}
int vfprintf(FILE *file, const char *f, va_list ap)
{
    sink o = { 0, 0, 0, file };
    return format(&o, f, ap);
}
int fprintf(FILE *file, const char *f, ...)
{
    va_list ap;
    va_start(ap, f);
    int n = vfprintf(file, f, ap);
    va_end(ap);
    return n;
}
int vprintf(const char *f, va_list ap) { return vfprintf(stdout, f, ap); }
int printf(const char *f, ...)
{
    va_list ap;
    va_start(ap, f);
    int n = vfprintf(stdout, f, ap);
    va_end(ap);
    return n;
}

/* ---- Scanning --------------------------------------------------------- */

int vsscanf(const char *s, const char *f, va_list ap)
{
    int done = 0;
    for (; *f; f++) {
        if (isspace((unsigned char)*f)) {
            while (isspace((unsigned char)*s)) s++;
            continue;
        }
        if (*f != '%' || f[1] == '%') {
            if (*f == '%') f++;
            if (*s != *f) break;
            s++;
            continue;
        }
        f++;
        int skip = *f == '*', size = 0, width = 0;
        if (skip) f++;
        while (isdigit((unsigned char)*f)) width = width * 10 + *f++ - '0';
        while (*f == 'l' || *f == 'h' || *f == 'z') size += *f++ == 'l';
        char conv = *f, *end;
        if (conv != 'c') while (isspace((unsigned char)*s)) s++;
        if (!*s) return done ? done : EOF;
        if (conv == 'd' || conv == 'i' || conv == 'u' || conv == 'x') {
            int base = conv == 'x' ? 16 : conv == 'i' ? 0 : 10;
            long long v = conv == 'u' ? (long long)strtoull(s, &end, base) : strtoll(s, &end, base);
            if (end == s) break;
            s = end;
            if (!skip) {
                if (size >= 2) *va_arg(ap, long long *) = v;
                else if (size == 1) *va_arg(ap, long *) = (long)v;
                else *va_arg(ap, int *) = (int)v;
                done++;
            }
        } else if (conv == 'f' || conv == 'e' || conv == 'g') {
            double v = strtod(s, &end);
            if (end == s) break;
            s = end;
            if (!skip) {
                if (size) *va_arg(ap, double *) = v;
                else *va_arg(ap, float *) = (float)v;
                done++;
            }
        } else if (conv == 's') {
            char *out = skip ? 0 : va_arg(ap, char *);
            int n = 0;
            while (*s && !isspace((unsigned char)*s) && (!width || n < width)) {
                if (out) out[n] = *s;
                n++;
                s++;
            }
            if (out) { out[n] = 0; done++; }
        } else if (conv == 'c') {
            char *out = skip ? 0 : va_arg(ap, char *);
            int n = width ? width : 1;
            for (int i = 0; i < n && *s; i++, s++) if (out) out[i] = *s;
            if (out) done++;
        } else break;
    }
    return done;
}
int sscanf(const char *s, const char *f, ...)
{
    va_list ap;
    va_start(ap, f);
    int n = vsscanf(s, f, ap);
    va_end(ap);
    return n;
}

/* ---- Files ------------------------------------------------------------ */

static char cwd[FOCOS_DOS_PATH] = "RAM:";

static int dos_errno(int rc)
{
    switch (rc) {
    case DOS_NOT_FOUND: return ENOENT;
    case DOS_EXISTS: return EEXIST;
    case DOS_READ_ONLY: return EROFS;
    case DOS_FULL: return ENOSPC;
    case DOS_BUSY: return EBUSY;
    case DOS_BAD_HANDLE: return EBADF;
    case DOS_NOT_DIR: return ENOTDIR;
    case DOS_IS_DIR: return EISDIR;
    case DOS_NOT_EMPTY: return ENOTEMPTY;
    case DOS_LIMIT: return EMFILE;
    case DOS_CANCELLED: return EINTR;
    case DOS_NO_MEMORY: return ENOMEM;
    case DOS_INVALID: return EINVAL;
    default: return EIO;
    }
}
static int fail(int rc) { errno = dos_errno(rc); return -1; }

/* A name relative to the current directory, as a full focOS path. */
static int full_path(const char *name, char *out)
{
    if (!am_focos_dos) return fail(DOS_OFFLINE);
    if (!name || !*name) return fail(DOS_NOT_FOUND);
    int rc = am_focos_dos->Path(cwd, name, out);
    return rc < 0 ? fail(rc) : 0;
}

/* Descriptors 0 to 2 are the standard streams. The others index files. */
typedef struct open_file {
    int handle, flags;
    uint32_t position, size;
    char path[FOCOS_DOS_PATH];
} open_file;
#define files (pthread_self()->descriptors)
#define file_count (pthread_self()->descriptor_count)

static open_file *file_of(int fd)
{
    if (fd < 3 || fd - 3 >= file_count || !files[fd - 3].handle) { errno = EBADF; return 0; }
    return files + fd - 3;
}

int open(const char *name, int flags, ...)
{
    char path[FOCOS_DOS_PATH];
    if (full_path(name, path)) return -1;
    DosInfo info;
    int found = am_focos_dos->Stat(path, &info) >= 0;
    if (found && info.directory && (flags & O_ACCMODE)) return fail(DOS_IS_DIR);
    if (found && (flags & O_CREAT) && (flags & O_EXCL)) return fail(DOS_EXISTS);
    unsigned mode = (flags & O_ACCMODE) == O_WRONLY ? DOS_WRITE :
                    (flags & O_ACCMODE) == O_RDWR ? DOS_READ | DOS_WRITE : DOS_READ;
    if (flags & O_CREAT) mode |= DOS_CREATE;
    if (flags & O_TRUNC) mode |= DOS_TRUNCATE;
    int slot = 0;
    while (slot < file_count && files[slot].handle) slot++;
    if (slot == file_count) {
        open_file *more = realloc(files, (size_t)(file_count + 4) * sizeof *files);
        if (!more) return fail(DOS_NO_MEMORY);
        memset(more + file_count, 0, 4 * sizeof *files);
        files = more;
        file_count += 4;
    }
    int handle = am_focos_dos->Open(path, mode);
    if (handle < 0) return fail(handle);
    open_file *f = files + slot;
    f->handle = handle;
    f->flags = flags;
    f->position = 0;
    f->size = found && !(flags & O_TRUNC) ? info.size : 0;
    strcpy(f->path, path);
    if (flags & O_APPEND && f->size) {
        am_focos_dos->Seek(handle, f->size);
        f->position = f->size;
    }
    return slot + 3;
}

int am_focos_abort_write(int fd)
{
    open_file *f = file_of(fd);
    if (!f) return -1;
    const FocosDosLibrary *dos = exec_open_library("dos.library", 7);
    if (!dos) return -1;
    int rc = dos->AbortWrite(f->handle);
    exec_close_library(dos);
    return rc;
}

int close(int fd)
{
    if (fd < 3) return 0;
    open_file *f = file_of(fd);
    if (!f) return -1;
    int rc = am_focos_dos->Close(f->handle);
    f->handle = 0;
    return rc < 0 ? fail(rc) : 0;
}

ssize_t read(int fd, void *data, size_t bytes)
{
    if (!am_focos_dos) return fail(DOS_OFFLINE);
    open_file *f = fd < 3 ? 0 : file_of(fd);
    if (fd >= 3 && !f) return -1;
    int handle = fd == 0 ? DOS_IN : fd < 3 ? -1 : f->handle;
    if (handle < 0) return fail(DOS_BAD_HANDLE);
    size_t done = 0;
    while (done < bytes) {
        size_t n = bytes - done > FOCOS_DOS_BLOCK ? FOCOS_DOS_BLOCK : bytes - done;
        int rc = am_focos_dos->Read(handle, (char *)data + done, (unsigned)n);
        if (rc < 0) { if (done) break; return fail(rc); }
        done += (size_t)rc;
        if (f) f->position += (uint32_t)rc;
        /* Standard input returns what there is, files until the end. */
        if (!rc || fd == 0) break;
    }
    return (ssize_t)done;
}

ssize_t write(int fd, const void *data, size_t bytes)
{
    if (!am_focos_dos) return (ssize_t)bytes;
    open_file *f = fd < 3 ? 0 : file_of(fd);
    if (fd >= 3 && !f) return -1;
    int handle = fd == 1 ? DOS_OUT : fd == 2 ? DOS_ERR : fd == 0 ? -1 : f->handle;
    if (handle < 0) return fail(DOS_BAD_HANDLE);
    if (f && f->flags & O_APPEND && f->position != f->size) {
        am_focos_dos->Seek(handle, f->size);
        f->position = f->size;
    }
    size_t done = 0;
    while (done < bytes) {
        size_t n = bytes - done > FOCOS_DOS_BLOCK ? FOCOS_DOS_BLOCK : bytes - done;
        int rc = am_focos_dos->Write(handle, (const char *)data + done, (unsigned)n);
        if (rc <= 0) { if (done) break; return fail(rc ? rc : DOS_FULL); }
        done += (size_t)rc;
        if (f) {
            f->position += (uint32_t)rc;
            if (f->position > f->size) f->size = f->position;
        }
    }
    return (ssize_t)done;
}

off_t lseek(int fd, off_t offset, int whence)
{
    open_file *f = file_of(fd);
    if (!f) { if (fd < 3) errno = ESPIPE; return -1; }
    long at = whence == SEEK_SET ? offset : whence == SEEK_CUR ? (long)f->position + offset : (long)f->size + offset;
    if (at < 0) { errno = EINVAL; return -1; }
    int rc = am_focos_dos->Seek(f->handle, (uint32_t)at);
    if (rc < 0) return fail(rc);
    f->position = (uint32_t)at;
    return at;
}

int fsync(int fd) { return fd < 3 || file_of(fd) ? 0 : -1; }
int flock(int fd, int operation) { (void)operation; return fd < 3 || file_of(fd) ? 0 : (errno = EBADF, -1); }

int ftruncate(int fd, off_t length)
{
    open_file *f = file_of(fd);
    if (!f) return -1;
    if (length == (off_t)f->size) return 0;
    if (length) { errno = ENOSYS; return -1; }
    /* Only emptying is possible: open the file again, truncated. */
    am_focos_dos->Close(f->handle);
    int handle = am_focos_dos->Open(f->path, DOS_WRITE | DOS_TRUNCATE | ((f->flags & O_ACCMODE) == O_RDWR ? DOS_READ : 0));
    if (handle < 0) { f->handle = 0; return fail(handle); }
    f->handle = handle;
    f->position = f->size = 0;
    return 0;
}

int fcntl(int fd, int command, ...)
{
    (void)command;
    return fd < 3 || file_of(fd) ? 0 : -1;
}
int dup(int fd) { (void)fd; errno = ENOSYS; return -1; }
int dup2(int a, int b) { (void)a; (void)b; errno = ENOSYS; return -1; }
int pipe(int fds[2]) { (void)fds; errno = ENOSYS; return -1; }
int isatty(int fd) { return fd < 3; }

int stat(const char *name, struct stat *st)
{
    char path[FOCOS_DOS_PATH];
    DosInfo info;
    if (full_path(name, path)) return -1;
    int64_t modified = 0;
    int rc = am_focos_dos->StatTime(path, &info, &modified);
    if (rc < 0) return fail(rc);
    memset(st, 0, sizeof *st);
    st->st_mode = (info.directory ? S_IFDIR | 0755 : S_IFREG | 0644);
    st->st_size = (off_t)info.size;
    st->st_mtime = (time_t)modified;
    st->st_nlink = 1;
    return 0;
}
int lstat(const char *name, struct stat *st) { return stat(name, st); }
int fstat(int fd, struct stat *st)
{
    memset(st, 0, sizeof *st);
    if (fd < 3) { st->st_mode = 0020000; return 0; }
    open_file *f = file_of(fd);
    if (!f) return -1;
    st->st_mode = S_IFREG | 0644;
    st->st_size = (off_t)f->size;
    int64_t modified;
    DosInfo info;
    if (!am_focos_dos->StatTime(f->path, &info, &modified)) st->st_mtime = (time_t)modified;
    return 0;
}
int access(const char *name, int mode) { struct stat st; (void)mode; return stat(name, &st); }
int chmod(const char *name, mode_t mode) { (void)mode; return access(name, 0); }

int mkdir(const char *name, mode_t mode)
{
    char path[FOCOS_DOS_PATH];
    (void)mode;
    if (full_path(name, path)) return -1;
    int rc = am_focos_dos->MakeDir(path);
    return rc < 0 ? fail(rc) : 0;
}
int unlink(const char *name)
{
    char path[FOCOS_DOS_PATH];
    if (full_path(name, path)) return -1;
    int rc = am_focos_dos->Remove(path);
    return rc < 0 ? fail(rc) : 0;
}
int rmdir(const char *name) { return unlink(name); }
int remove(const char *name) { return unlink(name); }
int rename(const char *from, const char *to)
{
    char a[FOCOS_DOS_PATH], b[FOCOS_DOS_PATH];
    if (full_path(from, a) || full_path(to, b)) return -1;
    int rc = am_focos_dos->Rename(a, b);
    return rc < 0 ? fail(rc) : 0;
}

char *getcwd(char *out, size_t size)
{
    if (!out) return strdup(cwd);
    if (strlen(cwd) >= size) { errno = ERANGE; return 0; }
    return strcpy(out, cwd);
}
int chdir(const char *name)
{
    char path[FOCOS_DOS_PATH];
    struct stat st;
    if (full_path(name, path) || stat(path, &st)) return -1;
    if (!S_ISDIR(st.st_mode)) { errno = ENOTDIR; return -1; }
    strcpy(cwd, path);
    return 0;
}
int am_focos_program_drawer(char *out)
{
    const FocosDosLibrary *dos = exec_open_library("dos.library", 13);
    if (!dos) return DOS_OFFLINE;
    DosProgram *p = malloc(sizeof *p);
    int rc = p ? DOS_NOT_FOUND : DOS_NO_MEMORY;
    if (p) p->number = 0;
    while (p && dos->Program(p->number, p) == 1) {
        if (p->task != main_thread.task) continue;
        /* Apps: has more than one drawer, so ask for the one with the file. */
        rc = dos->Locate(p->program, 0, out);
        if (rc < 0) break;
        char *end = strrchr(out, '/');
        if (end) *end = 0;
        else if ((end = strchr(out, ':'))) end[1] = 0;
        else rc = DOS_INVALID;
        break;
    }
    free(p);
    exec_close_library(dos);
    return rc < 0 ? rc : 0;
}
char *realpath(const char *name, char *out)
{
    char path[FOCOS_DOS_PATH];
    struct stat st;
    if (full_path(name, path) || stat(path, &st)) return 0;
    return out ? strcpy(out, path) : strdup(path);
}

int mkstemp(char *pattern)
{
    size_t n = strlen(pattern);
    if (n < 6 || strcmp(pattern + n - 6, "XXXXXX")) { errno = EINVAL; return -1; }
    for (int attempt = 0; attempt < 100; attempt++) {
        unsigned v = (unsigned)rand() ^ exec_ticks();
        for (int i = 0; i < 6; i++) { pattern[n - 6 + i] = "abcdefghijklmnopqrstuvwxyz0123456789"[v % 36]; v /= 36; }
        int fd = open(pattern, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd >= 0 || errno != EEXIST) return fd;
    }
    return -1;
}

struct am_focos_dir {
    char path[FOCOS_DOS_PATH];
    unsigned cursor;
    struct dirent entry;
};
DIR *opendir(const char *name)
{
    struct stat st;
    DIR *d = malloc(sizeof *d);
    if (!d) return 0;
    if (full_path(name, d->path) || stat(d->path, &st)) { free(d); return 0; }
    if (!S_ISDIR(st.st_mode)) { free(d); errno = ENOTDIR; return 0; }
    d->cursor = 0;
    return d;
}
struct dirent *readdir(DIR *d)
{
    DosInfo info;
    if (am_focos_dos->Next(d->path, &d->cursor, &info) != 1) return 0;
    memcpy(d->entry.d_name, info.name, sizeof d->entry.d_name);
    d->entry.d_name[sizeof d->entry.d_name - 1] = 0;
    d->entry.d_type = info.directory ? DT_DIR : DT_REG;
    return &d->entry;
}
int closedir(DIR *d) { free(d); return 0; }

/* ---- Streams ---------------------------------------------------------- */

struct am_focos_file {
    int fd, error, eof, mode;
    int unread;               /* A pushed back character, or EOF */
    char in[256];
    unsigned in_at, in_count;
    char out[256];
    unsigned out_count;
};
static FILE in_file = { 0, 0, 0, _IOLBF, EOF, {0}, 0, 0, {0}, 0 };
/* The standard streams are shared across preemptible tasks. Do not
   share a mutable output buffer between concurrent writers. */
static FILE out_file = { 1, 0, 0, _IONBF, EOF, {0}, 0, 0, {0}, 0 };
static FILE err_file = { 2, 0, 0, _IONBF, EOF, {0}, 0, 0, {0}, 0 };
FILE *stdin = &in_file, *stdout = &out_file, *stderr = &err_file;

int fflush(FILE *f)
{
    if (!f) { fflush(stdout); fflush(stderr); return 0; }
    if (!f->out_count) return 0;
    ssize_t n = write(f->fd, f->out, f->out_count);
    unsigned expected = f->out_count;
    f->out_count = 0;
    if (n != (ssize_t)expected) { f->error = 1; return EOF; }
    return 0;
}

static void put_bytes(sink *o, const char *p, size_t n)
{
    if (o->file) {
        if (fwrite(p, 1, n, o->file) < n) o->file->error = 1;
    } else if (o->size && o->length < o->size - 1) {
        size_t room = o->size - 1 - o->length;
        memcpy(o->buffer + o->length, p, n < room ? n : room);
    }
    o->length += n;
}

size_t fwrite(const void *data, size_t size, size_t count, FILE *f)
{
    size_t bytes = size * count;
    const char *p = data;
    if (f->mode == _IONBF) {
        fflush(f);
        ssize_t n = write(f->fd, p, bytes);
        if (n < 0) { f->error = 1; return 0; }
        return size ? (size_t)n / size : 0;
    }
    for (size_t i = 0; i < bytes; i++) {
        f->out[f->out_count++] = p[i];
        if (f->out_count == sizeof f->out || (p[i] == '\n' && f->mode == _IOLBF))
            if (fflush(f)) return size ? i / size : 0;
    }
    return count;
}
int fputc(int c, FILE *f) { unsigned char b = (unsigned char)c; return fwrite(&b, 1, 1, f) ? b : EOF; }
int putc(int c, FILE *f) { return fputc(c, f); }
int putchar(int c) { return fputc(c, stdout); }
int fputs(const char *s, FILE *f) { size_t n = strlen(s); return fwrite(s, 1, n, f) == n ? 0 : EOF; }
int puts(const char *s) { return fputs(s, stdout) || fputc('\n', stdout) == EOF ? EOF : 0; }

int fgetc(FILE *f)
{
    if (f->unread != EOF) { int c = f->unread; f->unread = EOF; return c; }
    if (f->in_at == f->in_count) {
        if (f == stdin) fflush(stdout);
        fflush(f);
        ssize_t n = read(f->fd, f->in, sizeof f->in);
        if (n <= 0) { if (n < 0) f->error = 1; else f->eof = 1; return EOF; }
        f->in_at = 0;
        f->in_count = (unsigned)n;
    }
    return (unsigned char)f->in[f->in_at++];
}
int getc(FILE *f) { return fgetc(f); }
int getchar(void) { return fgetc(stdin); }
int ungetc(int c, FILE *f) { if (c == EOF) return EOF; f->unread = c; f->eof = 0; return c; }
char *fgets(char *s, int n, FILE *f)
{
    int i = 0;
    while (i < n - 1) {
        int c = fgetc(f);
        if (c == EOF) break;
        s[i++] = (char)c;
        if (c == '\n') break;
    }
    if (!i) return 0;
    s[i] = 0;
    return s;
}
size_t fread(void *data, size_t size, size_t count, FILE *f)
{
    size_t bytes = size * count, done = 0;
    char *p = data;
    if (bytes && f->unread != EOF) { p[done++] = (char)f->unread; f->unread = EOF; }
    while (done < bytes && f->in_at < f->in_count) p[done++] = f->in[f->in_at++];
    if (done < bytes) {
        fflush(f);
        ssize_t n = read(f->fd, p + done, bytes - done);
        if (n < 0) f->error = 1;
        else {
            if (!n || (size_t)n < bytes - done) f->eof = 1;
            done += (size_t)n;
        }
    }
    return size ? done / size : 0;
}

FILE *fdopen(int fd, const char *mode)
{
    (void)mode;
    FILE *f = calloc(1, sizeof *f);
    if (!f) return 0;
    f->fd = fd;
    f->mode = _IOFBF;
    f->unread = EOF;
    return f;
}
FILE *fopen(const char *name, const char *mode)
{
    int flags = mode[0] == 'r' ? O_RDONLY : mode[0] == 'w' ? O_WRONLY | O_CREAT | O_TRUNC :
                O_WRONLY | O_CREAT | O_APPEND;
    if (strchr(mode, '+')) flags = (flags & ~O_ACCMODE) | O_RDWR;
    int fd = open(name, flags, 0644);
    if (fd < 0) return 0;
    FILE *f = fdopen(fd, mode);
    if (!f) close(fd);
    return f;
}
int fclose(FILE *f)
{
    int rc = fflush(f);
    if (f == stdin || f == stdout || f == stderr) return rc;
    if (close(f->fd)) rc = EOF;
    free(f);
    return rc;
}
int fseek(FILE *f, long offset, int whence)
{
    if (fflush(f)) return -1;
    if (whence == SEEK_CUR) offset -= (long)(f->in_count - f->in_at) + (f->unread != EOF);
    f->in_at = f->in_count = 0;
    f->unread = EOF;
    f->eof = 0;
    return lseek(f->fd, offset, whence) < 0 ? -1 : 0;
}
long ftell(FILE *f)
{
    open_file *of = file_of(f->fd);
    if (!of) return -1;
    return (long)of->position + (long)f->out_count - (long)(f->in_count - f->in_at) - (f->unread != EOF);
}
void rewind(FILE *f) { fseek(f, 0, SEEK_SET); f->error = 0; }
int feof(FILE *f) { return f->eof; }
int ferror(FILE *f) { return f->error; }
void clearerr(FILE *f) { f->error = f->eof = 0; }
int fileno(FILE *f) { return f->fd; }
void setbuf(FILE *f, char *buffer) { f->mode = buffer ? _IOFBF : _IONBF; }
int setvbuf(FILE *f, char *buffer, int mode, size_t size) { (void)buffer; (void)size; f->mode = mode; return 0; }
void perror(const char *s)
{
    if (s && *s) fprintf(stderr, "%s: ", s);
    fprintf(stderr, "%s\n", strerror(errno));
}
int fscanf(FILE *f, const char *format, ...)
{
    char line[256];
    if (!fgets(line, sizeof line, f)) return EOF;
    va_list ap;
    va_start(ap, format);
    int n = vsscanf(line, format, ap);
    va_end(ap);
    return n;
}

/* ---- Environment ------------------------------------------------------ */

typedef struct variable { struct variable *next; char *name, *value; } variable;
static variable *variables;
/* A variable of this program, or else the user's own of that name, which SetEnv
   writes as a file in ENV:. That one is read once. */
char *getenv(const char *name)
{
    char path[64], value[1024];
    for (variable *v = variables; v; v = v->next) if (!strcmp(v->name, name)) return v->value;
    if (!*name || strlen(name) > 31 || strchr(name, ':') || strchr(name, '/')) return 0;
    snprintf(path, sizeof path, "ENV:%s", name);
    FILE *file = fopen(path, "rb");
    if (!file) return 0;
    size_t n = fread(value, 1, sizeof value - 1, file);
    fclose(file);
    value[n] = 0;
    value[strcspn(value, "\r\n")] = 0;
    if (setenv(name, value, 1)) return 0;
    for (variable *v = variables; v; v = v->next) if (!strcmp(v->name, name)) return v->value;
    return 0;
}
int unsetenv(const char *name)
{
    for (variable **v = &variables; *v; v = &(*v)->next)
        if (!strcmp((*v)->name, name)) {
            variable *gone = *v;
            *v = gone->next;
            free(gone->name);
            free(gone->value);
            free(gone);
            return 0;
        }
    return 0;
}
int setenv(const char *name, const char *value, int overwrite)
{
    if (!overwrite && getenv(name)) return 0;
    unsetenv(name);
    variable *v = malloc(sizeof *v);
    if (!v || !(v->name = strdup(name)) || !(v->value = strdup(value))) { errno = ENOMEM; return -1; }
    v->next = variables;
    variables = v;
    return 0;
}

/* ---- Commands and unsupported POSIX process calls --------------------- */

static int unsupported(void) { errno = ENOSYS; return -1; }
pid_t fork(void) { return unsupported(); }
pid_t getpid(void) { return (pid_t)exec_self(); }
int execl(const char *path, const char *arg, ...) { (void)path; (void)arg; return unsupported(); }
int execvp(const char *path, char *const argv[]) { (void)path; (void)argv; return unsupported(); }
pid_t waitpid(pid_t pid, int *status, int options) { (void)pid; (void)status; (void)options; return unsupported(); }
pid_t wait(int *status) { (void)status; return unsupported(); }
int kill(pid_t pid, int signal) { (void)pid; (void)signal; return unsupported(); }
int raise(int signal) { (void)signal; return unsupported(); }
sighandler_t signal(int number, sighandler_t handler) { (void)number; (void)handler; return SIG_DFL; }
typedef int (*ShellSink)(void *, const char *, unsigned);
typedef struct {
    int (*Capture)(const char *, const char *, ShellSink, void *, int *);
} ShellLibrary;

typedef struct { char *data; size_t length, capacity; } CommandOutput;

static int append_output(void *context, const char *bytes, unsigned count)
{
    CommandOutput *out = context;
    if (!out) return write(1, bytes, count) == (ssize_t)count ? 0 : DOS_IO;
    if (count >= INT_MAX - out->length) return DOS_NO_MEMORY;
    size_t need = out->length + count + 1;
    if (need > out->capacity) {
        size_t capacity = need < 1024 ? 1024 : need <= INT_MAX/2 ? need*2 : need;
        char *p = realloc(out->data, capacity);
        if (!p) return DOS_NO_MEMORY;
        out->capacity = capacity;
        out->data = p;
    }
    memcpy(out->data + out->length, bytes, count);
    out->length += count;
    out->data[out->length] = 0;
    return 0;
}

static int run_command(const char *command, const char *dir, CommandOutput *out, int *code)
{
    char path[FOCOS_DOS_PATH];
    if (dir && *dir && full_path(dir, path)) return -1;
    const ShellLibrary *shell = exec_open_library("shell.library", 1);
    if (!shell) return unsupported();
    int rc = shell->Capture(dir && *dir ? path : cwd, command, append_output, out, code);
    exec_close_library(shell);
    return rc ? fail(rc) : 0;
}

char *am_focos_capture(const char *command, const char *dir, int *code, size_t *length)
{
    CommandOutput out = {0};
    if (run_command(command, dir, &out, code)) { free(out.data); return NULL; }
    *length = out.length;
    return out.data ? out.data : strdup("");
}

int system(const char *command)
{
    int code;
    if (!command) return 1;
    return run_command(command, NULL, NULL, &code) ? -1 : (code & 255) << 8;
}
FILE *popen(const char *command, const char *mode) { (void)command; (void)mode; unsupported(); return 0; }
int pclose(FILE *f) { (void)f; return unsupported(); }
long sysconf(int name) { return name == _SC_PAGESIZE ? 4096 : name == _SC_NPROCESSORS_ONLN ? 1 : -1; }

/* ---- Program ---------------------------------------------------------- */

int main(int argc, char **argv);

static jmp_buf finish;
static volatile int exit_code;
static void (*exits[32])(void);
static int exit_count;

int atexit(void (*run)(void))
{
    if (exit_count == 32) return -1;
    exits[exit_count++] = run;
    return 0;
}
void exit(int code)
{
    while (exit_count) exits[--exit_count]();
    fflush(stdout);
    fflush(stderr);
    exit_code = code;
    if (pthread_self() == &main_thread) longjmp(finish, 1);
    /* Another thread cannot stop main. It ends itself and waits. */
    for (;;) if (nap(1000) == EXEC_CANCELLED) for (;;) nap(1000);
}
void _exit(int code) { exit_count = 0; exit(code); }
void abort(void)
{
    fputs("Program aborted\n", stderr);
    _exit(134);
}

/* Split the command line into words. Quotes group words. */
static int split(char *line, char **argv, int max)
{
    int argc = 0;
    while (*line) {
        while (*line == ' ' || *line == '\t') line++;
        if (!*line) break;
        char *out = line, quote = 0;
        if (argc < max) argv[argc] = out;
        argc++;
        while (*line && (quote || (*line != ' ' && *line != '\t'))) {
            if (*line == '"') { quote = !quote; line++; continue; }
            *out++ = *line++;
        }
        if (*line) line++;
        *out = 0;
    }
    return argc;
}

/* The program sets its own stack: the focOS loader reads .focos.stack and
   starts the program's task with it. Set requiredStack on the build target
   (or -DAM_FOCOS_STACK=bytes) to change it; threads default to the same
   unless AM_FOCOS_THREAD_STACK is set or the thread asks for its own size. */
_Static_assert(AM_FOCOS_STACK > 0 && AM_FOCOS_STACK <= EXEC_STACK_MAX, "AM_FOCOS_STACK out of range");

__attribute__((section(".focos.program.1"), used))
int am_focos_program(const FocosLaunch *launch)
{
    /* Emitted here rather than at file scope so the value can be any C
       constant, such as amlc's 1048576UL; %c prints it as a plain number. */
    __asm__ volatile (".pushsection .focos.stack,\"\",@progbits\n\t.long %c0\n\t.popsection"
                      :: "i" ((unsigned long)AM_FOCOS_STACK));
    am_focos_launch = launch;
    am_focos_dos = launch->dos;
    main_thread.task = exec_self();
    main_thread.state = RUNNING;
    if (launch->cwd && strlen(launch->cwd) < sizeof cwd) strcpy(cwd, launch->cwd);
    const char *text = launch->line ? launch->line : launch->args ? launch->args : "";
    char *line = strdup(text);
    int count = line ? split(line, 0, 0) : 0;
    char **argv = calloc((size_t)count + 2, sizeof *argv);
    if (!line || !argv) return DOS_NO_MEMORY;
    strcpy(line, text);
    argv[0] = "program";
    split(line, argv + 1, count);
    if (!setjmp(finish)) exit(main(count + 1, argv));
    return exit_code;
}
