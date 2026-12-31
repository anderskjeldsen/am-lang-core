#pragma once

#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>

// ---------------------------------------------------------------------------
// Threading model: ISOLATES (share-nothing).
//
// Every AmLang thread is an isolate: it owns its objects, its own copy of
// every mutable static property, and a mailbox. Nothing is shared between
// isolates except immutable class metadata (aclass, vtables, string-constant
// bytes), so reference counts are plain non-atomic ++/-- and the object hot
// paths take no lock at all. The only cross-isolate operations are
//   * Thread.send / Thread.receive — the payload graph is deep-copied by the
//     sender into a staging list and spliced into the receiver's heap when
//     received (__amlc_send / __amlc_receive), and
//   * the isolate handle counts and the mailbox queues, guarded by the small
//     global lock (__amlc_global_lock: a pthread mutex, or Forbid/Permit on
//     the Amiga family).
// See am-lang-compiler-code/docs/TASK_ISOLATE_THREADS.md.
// ---------------------------------------------------------------------------


//#define CLASS_TYPE_PRIMITIVE 1
//#define CLASS_TYPE_NORMAL 0


// 10000000 = primitive
// 10000001 = primitive + nullable
// 10000011 = primitive + null
// 10000010 = invalid state because it's null but not nullable
// 10000100 = unsigned byte (1 << 0)
// 10010100 = unsigned short (1 << 1)
// 10100100 = unsigned int (1 << 2)
// 10110100 = unsigned long (1 << 3) 
// 10000000 = signed byte (1 << 0)
// 10010000 = signed short (1 << 1)
// 10100000 = signed int (1 << 2)
// 10110000 = signed long (1 << 3)
// 10101000 = float (1 << 2)
// 10111000 = double (1 << 3)
// 11000000 = bool false
// 11010000 = bool true
// 00000000 = object
#define PRIMITIVE_NULLABLE 1 // can it be null?
#define PRIMITIVE_NULL 2 // is it null?
#define PRIMITIVE_UNSIGNED 4 // is it unsigned?
#define PRIMITIVE_FLOATING_POINT_NUMBER 8
#define PRIMITIVE_BYTE_SIZE_EXP_1 16
#define PRIMITIVE_BYTE_SIZE_EXP_2 32
#define PRIMITIVE 128

#define PRIMITIVE_BOOL 64 | PRIMITIVE // is it a bool type?
//#define PRIMITIVE_BOOL_FALSE PRIMITIVE_BOOL
//#define PRIMITIVE_BOOL_TRUE PRIMITIVE_BOOL | 16 

#define PRIMITIVE_LONG PRIMITIVE_BYTE_SIZE_EXP_1 | PRIMITIVE_BYTE_SIZE_EXP_2 | PRIMITIVE
#define PRIMITIVE_INT PRIMITIVE_BYTE_SIZE_EXP_2 | PRIMITIVE
#define PRIMITIVE_SHORT PRIMITIVE_BYTE_SIZE_EXP_1 | PRIMITIVE
#define PRIMITIVE_BYTE PRIMITIVE
#define PRIMITIVE_CHAR PRIMITIVE_BYTE

#define PRIMITIVE_ULONG PRIMITIVE_LONG | PRIMITIVE_UNSIGNED
#define PRIMITIVE_UINT PRIMITIVE_INT | PRIMITIVE_UNSIGNED
#define PRIMITIVE_USHORT PRIMITIVE_SHORT | PRIMITIVE_UNSIGNED
#define PRIMITIVE_UBYTE PRIMITIVE_BYTE | PRIMITIVE_UNSIGNED
#define PRIMITIVE_UCHAR PRIMITIVE_UBYTE

#define PRIMITIVE_DOUBLE PRIMITIVE_LONG | PRIMITIVE_FLOATING_POINT_NUMBER
#define PRIMITIVE_FLOAT PRIMITIVE_INT | PRIMITIVE_FLOATING_POINT_NUMBER

#define MODIFIER_PRIVATE 1
#define MODIFIER_PROTECTED 2
#define MODIFIER_STATIC 4


/*
BYTE_SIZE_EXP lookup (order: 2,1)
00 => 0 => 1^0 => 1
01 => 1 => 2^1 => 2
10 => 2 => 2^2 => 4
11 => 3 => 2^3 => 8
*/
// BYTE_SIZE_EXP 111 = 7

/*
#define PRIMITIVE_LONG 4 // is it a long?
#define PRIMITIVE_INT 5
#define PRIMITIVE_SHORT 6
#define PRIMITIVE_CHAR 7
#define PRIMITIVE_BOOL 8
*/
// #define PRIMITIVE_ALL PRIMITIVE_LONG | PRIMITIVE_INT | PRIMITIVE_SHORT | PRIMITIVE_CHAR | PRIMITIVE_BOOL // just check if the flags are 0 to see if its an object and not a primitive

extern bool __conditional_logging_on;

typedef struct _aobject aobject;
typedef struct _class_static class_static;
typedef struct _aclass aclass;
typedef void (*__anonymous_function)();
//typedef struct _stack_trace_item stack_trace_item;
//typedef struct _exception_holder exception_holder;
typedef struct _function_result function_result;
typedef union _value value;
typedef struct _nullable_value nullable_value;
typedef struct _property property;
typedef struct _property_info property_info;
typedef struct _iface_implementation iface_implementation;
typedef struct _iface_reference iface_reference;
typedef struct _string_holder string_holder;
typedef struct _array_holder array_holder;
typedef struct _suspend_state suspend_state;
typedef void (*__suspend_function)(suspend_state *);
typedef enum _ctype ctype;
typedef enum _class_type class_type;
typedef struct _class_object_properties class_object_properties;

typedef union _object_properties object_properties;
typedef struct _anonymous_class_state_data anonymous_class_state_data;
typedef struct _sweep_result sweep_result;

enum _ctype { 
    object_type, // 0
    long_type, // 1
    int_type,
    short_type,
    char_type,
    ulong_type,
    uint_type,
    ushort_type,
    uchar_type,
    float_type,
    double_type,
    bool_type,
    any_type,
    void_type
 };

enum _class_type {
    class,
    interface,
    function_reference
};

union _value {
        aobject * object_value; // 0
        void * custom_value; // 1
        long long long_value; // 2
        unsigned long long ulong_value; // 3
        int int_value; // 4
        unsigned int uint_value; // 5
        short short_value; // 6
        unsigned short ushort_value; // 7
        signed char char_value; // 8 -- Byte. `signed`: plain char is unsigned on ARM and PowerPC (#209)
        unsigned char uchar_value; // 9
        bool bool_value; // 10
        #ifdef FEATURE_FLOATING_POINT
        float float_value; // 11
        double double_value; // 12
        #endif
};

