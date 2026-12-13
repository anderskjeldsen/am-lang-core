#include <libc/core.h>
#include <Am/IO/File.h>
#include <Am/Lang/Object.h>
#include <Am/Lang/String.h>
#include <Am/Lang/Long.h>
#include <limits.h>
#include <stdio.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <errno.h>
#include <string.h>

// ── AmigaOS-family: probing a path must never ask the user for a disk ──
//
// stat() on "PROGDIR:config.json" in a process with no pr_HomeDir makes DOS
// treat PROGDIR: as an unmounted VOLUME and put up a modal "Please insert
// volume PROGDIR: in any drive" requester. An exists() probe has to be able
// to answer "no" — every caller that probes an OPTIONAL path (amlc's
// ToolConfig looking for a bundled config.json next to itself is the one
// that surfaced this) would otherwise hang the machine on a requester.
//
// The DOS idiom is pr_WindowPtr = -1 for the duration: requesters are
// suppressed and the call just fails. Scoped to the probe, so genuine
// requesters elsewhere in the program are untouched.
#if defined(PLATFORM_AMIGAOS) || defined(PLATFORM_MORPHOS_PPC) || defined(PLATFORM_AROS)
#include <exec/types.h>
#include <exec/tasks.h>
#include <exec/nodes.h>
#include <dos/dosextens.h>
#include <proto/exec.h>

static void * am_file_quiet_begin(void)
{
	struct Process * p = (struct Process *) FindTask(NULL);
	void * old;
	// Only a Process has pr_WindowPtr; a bare Task must not be written to.
	if (p == NULL || p->pr_Task.tc_Node.ln_Type != NT_PROCESS) {
		return (void *) -2;
	}
	old = (void *) p->pr_WindowPtr;
	p->pr_WindowPtr = (APTR) -1;
	return old;
}

static void am_file_quiet_end(void * old)
{
	struct Process * p;
	if (old == (void *) -2) {
		return;
	}
	p = (struct Process *) FindTask(NULL);
	if (p == NULL || p->pr_Task.tc_Node.ln_Type != NT_PROCESS) {
		return;
	}
	p->pr_WindowPtr = (APTR) old;
}

#define AM_FILE_QUIET_BEGIN void * __am_quiet = am_file_quiet_begin()
#define AM_FILE_QUIET_END   am_file_quiet_end(__am_quiet)
#else
#define AM_FILE_QUIET_BEGIN ((void) 0)
#define AM_FILE_QUIET_END   ((void) 0)
#endif
#include <stdlib.h>
#include <time.h>
#include <libc/core_inline_functions.h>
#ifdef __AROS__
#include <proto/dos.h>
#endif
#include <libc/am_os_path.h>

#ifdef __amigaos__
#include <proto/dos.h>
#include <dos/dosextens.h>
#endif

// AmigaDOS has no "." entry: the current directory is the empty path, and
// "dir/name" is only right when dir doesn't already end in ':' or '/'
// ("DH0:" + "x" is "DH0:x", not "DH0:/x", which names the parent). These map
// a directory path to what dos.library and libnix expect, and join a name onto
// it (Redmine #260). Elsewhere they are the plain POSIX forms.
static const char * am_file_dir_path(const char * dir)
{
#if defined(PLATFORM_AMIGAOS)
	if (dir[0] == '.' && dir[1] == '\0') {
		return "";
	}
	while (dir[0] == '.' && dir[1] == '/') {
		dir += 2;
	}
#endif
	return dir;
}

static int am_file_join(char * out, size_t size, const char * dir, const char * name)
{
	dir = am_file_dir_path(dir);
#if defined(PLATFORM_AMIGAOS)
	size_t len = strlen(dir);
	if (len == 0 || dir[len - 1] == ':' || dir[len - 1] == '/') {
		return snprintf(out, size, "%s%s", dir, name);
	}
#endif
	return snprintf(out, size, "%s/%s", dir, name);
}

// AmigaOS and MorphOS have no POSIX symbolic links, and their C libraries
// don't ship lstat() at all — so every "does this follow a link?" question
// collapses to plain stat() there, and the link accessors below are inert.
//
// Everywhere else the distinction MATTERS for recursive walks: stat() follows
// a symlink, so a link pointing at a directory reports S_ISDIR and a naive
// deleteRecursive() will delete THROUGH it into the target. That is not
// hypothetical — it is how a `c-libs/openssl -> /opt/homebrew/...` link got a
// Homebrew keg wiped. rm(1) uses lstat for exactly this reason.
#if defined(__amigaos__) || defined(__AMIGA__) || defined(__MORPHOS__)
#define AM_NO_SYMLINKS 1
#endif

