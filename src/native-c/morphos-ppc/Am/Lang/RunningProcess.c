// Async child-process wrapper for AmigaOS — Phase E.6.
//
// Architecture (proven in HandlerTest/parent.c against child2):
//
//   - We spawn a custom-handler Process. It owns a public MsgPort
//     and serves DOS packets (ACTION_FINDINPUT, ACTION_WRITE,
//     ACTION_READ, ACTION_END, ACTION_DIE, etc.) directly from
//     two shared ring buffers:
//        * out_ring  — child writes go here; AmLang's tryReadOutput
//                      pops from it.
//        * in_ring   — AmLang's writeInput pushes here; child's
//                      ACTION_READ pops from it (or defers).
//
//   - The child is spawned via LoadSeg + CreateNewProcTags with:
//        NP_Input        = FakeFileHandle pointing at handler port
//        NP_Output       = same (separate FH, same handler)
//        NP_ConsoleTask  = handler port  → child's Open("*") routes
//                                          to us (where bebbossh's
//                                          password prompts live)
//        NP_Cli          = TRUE          → libnix's CLI-startup
//                                          path is honoured
//        NP_Arguments    = command-tail string
//        NP_ExitCode     = exit callback → flips state->child_exited
//
//   Why this avoids the prior PIPE:-based design's traps:
//   - Queue-Handler PIPE: buffers all writes until writer-close;
//     interactive children never get to flush. Our handler delivers
//     every byte immediately into the ring buffer (no batching).
//   - SystemTagList derives the child's pr_ConsoleTask from its
//     SYS_Input handler, ignoring NP_ConsoleTask in the tag list.
//     By calling CreateNewProcTags directly we keep NP_ConsoleTask
//     authoritative, so bebbossh's Open("*") lands on us.

#include <libc/core.h>
#include <Am/Lang/RunningProcess.h>
#include <morphos-ppc/Am/Lang/RunningProcess.h>
#include <Am/Lang/ClassRef.h>
#include <Am/Lang/String.h>
#include <Am/Lang/Object.h>
#include <Am/Lang/Bool.h>
#include <Am/Lang/UByte.h>
#include <Am/Lang/Array.h>
#include <libc/core_inline_functions.h>
#include <libc/am_os_path.h>

#include <morphos-ppc/morphos.h>

#include <exec/types.h>
#include <exec/execbase.h>
#include <exec/memory.h>
#include <exec/ports.h>
#include <exec/io.h>
#include <devices/timer.h>
#include <dos/dos.h>
#include <dos/dosextens.h>
#include <dos/dostags.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <utility/tagitem.h>

#include <string.h>

// Task name of the pipe-handler Process RunningProcess spawns per
// child. Used for NP_Name and the exit-time FindTask sweep - keep the
// two in sync via this define. 
#define RP_TTY_TASK_NAME "AmLangTTY"

// =================================================================
// Diagnostic log (same shape as before — invaluable for debugging
// the dos.library handler protocol)
// =================================================================

static BPTR g_log_fh = 0;
static BOOL g_log_open_attempted = FALSE;
static char g_log_path[64] = { 0 };

// Compile-time gate for the per-packet "hnd RX type=" / wake-stats
// chatter. Once the handler bridge is proven to work end-to-end (we
// passed that point on 2026-06-05 with bebbossh's interactive SSH
// shell), the per-packet logging is pure overhead — bebbossh's idle
// polling fires ACTION_EXAMINE_FH dozens of times per second, and
// each line is a synchronous disk Write that drags amStudio down
// (visibly so on quit/teardown when the log buffer flushes). Define
// `RP_VERBOSE_LOG` at compile time to re-enable for diagnostics.
#ifndef RP_VERBOSE_LOG
#  define RP_VERBOSE_LOG 0
#endif

static const char * const RP_LOG_PATHS[] = {
    "PROGDIR:tty.log",
    "SYS:tty.log",
    "T:amStudio-tty.log",
    "RAM:amStudio-tty.log",
    NULL
};

static void rp_log_open(void) {
    if (g_log_open_attempted) return;
    g_log_open_attempted = TRUE;
#if !RP_VERBOSE_LOG
    // Logging disabled: never open the file, so every rp_log_str /
    // rp_log_event stays a no-op (they early-out on g_log_fh == 0).
    g_log_path[0] = 0;
    return;
#endif
    for (int i = 0; RP_LOG_PATHS[i] != NULL; i++) {
        g_log_fh = Open((CONST_STRPTR) RP_LOG_PATHS[i], MODE_NEWFILE);
        if (g_log_fh != 0) {
            const char * src = RP_LOG_PATHS[i];
            int j = 0;
            while (src[j] != 0 && j < (int) sizeof(g_log_path) - 1) {
                g_log_path[j] = src[j]; j++;
            }
            g_log_path[j] = 0;
            return;
        }
    }
    g_log_path[0] = 0;
}

static void rp_log_str(const char * s) {
    if (g_log_fh == 0) return;
    Write(g_log_fh, (APTR) s, (LONG) strlen(s));
    Flush(g_log_fh);
}

static void rp_log_event(const char * msg, LONG val) {
    if (g_log_fh == 0) return;
    char buf[160]; int p = 0;
    while (*msg) buf[p++] = *msg++;
    buf[p++] = ' ';
    BOOL neg = FALSE; LONG v = val;
    if (v < 0) { neg = TRUE; v = -v; }
    char tmp[12]; int t = 0;
    if (v == 0) tmp[t++] = '0';
    while (v > 0) { tmp[t++] = (char)('0' + (v % 10)); v /= 10; }
    if (neg) buf[p++] = '-';
    while (t > 0) buf[p++] = tmp[--t];
    buf[p++] = '\n';
    Write(g_log_fh, buf, p);
    Flush(g_log_fh);
}

// =================================================================
// Ring buffer
// =================================================================

#define RP_RING_SIZE (64 * 1024)

typedef struct rp_ring {
    UBYTE * data;
    ULONG   head, tail, count;
    BOOL    writer_closed;
} rp_ring;

static ULONG rp_push(rp_ring * r, const UBYTE * src, ULONG n) {
    ULONG pushed = 0;
    while (pushed < n && r->count < RP_RING_SIZE) {
        r->data[r->head] = src[pushed];
        r->head = (r->head + 1) % RP_RING_SIZE;
        r->count++; pushed++;
    }
    return pushed;
}

static ULONG rp_pop(rp_ring * r, UBYTE * dst, ULONG n) {
    ULONG popped = 0;
    while (popped < n && r->count > 0) {
        dst[popped] = r->data[r->tail];
        r->tail = (r->tail + 1) % RP_RING_SIZE;
        r->count--; popped++;
    }
    return popped;
}

// =================================================================
// Shared state
// =================================================================

typedef struct rp_state rp_state;
struct rp_state {
    volatile LONG refcount;

    rp_ring in;
    rp_ring out;

    struct Process * handler_proc;
    struct MsgPort * handler_port;

    struct DosPacket * deferred_read_pkt;
    // ACTION_WAIT_CHAR parked on an empty ring, with a timer.device request
    // for its timeout. Input arriving replies it DOSTRUE early (from
    // rp_fulfil_deferred, main task); the timer firing replies DOSFALSE
    // (handler loop). A timer that outlives its packet just expires unused.
    // Without this, WaitForChar(fh, 250000) came back at once and a child
    // that paces itself on it (a player's tick loop) spun through its whole
    // song before the next command could arrive.
    struct DosPacket * deferred_waitchar_pkt;
    struct MsgPort * timer_port;
    struct timerequest * timer_req;
    BOOL timer_pending;
    int  open_count;
    BOOL any_open;

    volatile BOOL child_exited;
    // isAlive() polls in a row that did not find the child's task (RP_GONE_POLLS).
    LONG missed_polls;
    volatile BOOL shutdown_requested;

    // The child's task, for the liveness poll in isAlive(). MorphOS has no
    // NP_ExitCode, so ACTION_END is the only exit signal the handler gets --
    // and an ixemul program (GNU make, the SDK's Unix tools) can exit WITHOUT
    // closing the console handles it inherited, so the handler never sees
    // that ACTION_END and the child looked alive forever ("make never
    // returns" in the IDE's CLI). isAlive() therefore also checks that this
    // task is still on Exec's lists.
    struct Task * child_task;

    // Pre-DupLock'd copies of the cwd, handed out one per
    // ACTION_COPY_DIR_FH / ACTION_PARENT_FH. ixemul's fdopen() of the
    // three inherited stdio FHs sends one of these per fd and treats the
    // reply as a lock it later UnLock()s -- and the generic "unknown
    // packet -> DOSTRUE" reply is -1, which UnLock() then dereferenced
    // (NULL store inside DoPkt, GNU make dead right after its banner).
    // Filled on the main task at spawn (the handler task must not call
    // DupLock: recursive packet wait); ownership transfers to the child
    // on hand-out; leftovers are UnLock'd on release.
    BPTR cached_locks[6];

    // ACTION_SCREEN_MODE arg — TRUE = child put stdin into raw mode
    // (SetMode(fh, 1) on AmigaOS, equivalent to terminal raw mode
    // on Unix). Flipped by the SCREEN_MODE packet handler; read by
    // the AmLang side via isRawMode() to switch the CLI panel into
    // char-at-a-time passthrough + terminal-emulator rendering.
    volatile BOOL raw_mode;

    // Binary mode (Process.startBinary): skip the 4-byte CSI 0 SP q
    // console-size probe interception so a raw binary stream (bebbossh
    // -T carrying a git packfile) is never partially swallowed.
    volatile BOOL binary;

    // Reported terminal dimensions, used to answer the bebbossh-
    // style CSI 0 SP q "what's your size?" query that programs send
    // by Write()-ing to stdin (yes, really — the AmigaOS console
    // protocol replies in-band on the same FH). Default 24x80; the
    // AmLang side calls setReportedSize() to override.
    volatile LONG reported_rows;
    volatile LONG reported_cols;

    // Single-linked-list pointer threading every live handler
    // state into `g_handler_list_head`. Used by the runOnExit
    // hook (shutdownAllNative) to find every still-running
    // AmLangTTY Process and tell it to die before the AmLang
    // program's seglist gets unloaded. Pure bookkeeping — the
    // handler itself never touches it.
    struct rp_state * next_handler;
};

// Singly-linked list of every live handler state. Mutated only
// under Forbid(). Walked by shutdownAllNative on exit.
static struct rp_state * g_handler_list_head = NULL;

// Count of handler Processes whose entry function has NOT yet
// returned. Polled by shutdownAllNative — when this reaches 0
// we know no handler is still executing in this program's
// seglist and exit is safe. Tracked separately from the list
// because the list only empties when rp_state is freed, which
// requires _native_release_0 — and that doesn't run if the
// AmLang RunningProcess instance is alive in a static field
// at exit time.
static volatile LONG g_live_handler_count = 0;

// Diagnostic counters that the handler increments at three
// known points. Comparing them at shutdownAllNative tells us
// which segment of the handler's lifecycle is hanging:
//   entered  — first thing in rp_handler_entry (after st check).
//   die_seen — incremented under Forbid the moment a handler
//              observes shutdown_requested == TRUE.
//   exited   — last thing before rp_handler_entry returns.
//
// Pure exec stores — no DOS / IO involved, so they're safe to
// touch from the handler task.
static volatile LONG g_handler_entered_count = 0;
static volatile LONG g_handler_die_seen_count = 0;
static volatile LONG g_handler_exited_count = 0;

// FH captured at first startNative — amStudio's main task's
// Output(), which is the redirected stdout the user reads in
// closedown.log. We hold onto this so handler-task code can
// log there too: handlers are spawned without NP_Output set,
// so calling Output() from inside the handler returns NIL:
// (default) and any writes silently vanish. Capturing once
// from the main task gives every handler a real FH to write
// to.
static BPTR g_parent_stdout = 0;

