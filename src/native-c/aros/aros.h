#pragma once
#include <exec/types.h>
#include <proto/exec.h>
#include <string.h>

typedef struct _lib_node lib_node;

struct _lib_node {
    char *name;
	lib_node * next;
	void * lib_base;
};


void __ensure_exec();
void * __ensure_library(unsigned char * __lib_name, unsigned int version);
void __release_libraries();

/* ---- command-search path for spawned children (ported from morphos) ----
 * Process.setSpawnSearchPath() stores newline-separated dirs (the installed
 * extensions' drawers); every spawn mints a FRESH chain with
 * __build_spawn_path() and hands it to the child via NP_Path, which
 * transfers ownership (the child frees nodes + locks on exit) and REPLACES
 * the inherited path -- so the parent's own entries are copied in too.
 * 0 = nothing to add: omit the NP_Path tag. */
#include <dos/dos.h>
void __set_spawn_search_path(const char * dirs);
BPTR __build_spawn_path(void);
void __free_spawn_path(BPTR chain);