struct _string_holder {
    bool is_string_constant;
    // BYTES of UTF-8, not characters -- the comment here used to claim the
    // opposite, which is where a long line of mojibake bugs started. This is
    // what every native passes to fwrite/Text/strstr, and what String.length()
    // reports today.
    unsigned int length;
    char * string_value;
    unsigned int hash;
    // UTF-16 code units, the count Java and JavaScript call a string's length.
    // Computed once at construction in the same pass as the hash, so reading it
    // is free. `char_length == length` is exactly the test for "pure ASCII",
    // which is what lets the indexed operations keep their O(1) byte paths.
    unsigned int char_length;
    // Lazily built UTF-16 view, `char_length` units long, or NULL.
    //
    // Only ever allocated for a NON-ASCII string: when `char_length == length`
    // the byte index IS the unit index, so indexed access is already O(1) off
    // string_value and a cache would be pure waste. That is the overwhelming
    // majority of strings here -- paths, identifiers, HashMap keys, C source --
    // so most strings never allocate it at all.
    //
    // This is the ONLY heap a String owns: `string_value` and this holder are
    // allocated inline with the aobject and die with it, which is why the
    // release hook used to be empty. It is not any more -- see
    // Am_Lang_String__native_release_0.
    unsigned short * wide;
    // Lazily built checkpoints for NON-ASCII strings: pairs (unit index, byte
    // offset) of the first character at or after every __STRING_MARK_STEP-th
    // UTF-16 unit, or NULL. Without them every unit<->byte conversion (substring,
    // indexOf) scanned from the start of the string, so walking a non-ASCII
    // string by index -- a tokenizer, a parser -- was quadratic: one `é` in a
    // comment made v2 tokenize a 2000-line file ~15x slower. Built and published
    // like `wide` (immutable once stored), freed with it.
    unsigned int * unit_marks;
};

#define __STRING_MARK_STEP 32

struct _array_holder {
    unsigned int size; // number of items
    aclass * item_class;
    ctype ctype;
    unsigned char item_size; // size per item
    char * array_data;
};

// rename to: any_value
struct _nullable_value {
    unsigned short flags; // low byte: PRIMITIVE_* bits; high byte: enum tag when the value is an enum (#392). 1 = nullable primitive (this is a primitive that CAN be set to NULL), 2 = primitive null (this is a primitive that is CURRENTLY NULL)
    value value;
};
// object_data.value.object_value

struct _property_info {
    char * name;
    unsigned char modifier;
};

struct _property {
    nullable_value nullable_value;    
};

struct _class_static {
    char * name; // not includng generic param type names
    unsigned int static_properties_count;
    unsigned char annotations_count;
    aobject ** annotations;
    // Index of this class's first static slot in every isolate's `statics`
    // array, assigned by __register_class. Static property i lives at
    // __amlc_isolate()->statics[slot_base + i]: one copy PER ISOLATE.
    unsigned int slot_base;
    class_type type;
    class_static *next;
};

// Reflection (`#reflect` classes, see __amlc_class_ref): one read-only
// descriptor per class (variant), generated into the class's .c and hung
// on the aclass in <Class>_init(). Everything else is materialised lazily.
typedef struct _amlc_prop_desc amlc_prop_desc;
typedef struct _amlc_method_desc amlc_method_desc;
typedef struct _amlc_reflect_desc amlc_reflect_desc;

struct _aclass {
    char * name;
    class_static * const statics;
    aclass * const base;
    __anonymous_function release;
    __anonymous_function mark_children;
    // Deep-copy hook of a NATIVE class that opted into being sendable
    // (`#sendable native class`), see __amlc_native_copy_T. NULL on plain
    // classes (their property slots are copied generically) and on natives
    // that are not sendable — sending one of those throws.
    __anonymous_function copy;
    __anonymous_function * functions;
    aobject * class_ref_singleton;
    unsigned int iface_implementation_count;
    unsigned int functions_count;
    unsigned int properties_count;
    // How many of the property slots can hold an object. 0 means the
    // release and mark walks can skip the slot loop altogether.
    unsigned int object_property_count;
    // Bytes every instance carries past its property array. Only Struct<T>
    // boxes set it (sizeof(struct T)) so the generic copier can clone the
    // value tail; 0 otherwise.
    unsigned int extra_size;
    // `#keepAlways`: instances NEVER come from a scratch arena, whatever
    // extent is open. For classes whose instances escape by construction —
    // Am.Lang.Exception above all, since a throw out of a `scratch { }` block
    // propagates past it — or are long-lived by design. This has to be a
    // runtime flag rather than a compile-time rewrite because the runtime
    // throwers (__create_exception, the bounds/null/size/OOM site helpers)
    // allocate from C, with no `new` site for a compiler to annotate. The
    // compiler resolves inheritance and sets it on every class whose base
    // chain declares the directive.
    bool keep_always;
    iface_implementation * iface_implementations;
    aclass *next;
    // TRACKOBJECTS live-instance counter feeding the `instances(Class)` test
    // intrinsic. A per-class (shared) word touched from every isolate that
    // allocates the class, so concurrent isolates can lose an update —
    // diagnostic accuracy only. Always present so aclass literals stay valid.
    int instance_count;
    // `#reflect`: the class's property descriptor, or NULL. A class without
    // one still answers getClassRef() (name only, created on first use).
    const amlc_reflect_desc * reflect;
    // Registry of reflected classes for ClassRef.getClassRef(name).
    aclass * reflected_next;
};

// Reflected calls pass their arguments in a small fixed array.
#define AMLC_MAX_REFLECT_ARGS 8

#define AMLC_PROP_NULLABLE 1   // declared `T?`
#define AMLC_PROP_STRUCT 2     // slot holds a Struct<T> box

struct _amlc_prop_desc {
    const char * name;
    unsigned int slot;         // index into object_properties...properties[]
    unsigned int flags;        // AMLC_PROP_*
    aclass * type;             // declared type (a variant aclass for generics)
};

// One invokable instance method. `thunk` is a generated
// `function_result (*)(aobject * this, nullable_value * args)` that unpacks
// the argument array into the method's real C parameter types and calls it.
struct _amlc_method_desc {
    const char * name;
    unsigned int arg_count;
    __anonymous_function thunk;
};

struct _amlc_reflect_desc {
    const amlc_prop_desc * props;
    unsigned int count;
    __anonymous_function init_instance;   // <Class>___init_instance, or NULL
    aclass * const * type_args;           // the class's own type arguments, NULL-terminated, or NULL
    const amlc_method_desc * methods;
    unsigned int method_count;
};

// Reflection runtime (core.c / Am/Lang/ClassRef.c).
void __amlc_register_reflected(aclass * const cls);          // from <Class>_init()
aclass * __amlc_find_reflected_class(const char * const name);
aobject * __amlc_class_ref(aclass * const cls);              // the class's ClassRef, created on first use
aobject * __amlc_allocate_immortal(aclass * const cls, size_t extra_size);
void __amlc_make_immortal(aobject * const obj);
void __amlc_reflection_teardown(void);                       // from the generated startup, at exit
ctype __amlc_class_ctype(aclass * const cls);                // primitive class -> value kind, else object_type
unsigned char __amlc_ctype_flags(ctype const t);
nullable_value __amlc_coerce_primitive(nullable_value v, ctype const target);

struct _iface_implementation {    
    aclass * iface_class;
    __anonymous_function * functions;
//    unsigned int functions_count;
};

struct _iface_reference {
    aobject * const implementation_object;
    iface_implementation const * const iface_implementation;
};