// Write a NUL-terminated string to the parent task's stdout
// (captured at startNative time). Best-effort — silent no-op
// if we never captured one. Falls back to the current task's
// Output() if the global isn't set yet (e.g. shutdownAllNative
// being called before any handler started — though that path
// is the no-handlers fast-return).
static void rp_stdout_line(const char * msg) {
#if !RP_VERBOSE_LOG
    (void) msg;
    return;
#endif
    BPTR out = g_parent_stdout;
    if (out == 0) {
        out = Output();
    }
    if (out == 0) return;
    int n = 0; while (msg[n] != 0) n++;
    Write(out, (APTR) msg, (LONG) n);
    Write(out, (APTR) "\n", 1);
}

// Add to the global list (call under Forbid).
static void rp_list_add(struct rp_state * st) {
    st->next_handler = g_handler_list_head;
    g_handler_list_head = st;
}

// Remove from the global list (call under Forbid). Tolerates
// st not being on the list (a no-op).
static void rp_list_remove(struct rp_state * st) {
    struct rp_state ** link = &g_handler_list_head;
    while (*link != NULL) {
        if (*link == st) {
            *link = st->next_handler;
            st->next_handler = NULL;
            return;
        }
        link = &(*link)->next_handler;
    }
}

// Process-global wake target — set once by the AmLang main thread
// via setGlobalWake(); used by every handler's ACTION_WRITE to
// Signal() the task whose Wait() the main loop is blocked on. This
// makes streaming output (ping, tail -f, shell prompts) appear in
// the panel within a microsecond of the write, instead of waiting
// for the user's next keystroke. Bounded by `volatile` so the
// handler tasks see updates promptly.
static volatile struct Task * g_wake_task = NULL;
static volatile UBYTE         g_wake_sig_bit = 0;

static volatile ULONG g_wake_signal_count = 0;
static volatile ULONG g_wake_skipped_count = 0;

static void rp_signal_main_wake(void) {
    struct Task * t = (struct Task *) g_wake_task;
    UBYTE bit = g_wake_sig_bit;
    if (t != NULL && bit < 32) {
        Signal(t, 1L << bit);
        g_wake_signal_count++;
    } else {
        g_wake_skipped_count++;
    }
}

typedef struct _running_process_data running_process_data;
struct _running_process_data {
    rp_state * state;
    int   binary;           // 1 = Process.startBinary (raw byte stream)
    BPTR  fh_in_bptr;
    BPTR  fh_out_bptr;
    BPTR  fh_err_bptr;
    BPTR  child_seg;        // tracked for cleanup if spawn failed
    BOOL  child_owns_seg;   // TRUE when NP_FreeSeglist=TRUE → child unloads
    BPTR  old_cwd_lock;
    BOOL  has_old_cwd;
    // Child stack requested via setStackSize before startNative (0 = default).
    LONG  pending_stack;
};

// Child stack. Never grown by the OS, so too small is a memory-corrupting
// crash rather than a clean failure. 256K matches the amigaos backend and is
// what ixemul programs (GNU make, the SDK's Unix tools) need.
// How many isAlive() polls in a row must miss the child's task before it counts
// as gone; a task that has really gone stays gone.
#define RP_GONE_POLLS 5
#define RP_DEFAULT_CHILD_STACK 262144
#define RP_MIN_CHILD_STACK      8192
#define RP_LOCK_POOL_SIZE 6

// =================================================================
// State refcount + cleanup
// =================================================================

static void rp_state_free(rp_state * st) {
    // Unlink from the global handler list so shutdownAllNative
    // doesn't race against a freed pointer. Forbid for the list
    // mutation only — the FreeMems below don't need it.
    Forbid();
    rp_list_remove(st);
    Permit();
    if (st->in.data  != NULL) { FreeMem(st->in.data,  RP_RING_SIZE); st->in.data  = NULL; }
    if (st->out.data != NULL) { FreeMem(st->out.data, RP_RING_SIZE); st->out.data = NULL; }
    FreeMem(st, sizeof(*st));
}

static void rp_state_release(rp_state * st) {
    if (st == NULL) return;
    LONG count;
    Forbid();
    st->refcount--;
    count = st->refcount;
    Permit();
    if (count <= 0) {
        // No rp_log_event here — rp_state_release can be called
        // from the handler's exit path, and DOS calls (Write
        // included) from a custom DOS handler recurse through
        // its own pr_MsgPort and ate the DIE messages, leaving
        // the handler stuck. See banner in rp_handler_entry.
        rp_state_free(st);
    }
}

// =================================================================
// Handler Process
// =================================================================

static void rp_pkt_reply(struct DosPacket * pkt, LONG res1, LONG res2) {
    struct Message * msg = pkt->dp_Link;
    pkt->dp_Res1 = res1;
    pkt->dp_Res2 = res2;
    struct MsgPort * reply_port = pkt->dp_Port;
    struct Process * self = (struct Process *) FindTask(NULL);
    pkt->dp_Port = &self->pr_MsgPort;
    // Tag the reply so the receiving handler can distinguish "fresh
    // packet" from "reply to one of mine". Matters specifically for
    // the fire-and-forget ACTION_DIE we send to ourselves via
    // rp_handler_die — without this the reply loops as a new DIE
    // packet and the handler spins thousands of cycles, never
    // processing the deferred ACTION_READ that bebbossh's password
    // prompt is waiting on.
    msg->mn_Node.ln_Type = NT_REPLYMSG;
    PutMsg(reply_port, msg);
}

// Must be called with Forbid() held.
static void rp_fulfil_deferred(rp_state * st) {
    if (st->deferred_waitchar_pkt != NULL
            && (st->in.count > 0 || st->in.writer_closed || st->shutdown_requested)) {
        struct DosPacket * wp = st->deferred_waitchar_pkt;
        st->deferred_waitchar_pkt = NULL;
        rp_pkt_reply(wp, DOSTRUE, 0);
        // Cancel its timer right away (AbortIO is safe from any task; the
        // reply lands on the handler's timer port and is reclaimed there or
        // by the next WAIT_CHAR). Left running, every WAIT_CHAR until it
        // expired got the immediate answer -- a tick loop spun ~700 times
        // in that window.
        if (st->timer_pending && st->timer_req != NULL) {
            AbortIO((struct IORequest *) st->timer_req);
        }
    }
    if (st->deferred_read_pkt == NULL) return;
    if (st->in.count == 0 && !st->in.writer_closed && !st->shutdown_requested) return;
    struct DosPacket * pkt = st->deferred_read_pkt;
    UBYTE * dst = (UBYTE *) pkt->dp_Arg2;
    LONG    n   = pkt->dp_Arg3;
    LONG popped = (LONG) rp_pop(&st->in, dst, (ULONG) n);
    st->deferred_read_pkt = NULL;
    rp_pkt_reply(pkt, popped, 0);
}

