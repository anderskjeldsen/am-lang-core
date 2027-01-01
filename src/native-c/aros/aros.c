#include <libc/core.h>
#include <aros/aros.h>
#include <exec/types.h>
#include <proto/exec.h>
#include <string.h>
#include <exec/memory.h>
#include <dos/dos.h>
#include <dos/dosextens.h>
#include <proto/dos.h>
#include <libc/core_inline_functions.h>

lib_node *__first_lib_node = NULL;

void __ensure_exec() {
	if (SysBase == NULL) {
		SysBase = *((struct ExecBase **)4UL);
	}
}

void * __ensure_library(unsigned char * __lib_name, unsigned int version)
{
	lib_node * __current_lib_node = __first_lib_node;
	while ( __current_lib_node != NULL) {
		if ( strcmp(__current_lib_node->name, __lib_name) == 0 ) {
			break;
		}
		__current_lib_node = __current_lib_node->next;
	}
	if (__current_lib_node != NULL) {
		return __current_lib_node->lib_base;
	} else {
		__current_lib_node = (lib_node *) malloc(sizeof(lib_node));
		__current_lib_node->name = __lib_name;
		__current_lib_node->next = __first_lib_node;
		__ensure_exec();
		__current_lib_node->lib_base = OpenLibrary(__lib_name, version);
		printf("Library %s ptr %d\n", __lib_name, (unsigned int) __current_lib_node->lib_base);
		__first_lib_node = __current_lib_node;
		return __first_lib_node->lib_base;
	}
}

void __release_libraries() {
	lib_node * __current_lib_node = __first_lib_node;
	__first_lib_node = NULL;
	while ( __current_lib_node != NULL) {
		lib_node *next = __current_lib_node->next;
		CloseLibrary(__current_lib_node->lib_base);
		free(__current_lib_node);
		__current_lib_node = next;
	}	
}


/* ---- command-search path for spawned children (see aros.h) ---------- */

struct __sp_node { BPTR pn_Next; BPTR pn_Lock; };

static char * __spawn_dirs = NULL;

void __set_spawn_search_path(const char * dirs)
{
	if (__spawn_dirs != NULL) {
		FreeVec(__spawn_dirs);
		__spawn_dirs = NULL;
	}
	if (dirs != NULL && dirs[0] != 0) {
		ULONG n = (ULONG) strlen(dirs);
		__spawn_dirs = (char *) AllocVec(n + 1, MEMF_ANY);
		if (__spawn_dirs != NULL) {
			memcpy(__spawn_dirs, dirs, n + 1);
		}
	}
}

void __free_spawn_path(BPTR chain)
{
	struct __sp_node * n = (struct __sp_node *) BADDR(chain);
	while (n != NULL) {
		struct __sp_node * next = (struct __sp_node *) BADDR(n->pn_Next);
		if (n->pn_Lock != BNULL) UnLock(n->pn_Lock);
		FreeVec(n);
		n = next;
	}
}

static struct __sp_node * __sp_append(struct __sp_node ** head,
                                      struct __sp_node ** tail, BPTR lock)
{
	struct __sp_node * n = (struct __sp_node *)
		AllocVec(sizeof(struct __sp_node), MEMF_CLEAR | MEMF_PUBLIC);
	if (n == NULL) {
		UnLock(lock);
		return NULL;
	}
	n->pn_Lock = lock;
	if (*tail != NULL) (*tail)->pn_Next = MKBADDR(n); else *head = n;
	*tail = n;
	return n;
}

/* Our own CLI's path; started from an icon there is none, so borrow the
 * desktop's (Wanderer on AROS), which the startup Path commands built. */
static struct CommandLineInterface * __effective_path_cli(void)
{
	static const char * const desktop_names[] = { "Wanderer", "Workbench", NULL };
	struct Process * self = (struct Process *) FindTask(NULL);
	struct CommandLineInterface * own = (struct CommandLineInterface *) BADDR(self->pr_CLI);
	int i;
	if (own != NULL && own->cli_CommandDir != BNULL) return own;
	for (i = 0; desktop_names[i] != NULL; i++) {
		struct Task * t;
		Forbid();
		t = FindTask((CONST_STRPTR) desktop_names[i]);
		if (t != NULL && t->tc_Node.ln_Type == NT_PROCESS) {
			struct CommandLineInterface * wb =
				(struct CommandLineInterface *) BADDR(((struct Process *) t)->pr_CLI);
			if (wb != NULL && wb->cli_CommandDir != BNULL) {
				Permit();
				return wb;
			}
		}
		Permit();
	}
	return own;
}

