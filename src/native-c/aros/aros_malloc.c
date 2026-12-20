/*
 * malloc, free, calloc and realloc for AROS programs: one exec memory pool
 * per thread instead of the C library's single pool.
 *
 * Why: AROS's stdc.library (compiler/crt/stdc/malloc.c) serves every
 * allocation in a program from ONE pool created with MEMF_SEM_PROTECTED. When
 * two or more threads allocate heavily at the same time they convoy on that
 * pool's semaphore: a thread loses the CPU while holding it, every other
 * thread then blocks on its next allocation, and from then on each malloc and
 * free costs a task switch. Measured on AROS x86_64 (2026-12-20):
 *
 *   - 4 threads x 400k malloc/free took 12.25 s; 1 thread x 400k, 0.27 s.
 *   - am-web-server's four workers each compile their handlers in 2 s alone
 *     and 141 s when they start together, and serve 36 req/s against 238 for
 *     a single worker once eight clients overlap.
 *
 * How: the link wraps the four functions (-Wl,--wrap=..., see package.yml),
 * so every call in the program -- the runtime, the natives, and static
 * libraries such as libpthread -- comes here, while stdc.library keeps its own
 * allocator for what it allocates internally (strdup, fopen, ...).
 *
 *   - A thread gets its own pool on its first allocation. Each pool has a
 *     semaphore of its own, which is only ever contended when one thread
 *     frees a block another thread allocated.
 *   - Each block carries a 16-byte header: a check word tied to the block's
 *     address, and the pool slot plus the size. free() and realloc() hand
 *     anything without that header (memory stdc.library allocated) to the
 *     real functions, so mixing the two is safe.
 *   - The pools are deleted when the program ends, by a PROGRAM_ENTRIES step
 *     that wraps the INIT/EXIT step: by then libpthread's exit function has
 *     joined every thread and the libraries are closed, so nothing can still
 *     be using the memory. AROS does not reclaim a program's memory itself.
 *   - Should the slot table ever fill up, or a pool not be created, the
 *     allocation falls back to stdc.library's malloc.
 */
#include <exec/types.h>
#include <exec/memory.h>
#include <exec/semaphores.h>
#include <exec/tasks.h>
#include <proto/exec.h>
#include <aros/symbolsets.h>
#include <aros/startup.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

void *__real_malloc(size_t size);
void __real_free(void *ptr);
void *__real_calloc(size_t count, size_t size);
void *__real_realloc(void *ptr, size_t size);

void *__wrap_malloc(size_t size);
void __wrap_free(void *ptr);
void *__wrap_calloc(size_t count, size_t size);
void *__wrap_realloc(void *ptr, size_t size);

#define AMLC_POOL_SLOTS     256
#define AMLC_PUDDLE_SIZE    65536
#define AMLC_PUDDLE_THRESH  4096
#define AMLC_HEADER         16
#define AMLC_SIZE_BITS      48
#define AMLC_SIZE_MASK      ((((uint64_t) 1) << AMLC_SIZE_BITS) - 1)
#define AMLC_MAGIC          ((uint64_t) 0x416d4c616e67506fULL)   /* "AmLangPo" */

/* A slot whose task is CLAIMING is being filled in by the task that claimed
 * it; to everyone else it is simply occupied. */
#define AMLC_CLAIMING       ((struct Task *) 1)

struct amlc_pool {
    struct Task *task;                 /* owner; NULL = free slot */
    APTR pool;
    struct SignalSemaphore lock;
};

static struct amlc_pool amlc_pools[AMLC_POOL_SLOTS];
static int amlc_pools_gone;

static unsigned amlc_hash(struct Task *task)
{
    uintptr_t h = (uintptr_t) task >> 4;
    h ^= h >> 17;
    h *= 0x9E3779B1u;
    return (unsigned) (h % AMLC_POOL_SLOTS);
}

/* The calling thread's slot, creating its pool on first use; -1 if there is
 * none to be had. Lock-free: a slot only ever goes from free to owned, and is
 * claimed with a compare-and-swap so two new threads cannot take the same one. */