static void rp_handler_entry(void) {
    struct Process * self = (struct Process *) FindTask(NULL);
    rp_state * st = (rp_state *) self->pr_ExitData;
    if (st == NULL) return;
    struct MsgPort * port = &self->pr_MsgPort;

    // NO DOS CALLS FROM HERE (Write/Read/Open/Close/printf/etc).
    // This is a custom DOS handler — its main loop reads packets
    // from `port`. Any DOS function we call internally PutMsg's
    // a request to a target FH's handler and then WaitPort's on
    // OUR OWN port for the reply, which can consume DIE/other
    // messages meant for us. The first such call (originally
    // `rp_log_event("handler started", ...)` here) ate the
    // first ACTION_DIE that close() sent right after, so the
    // handler stayed in WaitPort forever and amStudio's
    // seglist got UnLoadSeg'd while the handler was still
    // alive — causing the #80000004 / #87000004 alerts. We
    // log via the still-safe (main-task-only) callers in
    // rp_handler_die / shutdownAllNative instead. Confirmed
    // 2026-06-08 — also a "[rp] handler: shutdown observed"
    // rp_stdout_line was enough to crash with #87000004.
    // crash with #87000004 right after.

    g_handler_entered_count++;

    // timer.device for parked WAIT_CHARs. Opened here so the port's signal
    // belongs to this task. If anything fails the handler just keeps
    // answering WAIT_CHAR immediately.
    st->timer_port = CreateMsgPort();
    if (st->timer_port != NULL) {
        st->timer_req = (struct timerequest *) CreateIORequest(st->timer_port, sizeof(struct timerequest));
        if (st->timer_req != NULL) {
            if (OpenDevice((CONST_STRPTR) "timer.device", UNIT_MICROHZ, (struct IORequest *) st->timer_req, 0) != 0) {
                DeleteIORequest((struct IORequest *) st->timer_req);
                st->timer_req = NULL;
            }
        }
        if (st->timer_req == NULL) {
            DeleteMsgPort(st->timer_port);
            st->timer_port = NULL;
        }
    }
    ULONG timer_sig = (st->timer_port != NULL) ? (1UL << st->timer_port->mp_SigBit) : 0;
    BOOL running = TRUE;
    while (running) {
        Wait((1UL << port->mp_SigBit) | timer_sig);
        if (st->timer_port != NULL) {
            struct Message * tm;
            while ((tm = GetMsg(st->timer_port)) != NULL) {
                st->timer_pending = FALSE;
                Forbid();
                if (st->deferred_waitchar_pkt != NULL) {
                    struct DosPacket * wp = st->deferred_waitchar_pkt;
                    st->deferred_waitchar_pkt = NULL;
                    rp_pkt_reply(wp, DOSFALSE, 0);
                }
                Permit();
            }
        }
        struct Message * msg;
        while ((msg = GetMsg(port)) != NULL) {
            // Skip replies to our own messages. The fire-and-forget
            // DIE we send via rp_handler_die has its reply port set
            // to our own port; without this guard we'd treat the
            // reply as a new packet and spin forever.
            if (msg->mn_Node.ln_Type == NT_REPLYMSG) {
                FreeMem(msg, msg->mn_Length);
                continue;
            }
            struct DosPacket * pkt = (struct DosPacket *) msg->mn_Node.ln_Name;
            if (pkt == NULL) continue;
            LONG type = pkt->dp_Type;
#if RP_VERBOSE_LOG
            // ACTION_DIE deliberately not logged even in verbose
            // mode — amStudio's main loop spins up tasks whose
            // pr_ConsoleTask inherits from us, and each sends a DIE
            // on exit (tens of thousands per session). Logging the
            // other types is useful for diagnosing handler protocol
            // issues; off by default because bebbossh's idle polling
            // fires ACTION_EXAMINE_FH dozens of times per second.
            if (type != ACTION_DIE) {
                rp_log_event("hnd RX type=", type);
            }
#endif

            Forbid();
            if (st->shutdown_requested) {
                g_handler_die_seen_count++;
                // Reply to the packet that woke us into the
                // shutdown branch.
                switch (type) {
                    case ACTION_READ:       rp_pkt_reply(pkt, 0, 0); break;
                    case ACTION_WRITE:      rp_pkt_reply(pkt, pkt->dp_Arg3, 0); break;
                    case ACTION_FINDINPUT:
                    case ACTION_FINDOUTPUT: rp_pkt_reply(pkt, DOSFALSE, 0); break;
                    default:                rp_pkt_reply(pkt, DOSTRUE, 0); break;
                }
                // Drain whatever is CURRENTLY in the queue with
                // quick replies. Two things matter here:
                //
                // 1) The child's `ACTION_END` packets for its
                //    pr_CIS/pr_COS/pr_CES often arrive shortly
                //    before/after close()'s DIE. If we exit
                //    without replying to them, the FakeFile-
                //    Handles' Close() blocks (or worse, the OS
                //    later does PutMsg to our pr_MsgPort after
                //    the handler Process is gone — instant
                //    #80000004).
                //
                // 2) A run-away flooder (~1.5M packets/sec; root
                //    cause uncertain, possibly pr_ConsoleTask
                //    inheritance) traps a naïve `continue` in
                //    the inner GetMsg loop forever — confirmed
                //    2026-06-08 via HeadlessLoad. So this drain
                //    has a hard cap so we can never spin.
                int drain_left = 64;
                struct Message * drain_msg;
                while (drain_left > 0 && (drain_msg = GetMsg(port)) != NULL) {
                    drain_left--;
                    if (drain_msg->mn_Node.ln_Type == NT_REPLYMSG) {
                        FreeMem(drain_msg, drain_msg->mn_Length);
                        continue;
                    }
                    struct DosPacket * dp = (struct DosPacket *) drain_msg->mn_Node.ln_Name;
                    if (dp == NULL) continue;
                    switch (dp->dp_Type) {
                        case ACTION_READ:       rp_pkt_reply(dp, 0, 0); break;
                        case ACTION_WRITE:      rp_pkt_reply(dp, dp->dp_Arg3, 0); break;
                        case ACTION_FINDINPUT:
                        case ACTION_FINDOUTPUT: rp_pkt_reply(dp, DOSFALSE, 0); break;
                        default:                rp_pkt_reply(dp, DOSTRUE, 0); break;
                    }
                }
                running = FALSE;
                Permit();
                break;
            }

            switch (type) {
                case ACTION_FINDINPUT:
                case ACTION_FINDOUTPUT: {
                    struct FileHandle * fh = (struct FileHandle *) BADDR(pkt->dp_Arg1);
                    fh->fh_Type = port;
                    fh->fh_Arg1 = (LONG) st;
                    st->open_count++;
                    st->any_open = TRUE;
                    rp_pkt_reply(pkt, DOSTRUE, 0);
                    break;
                }
                case 1030:                  /* ACTION_COPY_DIR_FH */
                case 1031: {                /* ACTION_PARENT_FH */
                    BPTR popped = 0;
                    if (!st->child_exited) {
                        int li;
                        for (li = 0; li < RP_LOCK_POOL_SIZE; li++) {
                            if (st->cached_locks[li] != 0) {
                                popped = st->cached_locks[li];
                                st->cached_locks[li] = 0;
                                break;
                            }
                        }
                    }
                    if (popped != 0) {
                        rp_log_event("[rp] lockpool: pop type=", (LONG) type);
                        rp_pkt_reply(pkt, popped, 0);
                    } else {
                        rp_log_event("[rp] lockpool: EMPTY type=", (LONG) type);
                        rp_pkt_reply(pkt, 0, ERROR_ACTION_NOT_KNOWN);
                    }
                    break;
                }
                case ACTION_END:
                    // MorphOS-specific: NP_ExitCode isn't available
                    // (m68k register convention only), so ACTION_END
                    // is our child-exit signal. When all 3 inherited
                    // FHs (stdin/stdout/stderr) have been closed,
                    // the child has released everything and we flip
                    // child_exited + wake any deferred Read.
                    if (st->open_count > 0) st->open_count--;
                    if (st->open_count == 0 && st->any_open) {
                        st->child_exited = TRUE;
                        st->in.writer_closed = TRUE;
                        rp_fulfil_deferred(st);
                        // Wake the main loop on exit, not only on output.
                        // The drain loop reschedules while the child is
                        // alive and detects the exit on the NEXT wake; a
                        // child that exits right after its last output gave
                        // no further wake, so CliView.running stayed set,
                        // keystrokes went to the dead child and the panel
                        // froze until reopened. Mirrors the AmigaOS fix in
                        // rp_child_exit.
                        rp_signal_main_wake();
                    }
                    rp_pkt_reply(pkt, DOSTRUE, 0);
                    break;
                case ACTION_DIE:
                    // Advisory unless AmLang side has requested shutdown.
                    rp_pkt_reply(pkt, DOSTRUE, 0);
                    break;
                case ACTION_WRITE: {
                    UBYTE * src = (UBYTE *) pkt->dp_Arg2;
                    LONG    n   = pkt->dp_Arg3;
                    // Intercept the AmigaOS "what's your terminal
                    // size?" query — bebbossh's getConsoleSize()
                    // (and any other libnix program that wants to
                    // know the console dimensions) sends 4 bytes:
                    //   \x9b  '0'  ' '  'q'
                    // (i.e. CSI 0 SP q, DECREQTPARM) via Write on
                    // its stdin FH, then Reads back the response on
                    // the same FH. A real CON: handler reflects the
                    // answer; we have to do the same or the caller
                    // times out and sends rows=cols=0 to the SSH
                    // server, which then opens a 0x0 PTY and nano
                    // / vim refuse to lay out.
                    //
                    // The answer format that bebbossh's parser
                    // expects ([console.cpp:51] in the source tree):
                    //   skip 5 bytes  -> tmp[5] is first rows digit
                    //   read digits until ';'   -> numRows
                    //   skip the ';'
                    //   read digits until ' '   -> numCols
                    // That maps to "CSI 1 ; <rows> ; <cols> SP q"
                    // when CSI is the 2-byte form "ESC [".
                    // Probe interception stays active even in binary mode —
                    // bebbossh blocks on the size reply and the 4 probe
                    // bytes would otherwise corrupt the out stream.
                    if (n == 4 && src[0] == 0x9b && src[1] == 0x30
                                 && src[2] == 0x20 && src[3] == 0x71) {
                        UBYTE resp[40];
                        int rp = 0;
                        resp[rp++] = 0x1b; resp[rp++] = '[';
                        resp[rp++] = '1';  resp[rp++] = ';';
                        LONG rows = st->reported_rows;
                        if (rows < 1) rows = 24;
                        // itoa rows
                        {
                            char tmp[12]; int t = 0;
                            if (rows == 0) tmp[t++] = '0';
                            while (rows > 0) { tmp[t++] = (char)('0' + (rows % 10)); rows /= 10; }
                            while (t > 0) resp[rp++] = (UBYTE) tmp[--t];
                        }
                        resp[rp++] = ';';
                        LONG cols = st->reported_cols;
                        if (cols < 1) cols = 80;
                        {
                            char tmp[12]; int t = 0;
                            if (cols == 0) tmp[t++] = '0';
                            while (cols > 0) { tmp[t++] = (char)('0' + (cols % 10)); cols /= 10; }
                            while (t > 0) resp[rp++] = (UBYTE) tmp[--t];
                        }
                        resp[rp++] = ' ';
                        resp[rp++] = 'q';
                        rp_push(&st->in, resp, (ULONG) rp);
                        rp_fulfil_deferred(st);
                        rp_pkt_reply(pkt, n, 0);
                        break;
                    }
                    rp_push(&st->out, src, (ULONG) n);
                    rp_pkt_reply(pkt, n, 0);
                    // Wake the main task AFTER the bytes are in the
                    // ring and the packet is replied. Signal'ing
                    // BEFORE the push lets drainProcess race in,
                    // see an empty ring, reschedule, and miss the
                    // data — the bytes only surface on the user's
                    // next keystroke.
                    rp_signal_main_wake();
                    break;
                }
                case ACTION_READ: {
                    if (st->in.count > 0) {
                        UBYTE * dst = (UBYTE *) pkt->dp_Arg2;
                        LONG    n   = pkt->dp_Arg3;
                        LONG popped = (LONG) rp_pop(&st->in, dst, (ULONG) n);
                        rp_pkt_reply(pkt, popped, 0);
                    } else if (st->in.writer_closed) {
                        rp_pkt_reply(pkt, 0, 0);
                    } else if (st->raw_mode) {
                        // Raw mode + empty ring -> reply 0 immediately
                        // instead of deferring. bebbossh's interactive
                        // event loop calls Read(stdin, p, 512) right
                        // after SetMode(1) fires (the !stdoutBptr
                        // fallback in handleKeyboard); if we deferred
                        // here, the eventLoop would wedge in that Read
                        // until the user typed a key, and the SSH
                        // socket would never get pumped. Returning 0
                        // makes bebbossh's `if (n <= 0) return;` fire,
                        // handleKeyboard returns, eventLoop runs
                        // WaitSelect, and the banner / shell prompt
                        // streams correctly.
                        //
                        // We still block (defer) when raw_mode is
                        // FALSE — that's how the password fgets in
                        // loginPass() waits for the user to finish
                        // typing.
                        rp_pkt_reply(pkt, 0, 0);
                    } else {
                        if (st->deferred_read_pkt != NULL) {
                            rp_pkt_reply(st->deferred_read_pkt, 0, 0);
                        }
                        st->deferred_read_pkt = pkt;
                    }
                    break;
                }
                case ACTION_WAIT_CHAR:
                    // Honest "is data ready right now?" reply.
                    // Returning DOSTRUE unconditionally (the prior
                    // behaviour) wedges bebbossh's post-login
                    // interactive loop: handleKeyboard polls with
                    // WaitForChar(stdinBptr, 1us) every event-loop
                    // tick — we'd say TRUE, it'd call Read(1) which
                    // we then DEFER on the empty ring, and the
                    // outer WaitSelect on the SSH socket never ran.
                    // Result: each user Enter pumped exactly one
                    // SSH packet, banner / shell output stalled.
                    //
                    // The earlier worry (fgets bails with EOF when
                    // WAIT_CHAR is FALSE) doesn't actually fire in
                    // our setup — libnix fgets in our HandlerTest
                    // reproducer never sends a WAIT_CHAR packet at
                    // all; it goes straight to ACTION_READ which we
                    // still defer correctly until writeInput pushes
                    // bytes. If a future code path does drive fgets
                    // through WAIT_CHAR we'll need to defer the
                    // packet with a timer fulfilment, but for the
                    // bebbossh shell loop the immediate honest
                    // answer is exactly what dos.library expects.
                    // Reclaim a finished (expired or aborted) timer request
                    // without blocking so this packet can be parked.
                    if (st->timer_pending && st->timer_req != NULL
                            && CheckIO((struct IORequest *) st->timer_req) != NULL) {
                        WaitIO((struct IORequest *) st->timer_req);
                        st->timer_pending = FALSE;
                    }
                    if (st->in.count > 0 || st->in.writer_closed) {
                        rp_pkt_reply(pkt, DOSTRUE, 0);
                    } else if (st->timer_req != NULL && !st->timer_pending
                               && st->deferred_waitchar_pkt == NULL
                               && pkt->dp_Arg1 >= 2000) {
                        // Real timeout (>= 2ms): park it. Polls of a few
                        // microseconds (bebbossh's 1us) stay immediate.
                        LONG micros = pkt->dp_Arg1;
                        st->deferred_waitchar_pkt = pkt;
                        st->timer_req->tr_node.io_Command = TR_ADDREQUEST;
                        st->timer_req->tr_time.tv_secs  = (ULONG) (micros / 1000000);
                        st->timer_req->tr_time.tv_micro = (ULONG) (micros % 1000000);
                        st->timer_pending = TRUE;
                        SendIO((struct IORequest *) st->timer_req);
                    } else {
                        rp_pkt_reply(pkt, DOSFALSE, 0);
                    }
                    break;
                case ACTION_SCREEN_MODE:
                    // dp_Arg1 = TRUE (1) → raw mode; FALSE (0) → cooked.
                    // bebbossh sends SetMode(stdin, 1) at grabConsole;
                    // restoreConsole sends SetMode(stdin, 0) on exit.
                    // The AmLang side polls isRawMode() to switch CliView
                    // into char-at-a-time passthrough + terminal-emulator
                    // rendering vs the default line-buffered scrollback.
                    //
                    // ALWAYS logged (cheap — fires <= a few times per
                    // session, not in the hot path): without this we
                    // can't tell from a tty.log whether a missing
                    // raw-mode transition is because bebbossh skipped
                    // SetMode or because we mishandled the packet.
                    rp_log_event("[rp] SCREEN_MODE arg=", pkt->dp_Arg1);
                    st->raw_mode = (pkt->dp_Arg1 != 0) ? TRUE : FALSE;
                    rp_pkt_reply(pkt, DOSTRUE, 0);
                    break;
                case ACTION_CHANGE_SIGNAL:
                    rp_pkt_reply(pkt, DOSTRUE, 0);
                    break;
                case ACTION_DISK_INFO: {
                    // IsInteractive() in dos.library V36+ asks the
                    // handler "what disk type are you?" via this
                    // packet, then returns DOSTRUE iff id_DiskType
                    // equals the historical 'CON\0' sentinel
                    // (0x434F4E00). bebbossh's grabConsole() bails
                    // when IsInteractive returns FALSE, so without
                    // this our FHs look like a regular file and
                    // grabConsole never calls SetMode(stdin, 1),
                    // raw_mode never flips, the CLI panel never
                    // switches to passthrough.
                    //
                    // We populate the bare minimum — the disk-state
                    // field gets ID_VALIDATED so any caller that
                    // checks it sees a "healthy" volume rather than
                    // an unmounted error. Block counts stay zero;
                    // they're meaningless for a console stream and
                    // no AmigaOS code we care about reads them.
                    // ACTION_DISK_INFO carries the InfoData BPTR in dp_Arg1 (it is
                    // ACTION_INFO that puts it in Arg2). Reading Arg2 here took
                    // whatever the caller left in it: on MorphOS ixemul's
                    // isatty() left 8, BADDR(8) is 0x20, and zeroing 36 bytes
                    // from there faulted the handler once per probe.
                    struct InfoData * id = (struct InfoData *) BADDR(pkt->dp_Arg1);
                    if (id != NULL) {
                        UBYTE * z = (UBYTE *) id;
                        ULONG i;
                        for (i = 0; i < sizeof(struct InfoData); i++) {
                            z[i] = 0;
                        }
                        // 'CON\0' makes IsInteractive() TRUE; in binary
                        // mode report a plain type so it stays FALSE and the
                        // child treats us as a pipe (no terminal escapes that
                        // would corrupt a binary git stream).
                        id->id_DiskType = st->binary ? ID_DOS_DISK : 0x434F4E00L;
                        id->id_DiskState = ID_VALIDATED;
                    }
                    rp_pkt_reply(pkt, DOSTRUE, 0);
                    break;
                }
                case ACTION_SAME_LOCK:
                case ACTION_FH_FROM_LOCK:
                case ACTION_SEEK:           /* 1008 — stream is not seekable */
                    rp_pkt_reply(pkt, -1, ERROR_ACTION_NOT_KNOWN);
                    break;
                case ACTION_EXAMINE_FH: {   /* 1034 */
                    // Two-mode behaviour, gated on raw_mode:
                    //
                    // raw_mode == FALSE (initial state, before
                    // bebbossh's eventLoop has triggered SetMode):
                    //   reply DOSFALSE. This makes bebbossh's
                    //   handleKeyboard take its `else SetMode(stdin,
                    //   1);` branch, which sends ACTION_SCREEN_MODE
                    //   with arg=1, which flips raw_mode to TRUE.
                    //   That's how raw mode actually engages — V40
                    //   IsInteractive does NOT return TRUE for our
                    //   AllocDosObject'd FHs (it uses some private
                    //   check, not ACTION_DISK_INFO as we'd hoped),
                    //   so grabConsole always bails, so the SetMode
                    //   in grabConsole never runs. The handleKeyboard
                    //   fallback is the only entry point left.
                    //
                    // raw_mode == TRUE:
                    //   reply DOSTRUE with fib_Size = current input
                    //   ring depth. This is the libnix non-blocking
                    //   polling idiom — caller does
                    //     ExamineFH; sz = fib_Size;
                    //     if (!sz) return;
                    //     n = Read(fh, p, sz);
                    //   so when the ring is empty (sz=0) the caller
                    //   bails out of handleKeyboard immediately and
                    //   eventLoop's WaitSelect runs on the SSH
                    //   socket, pumping output.
                    //
                    // The IMMEDIATE Read(stdin, p, 512) that follows
                    // SetMode in the !stdoutBptr branch is handled in
                    // ACTION_READ — when raw_mode is TRUE, an empty
                    // ring returns 0 instead of deferring, so the
                    // event loop doesn't wedge on that one Read.
                    if (!st->raw_mode) {
                        rp_pkt_reply(pkt, DOSFALSE, 0);
                        break;
                    }
                    struct FileInfoBlock * fib =
                        (struct FileInfoBlock *) BADDR(pkt->dp_Arg2);
                    if (fib != NULL) {
                        UBYTE * z = (UBYTE *) fib;
                        for (ULONG i = 0; i < sizeof(struct FileInfoBlock); i++) {
                            z[i] = 0;
                        }
                        fib->fib_Size = (LONG) st->in.count;
                    }
                    rp_pkt_reply(pkt, DOSTRUE, 0);
                    break;
                }
                default:
                    // No rp_log_event here — DOS-in-handler rule
                    // (see banner at function entry).
                    rp_pkt_reply(pkt, DOSTRUE, 0);
                    break;
            }
            Permit();
        }
    }

    // Timer teardown before the Forbid below: AbortIO/WaitIO may wait.
    if (st->timer_req != NULL) {
        if (st->timer_pending) {
            AbortIO((struct IORequest *) st->timer_req);
            WaitIO((struct IORequest *) st->timer_req);
            st->timer_pending = FALSE;
        }
        CloseDevice((struct IORequest *) st->timer_req);
        DeleteIORequest((struct IORequest *) st->timer_req);
        st->timer_req = NULL;
    }
    if (st->timer_port != NULL) {
        DeleteMsgPort(st->timer_port);
        st->timer_port = NULL;
    }
    Forbid();
    if (st->deferred_waitchar_pkt != NULL) {
        rp_pkt_reply(st->deferred_waitchar_pkt, DOSFALSE, 0);
        st->deferred_waitchar_pkt = NULL;
    }
    if (st->deferred_read_pkt != NULL) {
        rp_pkt_reply(st->deferred_read_pkt, 0, 0);
        st->deferred_read_pkt = NULL;
    }
    // Null handler_port so any subsequent rp_handler_die call
    // (e.g. when the AmLang side gets ARC-released during
    // teardown) sees NULL and skips the PutMsg. Otherwise the
    // pr_MsgPort backing it is freed when this Process exits
    // and the PutMsg goes into freed memory.
    st->handler_port = NULL;
    // Drop the live counter so shutdownAllNative's poll can
    // unblock. We do this BEFORE rp_state_release because
    // release may free `st`.
    g_live_handler_count--;
    g_handler_exited_count++;
    Permit();

    // No rp_log_event here — DOS-in-handler rule (see banner
    // at rp_handler_entry top). rp_state_release also avoids
    // its log line for the same reason.
    rp_state_release(st);
}

