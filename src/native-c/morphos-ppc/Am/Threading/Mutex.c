#include <libc/core.h>
#include <Am/Threading/Mutex.h>
#include <Am/Lang/Object.h>
#include <Am/Lang/Bool.h>
#include <libc/core_inline_functions.h>

#include <morphos-ppc/morphos.h>

#include <exec/types.h>
#include <exec/semaphores.h>
#include <proto/exec.h>

/*
 * Am.Threading.Mutex — MorphOS port. Same exec.library SignalSemaphore
 * primitives as the AmigaOS build (recursive, OS-queued, no spin); see
 * the amigaos/ sibling for the full rationale, including the #1468
 * review 1 (LOW-1) unwind balance in __native_release_0. Read, not
 * built (no MorphOS toolchain here) — needs a run on a real target.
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