function_result Am_IO_File__native_init_0(aobject * const this)
{
	function_result __result = { .has_return_value = false };
	bool __returning = false;
__exit: ;
	return __result;
};

function_result Am_IO_File__native_release_0(aobject * const this)
{
	function_result __result = { .has_return_value = false };
	bool __returning = false;
	
	// Check if this is a temporary file and delete it if so
	bool isTemporary = this->object_properties.class_object_properties.properties[Am_IO_File_P_temporary].nullable_value.value.bool_value;
	if (isTemporary) {
		// Delete the temporary file
		Am_IO_File_delete_0(this);
	}
	
__exit: ;
	return __result;
};

function_result Am_IO_File__native_mark_children_0(aobject * const this)
{
	function_result __result = { .has_return_value = false };
	bool __returning = false;
__exit: ;
	return __result;
};

function_result Am_IO_File_setCurrentDirectory_0(aobject * path)
{
	function_result __result = { .has_return_value = true };
	__result.return_value.value.bool_value = false;
	if (path == NULL) return __result;

	string_holder *path_string_holder = (string_holder *) ((char *) path + sizeof(aobject));
	AM_OS_PATH(os_path, path_string_holder->string_value);
	__result.return_value.value.bool_value = (chdir(os_path) == 0);
	return __result;
}

function_result Am_IO_File_getCurrentDirectory_0()
{
	function_result __result = { .has_return_value = true };
	bool __returning = false;

	char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof(cwd)) != NULL) {
		aobject * path = __create_string(cwd, &Am_Lang_String);
		__result.return_value.value.object_value = path;
		__returning = true;
    } else {
		__result.return_value.value.object_value = NULL;
		__returning = true;
    }

__exit: ;
	return __result;
};

function_result Am_IO_File_listNative_0(aobject * const this, aobject * folderFilename, aobject * list)
{
	function_result __result = { .has_return_value = false };
	bool __returning = false;

	aobject *filename = this->object_properties.class_object_properties.properties[Am_IO_File_P_filename].nullable_value.value.object_value;
	string_holder *filename_string_holder = (string_holder *) ((char *) filename + sizeof(aobject));
	AM_OS_PATH(os_filename, filename_string_holder->string_value);

#ifdef __amigaos__
	// dos.library, not libnix opendir/readdir: under MorphOS's 68k
	// emulation libnix readdir returns NO entries at all (#1168 -- am-git
	// found no pack, so every object was "not in object store"), while
	// Lock/Examine/ExNext lists them. listEntriesNative and
	// listDirectoryNames below already walk the directory this way.
	{
		const char *dir_path = am_file_dir_path(os_filename);
		BPTR lock = Lock((CONST_STRPTR) dir_path, ACCESS_READ);
		if (lock == (BPTR) NULL) {
			char msg[1024];
			snprintf(msg, sizeof(msg), "Failed to open directory '%s' (IoErr %ld)", os_filename, (long) IoErr());
			__throw_simple_exception_copy(msg, "in Am_IO_File_listNative_0", &__result);
			goto __exit;
		}
		struct FileInfoBlock *fib = (struct FileInfoBlock *) AllocDosObject(DOS_FIB, NULL);
		if (fib == NULL) {
			UnLock(lock);
			__throw_simple_exception("Out of memory listing directory", "in Am_IO_File_listNative_0", &__result);
			goto __exit;
		}
		if (Examine(lock, fib)) {
			while (ExNext(lock, fib)) {
				aobject *filename_str = __create_string((const char *) fib->fib_FileName, &Am_Lang_String);
#ifdef Am_Collections_List_ta_Am_Lang_String_f_add_0__DIRECT_NOTHROW_ABI
				Am_Collections_List_ta_Am_Lang_String_f_add_0__direct(list, filename_str);
#else
				Am_Collections_List_ta_Am_Lang_String_f_add_0(list, filename_str);
#endif
				__decrease_reference_count(filename_str);
			}
		}
		FreeDosObject(DOS_FIB, fib);
		UnLock(lock);
	}
#else
	DIR *d;
	struct dirent *dir;
	d = opendir(am_file_dir_path(os_filename));
	if (!d) {
		char msg[1024];
		snprintf(msg, sizeof(msg), "Failed to open directory '%s': %s", os_filename, strerror(errno));
		__throw_simple_exception_copy(msg, "in Am_IO_File_listNative_0", &__result);
		goto __exit;
	}
	while ((dir = readdir(d)) != NULL) {
		// Skip the synthetic self/parent entries — POSIX readdir
		// surfaces them but virtually no caller of a high-level
		// `listFiles()` wants them (recursive walks blow up on `.`,
		// counts are off by 2, etc). Matches Java / Python / Node /
		// Rust / Go stdlibs, which all filter at this same layer.
		if (dir->d_name[0] == '.' &&
		    (dir->d_name[1] == '\0' ||
		     (dir->d_name[1] == '.' && dir->d_name[2] == '\0'))) {
			continue;
		}
		aobject *filename_str = __create_string(dir->d_name, &Am_Lang_String);
#ifdef Am_Collections_List_ta_Am_Lang_String_f_add_0__DIRECT_NOTHROW_ABI
		Am_Collections_List_ta_Am_Lang_String_f_add_0__direct(list, filename_str);
#else
		Am_Collections_List_ta_Am_Lang_String_f_add_0(list, filename_str);
#endif
		__decrease_reference_count(filename_str);
	}
	closedir(d);
#endif

__exit: ;
	return __result;
};