// =================================================================
// Child-exit detection
// =================================================================
//
// AmigaOS uses NP_ExitCode (with m68k D0/D1 register binding) to
// observe child exit synchronously. PowerPC MorphOS doesn't support
// that m68k calling convention, and CreateNewProc's NP_ExitCode path
// has historically been fragile across emulator versions. We use the
// portable signal instead: when the child closes its 3 inherited
// stdio FileHandles, dos.library sends ACTION_END for each. Once
// open_count drops to 0 we know the child has released all ends,
// which is exactly the "process exited" moment we care about.
//
// This is handled inline in the ACTION_END branch of rp_handler_entry
// (further down). Nothing to declare here.

// =================================================================
// AmLang-facing
// =================================================================

static running_process_data * rp_data(aobject * const this) {
    if (this == NULL) return NULL;
    return (running_process_data *) this->object_properties.class_object_properties.object_data.value.custom_value;
}

function_result Am_Lang_RunningProcess__native_init_0(aobject * const this) {
    function_result __result = { .has_return_value = false };
    running_process_data * d = calloc(1, sizeof(running_process_data));
    if (d != NULL) {
        this->object_properties.class_object_properties.object_data.value.custom_value = d;
    }
    return __result;
}

function_result Am_Lang_RunningProcess__native_mark_children_0(aobject * const this) {
    function_result __result = { .has_return_value = false };
    (void) this;
    return __result;
}

// Signal the handler to shut down. We DO NOT wait for the ack —
// blocking on WaitPort here would freeze the UI thread when this is
// called from _native_release_0 during GC, and was the source of
// the amStudio freeze observed after `!bebbossh`. Handler picks up
// shutdown_requested on its next packet (often ACTION_END from
// child exit). If it never sees another packet it'll stay alive as
// an orphan — costs one Process slot until amStudio exits, but
// doesn't deadlock anything.
//
// We do send an ACTION_DIE packet to wake the handler out of
// WaitPort, but as a fire-and-forget. Reply port is the handler's
// own pr_MsgPort so the ack just round-trips back to it and gets
// consumed by the next GetMsg / falls on the floor when the handler
// exits.
static void rp_handler_die(rp_state * st) {
    if (st == NULL) {
        rp_stdout_line("[rp] handler_die: st=NULL, skipping");
        return;
    }
    if (st->handler_port == NULL) {
        rp_stdout_line("[rp] handler_die: handler_port=NULL, skipping");
        return;
    }
    rp_stdout_line("[rp] handler_die: sending ACTION_DIE");
    Forbid(); st->shutdown_requested = TRUE; Permit();

    struct StandardPacket * sp = (struct StandardPacket *)
        AllocMem(sizeof(*sp), MEMF_PUBLIC | MEMF_CLEAR);
    if (sp == NULL) return;
    sp->sp_Msg.mn_Node.ln_Type = NT_MESSAGE;
    sp->sp_Msg.mn_Node.ln_Name = (char *) &sp->sp_Pkt;
    sp->sp_Msg.mn_ReplyPort    = st->handler_port; /* self-reply, no waiter */
    sp->sp_Msg.mn_Length       = sizeof(*sp);
    sp->sp_Pkt.dp_Link         = &sp->sp_Msg;
    sp->sp_Pkt.dp_Port         = st->handler_port;
    sp->sp_Pkt.dp_Type         = ACTION_DIE;
    PutMsg(st->handler_port, &sp->sp_Msg);
    /* sp leaks; handler exits before it could free its own. Bounded
     * by handler count = number of CLI commands run in this amStudio
     * session — small. */
}

function_result Am_Lang_RunningProcess__native_release_0(aobject * const this) {
    function_result __result = { .has_return_value = false };
    running_process_data * d = rp_data(this);
    if (d != NULL) {
        if (d->state != NULL) {
            // Return unused pool locks here, on the main task, before the
            // DIE: a DOS call must never run from inside the handler.
            int li;
            for (li = 0; li < RP_LOCK_POOL_SIZE; li++) {
                BPTR lock = d->state->cached_locks[li];
                if (lock != 0) {
                    d->state->cached_locks[li] = 0;
                    UnLock(lock);
                }
            }
            rp_handler_die(d->state);
            rp_state_release(d->state);
            d->state = NULL;
        }
        // DON'T FreeDosObject the FakeFileHandles — V40 dos.library
        // (or libnix's exit cleanup, or both) appears to release the
        // FH memory when the child Closes its inherited stdin/stdout/
        // stderr. Calling FreeDosObject again here is a double-free
        // and bus-errors the main task right after the child exits.
        // Confirmed against the [HandlerTest/parent.c] reference: it
        // skips FreeDosObject, runs the same bebbossh child, and
        // exits cleanly. We follow the same convention.
        //
        // The leaked allocation is bounded: one set of 3 FHs per
        // spawn-and-close cycle, ~80 bytes apiece. For an interactive
        // CLI panel that's negligible across an amStudio session.
        // The bptrs are still zeroed so any code inspecting them
        // post-release sees them as "not present".
        d->fh_in_bptr  = 0;
        d->fh_out_bptr = 0;
        d->fh_err_bptr = 0;
        // If the spawn failed before NP_FreeSeglist took ownership,
        // we still hold the seg; unload it.
        if (d->child_seg != 0 && !d->child_owns_seg) {
            UnLoadSeg(d->child_seg);
            d->child_seg = 0;
        }
        free(d);
        this->object_properties.class_object_properties.object_data.value.custom_value = NULL;
    }
    return __result;
}