static int amlc_my_slot(void)
{
    struct Task *me = FindTask(NULL);
    unsigned start = amlc_hash(me);
    unsigned i;

    for (i = 0; i < AMLC_POOL_SLOTS; i++) {
        unsigned s = (start + i) % AMLC_POOL_SLOTS;
        struct Task *owner = __atomic_load_n(&amlc_pools[s].task, __ATOMIC_ACQUIRE);
        if (owner == me) return (int) s;
        if (owner == NULL) break;
    }

    APTR pool = CreatePool(MEMF_ANY, AMLC_PUDDLE_SIZE, AMLC_PUDDLE_THRESH);
    if (pool == NULL) return -1;

    for (i = 0; i < AMLC_POOL_SLOTS; i++) {
        unsigned s = (start + i) % AMLC_POOL_SLOTS;
        struct Task *expected = NULL;
        if (__atomic_compare_exchange_n(&amlc_pools[s].task, &expected, AMLC_CLAIMING,
                                        0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            amlc_pools[s].pool = pool;
            InitSemaphore(&amlc_pools[s].lock);
            __atomic_store_n(&amlc_pools[s].task, me, __ATOMIC_RELEASE);
            return (int) s;
        }
        /* A task that ended left its slot behind, and a new task can be
         * given the same address: that task then reuses the pool. */
        if (expected == me) {
            DeletePool(pool);
            return (int) s;
        }
    }
    DeletePool(pool);
    return -1;
}

static uint64_t *amlc_header_of(void *ptr)
{
    uint64_t *header = (uint64_t *) ((char *) ptr - AMLC_HEADER);
    if (header[0] != (AMLC_MAGIC ^ (uint64_t) (uintptr_t) header)) return NULL;
    if ((header[1] >> AMLC_SIZE_BITS) >= AMLC_POOL_SLOTS) return NULL;
    return header;
}

void *__wrap_malloc(size_t size)
{
    if (__atomic_load_n(&amlc_pools_gone, __ATOMIC_ACQUIRE)) return __real_malloc(size);
    if (size > AMLC_SIZE_MASK - AMLC_HEADER) return NULL;

    int slot = amlc_my_slot();
    if (slot < 0) return __real_malloc(size);

    struct amlc_pool *p = &amlc_pools[slot];
    ObtainSemaphore(&p->lock);
    uint64_t *header = AllocPooled(p->pool, size + AMLC_HEADER);
    ReleaseSemaphore(&p->lock);
    if (header == NULL) return NULL;

    header[0] = AMLC_MAGIC ^ (uint64_t) (uintptr_t) header;
    header[1] = ((uint64_t) slot << AMLC_SIZE_BITS) | (uint64_t) size;
    return (char *) header + AMLC_HEADER;
}

void __wrap_free(void *ptr)
{
    if (ptr == NULL) return;
    uint64_t *header = amlc_header_of(ptr);
    if (header == NULL) { __real_free(ptr); return; }
    /* Every pool is already gone, and the block with it. */
    if (__atomic_load_n(&amlc_pools_gone, __ATOMIC_ACQUIRE)) return;

    struct amlc_pool *p = &amlc_pools[header[1] >> AMLC_SIZE_BITS];
    size_t size = (size_t) (header[1] & AMLC_SIZE_MASK);
    header[0] = 0;   /* so a second free of the same block is not taken for ours */
    ObtainSemaphore(&p->lock);
    FreePooled(p->pool, header, size + AMLC_HEADER);
    ReleaseSemaphore(&p->lock);
}

void *__wrap_calloc(size_t count, size_t size)
{
    if (size != 0 && count > (size_t) -1 / size) return NULL;
    size_t total = count * size;
    void *ptr = __wrap_malloc(total);
    if (ptr != NULL) memset(ptr, 0, total);
    return ptr;
}

void *__wrap_realloc(void *ptr, size_t size)
{
    if (ptr == NULL) return __wrap_malloc(size);
    uint64_t *header = amlc_header_of(ptr);
    if (header == NULL) return __real_realloc(ptr, size);
    if (size == 0) { __wrap_free(ptr); return NULL; }

    size_t old = (size_t) (header[1] & AMLC_SIZE_MASK);
    /* Shrinking by up to half keeps the block: not worth a copy. */
    if (size <= old && size >= old / 2) return ptr;

    void *grown = __wrap_malloc(size);
    if (grown == NULL) return NULL;
    memcpy(grown, ptr, old < size ? old : size);
    __wrap_free(ptr);
    return grown;
}

/* Runs outside the INIT/EXIT step (-20) and stdc's own (0): see the top. */
static void amlc_pools_entry(struct ExecBase *SysBase)
{
    __startup_entries_next();

    __atomic_store_n(&amlc_pools_gone, 1, __ATOMIC_RELEASE);
    unsigned i;
    for (i = 0; i < AMLC_POOL_SLOTS; i++) {
        if (amlc_pools[i].task != NULL && amlc_pools[i].task != AMLC_CLAIMING
                && amlc_pools[i].pool != NULL) {
            DeletePool(amlc_pools[i].pool);
            amlc_pools[i].pool = NULL;
        }
    }
}

ADD2SET(amlc_pools_entry, PROGRAM_ENTRIES, -30);