// List only the sub-directory names of `folderFilename` — the type bit
// is read during the single listing walk, so no per-entry stat/Examine.
// Every entry with its kind (see Am.IO.DirEntry), from the listing walk
// alone: d_type on POSIX, fib_DirEntryType on AmigaOS. No stat per entry.
static void __am_io_file_push_entry(aobject * names, aobject * kinds, const char * name, int kind)
{
	aobject *name_str = __create_string(name, &Am_Lang_String);
#ifdef Am_Collections_List_ta_Am_Lang_String_f_add_0__DIRECT_NOTHROW_ABI
	Am_Collections_List_ta_Am_Lang_String_f_add_0__direct(names, name_str);
#else
	Am_Collections_List_ta_Am_Lang_String_f_add_0(names, name_str);
#endif
	__decrease_reference_count(name_str);
#ifdef Am_Collections_List_ta_Am_Lang_Int_f_add_0__DIRECT_NOTHROW_ABI
	Am_Collections_List_ta_Am_Lang_Int_f_add_0__direct(kinds, kind);
#else
	Am_Collections_List_ta_Am_Lang_Int_f_add_0(kinds, kind);
#endif
}

function_result Am_IO_File_listEntriesNative_0(aobject * const this, aobject * folderFilename, aobject * names, aobject * kinds)
{
	function_result __result = { .has_return_value = false };
	bool __returning = false;
	aobject *filename = this->object_properties.class_object_properties.properties[Am_IO_File_P_filename].nullable_value.value.object_value;
	string_holder *filename_string_holder = (string_holder *) ((char *) filename + sizeof(aobject));
	AM_OS_PATH(os_filename, filename_string_holder->string_value);
	const char *dir_path = am_file_dir_path(os_filename);
#ifdef __amigaos__
	BPTR lock = Lock((CONST_STRPTR) dir_path, ACCESS_READ);
	if (lock == (BPTR) NULL) {
		char msg[1024];
		snprintf(msg, sizeof(msg), "Failed to open directory '%s' (IoErr %ld)", dir_path, (long) IoErr());
		__throw_simple_exception_copy(msg, "in Am_IO_File_listEntriesNative_0", &__result);
		goto __exit;
	}
	struct FileInfoBlock *fib = (struct FileInfoBlock *) AllocDosObject(DOS_FIB, NULL);
	if (fib == NULL) {
		UnLock(lock);
		__throw_simple_exception("Out of memory listing directory", "in Am_IO_File_listEntriesNative_0", &__result);
		goto __exit;
	}
	if (Examine(lock, fib)) {
		while (ExNext(lock, fib)) {
			LONG t = fib->fib_DirEntryType;
			int kind = (t == ST_SOFTLINK) ? 3 : (t > 0 ? 2 : 1);
			__am_io_file_push_entry(names, kinds, (const char *) fib->fib_FileName, kind);
		}
	}
	FreeDosObject(DOS_FIB, fib);
	UnLock(lock);
#else
	DIR *d = opendir(dir_path);
	if (!d) {
		char msg[1024];
		snprintf(msg, sizeof(msg), "Failed to open directory '%s': %s", dir_path, strerror(errno));
		__throw_simple_exception_copy(msg, "in Am_IO_File_listEntriesNative_0", &__result);
		goto __exit;
	}
	struct dirent *dir;
	while ((dir = readdir(d)) != NULL) {
		if (dir->d_name[0] == '.' &&
		    (dir->d_name[1] == '\0' ||
		     (dir->d_name[1] == '.' && dir->d_name[2] == '\0'))) {
			continue;
		}
		int kind = 0;
#ifdef DT_DIR
		if (dir->d_type == DT_DIR) kind = 2;
		else if (dir->d_type == DT_REG) kind = 1;
		else if (dir->d_type == DT_LNK) kind = 3;
#endif
		__am_io_file_push_entry(names, kinds, dir->d_name, kind);
	}
	closedir(d);
#endif
__exit: ;
	return __result;
};

