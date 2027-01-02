#include <libc/core.h>
#include <string.h>
#include <stdarg.h>

// ---------------------------------------------------------------------------
// Isolate platform layer: the global lock, the current-isolate binding and
// the mailbox signalling primitive. Two backends:
//   * Amiga family (AmigaOS m68k, MorphOS): Forbid/Permit for the lock,
//     tc_UserData for the binding, an Exec signal per isolate to wake a
//     mailbox reader. Exec's own primitives, no pthreads.
//   * everything else (linux, macOS, AROS hosted): a pthread mutex, TLS
//     (a pthread key on AROS, whose pthreads own tc_UserData), and a
//     mutex+condvar per mailbox.
// The object hot paths never come here — only Thread.send/receive/start
// and isolate handle counting do.
// ---------------------------------------------------------------------------
#if defined(__AROS__)
    #include <pthread.h>
#elif defined(__MORPHOS__) || defined(__AMIGA__) || defined(AMIGA) || defined(PLATFORM_AMIGAOS)
    #define AMLC_AMIGA_FAMILY 1
    #include <exec/types.h>
    #include <exec/execbase.h>
    #include <exec/tasks.h>
    #include <exec/semaphores.h>
    #include <proto/exec.h>
    #include <proto/dos.h>
#else
    #include <pthread.h>
#endif
#include <time.h>
#include <Am/Lang/Exception.h>
#include <Am/Lang/Object.h>
#include <Am/Lang/PropertyInfo.h>
#include <Am/Lang/ClassRef.h>

#include <Am/Lang/Byte.h>
#include <Am/Lang/Bool.h>
#include <Am/Lang/Int.h>
#include <Am/Lang/Long.h>
#include <Am/Lang/Short.h>
#include <Am/Lang/UByte.h>
#include <Am/Lang/UInt.h>
#include <Am/Lang/ULong.h>
#include <Am/Lang/UShort.h>
#ifdef FEATURE_FLOATING_POINT
#include <Am/Lang/Float.h>
#include <Am/Lang/Double.h>
#endif

#include <libc/core_inline_functions.h>


// Always-defined so callers compiled with DEBUG can link even when
// core.c itself was compiled without DEBUG. Body only does anything
// when DEBUG/TRACKOBJECTS is on (object_id only exists then).
void __print_memory_header(aobject * const obj, const char * prefix) {
#if defined(DEBUG) || defined(TRACKOBJECTS)
    if (obj != NULL && obj->object_properties.class_object_properties.object_id == 946) {
        unsigned char *p = (unsigned char *)obj - 16;
        printf("%s - Memory header bytes: ", prefix);
        for (int i = 0; i < 16; i++) {
            printf("%02x ", p[i]);
        }
        printf("\n");
    }
#else
    (void)obj; (void)prefix;
#endif
}

bool __conditional_logging_on = false;

// Live-object count of the CALLING isolate (each isolate keeps its own).
#define __allocation_count (__amlc_isolate()->allocation_count)
#define MAX_ALLOCATIONS 1024 * 50
#if defined(DEBUG) || defined(TRACKOBJECTS)
int __last_object_id = 0;
aobject * allocations[MAX_ALLOCATIONS];
int allocation_index = 0;
#endif

class_static *__first_class_static = NULL;
unsigned int __amlc_static_slot_count = 0;
__amlc_static_init_fn * __amlc_static_init_table = NULL;
unsigned int __amlc_static_init_count = 0;

// Defined under TRACKOBJECTS too (not just DEBUG): print_allocated_objects()
// is compiled for both and calls this, so a TRACKOBJECTS-only build (e.g. the
// `instances(Class)` test intrinsic) would otherwise fail to link.
#if defined(DEBUG) || defined(TRACKOBJECTS)
void __debug_print_string_if_string(aobject * const obj, const char * prefix) {
    if (obj != NULL && obj->class_ptr != NULL && strcmp(obj->class_ptr->name, "Am.Lang.String") == 0) {
        string_holder * holder = (string_holder *) obj->object_properties.class_object_properties.object_data.value.custom_value;
        if (holder != NULL && holder->string_value != NULL) {
            printf("%s: String content: \"%s\" (len=%u, hash=%u, const=%s, addr=%p)\n", 
                   prefix, holder->string_value, holder->length, holder->hash, 
                   holder->is_string_constant ? "true" : "false", obj);
        } else {
            printf("%s: String object with NULL holder or string_value (addr=%p)\n", prefix, obj);
        }
    }
}
#endif 


// Adds delta to the code count of every implementation a listed interface
// wrapper holds.
static void __amlc_adjust_iface_counts(aisolate * const iso, int const delta) {
    for (aobject * o = iso->first_object; o != NULL; o = o->next) {
        if (o->immortal || o->class_ptr->statics->type != interface) continue;
        aobject * const impl = o->object_properties.iface_reference.implementation_object;
        if (impl != NULL && !impl->immortal) impl->reference_count += delta;
    }
}

static void __amlc_mark_statics(void) {
    class_static *current = __first_class_static;
    while(current != NULL) {
        if (current->type == class) {
            __mark_static_properties(current);
        }
        current = current->next;
    }
}

void __mark_root_objects() {
    // Roots are the calling isolate's static properties and every object
    // code still holds (reference_count > 0), with what they reach: the
    // sweep may only take what nothing but other garbage holds. Before #447
    // the code-held objects were not on the list, so what they held by
    // property was swept from under them.
    // An interface wrapper's reference to its implementation is a code
    // count but an edge of the heap graph (garbage cycles run through
    // them, e.g. TaskRunner -> Thread -> Runnable wrapper -> TaskRunner):
    // left out while deciding what code holds.
    aisolate * const iso = __amlc_isolate();
    __amlc_mark_statics();
    __amlc_adjust_iface_counts(iso, -1);
    for (aobject * o = iso->first_object; o != NULL; o = o->next) {
        if (o->reference_count > 0 && !o->marked) __mark_object(o);
    }
    __amlc_adjust_iface_counts(iso, 1);
}

// What a marked object holds: its interface implementation (a wrapper's
// code reference), what its native mark_children reaches (array elements),
// its object properties. Children go through __mark_object, which only
// queues them while a mark is running.
static void __amlc_mark_children_of(aobject * const obj) {
    if (obj->class_ptr->statics->type == interface) {
        __mark_object(obj->object_properties.iface_reference.implementation_object);
        return;
    }
    if (obj->class_ptr->mark_children != NULL) {
        ((__mark_children_T) obj->class_ptr->mark_children)(obj);
    }
    if (obj->class_ptr->object_property_count > 0) {
        for(int i = 0; i < obj->class_ptr->properties_count; i++) {
            property * const __prop = &obj->object_properties.class_object_properties.properties[i];
            if (!__is_primitive(__prop->nullable_value) && __prop->nullable_value.value.object_value != NULL) {
                __mark_object(__prop->nullable_value.value.object_value);
            }
        }
    }
}

// Marks obj and everything it reaches. Iterative, with a work stack on the
// isolate: since #447 marking starts from every object code holds, which can
// be the head of a long list, and a recursion that deep would overflow the C
// stack (an AmigaOS task has a few KB to spare). If the stack can't grow
// (out of memory) the child is traversed recursively instead.
void __mark_object(aobject * const obj) {
    if (obj == NULL) {
        return;
    }
    #ifdef DEBUG
    #ifdef CONDLOG
    if (__conditional_logging_on) {
    #endif
    printf("Mark object of type %s...%p, refs, ref: %d, prop ref: %d\n", obj->class_ptr->name, obj, obj->reference_count, obj->property_reference_count);
    #ifdef CONDLOG
    }
    #endif
    #endif
    // Marked already (a cycle), or process-global: immortal objects hold
    // only immortal children, and other isolates read them concurrently.
    if (obj->marked || obj->immortal) {
        return;
    }
    obj->marked = true;
    aisolate * const iso = __amlc_isolate();
    if (iso->marking) {
        if (iso->mark_count == iso->mark_capacity) {
            unsigned int const ncap = iso->mark_capacity == 0 ? 256 : iso->mark_capacity * 2;
            aobject ** const nstack = (aobject **) realloc(iso->mark_stack, sizeof(aobject *) * ncap);
            if (nstack == NULL) {
                __amlc_mark_children_of(obj);
                return;
            }
            iso->mark_stack = nstack;
            iso->mark_capacity = ncap;
        }
        iso->mark_stack[iso->mark_count++] = obj;
        return;
    }
    iso->marking = true;
    __amlc_mark_children_of(obj);
    while (iso->mark_count > 0) {
        __amlc_mark_children_of(iso->mark_stack[--iso->mark_count]);
    }
    iso->marking = false;   // the stack is kept for the next root; __clear_marks frees it
}

void __sweep_unmarked_objects() {
    #ifdef DEBUG
    #ifdef CONDLOG 
    if (__conditional_logging_on) {
    #endif

    printf("Allocated objects before sweep %d\n", __allocation_count);
    #ifdef CONDLOG 
    }
    #endif
    #endif

    int old_count = 1;
    int new_count = 0;
    aobject * current = NULL;

    while(old_count != new_count) {
        old_count = new_count;
        new_count = 0;
        current = __amlc_isolate()->first_object;
        while(current != NULL) {
            sweep_result result = __sweep_object(current);
            if (result.is_swept) {
                new_count++;
            }
            current = result.next;
        }
    }

    aisolate * const __iso = __amlc_isolate();
    current = __iso->first_detached_object;
    while(current != NULL) {
        aobject *next = current->next;
        __deallocate_detached_object(current);
        current = next;
    }
    __iso->first_detached_object = NULL;

    __clear_marks();
}

void __clear_marks() {
    #ifdef DEBUG
    #ifdef CONDLOG 
    if (__conditional_logging_on) {
    #endif
    printf("clear marks\n");
    #ifdef CONDLOG 
}
    #endif
    #endif

    aisolate * const iso = __amlc_isolate();
    aobject * current = iso->first_object;
    while(current != NULL) {
        if (current->marked) {
            current->marked = false;
        }   
        current = current->next;
    }
    free(iso->mark_stack);
    iso->mark_stack = NULL;
    iso->mark_count = 0;
    iso->mark_capacity = 0;
    #ifdef DEBUG
    #ifdef CONDLOG 
    if (__conditional_logging_on) {
    #endif
    printf("clear marks DONE\n");
    #ifdef CONDLOG 
    }
    #endif
    #endif
}

sweep_result __sweep_object(aobject * const obj) {
    if (obj != NULL) {
        if (obj->marked) {
//            obj->marked = false;
//            printf("Don't sweep marked object %s, m: %d, rc: %d\n", obj->class_ptr->name, obj->marked, obj->reference_count);
        } else {
            // release_queued: stacked on the #1448 work list by a cascade
            // in progress — a GC inside a release hook must not free one
            // out from under that list; the drain frees it.
            if (obj->reference_count == 0 && !obj->pending_deallocation && !obj->release_queued) {
                #ifdef DEBUG
                #ifdef CONDLOG 
                if (__conditional_logging_on) {
                #endif
                printf("Sweep object %s, m: %d, ref: %d, propref: %d\n", obj->class_ptr->name, obj->marked, obj->reference_count, obj->property_reference_count);
                #ifdef CONDLOG 
                }
                #endif
                #endif

                return __detach_object_from_sweep(obj);
            } else {
                #ifdef DEBUG
                #ifdef CONDLOG 
                if (__conditional_logging_on) {
                #endif
                printf("Don't sweep referenced object %s, m: %d, rc: %d\n", obj->class_ptr->name, obj->marked, obj->reference_count);
                #ifdef CONDLOG 
                }
                #endif
                #endif
            }
        }
    }
    return (sweep_result) { .next = obj->next, .is_swept = false };
}

void __register_class(class_static * const __class_static) {
    #ifdef DEBUG
    #ifdef CONDLOG 
    if (__conditional_logging_on) {
    #endif
    printf("Register class %s, %p\n", __class_static->name, __class_static);
    #ifdef CONDLOG 
    }
    #endif
    #endif
    // Hand the class its range of static slots. Every isolate created from
    // here on sizes its statics array by the running total; the main
    // isolate is booted only after every class has registered.
    __class_static->slot_base = __amlc_static_slot_count;
    __amlc_static_slot_count += __class_static->static_properties_count;
    __class_static->next = __first_class_static;
    __first_class_static = __class_static;
}

// A generic interface exists at runtime only as its variant aclasses
// (`<Ns>.<Name>_ta_<args>` in `name` — both v1 and v2 name them that way).
static bool is_generic_variant(aclass const * const c) {
    return c->name != NULL && strstr(c->name, "_ta_") != NULL;
}

static iface_implementation *find_iface_implementation(aclass *iface, aclass *cls) {
    for (int i = 0; i < cls->iface_implementation_count; i++) {
        iface_implementation *impl = &cls->iface_implementations[i];
        if (impl->iface_class == iface) {
            return impl;
        }
    }

    // Shared generic bodies can wrap a different variant of the same
    // interface class. Use the concrete object's own dispatch table —
    // but ONLY when the requested interface is the base (erased) aclass.
    // When it is itself a variant (#1099), every variant shares the base's
    // statics, so a statics match would hand out the WRONG variant's table
    // (its methods take and return the wrong types: silent wrong values or
    // a crash on use). Exact match above is the only correct answer there.
    if (!is_generic_variant(iface)) {
        for (int i = 0; i < cls->iface_implementation_count; i++) {
            iface_implementation *impl = &cls->iface_implementations[i];
            if (impl->iface_class != NULL && impl->iface_class->statics == iface->statics) {
                return impl;
            }
        }
    }
    return NULL;
}

static aobject *allocate_iface_object(aclass *iface, aobject *object, iface_implementation *impl) {
    aobject *wrapper = __allocate_object(iface);
    if (wrapper == NULL) return NULL;
    __increase_reference_count(object);
    iface_reference reference = { .implementation_object = object, .iface_implementation = impl };
    memcpy(&wrapper->object_properties.iface_reference, &reference, sizeof(reference));
    return wrapper;
}

// A matching wrapper carries this table already. A raw object or wrapper
// for a different interface needs the table of its implementation class.
__anonymous_function * __get_iface_functions(aclass *iface, aobject *object) {
    if (object != NULL && object->class_ptr == iface) {
        const iface_implementation *impl = object->object_properties.iface_reference.iface_implementation;
        if (impl != NULL) return impl->functions;
    }
    aobject *raw = __interface_implementation_object(object);
    iface_implementation *impl = raw == NULL ? NULL : find_iface_implementation(iface, raw->class_ptr);
    return impl == NULL ? NULL : impl->functions;
}

void __missing_iface_dispatch(aclass *iface) {
    fprintf(stderr, "AmLang: missing interface dispatch table for %s\n", iface->name);
    abort();
}

aobject * __allocate_iface_object(aclass * const iface, aobject * const object) {
    aobject *raw = __interface_implementation_object(object);
    return allocate_iface_object(iface, raw, find_iface_implementation(iface, raw->class_ptr));
}

aobject * __try_allocate_iface_object(aclass *iface, aobject *object) {
    aobject *raw = __interface_implementation_object(object);
    iface_implementation *impl = find_iface_implementation(iface, raw->class_ptr);
    return impl == NULL ? NULL : allocate_iface_object(iface, raw, impl);
}

unsigned int __utf8_decode(const char * const s, unsigned int const len, unsigned int const i, unsigned int * const out_cp) {
    unsigned int b0, b1, b2, b3, cp;
    if (i >= len) { *out_cp = 0xfffd; return 1; }
    b0 = (unsigned char) s[i];
    if (b0 < 0x80) { *out_cp = b0; return 1; }
    // 0xc0/0xc1 are excluded: they can only encode an overlong form of an ASCII
    // character, which a decoder must reject rather than fold back to ASCII.
    if (b0 >= 0xc2 && b0 <= 0xdf && i + 1 < len) {
        b1 = (unsigned char) s[i + 1];
        if (b1 >= 0x80 && b1 <= 0xbf) {
            *out_cp = ((b0 & 0x1f) << 6) | (b1 & 0x3f);
            return 2;
        }
    } else if (b0 >= 0xe0 && b0 <= 0xef && i + 2 < len) {
        b1 = (unsigned char) s[i + 1];
        b2 = (unsigned char) s[i + 2];
        if (b1 >= 0x80 && b1 <= 0xbf && b2 >= 0x80 && b2 <= 0xbf) {
            cp = ((b0 & 0x0f) << 12) | ((b1 & 0x3f) << 6) | (b2 & 0x3f);
            // Reject overlongs and the surrogate block. Surrogates are not
            // valid UTF-8 however they were produced; accepting them would let
            // a decode/encode round trip manufacture text no other decoder agrees with.
            if (cp >= 0x800 && (cp < 0xd800 || cp > 0xdfff)) { *out_cp = cp; return 3; }
        }
    } else if (b0 >= 0xf0 && b0 <= 0xf4 && i + 3 < len) {
        b1 = (unsigned char) s[i + 1];
        b2 = (unsigned char) s[i + 2];
        b3 = (unsigned char) s[i + 3];
        if (b1 >= 0x80 && b1 <= 0xbf && b2 >= 0x80 && b2 <= 0xbf && b3 >= 0x80 && b3 <= 0xbf) {
            cp = ((b0 & 0x07) << 18) | ((b1 & 0x3f) << 12) | ((b2 & 0x3f) << 6) | (b3 & 0x3f);
            if (cp >= 0x10000 && cp <= 0x10ffff) { *out_cp = cp; return 4; }
        }
    }
    // Malformed: one replacement character, one byte consumed. Never zero, or
    // every caller's loop would spin.
    *out_cp = 0xfffd;
    return 1;
}

unsigned int __utf8_utf16_length(const char * const s, unsigned int const len) {
    unsigned int i = 0, units = 0, cp = 0;
    while (i < len) {
        // ASCII inline: one byte, one unit, no decoder call (#466 -- every
        // string built walks its bytes here, so this loop is on every concat).
        if ((unsigned char) s[i] < 0x80) {
            i++;
            units++;
            continue;
        }
        i += __utf8_decode(s, len, i, &cp);
        units += (cp >= 0x10000) ? 2 : 1;   // astral = surrogate pair
    }
    return units;
}

unsigned short * __string_wide(string_holder * const holder) {
    unsigned int i, o, cp, units;
    unsigned short * buf;
    if (holder == NULL) return NULL;
    // Pure ASCII needs no view: byte index == unit index, so the caller's
    // direct string_value read is already correct AND O(1).
    if (holder->char_length == holder->length) return NULL;
    if (holder->wide != NULL) return holder->wide;

    units = holder->char_length;
    if (units == 0) return NULL;
    buf = (unsigned short *) malloc((size_t) units * sizeof(unsigned short));
    // Deliberately NOT an OOM throw: charAt getting slow on a full machine is
    // far better than charAt failing. Callers fall back to a scan on NULL.
    if (buf == NULL) return NULL;

    i = 0; o = 0; cp = 0;
    while (i < holder->length && o < units) {
        i += __utf8_decode(holder->string_value, holder->length, i, &cp);
        if (cp < 0x10000) {
            buf[o++] = (unsigned short) cp;
        } else {
            unsigned int v = cp - 0x10000;
            buf[o++] = (unsigned short) (0xd800 + (v >> 10));
            if (o < units) buf[o++] = (unsigned short) (0xdc00 + (v & 0x3ff));
        }
    }

    // Publish last. Strings are immutable and shared, so two threads can both
    // find NULL here and both build an identical view; whoever stores second
    // wins and the loser's buffer leaks. A plain aligned pointer store is
    // atomic on every target we build for, so a reader never sees a torn or
    // half-filled pointer -- and taking the shared ARC lock on every charAt
    // would cost far more than the rare leak. Under AM_SINGLE_THREADED the
    // race cannot arise at all.
    holder->wide = buf;
    return buf;
}

// The checkpoint table for a non-ASCII string (see string_holder.unit_marks):
// 2 * (char_length / __STRING_MARK_STEP + 1) entries. NULL when out of memory;
// callers then scan from the start as before.
static unsigned int * __string_marks(string_holder * const holder) {
    unsigned int count, k, i = 0, o = 0, cp = 0, target;
    unsigned int * marks;
    if (holder->unit_marks != NULL) return holder->unit_marks;
    count = holder->char_length / __STRING_MARK_STEP + 1;
    marks = (unsigned int *) malloc((size_t) count * 2 * sizeof(unsigned int));
    if (marks == NULL) return NULL;
    for (k = 0; k < count; k++) {
        target = k * __STRING_MARK_STEP;
        while (i < holder->length && o < target) {
            i += __utf8_decode(holder->string_value, holder->length, i, &cp);
            o += (cp >= 0x10000) ? 2 : 1;
        }
        marks[2 * k] = o;       // may be target + 1 when an astral pair straddles it
        marks[2 * k + 1] = i;
    }
    // Publish last; same reasoning as `wide` in __string_wide.
    holder->unit_marks = marks;
    return marks;
}

unsigned int __string_unit_to_byte(string_holder * const holder, unsigned int const unit_index, int * const out_split) {
    unsigned int i = 0, o = 0, cp = 0, step;
    if (out_split != NULL) *out_split = 0;
    if (holder == NULL) return 0;
    // ASCII: one byte per unit, so the two index spaces are the same number.
    if (holder->char_length == holder->length) {
        return (unit_index < holder->length) ? unit_index : holder->length;
    }
    {
        // Start from the nearest checkpoint at or before unit_index, so a lookup
        // decodes at most one step of characters instead of the whole prefix.
        unsigned int * marks = __string_marks(holder);
        if (marks != NULL) {
            unsigned int count = holder->char_length / __STRING_MARK_STEP + 1;
            unsigned int k = unit_index / __STRING_MARK_STEP;
            if (k >= count) k = count - 1;
            while (k > 0 && marks[2 * k] > unit_index) k--;
            o = marks[2 * k];
            i = marks[2 * k + 1];
            if (o > unit_index) { o = 0; i = 0; }
        }
    }
    while (i < holder->length && o < unit_index) {
        step = __utf8_decode(holder->string_value, holder->length, i, &cp);
        if (cp >= 0x10000) {
            // Astral: two units for one 4-byte character. Asking for the second
            // of them is asking for a boundary inside a character.
            if (o + 1 == unit_index) {
                if (out_split != NULL) *out_split = 1;
                return i;
            }
            o += 2;
        } else {
            o += 1;
        }
        i += step;
    }
    return i;
}

