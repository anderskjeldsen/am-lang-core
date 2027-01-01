#include <libc/core.h>
#include <Probe/Fault.h>

function_result Probe_Fault__native_init_0(aobject *self) {
    (void) self;
    return (function_result) {0};
}

function_result Probe_Fault__native_release_0(aobject *self) {
    (void) self;
    return (function_result) {0};
}

function_result Probe_Fault__native_mark_children_0(aobject *self) {
    (void) self;
    return (function_result) {0};
}

function_result Probe_Fault_removeTable_0(aobject *value) {
    // The existing wrapper still points to the default's slot. Make the
    // lookup inside the default fail as if native code supplied bad metadata.
    value->class_ptr->iface_implementation_count = 0;
    return (function_result) {0};
}