function_result Am_IO_File_listDirsNative_0(aobject * const this, aobject * folderFilename, aobject * list)
{
	function_result __result = { .has_return_value = false };
	bool __returning = false;

	aobject *filename = this->object_properties.class_object_properties.properties[Am_IO_File_P_filename].nullable_value.value.object_value;
	string_holder *filename_string_holder = (string_holder *) ((char *) filename + sizeof(aobject));
	AM_OS_PATH(os_filename, filename_string_holder->string_value);
	const char *dir_path = am_file_dir_path(os_filename);

#ifdef __amigaos__
	// dos.library walk: Lock + Examine + ExNext gives every entry's
	// fib_DirEntryType in one pass (each ExNext is one packet — the
	// stat() fallback would be Lock+Examine+UnLock per entry through
	// libnix). FIB must be longword-aligned → AllocDosObject.
	BPTR lock = Lock((CONST_STRPTR) dir_path, ACCESS_READ);
	if (lock == (BPTR) NULL) {
		char msg[1024];
		snprintf(msg, sizeof(msg), "Failed to open directory '%s' (IoErr %ld)", dir_path, (long) IoErr());
		__throw_simple_exception_copy(msg, "in Am_IO_File_listDirsNative_0", &__result);
		goto __exit;
	}
	struct FileInfoBlock *fib = (struct FileInfoBlock *) AllocDosObject(DOS_FIB, NULL);
	if (fib == NULL) {
		UnLock(lock);
		__throw_simple_exception("Out of memory listing directory", "in Am_IO_File_listDirsNative_0", &__result);
		goto __exit;
	}
	if (Examine(lock, fib)) {
		while (ExNext(lock, fib)) {
			// >0 = directory-kind. Exclude ST_SOFTLINK (3): it may
			// resolve to a file, and following links during a scan
			// invites cycles.
			LONG t = fib->fib_DirEntryType;
			if (t > 0 && t != ST_SOFTLINK) {
				aobject *name_str = __create_string((const char *) fib->fib_FileName, &Am_Lang_String);
#ifdef Am_Collections_List_ta_Am_Lang_String_f_add_0__DIRECT_NOTHROW_ABI
				Am_Collections_List_ta_Am_Lang_String_f_add_0__direct(list, name_str);
#else
				Am_Collections_List_ta_Am_Lang_String_f_add_0(list, name_str);
#endif
				__decrease_reference_count(name_str);
			}
		}
	}
	FreeDosObject(DOS_FIB, fib);
	UnLock(lock);
#else
	DIR *d = opendir(dir_path);
	if (!d) {
		char msg[1024];
		snprintf(msg, sizeof(msg), "Failed to open directory '%s': %s", dir_path, strerror(errno));
		__throw_simple_exception_copy(msg, "in Am_IO_File_listDirsNative_0", &__result);
		goto __exit;
	}
	struct dirent *dir;
	while ((dir = readdir(d)) != NULL) {
		if (dir->d_name[0] == '.' &&
		    (dir->d_name[1] == '\0' ||
		     (dir->d_name[1] == '.' && dir->d_name[2] == '\0'))) {
			continue;
		}
		bool is_dir = false;
		bool need_stat = true;
#ifdef DT_DIR
		if (dir->d_type != DT_UNKNOWN) {
			is_dir = (dir->d_type == DT_DIR);
			need_stat = false;
		}
#endif
		if (need_stat) {
			// Listing didn't report the type (no d_type, or the
			// filesystem returns DT_UNKNOWN) — one stat for this entry.
			char full[PATH_MAX];
			int n = am_file_join(full, sizeof(full), dir_path, dir->d_name);
			struct stat s;
			is_dir = (n > 0 && n < (int) sizeof(full)
				&& stat(full, &s) == 0 && S_ISDIR(s.st_mode));
		}
		if (is_dir) {
			aobject *name_str = __create_string(dir->d_name, &Am_Lang_String);
#ifdef Am_Collections_List_ta_Am_Lang_String_f_add_0__DIRECT_NOTHROW_ABI
			Am_Collections_List_ta_Am_Lang_String_f_add_0__direct(list, name_str);
#else
			Am_Collections_List_ta_Am_Lang_String_f_add_0(list, name_str);
#endif
			__decrease_reference_count(name_str);
		}
	}
	closedir(d);
#endif

__exit: ;
	return __result;
};