struct _class_object_properties {
    nullable_value object_data;
    #if defined(DEBUG) || defined(TRACKOBJECTS)
    int object_id;
    int registry_slot;   // 1 + index in the allocations[] debug registry, 0 = not registered
    #endif
    property * properties;
};

union _object_properties {
    class_object_properties class_object_properties;
    iface_reference iface_reference;
};

struct _aobject {
    aclass * class_ptr;
    // if class_ptr is an interface, object_properties will contain a iface_implementation
    // this object will also hold a reference to the implementation object, and will remove that once this has reached 0.
    // Plain, non-atomic counts: an object belongs to exactly one isolate and
    // is only ever touched by that isolate's thread.
    int reference_count;
    int property_reference_count;
    object_properties object_properties;
    bool marked;
    bool pending_deallocation;
    // Process-global object read from every isolate (string constants,
    // annotations): its reference_count is pinned huge and it is never
    // linked into an isolate's property-referenced list, because those
    // lists are per isolate and unsynchronised.
    bool immortal;
    // Allocated inside a fast-lane arena (see aisolate.fast_depth): freed by
    // dropping the arena's live count, never by free().
    bool chunked;
    // On the isolate's release work list (#1448): a death deferred while a
    // cascade drains iteratively, so the same object is never stacked twice.
    bool release_queued;
    aobject *prev;
    aobject *next;
};

struct _function_result {
    bool has_return_value;
    nullable_value return_value;
    aobject * exception;
};

struct _sweep_result {
    bool is_swept;
    aobject * next;
};

struct _suspend_state {
    suspend_state * parent;
    suspend_state * child;
    __suspend_function function; // to be called by child function when returning
    unsigned int index; // to be used by parent function at re-entry
    unsigned int state_objects_count; // to be used by parent function at re-entry
    nullable_value *state_objects; // to be used by parent function at re-entry
    function_result result; // created by parent, set by child
    // Root-call rendezvous (parent == NULL only). A non-suspend caller and
    // the completing chain each bump this once via __suspend_root_rendezvous;
    // the SECOND arrival (return value != 0) owns the state: the caller
    // reads result.exception (propagating it) and frees, or — when the chain
    // completed detached, after a real suspension — the chain frees.
    // Exactly-once free with no use-after-free in either interleaving.
    int root_handoff;
    // Live-list link (#1468 review 1): every suspend_state still allocated
    // on this isolate, pushed by __amlc_suspend_track at the generated
    // call site and removed by __amlc_suspend_untrack before its owner
    // frees it. __amlc_release_heap frees whatever is still listed, so a
    // stop/OOM unwind that skips the owning frames cannot leak the raw
    // malloc'd state. Only the runtime reads this field.
    suspend_state * track_next;
};

// Returns the previous rendezvous count: 0 = arrived first (other party will
// finish the hand-off), non-zero = arrived second (this party owns cleanup).
int __suspend_root_rendezvous(suspend_state *st);

// Defined when the core tracks live suspend states per isolate (#1468
// review 1): a stop or out-of-memory unwind skips the C frames that own
// the raw-malloc'd suspend_state and its state_objects, and the heap
// release never saw them — they leaked. Generated code guards its
// __amlc_suspend_track/__amlc_suspend_untrack calls with this macro so a
// newer compiler still builds against an older core (the
// AMLC_EXIT_TEARDOWN_SKIP pattern); an older core then keeps its own
// behaviour.
#define AMLC_SUSPEND_STATE_TRACK 1
void __amlc_suspend_track(suspend_state * st);     // generated call site, after the malloc
void __amlc_suspend_untrack(suspend_state * st);   // generated call site, before the free

struct _anonymous_class_state_data {
    unsigned int state_objects_count; // to be used by parent function at re-entry
    nullable_value *state_objects; // to be used by parent function at re-entry
};

/*
aclass Int = {
	.name = "Int",
    .type = CLASS_TYPE_PRIMITIVE,
	.functions = NULL,
    .functions_count = 0,
    .properties_count = 0
};

aclass Long = {
	.name = "Long",
    .type = CLASS_TYPE_PRIMITIVE,
	.functions = NULL,
    .functions_count = 0,
    .properties_count = 0
};
*/

// variables
// variables
extern aclass * __first_class;
extern class_static * __first_class_static;
// Total number of static-property slots registered so far (sum over every
// __register_class'd class). Each isolate allocates this many slots.
extern unsigned int __amlc_static_slot_count;

// ---------------------------------------------------------------------------
// Isolates (share-nothing threads) — see the model note at the top of this
// file and am-lang-compiler-code/docs/TASK_ISOLATE_THREADS.md.
// ---------------------------------------------------------------------------
typedef struct _aisolate aisolate;
typedef struct _amessage amessage;
typedef struct _amailbox amailbox;
typedef struct _aarena aarena;
typedef function_result (*__amlc_static_init_fn)(void);
// Native deep-copy hook (aclass.copy): returns a fresh object of src's class
// holding a copy of src's native payload, allocated in the CURRENT isolate
// with reference_count 1. Children are copied with __amlc_copy_child.
typedef aobject * (*__amlc_native_copy_T)(aobject * const src, void * const copy_ctx);

// A message in flight: the deep-copied payload graph. `payload` carries one
// owned reference; `chain` is the list of the graph's objects
// (what would have gone on the sender's first_object list), spliced
// into the receiver's list when the message is opened.
struct _amessage {
    amessage * next;
    aobject * payload;
    aobject * chain;
    int count;              // objects in the graph (allocation accounting)
    bool failure;           // a worker's "thread failed" notice: receive throws the payload (#467)
};