// NP_CommandName accepts at most 104 characters. Keep a short full path
// for argv[0]; for a longer path, use the filename without changing LoadSeg.
static void rp_command_name(const char *binary, char name[105])
{
    int i = 0;
    while (i < 104 && binary[i] != 0) i++;
    if (binary[i] != 0) binary = (const char *) FilePart((STRPTR) binary);
    i = 0;
    while (i < 104 && binary[i] != 0) {
        name[i] = binary[i];
        i++;
    }
    name[i] = 0;
}

// Split "cmd args..." into the binary path and the argument tail
// (used as NP_Arguments). The arg tail is NEWLINE-terminated as
// libnix expects — without the trailing \n libnix's ReadArgs-style
// parser sometimes spins.
static void rp_split_cmd(const char * src, char * cmd_out, int cmd_max,
                                          char * args_out, int args_max) {
    int p = 0;
    int c = 0;
    if (src[0] == '"') {
        // A quoted program name -- a path with a space in it, "Ram Disk:t/app"
        // -- is the text between the quotes. Unquoted, the split stopped at the
        // space and LoadSeg was asked for `"Ram`.
        p = 1;
        while (src[p] != 0 && src[p] != '"' && c < cmd_max - 1) {
            cmd_out[c++] = src[p++];
        }
        if (src[p] == '"') p++;
    } else {
        while (src[p] != 0 && src[p] != ' ' && src[p] != '\t' && c < cmd_max - 1) {
            cmd_out[c++] = src[p++];
        }
    }
    cmd_out[c] = 0;
    while (src[p] == ' ' || src[p] == '\t') p++;
    int a = 0;
    while (src[p] != 0 && a < args_max - 2) {
        args_out[a++] = src[p++];
    }
    args_out[a++] = '\n';
    args_out[a]   = 0;
}

// True iff `name` already contains a path separator — either '/' for
// a subdir or ':' for a volume / assign reference. Such names are
// taken verbatim and we don't do any PATH walking on them.
static BOOL rp_name_has_path(const char * name) {
    for (int i = 0; name[i] != 0; i++) {
        if (name[i] == '/' || name[i] == ':') return TRUE;
    }
    return FALSE;
}

// PathNode in AmigaOS dos.library is two BPTRs back-to-back:
//   offset 0: BPTR path_Next   (BPTR to next PathNode, 0 = end)
//   offset 4: BPTR path_Lock   (BPTR lock to the directory)
// The struct isn't in the public NDK headers but the layout is
// documented and stable across V36+. We model it locally.
struct rp_path_node {
    BPTR path_Next;
    BPTR path_Lock;
};

// Locate `name` along the AmigaShell PATH (pr_CLI->cli_CommandDir) +
// the C: assign, then LoadSeg() it. Returns the loaded segment BPTR
// or 0 if no candidate succeeded.
//
// Why we do this ourselves instead of relying on LoadSeg's own
// resolution: V40 dos.library's LoadSeg() honours only the current
// directory; it does NOT walk the Shell's PATH (cli_CommandDir
// chain) the way the Shell itself does when you type a bare
// command name. So a binary that lives in
// `amStudio:extensions/bebbossh/C/bebbosshkeygen`, added to PATH at
// install time via `Path amStudio:extensions/bebbossh/C ADD`, would
// be unspawnable from our handler even though the same bare command
// runs fine from a Shell window.
//
// We try in this order:
//   1. The name verbatim — handles absolute paths, volume-prefixed
//      names, and binaries that happen to be in the current dir.
//   2. Each entry in cli_CommandDir, prepended via NameFromLock so
//      we don't need to flip CurrentDir() per attempt.
//   3. "C:" prefix — every Workbench install has C: assigned and
//      most standard commands live there.
//
// Returns 0 if all attempts failed; the caller logs IoErr() of the
// LAST attempt for diagnostics.
// The full path rp_loadseg_with_path() actually resolved the command to.
// The child's NP_HomeDir (its PROGDIR:) has to name the drawer the BINARY
// lives in, and only the resolver knows which of its candidates won.
static char g_resolved_cmd_path[260];

static void rp_record_resolved(const char * p) {
    int i = 0;
    if (p == NULL) { g_resolved_cmd_path[0] = 0; return; }
    while (p[i] != 0 && i < (int) sizeof(g_resolved_cmd_path) - 1) {
        g_resolved_cmd_path[i] = p[i];
        i++;
    }
    g_resolved_cmd_path[i] = 0;
}

// Lock the drawer holding the resolved binary — the child's PROGDIR:.
// Returns 0 when the resolved name carries no directory part (a bare name
// LoadSeg found in the current dir); the caller then falls back to the cwd,
// which in exactly that case IS the binary's drawer.
static BPTR rp_lock_binary_dir(void) {
    const char * p = g_resolved_cmd_path;
    BPTR fl;
    BPTR dir;
    struct Process * me;

    // Ask DOS where the binary actually IS, rather than string-splitting the
    // name we handed to LoadSeg. A bare "amlc" resolved through the current
    // directory, an assign or the shell path has no directory part to split
    // off -- that case used to return 0, the NP_HomeDir tag was dropped, and
    // the child got NO PROGDIR: at all.
    if (p[0] != 0) {
        fl = Lock((CONST_STRPTR) p, ACCESS_READ);
        if (fl != 0) {
            dir = ParentDir(fl);
            UnLock(fl);
            if (dir != 0) return dir;
        }
    }
    // Last resort: hand the child OUR PROGDIR:. A child with no home dir has
    // no PROGDIR: at all, and DOS answers any PROGDIR: path with a modal
    // "Please insert volume PROGDIR: in any drive" requester -- which wedges
    // the machine. A home dir that merely points elsewhere is strictly
    // better: a bundled tool probing for an optional file beside itself
    // (amlc's config.json / templates/package.yml) simply misses and carries
    // on with its defaults.
    me = (struct Process *) FindTask(NULL);
    if (me != NULL && me->pr_Task.tc_Node.ln_Type == NT_PROCESS && me->pr_HomeDir != 0) {
        return DupLock(me->pr_HomeDir);
    }
    return 0;
}

static BPTR rp_loadseg_with_path(const char * raw_name) {
    AM_OS_PATH(name, raw_name);
    if (name == NULL || name[0] == 0) return 0;

    // 1. Verbatim. Also catches the case where the caller already
    //    passed a fully-qualified name.
    rp_record_resolved(name);
    BPTR seg = LoadSeg((CONST_STRPTR) name);
    if (seg != 0) return seg;

    // If there's already a path separator, don't walk PATH — the
    // caller meant exactly that path; failing was the answer.
    if (rp_name_has_path(raw_name)) return 0;

    // 2a. The extension drawers. LoadSeg walks neither PATH nor our
    //     configured dirs, so a direct child would otherwise be unspawnable
    //     by bare name even though the path list we hand the child would
    //     have found it. (Mirrors the amigaos implementation.)
    {
        BPTR sp = __build_spawn_path();
        if (sp != 0) {
            struct rp_path_node * spn = (struct rp_path_node *) BADDR(sp);
            char sbuf[260];
            while (spn != NULL) {
                if (spn->path_Lock != 0
                        && NameFromLock(spn->path_Lock, (STRPTR) sbuf,
                                        (LONG) sizeof(sbuf) - 1) != DOSFALSE) {
                    int len = 0;
                    while (sbuf[len] != 0 && len < (int) sizeof(sbuf) - 2) len++;
                    if (len > 0 && sbuf[len - 1] != '/' && sbuf[len - 1] != ':'
                            && len < (int) sizeof(sbuf) - 2) {
                        sbuf[len++] = '/';
                        sbuf[len] = 0;
                    }
                    {
                        int n2 = 0;
                        while (name[n2] != 0 && len + n2 < (int) sizeof(sbuf) - 1) {
                            sbuf[len + n2] = name[n2];
                            n2++;
                        }
                        sbuf[len + n2] = 0;
                    }
                    rp_record_resolved(sbuf);
                    seg = LoadSeg((CONST_STRPTR) sbuf);
                    if (seg != 0) {
                        __free_spawn_path(sp);
                        return seg;
                    }
                }
                spn = (struct rp_path_node *) BADDR(spn->path_Next);
            }
            /* Nothing matched: never handed to a child, so we free it. */
            __free_spawn_path(sp);
        }
    }

    // 2b. Walk pr_CLI->cli_CommandDir.
    // Own CLI's path, or -- started from an icon, where pr_CLI is 0 -- the
    // Workbench/Ambient process's (see __effective_path_cli).
    struct CommandLineInterface * cli = __effective_path_cli();
    if (cli != NULL) {
        struct rp_path_node * node = (struct rp_path_node *) BADDR(cli->cli_CommandDir);
        char buf[260];
        while (node != NULL) {
            BPTR lock = node->path_Lock;
            if (lock != 0) {
                if (NameFromLock(lock, (STRPTR) buf, (LONG) sizeof(buf) - 1) != DOSFALSE) {
                    // Append the command name, inserting a '/' only
                    // when the dir name doesn't already end on a
                    // path separator (volume root "DH1:" ends in
                    // ':' and needs no slash).
                    int len = 0;
                    while (buf[len] != 0 && len < (int) sizeof(buf) - 2) len++;
                    if (len > 0 && buf[len - 1] != '/' && buf[len - 1] != ':'
                            && len < (int) sizeof(buf) - 2) {
                        buf[len++] = '/';
                        buf[len] = 0;
                    }
                    int n = 0;
                    while (name[n] != 0 && len + n < (int) sizeof(buf) - 1) {
                        buf[len + n] = name[n];
                        n++;
                    }
                    buf[len + n] = 0;
                    rp_record_resolved(buf);
                    seg = LoadSeg((CONST_STRPTR) buf);
                    if (seg != 0) return seg;
                }
            }
            node = (struct rp_path_node *) BADDR(node->path_Next);
        }
    }

    // 3. C: fallback. Every standard Workbench install has C:
    //    assigned to wherever the shell commands live.
    char buf[260];
    buf[0] = 'C'; buf[1] = ':';
    int n = 0;
    while (name[n] != 0 && n < (int) sizeof(buf) - 3) {
        buf[2 + n] = name[n];
        n++;
    }
    buf[2 + n] = 0;
    rp_record_resolved(buf);
    seg = LoadSeg((CONST_STRPTR) buf);
    return seg;  // 0 on failure
}