unsigned int __string_byte_to_unit(string_holder * const holder, unsigned int const byte_offset) {
    unsigned int i = 0, o = 0, cp = 0;
    if (holder == NULL) return 0;
    if (holder->char_length == holder->length) {
        return (byte_offset < holder->length) ? byte_offset : holder->char_length;
    }
    {
        // Binary search for the last checkpoint at or before byte_offset.
        unsigned int * marks = __string_marks(holder);
        if (marks != NULL) {
            unsigned int lo = 0, hi = holder->char_length / __STRING_MARK_STEP + 1;
            while (hi - lo > 1) {
                unsigned int mid = (lo + hi) / 2;
                if (marks[2 * mid + 1] <= byte_offset) lo = mid; else hi = mid;
            }
            o = marks[2 * lo];
            i = marks[2 * lo + 1];
        }
    }
    while (i < holder->length && i < byte_offset) {
        i += __utf8_decode(holder->string_value, holder->length, i, &cp);
        o += (cp >= 0x10000) ? 2 : 1;
    }
    return o;
}

void __string_wide_free(string_holder * const holder) {
    if (holder != NULL && holder->wide != NULL) {
        free(holder->wide);
        holder->wide = NULL;
    }
    if (holder != NULL && holder->unit_marks != NULL) {
        free(holder->unit_marks);
        holder->unit_marks = NULL;
    }
}

// The ONE string hash: FNV-1a over the bytes, then a final avalanche
// (murmur3's fmix32) so the LOW bits depend on every byte — HashMap/HashSet
// index buckets by masking the hash. The previous additive
// `hash += c << (5*i mod 32)` left paths differing in a digit or two in the
// same handful of buckets (10 of 32768 used for 20k paths, 2000-long chains).
// Both entry points below must stay bit-for-bit identical: the hash is
// compared directly in String.equals and keys every HashMap in the runtime.
// Over the whole length, NUL bytes included: a hash that stopped at the first
// NUL gave every key that starts with one the same bucket (#1405).
#ifdef FEATURE_RANDOM_STRING_HASH
// A table of the process's own, so that nobody outside it can work out keys
// that share a bucket. A random start value alone is not enough: in FNV-1a a
// byte changes only the low 8 bits before the multiplication, so whether two
// keys collide depends on 8 bits of the start value. Filled for the first
// string, which the main thread makes before any other thread exists.
static unsigned int __amlc_hash_table[256];
static bool __amlc_hash_table_ready = false;

static void __amlc_hash_fill_table(void) {
#ifndef AMLC_AMIGA_FAMILY
    FILE * const random = fopen("/dev/urandom", "rb");
    if (random != NULL) {
        __amlc_hash_table_ready = fread(__amlc_hash_table, sizeof __amlc_hash_table, 1, random) == 1;
        fclose(random);
    }
#endif
    if (!__amlc_hash_table_ready) {
        // No random source (AmigaOS, MorphOS, AROS, Windows, the consoles): the
        // time and two addresses, which can be guessed with some effort.
        unsigned int seed = (unsigned int) time(NULL) * 2654435761u;
        seed ^= (unsigned int) clock() * 40503u;
        seed ^= (unsigned int) (size_t) &seed;
        void * const block = malloc(16);
        seed ^= (unsigned int) (size_t) block << 7;
        free(block);
        for (int i = 0; i < 256; i++) {
            seed += 2654435769u;
            unsigned int z = seed;
            z = (z ^ (z >> 16)) * 2246822507u;
            z = (z ^ (z >> 13)) * 3266489909u;
            __amlc_hash_table[i] = z ^ (z >> 16);
        }
        __amlc_hash_table_ready = true;
    }
}

static inline unsigned int __amlc_hash_start(void) {
    if (!__amlc_hash_table_ready) __amlc_hash_fill_table();
    return 2166136261u;
}
#define AMLC_HASH_START __amlc_hash_start()
static inline unsigned int __amlc_hash_step(unsigned int const state, unsigned char const byte) {
    unsigned int const mixed = (state ^ __amlc_hash_table[byte]) * 16777619u;
    return (mixed << 5) | (mixed >> 27);
}
#else
#define AMLC_HASH_START 2166136261u
static inline unsigned int __amlc_hash_step(unsigned int const state, unsigned char const byte) {
    return (state ^ (unsigned int) byte) * 16777619u;
}
#endif

static inline unsigned int __amlc_hash_bytes(const char * const str, size_t const len) {
    unsigned int hash = AMLC_HASH_START;
    const unsigned char *p = (const unsigned char *) str;
    const unsigned char * const end = p + len;
    while (p != end) {
        hash = __amlc_hash_step(hash, *p++);
    }
    hash ^= hash >> 16;
    hash *= 0x85ebca6bu;
    hash ^= hash >> 13;
    hash *= 0xc2b2ae35u;
    hash ^= hash >> 16;
    return hash;
}

static inline unsigned int __amlc_hash_fmix(unsigned int hash) {
    hash ^= hash >> 16;
    hash *= 0x85ebca6bu;
    hash ^= hash >> 13;
    hash *= 0xc2b2ae35u;
    hash ^= hash >> 16;
    return hash;
}

// The exact inverse of __amlc_hash_fmix (each step of fmix32 is a bijection:
// the multipliers are odd, so they have inverses mod 2^32, and x ^= x >> k is
// undone by applying it again with every multiple of k). It recovers the raw
// FNV-1a state behind a stored hash, so a concatenation can continue hashing
// from the left operand instead of re-walking its bytes.
static inline unsigned int __amlc_hash_unfmix(unsigned int hash) {
    hash ^= hash >> 16;
    hash *= 0x7ed1b41du;            // inverse of 0xc2b2ae35
    hash ^= (hash >> 13) ^ (hash >> 26);
    hash *= 0xa5cb9243u;            // inverse of 0x85ebca6b
    hash ^= hash >> 16;
    return hash;
}

// FNV-1a over `len` bytes, continuing from `state`. No avalanche:
// __amlc_hash_fmix finishes it.
static inline unsigned int __amlc_hash_continue(unsigned int state, const char * const p0, size_t const len) {
    const unsigned char *p = (const unsigned char *) p0;
    const unsigned char * const end = p + len;
    while (p != end) {
        state = __amlc_hash_step(state, *p++);
    }
    return state;
}

unsigned int __string_hash_and_units(const char * const str, unsigned int const byte_len, unsigned int * const out_units) {
    if (out_units != NULL) {
        *out_units = __utf8_utf16_length(str, byte_len);
    }
    return __amlc_hash_bytes(str, byte_len);
}

// Hash and unit count of left + right (byte buffers of the two operands,
// already copied to `joined`), reusing what each operand already knows. A
// String's hash and unit count are computed when it is built, so `s = s + x`
// in a loop used to re-walk all of `s` every round -- the hashing, not the
// copy, made such loops slow (#466). The result is bit-for-bit what
// __string_hash_and_units(joined, ...) returns:
//   * hash: un-avalanche left's hash back to its FNV state and continue over
//     `right`'s bytes.
//   * units: UTF-8 is self-synchronising, so the join decodes as left then
//     right unless right STARTS with a continuation byte (it could complete a
//     truncated sequence at left's end); only then is the join recounted.
unsigned int __string_hash_and_units_joined(string_holder * const left, string_holder * const right,
        const char * const joined, unsigned int const total, unsigned int * const out_units) {
    unsigned int hash;
    if (right->length == 0) {
        *out_units = left->char_length;
    } else if ((((unsigned char) right->string_value[0]) & 0xc0) != 0x80) {
        *out_units = left->char_length + right->char_length;
    } else {
        *out_units = __utf8_utf16_length(joined, total);
    }
    hash = __amlc_hash_fmix(__amlc_hash_continue(__amlc_hash_unfmix(left->hash), joined + left->length, right->length));
    return hash;
}

unsigned int __string_hash(const char * const str) {
    return __amlc_hash_bytes(str, strlen(str));
}

// ── Slot watch (temporary debug aid) ──────────────────────────────────
// See core.h. Snapshots 12 raw bytes at `__amlc_watch_addr` when armed and
// reports the first divergence, with the call site that was running. Costs
// one load + branch when disarmed, and allocates nothing, so it can be
// called from the allocator without shifting the heap layout it is trying
// to observe.
void * __amlc_watch_addr = NULL;
int __amlc_watch_armed = 0;
static unsigned char __amlc_watch_expect[12];
static int __amlc_watch_reported = 0;

void __amlc_watch_arm(void * addr) {
    int i = 0;
    __amlc_watch_addr = addr;
    if (addr == NULL) {
        __amlc_watch_armed = 0;
        return;
    }
    while (i < 12) {
        __amlc_watch_expect[i] = ((const unsigned char *) addr)[i];
        i = i + 1;
    }
    __amlc_watch_armed = 1;
    __amlc_watch_reported = 0;
    // Relocation anchor: AmigaOS hunks load at an arbitrary base, so the
    // site pointer in a report means nothing on its own. Printing a known
    // symbol's runtime address gives the slide to subtract before looking
    // the site up in the link map.
    printf("[watch] anchor __amlc_watch_check=%p\n", (void *) &__amlc_watch_check);
    printf("[watch] armed on %p bytes=", addr);
    i = 0;
    while (i < 12) {
        printf("%02x", (unsigned int) __amlc_watch_expect[i]);
        i = i + 1;
    }
    printf("\n");
    fflush(stdout);
}

void __amlc_watch_check(const char * where, const char * cls, void * site) {
    const unsigned char * now;
    int i = 0;
    int differs = 0;
    if (__amlc_watch_armed == 0 || __amlc_watch_addr == NULL) {
        return;
    }
    now = (const unsigned char *) __amlc_watch_addr;
    while (i < 12) {
        if (now[i] != __amlc_watch_expect[i]) {
            differs = 1;
            break;
        }
        i = i + 1;
    }
    if (differs == 0) {
        return;
    }
    if (__amlc_watch_reported == 0) {
        __amlc_watch_reported = 1;
        printf("[watch] *** CHANGED at %p during %s (class=%s, site=%p)\n",
            __amlc_watch_addr, where != NULL ? where : "?",
            cls != NULL ? cls : "?", site);
        printf("[watch]   was=");
        i = 0;
        while (i < 12) { printf("%02x", (unsigned int) __amlc_watch_expect[i]); i = i + 1; }
        printf("\n[watch]   now=");
        i = 0;
        while (i < 12) { printf("%02x", (unsigned int) now[i]); i = i + 1; }
        printf("\n");
        fflush(stdout);
    }
    // Re-sync so a single stray write is reported once rather than at every
    // later call site, while a SECOND stray write still gets caught.
    i = 0;
    while (i < 12) { __amlc_watch_expect[i] = now[i]; i = i + 1; }
    __amlc_watch_reported = 0;
}

static void __amlc_allocation_failed(aisolate * const iso, aclass * const cls, void * site_class, unsigned int line_kind);

// #448: the implementation both public entry points share (the wrappers are
// static inline in core.h, so every call site compiles to a direct call
// here — no extra call on the allocation path). The plain
// __allocate_object_with_extra_size passes no site; the _site twin passes
// the generated site's class and packed line so the out-of-memory message
// can name them. The jump on failure still happens in here, inside the
// allocator, so generated sites without a NULL check stay safe.
aobject * __allocate_object_with_extra_size_impl(aclass * const __class, size_t extra_size, void * const site_class, unsigned int const line_kind) {
    __amlc_watch_probe("allocate", __class != NULL ? __class->name : NULL, __builtin_return_address(0));
    // One thread-local lookup per allocation: on macOS __thread access is a
    // call (_tlv_get_addr), and this path is the hottest in the runtime.
    aisolate * const __iso = __amlc_isolate();
    // Test hook (Arc.failAllocationsAfter): pretend the allocation failed.
    if (__builtin_expect(__iso->fail_alloc_after >= 0, 0)) {
        if (__iso->fail_alloc_after == 0) {
            if (!__iso->fail_alloc_sticky) __iso->fail_alloc_after = -1;
            __amlc_allocation_failed(__iso, __class, site_class, line_kind);
            return NULL;
        }
        __iso->fail_alloc_after--;
    }
    __iso->allocation_count++;

    #if defined(DEBUG) || defined(TRACKOBJECTS)
    __last_object_id++;
    #endif
    #ifdef TRACKOBJECTS
    // Per-class live-instance counter feeding the `instances(Class)`
    // test intrinsic. Balanced by the decrement in __deallocate_object.
    if (__class != NULL) __class->instance_count++;
    #endif
    #ifdef DEBUG
    #ifdef CONDLOG 
    if (__conditional_logging_on) {
    #endif
    printf("Allocate object of type %s (count: %d, object_id: %d) \n", __class->name, __allocation_count, __last_object_id);
    #ifdef CONDLOG 
    }
    #endif
    #endif

    size_t size_with_properties = sizeof(aobject) + (sizeof(property) * __class->properties_count) + extra_size;

    aobject * __obj = NULL;
    bool chunked = false;
    // Outside a scratch extent fast_depth is 0 and the && short-circuits, so
    // the keep_always test costs nothing on the ordinary path.
    if (__iso->fast_depth > 0 && !__class->keep_always) {
        __obj = __amlc_arena_allocate(__iso, size_with_properties);
        chunked = (__obj != NULL);
    }
    if (__obj == NULL) {
        #ifdef AMLC_SEED_PROPERTIES
        // -fseed-properties: the generated constructor seeds every property
        // slot nothing else assigns, so for a PLAIN CLASS INSTANCE only the
        // header needs clearing here (prev/next/marked/pending_deallocation/
        // immortal and the object_properties union are all read by ARC and the
        // GC before any constructor runs, so they must be sound regardless).
        //
        // extra_size > 0 means the tail is NOT a property array and no
        // generated constructor describes it, so it must still be zeroed:
        //   - arrays  -> element storage. HashMap reads keyIndexes[i] before
        //     writing it, with 0 as the "empty bucket" sentinel, so garbage
        //     there walks a bucket chain forever. This is what hung the test
        //     suite when the malloc path was applied unconditionally.
        //   - strings -> string_holder plus the characters.
        //   - Struct<T> boxes -> the value tail.
        if (extra_size == 0) {
            __obj = (aobject *) malloc(size_with_properties);
            if (__obj != NULL) {
                memset(__obj, 0, sizeof(aobject));
            }
        } else {
            __obj = (aobject *) calloc(1, size_with_properties);
        }
        #else
        __obj = (aobject *) calloc(1, size_with_properties);
        #endif
    }

    if (__obj != NULL) {
        __obj->chunked = chunked;
        #ifdef DEBUG
        #ifdef CONDLOG 
        if (__conditional_logging_on) {
        #endif
        printf("Allocated object of type %s at address %p\n", __class->name, __obj);
        __debug_print_string_if_string(__obj, "allocate string");
        #ifdef CONDLOG 
        }
        #endif
        #endif

        if (__class->statics->type == class && __class->properties_count > 0) {
            __obj->object_properties.class_object_properties.properties = (property *) ((char *) __obj + sizeof(aobject));
        }

        __obj->class_ptr = __class;
        __obj->reference_count = 1;
#ifdef AMLC_RELEASE_HEAP_ON_EXIT
        __amlc_heap_link(__iso, __obj);
#endif

        #if defined(DEBUG) || defined(TRACKOBJECTS)
        // Debug registry is a FIXED array — saturate instead of writing
        // past it. An unchecked `allocations[allocation_index++]` overflowed
        // the global once a process allocated >MAX_ALLOCATIONS objects
        // (e.g. the V2 compiler compiling a whole project in-process),
        // corrupting the neighbouring globals and eventually the heap.
        // Objects beyond capacity simply aren't tracked (shutdown dump
        // misses them) — a debug-feature limitation, not a correctness one.
        //
        // #1208 review 1: take the index ONCE, atomically. The old code read
        // the unsynchronised global up to five times —
        // `allocations[allocation_index] = obj` and then
        // `obj->registry_slot = allocation_index + 1` — so a second thread
        // incrementing in between gave the object a slot that did not match
        // where it was stored (or stored two objects at one index).
        // __amlc_unregister_object then failed its allocations[s] == obj
        // test, the dangling pointer stayed in the registry and
        // print_allocated_objects dereferenced it at exit (probe t1: ASAN
        // use-after-free 6/6, plain -O0 36/40 runs crashed). Each index is
        // now taken by exactly one thread, so a slot has one writer; the
        // unregister and the exit report only ever see a slot after the
        // registrant published the object (mailbox/join ordering), and the
        // report additionally never runs while workers may still be alive
        // (the generated startup guards the call with
        // __amlc_exit_teardown_pending).
        // The Amiga family has no __atomic builtins (68000/libnix): Forbid
        // around the take, as __amlc_global_lock does for other counters.
#ifdef AMLC_AMIGA_FAMILY
        Forbid();
        int const idx = allocation_index;
        allocation_index = idx + 1;
        Permit();
#else
        int const idx = __atomic_fetch_add(&allocation_index, 1, __ATOMIC_RELAXED);
#endif
        // idx >= 0: the counter is never reset, so it wraps after 2^31
        // allocations; a negative index must not be stored through.
        if (idx >= 0 && idx < MAX_ALLOCATIONS) {
            allocations[idx] = __obj;
            __obj->object_properties.class_object_properties.registry_slot = idx + 1;
        } else if (idx == MAX_ALLOCATIONS) {
            printf("TRACKOBJECTS: allocation registry full (%d) — further objects untracked\n", MAX_ALLOCATIONS);
        }
        if ((idx + 1) % 1000 == 0) {
            printf("Another 1000 allocations: %d\n", idx + 1);
        }

        __obj->object_properties.class_object_properties.object_id = __last_object_id;
        #endif
    } else {
        #ifdef DEBUG
        #ifdef CONDLOG 
        if (__conditional_logging_on) {
        #endif
        printf("Failed to allocate object of type %s\n", __class->name);
        #ifdef CONDLOG 
        }
        #endif
        #endif
        // Undo the counts taken above for an object that does not exist.
        __iso->allocation_count--;
        #ifdef TRACKOBJECTS
        if (__class != NULL) __class->instance_count--;
        #endif
        __amlc_allocation_failed(__iso, __class, site_class, line_kind);   // jumps when the isolate has a target
    }

    return __obj;
}

/*
void * __allocate_object_data(aobject * const __obj, int __size) {
    if ( __obj->object_data.custom_value != NULL ) {
        free(__obj->object_data.custom_value);
        __obj->object_data.custom_value = NULL;
    }
    void * const __data = malloc(__size);
    memset(__data, 1, sizeof(aobject *));

    __obj->object_data.custom_value = __data;
//    __obj->object_data_size = __size;
    return __data;
}
*/

sweep_result __detach_object_from_sweep(aobject * const __obj) {

    if (__obj->pending_deallocation) {
        return (sweep_result) { .is_swept = false, .next = __obj->next };
    }

    #ifdef DEBUG
    #ifdef CONDLOG 
    if (__conditional_logging_on) {
    #endif
    printf("Detach (sweep) object of type %s (total object allocation count: %d)\n", __obj->class_ptr->name, __allocation_count);
    #ifdef CONDLOG 
    }
    #endif
    #endif
   
    __detach_object(__obj);

    aisolate * const __iso = __amlc_isolate();
    // Read after the detach: objects it freed have unlinked themselves.
    aobject *next_to_sweep = __obj->next;
    __amlc_heap_unlink(__iso, __obj);

    if (__iso->first_detached_object == NULL) {
        __iso->first_detached_object = __obj;
        __obj->next = NULL;
        __obj->prev = NULL;
    } else {
        __obj->next = __iso->first_detached_object;
        __iso->first_detached_object->prev = __obj;
        __iso->first_detached_object = __obj;
    }

    return (sweep_result) { .next = next_to_sweep, .is_swept = true };
}

#if defined(DEBUG) || defined(TRACKOBJECTS)
// O(1) removal from the debug registry: the slot is stored in the object.
// Objects that were never registered (registry full, other allocation
// paths) have registry_slot 0 (allocation zeroes the object) and are not scanned for.
static void __amlc_unregister_object(aobject * const obj) {
    int const s = obj->object_properties.class_object_properties.registry_slot - 1;
    if (s >= 0 && s < MAX_ALLOCATIONS && allocations[s] == obj) {
        allocations[s] = NULL;
    }
    obj->object_properties.class_object_properties.registry_slot = 0;
}
#endif

void __deallocate_detached_object(aobject * const __obj) {
    #ifdef DEBUG
    #ifdef CONDLOG 
    if (__conditional_logging_on) {
    #endif
    printf("Deallocate detached object of type %s (total object allocation count: %d)\n", __obj->class_ptr->name, __allocation_count);
    #ifdef CONDLOG 
    }
    #endif
    #endif

    __allocation_count--;

    #if defined(DEBUG) || defined(TRACKOBJECTS)
    __amlc_unregister_object(__obj);
    #endif

    __amlc_free_object(__obj);
}

// #1448: the bounded-stack cascade machinery, defined after
// __deallocate_object, which drives it. noinline keeps them out of
// __deallocate_object: inlined, they bloat its frame and push the plain
// death path onto more cache lines, and the plain path must stay as cheap
// as it was.
static void __amlc_release_push(aisolate * const __iso, aobject * const __obj) __attribute__((noinline));
static void __amlc_release_drain(aisolate * const __iso) __attribute__((noinline));
// The non-plain teardown, called after the pending check. Returns the
// isolate for the caller's tail (one TLS read here; the push check above
// scoped its own). The death cascade used to recurse — __deallocate_object
// → __detach_object → __amlc_drop_edges → __decrease_property_reference_count
// → __deallocate_object — one C frame set per graph level, so releasing a
// chain deeper than roughly 25-50k objects overflowed the C stack (exit
// 139) under v1 and V2 alike, mid-run and at exit. A death triggered while
// a cascade drains stacks on the isolate's work list instead (the push
// check in __deallocate_object), and the outermost death drains the list
// in a loop here (the mark_stack pattern, #447), bounding the C stack
// whatever the graph depth.
static aisolate * __amlc_cascade_finish(aobject * const __obj) __attribute__((noinline));