struct _aisolate {
    // This isolate's copy of every static property: static i of class C is
    // statics[C.statics->slot_base + i]. Allocated at isolate creation, sized
    // by __amlc_static_slot_count, initialised by the static-init table.
    property * statics;
    unsigned int statics_count;
    // Per-isolate heap bookkeeping (was the process-global __first_object):
    // every object of the isolate, linked from allocation to free (#447;
    // before, only property-referenced ones), for the exit-time sweep, the
    // final release and the leak report.
    aobject * first_object;
    aobject * first_detached_object;
    int allocation_count;
    amailbox * mailbox;
    aisolate * parent;          // the spawning isolate (holds a handle on it); NULL for main
    int handle_count;           // Thread handle objects + the running thread itself (global lock)
    bool started;
    bool done;                  // runnable returned, heap torn down; Amiga family: and the task has left the program's code (#459)
    bool joined;
    void * native;              // platform thread data (Thread.c)
    amessage * boot;            // the copied Runnable, opened by the worker on entry
    aobject * self_handle;      // cached Thread handle for getCurrent(), owned by this isolate
    char * name;                // malloc'd copy for the platform task name
    int priority;
    unsigned int stack_size;
    // Fast lane (`fast { ... }` blocks). While fast_depth > 0 every allocation
    // is bump-allocated from `arena` instead of calloc'd; an object's death
    // only drops its arena's live count, and an arena whose count reaches 0
    // is reset and reused. Arenas are per isolate, so none of this locks.
    int fast_depth;
    aarena * arena;             // the arena new objects go into
    aarena * arenas;            // every arena this isolate owns
    aarena * free_arenas;       // empty arenas kept for reuse
    unsigned int free_arena_count;
    // Out-of-memory shutdown (#446). oom_jump is the jmp_buf this isolate
    // jumps to when it runs out of memory or is told to stop: main's
    // shutdown block in startup.c, a worker's teardown in its thread entry.
    // NULL means no target (code from a compiler without the setjmp, e.g.
    // v2): out of memory then throws OutOfMemoryException as before.
    void * oom_jump;
    volatile bool stop_requested;   // set by main's out-of-memory shutdown
    // #1484: set while the worker's Thread finalizers run (inside
    // __amlc_worker_run_finalizers, which arms oom_jump for that phase
    // only). A stop request must never cut a finalizer short, so every stop
    // point reads this and stays inert; an out of memory still jumps (to
    // the phase's own target), which ends the worker and reaches main
    // through the normal out-of-memory shutdown.
    bool in_finalizer_phase;
    bool removed;                   // Amiga family: its task was removed after the join timeout (never done)
    aisolate * live_next;           // every isolate not yet freed (global lock)
    int oom_no_jump;                // > 0: runtime code that must see NULL (deep copy)
    bool oom_suppressed;            // an allocation failed while oom_no_jump > 0
    int fail_alloc_after;           // test hook: fail the allocation after this many (-1 = off)
    bool fail_alloc_sticky;         // test hook: keep failing once the first one failed
    bool releasing_heap;            // inside __amlc_release_heap's zeroed-count passes (#447)
    bool heap_ending;               // anywhere inside __amlc_release_heap, sweep included (#1034)
    // Live suspend states (#1468 review 1): every suspend_state still
    // allocated on this isolate, linked through its track_next field.
    // __amlc_release_heap frees whatever is still listed when the isolate
    // ends, so an unwind that skipped the owning frames cannot leak them.
    suspend_state * suspend_states;
    aobject * release_queue;        // deaths deferred during them, so a long list is not a deep recursion
    // #1448: the normal-path death cascade runs on this explicit work list
    // (same pattern as mark_stack below) instead of the C stack, so a graph
    // of any depth releases in bounded stack. Kept allocated between
    // cascades; freed with the isolate. release_draining_obj is the object
    // the drain loop is currently tearing down: __deallocate_object lets
    // that one through while every other death stacks.
    bool release_draining;
    aobject * release_draining_obj;
    aobject ** release_stack;
    unsigned int release_count;
    unsigned int release_capacity;
    // __mark_object's work stack (iterative marking, #447).
    bool marking;
    aobject ** mark_stack;
    unsigned int mark_count;
    unsigned int mark_capacity;
};

// Default arena size and how many empty arenas an isolate keeps around
// before handing them back to the system.
#ifndef AMLC_ARENA_SIZE
    #if defined(PLATFORM_AMIGAOS)
        #define AMLC_ARENA_SIZE (8 * 1024)
    #else
        #define AMLC_ARENA_SIZE (32 * 1024)
    #endif
#endif
#ifndef AMLC_ARENA_KEEP_FREE
    #define AMLC_ARENA_KEEP_FREE 4
#endif

// The calling thread's isolate — the base of every static-property access,
// so it must be one or two loads. POSIX: a TLS variable. AmigaOS/MorphOS:
// the running task's tc_UserData (SysBase->ThisTask is what FindTask(NULL)
// returns without the library call). AROS and non-gcc Amiga builds go
// through a function (AROS pthreads own tc_UserData; am-cc has no exec
// headers on the hot path). GameCube/Wii (libogc2) takes the AROS route
// too: its threads get no thread-local storage of their own (every thread
// shares r2's TLS block), so a __thread isolate pointer is one value for all
// threads and an object made on a worker gets unlinked from main's list.
#if defined(__AROS__) || defined(AM_PLATFORM_NINTENDO_PPC) || defined(AM_PLATFORM_XENON) || defined(AM_PLATFORM_PS3) || defined(AM_PLATFORM_MACOS9) || defined(AM_PLATFORM_FOCOS)
aisolate * __amlc_isolate_current(void);
#define __amlc_isolate() (__amlc_isolate_current())
#elif defined(__WARPOS__)
    // WarpOS: the program runs on the PPC and SysBase->ThisTask is whatever 68k
    // task runs meanwhile. The runtime keeps a per-thread block in r2.
    #include <wos/wos.h>
    #define __amlc_isolate() ((aisolate *) wos_thread_self()->userdata)
#elif defined(__MORPHOS__) || defined(__AMIGA__) || defined(AMIGA) || defined(PLATFORM_AMIGAOS)
    // AMLC_ISOLATE_VIA_FINDTASK: code that may run on an Emu68 worker core,
    // where SysBase->ThisTask is the task running on the OTHER core.
    // FindTask(NULL) is answered with the worker thread's own task there.
    #if defined(__GNUC__) && !defined(AMLC_ISOLATE_VIA_FINDTASK)
    #include <exec/execbase.h>
    #include <proto/exec.h>
    #define __amlc_isolate() ((aisolate *) SysBase->ThisTask->tc_UserData)
    #else
    aisolate * __amlc_isolate_current(void);
    #define __amlc_isolate() (__amlc_isolate_current())
    #endif
#elif defined(__APPLE__)
// Darwin: every __thread access is a call to _tlv_get_addr, which showed up
// as a quarter of an allocation-heavy loop. While the process has a single
// thread the current isolate IS the main isolate, so read a global instead.
// __amlc_isolate_count is raised before a worker thread is created and
// lowered as that thread's very last runtime action, so whenever it reads
// 1 the calling thread is main.
extern __thread aisolate * __amlc_tls_isolate;
extern aisolate * __amlc_main_isolate_ptr;
extern int __amlc_isolate_count;
#define __amlc_isolate() (__amlc_isolate_count <= 1 ? __amlc_main_isolate_ptr : __amlc_tls_isolate)
#else
extern __thread aisolate * __amlc_tls_isolate;
#define __amlc_isolate() (__amlc_tls_isolate)
#endif
// Startup check for a build target's requiredStack (see CRenderer): exits with
// a message when the stack is known to be smaller. Amiga family only.
#define AMLC_REQUIRE_STACK 1
void __amlc_require_stack(unsigned long required);

void __amlc_isolate_count_inc(void);   // before creating a worker thread
void __amlc_isolate_count_dec(void);   // the worker's last runtime action

// Defined when the core has __amlc_exit_teardown_pending (#1446 review 1).
// The compilers guard their emitted calls with #ifdef AMLC_EXIT_TEARDOWN_SKIP
// so a newer compiler still builds against an older core (the
// AMLC_OOM_SHUTDOWN pattern); an older core then keeps its own exit behavior.
#define AMLC_EXIT_TEARDOWN_SKIP 1

// #1446 (review 1): true when the CALLING isolate is the main one exiting
// while worker threads may still be running. The exit teardown that frees or
// NULLs process-global state — static properties, class metadata, string
// constants — is skipped then, because a live worker may still be reading it
// and the OS reclaims the memory at process exit; the generated startup
// jumps past that teardown to the flush and exit. A worker isolate's own
// teardown never skips: the caller is not the main isolate. The count is
// read under the global lock, the same lock the inc (before a worker thread
// is created) and the dec (the worker's last runtime action) take, so the
// check cannot race a worker ending or starting.
bool __amlc_exit_teardown_pending(void);