function_result Am_Lang_RunningProcess_startNative_0(aobject * const this, aobject * command, aobject * workingDir) {
    function_result __result = { .has_return_value = false };

    rp_log_open();
    rp_log_event("startNative", 0);

    running_process_data * d = rp_data(this);
    if (d == NULL) {
        __throw_simple_exception("RunningProcess: object_data missing", "in startNative", &__result);
        goto __exit;
    }

    rp_state * st = (rp_state *) AllocMem(sizeof(*st), MEMF_PUBLIC | MEMF_CLEAR);
    if (st == NULL) {
        __throw_simple_exception("RunningProcess: AllocMem(state) failed", "in startNative", &__result);
        goto __exit;
    }
    st->refcount = 1;
    st->reported_rows = 24;
    st->reported_cols = 80;
    st->in.data  = (UBYTE *) AllocMem(RP_RING_SIZE, MEMF_PUBLIC);
    st->out.data = (UBYTE *) AllocMem(RP_RING_SIZE, MEMF_PUBLIC);
    if (st->in.data == NULL || st->out.data == NULL) {
        if (st->in.data  != NULL) FreeMem(st->in.data,  RP_RING_SIZE);
        if (st->out.data != NULL) FreeMem(st->out.data, RP_RING_SIZE);
        FreeMem(st, sizeof(*st));
        __throw_simple_exception("RunningProcess: AllocMem(ring) failed", "in startNative", &__result);
        goto __exit;
    }
    d->state = st;
    st->binary = (d->binary != 0) ? TRUE : FALSE;

    // Capture the parent task's Output() FH so handler tasks
    // (which inherit NIL: as their stdout) have a real FH to
    // log to. Idempotent — first call wins, subsequent calls
    // are no-ops.
    if (g_parent_stdout == 0) {
        g_parent_stdout = Output();
    }

    // Spawn handler Process.
    //
    // NP_CodeType, CODETYPE_PPC is REQUIRED: rp_handler_entry is a PPC
    // function pointer, but MorphOS's CreateNewProc defaults NP_Entry to a
    // 68k entry (dos.library is 68k). Without this tag the handler Process
    // is created but its PPC entry never executes — the whole DOS-packet
    // pipe bridge is dead, so a spawned command blocks on its first I/O
    // and never produces output or exits (isAlive() stays true forever).
    // Diagnosed on the morphos-qemu rig: shutdownAll reported entered=0
    // (rp_handler_entry never ran). Same fix as Thread.c's worker spawn.
    Forbid();
    st->handler_proc = CreateNewProcTags(
        NP_Entry,     (ULONG) rp_handler_entry,
        NP_CodeType,  CODETYPE_PPC,
        NP_Name,      (ULONG) RP_TTY_TASK_NAME,
        NP_StackSize, 8192,
        TAG_DONE);
    if (st->handler_proc != NULL) {
        st->handler_proc->pr_ExitData = (LONG) st;
        st->handler_port = &st->handler_proc->pr_MsgPort;
        st->refcount++;
        // Register on the global list NOW (still inside Forbid)
        // so shutdownAllNative can find us if the AmLang program
        // exits before this RunningProcess is otherwise released.
        rp_list_add(st);
        // Independent counter shutdownAllNative polls. The list
        // alone isn't enough because rp_state_release only frees
        // (and thus unlinks) when refcount hits 0 — which means
        // the AmLang object also has to be released. At runOnExit
        // the AmLang object may still be live in a static field.
        g_live_handler_count++;
    }
    Permit();
    if (st->handler_proc == NULL) {
        __throw_simple_exception("RunningProcess: CreateNewProc(handler) failed", "in startNative", &__result);
        goto __exit;
    }
    rp_log_event("[rp] handler_port=", (LONG) st->handler_port);

    // Allocate FakeFileHandles via AllocDosObject(DOS_FILEHANDLE).
    // Plain AllocMem(sizeof(struct FileHandle)) gives only the public
    // 44-byte struct, but V40 dos.library has PRIVATE fields beyond
    // that which FPuts (LVO -342) requires. Without those, FPuts
    // silently drops writes — which is why bebbossh's amiprintf
    // (which routes through FPuts via amistdio.h) was invisible
    // to our handler. Confirmed via child5 in HandlerTest harness.
    struct FileHandle * fh_in  = (struct FileHandle *) AllocDosObject(DOS_FILEHANDLE, NULL);
    struct FileHandle * fh_out = (struct FileHandle *) AllocDosObject(DOS_FILEHANDLE, NULL);
    struct FileHandle * fh_err = (struct FileHandle *) AllocDosObject(DOS_FILEHANDLE, NULL);
    if (fh_in == NULL || fh_out == NULL || fh_err == NULL) {
        if (fh_in  != NULL) FreeDosObject(DOS_FILEHANDLE, fh_in);
        if (fh_out != NULL) FreeDosObject(DOS_FILEHANDLE, fh_out);
        if (fh_err != NULL) FreeDosObject(DOS_FILEHANDLE, fh_err);
        __throw_simple_exception("RunningProcess: AllocDosObject(fh) failed", "in startNative", &__result);
        goto __exit;
    }
    // MorphOS's dosextens.h types fh_Port as LONG (the field is
    // documented as "true if interactive" — historically the type
    // was just bool-ish). Cast through; non-NULL still flips
    // IsInteractive(), and the handler port is a valid pointer
    // either way.
    fh_in->fh_Type  = st->handler_port;
    fh_in->fh_Port  = (LONG) st->handler_port;
    fh_in->fh_Arg1  = (LONG) st;
    fh_out->fh_Type = st->handler_port;
    fh_out->fh_Port = (LONG) st->handler_port;
    fh_out->fh_Arg1 = (LONG) st;
    fh_err->fh_Type = st->handler_port;
    fh_err->fh_Port = (LONG) st->handler_port;
    fh_err->fh_Arg1 = (LONG) st;
    d->fh_in_bptr  = MKBADDR(fh_in);
    d->fh_out_bptr = MKBADDR(fh_out);
    d->fh_err_bptr = MKBADDR(fh_err);
    st->open_count = 3;
    st->any_open   = TRUE;

    // No ready banner. It was the first thing in every captured command's
    // output and in the CLI panel, which made it look like program output;
    // callers had to strip it back off again. The log path it announced is
    // developer state, not something the user asked to see.

    // CWD swap (LoadSeg honours current dir).
    if (workingDir != NULL) {
        string_holder * wd_holder = (string_holder *) ((char *) workingDir + sizeof(aobject));
        const char * wd_str = wd_holder->string_value;
        if (wd_str != NULL && wd_str[0] != 0) {
            AM_OS_PATH(os_dir, wd_str);
            BPTR new_lock = Lock((CONST_STRPTR) os_dir, ACCESS_READ);
            if (new_lock != 0) {
                d->old_cwd_lock = CurrentDir(new_lock);
                d->has_old_cwd = TRUE;
            }
        }
    }

    // Fill the lock pool (see rp_state.cached_locks). DupLock failures
    // leave slots 0 and the handler replies "not known" when it runs dry.
    {
        struct Process * self_proc = (struct Process *) FindTask(NULL);
        BPTR src_lock = (self_proc != NULL) ? self_proc->pr_CurrentDir : 0;
        if (src_lock != 0) {
            int li;
            for (li = 0; li < RP_LOCK_POOL_SIZE; li++) {
                st->cached_locks[li] = DupLock(src_lock);
            }
        }
    }
    // Parse "binary args..." and LoadSeg.
    string_holder * cmd_holder = (string_holder *) ((char *) command + sizeof(aobject));
    const char * cmd_str = (cmd_holder != NULL) ? cmd_holder->string_value : NULL;
    if (cmd_str == NULL || cmd_str[0] == 0) {
        if (d->has_old_cwd) {
            BPTR nl = CurrentDir(d->old_cwd_lock);
            if (nl != 0) UnLock(nl);
            d->has_old_cwd = FALSE;
        }
        __throw_simple_exception("RunningProcess: empty command", "in startNative", &__result);
        goto __exit;
    }
    static char g_cmd_buf[256];
    static char g_arg_buf[512];
    rp_split_cmd(cmd_str, g_cmd_buf, sizeof(g_cmd_buf), g_arg_buf, sizeof(g_arg_buf));
    rp_log_str("[rp] LoadSeg "); rp_log_str(g_cmd_buf); rp_log_str("\n");
    rp_log_str("[rp] args=");    rp_log_str(g_arg_buf);

    BPTR seg = rp_loadseg_with_path(g_cmd_buf);
    if (seg == 0) {
        rp_log_event("[rp] LoadSeg failed, IoErr=", IoErr());
        if (d->has_old_cwd) {
            BPTR nl = CurrentDir(d->old_cwd_lock);
            if (nl != 0) UnLock(nl);
            d->has_old_cwd = FALSE;
        }
        __throw_simple_exception("RunningProcess: LoadSeg failed (binary not found)", "in startNative", &__result);
        goto __exit;
    }
    d->child_seg = seg;

    // Spawn the child. NP_FreeSeglist=TRUE so the child unloads its
    // own seg on exit.
    Forbid();
    // Command-search path for the child and everything IT spawns.
    // Fresh per spawn: NP_Path transfers ownership and the child frees the
    // chain on exit. 0 means "no extra dirs" and the tag is omitted so the
    // child keeps its default inherited path.
    BPTR sp_chain = __build_spawn_path();
    // Ported from the amigaos backend, where each of these was added for
    // ixemul children (GNU make, gcc, coreutils): ixemul reads pr_HomeDir
    // at libc init to find its config and the program's own location, and
    // NP_CurrentDir is what makes a relative path handed to the child land
    // in the directory the terminal shows. Two separate locks -- DOS frees
    // them independently on exit.
    //
    // HomeDir IS the child's PROGDIR:, so it must name the drawer the BINARY
    // was loaded from, NOT our current directory. Passing NP_HomeDir at all
    // overrides the loader's default, so duplicating pr_CurrentDir here (what
    // this used to do) silently pointed PROGDIR: at whatever folder the CLI
    // was showing -- `amlc`, launched by the studio with the workspace as cwd,
    // looked for PROGDIR:config.json and PROGDIR:templates/package.yml inside
    // the NEW PROJECT instead of its own extension drawer and quietly fell
    // back to the built-in cross-compiling scaffold.
    BPTR child_home_lock = 0;
    BPTR child_cwd_lock = 0;
    {
        struct Process * self_proc = (struct Process *) FindTask(NULL);
        BPTR src_lock = (self_proc != NULL) ? self_proc->pr_CurrentDir : 0;
        child_home_lock = rp_lock_binary_dir();
        if (child_home_lock == 0 && src_lock != 0) {
            // Bare name resolved out of the cwd, or the drawer would not
            // lock: the cwd is the best answer available.
            child_home_lock = DupLock(src_lock);
        }
        if (src_lock != 0) {
            child_cwd_lock = DupLock(src_lock);
        }
    }
    LONG child_stack = (d->pending_stack > 0) ? d->pending_stack : RP_DEFAULT_CHILD_STACK;
    if (child_stack < RP_MIN_CHILD_STACK) child_stack = RP_MIN_CHILD_STACK;
    rp_log_event("[rp] child stack =", child_stack);
    char child_command_name[105];
    rp_command_name(g_cmd_buf, child_command_name);
    struct Process * child = CreateNewProcTags(
        NP_Seglist,     (ULONG) seg,
        NP_FreeSeglist, TRUE,
        NP_Cli,         TRUE,
        NP_Input,       (ULONG) d->fh_in_bptr,
        NP_Output,      (ULONG) d->fh_out_bptr,
        NP_Error,       (ULONG) d->fh_err_bptr,    /* ignored on V40, see below */
        NP_ConsoleTask, (ULONG) st->handler_port,
        NP_Arguments,   (ULONG) g_arg_buf,
        // Explicit: a child inherits the CREATING task's priority, and the
        // application's UI task may run above 0 (am-ide raises itself to
        // +1 so it preempts its workers). A compiler at +1 would then sit
        // above the priority-0 IO worker and freeze every network request
        // for the whole build. Children -- and everything they spawn --
        // stay at the conventional 0.
        NP_Priority,    (ULONG) 0,
        NP_Name,        (ULONG) "amStudioChild",
        NP_CommandName, (ULONG) child_command_name,
        NP_StackSize,   (ULONG) child_stack,
        // NP_StackSize is the 68k stack. PPC code, which is what we start, runs on
        // this one; left out it is 32 KB, and a language server ran off its end,
        // corrupted memory and vanished at random.
        NP_PPCStackSize, (ULONG) child_stack,
        (child_home_lock != 0 ? NP_HomeDir : TAG_IGNORE), (ULONG) child_home_lock,
        (child_cwd_lock != 0 ? NP_CurrentDir : TAG_IGNORE), (ULONG) child_cwd_lock,
        NP_CopyVars,    TRUE,
        (sp_chain != 0 ? NP_Path : TAG_IGNORE), (ULONG) sp_chain,
        // No NP_ExitCode on MorphOS — ACTION_END flips child_exited.
        TAG_DONE);
    // NDK note in dostags.h: "V40 DID NOT, unlike claimed, support
    // NP_Error and NP_CloseError." On Kickstart 3.1 (V40) NP_Error
    // is silently dropped — pr_CES stays 0, and libnix's stdio
    // init then opens CONSOLE: (a fresh visible window) as stderr.
    // bebbossh writes its cert / password prompt to that stderr,
    // so we never see it in the panel and the user gets a popup
    // CON: window instead. Manually set pr_CES while Forbid is
    // held so the child hasn't run yet.
    if (child == NULL) {
        if (child_home_lock != 0) UnLock(child_home_lock);
        if (child_cwd_lock != 0) UnLock(child_cwd_lock);
    }
    if (child != NULL) {
        st->child_task = (struct Task *) child;
        // V40 fix: NP_Error silently dropped, set pr_CES manually.
        child->pr_CES = d->fh_err_bptr;

        // V40 fix: CLI struct's standard I/O fields aren't fully
        // populated from NP_Input/NP_Output either — some programs
        // (incl. stock C:Version) write via cli_CurrentOutput rather
        // than pr_COS, and that field's left as whatever dos.library
        // happened to inherit. Set them all explicitly so the child
        // has no ambiguity.
        struct CommandLineInterface * cli =
            (struct CommandLineInterface *) BADDR(child->pr_CLI);
        if (cli != NULL) {
            cli->cli_StandardInput  = d->fh_in_bptr;
            cli->cli_CurrentInput   = d->fh_in_bptr;
            cli->cli_StandardOutput = d->fh_out_bptr;
            cli->cli_CurrentOutput  = d->fh_out_bptr;
            // As on amigaos: ixemul branches on cli_Interactive for stdio
            // buffering (some versions abort with exit 161 when it reads
            // 0), and reconstructs argv[0] from cli_CommandName -- a NULL
            // BSTR there is the NULL store that crashed GNU make right
            // after its banner. Mirror what a shell-spawned process gets.
            cli->cli_Interactive    = 1;
            cli->cli_Background     = 0;
            // DOS owns and frees cli_CommandName. NP_CommandName supplies it; a
            // static buffer put here made every exit free memory that was never
            // allocated ("TLSF_FreeMem: wrong size").
            rp_log_event("[rp] CLI patched, cli=", (LONG) cli);
        } else {
            rp_log_event("[rp] no CLI on child (pr_CLI=", (LONG) child->pr_CLI);
        }
    }
    Permit();

    // Restore CWD regardless of spawn outcome.
    if (d->has_old_cwd) {
        BPTR nl = CurrentDir(d->old_cwd_lock);
        if (nl != 0) UnLock(nl);
        d->has_old_cwd = FALSE;
        d->old_cwd_lock = 0;
    }

    if (child == NULL) {
        rp_log_event("[rp] CreateNewProc(child) failed", 0);
        UnLoadSeg(seg);
        d->child_seg = 0;
        __throw_simple_exception("RunningProcess: CreateNewProc(child) failed", "in startNative", &__result);
        goto __exit;
    }
    d->child_owns_seg = TRUE;
    // Confirm the new process actually got our FH wiring + handler
    // port. If any of these don't match what we passed in NP_*, the
    // tag wasn't honoured for some reason and we'll see writes go
    // elsewhere.
    rp_log_event("[rp] child pr_CIS=",         (LONG) child->pr_CIS);
    rp_log_event("[rp] child pr_COS=",         (LONG) child->pr_COS);
    rp_log_event("[rp] child pr_CES=",         (LONG) child->pr_CES);
    rp_log_event("[rp] child pr_ConsoleTask=", (LONG) child->pr_ConsoleTask);
    rp_log_event("[rp] expected fh_out_bptr=", (LONG) d->fh_out_bptr);
    rp_log_event("[rp] expected handler_port=",(LONG) st->handler_port);

__exit: ;
    return __result;
}

