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

/* Process.run / runAndCaptureOutput go through the Shell (system/popen), and a
 * synchronous AROS System() gives that Shell the CALLER's path: NP_Path is not
 * applied (no CLI for CLI_SYSTEM in CreateNewProc, and newcliproc.c copies the
 * old CLI's cli_CommandDir). So resolve a bare program name here, in Shell
 * order -- resident list, current dir, then the extension drawers and our (or
 * the desktop's) path -- and hand the Shell `"<full path>" <rest>`. NULL when
 * the command needs no rewrite (a path, resident, in the current dir, quoted,
 * or not found); otherwise a malloc'd string the caller frees. */
char * __resolve_shell_command(const char * cmd);