BPTR __build_spawn_path(void)
{
	struct __sp_node * head = NULL;
	struct __sp_node * tail = NULL;
	struct CommandLineInterface * cli;

	if (__spawn_dirs == NULL || __spawn_dirs[0] == 0) {
		struct Process * me = (struct Process *) FindTask(NULL);
		struct CommandLineInterface * own = (struct CommandLineInterface *) BADDR(me->pr_CLI);
		if (own != NULL && own->cli_CommandDir != BNULL) return BNULL;
	}
	/* Ours first, so an extension's tool wins over a same-named system one. */
	if (__spawn_dirs != NULL) {
		const char * p = __spawn_dirs;
		char buf[256];
		while (*p != 0) {
			int i = 0;
			while (*p != 0 && *p != '\n' && i < (int) sizeof(buf) - 1) buf[i++] = *p++;
			buf[i] = 0;
			while (*p == '\n') p++;
			if (i > 0) {
				BPTR l = Lock((CONST_STRPTR) buf, ACCESS_READ);
				if (l != BNULL && __sp_append(&head, &tail, l) == NULL) {
					__free_spawn_path(head ? MKBADDR(head) : BNULL);
					return BNULL;
				}
			}
		}
	}
	/* Then a DupLock'd copy of the parent's entries (NP_Path replaces). */
	cli = __effective_path_cli();
	if (cli != NULL) {
		struct __sp_node * pn = (struct __sp_node *) BADDR(cli->cli_CommandDir);
		while (pn != NULL) {
			if (pn->pn_Lock != BNULL) {
				BPTR d = DupLock(pn->pn_Lock);
				if (d != BNULL && __sp_append(&head, &tail, d) == NULL) {
					__free_spawn_path(head ? MKBADDR(head) : BNULL);
					return BNULL;
				}
			}
			pn = (struct __sp_node *) BADDR(pn->pn_Next);
		}
	}
	return head != NULL ? MKBADDR(head) : BNULL;
}

/* TRUE when `path` names a plain file. Looked up, never loaded: the
 * candidates are compilers and servers of many megabytes. */
static BOOL __is_plain_file(CONST_STRPTR path)
{
	BOOL file = FALSE;
	BPTR l = Lock(path, ACCESS_READ);
	if (l != BNULL) {
		struct FileInfoBlock * fib = (struct FileInfoBlock *) AllocDosObject(DOS_FIB, NULL);
		if (fib != NULL) {
			if (Examine(l, fib) && fib->fib_DirEntryType < 0) file = TRUE;
			FreeDosObject(DOS_FIB, fib);
		}
		UnLock(l);
	}
	return file;
}

char * __resolve_shell_command(const char * cmd)
{
	char name[256];
	char full[512];
	const char * rest;
	int n = 0;
	BOOL found = FALSE;
	BPTR chain;
	struct __sp_node * pn;

	if (cmd == NULL) return NULL;
	while (*cmd == ' ' || *cmd == '\t') cmd++;
	/* A quoted program name was spelled out by the caller: leave it. */
	if (*cmd == '"' || *cmd == 0) return NULL;
	rest = cmd;
	while (*rest != 0 && *rest != ' ' && *rest != '\t' && *rest != '\n') {
		/* A path ("Work:x/amlc", "bin/amlc") is the caller's answer, and so
		 * is a redirection glued to the name. */
		if (*rest == ':' || *rest == '/' || *rest == '>' || *rest == '<') return NULL;
		if (n >= (int) sizeof(name) - 1) return NULL;
		name[n++] = *rest++;
	}
	name[n] = 0;

	/* The shell's own order first: resident commands, then the current
	 * directory (the workspace). What it finds there it finds without us. */
	Forbid();
	found = FindSegment((CONST_STRPTR) name, NULL, FALSE) != NULL
	     || FindSegment((CONST_STRPTR) name, NULL, TRUE) != NULL;
	Permit();
	if (found || __is_plain_file((CONST_STRPTR) name)) return NULL;

	/* Then the extension drawers, followed by our (or the desktop's) path. */
	chain = __build_spawn_path();
	found = FALSE;
	for (pn = (struct __sp_node *) BADDR(chain); pn != NULL && !found;
	     pn = (struct __sp_node *) BADDR(pn->pn_Next)) {
		if (pn->pn_Lock != BNULL
		        && NameFromLock(pn->pn_Lock, (STRPTR) full, sizeof(full))
		        && AddPart((STRPTR) full, (CONST_STRPTR) name, sizeof(full))
		        && __is_plain_file((CONST_STRPTR) full)) {
			found = TRUE;
		}
	}
	__free_spawn_path(chain);
	if (!found) return NULL;   /* the shell tries C: and reports the rest */

	{
		size_t flen = strlen(full);
		size_t rlen = strlen(rest);
		char * out = (char *) malloc(flen + rlen + 3);
		if (out == NULL) return NULL;
		out[0] = '"';
		memcpy(out + 1, full, flen);
		out[flen + 1] = '"';
		memcpy(out + flen + 2, rest, rlen + 1);
		return out;
	}
}