__attribute__((aligned(64))) void __deallocate_object(aobject * const __obj) {
    __amlc_watch_probe("deallocate",
        (__obj != NULL && __obj->class_ptr != NULL) ? __obj->class_ptr->name : NULL,
        __builtin_return_address(0));

    // #1448 push check, BEFORE the counters below: a non-plain death
    // triggered while a cascade drains stacks on the isolate's work list
    // and returns here touching no counter — the drain's own call re-enters
    // and runs them exactly once (they used to run at the top, so a stacked
    // death decremented `instances(Class)` twice). The isolate stays
    // block-scoped so the plain path below keeps its baseline registers.
    aclass * const __cls = __obj->class_ptr;
    bool const __plain = __cls->release == NULL && __cls->object_property_count == 0 && __cls->statics->type == class;
    if (!__plain && !__obj->pending_deallocation) {
        aisolate * const __ciso = __amlc_isolate();
        if (__ciso->release_draining && __obj != __ciso->release_draining_obj) {
            __amlc_release_push(__ciso, __obj);
            return;   // stacked; the drain finishes it
        }
    }

    #ifdef TRACKOBJECTS
    // Balance the increment in __allocate_object_with_extra_size so the
    // `instances(Class)` test intrinsic reflects the live count.
    if (__obj != NULL && __obj->class_ptr != NULL) __obj->class_ptr->instance_count--;
    #endif

    #if defined(DEBUG) || defined(TRACKOBJECTS)
    int object_id = __obj->object_properties.class_object_properties.object_id;
    char *type = __obj->class_ptr->name;
    #endif

    #ifdef DEBUG
    #ifdef CONDLOG 
    if (__conditional_logging_on) {
    #endif
    printf("Start deallocation of object of type %s (address: %p, object id: %d, total object allocation count: %d)\n", __obj->class_ptr->name, __obj, __obj->object_properties.class_object_properties.object_id, __allocation_count);
    #ifdef CONDLOG 
    }
    #endif
    #endif

    if (__obj->pending_deallocation) {
        #ifdef DEBUG
        #ifdef CONDLOG 
        if (__conditional_logging_on) {
        #endif
        printf("Cancel (pending) deallocation of object of type %s (address: %p, object id: %d, total object allocation count: %d)\n", __obj->class_ptr->name, __obj, __obj->object_properties.class_object_properties.object_id, __allocation_count);
        #ifdef CONDLOG 
        }
        #endif
        #endif

        return;
    }

    // A plain class with no release hook and no object-typed slot has
    // nothing to detach: skip the call (and its class-metadata loads).
    // Plain deaths never join the #1448 work list either — their teardown
    // drops no edge and runs no hook, so they cannot recurse — and they
    // pay nothing for the cascade machinery beyond the check above.
    aisolate * __iso;
    if (__plain) {
        __obj->pending_deallocation = true;
        __iso = __amlc_isolate();
    } else {
        __iso = __amlc_cascade_finish(__obj);
    }

    #ifdef DEBUG
    #ifdef CONDLOG 
    if (__conditional_logging_on) {
    #endif
    printf("Finalize deallocation of object of type %s (address: %p, object id: %d, total object allocation count: %d)\n", type, __obj, object_id, __allocation_count);
    #ifdef CONDLOG 
    }
    #endif
    #endif

    __iso->allocation_count--;

    #if defined(DEBUG) || defined(TRACKOBJECTS)
    __amlc_unregister_object(__obj);
    #endif

    #ifdef DEBUG
    printf("About to free object %s (address: %p)\n", __obj->class_ptr->name, __obj);
    printf("Reference counts: ref=%d, prop_ref=%d\n", __obj->reference_count, __obj->property_reference_count);
    #endif

#ifdef AMLC_RELEASE_HEAP_ON_EXIT
    __amlc_heap_unlink(__iso, __obj);
#endif
    __amlc_free_object_in(__iso, __obj);

    #ifdef DEBUG
    #ifdef CONDLOG 
    if (__conditional_logging_on) {
    #endif
    printf("End of deallocation of object of type %s (address: %p, object id: %d, total object allocation count: %d)\n", type, __obj, object_id, __allocation_count);
    #ifdef CONDLOG 
    }
    #endif
    #endif

}

// #1448: the non-plain teardown, out of line so __deallocate_object stays
// compact (see the forward declaration). Reached only after the push check
// and the pending check, so a drain in progress here means this object is
// the drain's current one (release_draining_obj) — anything else stacked
// and returned already.
static aisolate * __amlc_cascade_finish(aobject * const __obj) {
    aisolate * const __iso = __amlc_isolate();
    if (__iso->release_draining) {
        // The drain loop is tearing down this very object.
        __detach_object(__obj);
        return __iso;
    }
    // The outermost death of a cascade: mark the drain, tear this object
    // down (every death its detach triggers stacks), then drain the work
    // list in a loop before the caller's tail.
    __iso->release_draining = true;
    __detach_object(__obj);
    __amlc_release_drain(__iso);
    __iso->release_draining = false;
    return __iso;
}

// #1448: stack a death triggered while a cascade drains, instead of
// recursing into it. Mirrors __mark_object's mark_stack growth. Only
// non-plain objects are ever stacked (plain deaths never reach the cascade
// branch of __deallocate_object), so the drain runs their full teardown
// through __deallocate_object itself.
static void __amlc_release_push(aisolate * const __iso, aobject * const __obj) {
    if (__obj->release_queued) return;   // already stacked; the drain re-checks its counts
    if (__iso->release_count == __iso->release_capacity) {
        unsigned int const ncap = __iso->release_capacity == 0 ? 256 : __iso->release_capacity * 2;
        aobject ** const nstack = (aobject **) realloc(__iso->release_stack, sizeof(aobject *) * ncap);
        if (nstack == NULL) {
            // No memory to grow the work list: run this death now through
            // the drain's own entry rather than recursing deeper. Under
            // sustained allocation failure this degrades towards the old
            // recursion only as far as realloc keeps failing.
            aobject * const __saved = __iso->release_draining_obj;
            __iso->release_draining_obj = __obj;
            __deallocate_object(__obj);
            __iso->release_draining_obj = __saved;
            return;
        }
        __iso->release_stack = nstack;
        __iso->release_capacity = ncap;
    }
    __obj->release_queued = true;
    __iso->release_stack[__iso->release_count++] = __obj;
}

// #1448: the death cascade used to recurse — __deallocate_object →
// __detach_object → __amlc_drop_edges → __decrease_property_reference_count
// → __deallocate_object — one C frame set per graph level, so releasing a
// chain deeper than roughly 25-50k objects overflowed the C stack (exit
// 139) under v1 and V2 alike, mid-run and at exit. A death triggered while
// a cascade drains is now stacked on the isolate's explicit work list (the
// same pattern as __mark_object's mark_stack, #447) instead of recursing,
// and the outermost death drains the list in a loop, so the C stack use is
// bounded at a constant depth whatever the graph depth.
//
// Popped objects get the full teardown through __deallocate_object itself,
// entered as the drain's current object (release_draining_obj): the entry
// check lets that one through while every death its own detach triggers
// stacks. An object whose counts reached zero is unreachable from every
// slot, local and static, so nothing can revive it between the push and
// the pop; the pop re-checks the counts anyway and skips — leaks rather
// than frees — anything that changed, the safe direction. release_queued
// keeps the same object from being stacked twice, and __sweep_object skips
// stacked objects so a GC inside a release hook cannot free one out from
// under the list. The exit-time release (__amlc_release_heap,
// releasing_heap) keeps its own queue (#447), unchanged. A cascade that an
// out-of-memory jump cuts short is cleared in __amlc_jump so no later
// drain pops a stale pointer.
static void __amlc_release_drain(aisolate * const __iso) {
    while (__iso->release_count > 0) {
        aobject * const __obj = __iso->release_stack[--__iso->release_count];
        __obj->release_queued = false;
        if (__obj->pending_deallocation || __obj->reference_count != 0 || __obj->property_reference_count != 0) {
            continue;   // changed while stacked: leave it allocated
        }
        aobject * const __saved = __iso->release_draining_obj;
        __iso->release_draining_obj = __obj;
        __deallocate_object(__obj);
        __iso->release_draining_obj = __saved;
    }
}

void __decrease_property_reference_count(aobject * const __obj) {
    if ( __obj != NULL) {
        if (__obj->immortal) {
            return;
        }
        __obj->property_reference_count--;
        #if defined(DEBUG) && defined(ARCLOG)
        #ifdef CONDLOG
        if (__conditional_logging_on) {
        #endif
        printf("decrease property reference count of object of type %s (address: %p, object_id: %d), new reference count %d, property reference count %d\n", __obj->class_ptr->name, __obj, __obj->object_properties.class_object_properties.object_id, __obj->reference_count, __obj->property_reference_count);
        #ifdef CONDLOG
        }
        #endif
        #endif

#ifndef AMLC_RELEASE_HEAP_ON_EXIT
        // Only property-referenced objects are listed: off the list now.
        if (__obj->property_reference_count == 0 && !__obj->pending_deallocation) {
            __amlc_heap_unlink(__amlc_isolate(), __obj);
            if (__obj->reference_count == 0) {
                __deallocate_object(__obj);
            }
        }
#else
        // The object stays on its isolate's list (every object is, #447);
        // __deallocate_object unlinks it.
        if (__obj->property_reference_count == 0 && !__obj->pending_deallocation && __obj->reference_count == 0) {
            aisolate * const __iso = __amlc_isolate();
            if (__iso->releasing_heap) {
                // __amlc_release_heap drains the queue: one death at a time
                // instead of a recursion as deep as the structure (#447).
                __amlc_heap_unlink(__iso, __obj);
                __obj->next = __iso->release_queue;
                __iso->release_queue = __obj;
                return;
            }
            __deallocate_object(__obj);
        }
#endif
    }
}
static void __amlc_drop_edges(aobject * const __obj);
void __detach_object(aobject * const __obj) {
    #ifdef DEBUG
    #ifdef CONDLOG 
    if (__conditional_logging_on) {
    #endif
    printf("Detach object of type %s (address: %p, object_id: %d, total object allocation count: %d)\n", __obj->class_ptr->name, __obj, __obj->object_properties.class_object_properties.object_id,  __allocation_count);
    #ifdef CONDLOG 
    }
    #endif
    #endif

    // Prevent double-detachment of the same object
    if (__obj->pending_deallocation) {
        #ifdef DEBUG
        printf("WARNING: Attempted double-detachment of object %s (address: %p)\n", __obj->class_ptr->name, __obj);
        #endif
        return;
    }

    __obj->pending_deallocation = true;

    if ( __obj->class_ptr->release != NULL ) {
        function_result release_result = ((__release_T) __obj->class_ptr->release)(__obj);
        // TODO: handle exceptions
        if (release_result.exception != NULL) {
            printf("Exception in release method for : %s\n", __obj->class_ptr->name);
            __decrease_reference_count(release_result.exception);
        }

    }

    __amlc_drop_edges(__obj);
}

// The second half of a detach: drop what the object holds (its interface
// implementation, its object properties). Separate so the end-of-heap
// release (#447) can run every release hook before any edge is dropped.
static void __amlc_drop_edges(aobject * const __obj) {
    if (__obj->class_ptr->statics->type == interface) {
        iface_reference const *ref = &__obj->object_properties.iface_reference;
        #ifdef DEBUG
        #ifdef CONDLOG 
        if (__conditional_logging_on) {
        #endif

        aobject * impl_obj = ref->implementation_object;
        printf("Detach interface object of type %s, implementation type %s (address: %p, object_id: %d, total object allocation count: %d)\n", __obj->class_ptr->name, impl_obj->class_ptr->name, impl_obj, impl_obj->object_properties.class_object_properties.object_id,  __allocation_count);
        #ifdef CONDLOG 
        }
        #endif
        #endif  

        __decrease_reference_count(ref->implementation_object);
    }

// let the native release method handle this
    // if ( !__is_primitive_nullable(__obj->object_data) && __obj->object_data.value.custom_value != NULL) {
    //     free(__obj->object_data.value.custom_value);
    //     __obj->object_data.value.custom_value = NULL;
    // }

    if (__obj->class_ptr->statics->type == class && __obj->class_ptr->object_property_count > 0) {
        for(int i = 0; i < __obj->class_ptr->properties_count; i++) {
            property * const __prop = &__obj->object_properties.class_object_properties.properties[i];
            // TODO: use __decrease_reference_count_nullable_value
            if (!__is_primitive(__prop->nullable_value) && __prop->nullable_value.value.object_value != NULL) {
                #ifdef DEBUG
                #ifdef CONDLOG 
                if (__conditional_logging_on) {
                #endif
                printf("Detach property %s:\n", __prop->nullable_value.value.object_value->class_ptr->name);
                #ifdef CONDLOG 
                }
                #endif
                #endif
                __decrease_property_reference_count(__prop->nullable_value.value.object_value);
                __prop->nullable_value.value.object_value = NULL;
            }
        }
        __obj->object_properties.class_object_properties.properties = NULL;

        #ifdef DEBUG
        #ifdef CONDLOG 
        if (__conditional_logging_on) {
        #endif
        printf("Done detaching properties for object of type %s (address: %p, object_id: %d, total object allocation count: %d)\n", __obj->class_ptr->name, __obj, __obj->object_properties.class_object_properties.object_id,  __allocation_count);
        #ifdef CONDLOG 
        }
        #endif
        #endif
    }
}

// ---- end-of-isolate release (#447) -----------------------------------------
// reference_count counts references from code only; references from
// properties are property_reference_count. Once an isolate's code has
// finished (main returned and the exit hooks ran, or a worker's Runnable
// returned) and its statics are dereferenced, no code holds anything, so
// every code count still standing is a leak or a reference a frame never
// released because an out-of-memory jump (#446) skipped it. Such objects
// used to stay allocated with their native resources open (an open
// FileStream, an AmigaOS file lock). With releaseHeapOnExit (core.h; on by
// default on AmigaOS, MorphOS and AROS) __amlc_release_heap frees them;
// without it, it is steps 1 and 2 only (the worker's leak line as before):
//   1. the normal mark/sweep (cycles, as before);
//   2. the TRACKOBJECTS leak report, BEFORE any count is zeroed, so ARC
//      leaks after a normal end stay visible;
//   3. zero the code count of every object left (immortals and objects
//      still reachable from statics - the emergency path skips the
//      dereference - are kept), giving back the one code reference each
//      remaining interface wrapper holds on its implementation;
//   4. release the objects nothing else holds (property count 0) through
//      the normal ARC death, so a holder's release hook runs before its
//      children go (a stream wrapping a stream, TempFile and its File),
//      until none is left;
//   5. what remains is held only by other remaining objects (cycles):
//      mark them all pending, run every release hook while the whole graph
//      is still intact, then drop the edges, then free the memory.
// The orphan-continuation cancellation is skipped during steps 3-5
// (releasing_heap): it would resume a suspended frame whose locals this
// pass frees.
#ifdef AMLC_RELEASE_HEAP_ON_EXIT
static int __amlc_count_releasable(aisolate * const iso) {
    int n = 0;
    for (aobject * o = iso->first_object; o != NULL; o = o->next) {
        if (!o->immortal && !o->marked && !o->pending_deallocation) n++;
    }
    return n;
}

static void __amlc_drain_release_queue(aisolate * const iso) {
    while (iso->release_queue != NULL) {
        aobject * const o = iso->release_queue;
        iso->release_queue = o->next;
        o->next = NULL;
        o->prev = NULL;
        __deallocate_object(o);
    }
}

static bool __amlc_releasable_root(aobject * const o) {
    return !o->immortal && !o->marked && !o->pending_deallocation
        && o->property_reference_count <= 0 && o->reference_count <= 0;
}

#endif

static void __amlc_release_heap_body(aisolate * const iso);

// See core.h: heap_ending spans the whole release, mark and sweep included.
static void __amlc_suspend_states_free_all(aisolate * iso);   // #1468 review 1, defined with the suspend tracking below

void __amlc_release_heap(void) {
    // #1446 (review 1): main exiting while workers may still run skips the
    // release — they may still be reading what it frees. A worker's own
    // teardown never skips (the predicate is main-only).
    if (__amlc_exit_teardown_pending()) return;
    aisolate * const iso = __amlc_isolate();
    iso->heap_ending = true;
    __amlc_release_heap_body(iso);
    // #1468 review 1: free the suspend states the unwinds left behind
    // (see __amlc_suspend_track). After the heap pass no continuation can
    // drive a chain any more: their orphan cancellation is suppressed
    // while the heap ends, and no user code runs on this thread after.
    __amlc_suspend_states_free_all(iso);
    iso->heap_ending = false;
}

bool __amlc_heap_ending(void) {
    aisolate * const iso = __amlc_isolate();
    return iso != NULL && iso->heap_ending;
}

static void __amlc_release_heap_body(aisolate * const iso) {
    __mark_root_objects();
    __sweep_unmarked_objects();
#ifndef AMLC_RELEASE_HEAP_ON_EXIT
    // Without releaseHeapOnExit (see core.h): the mark/sweep is all, and
    // what code still held stays allocated (the process exit reclaims it).
    #ifdef TRACKOBJECTS
    if (iso->parent != NULL && iso->allocation_count != 0) {
        printf("Thread '%s' exited with %d objects still allocated\n", iso->name != NULL ? iso->name : "thread", iso->allocation_count);
    }
    #endif
#else

    // Keep whatever the statics still reach (they are only still set when
    // an out-of-memory during the shutdown jumped past the dereference).
    __amlc_mark_statics();
    int const left = __amlc_count_releasable(iso);
    #ifdef TRACKOBJECTS
    if (left > 0) {
        if (iso->parent != NULL) {   // a worker (main has no parent)
            printf("Thread '%s' exited with %d objects still allocated\n", iso->name != NULL ? iso->name : "thread", left);
        } else {
            printf("Main thread exited with %d objects still allocated\n", left);
        }
        int shown = 0;
        for (aobject * o = iso->first_object; o != NULL && shown < 20; o = o->next) {
            if (o->immortal || o->marked || o->pending_deallocation) continue;
            printf("  still allocated: %s (refs: %d, property refs: %d)\n", o->class_ptr->name, o->reference_count, o->property_reference_count);
            shown++;
        }
        if (left > shown) printf("  ... and %d more\n", left - shown);
    }
    #endif
    if (left == 0) {
        __clear_marks();
        return;
    }
    iso->releasing_heap = true;

    // 3. No code holds anything any more.
    for (aobject * o = iso->first_object; o != NULL; o = o->next) {
        if (!o->immortal && !o->marked && !o->pending_deallocation) o->reference_count = 0;
    }
    for (aobject * o = iso->first_object; o != NULL; o = o->next) {
        if (o->immortal || o->marked || o->pending_deallocation) continue;
        if (o->class_ptr->statics->type != interface) continue;
        aobject * const impl = o->object_properties.iface_reference.implementation_object;
        if (impl != NULL && !impl->immortal && !impl->marked) impl->reference_count++;
    }

    // 4. Roots first, through the ordinary ARC death. The next object is
    // pinned across the death: the cascade (and any code a release hook
    // runs) may free others, but not that one, so the walk can go on.
    bool progress = true;
    while (progress) {
        progress = false;
        aobject * p = iso->first_object;
        while (p != NULL) {
            if (!__amlc_releasable_root(p)) {
                p = p->next;
                continue;
            }
            aobject * const n = p->next;
            if (n != NULL) n->reference_count++;
            p->reference_count = 0;
            p->property_reference_count = 0;
            __deallocate_object(p);
            __amlc_drain_release_queue(iso);
            if (n != NULL) n->reference_count--;
            p = n;
            progress = true;
        }
    }

    // 5. Cycles. Pending first, so no ARC death frees a member while the
    // hooks run (__deallocate_object returns early on a pending object).
    for (aobject * o = iso->first_object; o != NULL; o = o->next) {
        if (!o->immortal && !o->marked && !o->pending_deallocation) o->pending_deallocation = true;
        else if (o->pending_deallocation) o->marked = true;   // pending before this step: not ours
    }
    // Objects a hook allocates go in at the head, behind the walk; they are
    // not pending, so ARC frees them as usual.
    for (aobject * o = iso->first_object; o != NULL; o = o->next) {
        if (!o->pending_deallocation || o->marked || o->class_ptr->release == NULL) continue;
        function_result r = ((__release_T) o->class_ptr->release)(o);
        if (r.exception != NULL) {
            printf("Exception in release method for : %s\n", o->class_ptr->name);
            __decrease_reference_count(r.exception);
        }
    }
    __amlc_drain_release_queue(iso);
    aobject * p = iso->first_object;
    while (p != NULL) {
        if (!p->pending_deallocation || p->marked) {
            p = p->next;
            continue;
        }
        aobject * const n = p->next;
        __amlc_heap_unlink(iso, p);
        p->next = iso->first_detached_object;
        if (iso->first_detached_object != NULL) iso->first_detached_object->prev = p;
        iso->first_detached_object = p;
        if (n != NULL) n->reference_count++;   // a non-pending object p holds could die here
        __amlc_drop_edges(p);
        __amlc_drain_release_queue(iso);
        if (n != NULL) n->reference_count--;
        p = n;
    }
    p = iso->first_detached_object;
    while (p != NULL) {
        aobject * const n = p->next;
        __deallocate_detached_object(p);
        p = n;
    }
    iso->first_detached_object = NULL;
    iso->releasing_heap = false;
    __clear_marks();

    #ifdef TRACKOBJECTS
    __amlc_mark_statics();
    int const after = __amlc_count_releasable(iso);
    __clear_marks();
    if (after > 0) {
        printf("%d objects could not be released\n", after);
    }
    #endif
#endif
}

void __dereference_static_properties() {
    // #1446 (review 1): main exiting while workers may still run skips the
    // dereference — it releases static properties a live worker may still be
    // reading. A worker's own teardown never skips (the predicate is
    // main-only); the generated startup also guards its call site.
    if (__amlc_exit_teardown_pending()) return;
    // Releases the CALLING isolate's roots: its cached Thread handle to
    // itself (getCurrent) and its copy of every static property.
    aisolate * const iso = __amlc_isolate();
    if (iso->self_handle != NULL) {
        aobject * h = iso->self_handle;
        iso->self_handle = NULL;
        __decrease_reference_count(h);
    }
    class_static *c = __first_class_static;
    aclass *class_ref = &__class_ref_class_alias;

    #if defined(DEBUG) || defined(TRACKOBJECTS)
    printf("\nStatic properties for all classes dereferenced\n");
    #endif

    __dereference_static_properties_for_class(class_ref->statics);

    while(c != NULL) {
        if (c != class_ref->statics) {
            __dereference_static_properties_for_class(c);
        }
        c = c->next;
    }
}

