#include <libc/core.h>
#include <Am/Threading/Mutex.h>
#include <Am/Lang/Object.h>
#include <Am/Lang/Bool.h>
#include <libc/core_inline_functions.h>

#include <pthread.h>
#include <stdlib.h>

/*
 * Am.Threading.Mutex — recursive mutex backed by a pthread_mutex_t
 * with PTHREAD_MUTEX_RECURSIVE. Mirrors the AmigaOS SignalSemaphore
 * implementation (../amigaos/Am/Threading/Mutex.c): recursive (same
 * thread may lock n times, must unlock n times), blocks on
 * contention, tryLock returns false on a busy mutex.
 *
 * Per-instance state hangs off the aobject's custom_value slot:
 * the pthread_mutex_t plus a software lock count (pthread does not
 * expose its recursion depth). __native_init_0 initialises with
 * PTHREAD_MUTEX_RECURSIVE; __native_release_0 balances any holds
 * left by an unwind and then destroys + frees.
 *
 * #1468 review 1 (LOW-1): the exit stop and the OOM shutdown unwind
 * with a longjmp, which skips the user's unlock — and `finally`
 * blocks do not run on a stop — so a worker can be torn down while
 * it still holds its mutex. Destroying a still-locked mutex is
 * undefined per POSIX. The release runs on the isolate's own thread,
 * which is the thread that locked it (a Mutex cannot be sent between
 * threads), so the release balances the software count: trylock
 * succeeds only for the owner of a recursive mutex, and the holds
 * are then released before the destroy. If another thread owned it
 * (not reachable today), the release skips the destroy and leaks the
 * small struct rather than invoke undefined behaviour.
 */

typedef struct _am_mutex {
	pthread_mutex_t m;
	int lock_count;   /* software recursion depth, maintained by lock/unlock/tryLock */
} am_mutex;

function_result Am_Threading_Mutex__native_init_0(aobject * const this)
{
	function_result __result = { .has_return_value = false };
	bool __returning = false;

	am_mutex *m = (am_mutex *) malloc(sizeof(am_mutex));
	pthread_mutexattr_t attr;
	pthread_mutexattr_init(&attr);
	pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
	pthread_mutex_init(&m->m, &attr);
	pthread_mutexattr_destroy(&attr);
	m->lock_count = 0;
	this->object_properties.class_object_properties.object_data.value.custom_value = m;

__exit: ;
	return __result;
}

function_result Am_Threading_Mutex__native_release_0(aobject * const this)
{
	function_result __result = { .has_return_value = false };
	bool __returning = false;

	aobject * const real = this;
	am_mutex *m = (am_mutex *) real->object_properties.class_object_properties.object_data.value.custom_value;
	if (m != NULL) {
		if (m->lock_count > 0) {
			/* Holds left by an unwind. trylock succeeds only for the
			 * owner of a recursive mutex; balance them, then destroy. */
			if (pthread_mutex_trylock(&m->m) == 0) {
				int n = m->lock_count + 1;   /* + the trylock above */
				while (n-- > 0) {
					pthread_mutex_unlock(&m->m);
				}
			} else {
				/* Owned by another thread (not reachable today: a
				 * Mutex is not sendable). Leak the struct rather
				 * than destroy a locked mutex. */
				real->object_properties.class_object_properties.object_data.value.custom_value = NULL;
				goto __exit;
			}
		}
		pthread_mutex_destroy(&m->m);
		free(m);
		real->object_properties.class_object_properties.object_data.value.custom_value = NULL;
	}

__exit: ;
	return __result;
}

function_result Am_Threading_Mutex__native_mark_children_0(aobject * const this)
{
	function_result __result = { .has_return_value = false };
	bool __returning = false;
__exit: ;
	return __result;
}

function_result Am_Threading_Mutex_lock_0(aobject * const this)
{
	function_result __result = { .has_return_value = false };
	bool __returning = false;

	// Unwrap first: a cross-thread wrapper overlays object_data with
	// object_wrapper.wrapped_object, so reading custom_value off the raw
	// wrapper yields a garbage pointer — pthread_mutex_lock would then
	// operate on the wrong memory and provide NO mutual exclusion (races,
	// corruption). Mirrors Thread.c. `this` may legitimately be a wrapper
	// here: a mutex owned by one thread is locked from another.
	am_mutex *m = (am_mutex *) this->object_properties.class_object_properties.object_data.value.custom_value;
	pthread_mutex_lock(&m->m);
	m->lock_count++;

__exit: ;
	return __result;
}

function_result Am_Threading_Mutex_unlock_0(aobject * const this)
{
	function_result __result = { .has_return_value = false };
	bool __returning = false;

	// See lock_0: unwrap so a cross-thread wrapper resolves to the real mutex.
	am_mutex *m = (am_mutex *) this->object_properties.class_object_properties.object_data.value.custom_value;
	pthread_mutex_unlock(&m->m);
	if (m->lock_count > 0) {
		m->lock_count--;
	}

__exit: ;
	return __result;
}

function_result Am_Threading_Mutex_tryLock_0(aobject * const this)
{
	function_result __result = { .has_return_value = true };
	bool __returning = false;

	// See lock_0: unwrap so a cross-thread wrapper resolves to the real mutex.
	am_mutex *m = (am_mutex *) this->object_properties.class_object_properties.object_data.value.custom_value;
	int rc = pthread_mutex_trylock(&m->m);
	if (rc == 0) {
		m->lock_count++;
	}
	__result.return_value.value.bool_value = (rc == 0);

__exit: ;
	return __result;
}