function_result Am_Lang_RunningProcess_tryReadOutput_0(aobject * const this) {
    function_result __result = { .has_return_value = true };
    __result.return_value.value.object_value = __create_string("", &Am_Lang_String);

#if RP_VERBOSE_LOG
    // Periodic Signal-counter dump for verifying the wake mechanism
    // (Forbid-block logging from the handler hot path crashed
    // earlier; doing it here on the main thread is safe). Off by
    // default — fires on every drainProcess tick, which is N times
    // per second of an active session.
    static ULONG s_last_sig = 0;
    static ULONG s_last_skip = 0;
    if (g_wake_signal_count != s_last_sig || g_wake_skipped_count != s_last_skip) {
        char lbuf[80]; int lp = 0;
        const char * lbl = "[wake-stats] sig="; while (*lbl) lbuf[lp++] = *lbl++;
        ULONG v = g_wake_signal_count;
        char tmp[12]; int t = 0;
        if (v == 0) tmp[t++] = '0';
        while (v > 0) { tmp[t++] = (char)('0' + (v % 10)); v /= 10; }
        while (t > 0) lbuf[lp++] = tmp[--t];
        const char * lbl2 = " skipped="; while (*lbl2) lbuf[lp++] = *lbl2++;
        v = g_wake_skipped_count; t = 0;
        if (v == 0) tmp[t++] = '0';
        while (v > 0) { tmp[t++] = (char)('0' + (v % 10)); v /= 10; }
        while (t > 0) lbuf[lp++] = tmp[--t];
        lbuf[lp++] = '\n';
        if (g_log_fh != 0) { Write(g_log_fh, lbuf, lp); Flush(g_log_fh); }
        s_last_sig = g_wake_signal_count;
        s_last_skip = g_wake_skipped_count;
    }
#endif

    running_process_data * d = rp_data(this);
    if (d == NULL || d->state == NULL) goto __exit;

    UBYTE buf[2048];
    Forbid();
    ULONG n = rp_pop(&d->state->out, buf, sizeof(buf) - 1);
    Permit();
    if (n > 0) {
        buf[n] = 0;
        __result.return_value.value.object_value = __create_string((char const *) buf, &Am_Lang_String);
    }

__exit: ;
    return __result;
}

// Binary read: pop raw bytes from the out ring into a fresh UByte[]
// (no NUL-terminate / strlen), so a binary packfile survives intact.
function_result Am_Lang_RunningProcess_tryReadOutputBytes_0(aobject * const this) {
    function_result __result = { .has_return_value = true };
    running_process_data * d = rp_data(this);
    UBYTE buf[2048];
    ULONG n = 0;
    if (d != NULL && d->state != NULL) {
        Forbid();
        n = rp_pop(&d->state->out, buf, sizeof(buf));
        Permit();
    }
    aobject * arr = __create_array((unsigned int) n, 1, &Am_Lang_Array_ta_Am_Lang_UByte, uchar_type);
    if (n > 0) {
        array_holder * ah = (array_holder *) ((char *) arr + sizeof(aobject));
        memcpy(ah->array_data, buf, (size_t) n);
    }
    __result.return_value.value.object_value = arr;
    return __result;
}

// Binary write: push raw bytes from a UByte[] into the in ring.
function_result Am_Lang_RunningProcess_writeInputBytes_0(aobject * const this, aobject * data, const long long offset, const unsigned int length) {
    function_result __result = { .has_return_value = true };
    unsigned int wrote = 0;
    running_process_data * d = rp_data(this);
    if (d != NULL && d->state != NULL && data != NULL && !d->state->child_exited) {
        array_holder * ah = (array_holder *) ((char *) data + sizeof(aobject));
        if (offset >= 0 && (unsigned long long) offset + length <= ah->size) {
            Forbid();
            wrote = (unsigned int) rp_push(&d->state->in,
                        (const UBYTE *) ((unsigned char *) ah->array_data + offset),
                        (ULONG) length);
            rp_fulfil_deferred(d->state);
            Permit();
        }
    }
    __result.return_value.value.uint_value = wrote;
    __result.return_value.flags = PRIMITIVE_UINT;
    return __result;
}

function_result Am_Lang_RunningProcess_enableBinaryMode_0(aobject * const this) {
    function_result __result = { .has_return_value = false };
    running_process_data * d = rp_data(this);
    if (d != NULL) d->binary = 1;
    return __result;
}

function_result Am_Lang_RunningProcess_writeInput_0(aobject * const this, aobject * text) {
    function_result __result = { .has_return_value = false };

    running_process_data * d = rp_data(this);
    if (d == NULL || d->state == NULL || text == NULL) goto __exit;
    rp_state * st = d->state;
    if (st->child_exited) goto __exit;

    string_holder * h = (string_holder *) ((char *) text + sizeof(aobject));
    if (h == NULL || h->string_value == NULL) goto __exit;
    // AmLang strings are NOT necessarily \0-terminated — use the
    // explicit `length` field. Using strlen here previously made
    // writeInput silently truncate at the first incidental \0 in
    // adjacent memory.
    LONG len = (LONG) h->length;
    if (len <= 0) goto __exit;

    // Log the actual writeInput bytes — length-bounded so we use
    // h->length (AmLang strings are NOT \0-terminated). Both a
    // textual line and a hex dump help spot stray control chars.
    {
        char tbuf[200]; int tp = 0;
        const char * lbl = "[rp] writeInput[";
        while (*lbl) tbuf[tp++] = *lbl++;
        // numeric length
        LONG v = len; int dt = 0; char tmp[12];
        if (v == 0) tmp[dt++] = '0';
        while (v > 0) { tmp[dt++] = (char)('0' + (v % 10)); v /= 10; }
        while (dt > 0) tbuf[tp++] = tmp[--dt];
        tbuf[tp++] = ']'; tbuf[tp++] = ':'; tbuf[tp++] = ' ';
        LONG i = 0;
        while (i < len && tp < 180) {
            UBYTE b = (UBYTE) h->string_value[i];
            tbuf[tp++] = (b >= 32 && b < 127) ? (char) b : '.';
            i++;
        }
        tbuf[tp++] = '\n';
        if (g_log_fh != 0) Write(g_log_fh, tbuf, tp);

        char hbuf[200]; int hp = 0;
        const char * pre = "[rp]   bytes=";
        while (*pre) hbuf[hp++] = *pre++;
        i = 0;
        while (i < len && hp < 180) {
            UBYTE b = (UBYTE) h->string_value[i];
            const char * hx = "0123456789abcdef";
            hbuf[hp++] = hx[(b >> 4) & 0xF];
            hbuf[hp++] = hx[b & 0xF];
            hbuf[hp++] = ' ';
            i++;
        }
        hbuf[hp++] = '\n';
        if (g_log_fh != 0) Write(g_log_fh, hbuf, hp);
    }
    Forbid();
    rp_push(&st->in, (const UBYTE *) h->string_value, (ULONG) len);
    rp_fulfil_deferred(st);
    Permit();

__exit: ;
    return __result;
}

// TRUE when `task` is the running task or is queued on Exec's ready /
// waiting lists. Must be called under Forbid(). A task that has RemTask'd
// itself is on neither list. (The pointer could in theory be recycled by a
// new task at the same address before we look; the only consequence is one
// extra "still alive" poll.)
static BOOL rp_task_exists(struct Task * task) {
    if (task == NULL) return FALSE;
    if (SysBase->ThisTask == task) return TRUE;
    // Disable, not just the caller's Forbid: an interrupt that signals the task
    // moves it from TaskWait to TaskReady. Between the two walks below that put
    // it on neither, and a healthy child was reported as exited -- some 13 times
    // a second for a child waking from a 10 ms timer.
    BOOL found = FALSE;
    struct Node * n;
    Disable();
    for (n = SysBase->TaskReady.lh_Head; !found && n->ln_Succ != NULL; n = n->ln_Succ) {
        if ((struct Task *) n == task) found = TRUE;
    }
    for (n = SysBase->TaskWait.lh_Head; !found && n->ln_Succ != NULL; n = n->ln_Succ) {
        if ((struct Task *) n == task) found = TRUE;
    }
    Enable();
    return found;
}