// True when this path IS a symbolic link (never follows it). Always false on
// AmigaOS/MorphOS, which have no symlinks. Recursive walkers must consult
// this BEFORE isDirectory(), which deliberately keeps stat/test -d semantics.
function_result Am_IO_File_isSymbolicLink_0(aobject * const this)
{
	function_result __result = { .has_return_value = true };
	bool __returning = false;

#ifdef AM_NO_SYMLINKS
	__result.return_value.value.bool_value = false;
#else
	aobject *filename = this->object_properties.class_object_properties.properties[Am_IO_File_P_filename].nullable_value.value.object_value;
	string_holder *filename_string_holder = (string_holder *) ((char *) filename + sizeof(aobject));
	AM_OS_PATH(os_filename, filename_string_holder->string_value);

	struct stat s;
	AM_FILE_QUIET_BEGIN;
	__result.return_value.value.bool_value =
		(lstat(os_filename, &s) == 0 && S_ISLNK(s.st_mode));
	AM_FILE_QUIET_END;
#endif

__exit: ;
	return __result;
};

// The target path a symbolic link points at, or null when this is not a link
// (or on platforms without symlinks). The target is returned verbatim — it may
// be relative to the link's own directory.
function_result Am_IO_File_readLinkNative_0(aobject * const this)
{
	function_result __result = { .has_return_value = true };
	bool __returning = false;

#ifdef AM_NO_SYMLINKS
	__result.return_value.value.object_value = NULL;
#else
	aobject *filename = this->object_properties.class_object_properties.properties[Am_IO_File_P_filename].nullable_value.value.object_value;
	string_holder *filename_string_holder = (string_holder *) ((char *) filename + sizeof(aobject));
	AM_OS_PATH(os_filename, filename_string_holder->string_value);

	char buffer[PATH_MAX + 1];
	ssize_t len = readlink(os_filename, buffer, PATH_MAX);
	if (len < 0) {
		__result.return_value.value.object_value = NULL;
	} else {
		// readlink does NOT NUL-terminate.
		buffer[len] = '\0';
		__result.return_value.value.object_value = __create_string(buffer, &Am_Lang_String);
	}
#endif

__exit: ;
	return __result;
};