// Static property `i` of the class whose class_static is `cs`, in the
// calling isolate. Yields the `property` slot (an lvalue).
#define __static_slot(cs, i) (__amlc_isolate()->statics[(cs)->slot_base + (i)])

// Every class's static initializer, in startup order. Filled in by the
// generated startup before __amlc_isolate_boot_main; run once per isolate.
extern __amlc_static_init_fn * __amlc_static_init_table;
extern unsigned int __amlc_static_init_count;

// Fast-lane arena allocator (see aisolate.fast_depth). A bump allocator:
// each object carries a pointer to its arena in the word just before the
// aobject; death decrements the arena's live count and an arena at zero is
// reset in place. Arenas never move objects.
#define AMLC_ARENA_ALIGN 8
#define AMLC_ARENA_ROUND(n) (((n) + (AMLC_ARENA_ALIGN - 1)) & ~((size_t) (AMLC_ARENA_ALIGN - 1)))
struct _aarena {
    aarena * next;          // isolate's list of every arena (doubly linked:
    aarena * prev;          // detaching one is O(1), as for aobject)
    aarena * next_free;     // free-list link while empty and kept
    char * data;            // aligned start of the object area
    size_t capacity;
    size_t used;
    unsigned int live;      // objects allocated here and not yet dead
};
aobject * __amlc_arena_allocate(aisolate * const iso, size_t const size);
void __amlc_arena_recycle(aisolate * const iso, aarena * const a);
void __amlc_free_object(aobject * const obj);
void __amlc_free_object_in(aisolate * const iso, aobject * const obj);
void __amlc_arenas_free_all(aisolate * const iso);

// Small global lock for the few cross-isolate words: isolate handle counts
// and mailbox queues. pthread mutex on POSIX, Forbid/Permit on the Amiga family.
// stdout LOCK, for the Amiga family: tasks share one `stdout`, and libnix and
// am-cc's C library do not lock a FILE as other systems do. Two threads that
// print at once left lines twice, broken, or crashed the machine (#1710).
// Nests. In a test build every printf of the runtime takes it too.
#if defined(__MORPHOS__) || defined(__AMIGA__) || defined(AMIGA) || defined(PLATFORM_AMIGAOS)
void __amlc_stdout_lock(void);
void __amlc_stdout_unlock(void);
#ifdef TRACKOBJECTS
int __amlc_locked_printf(const char * const format, ...);
#define printf(...) __amlc_locked_printf(__VA_ARGS__)
#endif
#else
#define __amlc_stdout_lock() ((void) 0)
#define __amlc_stdout_unlock() ((void) 0)
#endif

// stdout HOLD: while held, String.print appends to a memory buffer instead
// of touching stdio; release writes it all out and flushes. For code that
// takes the machine away from the OS (ctz-c2p's c2p_init kills the
// interrupts AmigaOS DOS needs, so any Write() would block forever) yet calls
// into AmLang that may println. Nests.
void __amlc_stdout_hold(void);
void __amlc_stdout_release(void);
#ifdef TRACKOBJECTS
bool __amlc_test_stdout_matches(const unsigned char *expected, size_t length);
#endif
int  __amlc_stdout_is_held(void);
int  __amlc_stdout_held_write(const char *text, size_t n);
void __amlc_global_lock(void);
void __amlc_global_unlock(void);

// ---------------------------------------------------------------------------
// Out of memory is fatal (#446). It is not a catchable exception: the
// isolate that runs out prints the site and longjmps to its cleanup.
//   * main: the shutdown block of the generated startup.c, which stops the
//     other threads, waits for them (AMLC_OOM_JOIN_TIMEOUT_MS), runs the
//     normal exit sequence and exits with AMLC_EXIT_FAIL;
//   * a worker: its own teardown (__amlc_worker_run, from Thread.c); it sets
//     __amlc_shutdown_requested and wakes main, without allocating.
// Threads see a stop request at the runtime's blocking points (receive,
// join, sleep) and at every `new` in generated code (AMLC_STOP_POINT).
// One that doesn't within the timeout (3 s; 10 s on AmigaOS/MorphOS) is left
// to the process exit, or on AmigaOS/MorphOS has its Exec task removed
// (RemTask) first, leaking what it held (__amlc_remove_stuck_workers).
// An isolate without a jump target keeps the old behaviour (throws
// OutOfMemoryException); that is what code from a compiler that renders no
// setjmp gets. A build can opt out with -DAMLC_NO_OOM_SHUTDOWN.
// ---------------------------------------------------------------------------
// releaseHeapOnExit (#447): every object is linked into its isolate's
// first_object list from allocation to free, and __amlc_release_heap frees
// what is left when an isolate ends whatever its code count, so frames an
// out-of-memory jump skipped still get their release hooks run (an open
// FileStream is closed). It costs a list link per allocation and an unlink
// per free (about 3% in an allocation-heavy loop), so it is on by default
// only where the OS does not reclaim a program's files, locks and other
// resources at exit: AmigaOS, MorphOS and AROS (AROS has no per-task
// resource tracking either). Elsewhere the process exit closes them; a
// build target enables it with the am-lang-core feature `releaseHeapOnExit`
// (FEATURE_RELEASE_HEAP_ON_EXIT). -DAMLC_NO_RELEASE_HEAP_ON_EXIT turns it
// off everywhere. Without it only property-referenced objects are listed and
// the exit sequence is the mark/sweep it always was.
#if !defined(AMLC_NO_RELEASE_HEAP_ON_EXIT) && (defined(FEATURE_RELEASE_HEAP_ON_EXIT) \
    || defined(__AROS__) || defined(__MORPHOS__) || defined(__AMIGA__) || defined(AMIGA) || defined(PLATFORM_AMIGAOS))
#define AMLC_RELEASE_HEAP_ON_EXIT 1
#endif

