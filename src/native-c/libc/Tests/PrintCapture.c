#include <libc/core.h>

function_result Tests_PrintCapture_begin_0(void) {
    __amlc_stdout_hold();
    return (function_result){0};
}

function_result Tests_PrintCapture_matchesAndRelease_0(void) {
    static const unsigned char expected[] = {0xc3, 0xa9, 0, 0xc3, 0xa5, 'a', 0, 'b', '\n'};
    function_result result = { .has_return_value = true };
    result.return_value.value.bool_value = __amlc_test_stdout_matches(expected, sizeof expected);
    __amlc_stdout_release();
    return result;
}

function_result Tests_PrintCapture__native_init_0(aobject * const self) {
    (void)self;
    return (function_result){0};
}

function_result Tests_PrintCapture__native_release_0(aobject * const self) {
    (void)self;
    return (function_result){0};
}

function_result Tests_PrintCapture__native_mark_children_0(aobject * const self) {
    (void)self;
    return (function_result){0};
}