// Creates `linkPath` as a symbolic link pointing at `target`. False on
// platforms without symlinks, and false if linkPath already exists.
// One lstat (stat where there are no symlinks) for dirPath/name, joined in a
// stack buffer: no File object and no path String per entry. Only the fields
// a stat-cache comparison needs are reported.
function_result Am_IO_File_statEntry_0(aobject * dirPath, aobject * name, aobject * out)
{
	function_result __result = { .has_return_value = true };
	string_holder *dir_string_holder = (string_holder *) ((char *) dirPath + sizeof(aobject));
	string_holder *name_string_holder = (string_holder *) ((char *) name + sizeof(aobject));
	array_holder *oah = (array_holder *) ((char *) out + sizeof(aobject));
	__result.return_value.value.bool_value = false;
	if (oah->size < 3 || oah->item_size != sizeof(long long)) {
		return __result;
	}
	char path[4096];
	int n = am_file_join(path, sizeof(path), dir_string_holder->string_value, name_string_holder->string_value);
	if (n < 0 || n >= (int) sizeof(path)) {
		return __result;
	}
	struct stat s;
	int ok;
	AM_OS_PATH(os_joined, path);
	AM_FILE_QUIET_BEGIN;
#ifdef AM_NO_SYMLINKS
	ok = (stat(os_joined, &s) == 0);
#else
	ok = (lstat(os_joined, &s) == 0);
#endif
	AM_FILE_QUIET_END;
	if (!ok) {
		return __result;
	}
	long long *o = (long long *) oah->array_data;
	o[0] = (long long) s.st_size;
	o[1] = (long long) s.st_mtime;
	long long kind = 0;
	if (S_ISDIR(s.st_mode)) kind = 2;
	else if (S_ISREG(s.st_mode)) kind = 1;
#ifndef AM_NO_SYMLINKS
	else if (S_ISLNK(s.st_mode)) kind = 3;
#endif
	o[2] = kind;
	__result.return_value.value.bool_value = true;
	return __result;
}

function_result Am_IO_File_createSymbolicLink_0(aobject * linkPath, aobject * target)
{
	function_result __result = { .has_return_value = true };
	bool __returning = false;

#ifdef AM_NO_SYMLINKS
	__result.return_value.value.bool_value = false;
#else
	string_holder *link_string_holder = (string_holder *) ((char *) linkPath + sizeof(aobject));
	string_holder *target_string_holder = (string_holder *) ((char *) target + sizeof(aobject));

	__result.return_value.value.bool_value =
		(symlink(target_string_holder->string_value, link_string_holder->string_value) == 0);
#endif

__exit: ;
	return __result;
};

function_result Am_IO_File_isDirectory_0(aobject * const this)
{
	function_result __result = { .has_return_value = true };
	bool __returning = false;

	aobject *filename = this->object_properties.class_object_properties.properties[Am_IO_File_P_filename].nullable_value.value.object_value;
	string_holder *filename_string_holder = (string_holder *) ((char *) filename + sizeof(aobject));
	AM_OS_PATH(os_filename, filename_string_holder->string_value);
	
	struct stat s;
	int __stat_ok;

	AM_FILE_QUIET_BEGIN;
	__stat_ok = (stat(os_filename, &s) == 0);
	AM_FILE_QUIET_END;
	if (__stat_ok) {
		__result.return_value.value.bool_value = S_ISDIR(s.st_mode);		
    } else {
		__throw_simple_exception("Failed to check if file is directory", "in Am_IO_File_isDirectory_0", &__result);
		goto __exit;
    }
__exit: ;
	return __result;
};

// File metadata methods
function_result Am_IO_File_exists_0(aobject * const this)
{
	function_result __result = { .has_return_value = true };
	bool __returning = false;

	aobject *filename = this->object_properties.class_object_properties.properties[Am_IO_File_P_filename].nullable_value.value.object_value;
	string_holder *filename_string_holder = (string_holder *) ((char *) filename + sizeof(aobject));
	AM_OS_PATH(os_filename, filename_string_holder->string_value);
	
	struct stat s;
	AM_FILE_QUIET_BEGIN;
	__result.return_value.value.bool_value = (stat(os_filename, &s) == 0);
	AM_FILE_QUIET_END;

__exit: ;
	return __result;
};

function_result Am_IO_File_getSize_0(aobject * const this)
{
	function_result __result = { .has_return_value = true };
	bool __returning = false;

	aobject *filename = this->object_properties.class_object_properties.properties[Am_IO_File_P_filename].nullable_value.value.object_value;
	string_holder *filename_string_holder = (string_holder *) ((char *) filename + sizeof(aobject));
	AM_OS_PATH(os_filename, filename_string_holder->string_value);
	
	struct stat s;
	int __stat_ok;
	AM_FILE_QUIET_BEGIN;
	__stat_ok = (stat(os_filename, &s) == 0);
	AM_FILE_QUIET_END;
	if (__stat_ok) {
		__result.return_value.value.long_value = (long long)s.st_size;
	} else {
		__result.return_value.value.long_value = -1LL;
	}

__exit: ;
	return __result;
};