#ifndef AMLC_NO_OOM_SHUTDOWN
#include <setjmp.h>
#define AMLC_OOM_SHUTDOWN 1
#endif
#if defined(__MORPHOS__) || defined(__AMIGA__) || defined(AMIGA) || defined(PLATFORM_AMIGAOS) || defined(__AROS__)
#define AMLC_EXIT_FAIL 20       // RETURN_FAIL
#else
#define AMLC_EXIT_FAIL 1
#endif
#define AMLC_JUMP_SHUTDOWN 1    // out of memory or a stop request: orderly shutdown
#define AMLC_JUMP_EMERGENCY 2   // out of memory during the shutdown itself
extern volatile int __amlc_shutdown_requested;
// Defined when the core has __amlc_exit_status_override (#449). The
// compilers guard their emitted read with #ifdef AMLC_EXIT_STATUS_OVERRIDE
// so a newer compiler still builds against an older core (the
// AMLC_EXIT_TEARDOWN_SKIP pattern); an older core then keeps its own exit
// behavior.
#define AMLC_EXIT_STATUS_OVERRIDE 1
// 0 = none; a fatal out-of-memory sets it to AMLC_EXIT_FAIL, and the
// startup exits with it instead of main's own code when the out-of-memory
// happened on a worker after main started its exit sequence (#449).
extern volatile int __amlc_exit_status_override;
void __amlc_oom_arm_main(void * const jump);   // startup.c, right after its setjmp
int  __amlc_shutdown_begin(void);              // startup.c, before the exit hooks; 1 = failed run
void __amlc_stop_point_slow(void);
#define AMLC_STOP_POINT() do { if (__amlc_shutdown_requested) __amlc_stop_point_slow(); } while (0)
bool __amlc_should_stop(void);                 // the calling isolate has been told to stop
bool __amlc_join_give_up(void);                // a stop point for join loops; true = stop waiting
void __amlc_worker_run(aisolate * const iso, void (* const body)(aisolate * const));
// #1484: the worker's Thread finalizers, run with their own jump target.
// A stop request never cuts a finalizer short (in_finalizer_phase makes
// every stop point inert); an out of memory inside a finalizer jumps here,
// ends the worker, and reaches main through the normal out-of-memory
// shutdown — __amlc_oom_fatal_at posts the shutdown request before it
// jumps, so main's hooks run and the exit status fails. Without the
// out-of-memory shutdown support this runs the body directly, as before.
void __amlc_worker_run_finalizers(aisolate * const iso, void (* const body)(aisolate * const));
void __amlc_oom_fatal(void * const site_class, unsigned int const line_kind, const char * const text);
void __amlc_fail_allocations_after(int const count, bool const sticky); // test hook (Arc.failAllocationsAfter)
bool __amlc_join_wait_done(aisolate * const target); // join: true once target is done, false when giving up

// Defined when the core has __amlc_exit_stop_workers (#1468): main
// returning tells the other threads to stop (the out-of-memory shutdown
// mechanism) and waits a bounded time for them, after the #runOnExit hooks
// and before the exit teardown guards. The compilers guard their emitted
// call with #ifdef AMLC_EXIT_STOP_WORKERS so a newer compiler still builds
// against an older core (the AMLC_EXIT_TEARDOWN_SKIP pattern); an older
// core then keeps its own exit behavior. Without the stop machinery
// (AMLC_NO_OOM_SHUTDOWN) the function is a no-op.
#define AMLC_EXIT_STOP_WORKERS 1
void __amlc_exit_stop_workers(void);           // startup.c, after the exit hooks

// Defined when the core has __amlc_exit_end (#1469). The compilers guard
// their emitted call with #ifdef AMLC_EXIT_END so a newer compiler still
// builds against an older core (the AMLC_EXIT_TEARDOWN_SKIP pattern); an
// older core then keeps its own exit behavior.
#define AMLC_EXIT_END 1
// startup.c's last step, in place of its exit(): the ordinary exit() when
// no worker thread is left, otherwise a flush of the standard streams that
// does not wait for a lock a blocked worker holds, then _exit (#1469).
void __amlc_exit_end(int exit_code);

// Isolate lifecycle.
void __amlc_isolate_boot_main(void);              // first thing in main(), before any allocation
void __amlc_isolate_statics_ready(void);          // after every __register_class: sizes the main isolate's statics
void __amlc_isolate_run_static_inits(void);       // runs the static-init table in the calling isolate
aisolate * __amlc_isolate_create(void);           // new isolate (statics + mailbox), handle_count = 1, parent = caller
void __amlc_isolate_retain(aisolate * const iso);
void __amlc_isolate_release(aisolate * const iso); // frees once no handles remain and the isolate is done
void __amlc_isolate_enter(aisolate * const iso);   // binds iso to the calling OS thread
void __amlc_isolate_teardown(aisolate * const iso); // statics deref + heap release + mailbox close; call from iso's own thread
// Amiga family only: the worker task's very last call, right before its
// entry returns to dos.library. Drops the task's own handle and sets `done`
// under a Forbid() that the task's removal ends (#459). Elsewhere teardown
// sets `done`, and the thread drops its handle with __amlc_isolate_release.
void __amlc_isolate_task_exit(aisolate * const iso);
// After the statics are dereferenced: mark/sweep, TRACKOBJECTS leak report,
// then frees every object left whatever its code count (#447). Worker
// teardown and main's generated shutdown call it.
void __amlc_release_heap(void);
// True while the calling thread's heap is being released at its end (main's
// exit, a worker's end): __amlc_release_heap from its mark and sweep onwards.
// Then the unreachable objects are released in no fixed order, so a release
// hook must not run code that walks other objects -- they may be released
// already. AMLC_HEAP_ENDING lets a library test for it and still build
// against an older core (#1034).
#define AMLC_HEAP_ENDING 1
bool __amlc_heap_ending(void);

// Messaging. A send deep-copies `payload` (Object graph → fresh objects) and
// posts it; the receiver gets an owned reference into its own heap. Objects
// of native classes without a copy hook are not sendable: send fails with
// an exception in *result and returns false.
bool __amlc_send(aisolate * const target, aobject * const payload, function_result * const result);
aobject * __amlc_receive(bool const wait);        // NULL when empty and !wait
// Thread.receive/tryReceive (#467): as __amlc_receive, but a worker's failure
// notice is taken and its payload (an owned ThreadFailedException) is put in
// result->exception, returning NULL.
aobject * __amlc_receive_checked(bool const wait, function_result * const result);
// A worker whose run() ended with `exception`: whether to tell its parent.
// False for the main thread, an out-of-memory exception and during an
// out-of-memory shutdown (nothing may allocate there).
bool __amlc_failure_notice_wanted(aisolate * const iso, aobject * const exception);
// Deep-copies `notice` into the parent's mailbox as a failure notice. False
// (with the copy's exception in *result) when it could not be copied; a
// parent that has already finished drops it quietly (true).
bool __amlc_post_failure_notice(aisolate * const iso, aobject * const notice, function_result * const result);
amessage * __amlc_message_create(aobject * const payload, function_result * const result); // copy without posting
aobject * __amlc_message_open(amessage * const msg);   // splice into the calling isolate; frees msg; owned payload
void __amlc_message_discard(amessage * const msg);
// For native copy hooks: copy a child of the object being copied. Returns the
// copy with ONE owned reference (release it after storing it with
// property-reference semantics); NULL for NULL or when the child is not
// sendable (the whole copy then fails).
aobject * __amlc_copy_child(void * const copy_ctx, aobject * const src);

// Compatibility: cross-thread wrappers no longer exist, so unwrapping is the
// identity. Still spelled at a few native call sites; remove as they are touched.
#define __unwrap(__obj) (__obj)
#define __wrap_if_foreign(__raw) (__raw)
// functions
void __register_class(class_static * const __class_static);
void __dereference_static_properties();
void __dereference_static_properties_for_class(class_static * const __class_static);

static inline void __decrease_reference_count(aobject * const __obj);
static inline void __increase_reference_count(aobject * const __obj);
static inline void __set_property(aobject * const __obj, int const __index, nullable_value __prop_value);
static inline void __set_static_property(class_static * const __class_static, int const __index, nullable_value __prop_value);
static inline void __decrease_reference_count_nullable_value(nullable_value __value);
static inline void __increase_reference_count_nullable_value(nullable_value __value);
void __decrease_property_reference_count(aobject * const __obj);
static inline void __increase_property_reference_count(aobject * const __obj);
static inline void __decrease_property_reference_count_nullable_value(nullable_value __value);
static inline void __increase_property_reference_count_nullable_value(nullable_value __value);
// #1448: the death entry every release path funnels into. A non-plain
// death (release hook or object-typed slot) during a cascade stacks on the
// isolate's work list instead of recursing; the outermost death drains the
// list in a loop, so a graph of any depth releases in bounded C stack.
// Plain deaths never stack and pay nothing for the machinery.
void __deallocate_object(aobject * const __obj);

