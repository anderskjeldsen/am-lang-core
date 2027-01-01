#include <libc/core.h>
#include <Am/Threading/Mutex.h>
#include <Am/Lang/Object.h>
#include <Am/Lang/Bool.h>
#include <libc/core_inline_functions.h>

#include <amigaos/amiga.h>

#include <exec/types.h>
#include <exec/semaphores.h>
#include <proto/exec.h>

/*
 * Am.Threading.Mutex — recursive mutex backed by exec.library's
 * SignalSemaphore (struct SignalSemaphore + ObtainSemaphore /
 * ReleaseSemaphore / AttemptSemaphore). Recursive by design on
 * AmigaOS: the same task can Obtain n times and must Release n
 * times. Blocks on contention via the OS wait queue (no spin).
 *
 * The semaphore lives in malloc'd memory hung off the aobject's
 * custom_value slot, together with a software lock count (exec does
 * not expose the obtain depth). __native_init_0 allocates +
 * InitSemaphore; __native_release_0 balances any holds left by an
 * unwind and then frees.
 *
 * #1468 review 1 (LOW-1): the exit stop and the OOM shutdown unwind
 * with a longjmp, which skips the user's unlock — and `finally`
 * blocks do not run on a stop — so a task can be torn down while it
 * still holds its semaphore. Freeing a still-obtained semaphore is
 * undefined behaviour at the SignalSemaphore level. The release runs
 * on the isolate's own task, which is the task that obtained it (a
 * Mutex cannot be sent between tasks), so the release balances the
 * software count: AttemptSemaphore succeeds only for the owner
 * (obtains are recursive), and the holds are then released before
 * the free. If another task owned it (not reachable today), the
 * release skips the free and leaks the small struct rather than
 * invoke undefined behaviour. Read, not built (no Amiga toolchain
 * here) — needs a run on a real target.
 */

struct am_mutex {
	struct SignalSemaphore sem;
	int lock_count;   /* software obtain depth, maintained by lock/unlock/tryLock */
};

function_result Am_Threading_Mutex__native_init_0(aobject * const this)
{
	function_result __result = { .has_return_value = false };
	bool __returning = false;

	struct am_mutex *m = (struct am_mutex *) malloc(sizeof(struct am_mutex));
	InitSemaphore(&m->sem);
	m->lock_count = 0;
	this->object_properties.class_object_properties.object_data.value.custom_value = m;

__exit: ;
	return __result;
}

function_result Am_Threading_Mutex__native_release_0(aobject * const this)
{
	function_result __result = { .has_return_value = false };
	bool __returning = false;

	struct am_mutex *m = (struct am_mutex *) this->object_properties.class_object_properties.object_data.value.custom_value;
	if (m != NULL) {
		if (m->lock_count > 0) {
			/* Holds left by an unwind. AttemptSemaphore succeeds only
			 * for the owner (obtains are recursive); balance them,
			 * then free. */
			if (AttemptSemaphore(&m->sem)) {
				int n = m->lock_count + 1;   /* + the attempt above */
				while (n-- > 0) {
					ReleaseSemaphore(&m->sem);
				}
			} else {
				/* Owned by another task (not reachable today: a
				 * Mutex is not sendable). Leak the struct rather
				 * than free an obtained semaphore. */
				this->object_properties.class_object_properties.object_data.value.custom_value = NULL;
				goto __exit;
			}
		}
		free(m);
		this->object_properties.class_object_properties.object_data.value.custom_value = NULL;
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

	struct am_mutex *m = (struct am_mutex *) this->object_properties.class_object_properties.object_data.value.custom_value;
	ObtainSemaphore(&m->sem);
	m->lock_count++;

__exit: ;
	return __result;
}

function_result Am_Threading_Mutex_unlock_0(aobject * const this)
{
	function_result __result = { .has_return_value = false };
	bool __returning = false;

	struct am_mutex *m = (struct am_mutex *) this->object_properties.class_object_properties.object_data.value.custom_value;
	ReleaseSemaphore(&m->sem);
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

	struct am_mutex *m = (struct am_mutex *) this->object_properties.class_object_properties.object_data.value.custom_value;
	ULONG got = AttemptSemaphore(&m->sem);
	if (got) {
		m->lock_count++;
	}
	__result.return_value.value.bool_value = (got != 0);

__exit: ;
	return __result;
}
