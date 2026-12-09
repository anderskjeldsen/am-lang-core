// Process for AROS: dos.library-native, like the amigaos/ and morphos-ppc/
// implementations, instead of the libc one (system/popen through posixc).
//
// Why not libc: posixc popen() crashes (crt.library, popen+0xBE) in a program
// started from Workbench, even for "C:Version"; runAndCaptureOutputInDir built
// a POSIX `cd '<dir>' && <cmd>` line the AROS Shell cannot parse; and stderr
// was never captured.
//
// How it differs from amigaos/Am/Lang/Process.c, which this follows:
//   - Captures run through the Shell with SystemTagList and SYS_Input = NIL:,
//     SYS_Output / SYS_Error = temp files. The amigaos version cannot: V40's
//     System() drops SYS_Error, so it LoadSegs the command itself, spawns it
//     with CreateNewProc and patches pr_CES by hand. AROS's SystemTagList
//     honours SYS_Error, is synchronous, and leaves handles it did not open to
//     the caller -- so the Shell keeps parsing quotes, resident commands,
//     redirections and PROGDIR: exactly as when typed, and there is no
//     exit-hook / task-list wait to get right.
//   - A synchronous System() does NOT apply NP_Path on AROS (CreateNewProc
//     builds no CLI for CLI_SYSTEM; newcliproc.c copies the caller's
//     cli_CommandDir). Every entry point therefore rewrites a bare extension
//     command to its full path first (__resolve_shell_command, aros.c).
//   - 64-bit: tag data is IPTR; the temp-name tag uses the full pointer.
//   - Larger stacks: x86_64 frames are bigger and AmLang tools recurse.

#include <libc/core.h>
#include <Am/Lang/Process.h>
#include <aros/Am/Lang/Process.h>
#include <Am/Lang/ClassRef.h>
#include <Am/Lang/Int.h>
#include <Am/Lang/String.h>
#include <Am/Lang/Object.h>
#include <libc/core_inline_functions.h>
#include <libc/am_os_path.h>

#include <aros/aros.h>

#include <exec/types.h>
#include <exec/memory.h>
#include <dos/dos.h>
#include <dos/dostags.h>
#include <dos/dosextens.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <utility/tagitem.h>
#include <stdlib.h>
#include <string.h>

// The Shell's own stack; it passes cli_DefaultStack (derived from it) to the
// commands it runs.
#define AM_PROC_SHELL_STACK  ((IPTR) 1048576)

function_result Am_Lang_Process__native_init_0(aobject * const this)
{
	function_result __result = { .has_return_value = false };
	bool __returning = false;
__exit: ;
	return __result;
}

function_result Am_Lang_Process__native_release_0(aobject * const this)
{
	function_result __result = { .has_return_value = false };
	bool __returning = false;
__exit: ;
	return __result;
}

function_result Am_Lang_Process__native_mark_children_0(aobject * const this)
{
	function_result __result = { .has_return_value = false };
	bool __returning = false;
__exit: ;
	return __result;
}

function_result Am_Lang_Process_run_0(aobject * command)
{
	function_result __result = { .has_return_value = true };
	bool __returning = false;

	string_holder *cmd_holder = (string_holder *) ((char *) command + sizeof(aobject));
	char *resolved = __resolve_shell_command(cmd_holder->string_value);

	// SYS_Input/SYS_Output omitted: the command inherits our streams, so its
	// output reaches the user's shell (SystemTagList supplies NIL: when we have
	// none, e.g. started from Workbench).
	struct TagItem tags[] = {
		{ SYS_Asynch,    FALSE },
		{ SYS_UserShell, TRUE },
		{ NP_StackSize,  AM_PROC_SHELL_STACK },
		{ TAG_DONE,      0 },
	};
	LONG status = SystemTagList((CONST_STRPTR) (resolved != NULL ? resolved : cmd_holder->string_value), tags);
	if (resolved != NULL) free(resolved);
	__result.return_value.value.int_value = (int) status;

__exit: ;
	return __result;
}

// "T:am_proc_<task>[suffix]" -- unique per task, so concurrent captures from
// different tasks do not collide. RAM: when T: is not assigned.
static void am_proc_build_temp_path(char *out, size_t size, const char *suffix)
{
	static const char hex[] = "0123456789abcdef";
	BPTR t = Lock((CONST_STRPTR) "T:", ACCESS_READ);
	const char *prefix = (t != BNULL) ? "T:am_proc_" : "RAM:am_proc_";
	size_t i = 0;
	IPTR addr = (IPTR) FindTask(NULL);
	int nibble;
	if (t != BNULL) UnLock(t);
	while (*prefix != 0 && i < size - 1) out[i++] = *prefix++;
	for (nibble = (int) (sizeof(IPTR) * 2) - 1; nibble >= 0 && i < size - 1; nibble--) {
		out[i++] = hex[(addr >> (nibble * 4)) & 0xF];
	}
	while (suffix != NULL && *suffix != 0 && i < size - 1) out[i++] = *suffix++;
	out[i] = 0;
}