// ── Slot watch (temporary debug aid) ──────────────────────────────────
// Arm a 12-byte watch on one property slot's raw bytes, then report the
// first time those bytes change without the watch being re-armed. Exists
// because primitive property writes are emitted as raw inline struct
// stores (see __get_property_nv's rationale) -- there is no hook on the
// write itself, so the only way to catch a stray one is to notice the
// damage from a path that runs constantly and allocates nothing.
// Armed from Am.Lang.ObjectHelper.watchProperty.
extern void * __amlc_watch_addr;
extern int __amlc_watch_armed;
void __amlc_watch_arm(void * addr);
void __amlc_watch_check(const char * where, const char * cls, void * site);

// The probe sites (allocator, deallocator, __set_property) are compiled out
// unless -DAMLC_WATCH: they sit on hot paths, and an always-on watch costs a
// call plus two loads per object allocation and per object-typed property
// write. Arming still works in an AMLC_WATCH build via
// Am.Lang.ObjectHelper.watchProperty.
#ifdef AMLC_WATCH
#define __amlc_watch_probe(where, cls, site) __amlc_watch_check((where), (cls), (site))
#else
#define __amlc_watch_probe(where, cls, site) ((void) 0)
#endif
void __detach_object(aobject * const __obj);

static inline aobject * __interface_implementation_object(aobject *value) {
    if (value == NULL || value->class_ptr->statics->type != interface) return value;
    return value->object_properties.iface_reference.implementation_object;
}

aobject * __allocate_iface_object(aclass * const __class, aobject * const implementation_object);
__anonymous_function * __get_iface_functions(aclass *iface, aobject *object);
void __missing_iface_dispatch(aclass *iface);
// Returns NULL when the concrete object has no table for the interface.
aobject * __try_allocate_iface_object(aclass *iface, aobject *object);
//aobject * __allocate_object(aclass * const __class);
// #448: the allocation entry points come in two forms. The plain one keeps
// the class-only out-of-memory message (natives, and generated sites that
// carry no line); the _site twin takes the generated site's class and
// packed line (line * 8 + kind) and the failure message names them too.
// Both are always-inline wrappers over one implementation in core.c, so
// every call site compiles to a direct call — the wrappers add no cost to
// the allocation path, not even at -O0. The jump on failure still happens
// inside the allocator, so generated sites without a NULL check stay safe.
// Defined when the core has them: AMLC_OOM_SITE.
#define AMLC_OOM_SITE 1
#ifndef __AMLC_ALWAYS_INLINE
#if defined(__GNUC__) || defined(__clang__)
#define __AMLC_ALWAYS_INLINE static inline __attribute__((always_inline))
#else
#define __AMLC_ALWAYS_INLINE static inline
#endif
#endif
aobject * __allocate_object_with_extra_size_impl(aclass * __class, size_t extra_size, void * site_class, unsigned int line_kind);
__AMLC_ALWAYS_INLINE aobject * __allocate_object_with_extra_size(aclass * const __class, size_t extra_size) {
    return __allocate_object_with_extra_size_impl(__class, extra_size, NULL, 0);
}
__AMLC_ALWAYS_INLINE aobject * __allocate_object_with_extra_size_site(aclass * const __class, size_t extra_size, void * const site_class, unsigned int const line_kind) {
    return __allocate_object_with_extra_size_impl(__class, extra_size, site_class, line_kind);
}
//void * __allocate_object_data(aobject * const __obj, int __size);
// function_result const __return_int(int const value);
// function_result const __return_long(long long const value);
// function_result const __return_object(aobject * const value);
// function_result const __default_return();
void __throw_exception(function_result *result, aobject * const exception, aobject * const stack_trace_item_text);
void __pass_exception(function_result *result, aobject * const exception, aobject * const stack_trace_item_text);
// Packed site-info variants: generated code passes the site as
// (aclass*, line*8+kind) instead of a pooled/literal pre-formatted string;
// the Exception stores the pair (addStackTraceSite) and formats it lazily
// when the trace is read (Debug.formatExceptionSite). kind: 0 pass,
// 1 throw, 2 throw at a suspend-child return, 3 throw at a resumed
// continuation, 4 allocation failed (OOM guard sites).
void __throw_exception_site(function_result *result, aobject * const exception, void * const site_class, unsigned int line_kind);
void __pass_exception_site(function_result *result, aobject * const exception, void * const site_class, unsigned int line_kind);
// Packed twins of __throw_simple_exception / __throw_out_of_memory_exception:
// the MESSAGE stays a C literal (it carries per-site variable names); only
// the stack-trace site is packed.
void __throw_simple_exception_site(const char * const message, void * const site_class, unsigned int line_kind, function_result * const result);
// Fixed-message hot checks (array subscripts, array sizing): the message
// literal lives ONCE here instead of in every translation unit that
// bounds-checks an array.
void __throw_index_bounds_site(function_result * const result, void * const site_class, unsigned int line_kind);
void __throw_negative_size_site(function_result * const result, void * const site_class, unsigned int line_kind);
// Checked integer division (#427): throws Am.Lang.ArithmeticException with the
// given literal message ("Division by zero", "Division overflow").
void __throw_arithmetic_site(const char * const message, void * const site_class, unsigned int line_kind, function_result * const result);
void __throw_arithmetic(const char * const message, const char * const stack_trace_item_text, function_result * const result);
void __throw_out_of_memory_exception_site(function_result * const result, void * const site_class, unsigned int line_kind);
void __throw_simple_exception(const char * const message, const char * const stack_trace_item_text, function_result * const result);
// Like __throw_simple_exception, but COPIES `message` into the exception
// (the plain variant wraps the pointer as a string constant and must only
// be given literals). Use this for messages built at runtime — e.g. an
// error text that embeds the filename that failed to open.
void __throw_simple_exception_copy(const char * const message, const char * const stack_trace_item_text, function_result * const result);
// Preallocated OutOfMemoryException singleton — throw when `calloc` returns
// NULL in generated `new` codegen. Startup reserves the object, message buffer
// and empty trace lists. Emergency sites append to the bounded message and
// stderr without allocating; the first failure releases a 64 KiB report reserve.
// Never call before startup has initialised the singleton; the check-null
// fallback aborts the process.
void __throw_out_of_memory_exception(function_result * const result, const char * const stack_trace_item_text);
void __init_oom_singleton(void);
//void __deallocate_function_result(function_result const result);
typedef function_result (*__release_T)(aobject * const);
typedef function_result (*__mark_children_T)(aobject * const);
static inline void __set_primitive_nullable(nullable_value * nullable_value, bool is_primitive_nullable);
static inline bool __is_primitive_nullable(const nullable_value nullable_value);
static inline void __set_primitive_null(nullable_value * nullable_value, bool is_primitive_null);
static inline bool __is_primitive_null(const nullable_value nullable_value);
static inline bool __is_primitive(const nullable_value nullable_value);
static inline bool __any_has_flags(const nullable_value *nv, unsigned short flags);
static inline bool __any_is_enum(const nullable_value a, unsigned short tag);
static inline ctype __value_flags_to_ctype(unsigned char flags);
bool __any_equals(const nullable_value a, const nullable_value b);
bool __any_null(const nullable_value a);
//bool __object_equals(aobject * const a, aobject * const b);
aobject * __create_string_constant(char const * const str, aclass * const string_class);
aobject * __create_sized_string_constant(char const * const str, size_t len, aclass * const string_class);
aobject * __create_string(char const * const str, aclass * const string_class);
aobject * __create_array_impl(unsigned int size, unsigned char item_size, aclass * array_class, ctype ctype, void * site_class, unsigned int line_kind);
__AMLC_ALWAYS_INLINE aobject * __create_array(unsigned int const size, unsigned char const item_size, aclass * const array_class, ctype const ctype) {
    return __create_array_impl(size, item_size, array_class, ctype, NULL, 0);
}
__AMLC_ALWAYS_INLINE aobject * __create_array_site(unsigned int const size, unsigned char const item_size, aclass * const array_class, ctype const ctype, void * const site_class, unsigned int const line_kind) {
    return __create_array_impl(size, item_size, array_class, ctype, site_class, line_kind);
}
aobject * __create_string_bytes(const char *str, size_t len, aclass *string_class);
aobject * __create_exception(aobject * const message);
void clear_allocated_objects();
void print_allocated_objects();
bool is_descendant_of(aclass const * const cls, aclass const * const base);
bool implements_interface(aclass const * const iface, aclass const * const cls);
unsigned int __string_hash(const char * const str);
// Decodes the UTF-8 sequence starting at byte `i`, writing the code point to
// *out_cp (U+FFFD for anything malformed) and returning how many bytes it
// consumed -- always at least 1, so a caller's walk cannot stall. This is the
// ONE decoder: the unit count, String.getChars() and the indexed operations all
// go through it, so they cannot drift apart.
unsigned int __utf8_decode(const char * const s, unsigned int const len, unsigned int const i, unsigned int * const out_cp);
// Number of UTF-16 code units `len` bytes of UTF-8 decode to. Astral characters
// count as 2 (a surrogate pair), matching what getChars() produces.
unsigned int __utf8_utf16_length(const char * const s, unsigned int const len);
// Hash and UTF-16 unit count in ONE pass over the string. The hash is bit-for-bit
// what __string_hash returns -- construction already walked every byte, so the
// unit count rides along for free rather than costing a second pass.
unsigned int __string_hash_and_units(const char * const str, unsigned int const byte_len, unsigned int * const out_units);
// The same two values for a concatenation, from the operands' own hash and unit
// count: only the right operand's bytes are walked (#466). `joined` holds
// left's bytes then right's, NUL-terminated, `total` bytes long.
unsigned int __string_hash_and_units_joined(string_holder * const left, string_holder * const right,
        const char * const joined, unsigned int const total, unsigned int * const out_units);
