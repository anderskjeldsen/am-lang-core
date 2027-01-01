#include <libc/core.h>
#include <Am/Lang/ULong.h>
#include <Am/Lang/Any.h>
#include <Am/Lang/String.h>
#include <Am/Lang/Byte.h>
#include <Am/Lang/Short.h>
#include <Am/Lang/Int.h>
#include <Am/Lang/Long.h>
#include <Am/Lang/UByte.h>
#include <Am/Lang/UShort.h>
#include <Am/Lang/UInt.h>
#include <Am/Lang/Bool.h>
#include <string.h>
#include <libc/core_inline_functions.h>

function_result Am_Lang_ULong_toString_0(nullable_value const this)
{
	function_result __result = { .has_return_value = true };
	bool __returning = false;

	aobject * str_obj = __allocate_object_with_extra_size(&Am_Lang_String, sizeof(string_holder) + 21); // 20 digits and the end
	string_holder *holder = (string_holder *) ((char *) str_obj + sizeof(aobject));
	str_obj->object_properties.class_object_properties.object_data.value.custom_value = holder;
	char * new_str = (char *) ((char *) holder + sizeof(string_holder));
	int len = sprintf(new_str, "%llu", this.value.ulong_value);

	holder->string_value = new_str; // assume that string constants will never change
	holder->length = len; // TODO: how many characters exactly?
	holder->is_string_constant = false;
	holder->hash = __string_hash(new_str);
	// Always ASCII digits (and '-', '.', 'e'), so one byte per character.
	holder->char_length = holder->length;

	__result.return_value.value.object_value = str_obj;

__exit: ;
	return __result;
};

function_result Am_Lang_ULong_hash_0(nullable_value const this)
{
	function_result __result = { .has_return_value = true };
	bool __returning = false;
	unsigned long long const v = this.value.ulong_value;

	__result.return_value = (nullable_value) { .value = { .int_value = (v & 0xffffffff) ^ (v >> 32) }, .flags = 0 };
__exit: ;
	return __result;
};

function_result Am_Lang_ULong_toByte_0(unsigned long long const this)
{
	function_result __result = { .has_return_value = true };
	bool __returning = false;
	__result.return_value = (nullable_value) { .value = { .char_value = this }, .flags = 0 };
__exit: ;
	return __result;
};

function_result Am_Lang_ULong_toShort_0(unsigned long long const this)
{
	function_result __result = { .has_return_value = true };
	bool __returning = false;
	__result.return_value = (nullable_value) { .value = { .short_value = this }, .flags = 0 };
__exit: ;
	return __result;
};

function_result Am_Lang_ULong_toInt_0(unsigned long long const this)
{
	function_result __result = { .has_return_value = true };
	bool __returning = false;
	__result.return_value = (nullable_value) { .value = { .int_value = this }, .flags = 0 };
__exit: ;
	return __result;
};

function_result Am_Lang_ULong_toLong_0(unsigned long long const this)
{
	function_result __result = { .has_return_value = true };
	bool __returning = false;
	__result.return_value = (nullable_value) { .value = { .long_value = this }, .flags = 0 };
__exit: ;
	return __result;
};

function_result Am_Lang_ULong_toUByte_0(unsigned long long const this)
{
	function_result __result = { .has_return_value = true };
	bool __returning = false;
	__result.return_value = (nullable_value) { .value = { .uchar_value = this }, .flags = 0 };
__exit: ;
	return __result;
};

function_result Am_Lang_ULong_toUShort_0(unsigned long long const this)
{
	function_result __result = { .has_return_value = true };
	bool __returning = false;
	__result.return_value = (nullable_value) { .value = { .ushort_value = this }, .flags = 0 };
__exit: ;
	return __result;
};

function_result Am_Lang_ULong_toUInt_0(unsigned long long const this)
{
	function_result __result = { .has_return_value = true };
	bool __returning = false;
	__result.return_value = (nullable_value) { .value = { .uint_value = this }, .flags = 0 };
__exit: ;
	return __result;
};

function_result Am_Lang_ULong_toBool_0(unsigned long long const this)
{
	function_result __result = { .has_return_value = true };
	bool __returning = false;
	__result.return_value = (nullable_value) { .value = { .bool_value = this }, .flags = 0 };
__exit: ;
	return __result;
};

#ifdef FEATURE_FLOATING_POINT

function_result Am_Lang_ULong_toFloat_0(unsigned long long const this)
{
	function_result __result = { .has_return_value = true };
	bool __returning = false;
	__result.return_value = (nullable_value) { .value = { .float_value = (float)this }, .flags = 0 };

__exit: ;
	return __result;
};

function_result Am_Lang_ULong_toDouble_0(unsigned long long const this)
{
	function_result __result = { .has_return_value = true };
	bool __returning = false;
	__result.return_value = (nullable_value) { .value = { .double_value = (double)this }, .flags = 0 };

__exit: ;
	return __result;
};

#endif

function_result Am_Lang_ULong_parse_0(aobject * const s)
{
	function_result __result = { .has_return_value = true };
	bool __returning = false;
	
	__increase_reference_count(s);
	
	string_holder *holder = s->object_properties.class_object_properties.object_data.value.custom_value;
	char *str = holder->string_value;

	// Manual base-10 parse — see Long.c: the m68k-amigaos C library's
	// strtoull is not a true 64-bit parse and corrupts values above 2^31.
	unsigned long long result = 0;
	const char *p = str;
	while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') { p++; }
	if (*p == '+') { p++; }
	while (*p >= '0' && *p <= '9') {
		result = result * 10ULL + (unsigned long long)(*p - '0');
		p++;
	}

	__result.return_value = (nullable_value) { .value = { .ulong_value = result }, .flags = 0 };

__exit: ;
	__decrease_reference_count(s);
	return __result;
};