void __dereference_static_properties_for_class(class_static * const __class_static) {
    #if defined(DEBUG) || defined(TRACKOBJECTS)
    #ifdef CONDLOG 
    if (__conditional_logging_on) {
    #endif
    printf("Dereference static properties of class %s\n", __class_static->name);
    #ifdef CONDLOG 
    }
    #endif
    #endif

    if (__class_static->type == class) {
        for(int i = 0; i < __class_static->static_properties_count; i++) {
            property * const __prop = &__static_slot(__class_static, i);
            #if defined(DEBUG) || defined(TRACKOBJECTS)
            char *name = "<null>";
            if (!__is_primitive(__prop->nullable_value) && __prop->nullable_value.value.object_value != NULL) {
                name = __prop->nullable_value.value.object_value->class_ptr->name;
            }
            printf("Dereference static property %d %s\n", i, name);
            #endif
            if (!__is_primitive(__prop->nullable_value) && __prop->nullable_value.value.object_value != NULL) {
                __decrease_property_reference_count(__prop->nullable_value.value.object_value);
                __prop->nullable_value.value.object_value = NULL;
            }
        }
    }
}

void __mark_static_properties(class_static * const __class_static) {
    #ifdef DEBUG
    #ifdef CONDLOG 
    if (__conditional_logging_on) {
    #endif
    printf("Mark static properties of class %s\n", __class_static->name);
    #ifdef CONDLOG 
    }
    #endif
    #endif
    
    if (__class_static->type == class) {
        for(int i = 0; i < __class_static->static_properties_count; i++) {
            property * const __prop = &__static_slot(__class_static, i);
            if (!__is_primitive(__prop->nullable_value) && __prop->nullable_value.value.object_value != NULL) {
                __mark_object(__prop->nullable_value.value.object_value);
            }
        }
    }
}

void print_allocated_objects() {
    #if defined(DEBUG) || defined(TRACKOBJECTS)
    aisolate * const iso = __amlc_isolate();
    printf("Allocated objects %d\n", iso->allocation_count);

    if (iso->allocation_count > 0) {
        if (iso->first_object != NULL) {
            printf("Going through attached objects:\n");
            aobject *c = iso->first_object;
            while(c != NULL) {
                printf("Object alive, %s\n", c->class_ptr->name);
                c = c->next;
            }    
        }

        if (iso->first_detached_object != NULL) {
            printf("Going through detached objects:\n");
            aobject *c = iso->first_detached_object;
            while(c != NULL) {
                printf("Object alive, %s\n", c->class_ptr->name);
                c = c->next;
            }    
        }
    }

    printf("List of allocated objects:\n");
    for(int i = 0; i < MAX_ALLOCATIONS; i++) {
        if ( allocations[i] != NULL) {
            printf("Object still alive: %s (address: %p, object_id: %d, property refs: %d, inline refs: %d)\n", allocations[i]->class_ptr->name, allocations[i], allocations[i]->object_properties.class_object_properties.object_id, allocations[i]->property_reference_count, allocations[i]->reference_count);
            __debug_print_string_if_string(allocations[i], "String alive");
 
        }
    }
    printf("End of list of allocated objects\n");
    #endif
}

void clear_allocated_objects() {
    #if defined(DEBUG) || defined(TRACKOBJECTS)
    for(int i = 0; i < MAX_ALLOCATIONS; i++) {
        allocations[i] = NULL;
    }
    #endif
}

void deallocate_annotations(class_static * const __class_static) {
    for(int i = 0; i < __class_static->annotations_count; i++) {
        aobject * const a = __class_static->annotations[i];
        a->reference_count = 1;   // immortal while the program runs
        __decrease_reference_count(a);
        __class_static->annotations[i] = NULL;
    }
}
// Emergency reporting must not call List.add or allocate while unwinding.
static aobject * __oom_singleton = NULL;
static aobject * __oom_message = NULL;
static void * __oom_report_reserve = NULL;
static char __oom_details[4096] = "Out of memory";
static void __oom_record(void *site_class, unsigned int line_kind, const char *text) {
    size_t used = strlen(__oom_details);
    if (site_class != NULL) {
        fprintf(stderr, "Out of memory: %s line %u (kind %u)\n",
                ((aclass *)site_class)->name, line_kind >> 3, line_kind & 7);
        if (used < sizeof(__oom_details) - 1)
            snprintf(__oom_details + used, sizeof(__oom_details) - used,
                     "\n%s line %u (kind %u)", ((aclass *)site_class)->name,
                     line_kind >> 3, line_kind & 7);
    } else if (text != NULL) {
        fprintf(stderr, "Out of memory: %s\n", text);
        if (used < sizeof(__oom_details) - 1)
            snprintf(__oom_details + used, sizeof(__oom_details) - used, "\n%s", text);
    }
    fflush(stderr);
    if (__oom_message != NULL) {
        string_holder *holder = __oom_message->object_properties.class_object_properties.object_data.value.custom_value;
        __string_wide_free(holder);
        holder->length = (unsigned int)strlen(__oom_details);
        holder->hash = __string_hash_and_units(__oom_details, holder->length, &holder->char_length);
    }
}
static void __oom_begin(void) {
    // Leave breathing room for the application's best-effort error display/log.
    // Native emergency reporting itself never needs this reserve or allocates.
    free(__oom_report_reserve);
    __oom_report_reserve = NULL;
    strcpy(__oom_details, "Out of memory (emergency trace)");
    __oom_record(NULL, 0, NULL);
}

void __throw_exception(function_result *result, aobject * const exception, aobject * const stack_trace_item_text) {

//    exception_holder * const holder = (exception_holder *) calloc(1, sizeof(exception_holder));
//    holder->exception = exception;
//    holder->first_stack_trace_item = __create_stack_trace_item(NULL, stack_trace_item_text);
//    holder->last_stack_trace_item  = holder->first_stack_trace_item;

    if (exception == __oom_singleton) {
        string_holder *holder = stack_trace_item_text == NULL ? NULL : stack_trace_item_text->object_properties.class_object_properties.object_data.value.custom_value;
        __oom_record(NULL, 0, holder == NULL ? NULL : holder->string_value);
    } else { __add_stack_trace_item_function_alias(exception, stack_trace_item_text); }

//    result.has_return_value = 0;
    if (result->exception) {
        __decrease_reference_count(result->exception);
    }
    result->exception = exception;
    __increase_reference_count(exception);
}

void __pass_exception(function_result *result, aobject * const exception, aobject * const stack_trace_item_text) {

    if (exception == __oom_singleton) {
        string_holder *holder = stack_trace_item_text == NULL ? NULL : stack_trace_item_text->object_properties.class_object_properties.object_data.value.custom_value;
        __oom_record(NULL, 0, holder == NULL ? NULL : holder->string_value);
    } else { __add_stack_trace_item_function_alias(exception, stack_trace_item_text); }
    if (result->exception) {
        __decrease_reference_count(result->exception);
    }
    result->exception = exception;

//    stack_trace_item *new_item = __create_stack_trace_item(result.exception_holder->last_stack_trace_item, stack_trace_item_text);
//    result.exception_holder->last_stack_trace_item = new_item;
}

// Packed site-info (see core.h): store (aclass*, line*8+kind) on the
// exception instead of appending a pre-formatted string. Mirrors
// __throw_exception / __pass_exception including their refcount contract
// (throw retains the exception, pass transfers the callee's reference).
void __throw_exception_site(function_result *result, aobject * const exception, void * const site_class, unsigned int line_kind) {
    if (exception == __oom_singleton) { __oom_record(site_class, line_kind, NULL); }
    else { __add_stack_trace_site_function_alias(exception, (long long) (uintptr_t) site_class, (long long) line_kind); }
    if (result->exception) {
        __decrease_reference_count(result->exception);
    }
    result->exception = exception;
    __increase_reference_count(exception);
}

void __pass_exception_site(function_result *result, aobject * const exception, void * const site_class, unsigned int line_kind) {
    if (exception == __oom_singleton) { __oom_record(site_class, line_kind, NULL); }
    else { __add_stack_trace_site_function_alias(exception, (long long) (uintptr_t) site_class, (long long) line_kind); }
    if (result->exception) {
        __decrease_reference_count(result->exception);
    }
    result->exception = exception;
}

// Packed twin of __throw_simple_exception: same fallback ladder, but the
// site travels as (aclass*, line*8+kind) instead of a .rodata string.
void __throw_simple_exception_site(const char * const message, void * const site_class, unsigned int line_kind, function_result * const result) {
    aobject * ex_msg = __create_string_constant(message, &__string_class_alias);
    if (ex_msg == NULL) {
        __throw_out_of_memory_exception_site(result, site_class, line_kind);
        return;
    }
    aobject * ex = __create_exception(ex_msg);
    __throw_exception_site(result, ex, site_class, line_kind);
    __decrease_reference_count(ex_msg);
    __decrease_reference_count(ex);
}


int __suspend_root_rendezvous(suspend_state *st) {
    // A continuation chain runs entirely inside one isolate, so the
    // rendezvous is a plain counter.
    return st->root_handoff++;
}

// ---- live suspend-state tracking (#1468 review 1) -------------------------
// A suspend_state and its state_objects are raw mallocs owned by the C
// frames of the suspend call chain. A stop or out-of-memory unwind
// (__amlc_jump) skips those frames, so their frees never run and the heap
// release — which only walks heap objects — never saw them: they leaked.
// Generated code therefore tracks every live state on its isolate
// (__amlc_suspend_track at the call site, __amlc_suspend_untrack before
// the owner's free), and __amlc_release_heap frees whatever is still
// listed when the isolate ends. Parked chains stay listed until their
// continuation resumes them (the resume drives the chain, whose normal
// exits untrack and free), so a chain is never freed while a continuation
// can still re-enter it: continuations are released during the heap
// release itself, where their orphan cancellation is suppressed
// (releasing_heap), and afterwards no code runs on the isolate's thread.

void __amlc_suspend_track(suspend_state * const st) {
    if (st == NULL) return;
    aisolate * const iso = __amlc_isolate();
    if (iso == NULL) return;
    st->track_next = iso->suspend_states;
    iso->suspend_states = st;
}

void __amlc_suspend_untrack(suspend_state * const st) {
    if (st == NULL) return;
    aisolate * const iso = __amlc_isolate();
    if (iso == NULL) return;
    for (suspend_state ** p = &iso->suspend_states; *p != NULL; p = &(*p)->track_next) {
        if (*p == st) {
            *p = st->track_next;
            st->track_next = NULL;
            return;
        }
    }
}

// Free every suspend state still tracked on iso. Runs at the end of
// __amlc_release_heap, on iso's own thread, after the heap pass.
static void __amlc_suspend_states_free_all(aisolate * const iso) {
    suspend_state * st = iso->suspend_states;
    iso->suspend_states = NULL;
    while (st != NULL) {
        suspend_state * const next = st->track_next;
        free(st->state_objects);
        free(st);
        st = next;
    }
}

bool __any_null(const nullable_value a) {
    if (__is_primitive_nullable(a)) {
        return __is_primitive_null(a);
    } else {
        ctype type =__value_flags_to_ctype(a.flags);

        switch(type) {
            case char_type:
            case short_type:
            case int_type:
            case long_type:
    #ifdef FEATURE_FLOATING_POINT
            case float_type:
            case double_type:
    #endif
            case bool_type:
            case uchar_type:
            case ushort_type:
            case uint_type:
            case ulong_type:
                return false;
            case object_type:
            default:
                return a.value.object_value == NULL;

        }
    }
}

bool primitive_or_object_equals(const value a, const value b, const ctype type) {
    if (type == bool_type) {
        // boolean comparison
        return a.bool_value == b.bool_value;
    } else if (type == char_type) {
        // char comparison
        return a.char_value == b.char_value;
    } else if (type == short_type) {
        // short comparison
        return a.short_value == b.short_value;
    } else if (type == int_type) {
        // int comparison
        return a.int_value == b.int_value;
    } else if (type == long_type) {
        // long comparison
        return a.long_value == b.long_value;
    } else if (type == uchar_type) {
        // uchar comparison
        return a.uchar_value == b.uchar_value;
    } else if (type == ushort_type) {
        // ushort comparison
        return a.ushort_value == b.ushort_value;
    } else if (type == uint_type) {
        // uint comparison
        return a.uint_value == b.uint_value;
    } else if (type == ulong_type) {
        // ulong comparison
        return a.ulong_value == b.ulong_value;
#ifdef FEATURE_FLOATING_POINT
    } else if (type == float_type) {
        // float comparison
        return a.float_value == b.float_value;
    } else if (type == double_type) {
        // double comparison
        return a.double_value == b.double_value;
#endif
    } else if (a.object_value == b.object_value) {
        return true;
    } else if (a.object_value != NULL && b.object_value != NULL) {
        // both not null
        return __object_equals(a.object_value, b.object_value);
    } else {
        return false;
        // one is null, the other not
    }
}

bool __any_equals(const nullable_value a, const nullable_value b) {
    if (__is_primitive_nullable(a)) {
        if (__is_primitive_nullable(b)) {
            // both nullable
            if (__is_primitive_null(a)) {
                if (__is_primitive_null(b)) {
                    return true;
                } else {
                    return false;
                }
            } else {
                if (__is_primitive_null(b)) {
                    return false;
                } else {
                    return primitive_or_object_equals(a.value, b.value, __value_flags_to_ctype(a.flags));
//                    return memcmp(&a.value, &b.value, sizeof(value)); // TODO: let's hope there's no garbage here
                }
            }
        } else {
            // a nullable primitive, b not - can't be the same.
            return false;
        }
    } else {
        if (__is_primitive_nullable(b)) {
            // b nullable, a not - can't be the same
            return false;
        } else {
            // both are objects

            ctype at = __value_flags_to_ctype(a.flags);
            ctype bt = __value_flags_to_ctype(b.flags);
            if (at != bt) {
                return false;
            }

            return primitive_or_object_equals(a.value, b.value, at);
        }
    }
}

/* From constant */
aobject * __create_string_constant(char const * const str, aclass * const string_class) {
    return __create_sized_string_constant(str, strlen(str), string_class);
}

aobject * __create_sized_string_constant(char const * const str, size_t len, aclass * const string_class) {
    aobject * str_obj = __allocate_object_with_extra_size(string_class, sizeof(string_holder));
    // Propagate the OOM cleanly. Callers that have a `function_result *`
    // in scope should check the return and route through
    // `__throw_out_of_memory_exception`; callers without a function-result
    // channel (startup, constant tables) will see the NULL propagate and
    // most likely abort with a NULL deref at their first use — still
    // better than reading random bytes past a bogus allocation.
    if (str_obj == NULL) return NULL;

    string_holder * const holder = (string_holder *) ((char *) str_obj + sizeof(aobject));
    str_obj->object_properties.class_object_properties.object_data.value.custom_value = holder;
    unsigned int units = 0;
    unsigned int hash = __string_hash_and_units(str, (unsigned int) len, &units);
    holder->is_string_constant = true;
    holder->length = len;
    holder->string_value = (char *) str;
    holder->hash = hash;
    holder->char_length = units;
    holder->wide = NULL;
    holder->unit_marks = NULL;
    return str_obj;
}

aobject * __create_string(char const * const str, aclass * const string_class) {
    return __create_string_bytes(str, strlen(str), string_class);
}

aobject * __create_string_bytes(const char *str, size_t len, aclass *string_class) {
    aobject * str_obj = __allocate_object_with_extra_size(string_class, sizeof(string_holder) + len + 1);
    // See __create_string_constant above for the NULL propagation
    // contract — same reasoning applies. Callers are responsible for
    // treating a NULL as "the runtime is out of memory" and routing
    // through `__throw_out_of_memory_exception` if they can.
    if (str_obj == NULL) return NULL;
    string_holder * const holder = (string_holder *) ((char *) str_obj + sizeof(aobject));
    str_obj->object_properties.class_object_properties.object_data.value.custom_value = holder;
    char * const newStr = (char * const) (holder + 1);
    memcpy(newStr, str, len);
    newStr[len] = 0;
    unsigned int units = 0;
    unsigned int hash = __string_hash_and_units(str, (unsigned int) len, &units);
    holder->is_string_constant = false;
    holder->length = len;
    holder->string_value = newStr;
    holder->hash = hash;
    holder->char_length = units;
    holder->wide = NULL;
    holder->unit_marks = NULL;
    return str_obj;
}

// Zero-init contract for `__create_array`:
//
//   For `any_type` arrays (element = `nullable_value`), a slot of all zeros
//   must read as "absent object". Two invariants make that true today:
//     1. `object_type == 0` in the `ctype` enum.
//     2. `flags = 0` doesn't match any `PRIMITIVE_X` bit pattern in
//        `__value_flags_to_ctype`, so it falls through to `object_type`.
//        Every `PRIMITIVE_X` constant carries the high `PRIMITIVE = 128`
//        bit (or PRIMITIVE_BOOL = 64 | PRIMITIVE), so an all-zero byte
//        never collides with a primitive tag.
//
//   We pin both invariants with `_Static_assert` so a future flag-bit
//   reshuffle or enum reorder breaks the build rather than silently
//   producing arrays whose slots read as garbage primitives.
//
//   For non-`any_type` arrays the slots are plain bytes (pointer for
//   `object_type`, primitive value otherwise). Zero-init is the right
//   default there too: NULL pointer for objects, 0 for primitives.
//
// The explicit `memset` below makes the zero-init visible at the call
// site instead of relying on `__allocate_object_with_extra_size` using
// `calloc` internally — that's an implementation detail of the
// allocator, not a documented part of the array contract.
_Static_assert(object_type == 0, "any_type arrays rely on object_type==0 for zero-init slots to read as absent");
_Static_assert((PRIMITIVE & 0xFC) != 0, "every PRIMITIVE_X tag must have a non-zero high bit so flags=0 reads as object_type");

aobject * __create_array_impl(unsigned int const size, unsigned char const item_size, aclass * const array_class, ctype const ctype, void * const site_class, unsigned int const line_kind) {
    // Overflow-safe size computation. Before this: `size * item_size`
    // did the multiply in `unsigned int * unsigned int` (item_size
    // promotes) which wraps modulo 2^32 on ANY host. Then `size_t
    // extra_size = sizeof(array_holder) + <wrapped>` silently produced
    // a much smaller total on 64-bit and satisfied the allocation with
    // a buffer far too small for the array's advertised size. Writes
    // past the true end corrupted the heap; reads returned garbage.
    // Symptom that flagged this: `new Long[Int.max]` (16 GB request)
    // succeeded on a 32 GB machine, then any element write past
    // ~512M silently smashed unrelated allocations.
    //
    // Now: promote both operands to size_t so the multiply matches the
    // destination width on every host, and check both the multiply and
    // the subsequent add against `(size_t)-1` (portable SIZE_MAX). On
    // overflow return NULL — the codegen's post-`__create_array` OOM
    // null-check will then throw `OutOfMemoryException`, which matches
    // "we cannot satisfy this allocation" semantically.
    size_t const size_z = (size_t) size;
    size_t const item_size_z = (size_t) item_size;
    if (item_size_z != 0 && size_z > ((size_t)-1 - sizeof(array_holder)) / item_size_z) {
        return NULL;
    }
    size_t extra_size = sizeof(array_holder) + (size_z * item_size_z);
    aobject * array_obj = __allocate_object_with_extra_size_impl(array_class, extra_size, site_class, line_kind);
    if (array_obj == NULL) {
        return NULL;
    }
    array_holder * const holder = (array_holder *) ((char *) array_obj + sizeof(aobject));
    void *array_data = (void *) ((char *) holder + sizeof(array_holder));
    array_obj->object_properties.class_object_properties.object_data.value.custom_value = holder;
    holder->array_data = array_data;
    holder->ctype = ctype;
    holder->item_class = array_class;
    holder->item_size = item_size;
    holder->size = size;
    // The data block is already zero: __allocate_object_with_extra_size
    // callocs (or the fast-lane arena memsets) the whole allocation, so a
    // second memset here only doubled the cost of every array — for large
    // arrays it also touched every page that calloc had left lazily zeroed.
    // The zero-init contract above still holds; it is just not paid twice.
    return array_obj;
}

// The emergency object and message are reserved at startup and retained forever.
aobject * __create_exception(aobject * const message) {
    aobject *ex = __allocate_object(&__exception_class_alias);
    if (ex == NULL) {
        // Allocation of the ordinary Exception object failed. Rather
        // than return NULL (which every caller then dereferences to
        // populate the message), hand back the preallocated OOM
        // singleton. Callers that immediately throw the returned aobject
        // will end up throwing OOM instead of Exception — which is
        // accurate: the reason `message` couldn't be attached is that
        // we're out of memory. `__decrease_reference_count(ex)` in the
        // caller is safe on the immortal singleton — its rc just churns.
        __amlc_oom_fatal(NULL, 0, "creating an exception");
        __oom_begin();
        __increase_reference_count(__oom_singleton); // caller owns the returned reference
        return __oom_singleton;
    }
    function_result ctor = __exception_constructor_alias(ex, message);
    if (ctor.exception != NULL) {
        __decrease_reference_count(ex);
        return ctor.exception;
    }
    function_result init = __exception_init_instance_function_alias((nullable_value){ .value.object_value = ex });
    if (init.exception != NULL) {
        __decrease_reference_count(ex);
        return init.exception;
    }
    return ex;
}

void __throw_simple_exception(const char * const message, const char * const stack_trace_item_text, function_result * const result) {
    aobject * ex_msg = __create_string_constant(message, &__string_class_alias);
    aobject * stit = __create_string_constant(stack_trace_item_text, &__string_class_alias);
    // If either string constant allocation failed, we're out of memory
    // and can't build the intended exception. Fall back to the
    // preallocated OOM singleton and its startup-reserved message buffer. Callers already expect the exception
    // path to run to completion; SIGSEGV'ing the caller because we
    // couldn't attach a stack-trace string is strictly worse.
    if (ex_msg == NULL || stit == NULL) {
        if (ex_msg != NULL) __decrease_reference_count(ex_msg);
        if (stit != NULL) __decrease_reference_count(stit);
        __throw_out_of_memory_exception(result, stack_trace_item_text);
        return;
    }
    aobject * ex = __create_exception(ex_msg);
    // `__create_exception` returns the OOM singleton on allocation
    // failure (see above); throwing it here still runs cleanly through
    // __throw_exception, and the stack-trace item we built stays
    // attached, so users can still see the intended failure site.
    __throw_exception(result, ex, stit);
    __decrease_reference_count(ex_msg); // it's in the exception stack trace list now, we don't need it anymore.
    __decrease_reference_count(stit); // it's in the exception stack trace list now, we don't need it anymore.
    __decrease_reference_count(ex); // safe on the OOM singleton too — its rc just churns.
}