function_result Am_Lang_RunningProcess_isAlive_0(aobject * const this) {
    function_result __result = { .has_return_value = true };
    running_process_data * d = rp_data(this);
    BOOL alive = FALSE;
    if (d != NULL && d->state != NULL) {
        Forbid();
        struct rp_state * stp = d->state;
        if (!stp->child_exited && stp->child_task != NULL) {
            if (rp_task_exists(stp->child_task)) {
                stp->missed_polls = 0;
            } else if (++stp->missed_polls >= RP_GONE_POLLS) {
                // Gone without an ACTION_END (ixemul exit path): mark it
                // exited the same way the packet handler would.
                stp->child_exited = TRUE;
                stp->in.writer_closed = TRUE;
                stp->child_task = NULL;
            }
        }
        BOOL exited = stp->child_exited;
        ULONG queued = stp->out.count;
        Permit();
        if (!exited || queued > 0) alive = TRUE;
    }
    __result.return_value.value.bool_value = alive ? true : false;
    return __result;
}

// Exit-code stub for MorphOS — NP_ExitCode is m68k-only here, so we
// don't have a real exit status to expose. Return 0 so the New CLI
// retry gate (which compares against 161) never trips. Acceptable for
// now; native-side stderr-leak detection is amStudio-on-V40-specific.
function_result Am_Lang_RunningProcess_exitCode_0(aobject * const this) {
    function_result __result = { .has_return_value = true };
    (void) this;
    __result.return_value.value.int_value = 0;
    return __result;
}

function_result Am_Lang_RunningProcess_setStackSize_0(aobject * const this, int var_bytes) {
    function_result __result = { .has_return_value = false };
    running_process_data * d = rp_data(this);
    if (d != NULL) {
        LONG b = (LONG) var_bytes;
        if (b > 0 && b < RP_MIN_CHILD_STACK) b = RP_MIN_CHILD_STACK;
        d->pending_stack = b;
        rp_log_event("[rp] setStackSize =", b);
    }
    return __result;
}

function_result Am_Lang_RunningProcess_setReportedSize_0(aobject * const this, int var_rows, int var_cols) {
    function_result __result = { .has_return_value = false };
    running_process_data * d = rp_data(this);
    if (d != NULL && d->state != NULL) {
        LONG r = (LONG) var_rows;
        LONG c = (LONG) var_cols;
        if (r < 1) r = 1;
        if (c < 1) c = 1;
        d->state->reported_rows = r;
        d->state->reported_cols = c;
    }
    return __result;
}

function_result Am_Lang_RunningProcess_isRawMode_0(aobject * const this) {
    function_result __result = { .has_return_value = true };
    running_process_data * d = rp_data(this);
    BOOL raw = FALSE;
    if (d != NULL && d->state != NULL) {
        raw = d->state->raw_mode;
    }
    __result.return_value.value.bool_value = raw ? true : false;
    return __result;
}

function_result Am_Lang_RunningProcess_close_0(aobject * const this) {
    function_result __result = { .has_return_value = false };
    running_process_data * d = rp_data(this);
    if (d != NULL && d->state != NULL) {
        rp_handler_die(d->state);
        rp_state_release(d->state);
        d->state = NULL;
    }
    return __result;
}

// See amigaos backend for the rationale. Stub on morphos-ppc — the
// close_0 tear-down path here doesn't have the freed-fh_Type hazard
// that terminateChild fixes, so a no-op is safe.
function_result Am_Lang_RunningProcess_terminateChild_0(aobject * const this) {
    function_result __result = { .has_return_value = false };
    running_process_data * d = rp_data(this);
    if (d != NULL && d->state != NULL) {
        rp_state * st = d->state;
        // Same recipe as the amigaos backend: Ctrl-C is a signal to the
        // child's task, letting it exit on its own terms, and the handle is
        // reaped by the normal isAlive() polling. Read under Forbid -- the
        // handler nulls child_task as the child goes away, and signalling a
        // freed task struct is a crash.
        Forbid();
        if (!st->child_exited && st->child_task != NULL) {
            Signal((struct Task *) st->child_task, SIGBREAKF_CTRL_C);
        }
        Permit();
    }
    return __result;
}

// Static method — sets the process-global wake target for ALL future
// (and current) handler tasks. Pass taskPtr=0 to clear.
function_result Am_Lang_RunningProcess_setGlobalWake_0(long long var_taskPtr, int var_sigBit) {
    function_result __result = { .has_return_value = false };
    g_wake_task = (struct Task *) (ULONG) var_taskPtr;
    if (var_sigBit >= 0 && var_sigBit < 32) {
        g_wake_sig_bit = (UBYTE) var_sigBit;
    } else {
        g_wake_sig_bit = 0;
        g_wake_task = NULL;
    }
    rp_log_event("[rp] setGlobalWake taskPtr=", (LONG) var_taskPtr);
    rp_log_event("[rp] setGlobalWake sigBit=", (LONG) var_sigBit);
    return __result;
}

// Force every still-running handler Process to terminate, then
// wait briefly for each to actually go away. Called from the
// `#runOnExit` hook in RunningProcess.aml so it fires after
// `main()` returns but before the runtime tears down statics.
//
// Why we can't just rely on per-instance release: when the
// AmLang program exits "the hard way" (window-close → main
// returns without explicitly close()-ing each CliApp's
// RunningProcess), the AmLang GC never runs and the handler
// Processes stay in WaitPort forever. The C runtime then
// UnLoadSeg()s the program; the handlers' code pages get
// freed; the next time an idle handler is dispatched it
// executes garbage and the user sees an alert with the stale
// `AmLangTTY` name. Solving that needs a sweep at exit time
// that walks every live handler and tells it to die.
//
// Strategy: snapshot the list of handler Processes (so we
// don't have to hold Forbid for the duration of the wait),
// send each one an ACTION_DIE + flag shutdown_requested, then
// poll-with-Delay until the global list empties. Capped at
// ~1.2s total wait so a wedged handler can't block exit
// forever — in that bad case the user might still see a
// stale alert, but that's strictly better than today's
// "every exit shows one".
#define RP_SHUTDOWN_TIMEOUT_TICKS  60   // 60 ticks = ~1.2 seconds
#define RP_SHUTDOWN_POLL_TICKS      2   // 2 ticks  = ~40 ms per poll

function_result Am_Lang_RunningProcess_shutdownAllNative_0(void) {
    function_result __result = { .has_return_value = false };

    // Print a single combined diagnostic line covering all four
    // counters so we can tell at a glance which segment of the
    // handler lifecycle is hanging:
    //   live     — handlers tracked as alive (++start, --end)
    //   entered  — handler entry function actually ran
    //   die_seen — handler observed shutdown_requested
    //   exited   — handler reached its exit cleanup
    {
        char msg[160]; int p = 0;
        const char * pre = "[rp] shutdownAll: live=";
        while (*pre) msg[p++] = *pre++;
        LONG values[4] = {
            g_live_handler_count,
            g_handler_entered_count,
            g_handler_die_seen_count,
            g_handler_exited_count
        };
        const char * labels[4] = { "", " entered=", " die_seen=", " exited=" };
        for (int k = 0; k < 4; k++) {
            const char * lab = labels[k];
            while (*lab) msg[p++] = *lab++;
            LONG v = values[k]; BOOL neg = (v < 0); if (neg) v = -v;
            char tmp[12]; int t = 0;
            if (v == 0) tmp[t++] = '0';
            while (v > 0) { tmp[t++] = (char)('0' + v % 10); v /= 10; }
            if (neg) msg[p++] = '-';
            while (t > 0) msg[p++] = tmp[--t];
        }
        msg[p] = 0;
        rp_stdout_line(msg);
    }

    LONG live = g_live_handler_count;
    if (live <= 0) {
        rp_stdout_line("[rp] shutdownAll: no live handlers");
        return __result;
    }

    // Walk the list once under Forbid, mark every handler for
    // shutdown, and snapshot the ports we still need to DIE
    // into a local array. We send the DIEs OUTSIDE Forbid
    // because rp_handler_die calls AllocMem internally.
    //
    // 64 handlers is way more than any realistic amStudio
    // session — if you exceed this you've got bigger problems
    // than menu-item cleanup. Excess handlers fall through to
    // the poll loop and time out unkilled.
    #define RP_MAX_SHUTDOWN_TARGETS 64
    rp_state * targets[RP_MAX_SHUTDOWN_TARGETS];
    int n_targets = 0;

    Forbid();
    rp_state * cur = g_handler_list_head;
    while (cur != NULL && n_targets < RP_MAX_SHUTDOWN_TARGETS) {
        cur->shutdown_requested = TRUE;
        if (cur->handler_port != NULL) {
            targets[n_targets++] = cur;
        }
        cur = cur->next_handler;
    }
    Permit();

    // Probe whether the handler Task we tracked is actually
    // still in exec's task list. FindTask returns NULL if no
    // task with that name exists. If we see live=1 but
    // FindTask returns NULL, the handler died via some path
    // that bypassed our counter decrement (e.g. a crash /
    // RemTask). If FindTask returns non-NULL, the handler is
    // alive but ignoring DIE.
    {
        struct Task * found = FindTask((STRPTR) RP_TTY_TASK_NAME);
        char msg[80]; int p = 0;
        const char * pre = "[rp] shutdownAll: FindTask(AmLangTTY)=";
        while (*pre) msg[p++] = *pre++;
        if (found == NULL) {
            const char * tag = "NULL";
            while (*tag) msg[p++] = *tag++;
        } else {
            const char * tag = "ALIVE";
            while (*tag) msg[p++] = *tag++;
        }
        msg[p] = 0;
        rp_stdout_line(msg);
    }

    // Send DIE to each captured handler. Each one wakes the
    // handler out of WaitPort; it sees shutdown_requested and
    // exits its main loop, ending with g_live_handler_count--.
    for (int i = 0; i < n_targets; i++) {
        rp_handler_die(targets[i]);
    }

    // Poll the live counter. Each tick is ~20ms (50 Hz);
    // RP_SHUTDOWN_TIMEOUT_TICKS=60 → ~1.2s cap. In practice a
    // handler picks up the DIE and exits within one or two
    // ticks, so we typically return well under 100ms.
    ULONG waited = 0;
    while (waited < RP_SHUTDOWN_TIMEOUT_TICKS) {
        if (g_live_handler_count <= 0) break;
        Delay(RP_SHUTDOWN_POLL_TICKS);
        waited += RP_SHUTDOWN_POLL_TICKS;
    }

    {
        char msg[200]; int p = 0;
        const char * pre = "[rp] shutdownAll: done, remaining=";
        while (*pre) msg[p++] = *pre++;
        LONG values[5] = {
            g_live_handler_count, (LONG) waited,
            g_handler_entered_count, g_handler_die_seen_count, g_handler_exited_count
        };
        const char * labels[5] = {
            "", " waited_ticks=", " entered=", " die_seen=", " exited="
        };
        for (int k = 0; k < 5; k++) {
            const char * lab = labels[k];
            while (*lab) msg[p++] = *lab++;
            LONG v = values[k]; BOOL neg = (v < 0); if (neg) v = -v;
            char tmp[12]; int t = 0;
            if (v == 0) tmp[t++] = '0';
            while (v > 0) { tmp[t++] = (char)('0' + v % 10); v /= 10; }
            if (neg) msg[p++] = '-';
            while (t > 0) msg[p++] = tmp[--t];
        }
        msg[p] = 0;
        rp_stdout_line(msg);
    }

    return __result;
}