// Returns the holder's UTF-16 view, building it on first use. NULL when the
// string is pure ASCII (the caller should index string_value directly) or when
// the allocation failed -- callers must handle NULL by falling back to a scan
// rather than failing, so a low-memory machine gets slow, not broken.
unsigned short * __string_wide(string_holder * const holder);
// Frees a holder's UTF-16 view. Safe on a holder that never built one.
void __string_wide_free(string_holder * const holder);
// Byte offset of UTF-16 unit `unit_index`. Sets *out_split when the index lands
// on the low half of a surrogate pair -- i.e. inside a character, which UTF-8
// cannot represent as a boundary. O(1) for ASCII, a walk otherwise.
unsigned int __string_unit_to_byte(string_holder * const holder, unsigned int const unit_index, int * const out_split);
// UTF-16 unit index of byte offset `byte_offset`. The inverse of the above,
// used to report indexOf results in the same units the caller indexes in.
unsigned int __string_byte_to_unit(string_holder * const holder, unsigned int const byte_offset);
void deallocate_annotations(class_static * const __class_static);
// Each is a pointer plus a constant, and every array access makes two or
// three of these calls: defined here so the C compiler puts them in line (#1512).
static inline array_holder * get_array_holder(aobject * const array_obj) { return (array_holder *) ((char *) array_obj + sizeof(aobject)); }
static inline char * get_array_data(array_holder * holder) { return (char *) ((char *) holder + sizeof(array_holder)); }

// Mark & Sweep (GC)
void __mark_root_objects();
void __mark_object(aobject * const obj);
void __sweep_unmarked_objects();
sweep_result __sweep_object(aobject * const obj);
sweep_result __detach_object_from_sweep(aobject * const __obj);
void __deallocate_detached_object(aobject * const __obj);
static inline void __mark_nullable_value(nullable_value __value);
void __mark_static_properties(class_static * const __class_static);
void __clear_marks();
aclass * const get_class_from_any(nullable_value const value);
aobject * __concatenate_strings(int count, ...);

#ifdef DEBUG
void __print_memory_header(aobject * const obj, const char * prefix);
#endif

// aliases for generated code
#include <Am/Lang/Object.h>
#include <Am/Lang/ClassRef.h>
#include <Am/Lang/PropertyInfo.h>
#include <Am/Lang/Exception.h>
#include <Am/Lang/OutOfMemoryException.h>
#include <Am/Lang/ArithmeticException.h>
// typedef Am_Lang_Object_equals_0_T __object_equals_alias;
#define __object_equals_alias Am_Lang_Object_f_equals_0_T
#define __object_equals_index Am_Lang_Object_f_equals_0_index
#define  __class_ref_class_alias Am_Lang_ClassRef
#define __string_class_alias Am_Lang_String
#define __exception_class_alias Am_Lang_Exception
#define __out_of_memory_exception_class_alias Am_Lang_OutOfMemoryException
#define __out_of_memory_exception_constructor_alias Am_Lang_OutOfMemoryException_f_OutOfMemoryException_0
#define __out_of_memory_exception_init_instance_function_alias Am_Lang_OutOfMemoryException___init_instance
#define __arithmetic_exception_class_alias Am_Lang_ArithmeticException
#define __arithmetic_exception_constructor_alias Am_Lang_ArithmeticException_f_ArithmeticException_0
#define __arithmetic_exception_init_instance_function_alias Am_Lang_ArithmeticException___init_instance
#define __add_stack_trace_item_function_alias Am_Lang_Exception_f_addStackTraceItem_0
#define __add_stack_trace_site_function_alias Am_Lang_Exception_f_addStackTraceSite_0
#define __exception_constructor_alias Am_Lang_Exception_f_Exception_0
#define __exception_init_instance_function_alias Am_Lang_Exception___init_instance
#define __property_info_class_alias Am_Lang_PropertyInfo
#define __property_info_constructor_alias Am_Lang_PropertyInfo_f_PropertyInfo_0
#define __char_class_alias Am_Lang_Char