// Read a closed temp file into a malloc'd, NUL-terminated buffer and delete
// it. Returns the length, or -1 (and *out_buf NULL) when it cannot be read.
static LONG am_proc_read_and_delete(const char *path, char **out_buf)
{
	*out_buf = NULL;
	BPTR in = Open((CONST_STRPTR) path, MODE_OLDFILE);
	if (in == BNULL) {
		DeleteFile((CONST_STRPTR) path);
		return -1;
	}
	(void) Seek(in, 0, OFFSET_END);
	LONG size = Seek(in, 0, OFFSET_BEGINNING);
	if (size < 0) size = 0;
	char *buf = (char *) malloc((size_t) size + 1);
	LONG got = 0;
	if (buf != NULL && size > 0) {
		got = Read(in, buf, size);
		if (got < 0) got = 0;
	}
	Close(in);
	DeleteFile((CONST_STRPTR) path);
	if (buf == NULL) return -1;
	buf[got] = 0;
	*out_buf = buf;
	return got;
}

// Run `cmd` through the Shell in `dir` (NULL: the current one) with stdout --
// and, when with_stderr, stderr -- captured, and return them as one String:
// stdout first, then stderr. Throws when the directory or the temp files
// cannot be opened; a command that fails still returns what it printed.
static function_result am_proc_capture(aobject *command, aobject *workingDir,
                                       BOOL with_stderr, const char *where)
{
	function_result __result = { .has_return_value = true };
	bool __returning = false;

	string_holder *cmd_holder = (string_holder *) ((char *) command + sizeof(aobject));
	string_holder *dir_holder = (workingDir != NULL) ? (string_holder *) ((char *) workingDir + sizeof(aobject)) : NULL;
	const char *dir_str = (dir_holder != NULL && dir_holder->length > 0) ? dir_holder->string_value : NULL;

	// The Shell inherits our current dir, so swap it for the run (as the
	// amigaos version does). Restore the previous lock; UnLock only ours.
	BPTR new_lock = BNULL;
	BPTR old_lock = BNULL;
	BOOL swapped = FALSE;
	if (dir_str != NULL) {
		AM_OS_PATH(os_dir, dir_str);
		new_lock = Lock((CONST_STRPTR) os_dir, ACCESS_READ);
		if (new_lock == BNULL) {
			__throw_simple_exception("Failed to lock working directory", where, &__result);
			goto __exit;
		}
		old_lock = CurrentDir(new_lock);
		swapped = TRUE;
	}

	char out_path[64];
	char err_path[64];
	am_proc_build_temp_path(out_path, sizeof(out_path), NULL);
	am_proc_build_temp_path(err_path, sizeof(err_path), "_e");

	BPTR nil_in   = Open((CONST_STRPTR) "NIL:", MODE_OLDFILE);
	BPTR out_file = Open((CONST_STRPTR) out_path, MODE_NEWFILE);
	BPTR err_file = with_stderr ? Open((CONST_STRPTR) err_path, MODE_NEWFILE)
	                            : Open((CONST_STRPTR) "NIL:", MODE_NEWFILE);
	if (nil_in == BNULL || out_file == BNULL || err_file == BNULL) {
		if (nil_in != BNULL) Close(nil_in);
		if (out_file != BNULL) { Close(out_file); DeleteFile((CONST_STRPTR) out_path); }
		if (err_file != BNULL) { Close(err_file); if (with_stderr) DeleteFile((CONST_STRPTR) err_path); }
		if (swapped) { CurrentDir(old_lock); UnLock(new_lock); }
		__throw_simple_exception("Failed to open temp files / NIL:", where, &__result);
		goto __exit;
	}

	// Resolved after the swap: the Shell's order looks in the current dir.
	char *resolved = __resolve_shell_command(cmd_holder->string_value);
	struct TagItem tags[] = {
		{ SYS_Input,     (IPTR) nil_in },
		{ SYS_Output,    (IPTR) out_file },
		{ SYS_Error,     (IPTR) err_file },
		{ SYS_Asynch,    FALSE },
		{ SYS_UserShell, TRUE },
		{ NP_StackSize,  AM_PROC_SHELL_STACK },
		{ TAG_DONE,      0 },
	};
	(void) SystemTagList((CONST_STRPTR) (resolved != NULL ? resolved : cmd_holder->string_value), tags);
	if (resolved != NULL) free(resolved);

	// Synchronous, and SystemTagList closes only the streams it opened itself.
	Close(nil_in);
	Close(out_file);
	Close(err_file);

	char *out_buf = NULL;
	char *err_buf = NULL;
	LONG out_size = am_proc_read_and_delete(out_path, &out_buf);
	LONG err_size = with_stderr ? am_proc_read_and_delete(err_path, &err_buf) : 0;
	if (out_size < 0) out_size = 0;
	if (err_size < 0) err_size = 0;

	if (swapped) {
		CurrentDir(old_lock);
		UnLock(new_lock);
	}

	char *combined = (char *) malloc((size_t) (out_size + err_size) + 1);
	if (combined == NULL) {
		free(out_buf);
		free(err_buf);
		__throw_simple_exception("Out of memory reading command output", where, &__result);
		goto __exit;
	}
	if (out_size > 0) memcpy(combined, out_buf, (size_t) out_size);
	if (err_size > 0) memcpy(combined + out_size, err_buf, (size_t) err_size);
	combined[out_size + err_size] = 0;
	free(out_buf);
	free(err_buf);

	__result.return_value.value.object_value = __create_string(combined, &Am_Lang_String);
	free(combined);

__exit: ;
	return __result;
}