function_result Am_IO_File_getLastModified_0(aobject * const this)
{
	function_result __result = { .has_return_value = true };
	bool __returning = false;

	aobject *filename = this->object_properties.class_object_properties.properties[Am_IO_File_P_filename].nullable_value.value.object_value;
	string_holder *filename_string_holder = (string_holder *) ((char *) filename + sizeof(aobject));
	AM_OS_PATH(os_filename, filename_string_holder->string_value);
	
	struct stat s;
	int __stat_ok;
	AM_FILE_QUIET_BEGIN;
	__stat_ok = (stat(os_filename, &s) == 0);
	AM_FILE_QUIET_END;
	if (__stat_ok) {
		// Convert time_t to milliseconds since epoch
		__result.return_value.value.long_value = (long long)s.st_mtime * 1000LL;
	} else {
		__result.return_value.value.long_value = 0LL;
	}

__exit: ;
	return __result;
};

function_result Am_IO_File_canRead_0(aobject * const this)
{
	function_result __result = { .has_return_value = true };
	bool __returning = false;

	aobject *filename = this->object_properties.class_object_properties.properties[Am_IO_File_P_filename].nullable_value.value.object_value;
	string_holder *filename_string_holder = (string_holder *) ((char *) filename + sizeof(aobject));
	AM_OS_PATH(os_filename, filename_string_holder->string_value);
	
	__result.return_value.value.bool_value = (access(os_filename, R_OK) == 0);

__exit: ;
	return __result;
};

function_result Am_IO_File_canWrite_0(aobject * const this)
{
	function_result __result = { .has_return_value = true };
	bool __returning = false;

	aobject *filename = this->object_properties.class_object_properties.properties[Am_IO_File_P_filename].nullable_value.value.object_value;
	string_holder *filename_string_holder = (string_holder *) ((char *) filename + sizeof(aobject));
	AM_OS_PATH(os_filename, filename_string_holder->string_value);
	
	__result.return_value.value.bool_value = (access(os_filename, W_OK) == 0);

__exit: ;
	return __result;
};

// File operations methods
function_result Am_IO_File_delete_0(aobject * const this)
{
	function_result __result = { .has_return_value = true };
	bool __returning = false;

	aobject *filename = this->object_properties.class_object_properties.properties[Am_IO_File_P_filename].nullable_value.value.object_value;
	string_holder *filename_string_holder = (string_holder *) ((char *) filename + sizeof(aobject));
	AM_OS_PATH(os_filename, filename_string_holder->string_value);
	
	struct stat s;
	int result;

	// lstat, NOT stat: a symlink must be unlinked, never followed. With stat
	// a link pointing at a directory reported S_ISDIR and we called rmdir()
	// on the LINK path, which fails with ENOTDIR — symlinks to directories
	// were previously undeletable. Matches rm(1).
#ifdef AM_NO_SYMLINKS
	if (stat(os_filename, &s) == 0) {
		if (S_ISDIR(s.st_mode)) {
			result = rmdir(os_filename);
		} else {
			result = unlink(os_filename);
		}
		__result.return_value.value.bool_value = (result == 0);
	} else {
		__result.return_value.value.bool_value = false;
	}
#else
	if (lstat(os_filename, &s) == 0) {
		if (S_ISLNK(s.st_mode)) {
			// Unlink the link itself; the target is left alone. Also the only
			// way a DANGLING link can be removed (stat would say it does not
			// exist and we would skip it forever).
			result = unlink(os_filename);
		} else if (S_ISDIR(s.st_mode)) {
			result = rmdir(os_filename);
		} else {
			result = unlink(os_filename);
		}
		__result.return_value.value.bool_value = (result == 0);
	} else {
		__result.return_value.value.bool_value = false;
	}
#endif

__exit: ;
	return __result;
};

function_result Am_IO_File_createDirectory_0(aobject * path)
{
	function_result __result = { .has_return_value = true };
	bool __returning = false;

	string_holder *path_string_holder = (string_holder *) ((char *) path + sizeof(aobject));
	AM_OS_PATH(os_path, path_string_holder->string_value);
	
#ifdef _WIN32
	int result = _mkdir(os_path);
#elif defined(__AROS__)
	// AROS: go straight to dos.library, like the MakeDir command. The posixc
	// mkdir() refused Amiga paths such as "Work:Test" from Tucan Studio's
	// New-workspace view although MakeDir created the same directory fine.
	BPTR aros_lock = CreateDir((CONST_STRPTR) os_path);
	int result = -1;
	if (aros_lock != BNULL) {
		UnLock(aros_lock);
		result = 0;
	}
#else
	int result = mkdir(os_path, 0755);
#endif
	
	__result.return_value.value.bool_value = (result == 0);

__exit: ;
	return __result;
};

