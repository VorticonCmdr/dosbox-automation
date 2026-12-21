// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "lua/lua_sandbox.h"

#include "lua/lua_api.h"
#include "lua/pattern_cost.h"

#include "utils/checks.h"

#include <algorithm>
#include <bit>
#include <optional>
#include <span>
#include <string_view>

extern "C" {
#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"
}

CHECK_NARROWING();

namespace Lua {

namespace {

using namespace Sandbox;

// How the work of a call is worked out from its arguments. Every guard
// charges one unit for the call and a share for the number of arguments;
// the rest is specific to the function.
enum class Guard {
	// Passes its arguments on or looks at their type only.
	Flat,
	// May read any string argument to its end.
	Arguments,

	StringRep,
	StringByte,
	StringFormat,
	StringFind,
	StringMatch,
	StringGsub,
	TableConcat,
	TableUnpack,
	TableMove,
	TableInsert,
	TableRemove,
	TableSort,
	TableCreate,

	// Not cost models: these replace the function or wrap what it
	// returns.
	StringGmatch,
	CoroutineCreate,
	CoroutineWrap,
	ProtectedCall,
	ProtectedCallWithHandler,
	Print,
};

struct Entry {
	const char* name = nullptr;
	Guard guard      = Guard::Flat;
};

// dofile, loadfile, load and require are left out because they run code
// from outside the validated script body. getmetatable('') reaches the
// string metatable and through it the unguarded library; setmetatable
// would bring __gc finalizers, which Lua runs with hooks disabled
// (lgc.c GCTM), so one that loops could not be stopped. The raw
// functions and collectgarbage have no use without metatables.
constexpr Entry BaseFunctions[] = {
        {  "assert",                     Guard::Flat},
        {   "error",                Guard::Arguments},
        {  "ipairs",                     Guard::Flat},
        {    "next",                     Guard::Flat},
        {   "pairs",                     Guard::Flat},
        {   "pcall",            Guard::ProtectedCall},
        {   "print",                    Guard::Print},
        {  "select",                Guard::Arguments},
        {"tonumber",                Guard::Arguments},
        {"tostring",                     Guard::Flat},
        {    "type",                     Guard::Flat},
        {    "warn",                Guard::Arguments},
        {  "xpcall", Guard::ProtectedCallWithHandler},
};

// string.dump is left out: it serializes a function to bytecode, which
// leaks internals for no use, since load is not there to take it back.
constexpr Entry StringFunctions[] = {
        {    "byte",   Guard::StringByte},
        {    "char",    Guard::Arguments},
        {    "find",   Guard::StringFind},
        {  "format", Guard::StringFormat},
        {  "gmatch", Guard::StringGmatch},
        {    "gsub",   Guard::StringGsub},
        {     "len",    Guard::Arguments},
        {   "lower",    Guard::Arguments},
        {   "match",  Guard::StringMatch},
        {    "pack",    Guard::Arguments},
        {"packsize",    Guard::Arguments},
        {     "rep",    Guard::StringRep},
        { "reverse",    Guard::Arguments},
        {     "sub",    Guard::Arguments},
        {  "unpack",    Guard::Arguments},
        {   "upper",    Guard::Arguments},
};

constexpr Entry TableFunctions[] = {
        {"concat", Guard::TableConcat},
        {"create", Guard::TableCreate},
        {"insert", Guard::TableInsert},
        {  "move",   Guard::TableMove},
        {  "pack",        Guard::Flat},
        {"remove", Guard::TableRemove},
        {  "sort",   Guard::TableSort},
        {"unpack", Guard::TableUnpack},
};

// Every math function takes numbers, and a number argument may be given
// as a string of any length.
constexpr Entry MathFunctions[] = {
        {       "abs", Guard::Arguments},
        {      "acos", Guard::Arguments},
        {      "asin", Guard::Arguments},
        {      "atan", Guard::Arguments},
        {      "ceil", Guard::Arguments},
        {       "cos", Guard::Arguments},
        {       "deg", Guard::Arguments},
        {       "exp", Guard::Arguments},
        {     "floor", Guard::Arguments},
        {      "fmod", Guard::Arguments},
        {     "frexp", Guard::Arguments},
        {     "ldexp", Guard::Arguments},
        {       "log", Guard::Arguments},
        {       "max", Guard::Arguments},
        {       "min", Guard::Arguments},
        {      "modf", Guard::Arguments},
        {       "rad", Guard::Arguments},
        {    "random", Guard::Arguments},
        {"randomseed", Guard::Arguments},
        {       "sin", Guard::Arguments},
        {      "sqrt", Guard::Arguments},
        {       "tan", Guard::Arguments},
        { "tointeger", Guard::Arguments},
        {      "type",      Guard::Flat},
        {       "ult", Guard::Arguments},
};

constexpr Entry CoroutineFunctions[] = {
        {      "close",            Guard::Flat},
        {     "create", Guard::CoroutineCreate},
        {"isyieldable",            Guard::Flat},
        {     "resume",            Guard::Flat},
        {    "running",            Guard::Flat},
        {     "status",            Guard::Flat},
        {       "wrap",   Guard::CoroutineWrap},
        {      "yield",            Guard::Flat},
};

constexpr Entry Utf8Functions[] = {
        {     "char",  Guard::Arguments},
        {"codepoint", Guard::StringByte},
        {    "codes",  Guard::Arguments},
        {      "len",  Guard::Arguments},
        {   "offset",  Guard::Arguments},
};

// -- Reading arguments without raising --
//
// The guards look at arguments the library function has not checked yet.
// Where one is not what the function accepts, the guard counts nothing
// and the function raises its usual error.

std::optional<lua_Integer> IntegerAt(lua_State* L, const int idx)
{
	int is_integer   = 0;
	const auto value = lua_tointegerx(L, idx, &is_integer);
	if (!is_integer) {
		return std::nullopt;
	}
	return value;
}

std::optional<lua_Integer> OptionalIntegerAt(lua_State* L, const int idx,
                                             const lua_Integer fallback)
{
	if (lua_isnoneornil(L, idx)) {
		return fallback;
	}
	return IntegerAt(L, idx);
}

// Length of what a string parameter will be read as. A number is
// accepted in place of a string and formats to a few characters.
size_t StringLengthAt(lua_State* L, const int idx)
{
	constexpr size_t MaxFormattedNumberBytes = 64;

	switch (lua_type(L, idx)) {
	case LUA_TSTRING: return static_cast<size_t>(lua_rawlen(L, idx));
	case LUA_TNUMBER: return MaxFormattedNumberBytes;
	default: return 0;
	}
}

// The string or number at idx as text. A number is converted in place,
// which is what the library function does with it next anyway.
std::optional<std::string_view> TextAt(lua_State* L, const int idx)
{
	if (!lua_isstring(L, idx)) {
		return std::nullopt;
	}
	size_t len       = 0;
	const char* text = lua_tolstring(L, idx, &len);
	return std::string_view(text, len);
}

// Number of elements in first..last. Saturates instead of overflowing
// for ranges like 1..math.maxinteger.
int64_t RangeLength(const lua_Integer first, const lua_Integer last)
{
	constexpr auto Saturated = int64_t{1} << 62;

	if (last < first) {
		return 0;
	}
	const auto span = static_cast<lua_Unsigned>(last) -
	                  static_cast<lua_Unsigned>(first);
	return span >= static_cast<lua_Unsigned>(Saturated)
	             ? Saturated
	             : static_cast<int64_t>(span) + 1;
}

// A position counted from the end when negative (u_posrelat in
// lutf8lib.c; string.byte treats its arguments alike).
lua_Integer FromEnd(const lua_Integer pos, const lua_Integer len)
{
	if (pos >= 0) {
		return pos;
	}
	return pos < -len ? 0 : len + pos + 1;
}

// posrelatI() in lstrlib.c, the start position of find, match, gmatch.
size_t StartOffset(const lua_Integer init, const size_t len)
{
	const auto signed_len = static_cast<lua_Integer>(len);
	if (init > 0) {
		return static_cast<size_t>(init) - 1;
	}
	if (init == 0 || init < -signed_len) {
		return 0;
	}
	return static_cast<size_t>(signed_len + init);
}

int64_t TableLengthAt(lua_State* L, const int idx)
{
	return lua_istable(L, idx) ? static_cast<int64_t>(lua_rawlen(L, idx)) : 0;
}

// -- Work of a call --

int64_t CallWork(lua_State* L)
{
	return 1 + lua_gettop(L) / ElementsPerUnit;
}

int64_t ArgumentWork(lua_State* L)
{
	const int top = lua_gettop(L);
	size_t bytes  = 0;
	for (int i = 1; i <= top; ++i) {
		if (lua_type(L, i) == LUA_TSTRING) {
			bytes += static_cast<size_t>(lua_rawlen(L, i));
		}
	}
	if (bytes > MaxArgumentBytes) {
		luaL_error(L,
		           "arguments too long (%I bytes of strings, limit %I)",
		           static_cast<lua_Integer>(bytes),
		           static_cast<lua_Integer>(MaxArgumentBytes));
	}
	return static_cast<int64_t>(bytes) / BytesPerUnit;
}

// string.rep(s, n, sep). The stock function copies in a loop of n rounds
// even when s and sep are empty, so n is capped as well as the length of
// the result: string.rep("", math.maxinteger) would otherwise never come
// back.
int64_t StringRepWork(lua_State* L)
{
	const auto count = IntegerAt(L, 2);
	if (!count || *count <= 0) {
		return 0;
	}
	constexpr auto Limit = static_cast<lua_Integer>(LuaEngine::MaxStringBytes);

	const auto separator = static_cast<lua_Integer>(StringLengthAt(L, 3));
	const auto piece = static_cast<lua_Integer>(StringLengthAt(L, 1)) + separator;

	// The division keeps the product below from overflowing.
	if (*count > Limit || (piece > 0 && *count > Limit / piece + 1) ||
	    *count * piece - separator > Limit) {
		luaL_error(L,
		           "string.rep: result too long (limit %I bytes or repetitions)",
		           Limit);
	}
	return std::max(*count, *count * piece) / BytesPerUnit;
}

// string.byte and utf8.codepoint push one value per byte of s[i..j] at
// most. i defaults to 1 and j to i.
int64_t StringByteWork(lua_State* L)
{
	const auto len   = static_cast<lua_Integer>(StringLengthAt(L, 1));
	const auto first = OptionalIntegerAt(L, 2, 1);
	if (!first) {
		return 0;
	}
	const auto last = OptionalIntegerAt(L, 3, *first);
	if (!last) {
		return 0;
	}
	const auto from = std::max<lua_Integer>(FromEnd(*first, len), 1);
	const auto to   = std::min(FromEnd(*last, len), len);
	return RangeLength(from, to) / ElementsPerUnit;
}

int64_t StringFormatWork(lua_State* L)
{
	const int items = lua_gettop(L) - 1;
	if (items > MaxFormatArguments) {
		luaL_error(L,
		           "string.format: too many arguments (%d, limit %d)",
		           items,
		           MaxFormatArguments);
	}
	return std::max(items, 0) * UnitsPerFormatItem;
}

// Charges the steps a pattern call takes, or refuses it. A refused call
// is charged as well: counting up to the limit was work too, and a script
// could repeat it under pcall.
int64_t PatternWorkUnits(lua_State* L, const PatternWork& work)
{
	if (work.over_limit) {
		ChargeWork(L, MaxPatternSteps / PatternStepsPerUnit);
		luaL_error(L,
		           "pattern too complex for this subject "
		           "(more than %I matching steps)",
		           static_cast<lua_Integer>(MaxPatternSteps));
	}
	return work.steps / PatternStepsPerUnit;
}

int64_t StringFindWork(lua_State* L, const bool is_find)
{
	const auto init = OptionalIntegerAt(L, 3, 1);
	if (!init || !lua_isstring(L, 1) || !lua_isstring(L, 2)) {
		return 0;
	}
	const auto subject = *TextAt(L, 1);
	const auto pattern = *TextAt(L, 2);

	const bool plain = is_find &&
	                   (lua_toboolean(L, 4) || PatternHasNoSpecials(pattern));

	return PatternWorkUnits(L,
	                        MeasureFind(subject,
	                                    pattern,
	                                    StartOffset(*init, subject.size()),
	                                    plain,
	                                    MaxPatternSteps));
}

int64_t StringGsubWork(lua_State* L)
{
	if (!lua_isstring(L, 1) || !lua_isstring(L, 2)) {
		return 0;
	}
	const auto subject = *TextAt(L, 1);
	const auto pattern = *TextAt(L, 2);

	const auto max_replacements = OptionalIntegerAt(
	        L, 4, static_cast<lua_Integer>(subject.size()) + 1);
	if (!max_replacements) {
		return 0;
	}

	const auto work = MeasureGsub(subject, pattern, *max_replacements, MaxPatternSteps);
	return PatternWorkUnits(L, work) + work.matches / ElementsPerUnit;
}

// table.concat(t, sep, i, j) and table.unpack(t, i, j): the range is
// taken as claimed. A range longer than the table ends in an error or in
// nils at the first missing element, which costs no more than the
// elements that are there.
int64_t TableRangeWork(lua_State* L, const int first_idx)
{
	const auto first = OptionalIntegerAt(L, first_idx, 1);
	if (!first) {
		return 0;
	}
	const auto last = OptionalIntegerAt(L, first_idx + 1, TableLengthAt(L, 1));
	if (!last) {
		return 0;
	}
	return std::min(RangeLength(*first, *last), MaxMoveElements) / ElementsPerUnit;
}

int64_t TableMoveWork(lua_State* L)
{
	const auto first = IntegerAt(L, 2);
	const auto last  = IntegerAt(L, 3);
	if (!first || !last) {
		return 0;
	}
	const auto count = RangeLength(*first, *last);
	if (count > MaxMoveElements) {
		luaL_error(L,
		           "table.move: too many elements (%I, limit %I)",
		           static_cast<lua_Integer>(count),
		           static_cast<lua_Integer>(MaxMoveElements));
	}
	return count / ElementsPerUnit;
}

// table.insert(t, pos, v) and table.remove(t, pos) shift everything
// behind pos by one.
int64_t TableShiftWork(lua_State* L, const bool is_insert)
{
	const auto size                = TableLengthAt(L, 1);
	std::optional<lua_Integer> pos = {};
	if (is_insert) {
		if (lua_gettop(L) != 3) {
			return 0;
		}
		pos = IntegerAt(L, 2);
	} else {
		pos = OptionalIntegerAt(L, 2, size);
	}
	if (!pos || *pos < 1 || *pos > size) {
		return 0;
	}
	return (size - *pos) / ElementsPerUnit;
}

int64_t TableCreateWork(lua_State* L)
{
	const auto sequence = IntegerAt(L, 1);
	const auto rest     = OptionalIntegerAt(L, 2, 0);
	if (!sequence || !rest) {
		return 0;
	}
	const auto slots = std::clamp<lua_Integer>(*sequence, 0, MaxMoveElements) +
	                   std::clamp<lua_Integer>(*rest, 0, MaxMoveElements);
	return slots / ElementsPerUnit;
}

// Total length of the strings in t[1..count].
size_t StringBytesIn(lua_State* L, const int table_idx, const int64_t count)
{
	size_t bytes = 0;
	for (int64_t i = 1; i <= count; ++i) {
		if (lua_rawgeti(L, table_idx, i) == LUA_TSTRING) {
			bytes += static_cast<size_t>(lua_rawlen(L, -1));
		}
		lua_pop(L, 1);
	}
	return bytes;
}

int64_t TableSortWork(lua_State* L)
{
	const auto count = TableLengthAt(L, 1);
	if (count > MaxSortElements) {
		luaL_error(L,
		           "table.sort: too many elements (%I, limit %I)",
		           static_cast<lua_Integer>(count),
		           static_cast<lua_Integer>(MaxSortElements));
	}

	// About count * log2(count) comparisons.
	const auto depth = static_cast<int64_t>(
	        std::bit_width(static_cast<uint64_t>(count)));
	auto work = count * depth / ComparesPerUnit;

	// A comparison function is called for every comparison and accounts
	// for itself: as Lua code through the count hook, as a library
	// function through its own guard. Without one the whole sort is a
	// single uninterrupted call, and comparing two strings takes time
	// in proportion to what they have in common.
	if (lua_isnoneornil(L, 2)) {
		const auto bytes = StringBytesIn(L, 1, count);
		if (bytes > MaxSortStringBytes) {
			luaL_error(L,
			           "table.sort: strings too long to sort without a "
			           "comparison function (%I bytes, limit %I)",
			           static_cast<lua_Integer>(bytes),
			           static_cast<lua_Integer>(MaxSortStringBytes));
		}
		work += static_cast<int64_t>(bytes) * depth / BytesPerUnit;
	}
	return work;
}

int64_t GuardWork(lua_State* L, const Guard guard)
{
	switch (guard) {
	case Guard::Flat: return 0;
	case Guard::Arguments: return ArgumentWork(L);
	case Guard::StringRep: return ArgumentWork(L) + StringRepWork(L);
	case Guard::StringByte: return ArgumentWork(L) + StringByteWork(L);
	case Guard::StringFormat: return ArgumentWork(L) + StringFormatWork(L);
	case Guard::StringFind:
		return ArgumentWork(L) + StringFindWork(L, true);
	case Guard::StringMatch:
		return ArgumentWork(L) + StringFindWork(L, false);
	case Guard::StringGsub: return ArgumentWork(L) + StringGsubWork(L);
	case Guard::TableConcat: return ArgumentWork(L) + TableRangeWork(L, 3);
	case Guard::TableUnpack: return ArgumentWork(L) + TableRangeWork(L, 2);
	case Guard::TableMove: return ArgumentWork(L) + TableMoveWork(L);
	case Guard::TableInsert:
		return ArgumentWork(L) + TableShiftWork(L, true);
	case Guard::TableRemove:
		return ArgumentWork(L) + TableShiftWork(L, false);
	case Guard::TableSort: return ArgumentWork(L) + TableSortWork(L);
	case Guard::TableCreate: return ArgumentWork(L) + TableCreateWork(L);
	default: return 0;
	}
}

// -- The guard --
//
// A guarded function is a C closure that calls the library function
// directly, in its own stack frame, instead of through lua_call. The
// library function then sees the script as its caller, so error messages
// keep their "script:line:" position and "bad argument #1 to 'rep'"
// still names the function, and a function that yields does so the way
// it always did.
//
// Some library functions are closures themselves and read their upvalues
// by index (math.random its generator state, the function coroutine.wrap
// returns its thread, a gmatch iterator its three). Running in the
// guard's frame they read the guard's upvalues, so the guard carries a
// copy of theirs in the same slots, followed by its own: the function,
// then the Guard value.

// Largest number of upvalues among the library closures (gmatch_aux).
constexpr int MaxOwnUpvalues = 3;

int RunGuarded(lua_State* L, const int own_upvalues)
{
	const auto function = lua_tocfunction(L, lua_upvalueindex(own_upvalues + 1));
	const auto guard = static_cast<Guard>(
	        lua_tointeger(L, lua_upvalueindex(own_upvalues + 2)));

	// The call itself first: it checks the limits, and a script that
	// has run into one must not get any further work done.
	ChargeWork(L, CallWork(L));
	if (const auto work = GuardWork(L, guard); work > 0) {
		ChargeWork(L, work);
	}

	const int results = function(L);

	// The function may have resumed a coroutine that tripped a limit
	// and handed the error back as a value.
	RaiseIfLimitTripped(L);
	return results;
}

template <int OwnUpvalues>
int GuardedFunction(lua_State* L)
{
	return RunGuarded(L, OwnUpvalues);
}

lua_CFunction GuardFor(const int own_upvalues)
{
	switch (own_upvalues) {
	case 0: return GuardedFunction<0>;
	case 1: return GuardedFunction<1>;
	case 2: return GuardedFunction<2>;
	case 3: return GuardedFunction<3>;
	default: return nullptr;
	}
}

static_assert(MaxOwnUpvalues == 3);

// Replaces the C function at the top of the stack with its guarded form.
void GuardTop(lua_State* L, const Guard guard)
{
	const int function_idx = lua_gettop(L);

	int own_upvalues = 0;
	while (own_upvalues <= MaxOwnUpvalues &&
	       lua_getupvalue(L, function_idx, own_upvalues + 1) != nullptr) {
		++own_upvalues;
	}
	const auto guarded = GuardFor(own_upvalues);
	if (!guarded || !lua_iscfunction(L, function_idx)) {
		luaL_error(L, "sandbox: cannot guard this function");
	}

	lua_pushvalue(L, function_idx);
	lua_pushinteger(L, static_cast<lua_Integer>(guard));
	lua_pushcclosure(L, guarded, own_upvalues + 2);
	lua_replace(L, function_idx);
}

// -- Protected calls --

// Lua calls an xpcall message handler before it unwinds, so for an error
// raised by the hook the handler would run inside the hook, where Lua
// keeps hooks disabled (ldo.c luaD_hook). A handler that loops there
// could never be stopped. Once a limit has tripped the script's handler
// is skipped and the error object passes through as is.
int GuardedMessageHandler(lua_State* L)
{
	lua_settop(L, 1);

	const auto* engine = EngineFromState(L);
	if (engine && engine->LimitError()) {
		return 1;
	}

	lua_pushvalue(L, lua_upvalueindex(1));
	lua_insert(L, 1);
	lua_call(L, 1, 1);
	return 1;
}

// finishpcall() in lbaselib.c, with one addition: a limit error is not
// handed to the script as a result. It is raised again, here and in every
// protected call further out, until the script has unwound completely.
int FinishProtectedCall(lua_State* L, const int status, const lua_KContext extra)
{
	RaiseIfLimitTripped(L);

	if (status != LUA_OK && status != LUA_YIELD) {
		lua_pushboolean(L, 0);
		lua_pushvalue(L, -2);
		return 2;
	}
	return lua_gettop(L) - static_cast<int>(extra);
}

// pcall and xpcall are written out here (after luaB_pcall and
// luaB_xpcall in lbaselib.c) because the stock ones return through their
// own continuation when the called function has yielded, which leaves no
// place for the check above.
int ProtectedCall(lua_State* L)
{
	ChargeWork(L, CallWork(L));

	luaL_checkany(L, 1);
	lua_pushboolean(L, 1);
	lua_insert(L, 1);
	const auto status = lua_pcallk(
	        L, lua_gettop(L) - 2, LUA_MULTRET, 0, 0, FinishProtectedCall);
	return FinishProtectedCall(L, status, 0);
}

int ProtectedCallWithHandler(lua_State* L)
{
	ChargeWork(L, CallWork(L));

	const int top = lua_gettop(L);
	luaL_checktype(L, 2, LUA_TFUNCTION);
	lua_pushvalue(L, 2);
	lua_pushcclosure(L, GuardedMessageHandler, 1);
	lua_replace(L, 2);

	lua_pushboolean(L, 1);
	lua_pushvalue(L, 1);
	lua_rotate(L, 3, 2);
	const auto status = lua_pcallk(L, top - 2, LUA_MULTRET, 2, 2, FinishProtectedCall);
	return FinishProtectedCall(L, status, 2);
}

// -- Coroutines --

int FinishCoroutineBody(lua_State* L, const int status,
                        [[maybe_unused]] const lua_KContext ctx)
{
	if (status != LUA_OK && status != LUA_YIELD) {
		return lua_error(L);
	}
	return lua_gettop(L);
}

// Runs a script coroutine's body (upvalue 1) under a protected call and
// rethrows its errors. An error raised by the hook would otherwise kill
// the thread with hooks still disabled, and coroutine.wrap/close then
// run the thread's pending __close handlers in that state, where a
// looping handler cannot be stopped. Catching here restores the hook
// state and closes those variables first (ldo.c luaD_pcall).
int GuardedCoroutineBody(lua_State* L)
{
	lua_pushvalue(L, lua_upvalueindex(1));
	lua_insert(L, 1);
	const auto status = lua_pcallk(
	        L, lua_gettop(L) - 1, LUA_MULTRET, 0, 0, FinishCoroutineBody);
	return FinishCoroutineBody(L, status, 0);
}

// coroutine.create and coroutine.wrap (upvalue 1; upvalue 2 says which).
// Every thread has its own hook countdown, so the last instructions of
// each one, up to HookInterval - 1, are never counted, and a tree of
// short-lived coroutines could run without ever reaching the hook. A new
// thread is charged one interval up front to cover them.
int GuardedCoroutineFactory(lua_State* L)
{
	luaL_checktype(L, 1, LUA_TFUNCTION);
	ChargeWork(L, CallWork(L) + LuaEngine::HookInterval);

	const bool is_wrap = lua_toboolean(L, lua_upvalueindex(2));

	lua_pushvalue(L, lua_upvalueindex(1));
	lua_pushvalue(L, 1);
	lua_pushcclosure(L, GuardedCoroutineBody, 1);
	lua_call(L, 1, 1);

	// What wrap returns resumes the thread when called, and has to
	// check the limits like coroutine.resume does.
	if (is_wrap) {
		GuardTop(L, Guard::Flat);
	}
	return 1;
}

// -- gmatch --

// Upvalues of a guarded gmatch iterator: the stock iterator's own three
// (subject, pattern, its state), then the iterator, then where the
// measuring stands. The measuring keeps its own cursor because the stock
// state is private to lstrlib.c; both move by the same rules.
constexpr int GmatchSubject   = 1;
constexpr int GmatchPattern   = 2;
constexpr int GmatchIterator  = 4;
constexpr int GmatchPosition  = 5;
constexpr int GmatchLastMatch = 6;

constexpr lua_Integer NoLastMatch = -1;

int GuardedGmatchStep(lua_State* L)
{
	ChargeWork(L, 1);

	size_t subject_len  = 0;
	size_t pattern_len  = 0;
	const char* subject = lua_tolstring(L,
	                                    lua_upvalueindex(GmatchSubject),
	                                    &subject_len);
	const char* pattern = lua_tolstring(L,
	                                    lua_upvalueindex(GmatchPattern),
	                                    &pattern_len);

	const auto last_match = lua_tointeger(L, lua_upvalueindex(GmatchLastMatch));
	GmatchCursor cursor = {};
	cursor.position     = static_cast<size_t>(
	        lua_tointeger(L, lua_upvalueindex(GmatchPosition)));
	cursor.last_match = last_match == NoLastMatch
	                          ? PatternWork::NoMatch
	                          : static_cast<size_t>(last_match);

	const auto work = MeasureGmatchStep(std::string_view(subject, subject_len),
	                                    std::string_view(pattern, pattern_len),
	                                    cursor,
	                                    MaxPatternSteps);
	if (const auto units = PatternWorkUnits(L, work); units > 0) {
		ChargeWork(L, units);
	}

	lua_pushinteger(L, static_cast<lua_Integer>(cursor.position));
	lua_replace(L, lua_upvalueindex(GmatchPosition));
	lua_pushinteger(L,
	                cursor.last_match == PatternWork::NoMatch
	                        ? NoLastMatch
	                        : static_cast<lua_Integer>(cursor.last_match));
	lua_replace(L, lua_upvalueindex(GmatchLastMatch));

	const auto iterator = lua_tocfunction(L, lua_upvalueindex(GmatchIterator));
	return iterator(L);
}

// string.gmatch (upvalue 1). Creating the iterator is cheap; the matching
// happens in the iterator, one match per call, and is measured there.
int GuardedGmatch(lua_State* L)
{
	ChargeWork(L, CallWork(L));
	ChargeWork(L, ArgumentWork(L));

	const int arguments = lua_gettop(L);
	luaL_checkstack(L, arguments + 8, "too many arguments");

	// Read before the iterator lands on the stack behind the arguments.
	const auto init = OptionalIntegerAt(L, 3, 1);

	lua_pushvalue(L, lua_upvalueindex(1));
	for (int i = 1; i <= arguments; ++i) {
		lua_pushvalue(L, i);
	}
	lua_call(L, arguments, 1);
	const int iterator_idx = lua_gettop(L);

	// The stock function has accepted the arguments, so the first two
	// are strings or numbers and the third, if any, an integer.
	const auto subject = TextAt(L, 1);
	if (!subject || !init || !lua_iscfunction(L, iterator_idx)) {
		return luaL_error(L, "sandbox: unexpected gmatch iterator");
	}
	const auto start = std::min(StartOffset(*init, subject->size()),
	                            subject->size() + 1);

	for (int i = 1; i <= MaxOwnUpvalues; ++i) {
		if (lua_getupvalue(L, iterator_idx, i) == nullptr) {
			return luaL_error(L, "sandbox: unexpected gmatch iterator");
		}
	}
	lua_pushvalue(L, iterator_idx);
	lua_pushinteger(L, static_cast<lua_Integer>(start));
	lua_pushinteger(L, NoLastMatch);
	lua_pushcclosure(L, GuardedGmatchStep, GmatchLastMatch);
	return 1;
}

// -- Setting up the libraries --

// Replaces the library function at the top of the stack with what the
// script gets to call.
void ExposeTop(lua_State* L, const Guard guard)
{
	switch (guard) {
	case Guard::StringGmatch: lua_pushcclosure(L, GuardedGmatch, 1); break;
	case Guard::CoroutineCreate:
	case Guard::CoroutineWrap:
		lua_pushboolean(L, guard == Guard::CoroutineWrap);
		lua_pushcclosure(L, GuardedCoroutineFactory, 2);
		break;
	case Guard::ProtectedCall:
		lua_pop(L, 1);
		lua_pushcfunction(L, ProtectedCall);
		break;
	case Guard::ProtectedCallWithHandler:
		lua_pop(L, 1);
		lua_pushcfunction(L, ProtectedCallWithHandler);
		break;
	case Guard::Print:
		// Stock print writes to the host's stdout, past the caps
		// and the escaping the log functions apply.
		lua_pop(L, 1);
		PushGuardedFunction(L, LuaPrint);
		break;
	default: GuardTop(L, guard); break;
	}
}

const Entry* FindEntry(const std::span<const Entry> entries,
                       const std::string_view name)
{
	const auto it = std::find_if(entries.begin(),
	                             entries.end(),
	                             [&](const Entry& entry) {
		                             return name == entry.name;
	                             });
	return it == entries.end() ? nullptr : &*it;
}

// Goes through the library table at the top of the stack: a listed
// function is replaced by its guarded form, any other function is
// removed, and other values (math.pi, utf8.charpattern, _VERSION) stay.
// Assigning to existing fields during a traversal is allowed.
void GuardLibraryTable(lua_State* L, const std::span<const Entry> entries)
{
	const int table_idx = lua_gettop(L);
	size_t exposed      = 0;

	lua_pushnil(L);
	while (lua_next(L, table_idx) != 0) {
		if (!lua_isfunction(L, -1)) {
			lua_pop(L, 1);
			continue;
		}

		const Entry* entry = nullptr;
		if (lua_type(L, -2) == LUA_TSTRING) {
			entry = FindEntry(entries, lua_tostring(L, -2));
		}

		if (entry) {
			ExposeTop(L, entry->guard);
			++exposed;
		} else {
			lua_pop(L, 1);
			lua_pushnil(L);
		}
		lua_pushvalue(L, -2);
		lua_insert(L, -2);
		lua_settable(L, table_idx);
	}

	// A listed function the library does not have: the list is out of
	// step with the Lua version, and a script would find a hole.
	if (exposed != entries.size()) {
		luaL_error(L, "sandbox: a listed library function is missing");
	}
}

void OpenLibrary(lua_State* L, const char* name, const lua_CFunction open,
                 const std::span<const Entry> entries)
{
	luaL_requiref(L, name, open, 1);
	GuardLibraryTable(L, entries);
	lua_pop(L, 1);
}

// The string metatable carries the arithmetic metamethods that turn
// "10" + 1 into 11. They read their string operands to the end like any
// other library function.
void GuardStringMetatable(lua_State* L)
{
	lua_pushliteral(L, "");
	if (!lua_getmetatable(L, -1)) {
		lua_pop(L, 1);
		return;
	}
	const int metatable_idx = lua_gettop(L);

	lua_pushnil(L);
	while (lua_next(L, metatable_idx) != 0) {
		if (!lua_iscfunction(L, -1)) {
			lua_pop(L, 1);
			continue;
		}
		GuardTop(L, Guard::Arguments);
		lua_pushvalue(L, -2);
		lua_insert(L, -2);
		lua_settable(L, metatable_idx);
	}
	lua_pop(L, 2);
}

} // namespace

void PushGuardedFunction(lua_State* L, const lua_CFunction fn)
{
	lua_pushcfunction(L, fn);
	GuardTop(L, Guard::Arguments);
}

int OpenSandboxLibraries(lua_State* L)
{
	// os, io, debug and package are not opened at all.
	OpenLibrary(L, LUA_GNAME, luaopen_base, BaseFunctions);
	OpenLibrary(L, LUA_TABLIBNAME, luaopen_table, TableFunctions);
	OpenLibrary(L, LUA_STRLIBNAME, luaopen_string, StringFunctions);
	OpenLibrary(L, LUA_MATHLIBNAME, luaopen_math, MathFunctions);
	OpenLibrary(L, LUA_COLIBNAME, luaopen_coroutine, CoroutineFunctions);
	OpenLibrary(L, LUA_UTF8LIBNAME, luaopen_utf8, Utf8Functions);

	GuardStringMetatable(L);
	return 0;
}

} // namespace Lua