function_result Am_Lang_Process_runAndCaptureOutput_0(aobject * command)
{
	return am_proc_capture(command, NULL, TRUE, "in Am_Lang_Process_runAndCaptureOutput_0");
}

function_result Am_Lang_Process_runAndCaptureOutputInDir_0(aobject * command, aobject * workingDir)
{
	return am_proc_capture(command, workingDir, TRUE, "in Am_Lang_Process_runAndCaptureOutputInDir_0");
}

// Stdout only, for callers that parse it (git porcelain and the like), so a
// warning on stderr cannot corrupt the result.
function_result Am_Lang_Process_captureStdoutInDir_0(aobject * command, aobject * workingDir)
{
	return am_proc_capture(command, workingDir, FALSE, "in Am_Lang_Process_captureStdoutInDir_0");
}

function_result Am_Lang_Process_canonicalPath_0(aobject * path)
{
	function_result __result = { .has_return_value = true };
	bool __returning = false;
	if (path != NULL) {
		__increase_reference_count(path);
	}

	// Lock + NameFromLock gives the volume form ("Work:TucanStudio"); "" locks
	// the current directory. Best effort: on failure return the input.
	string_holder *in_holder = (string_holder *) ((char *) path + sizeof(aobject));
	AM_OS_PATH(in_str, in_holder->string_value);

	BPTR lock = Lock((CONST_STRPTR) in_str, ACCESS_READ);
	UBYTE buffer[1024];
	if (lock == BNULL || NameFromLock(lock, (STRPTR) buffer, sizeof(buffer)) == DOSFALSE) {
		if (lock != BNULL) UnLock(lock);
		__result.return_value.value.object_value = path;
		__increase_reference_count(path);
		goto __exit;
	}
	UnLock(lock);
	buffer[sizeof(buffer) - 1] = 0;
	__result.return_value.value.object_value = __create_string((char const *) buffer, &Am_Lang_String);

__exit: ;
	if (path != NULL) {
		__decrease_reference_count(path);
	}
	return __result;
}

function_result Am_Lang_Process_getCwd_0()
{
	function_result __result = { .has_return_value = true };

	// pr_CurrentDir read directly; no CurrentDir() round trip that could race
	// with other code changing it. Empty string when there is none.
	struct Process *proc = (struct Process *) FindTask(NULL);
	BPTR current = proc->pr_CurrentDir;
	UBYTE buffer[1024];
	if (current != BNULL && NameFromLock(current, (STRPTR) buffer, sizeof(buffer)) != DOSFALSE) {
		__result.return_value.value.object_value = __create_string((const char *) buffer, &Am_Lang_String);
	} else {
		__result.return_value.value.object_value = __create_string("", &Am_Lang_String);
	}
	return __result;
}

// The extension drawers, for every later spawn: RunningProcess hands them to
// its child as NP_Path, and the entry points above resolve bare names in them.
function_result Am_Lang_Process_setSpawnSearchPath_0(aobject * dirs)
{
	function_result __result = { .has_return_value = true };
	if (dirs != NULL) {
		string_holder *h = (string_holder *) ((char *) dirs + sizeof(aobject));
		__set_spawn_search_path((const char *) h->string_value);
	}
	__result.return_value.value.bool_value = true;
	return __result;
}