void __throw_simple_exception_copy(const char * const message, const char * const stack_trace_item_text, function_result * const result) {
    // `__create_string` copies `message` into the new String, so callers
    // may pass a stack buffer (snprintf'd path + strerror) safely.
    aobject * ex_msg = __create_string(message, &__string_class_alias);
    aobject * stit = __create_string_constant(stack_trace_item_text, &__string_class_alias);
    if (ex_msg == NULL || stit == NULL) {
        if (ex_msg != NULL) __decrease_reference_count(ex_msg);
        if (stit != NULL) __decrease_reference_count(stit);
        __throw_out_of_memory_exception(result, stack_trace_item_text);
        return;
    }
    aobject * ex = __create_exception(ex_msg);
    __throw_exception(result, ex, stit);
    __decrease_reference_count(ex_msg);
    __decrease_reference_count(stit);
    __decrease_reference_count(ex);
}

// The emergency state lives above the common throw/pass helpers so every
// unwinding entry point can bypass allocating trace operations.
// If startup fails to allocate this singleton the process is already in
// a hopeless memory state; we abort rather than pretend to keep going.
// `__throw_out_of_memory_exception` re-checks the singleton at throw
// time as a belt-and-suspenders in case some caller ends up throwing OOM
// before `__init_oom_singleton` has run.

void __init_oom_singleton(void) {
    if (__oom_singleton != NULL) return;
    aobject *ex = __allocate_object(&__out_of_memory_exception_class_alias);
    __oom_message = __create_string_constant(__oom_details, &__string_class_alias);
    if (ex == NULL || __oom_message == NULL) {
        fprintf(stderr, "AmLang: unable to reserve emergency exception diagnostics; aborting.\n");
        abort();
    }
    // Initialise message and both trace lists while memory is still available.
    // The empty lists make getStackTrace/printWithStackTrace safe; emergency
    // unwind sites go into the bounded message buffer and stderr instead.
    function_result ctor = __exception_constructor_alias(ex, __oom_message);
    function_result init = __exception_init_instance_function_alias((nullable_value){ .value.object_value = ex });
    if (ctor.exception != NULL || init.exception != NULL) {
        fprintf(stderr, "AmLang: unable to initialise emergency exception diagnostics; aborting.\n");
        abort();
    }
    __oom_singleton = ex;
    // Process-global (any isolate may throw it): immortal, so no isolate's
    // end-of-heap release (#447) frees it under another thread.
    __amlc_make_immortal(__oom_message);
    __amlc_make_immortal(ex);
    __oom_report_reserve = malloc(65536);
}

void __throw_index_bounds_site(function_result * const result, void * const site_class, unsigned int line_kind) {
    __throw_simple_exception_site("Array index out of bounds", site_class, line_kind, result);
}

void __throw_negative_size_site(function_result * const result, void * const site_class, unsigned int line_kind) {
    __throw_simple_exception_site("Array size can't be negative", site_class, line_kind, result);
}

// Checked integer division (#427). Built like __create_exception, but as an
// Am.Lang.ArithmeticException so a program can catch exactly that. Returns
// an owned reference, or NULL when out of memory; an exception the
// constructor threw comes back in its place.
static aobject * __create_arithmetic_exception(aobject * const message) {
    aobject * ex = __allocate_object(&__arithmetic_exception_class_alias);
    if (ex == NULL) return NULL;
    function_result ctor = __arithmetic_exception_constructor_alias(ex, message);
    if (ctor.exception == NULL) {
        function_result init = __arithmetic_exception_init_instance_function_alias((nullable_value){ .value.object_value = ex });
        if (init.exception != NULL) ctor.exception = init.exception;
    }
    if (ctor.exception != NULL) {
        __decrease_reference_count(ex);
        return ctor.exception;
    }
    return ex;
}

// v1's form: the site travels packed, as (aclass*, line*8+kind).
void __throw_arithmetic_site(const char * const message, void * const site_class, unsigned int line_kind, function_result * const result) {
    aobject * ex_msg = __create_string_constant(message, &__string_class_alias);
    aobject * ex = ex_msg == NULL ? NULL : __create_arithmetic_exception(ex_msg);
    if (ex == NULL) {
        if (ex_msg != NULL) __decrease_reference_count(ex_msg);
        __throw_out_of_memory_exception_site(result, site_class, line_kind);
        return;
    }
    __throw_exception_site(result, ex, site_class, line_kind);
    __decrease_reference_count(ex_msg);
    __decrease_reference_count(ex);
}

// v2's form: the site is a stack-trace string, as for __throw_simple_exception.
void __throw_arithmetic(const char * const message, const char * const stack_trace_item_text, function_result * const result) {
    aobject * ex_msg = __create_string_constant(message, &__string_class_alias);
    aobject * stit = __create_string_constant(stack_trace_item_text, &__string_class_alias);
    aobject * ex = (ex_msg == NULL || stit == NULL) ? NULL : __create_arithmetic_exception(ex_msg);
    if (ex == NULL) {
        if (ex_msg != NULL) __decrease_reference_count(ex_msg);
        if (stit != NULL) __decrease_reference_count(stit);
        __throw_out_of_memory_exception(result, stack_trace_item_text);
        return;
    }
    __throw_exception(result, ex, stit);
    __decrease_reference_count(ex_msg);
    __decrease_reference_count(stit);
    __decrease_reference_count(ex);
}

void __throw_out_of_memory_exception_site(function_result * const result, void * const site_class, unsigned int line_kind) {
    __amlc_oom_fatal(site_class, line_kind, NULL);   // does not return when the isolate has a jump target
    if (__oom_singleton == NULL) {
        fprintf(stderr, "AmLang: OOM before OutOfMemoryException singleton initialised; aborting (at %s line %u)\n",
                site_class != NULL ? ((aclass *) site_class)->name : "?", line_kind >> 3);
        fflush(stderr);
        abort();
    }
    __oom_begin();
    __throw_exception_site(result, __oom_singleton, site_class, line_kind);
}

void __throw_out_of_memory_exception(function_result * const result, const char * const stack_trace_item_text) {
    __amlc_oom_fatal(NULL, 0, stack_trace_item_text);   // does not return when the isolate has a jump target
    if (__oom_singleton == NULL) {
        fprintf(stderr, "AmLang: OOM before emergency diagnostics initialised (%s)\n",
                stack_trace_item_text ? stack_trace_item_text : "unknown site");
        abort();
    }
    __oom_begin();
    __oom_record(NULL, 0, stack_trace_item_text);
    // No temporary String, List growth, or heap allocation on this path.
    if (result->exception != NULL) __decrease_reference_count(result->exception);
    result->exception = __oom_singleton;
    __increase_reference_count(__oom_singleton);
}

// true meaning: is same class OR descendant
bool is_descendant_of(aclass const * const cls, aclass const * const base) {
    if (cls == base) {
        return true;
    } else {
        if (cls->base) {
            return is_descendant_of(cls->base, base);
        }
    }
    return false;
}

