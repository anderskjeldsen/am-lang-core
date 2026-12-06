#ifndef am_lang_os_path_h
#define am_lang_os_path_h

// AmigaDOS has no "." or ".." entries: the parent step is an empty part
// ("../x" is "/x", "a/../b" is "a//b") and the current directory is the empty
// path. Every path handed to dos.library or libnix goes through AM_OS_PATH, so
// a program may use "." and ".." on AmigaOS, MorphOS and AROS too.
//
// A path may be written Unix style, where "/" is the top of the tree and the
// first name under it is the volume: "/DH1/work/x" is "DH1:work/x". A path is
// rewritten when it starts that way or has a "." or ".." part. Anything else is
// already an AmigaDOS path and is passed on untouched: a "Volume:" or assign
// prefix is never changed, and neither is a doubled "//" or a path with a ":".
// The rewrite is textual and never makes a path longer.

#if defined(PLATFORM_AMIGAOS) || defined(PLATFORM_MORPHOS_PPC) || defined(PLATFORM_AROS)

#include <string.h>

#define AM_OS_PATH_MAX 512

static inline int am_os_path_is_dots(const char * part, size_t len)
{
	return (len == 1 && part[0] == '.') || (len == 2 && part[0] == '.' && part[1] == '.');
}

// Returns `path` itself when there is nothing to rewrite (or it doesn't fit in
// `out`), otherwise `out`.
static inline const char * am_os_path(const char * path, char * out, size_t size)
{
	if (path == NULL) {
		return path;
	}
	const char * colon = strchr(path, ':');
	const char * rest = colon != NULL ? colon + 1 : path;
	// "/Volume/rest": the first name is the volume (not "." or "..").
	size_t volume_len = 0;
	if (colon == NULL && path[0] == '/' && path[1] != '/' && path[1] != '\0') {
		volume_len = strcspn(path + 1, "/");
		if (am_os_path_is_dots(path + 1, volume_len)) {
			volume_len = 0;
		} else {
			rest = path + 1 + volume_len;
			if (*rest == '/') {
				rest++;
			}
		}
	}
	int dots = 0;
	const char * part = rest;
	for (;;) {
		size_t len = strcspn(part, "/");
		if (am_os_path_is_dots(part, len)) {
			dots = 1;
			break;
		}
		if (part[len] == '\0') {
			break;
		}
		part += len + 1;
	}
	if ((!dots && volume_len == 0) || strlen(path) >= size) {
		return path;
	}

	size_t n;
	if (volume_len > 0) {
		memcpy(out, path + 1, volume_len);
		n = volume_len;
		out[n++] = ':';
	} else {
		n = (size_t) (rest - path);
		memcpy(out, path, n);
	}
	int after_name = 0; // a name was written, its "/" separator not yet
	part = rest;
	for (;;) {
		size_t len = strcspn(part, "/");
		int last = part[len] == '\0';
		int parent = (len == 0 && !last) || (len == 2 && am_os_path_is_dots(part, len));
		if (parent) {
			if (after_name) {
				out[n++] = '/';
			}
			out[n++] = '/';
			after_name = 0;
		} else if (len > 0 && !am_os_path_is_dots(part, len)) {
			if (after_name) {
				out[n++] = '/';
			}
			memcpy(out + n, part, len);
			n += len;
			after_name = 1;
		}
		if (last) {
			break;
		}
		part += len + 1;
	}
	out[n] = '\0';
	return out;
}

// Declares `name` as the host form of the C string `source`.
#define AM_OS_PATH(name, source) \
	char name##_buffer[AM_OS_PATH_MAX]; \
	const char * name = am_os_path((source), name##_buffer, sizeof(name##_buffer))

#else

#define AM_OS_PATH(name, source) const char * name = (source)

#endif

#endif