function_result Am_IO_File_copy_0(aobject * const this, aobject * destination)
{
	function_result __result = { .has_return_value = true };
	bool __returning = false;

	aobject *source_filename = this->object_properties.class_object_properties.properties[Am_IO_File_P_filename].nullable_value.value.object_value;
	string_holder *source_string_holder = (string_holder *) ((char *) source_filename + sizeof(aobject));
	AM_OS_PATH(os_source, source_string_holder->string_value);
	string_holder *dest_string_holder = (string_holder *) ((char *) destination + sizeof(aobject));
	AM_OS_PATH(os_dest, dest_string_holder->string_value);
	
	FILE *src = fopen(os_source, "rb");
	if (!src) {
		__result.return_value.value.bool_value = false;
		goto __exit;
	}
	
	FILE *dst = fopen(os_dest, "wb");
	if (!dst) {
		fclose(src);
		__result.return_value.value.bool_value = false;
		goto __exit;
	}
	
	char buffer[8192];
	size_t bytes;
	bool success = true;
	
	while ((bytes = fread(buffer, 1, sizeof(buffer), src)) > 0) {
		if (fwrite(buffer, 1, bytes, dst) != bytes) {
			success = false;
			break;
		}
	}
	
	fclose(src);
	fclose(dst);
	
	__result.return_value.value.bool_value = success;

__exit: ;
	return __result;
};

function_result Am_IO_File_move_0(aobject * const this, aobject * destination)
{
	function_result __result = { .has_return_value = true };
	bool __returning = false;

	aobject *source_filename = this->object_properties.class_object_properties.properties[Am_IO_File_P_filename].nullable_value.value.object_value;
	string_holder *source_string_holder = (string_holder *) ((char *) source_filename + sizeof(aobject));
	AM_OS_PATH(os_source, source_string_holder->string_value);
	string_holder *dest_string_holder = (string_holder *) ((char *) destination + sizeof(aobject));
	AM_OS_PATH(os_dest, dest_string_holder->string_value);
	
	int result = rename(os_source, os_dest);
	__result.return_value.value.bool_value = (result == 0);

__exit: ;
	return __result;
};

function_result Am_IO_File_createTempFileInternal_0(aobject * pathPrefix, aobject * suffix)
{
	function_result __result = { .has_return_value = true };
	bool __returning = false;

	string_holder *prefix_string_holder = (string_holder *) ((char *) pathPrefix + sizeof(aobject));
	AM_OS_PATH(os_prefix, prefix_string_holder->string_value);
	string_holder *suffix_string_holder = (string_holder *) ((char *) suffix + sizeof(aobject));

	// The path arrives already joined. File.createTempFile() resolved the
	// directory -- falling back to FileNativeHelper.getSystemTempFolder(),
	// which is "/tmp" here and the "T:" assign on AmigaOS-like systems -- and
	// spelled the join with joinPath(). Nothing here has to guess what a path
	// looks like on this host; the only job left is making the name unique.
	char temp_template[512];
	snprintf(temp_template, sizeof(temp_template), "%s_XXXXXX",
		os_prefix);

	// Use mkstemp for safe temporary file creation
	char temp_filename[512];
	strcpy(temp_filename, temp_template);

	int fd = mkstemp(temp_filename);
	if (fd == -1) {
		__result.return_value.value.object_value = NULL;
	} else {
		close(fd); // Close the file descriptor, the file now exists on disk

		// Now add the suffix by renaming the file
		char final_filename[512];
		snprintf(final_filename, sizeof(final_filename), "%s%s", temp_filename, suffix_string_holder->string_value);

		if (rename(temp_filename, final_filename) != 0) {
			// If rename fails, clean up and return null
			unlink(temp_filename);
			__result.return_value.value.object_value = NULL;
		} else {
			// Return the final filename as a String
			aobject *temp_name_str = __create_string(final_filename, &Am_Lang_String);
			__result.return_value.value.object_value = temp_name_str;
		}
	}

__exit: ;
	return __result;
};