// True if `cls` (or any of its base classes) declares `iface` in its
// `iface_implementations` list. Backs the `x is SomeInterface` codegen
// path where `SomeInterface` is an interface — `is_descendant_of` on
// its own only walks `cls->base`, so it misses ALL interface
// implementations and `x is Iface` always returns false.
//
// Argument order matches `is_descendant_of` at the codegen site so
// both helpers slot into the same emit template: TARGET first (`iface`
// / `base`), CONCRETE-source-class second (`cls`).
//
// Walks the base-class chain because a subclass inherits its parent's
// declared interfaces (`class Sub : Super {}` where `Super : SomeIface`
// still has `Sub is SomeIface == true`). Does NOT recurse through
// interface inheritance (`iface SubIface : SuperIface`) at the entry
// side — the compiler emits `iface_implementations` entries only for
// interfaces the class *directly* declares, so callers should query
// each concrete interface they care about. If we later add compile-
// time expansion of transitive interface implementations into each
// class's `iface_implementations` array, this stays correct without
// changes.
bool implements_interface(aclass const * const iface, aclass const * const cls) {
    aclass const * cur = cls;
    while (cur != NULL) {
        for (unsigned int i = 0; i < cur->iface_implementation_count; i++) {
            if (cur->iface_implementations[i].iface_class == iface) {
                return true;
            }
        }
        cur = cur->base;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Reflection. ClassRef objects are process-global (one per aclass, hung on
// class_ptr->class_ref_singleton) and read from every isolate, so they and
// everything they own - the name string, the PropertyInfo array and its
// entries - are immortal: pinned counts, never released by the isolates,
// freed only by __amlc_reflection_teardown at exit. Creation happens under
// the global lock, and never inside a fast-lane arena.
// ---------------------------------------------------------------------------

static aclass * __amlc_reflected_first = NULL;

typedef struct __amlc_cr_node {
    aobject * ref;
    struct __amlc_cr_node * next;
} __amlc_cr_node;
static __amlc_cr_node * __amlc_cr_list = NULL;

void __amlc_register_reflected(aclass * const cls) {
    cls->reflected_next = __amlc_reflected_first;
    __amlc_reflected_first = cls;
}

aclass * __amlc_find_reflected_class(const char * const name) {
    for (aclass * c = __amlc_reflected_first; c != NULL; c = c->reflected_next) {
        if (strcmp(c->name, name) == 0) return c;
    }
    return NULL;
}

void __amlc_make_immortal(aobject * const obj) {
    // Process-global from here on: off the creating isolate's list, so no
    // isolate's release (#447) or list surgery touches it. Called by the
    // creating isolate right after the allocation.
    if (!obj->immortal) __amlc_heap_unlink(__amlc_isolate(), obj);
    obj->immortal = true;
    obj->reference_count = 0x40000000;
}

aobject * __amlc_allocate_immortal(aclass * const cls, size_t extra_size) {
    aisolate * const iso = __amlc_isolate();
    int const saved_depth = iso->fast_depth;
    iso->fast_depth = 0;   // never from an arena: the object outlives every fast block
    aobject * obj = extra_size > 0 ? __allocate_object_with_extra_size(cls, extra_size) : __allocate_object(cls);
    iso->fast_depth = saved_depth;
    if (obj != NULL) __amlc_make_immortal(obj);
    return obj;
}

aobject * __amlc_class_ref(aclass * const cls) {
    if (cls->class_ref_singleton != NULL) return cls->class_ref_singleton;
    __amlc_global_lock();
    if (cls->class_ref_singleton == NULL) {
        aobject * ref = __amlc_allocate_immortal(&__class_ref_class_alias, 0);
        if (ref != NULL) {
            ref->object_properties.class_object_properties.object_data.value.custom_value = cls;
            aobject * name = __create_string_constant(cls->name, &__string_class_alias);
            if (name != NULL) {
                __amlc_make_immortal(name);
                __set_property(ref, Am_Lang_ClassRef_P_className, (nullable_value) { .flags = 0, .value.object_value = name });
            }
            __set_property(ref, Am_Lang_ClassRef_P_reflected, (nullable_value) { .flags = PRIMITIVE_BOOL, .value.bool_value = cls->reflect != NULL });
            __amlc_cr_node * node = (__amlc_cr_node *) malloc(sizeof(__amlc_cr_node));
            if (node != NULL) {
                node->ref = ref;
                node->next = __amlc_cr_list;
                __amlc_cr_list = node;
            }
            cls->class_ref_singleton = ref;
        }
    }
    __amlc_global_unlock();
    return cls->class_ref_singleton;
}

// Frees an immortal object: the pinned count becomes a real one and drops.
// Children it holds are immortal too (their property counts were never
// taken), so each is freed on its own by the caller.
static void __amlc_free_immortal(aobject * const obj) {
    if (obj == NULL) return;
    obj->reference_count = 1;
    __decrease_reference_count(obj);
}

void __amlc_reflection_teardown(void) {
    __amlc_cr_node * node = __amlc_cr_list;
    __amlc_cr_list = NULL;
    while (node != NULL) {
        aobject * const ref = node->ref;
        aclass * const cls = (aclass *) ref->object_properties.class_object_properties.object_data.value.custom_value;
        // Capture every child before any free: freeing a parent frees the
        // memory its slots live in.
        aobject * const className = ref->object_properties.class_object_properties.properties[Am_Lang_ClassRef_P_className].nullable_value.value.object_value;
        aobject * const props = ref->object_properties.class_object_properties.properties[Am_Lang_ClassRef_P_properties].nullable_value.value.object_value;
        // Parent before child (#1208): __amlc_free_immortal runs the object's
        // release hook and edge drop, and both read every held child's
        // immortal flag. The old order freed the children first, so the
        // parent's drop read freed memory (ASAN: heap-use-after-free in
        // __decrease_property_reference_count). Immortal children are never
        // property-counted, so a parent freed while its children are alive
        // just sees them and early-returns; each child is still freed
        // explicitly below.
        __amlc_free_immortal(ref);
        if (cls != NULL) cls->class_ref_singleton = NULL;
        if (props != NULL) {
            array_holder * const ah = (array_holder *) ((char *) props + sizeof(aobject));
            aobject ** const items = (aobject **) ah->array_data;
            for (unsigned int i = 0; i < ah->size; i++) {
                aobject * const pi = items[i];
                if (pi == NULL) continue;
                // NULL the item first: the array's own release hook
                // (Am_Lang_Array__native_release_0) walks the elements when
                // props is freed below and must not read a freed pi.
                items[i] = NULL;
                aobject * const pname = pi->object_properties.class_object_properties.properties[Am_Lang_PropertyInfo_P_name].nullable_value.value.object_value;
                __amlc_free_immortal(pi);
                __amlc_free_immortal(pname);
            }
            __amlc_free_immortal(props);
        }
        __amlc_free_immortal(className);
        __amlc_cr_node * const next = node->next;
        free(node);
        node = next;
    }
}

aclass * const get_class_from_any(nullable_value const value) {
    ctype type =__value_flags_to_ctype(value.flags);

    switch(type) {
        case char_type:
            return &Am_Lang_Byte;
        case short_type:
            return &Am_Lang_Short;
        case int_type:
            return &Am_Lang_Int;
        case long_type:
            return &Am_Lang_Long;
#ifdef FEATURE_FLOATING_POINT
        case float_type:
            return &Am_Lang_Float;
        case double_type:
            return &Am_Lang_Double;
#endif
        case bool_type:
            return &Am_Lang_Bool;
        case uchar_type:
            return &Am_Lang_UByte;
        case ushort_type:
            return &Am_Lang_UShort;
        case uint_type:
            return &Am_Lang_UInt;
        case ulong_type:
            return &Am_Lang_ULong;
        case object_type:
            return value.value.object_value->class_ptr;
        default:
            return &Am_Lang_Any;

    }

/*
    if (flag & PRIMITIVE_LONG == PRIMITIVE_LONG) {
        return &Am_Lang_Long;
    } else if (flag & PRIMITIVE_INT == PRIMITIVE_INT) {
        return &Am_Lang_Int;
    } else if (flag & PRIMITIVE_SHORT == PRIMITIVE_SHORT) {
        return &Am_Lang_Short;
    } else if (flag & PRIMITIVE_BYTE == PRIMITIVE_BYTE) {
        return &Am_Lang_Byte;
    } else if (flag & PRIMITIVE_BOOL == PRIMITIVE_BOOL) {
        return &Am_Lang_Bool;
//    } else if (flag & PRIMITIVE_FLOAT == PRIMITIVE_FLOAT) {
//        return &Am_Lang_Float;
//    } else if (flag & PRIMITIVE_DOUBLE == PRIMITIVE_DOUBLE) {
//        return &Am_Lang_Double;
    } else if (flag & PRIMITIVE_UBYTE == PRIMITIVE_UBYTE) {
        return &Am_Lang_UByte;
    } else if (flag & PRIMITIVE_USHORT == PRIMITIVE_USHORT) {
        return &Am_Lang_UShort;
    } else if (flag & PRIMITIVE_UINT == PRIMITIVE_UINT) {
        return &Am_Lang_UInt;
    } else if (flag & PRIMITIVE_ULONG == PRIMITIVE_ULONG) {
        return &Am_Lang_ULong;
    } else if (flag == 0) {
        return value.value.object_value->class_ptr;
    } else {
        #ifdef DEBUG
        printf("Unknown type %d\n", flag);
        #endif
        return NULL;
    }
        */
}

aobject * __concatenate_strings(int count, ...) {
    va_list args;
    va_list args_copy;
    size_t total_length;
    aobject* result_obj;
    string_holder* result_holder;
    char* result_str;
    size_t offset;
    int i;
    
    va_start(args, count);
    
    /* Calculate total length needed */
    total_length = 0;
    va_copy(args_copy, args);
    
    for (i = 0; i < count; i++) {
        aobject* str_obj = va_arg(args_copy, aobject*);
        if (str_obj != NULL) {
            string_holder* holder = (string_holder*)str_obj->object_properties.class_object_properties.object_data.value.custom_value;
            if (holder != NULL) {
                total_length += holder->length;
            }
        }
    }
    va_end(args_copy);
    
    /* Allocate new string object with extra space for the concatenated string */
    result_obj = __allocate_object_with_extra_size(&__string_class_alias, sizeof(string_holder) + total_length + 1);
    if (result_obj == NULL) {
        va_end(args);
        __amlc_oom_fatal(NULL, 0, "in a string template");
        return NULL;
    }
    
    /* Set up the string holder */
    result_holder = (string_holder*)((char *) result_obj + sizeof(aobject));
    result_str = (char*)((char *) result_holder + sizeof(string_holder));
    result_obj->object_properties.class_object_properties.object_data.value.custom_value = result_holder;
    
    /* Copy each part at a running offset by its byte length (#468): strcat cut
       a part at its first NUL while total_length counted all of it, leaving
       uninitialised bytes, and rescanned the result for every part. */
    offset = 0;
    for (i = 0; i < count; i++) {
        aobject* str_obj = va_arg(args, aobject*);
        if (str_obj != NULL) {
            string_holder* holder = (string_holder*)str_obj->object_properties.class_object_properties.object_data.value.custom_value;
            if (holder != NULL && holder->string_value != NULL && holder->length > 0) {
                memcpy(result_str + offset, holder->string_value, holder->length);
                offset += holder->length;
            }
        }
    }
    va_end(args);
    result_str[offset] = '\0';
    total_length = offset;
    
    /* Set up the string holder fields */
    result_holder->is_string_constant = 0; /* false */
    result_holder->length = total_length;
    result_holder->string_value = result_str;
    result_holder->hash = __string_hash_and_units(result_str, (unsigned int) total_length,
                                                  &result_holder->char_length);
    
    return result_obj;
}

// ===========================================================================
// Isolates — share-nothing threads. Platform layer first, then the
// portable lifecycle, then messaging (deep copy + mailbox).
// ===========================================================================

// ---- stdout lock (see core.h) ----------------------------------------------
#ifdef AMLC_AMIGA_FAMILY
static struct SignalSemaphore __amlc_stdout_semaphore;
static bool __amlc_stdout_semaphore_ready = false;

static void __amlc_stdout_lock_init(void) {
    if (!__amlc_stdout_semaphore_ready) {
        Forbid();
        if (!__amlc_stdout_semaphore_ready) {
            InitSemaphore(&__amlc_stdout_semaphore);
            __amlc_stdout_semaphore_ready = true;
        }
        Permit();
    }
}

void __amlc_stdout_lock(void) {
    __amlc_stdout_lock_init();
    ObtainSemaphore(&__amlc_stdout_semaphore);
}

void __amlc_stdout_unlock(void) {
    ReleaseSemaphore(&__amlc_stdout_semaphore);
}

// For messages on the way out: a thread that is stuck may hold the lock, so
// wait a second at most and print anyway.
static bool __amlc_stdout_try_lock(void) {
    __amlc_stdout_lock_init();
    for (int i = 0; i < 20; i++) {
        if (AttemptSemaphore(&__amlc_stdout_semaphore)) return true;
        Delay(3);
    }
    return false;
}

// Called in Forbid, after RemTask(task): it may have held the lock or waited
// for it. Its request is on its stack, which is no longer there.
static void __amlc_stdout_forget_task(struct Task * const task) {
    if (!__amlc_stdout_semaphore_ready) return;
    if (__amlc_stdout_semaphore.ss_Owner == task) {
        InitSemaphore(&__amlc_stdout_semaphore);
        return;
    }
    struct Node * node = (struct Node *) __amlc_stdout_semaphore.ss_WaitQueue.mlh_Head;
    while (node->ln_Succ != NULL) {
        struct Node * const next = node->ln_Succ;
        if (((struct SemaphoreRequest *) node)->sr_Waiter == task) {
            Remove(node);
            __amlc_stdout_semaphore.ss_QueueCount--;
        }
        node = next;
    }
}

#ifdef TRACKOBJECTS
#undef printf
int __amlc_locked_printf(const char * const format, ...) {
    va_list args;
    __amlc_stdout_lock();
    va_start(args, format);
    int const written = vprintf(format, args);
    va_end(args);
    __amlc_stdout_unlock();
    return written;
}
#define printf(...) __amlc_locked_printf(__VA_ARGS__)
#endif
#else
#define __amlc_stdout_try_lock() false
#endif

// ---- stdout hold (see core.h) ----------------------------------------------
static int    __amlc_hold_depth = 0;
static char  *__amlc_hold_buf = NULL;
static size_t __amlc_hold_len = 0, __amlc_hold_cap = 0;

void __amlc_stdout_hold(void) {
    __amlc_stdout_lock();
    fflush(stdout);           // empty stdio while the OS can still take it
    __amlc_hold_depth++;
    __amlc_stdout_unlock();
}

int __amlc_stdout_is_held(void) { return __amlc_hold_depth > 0; }

int __amlc_stdout_held_write(const char *text, size_t n) {
    if (__amlc_hold_depth <= 0) return 0;
    if (__amlc_hold_len + n > __amlc_hold_cap) {
        size_t cap = __amlc_hold_cap ? __amlc_hold_cap * 2 : 16384;
        while (cap < __amlc_hold_len + n) cap *= 2;
        char *nb = (char *) realloc(__amlc_hold_buf, cap);
        if (nb == NULL) return 1;   // out of memory: drop the text, never block
        __amlc_hold_buf = nb;
        __amlc_hold_cap = cap;
    }
    memcpy(__amlc_hold_buf + __amlc_hold_len, text, n);
    __amlc_hold_len += n;
    return 1;
}

#ifdef TRACKOBJECTS
// Compare and consume the captured test output before release flushes it.
bool __amlc_test_stdout_matches(const unsigned char *expected, size_t length) {
    bool matches = __amlc_hold_len == length && memcmp(__amlc_hold_buf, expected, length) == 0;
    __amlc_hold_len = 0;
    return matches;
}
#endif

void __amlc_stdout_release(void) {
    __amlc_stdout_lock();
    if (__amlc_hold_depth > 0 && --__amlc_hold_depth == 0) {
        if (__amlc_hold_len > 0) fwrite(__amlc_hold_buf, 1, __amlc_hold_len, stdout);
        fflush(stdout);
        free(__amlc_hold_buf);
        __amlc_hold_buf = NULL;
        __amlc_hold_len = __amlc_hold_cap = 0;
    }
    __amlc_stdout_unlock();
}

// ---- global lock ----------------------------------------------------------
#ifdef AMLC_AMIGA_FAMILY
void __amlc_global_lock(void)   { Forbid(); }
void __amlc_global_unlock(void) { Permit(); }
#else
static pthread_mutex_t __amlc_global_mutex = PTHREAD_MUTEX_INITIALIZER;
// Which isolate holds the lock: an allocation that fails while its own
// thread holds it must not longjmp out (the lock would stay taken).
static volatile bool __amlc_global_held = false;
static pthread_t __amlc_global_holder;
// holder is written before held (with a barrier), and read after it, so a
// thread that sees held never pairs it with a stale holder.
static void __amlc_global_mark_held(void) { __amlc_global_holder = pthread_self(); __sync_synchronize(); __amlc_global_held = true; }
void __amlc_global_lock(void)   { pthread_mutex_lock(&__amlc_global_mutex); __amlc_global_mark_held(); }
void __amlc_global_unlock(void) { __amlc_global_held = false; pthread_mutex_unlock(&__amlc_global_mutex); }
#endif
// A condition on the global lock, broadcast whenever an isolate is done or a
// shutdown is requested (joiners wait on it). Initialised at boot. The Amiga
// family polls instead.
#ifdef AMLC_AMIGA_FAMILY
static void __amlc_global_broadcast(void) { }
#else
static pthread_cond_t __amlc_global_cond;
static bool __amlc_global_cond_ready = false;
static void __amlc_global_broadcast(void) { if (__amlc_global_cond_ready) pthread_cond_broadcast(&__amlc_global_cond); }
#endif

// ---- current-isolate binding ----------------------------------------------
#if defined(AM_PLATFORM_NINTENDO_PPC)
// GameCube/Wii: libogc2 gives threads no storage of their own -- __thread
// and even pthread keys come out shared (one r2 TLS block for all) -- so
// keep a small table keyed by the libogc thread handle. A program has a
// handful of threads; a short scan per lookup is cheap.
#include <ogc/lwp.h>
#define AMLC_NINTENDO_MAX_THREADS 64
static lwp_t     __amlc_iso_thread[AMLC_NINTENDO_MAX_THREADS];
static aisolate *__amlc_iso_value[AMLC_NINTENDO_MAX_THREADS];
static int       __amlc_iso_used = 0;
aisolate * __amlc_isolate_current(void) {
    lwp_t self = LWP_GetSelf();
    for (int i = 0; i < __amlc_iso_used; i++) {
        if (__amlc_iso_thread[i] == self) return __amlc_iso_value[i];
    }
    return NULL;
}
static void __amlc_bind_isolate(aisolate * const iso) {
    lwp_t self = LWP_GetSelf();
    __amlc_global_lock();
    int slot = -1;
    for (int i = 0; i < __amlc_iso_used; i++) {
        if (__amlc_iso_thread[i] == self) { slot = i; break; }
    }
    if (slot < 0) {
        // Reuse a slot an ended thread unbound (NULL), else append.
        for (int i = 0; i < __amlc_iso_used; i++) {
            if (__amlc_iso_value[i] == NULL) { slot = i; break; }
        }
    }
    if (slot < 0 && __amlc_iso_used < AMLC_NINTENDO_MAX_THREADS) slot = __amlc_iso_used++;
    if (slot >= 0) {
        __amlc_iso_thread[slot] = self;
        __amlc_iso_value[slot] = iso;
    }
    __amlc_global_unlock();
}
#elif defined(AM_PLATFORM_XENON)
// Xbox 360 (libxenon): a thread IS one of the six hardware threads (see
// xenon/pthread.h), so the isolate table is indexed by the hardware thread
// id itself -- one array load, no TLS needed (there is none to speak of).
static aisolate * volatile __amlc_iso_by_hwthread[AM_XENON_HW_THREADS];
aisolate * __amlc_isolate_current(void) { return __amlc_iso_by_hwthread[am_xenon_thread_id()]; }
static void __amlc_bind_isolate(aisolate * const iso) { __amlc_iso_by_hwthread[am_xenon_thread_id()] = iso; }
#elif defined(__AROS__) || defined(AM_PLATFORM_PS3) || defined(AM_PLATFORM_MACOS9) || defined(AM_PLATFORM_FOCOS)
// (focOS: the focos pthread shim keys data by Exec task.)
// (Classic Mac OS: the macos9-ppc pthread shim keys data by Thread Manager thread.)
// (PS3: PSL1GHT's pthread keys, rather than relying on __thread on lv2.)
static pthread_key_t  __amlc_iso_key;
static pthread_once_t __amlc_iso_key_once = PTHREAD_ONCE_INIT;
static void __amlc_make_iso_key(void) { pthread_key_create(&__amlc_iso_key, NULL); }
aisolate * __amlc_isolate_current(void) {
    pthread_once(&__amlc_iso_key_once, __amlc_make_iso_key);
    return (aisolate *) pthread_getspecific(__amlc_iso_key);
}
static void __amlc_bind_isolate(aisolate * const iso) {
    pthread_once(&__amlc_iso_key_once, __amlc_make_iso_key);
    pthread_setspecific(__amlc_iso_key, iso);
}
#elif defined(__WARPOS__)
aisolate * __amlc_isolate_current(void) { return (aisolate *) wos_thread_self()->userdata; }
static void __amlc_bind_isolate(aisolate * const iso) { wos_thread_self()->userdata = (void *) iso; }
#elif defined(AMLC_AMIGA_FAMILY)
aisolate * __amlc_isolate_current(void) { return (aisolate *) FindTask(NULL)->tc_UserData; }
static void __amlc_bind_isolate(aisolate * const iso) { FindTask(NULL)->tc_UserData = (APTR) iso; }
#else
__thread aisolate * __amlc_tls_isolate = NULL;
static void __amlc_bind_isolate(aisolate * const iso) { __amlc_tls_isolate = iso; }
#endif
aisolate * __amlc_main_isolate_ptr = NULL;
int __amlc_isolate_count = 1;
void __amlc_isolate_count_inc(void) { __amlc_global_lock(); __amlc_isolate_count++; __amlc_global_unlock(); }
void __amlc_isolate_count_dec(void) { __amlc_global_lock(); __amlc_isolate_count--; __amlc_global_broadcast(); __amlc_global_unlock(); }

// #1446 (review 1): a raw Thread still running when main returns used to
// crash the exit — the teardown after the #runOnExit hooks releases the
// PROCESS-GLOBAL string constants, the class annotation and reflection
// objects and the static properties while the worker is still reading them
// (ASan: heap-use-after-free in the worker's String.length, freed by main's
// __deallocate_object; plain builds: SEGV on the NULLed constant).
// TaskScheduler's runners are joined by its #runOnExit stopAll hook; raw
// threads had no such join. The first fix waited here for every worker's
// last runtime action — which hung the exit forever when a worker never
// returns (review 1: an ordinary background loop must not hold the process).
// The decision now: main ends promptly with its own exit code whether or
// not workers are still running; when they are, the teardown that frees or
// NULLs process-global state is SKIPPED (the OS reclaims it at process
// exit) and only the flush and the exit run. When no worker is alive the
// full teardown runs as before, so the #1442 leak-free exit stays.
//
// The check is on __amlc_isolate_count, not on the live-isolate list: the
// count is raised under the global lock before a worker thread is created
// and lowered under the same lock by the worker's last runtime action (and
// by a failed create), so reading it under that lock cannot race a worker
// ending or starting — count > 1 means a worker may still run (skip), and
// count == 1 means no thread will touch program state again (full teardown
// is safe). A worker isolate's own teardown never skips: the caller is not
// the main isolate. Residual, pre-existing on compiler-next too: a release
// hook that starts a raw thread during the teardown itself can still race
// the frees that follow it; the generated guards before the constant
// cleanup narrow that window but do not close it.
static aisolate * __amlc_main_isolate;   // defined with the isolate registry below
bool __amlc_exit_teardown_pending(void) {
    if (__amlc_isolate() != __amlc_main_isolate) return false;   // a worker's own teardown never skips
    __amlc_global_lock();
    int const n = __amlc_isolate_count;
    __amlc_global_unlock();
    return n > 1;
}

// ---- mailbox --------------------------------------------------------------
// A FIFO of amessage owned by one isolate. Any isolate may post; only the
// owner takes. Amiga: the queue is edited under Forbid and the owner sleeps
// in Wait() on a signal it allocated when it entered — a post that lands
// between the owner's empty-check and its Wait is not lost because Exec
// signals are sticky. POSIX: mutex + condvar.
struct _amailbox {
    amessage * head;
    amessage * tail;
    bool closed;
#ifdef AMLC_AMIGA_FAMILY
    struct Task * owner;
    ULONG sigmask;
#else
    pthread_mutex_t lock;
    pthread_cond_t cond;
#endif
};

static amailbox * __amlc_mailbox_create(void) {
    amailbox * mb = (amailbox *) calloc(1, sizeof(amailbox));
    if (mb == NULL) return NULL;
#ifndef AMLC_AMIGA_FAMILY
    pthread_mutex_init(&mb->lock, NULL);
    pthread_cond_init(&mb->cond, NULL);
#endif
    return mb;
}

// Called by the owning thread once it runs as this isolate.
static void __amlc_mailbox_bind(amailbox * const mb) {
#ifdef AMLC_AMIGA_FAMILY
    BYTE bit = AllocSignal(-1);
    Forbid();
    mb->owner = FindTask(NULL);
    mb->sigmask = (bit >= 0) ? (1UL << bit) : 0;
    Permit();
#else
    (void) mb;
#endif
}

static bool __amlc_mailbox_post(amailbox * const mb, amessage * const msg) {
    msg->next = NULL;
#ifdef AMLC_AMIGA_FAMILY
    Forbid();
    if (mb->closed) { Permit(); return false; }
    if (mb->tail != NULL) mb->tail->next = msg; else mb->head = msg;
    mb->tail = msg;
    struct Task * owner = mb->owner;
    ULONG mask = mb->sigmask;
    // Signal before Permit: once Permit runs, the owner can close its
    // mailbox and exit, and a Signal after that writes into a freed Task.
    if (owner != NULL && mask != 0) Signal(owner, mask);
    Permit();
    return true;
#else
    pthread_mutex_lock(&mb->lock);
    if (mb->closed) { pthread_mutex_unlock(&mb->lock); return false; }
    if (mb->tail != NULL) mb->tail->next = msg; else mb->head = msg;
    mb->tail = msg;
    pthread_cond_signal(&mb->cond);
    pthread_mutex_unlock(&mb->lock);
    return true;
#endif
}

static amessage * __amlc_mailbox_pop_locked(amailbox * const mb) {
    amessage * m = mb->head;
    if (m != NULL) {
        mb->head = m->next;
        if (mb->head == NULL) mb->tail = NULL;
        m->next = NULL;
    }
    return m;
}

static amessage * __amlc_mailbox_take(amailbox * const mb, bool const wait) {
#ifdef AMLC_AMIGA_FAMILY
    for (;;) {
        Forbid();
        amessage * m = __amlc_mailbox_pop_locked(mb);
        bool closed = mb->closed;
        ULONG mask = mb->sigmask;
        Permit();
        if (m != NULL || !wait || closed || mask == 0) return m;
        if (__amlc_should_stop()) return NULL;
        Wait(mask);
    }
#else
    pthread_mutex_lock(&mb->lock);
    while (wait && mb->head == NULL && !mb->closed && !__amlc_should_stop()) {
        pthread_cond_wait(&mb->cond, &mb->lock);
    }
    amessage * m = __amlc_mailbox_pop_locked(mb);
    pthread_mutex_unlock(&mb->lock);
    return m;
#endif
}

static void __amlc_mailbox_close(amailbox * const mb) {
#ifdef AMLC_AMIGA_FAMILY
    Forbid();
    mb->closed = true;
    ULONG mask = mb->sigmask;
    mb->owner = NULL;
    mb->sigmask = 0;
    Permit();
    if (mask != 0) {
        // Free the signal bit from the owning task (we are it).
        BYTE bit = 0;
        while (((1UL << bit) & mask) == 0) bit++;
        FreeSignal(bit);
    }
#else
    pthread_mutex_lock(&mb->lock);
    mb->closed = true;
    pthread_cond_broadcast(&mb->cond);
    pthread_mutex_unlock(&mb->lock);
#endif
}

static void __amlc_mailbox_destroy(amailbox * const mb) {
    if (mb == NULL) return;
#ifndef AMLC_AMIGA_FAMILY
    pthread_mutex_destroy(&mb->lock);
    pthread_cond_destroy(&mb->cond);
#endif
    free(mb);
}

// ---- fast-lane arenas -----------------------------------------------------
// A bump allocator for `fast { ... }` blocks. Each object carries a pointer
// to its arena in the word just before the aobject; death decrements the
// arena's live count and an arena at zero is reset in place. Arenas never
// move objects, so every raw pointer a native holds stays valid.
static aarena * __amlc_arena_new(aisolate * const iso) {
    aarena * a = iso->free_arenas;
    if (a != NULL) {
        iso->free_arenas = a->next_free;
        iso->free_arena_count--;
        a->next_free = NULL;
        a->used = 0;
        return a;
    }
    a = (aarena *) malloc(sizeof(aarena) + AMLC_ARENA_SIZE + AMLC_ARENA_ALIGN);
    if (a == NULL) return NULL;
    a->data = (char *) AMLC_ARENA_ROUND((size_t) ((char *) a + sizeof(aarena)));
    a->capacity = AMLC_ARENA_SIZE;
    a->used = 0;
    a->live = 0;
    a->next_free = NULL;
    a->next = iso->arenas;
    a->prev = NULL;
    if (iso->arenas != NULL) iso->arenas->prev = a;
    iso->arenas = a;
    return a;
}

aobject * __amlc_arena_allocate(aisolate * const iso, size_t const size) {
    size_t const slot = AMLC_ARENA_ROUND(sizeof(aarena *)) + AMLC_ARENA_ROUND(size);
    if (slot > AMLC_ARENA_SIZE) {
        return NULL;    // too big for an arena: the caller callocs it
    }
    aarena * a = iso->arena;
    if (a == NULL || a->used + slot > a->capacity) {
        a = __amlc_arena_new(iso);
        if (a == NULL) return NULL;
        iso->arena = a;
    }
    char * base = a->data + a->used;
    a->used += slot;
    a->live++;
    aobject * obj = (aobject *) (base + AMLC_ARENA_ROUND(sizeof(aarena *)));
    ((aarena **) obj)[-1] = a;
    memset(obj, 0, size);
    return obj;
}

void __amlc_arena_recycle(aisolate * const iso, aarena * const a) {
    a->used = 0;
    if (a == iso->arena) {
        return;                 // stays current, refills from the start
    }
    if (iso->free_arena_count < AMLC_ARENA_KEEP_FREE) {
        a->next_free = iso->free_arenas;
        iso->free_arenas = a;
        iso->free_arena_count++;
        return;
    }
    // Above the keep limit: hand it back. O(1) unlink — walking `arenas` from
    // the head cost a scan per freed arena, which bites once a program holds
    // hundreds of them.
    if (a->prev != NULL) a->prev->next = a->next; else iso->arenas = a->next;
    if (a->next != NULL) a->next->prev = a->prev;
    free(a);
}

void __amlc_free_object_in(aisolate * const iso, aobject * const obj) {
    if (!obj->chunked) {
        free(obj);
        return;
    }
    aarena * a = ((aarena **) obj)[-1];
    if (--a->live == 0) {
        __amlc_arena_recycle(iso, a);
    }
}

void __amlc_free_object(aobject * const obj) {
    __amlc_free_object_in(__amlc_isolate(), obj);
}

void __amlc_arenas_free_all(aisolate * const iso) {
    aarena * a = iso->arenas;
    while (a != NULL) {
        aarena * next = a->next;
        free(a);
        a = next;
    }
    iso->arenas = NULL;
    iso->arena = NULL;
    iso->free_arenas = NULL;
    iso->free_arena_count = 0;
}

// ---- isolate lifecycle ----------------------------------------------------
static aisolate * __amlc_main_isolate = NULL;
static aisolate * __amlc_live_isolates = NULL;   // every isolate not yet freed (global lock)

static void __amlc_isolate_alloc_statics(aisolate * const iso) {
    free(iso->statics);
    iso->statics_count = __amlc_static_slot_count;
    iso->statics = (property *) calloc(iso->statics_count > 0 ? iso->statics_count : 1, sizeof(property));
    if (iso->statics == NULL) {
        fprintf(stderr, "AmLang: out of memory creating an isolate\n");
        abort();
    }
}

#if defined(AMLC_AMIGA_FAMILY)
// The size of the calling task's stack, in bytes.
static unsigned long __amlc_stack_size(void) {
    unsigned long have = 0;
#if defined(__MORPHOS__)
    // A native PPC task runs on its PPC stack, not the 68k one in tc_SP*.
    NewGetTaskAttrsA(NULL, &have, sizeof(have), TASKINFOTYPE_STACKSIZE, NULL);
#elif defined(__WARPOS__)
    // The thread's PPC stack; the 68k task's stack only carries the OS calls.
    have = wos_stack_size();
#else
    struct Task * self = FindTask(NULL);
    have = (unsigned long) ((char *) self->tc_SPUpper - (char *) self->tc_SPLower);
#endif
    return have;
}
#endif

// Runs first in main, before the runtime exists: plain C only. Exit code 20 is
// RETURN_FAIL, which stops a script at the default FailAt. stdout, because the
// OS 3 Shell cannot redirect stderr.
void __amlc_require_stack(unsigned long required) {
#if defined(AMLC_AMIGA_FAMILY)
    unsigned long have = __amlc_stack_size();
    if (have < required) {
#if defined(__MORPHOS__)
        // The Shell's Stack does not size a PowerPC program's stack: it is
        // fixed when the program is built (__stack in morphos-ppc/morphos.c,
        // from requiredStack), so only a rebuild can help (#904).
        printf("This program needs a stack of at least %lu bytes but has %lu. It was built without its requiredStack; rebuild it with amlc 0.18.0 or later.\n", required, have);
#else
        printf("This program needs a stack of at least %lu bytes but has %lu. Use: Stack %lu\n", required, have, required);
#endif
        exit(20);
    }
#else
    (void) required;
#endif
}

// Stack for a new thread. Amiga family: as big as the CREATING thread's own,
// never below 100 KB -- AmLang's call depth needs real stack, and an overflow
// there is silent. A flat 4 MB per thread was a lot of a 68k's memory.
// Elsewhere: 4 MB, as before.
#define AMLC_MIN_THREAD_STACK (100 * 1024)
static unsigned int __amlc_thread_stack_size(void) {
#if defined(AMLC_AMIGA_FAMILY)
    unsigned long have = __amlc_stack_size();
    unsigned long creator = have;
    if (have < AMLC_MIN_THREAD_STACK) have = AMLC_MIN_THREAD_STACK;
    // Diagnostics: AMLC_TRACE_STACK set -> print the creating task's stack
    // and what the new thread gets.
    if (getenv("AMLC_TRACE_STACK") != NULL) {
        printf("[stack] creator task %p has %lu bytes, new thread gets %lu\n", (void *) FindTask(NULL), creator, have);
        fflush(stdout);
    }
    return (unsigned int) have;
#else
    return 4000 * 1024;
#endif
}

static aisolate * __amlc_isolate_alloc(void) {
    aisolate * iso = (aisolate *) calloc(1, sizeof(aisolate));
    if (iso == NULL) {
        fprintf(stderr, "AmLang: out of memory creating an isolate\n");
        abort();
    }
    iso->mailbox = __amlc_mailbox_create();
    if (iso->mailbox == NULL) {
        fprintf(stderr, "AmLang: out of memory creating an isolate\n");
        abort();
    }
    iso->handle_count = 1;
    iso->stack_size = __amlc_thread_stack_size();
    iso->fail_alloc_after = -1;
    __amlc_global_lock();
    iso->live_next = __amlc_live_isolates;
    __amlc_live_isolates = iso;
    __amlc_global_unlock();
    return iso;
}

// The main isolate exists before any class has registered (string constants
// and annotations allocate during startup), so its statics are sized here,
// once the generated startup has run every __register_class.
void __amlc_isolate_statics_ready(void) {
    __amlc_isolate_alloc_statics(__amlc_isolate());
}

void __amlc_isolate_enter(aisolate * const iso) {
    __amlc_bind_isolate(iso);
    __amlc_mailbox_bind(iso->mailbox);
    iso->started = true;
}

#ifdef AMLC_AMIGA_FAMILY
// The signal bit main's mailbox took from the main task. Main is the Shell's
// own process (a CLI runs a program in its process), so a bit not freed at
// exit is lost to that Shell for good: after about 15 runs AllocSignal
// failed, the mailbox got no signal and main's Thread.receive() threw "the
// mailbox is closed" at once. Freed by an atexit handler; it touches no
// malloc'd memory, which libnix may already have released.
static BYTE __amlc_main_signal = -1;
static void __amlc_free_main_signal(void) {
    if (__amlc_main_signal >= 0) {
        FreeSignal(__amlc_main_signal);
        __amlc_main_signal = -1;
    }
}
#endif

void __amlc_isolate_boot_main(void) {
#ifndef AMLC_AMIGA_FAMILY
    if (!__amlc_global_cond_ready) {
        pthread_cond_init(&__amlc_global_cond, NULL);
        __amlc_global_cond_ready = true;
    }
#endif
    aisolate * iso = __amlc_isolate_alloc();
    __amlc_main_isolate = iso;
    __amlc_main_isolate_ptr = iso;
    __amlc_isolate_enter(iso);
#ifdef AMLC_AMIGA_FAMILY
    ULONG const mask = iso->mailbox->sigmask;
    if (mask != 0) {
        BYTE bit = 0;
        while (((1UL << bit) & mask) == 0) bit++;
        __amlc_main_signal = bit;
        atexit(__amlc_free_main_signal);
    }
#endif
}

#ifdef AMLC_AMIGA_FAMILY
static void __amlc_reap_isolates(void);
#endif
aisolate * __amlc_isolate_create(void) {
#ifdef AMLC_AMIGA_FAMILY
    __amlc_reap_isolates();
#endif
    aisolate * iso = __amlc_isolate_alloc();
    __amlc_isolate_alloc_statics(iso);
    iso->parent = __amlc_isolate();
    if (iso->parent != NULL) {
        __amlc_isolate_retain(iso->parent);
    }
    return iso;
}

static void __amlc_mark_main_booted(void);
void __amlc_isolate_run_static_inits(void) {
    for (unsigned int i = 0; i < __amlc_static_init_count; i++) {
        function_result r = __amlc_static_init_table[i]();
        if (r.exception != NULL) {
            printf("Exception in a static initializer\n");
            __decrease_reference_count(r.exception);
        }
    }
    __amlc_mark_main_booted();
}

void __amlc_isolate_retain(aisolate * const iso) {
    __amlc_global_lock();
    iso->handle_count++;
    __amlc_global_unlock();
}

static void __amlc_isolate_free(aisolate * const iso) {
    // No handle points here any more and the thread (if it ever ran) is
    // done, so nothing can post or read: drain what is left into the
    // calling isolate and release it there.
    for (;;) {
        amessage * m = __amlc_mailbox_take(iso->mailbox, false);
        if (m == NULL) break;
        __amlc_message_discard(m);
    }
    if (iso->boot != NULL) {
        __amlc_message_discard(iso->boot);
        iso->boot = NULL;
    }
    __amlc_global_lock();
    for (aisolate ** p = &__amlc_live_isolates; *p != NULL; p = &(*p)->live_next) {
        if (*p == iso) { *p = iso->live_next; break; }
    }
    __amlc_global_unlock();
    __amlc_mailbox_destroy(iso->mailbox);
    free(iso->statics);
    free(iso->name);
    free(iso->native);
    free(iso->release_stack);   // #1448 work list
    aisolate * parent = iso->parent;
    free(iso);
    if (parent != NULL) {
        __amlc_isolate_release(parent);
    }
}

void __amlc_isolate_release(aisolate * const iso) {
    __amlc_global_lock();
    int n = --iso->handle_count;
    __amlc_global_unlock();
    if (n == 0) {
        __amlc_isolate_free(iso);
    }
}

void __amlc_isolate_teardown(aisolate * const iso) {
    // Runs on iso's own thread, after the runnable returned. Mirrors the
    // main program's exit sequence for this isolate's heap.
    __amlc_mailbox_close(iso->mailbox);
    for (;;) {
        amessage * m = __amlc_mailbox_take(iso->mailbox, false);
        if (m == NULL) break;
        __amlc_message_discard(m);
    }
    __dereference_static_properties();
    // Frees everything left, including what frames an out-of-memory jump
    // skipped still held (#447); reports leaks under TRACKOBJECTS first.
    __amlc_release_heap();
    free(iso->statics);
    iso->statics = NULL;
    iso->statics_count = 0;
    __amlc_arenas_free_all(iso);
#ifndef AMLC_AMIGA_FAMILY
    __amlc_global_lock();
    iso->done = true;
    __amlc_global_broadcast();   // wakes joiners waiting in __amlc_join_wait_done
    __amlc_global_unlock();
#endif
    // Amiga family: `done` is set by __amlc_isolate_task_exit, the task's
    // very last action (#459).
}

#ifdef AMLC_AMIGA_FAMILY
// The worker task's last action (#459), after every other instruction of
// program code: drop the running task's own handle, lower the isolate count
// and set `done`, all under a Forbid() that is never Permit()ed. The caller
// returns straight to dos.library, whose process exit removes the task, and
// Exec's task removal ends the Forbid. So no other task runs between `done`
// and the moment this task has left the program's code: a join or main's
// shutdown that sees `done` may let main exit and unload the program's
// segments.
//
// Nothing here may Wait() (which would break the Forbid): no free(), since
// libnix's malloc takes a semaphore. When this was the last handle, the
// isolate is left in the live list, done and without handles, and the next
// Thread.start frees it (__amlc_reap_isolates). tc_UserData is cleared so a
// new isolate at the same address is never matched with this task while
// dos.library finishes (__amlc_find_isolate_task).
void __amlc_isolate_task_exit(aisolate * const iso) {
    Forbid();
    iso->handle_count--;
    __amlc_isolate_count--;
    iso->done = true;
    FindTask(NULL)->tc_UserData = NULL;
}

// Frees the isolates whose task has ended (done) and that no handle refers
// to any more: those whose own task dropped the last handle in
// __amlc_isolate_task_exit. Each is unlinked from the live list under the
// lock first, so two callers never free the same one.
static void __amlc_reap_isolates(void) {
    for (;;) {
        aisolate * z = NULL;
        Forbid();
        for (aisolate ** p = &__amlc_live_isolates; *p != NULL; p = &(*p)->live_next) {
            aisolate * const i = *p;
            if (i != __amlc_main_isolate && i->done && i->handle_count == 0) {
                *p = i->live_next;
                z = i;
                break;
            }
        }
        Permit();
        if (z == NULL) break;
        __amlc_isolate_free(z);
    }
}
#endif

// ---- out-of-memory shutdown (#446) ----------------------------------------
// See core.h. Nothing on these paths allocates: the messages go straight to
// the console, the wake-ups are a condvar broadcast or an Exec Signal.
volatile int __amlc_shutdown_requested = 0;
// #449: a fatal out-of-memory fails the process exit status even when it
// happens on a worker AFTER main has started its normal exit sequence —
// main's exit_code local never sees the worker's shutdown request then
// (main does not stop once the shutdown phase has begun, and the request
// only reached the setjmp switch main has already passed). Set under the
// global lock in __amlc_oom_fatal_at; read by the generated startup just
// before it exits. 0 = no override.
volatile int __amlc_exit_status_override = 0;
// 0 running, 1 main is shutting down (exit hooks), 2 out of memory during
// that shutdown: only the sweep, class shutdowns and exit are left.
static volatile int __amlc_shutdown_phase = 0;
// Main has told the other threads to stop and waited for them.
static volatile bool __amlc_workers_stopped = false;
// Main's static initializers have run; before that a jump would land in a
// shutdown of a half-built program, so out of memory just exits.
static volatile bool __amlc_main_booted = false;
// Set when main registers its jump target (only generated startup code
// that renders the setjmp does); workers only arm theirs when it is set, so
// a program without the startup support keeps the old behaviour throughout.
static bool __amlc_oom_fatal_mode = false;
// How long main's out-of-memory shutdown waits for the other threads. The
// Amiga family waits longer (a 68k is slow, and what follows is drastic: the
// threads still running are removed, see __amlc_remove_stuck_workers).
#ifndef AMLC_OOM_JOIN_TIMEOUT_MS
#ifdef AMLC_AMIGA_FAMILY
#define AMLC_OOM_JOIN_TIMEOUT_MS 10000
#else
#define AMLC_OOM_JOIN_TIMEOUT_MS 3000
#endif
#endif
// How long main's NORMAL exit waits for the other threads to stop (#1468)
// before falling back to the #1446 skip. One place for the constant, next
// to the out-of-memory one. A worker that is woken (receive, join) or
// reaches an allocation stops within one 10 ms poll and a sleeping one
// within one slice (50 ms; 100 ms on the Amiga family), so the bound is
// only felt by a worker that never reaches a stop point — where today's
// behavior is an immediate exit. 500 ms keeps that fallback near-prompt
// while leaving ample time for a stopping worker's unwind (its finalizers,
// its heap). The Amiga family waits longer, as in the out-of-memory path:
// its tasks are slower to unwind, and what follows the wait there is
// drastic (a stuck task is removed, see __amlc_remove_stuck_workers).
#ifndef AMLC_EXIT_JOIN_TIMEOUT_MS
#ifdef AMLC_AMIGA_FAMILY
#define AMLC_EXIT_JOIN_TIMEOUT_MS 3000
#else
#define AMLC_EXIT_JOIN_TIMEOUT_MS 500
#endif
#endif

// The console the emergency messages go to: stdout on the Amiga family (the
// OS 3 Shell cannot redirect stderr), stderr elsewhere.
#ifdef AMLC_AMIGA_FAMILY
#define AMLC_OOM_OUT stdout
#else
#define AMLC_OOM_OUT stderr
#endif

static void __amlc_mailbox_wake(amailbox * const mb) {
    if (mb == NULL) return;
#ifdef AMLC_AMIGA_FAMILY
    Forbid();
    struct Task * owner = mb->owner;
    ULONG mask = mb->sigmask;
    // Signal before Permit, as in __amlc_mailbox_post.
    if (owner != NULL && mask != 0) Signal(owner, mask);
    Permit();
#else
    pthread_mutex_lock(&mb->lock);
    pthread_cond_broadcast(&mb->cond);
    pthread_mutex_unlock(&mb->lock);
#endif
}

static bool __amlc_should_stop_iso(aisolate * const iso) {
    if (!__amlc_shutdown_requested || iso == NULL || iso->oom_jump == NULL) return false;
    // #1484: a stop request never cuts a Thread finalizer short — the
    // finalizer phase arms oom_jump only so an out of memory can still jump.
    if (iso->in_finalizer_phase) return false;
    if (iso == __amlc_main_isolate) return __amlc_shutdown_phase == 0;
    return iso->stop_requested;
}

bool __amlc_should_stop(void) {
    return __amlc_shutdown_requested && __amlc_should_stop_iso(__amlc_isolate());
}

#ifdef AMLC_OOM_SHUTDOWN
// Jumps to iso's target. A worker's target is used once: its teardown runs
// with none, so a failure there falls back to the old exception path.
static void __amlc_jump(aisolate * const iso, int const value) {
    jmp_buf * const j = (jmp_buf *) iso->oom_jump;
    if (iso != __amlc_main_isolate) iso->oom_jump = NULL;
    // #1448: a jump out of a release cascade leaves the work list stale —
    // the shutdown that follows may free the stacked objects — so clear it
    // before the longjmp; no later drain may pop a dead pointer.
    while (iso->release_count > 0) {
        iso->release_stack[--iso->release_count]->release_queued = false;
    }
    iso->release_draining = false;
    iso->release_draining_obj = NULL;
    // The skipped frames' scratch/fast blocks and no-jump sections are over.
    iso->fast_depth = 0;
    iso->oom_no_jump = 0;
    longjmp(*j, value);
}
#endif

void __amlc_stop_point_slow(void) {
#ifdef AMLC_OOM_SHUTDOWN
    aisolate * const iso = __amlc_isolate();
    if (__amlc_should_stop_iso(iso)) __amlc_jump(iso, AMLC_JUMP_SHUTDOWN);
#endif
}

bool __amlc_join_give_up(void) {
    AMLC_STOP_POINT();
    // Main's shutdown has already waited for the stopping threads; a join
    // from an exit hook must not wait again for one that never stopped.
    return __amlc_workers_stopped && __amlc_isolate() == __amlc_main_isolate;
}

#ifndef AMLC_AMIGA_FAMILY
bool __amlc_join_wait_done(aisolate * const target) {
    __amlc_global_lock();
    while (!target->done) {
        if (__amlc_shutdown_requested) {
            __amlc_global_unlock();
            if (__amlc_join_give_up()) return target->done;
            __amlc_global_lock();
            if (target->done) break;
        }
        if (__amlc_should_stop()) {   // told to stop between the check above and here
            __amlc_global_unlock();
            AMLC_STOP_POINT();
            return target->done;
        }
        __amlc_global_held = false;
        pthread_cond_wait(&__amlc_global_cond, &__amlc_global_mutex);
        __amlc_global_mark_held();
    }
    __amlc_global_unlock();
    return true;
}
#endif

// A worker asks main to shut down. Called from the worker's out-of-memory
// path, so: no allocation, one lock, one wake-up.
static void __amlc_request_shutdown(void) {
    __amlc_global_lock();
    __amlc_shutdown_requested = 1;
    if (__amlc_main_isolate != NULL) __amlc_mailbox_wake(__amlc_main_isolate->mailbox);
    __amlc_global_broadcast();
    __amlc_global_unlock();
}

static void __amlc_mark_main_booted(void) {
    if (__amlc_isolate() == __amlc_main_isolate) __amlc_main_booted = true;
}

void __amlc_oom_arm_main(void * const jump) {
    __amlc_oom_fatal_mode = true;
    __amlc_isolate()->oom_jump = jump;
}

// Inside the runtime's global lock (or Forbid/Disable on the Amiga family)
// a jump would leave it held, so a failure there returns NULL to its caller
// as before; that caller is runtime code that handles it.
static bool __amlc_in_critical_section(aisolate * const iso) {
#ifdef AMLC_AMIGA_FAMILY
    (void) iso;
    return SysBase->TDNestCnt >= 0 || SysBase->IDNestCnt >= 0;
#else
    (void) iso;
    if (!__amlc_global_held) return false;
    __sync_synchronize();
    return pthread_equal(__amlc_global_holder, pthread_self());
#endif
}

static void __amlc_oom_fatal_at(void * const site_class, unsigned int const line_kind, const char * const text, aclass * const alloc_class);

// Every failed object allocation comes here (generated code and natives
// alike, so a native that would not check NULL never sees one). #448:
// site_class/line_kind are the generated site's packed class and line when
// the call came through a _site entry point, NULL/0 otherwise — the message
// names the site as well as the allocated class then.
static void __amlc_allocation_failed(aisolate * const iso, aclass * const cls, void * const site_class, unsigned int const line_kind) {
    if (iso == NULL) return;
    if (iso->oom_no_jump > 0) { iso->oom_suppressed = true; return; }
    if (__amlc_in_critical_section(iso)) return;
    if (iso->oom_jump == NULL && !__amlc_oom_fatal_mode) return;
    __amlc_oom_fatal_at(site_class, line_kind, NULL, cls);
}

void __amlc_oom_fatal(void * const site_class, unsigned int const line_kind, const char * const text) {
    __amlc_oom_fatal_at(site_class, line_kind, text, NULL);
}

#ifdef AMLC_OOM_SHUTDOWN
static void __amlc_oom_line(const char * const text) {
    bool const locked = __amlc_stdout_try_lock();
    fputs(text, AMLC_OOM_OUT);
    fflush(AMLC_OOM_OUT);
    if (locked) __amlc_stdout_unlock();
}
#endif

static void __amlc_oom_fatal_at(void * const site_class, unsigned int const line_kind, const char * const text, aclass * const alloc_class) {
#ifdef AMLC_OOM_SHUTDOWN
    aisolate * const iso = __amlc_isolate();
    if (iso == NULL || __amlc_in_critical_section(iso)) return;
    // No target (code from a compiler without the setjmp): the caller throws
    // as before. But in a program that has one, code built for it treats
    // allocation as unable to throw, so an exception here (worker teardown,
    // main still booting) would be dropped: exit instead.
    bool const exit_now = __amlc_oom_fatal_mode && (iso->oom_jump == NULL || (iso == __amlc_main_isolate && !__amlc_main_booted));
    if (iso->oom_jump == NULL && !exit_now) return;
    // Breathing room for the shutdown handlers.
    __amlc_global_lock();
    void * reserve = __oom_report_reserve;
    __oom_report_reserve = NULL;
    // #449: any fatal out-of-memory fails the exit status, including one on
    // a worker after main started its normal exit (see the variable).
    __amlc_exit_status_override = AMLC_EXIT_FAIL;
    __amlc_global_unlock();
    free(reserve);
    bool const locked = __amlc_stdout_try_lock();
    fflush(stdout);
    if (site_class != NULL && alloc_class != NULL) {
        // #448: a generated allocation site that carries its line — name
        // both the allocated class and the site.
        fprintf(AMLC_OOM_OUT, "Out of memory allocating %s at %s line %u", alloc_class->name != NULL ? alloc_class->name : "an object", ((aclass *) site_class)->name, line_kind >> 3);
    } else if (site_class != NULL) {
        fprintf(AMLC_OOM_OUT, "Out of memory at %s line %u", ((aclass *) site_class)->name, line_kind >> 3);
    } else if (alloc_class != NULL) {
        fprintf(AMLC_OOM_OUT, "Out of memory allocating %s", alloc_class->name != NULL ? alloc_class->name : "an object");
    } else {
        fprintf(AMLC_OOM_OUT, "Out of memory (%s)", text != NULL ? text : "unknown site");
    }
    if (iso != __amlc_main_isolate) {
        fprintf(AMLC_OOM_OUT, " on thread '%s'", iso->name != NULL ? iso->name : "thread");
    }
    fprintf(AMLC_OOM_OUT, "\n");
    fflush(AMLC_OOM_OUT);
    if (locked) __amlc_stdout_unlock();
    if (exit_now) {
        __amlc_oom_line("Out of memory with no orderly shutdown possible here: exiting\n");
        exit(AMLC_EXIT_FAIL);
    }
    if (iso == __amlc_main_isolate) {
        if (__amlc_shutdown_phase == 0) {
            __amlc_shutdown_requested = 1;
            __amlc_jump(iso, AMLC_JUMP_SHUTDOWN);
        }
        if (__amlc_shutdown_phase == 1) {
            __amlc_shutdown_phase = 2;
            __amlc_oom_line("Out of memory during shutdown: skipping the remaining exit handlers\n");
            __amlc_jump(iso, AMLC_JUMP_EMERGENCY);
        }
        __amlc_oom_line("Out of memory during emergency shutdown: exiting\n");
        exit(AMLC_EXIT_FAIL);
    }
    __amlc_request_shutdown();
    __amlc_jump(iso, AMLC_JUMP_SHUTDOWN);
#else
    (void) site_class; (void) line_kind; (void) text; (void) alloc_class;
#endif
}

// Worker thread entry: runs body (static inits + the Runnable) with a jump
// target, so running out of memory or a stop request lands back here and
// the caller's teardown runs. The frames skipped by the jump never release
// their references; teardown's __amlc_release_heap frees what they held
// (#447).
void __amlc_worker_run(aisolate * const iso, void (* const body)(aisolate * const)) {
#ifdef AMLC_OOM_SHUTDOWN
    jmp_buf jump;
    if (setjmp(jump) != 0) {
        iso->oom_jump = NULL;
        return;
    }
    if (__amlc_oom_fatal_mode) iso->oom_jump = &jump;
    // Told to stop before it got going (main is already shutting down).
    // #1468: a shutdown requested after this isolate was created but before
    // it started counts too — a worker started late (by an exit hook or by
    // a finalizer during the teardown) must not run user code while main
    // frees the program's state. This hole existed in the out-of-memory
    // path as well: such a worker never saw a stop request, because
    // __amlc_should_stop_iso reads the per-isolate flag, which only
    // __amlc_stop_workers sets on the isolates that existed when it ran.
    if (__amlc_shutdown_requested) iso->stop_requested = true;
    if (!(iso->oom_jump != NULL && iso->stop_requested)) body(iso);
    iso->oom_jump = NULL;
#else
    body(iso);
#endif
}

// #1484: the worker's Thread finalizers run here, after __amlc_worker_run
// has disarmed the run body's target. Today an out of memory in a finalizer
// found oom_jump NULL and took __amlc_oom_fatal_at's exit_now path — a
// direct exit(AMLC_EXIT_FAIL) from the worker thread while main was still
// running, so main's later output and its #runOnExit hooks never happened.
// This phase arms its OWN target instead, with two rules:
//   (a) a stop request never cuts a finalizer short: in_finalizer_phase
//       makes every stop point inert (exactly what oom_jump == NULL did
//       before, so the stop behaviour is unchanged), and
//   (b) an out of memory inside a finalizer ends THIS worker and reaches
//       main through the normal out-of-memory shutdown: __amlc_oom_fatal_at
//       posts the shutdown request and sets the exit-status override before
//       it jumps, so landing here simply ends the worker — main wakes, runs
//       its hooks and exits with AMLC_EXIT_FAIL.
// The remaining finalizers are skipped after an out of memory, as the run
// body is; the worker's teardown still releases its whole heap. Without
// the out-of-memory shutdown support (no setjmp startup) this runs the body
// directly, exactly as the old inline code did.
void __amlc_worker_run_finalizers(aisolate * const iso, void (* const body)(aisolate * const)) {
#ifdef AMLC_OOM_SHUTDOWN
    jmp_buf jump;
    if (setjmp(jump) != 0) {
        // Landed from an out of memory inside a finalizer (a stop request
        // cannot jump here — see __amlc_should_stop_iso). The shutdown
        // request is already posted; end the worker.
        iso->oom_jump = NULL;
        iso->in_finalizer_phase = false;
        return;
    }
    if (__amlc_oom_fatal_mode) {
        iso->oom_jump = &jump;
        iso->in_finalizer_phase = true;
    }
    body(iso);
    iso->in_finalizer_phase = false;
    iso->oom_jump = NULL;
#else
    body(iso);
#endif
}

// Main's out-of-memory shutdown: tell every other thread to stop and wait
// for them, at most AMLC_OOM_JOIN_TIMEOUT_MS. A thread stuck in an OS call
// never sees the request; the program exits without it.
static int __amlc_running_workers_locked(void) {
    int n = 0;
    for (aisolate * i = __amlc_live_isolates; i != NULL; i = i->live_next) {
        if (i != __amlc_main_isolate && i->native != NULL && !i->done) n++;
    }
    return n;
}

#ifdef AMLC_AMIGA_FAMILY
// The Exec task running iso: the one in the ready or wait list whose
// tc_UserData is iso (Thread.start sets it right after CreateNewProc, and the
// main task, the caller, is in neither list). NULL if it has already gone.
// Call under Forbid; Disable keeps interrupts (Signal) from moving a task
// between the lists while they are walked.
static struct Task * __amlc_find_isolate_task(aisolate * const iso) {
    struct List * const lists[2] = { &SysBase->TaskReady, &SysBase->TaskWait };
    struct Task * found = NULL;
    Disable();
    for (int l = 0; l < 2 && found == NULL; l++) {
        for (struct Node * nd = lists[l]->lh_Head; nd->ln_Succ != NULL; nd = nd->ln_Succ) {
            if (((struct Task *) nd)->tc_UserData == (APTR) iso) { found = (struct Task *) nd; break; }
        }
    }
    Enable();
    return found;
}

// After the join timeout an Exec task that never reached a stop point would
// keep running inside the program's code after the exit unloads it (a guru),
// so the shutdown removes it. Under Forbid, so it cannot run (or finish)
// between the check and the RemTask. What the removed task owned is leaked,
// never freed from here (it may have been in the middle of using it):
//   * its Process structure and stack: tc_MemEntry is emptied first, because
//     a DOS packet it had sent may still be replied to its pr_MsgPort and
//     written into its stack frame;
//   * what DOS frees at a normal process exit: its current-directory lock;
//   * its isolate: heap, statics, mailbox and queued messages (the running
//     task's own handle is never dropped, so nothing frees the aisolate),
//     and with them its open files and libraries (a file it had open stays
//     locked until reboot).
// Its mailbox is closed and unbound, so no Signal() goes to the removed task;
// a join on it gives up (main has stopped waiting) and it is never `done`.
// `timeout_ms` is the wait that preceded the removal, for the message: the
// out-of-memory path and the normal exit (#1468) wait different bounds.
// `out` is the console the notice goes to: the out-of-memory path keeps
// AMLC_OOM_OUT (stdout on the Amiga family, where the OS 3 Shell cannot
// redirect stderr), but at a NORMAL exit the notice must not pollute the
// program's stdout — Anders decided 2026-12-21 (review 1 MEDIUM-2) that it
// goes to stderr there.
static void __amlc_remove_stuck_workers(int const timeout_ms, FILE * const out) {
    for (;;) {
        aisolate * stuck = NULL;
        bool removed = false;
        Forbid();
        for (aisolate * i = __amlc_live_isolates; i != NULL; i = i->live_next) {
            if (i != __amlc_main_isolate && i->native != NULL && !i->done && !i->removed) { stuck = i; break; }
        }
        if (stuck != NULL) {
            stuck->removed = true;
            struct Task * const task = __amlc_find_isolate_task(stuck);
            if (task != NULL && !stuck->done) {
                struct List * const mem = &task->tc_MemEntry;   // NewList, without amiga.lib
                mem->lh_Head = (struct Node *) &mem->lh_Tail;
                mem->lh_Tail = NULL;
                mem->lh_TailPred = (struct Node *) &mem->lh_Head;
                RemTask(task);
                removed = true;
                __amlc_stdout_forget_task(task);
            }
            stuck->mailbox->closed = true;
            stuck->mailbox->owner = NULL;
            stuck->mailbox->sigmask = 0;
        }
        Permit();
        if (stuck == NULL) break;
        // The task is gone, so its name (freed only with the isolate) is safe to read.
        bool const locked = __amlc_stdout_try_lock();
        fprintf(out, removed ? "Thread '%s' did not stop within %d s; removed\n" : "Thread '%s' did not stop within %d s; its task has gone\n",
            stuck->name != NULL ? stuck->name : "thread", timeout_ms / 1000);
        fflush(out);
        if (locked) __amlc_stdout_unlock();
    }
}
#endif

static void __amlc_stop_workers(void) {
    __amlc_global_lock();
    for (aisolate * i = __amlc_live_isolates; i != NULL; i = i->live_next) {
        if (i == __amlc_main_isolate) continue;
        i->stop_requested = true;
        __amlc_mailbox_wake(i->mailbox);
    }
    __amlc_global_broadcast();
    int n = __amlc_running_workers_locked();
    __amlc_global_unlock();
    int waited = 0;
#ifdef AMLC_AMIGA_FAMILY
    // Wall-clock time, not a count of Delay(1)s: a busy worker at the same
    // priority holds the CPU for its whole quantum, so a poll takes longer
    // than its one tick.
    struct DateStamp start;
    DateStamp(&start);
#endif
    while (n > 0 && waited < AMLC_OOM_JOIN_TIMEOUT_MS) {
#ifdef AMLC_AMIGA_FAMILY
        Delay(1);   // one tick, 20 ms
        struct DateStamp now;
        DateStamp(&now);
        long ticks = ((now.ds_Days - start.ds_Days) * 1440L + (now.ds_Minute - start.ds_Minute)) * 60L * TICKS_PER_SECOND
            + (now.ds_Tick - start.ds_Tick);
        waited = (int) (ticks * (1000 / TICKS_PER_SECOND));
#else
        struct timespec ts = { 0, 10 * 1000000L };
        nanosleep(&ts, NULL);
        waited += 10;
#endif
        __amlc_global_lock();
        n = __amlc_running_workers_locked();
        __amlc_global_unlock();
    }
    if (n > 0) {
#ifdef AMLC_AMIGA_FAMILY
        __amlc_remove_stuck_workers(AMLC_OOM_JOIN_TIMEOUT_MS, AMLC_OOM_OUT);
#else
        fprintf(AMLC_OOM_OUT, "%d thread(s) did not stop within %d ms; exiting without them\n", n, AMLC_OOM_JOIN_TIMEOUT_MS);
        fflush(AMLC_OOM_OUT);
#endif
    }
    __amlc_workers_stopped = true;
}

// #1468: main returning tells the other threads to stop — the same request
// the out-of-memory shutdown makes (__amlc_stop_workers) — and waits a
// bounded time for them. The generated startup calls this after the
// #runOnExit hooks and before the exit teardown guards. A worker that stops
// lowers __amlc_isolate_count as its last runtime action, so when this
// returns with the count back at 1 the guards let the FULL teardown run; a
// worker still running keeps the count above 1 and the #1446 skip applies,
// exactly as today. The wait is bounded (AMLC_EXIT_JOIN_TIMEOUT_MS), so the
// exit never hangs. Unlike the out-of-memory path this is a normal exit:
// main's exit code is kept and nothing is printed on POSIX; on the Amiga
// family a task that never stopped is removed, as there (a task left
// running in the unloaded code is a guru). Without the stop machinery
// (AMLC_NO_OOM_SHUTDOWN) workers cannot see a stop request at all, so this
// is a no-op and the #1446 guard alone decides.
void __amlc_exit_stop_workers(void) {
#ifdef AMLC_OOM_SHUTDOWN
    __amlc_global_lock();
    bool const any = __amlc_isolate_count > 1;
    // Phase 1 already (the shutdown label ran __amlc_shutdown_begin before
    // the hooks), but main must never see its own stop request. Written
    // under the lock like the surrounding accesses (review 1 LOW-2); the
    // write still happens only when a worker is alive, as before.
    if (any && __amlc_shutdown_phase == 0) __amlc_shutdown_phase = 1;
    __amlc_global_unlock();
    if (!any) return;   // no worker alive: nothing to stop, nothing to wait for
    __amlc_global_lock();
    for (aisolate * i = __amlc_live_isolates; i != NULL; i = i->live_next) {
        if (i == __amlc_main_isolate) continue;
        i->stop_requested = true;
        __amlc_mailbox_wake(i->mailbox);
    }
    __amlc_shutdown_requested = 1;
    __amlc_global_broadcast();
    __amlc_global_unlock();
    // Wait on the same predicate the exit teardown guard reads
    // (__amlc_isolate_count), so a completed wait means the full teardown
    // runs and a timed-out one means the #1446 skip — no window between
    // the two.
    int waited = 0;
#ifdef AMLC_AMIGA_FAMILY
    // Wall-clock time, not a count of Delay(1)s, as in __amlc_stop_workers.
    struct DateStamp start;
    DateStamp(&start);
#endif
    for (;;) {
        __amlc_global_lock();
        int const n = __amlc_isolate_count;
        __amlc_global_unlock();
        if (n <= 1 || waited >= AMLC_EXIT_JOIN_TIMEOUT_MS) break;
#ifdef AMLC_AMIGA_FAMILY
        Delay(1);   // one tick, 20 ms
        struct DateStamp now;
        DateStamp(&now);
        long ticks = ((now.ds_Days - start.ds_Days) * 1440L + (now.ds_Minute - start.ds_Minute)) * 60L * TICKS_PER_SECOND
            + (now.ds_Tick - start.ds_Tick);
        waited = (int) (ticks * (1000 / TICKS_PER_SECOND));
#else
        struct timespec ts = { 0, 10 * 1000000L };
        nanosleep(&ts, NULL);
        waited += 10;
#endif
    }
    __amlc_global_lock();
    bool const left = __amlc_isolate_count > 1;
    __amlc_global_unlock();
    if (left) {
#ifdef AMLC_AMIGA_FAMILY
        // Normal exit: the removal stays (decision 2026-12-21), but the
        // notice goes to stderr, not the program's stdout (review 1
        // MEDIUM-2). The OOM path above keeps AMLC_OOM_OUT.
        __amlc_remove_stuck_workers(AMLC_EXIT_JOIN_TIMEOUT_MS, stderr);
#endif
        // POSIX: silent. A normal exit keeps main's code and prints
        // nothing; the #1446 skip (no frees under a live thread) applies
        // and the process exit reclaims the memory.
    }
    __amlc_workers_stopped = true;
#endif
}

// #1469: the last step of the generated startup, in place of its exit().
// Ordinary case — no worker thread left: exit() as before, flushing every
// open stream, so output written before main returned is not lost. A worker
// still running may be blocked inside a stdio call, holding its FILE lock
// (reading an empty fifo, writing to a full pipe); exit()'s flush would
// wait for that lock forever, past the bounded wait __amlc_exit_stop_workers
// already did. In that case flush each standard stream only when its lock
// is free right now (ftrylockfile) and end with _exit, without the blocking
// flush; what cannot be flushed without the held lock is lost, which the
// fallback accepts. The condition is the same one the #1446 teardown guard
// reads (main exiting with the isolate count above 1), so a worker that
// stopped in the meantime still gets the ordinary exit, and one started
// late by a release hook is covered too. The Amiga family removes a task
// that did not stop (__amlc_remove_stuck_workers), so no task holds a lock
// there and plain exit() runs. AROS cannot use the ftrylockfile path (its
// crt/posixc does not export ftrylockfile — commented out in deadwood2/AROS
// compiler/crt/crt.conf and posixc.conf), but it does not need it: AROS's
// flockfile is an empty stub (compiler/crt/posixc/flockfile.c), so its stdio
// takes no FILE locks and the hang mechanism cannot occur there either —
// plain exit() is sound by reading. All three need a run on real targets.
void __amlc_exit_end(int const exit_code) {
#if defined(AMLC_AMIGA_FAMILY) || defined(__AROS__)
    exit(exit_code);
#else
    if (!__amlc_exit_teardown_pending()) {
        exit(exit_code);
        return;
    }
#ifndef AM_PLATFORM_FOCOS   /* The SDK's C library has no ftrylockfile. */
    FILE * const std[2] = { stdout, stderr };
    for (int i = 0; i < 2; i++) {
        if (ftrylockfile(std[i]) == 0) {
            fflush(std[i]);
            funlockfile(std[i]);
        }
    }
#endif
    _exit(exit_code);
#endif
}

int __amlc_shutdown_begin(void) {
    if (__amlc_shutdown_phase == 0) __amlc_shutdown_phase = 1;
    if (!__amlc_shutdown_requested) return 0;
    __amlc_stop_workers();
    return 1;
}

void __amlc_fail_allocations_after(int const count, bool const sticky) {
    aisolate * const iso = __amlc_isolate();
    iso->fail_alloc_after = count < 0 ? -1 : count;
    iso->fail_alloc_sticky = sticky;
}

// ---- deep copy ------------------------------------------------------------
// Copies an object graph into fresh objects of the calling isolate. Shared
// sub-objects and cycles are preserved through a src→dst table. Every
// object comes back with ONE owned reference for the caller to place.
typedef struct { aobject * src; aobject * dst; } __amlc_copy_pair;
typedef struct {
    __amlc_copy_pair * tab;
    unsigned int cap;      // power of two
    unsigned int count;
    const char * failed_class;
} __amlc_copy_ctx;

static aobject * __amlc_copy_lookup(__amlc_copy_ctx * const ctx, aobject * const src) {
    if (ctx->tab == NULL) return NULL;
    unsigned int h = (unsigned int) (((uintptr_t) src) >> 4) & (ctx->cap - 1);
    for (unsigned int i = 0; i < ctx->cap; i++) {
        __amlc_copy_pair * p = &ctx->tab[(h + i) & (ctx->cap - 1)];
        if (p->src == NULL) return NULL;
        if (p->src == src) return p->dst;
    }
    return NULL;
}

static void __amlc_copy_insert_raw(__amlc_copy_pair * const tab, unsigned int const cap, aobject * const src, aobject * const dst) {
    unsigned int h = (unsigned int) (((uintptr_t) src) >> 4) & (cap - 1);
    for (unsigned int i = 0; i < cap; i++) {
        __amlc_copy_pair * p = &tab[(h + i) & (cap - 1)];
        if (p->src == NULL) { p->src = src; p->dst = dst; return; }
    }
}

static void __amlc_copy_record(__amlc_copy_ctx * const ctx, aobject * const src, aobject * const dst) {
    if (ctx->tab == NULL || (ctx->count + 1) * 2 > ctx->cap) {
        unsigned int ncap = ctx->cap == 0 ? 64 : ctx->cap * 2;
        __amlc_copy_pair * ntab = (__amlc_copy_pair *) calloc(ncap, sizeof(__amlc_copy_pair));
        if (ntab == NULL) { ctx->failed_class = "(out of memory)"; return; }
        for (unsigned int i = 0; i < ctx->cap; i++) {
            if (ctx->tab[i].src != NULL) __amlc_copy_insert_raw(ntab, ncap, ctx->tab[i].src, ctx->tab[i].dst);
        }
        free(ctx->tab);
        ctx->tab = ntab;
        ctx->cap = ncap;
    }
    __amlc_copy_insert_raw(ctx->tab, ctx->cap, src, dst);
    ctx->count++;
}

static aobject * __amlc_copy_object(__amlc_copy_ctx * const ctx, aobject * const src) {
    if (src == NULL || ctx->failed_class != NULL) return NULL;
    aobject * found = __amlc_copy_lookup(ctx, src);
    if (found != NULL) {
        __increase_reference_count(found);
        return found;
    }
    aclass * const cls = src->class_ptr;
    aobject * dst = NULL;

    if (cls->statics->type == interface) {
        // Interface reference: copy the implementation, re-wrap it.
        aobject * impl = __amlc_copy_object(ctx, src->object_properties.iface_reference.implementation_object);
        if (impl == NULL) return NULL;
        dst = __allocate_iface_object(cls, impl);   // takes its own reference on impl
        __decrease_reference_count(impl);
        if (dst == NULL) { ctx->failed_class = "(out of memory)"; return NULL; }
        __amlc_copy_record(ctx, src, dst);
        return dst;
    }

    if (cls->copy != NULL) {
        // Sendable native class: its hook clones the native payload.
        dst = ((__amlc_native_copy_T) cls->copy)(src, ctx);
        if (dst == NULL) {
            if (ctx->failed_class == NULL) ctx->failed_class = cls->name;
            return NULL;
        }
        if (__amlc_copy_lookup(ctx, src) == NULL) __amlc_copy_record(ctx, src, dst);
        return dst;
    }

    if (cls->release != NULL) {
        // A native class that did not opt in: it owns handles the runtime
        // cannot clone (files, sockets, ...).
        ctx->failed_class = cls->name;
        return NULL;
    }

    // Plain class: allocate, then copy the slots.
    dst = __allocate_object_with_extra_size(cls, cls->extra_size);
    if (dst == NULL) { ctx->failed_class = "(out of memory)"; return NULL; }
    __amlc_copy_record(ctx, src, dst);
    if (cls->extra_size > 0) {
        size_t off = sizeof(aobject) + sizeof(property) * cls->properties_count;
        memcpy((char *) dst + off, (char *) src + off, cls->extra_size);
    }
    if (__is_primitive(src->object_properties.class_object_properties.object_data)) {
        dst->object_properties.class_object_properties.object_data = src->object_properties.class_object_properties.object_data;
    }
    for (unsigned int i = 0; i < cls->properties_count; i++) {
        nullable_value const nv = src->object_properties.class_object_properties.properties[i].nullable_value;
        property * const slot = &dst->object_properties.class_object_properties.properties[i];
        if (__is_primitive(nv) || nv.value.object_value == NULL) {
            slot->nullable_value = nv;
            continue;
        }
        aobject * child = __amlc_copy_object(ctx, nv.value.object_value);
        if (child == NULL) {
            // Failed: the whole copy is abandoned (every later call returns
            // NULL at once), so drop this partial object here with the
            // children it already holds; the caller only gets NULL and
            // nothing else would release it.
            __decrease_reference_count(dst);
            return NULL;
        }
        slot->nullable_value.flags = 0;
        slot->nullable_value.value.object_value = child;
        __increase_property_reference_count(child);
        __decrease_reference_count(child);
    }
    return dst;
}

aobject * __amlc_copy_child(void * const copy_ctx, aobject * const src) {
    return __amlc_copy_object((__amlc_copy_ctx *) copy_ctx, src);
}

// Splice `chain` (a detached first_object list) in front of the calling
// isolate's list.
static void __amlc_splice_chain(aobject * const chain) {
    if (chain == NULL) return;
    aisolate * const iso = __amlc_isolate();
    aobject * tail = chain;
    while (tail->next != NULL) tail = tail->next;
    tail->next = iso->first_object;
    if (iso->first_object != NULL) iso->first_object->prev = tail;
    chain->prev = NULL;
    iso->first_object = chain;
}

amessage * __amlc_message_create(aobject * const payload, function_result * const result) {
    aisolate * const iso = __amlc_isolate();
    // Stage: every object the copy creates lands on an
    // empty list that becomes the message's chain, so the receiver can
    // adopt the whole graph in O(1) and the sender's own list is untouched.
    aobject * const saved_first = iso->first_object;
    int const saved_count = iso->allocation_count;
    iso->first_object = NULL;
    // The copies belong to another isolate: never bump-allocate them from
    // this isolate's fast-lane arena, whatever block we are inside.
    int const saved_fast_depth = iso->fast_depth;
    iso->fast_depth = 0;
    // A jump out of the copy would leave first_object swapped for the
    // partial chain: let a failed allocation return NULL (handled below).
    iso->oom_no_jump++;
    iso->oom_suppressed = false;

    __amlc_copy_ctx ctx = { .tab = NULL, .cap = 0, .count = 0, .failed_class = NULL };
    aobject * copy = __amlc_copy_object(&ctx, payload);
    free(ctx.tab);
    iso->fast_depth = saved_fast_depth;
    iso->oom_no_jump--;

    if (ctx.failed_class != NULL || copy == NULL) {
        // Undo: put the partial chain back where a release can reach it,
        // drop the root, report.
        aobject * chain = iso->first_object;
        iso->first_object = saved_first;
        __amlc_splice_chain(chain);
        if (copy != NULL) __decrease_reference_count(copy);
        if (iso->oom_suppressed) {
            // The copy ran out of memory: now that the lists are back, take
            // the out-of-memory path (jumps when the isolate has a target).
            iso->oom_suppressed = false;
            __throw_out_of_memory_exception(result, "in Thread.send");
            return NULL;
        }
        char msg[256];
        snprintf(msg, sizeof(msg), "Object of type %s is not sendable between threads (native class without a copy hook)",
                 ctx.failed_class != NULL ? ctx.failed_class : (payload != NULL ? payload->class_ptr->name : "null"));
        __throw_simple_exception_copy(msg, "in Thread.send", result);
        return NULL;
    }

    amessage * m = (amessage *) malloc(sizeof(amessage));
    if (m == NULL) {
        aobject * chain = iso->first_object;
        iso->first_object = saved_first;
        __amlc_splice_chain(chain);
        __decrease_reference_count(copy);
        __throw_out_of_memory_exception(result, "in Thread.send");
        return NULL;
    }
    m->next = NULL;
    m->failure = false;
    m->payload = copy;
    m->chain = iso->first_object;
    iso->first_object = saved_first;
    // The copies now belong to the message, not to this isolate's count;
    // the receiver adds them back when it opens the message.
    m->count = iso->allocation_count - saved_count;
    iso->allocation_count = saved_count;
    return m;
}

aobject * __amlc_message_open(amessage * const msg) {
    __amlc_splice_chain(msg->chain);
    __amlc_isolate()->allocation_count += msg->count;
    aobject * p = msg->payload;
    free(msg);
    return p;
}

void __amlc_message_discard(amessage * const msg) {
    aobject * p = __amlc_message_open(msg);
    __decrease_reference_count(p);
}

bool __amlc_send(aisolate * const target, aobject * const payload, function_result * const result) {
    if (payload == NULL) {
        __throw_simple_exception("Thread.send: the message is null", "in Thread.send", result);
        return false;
    }
    amessage * m = __amlc_message_create(payload, result);
    if (m == NULL) return false;
    if (!__amlc_mailbox_post(target->mailbox, m)) {
        // The receiver is gone: the message dies here, quietly.
        __amlc_message_discard(m);
    }
    return true;
}

aobject * __amlc_receive(bool const wait) {
    AMLC_STOP_POINT();
    amessage * m = __amlc_mailbox_take(__amlc_isolate()->mailbox, wait);
    if (m == NULL) {
        // A blocking take also returns empty-handed when told to stop.
        AMLC_STOP_POINT();
        return NULL;
    }
    return __amlc_message_open(m);
}

// ---- worker failure notices (#467) ----------------------------------------
// A worker whose run() ends with an uncaught exception posts a notice (a
// ThreadFailedException built on the worker, deep-copied like any message)
// to its parent's mailbox, behind whatever it sent before. Thread.receive
// and tryReceive throw it when they take it, so a parent waiting for a reply
// from a dead worker gets an exception instead of waiting forever.
aobject * __amlc_receive_checked(bool const wait, function_result * const result) {
    AMLC_STOP_POINT();
    amessage * m = __amlc_mailbox_take(__amlc_isolate()->mailbox, wait);
    if (m == NULL) {
        AMLC_STOP_POINT();
        return NULL;
    }
    bool const failure = m->failure;
    aobject * p = __amlc_message_open(m);
    if (failure) {
        result->exception = p;   // the message's owned reference passes to the throw
        return NULL;
    }
    return p;
}

bool __amlc_failure_notice_wanted(aisolate * const iso, aobject * const exception) {
    if (iso == NULL || iso->parent == NULL || exception == NULL) return false;
    // Out of memory or an out-of-memory shutdown: nothing may allocate.
    if (__amlc_shutdown_requested || __amlc_shutdown_phase != 0 || iso->stop_requested) return false;
    for (aclass * c = exception->class_ptr; c != NULL; c = c->base) {
        if (c->name != NULL && strcmp(c->name, "Am.Lang.OutOfMemoryException") == 0) return false;
    }
    return true;
}

bool __amlc_post_failure_notice(aisolate * const iso, aobject * const notice, function_result * const result) {
    amessage * m = __amlc_message_create(notice, result);
    if (m == NULL) return false;
    m->failure = true;
    if (!__amlc_mailbox_post(iso->parent->mailbox, m)) {
        // The parent has finished: nobody is left to tell.
        __amlc_message_discard(m);
    }
    return true;
}
