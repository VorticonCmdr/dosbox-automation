// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "lua/lua_engine.h"

#include "misc/logging.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <utility>

extern "C" {
#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"
}

namespace {

constexpr int HookInterval = 1000;

constexpr const char* LoadedChunkKey = "LoadedChunk";

static_assert(LUA_EXTRASPACE >= sizeof(void*));

// Subject and pattern caps for the pattern-matching functions.
// The Lua pattern matcher runs entirely in one C call, which neither
// the instruction hook nor the wall-clock watchdog can preempt, so
// the cost has to be bounded before the call runs.
constexpr size_t MaxPatternSubjectLen = 64 * 1024;
constexpr size_t MaxPatternLen        = 1024;

// Worst-case number of ways the matcher can place a pattern on the
// subject, in bits. 25 bits is about 3.4e7 placements; an unoptimised
// build walks those in roughly a quarter of a second.
constexpr double MaxPatternCostBits = 25.0;

enum class PatternFunction { Find, Match, Gmatch, Gsub };

struct PatternShape {
	// Items repeated with * + - and %b, which scans to the end of the
	// subject the same way.
	int unbounded = 0;
	// Items made optional with ?. Each one doubles the paths to try.
	int optional  = 0;
	bool anchored = false;
};

// Index just past the [set] that opens at p[i]. Mirrors classEnd() in
// lstrlib.c: the first character after [ or [^ belongs to the set even
// when it is ], and % escapes the next character.
size_t SkipSet(const std::string_view p, size_t i)
{
	++i;
	if (i < p.size() && p[i] == '^') {
		++i;
	}
	do {
		if (i >= p.size()) {
			return p.size();
		}
		if (p[i] == '%') {
			++i;
		}
		++i;
	} while (i < p.size() && p[i] != ']');

	return i < p.size() ? i + 1 : p.size();
}

// Walks the pattern item by item the way match() in lstrlib.c does and
// counts the quantifiers that can make it backtrack. A quantifier on the
// last item never does: once the item has matched, the empty rest of
// the pattern succeeds at the first attempt. A pattern the matcher will
// reject as malformed can return anything, it never reaches the matcher.
PatternShape AnalysePattern(const std::string_view p, const bool anchor_applies)
{
	PatternShape shape = {};
	size_t i           = 0;

	if (anchor_applies && p.starts_with('^')) {
		shape.anchored = true;
		i              = 1;
	}

	int trailing_unbounded = 0;
	int trailing_optional  = 0;

	while (i < p.size()) {
		const char c = p[i];

		if (c == '(' || c == ')') {
			++i;
			continue;
		}

		shape.unbounded += std::exchange(trailing_unbounded, 0);
		shape.optional += std::exchange(trailing_optional, 0);

		if (c == '%') {
			if (i + 1 >= p.size()) {
				break;
			}
			const char escaped = p[i + 1];
			if (escaped == 'b') {
				++shape.unbounded;
				i += 4;
				continue;
			}
			if (escaped == 'f') {
				i += 2;
				if (i < p.size() && p[i] == '[') {
					i = SkipSet(p, i);
				}
				continue;
			}
			i += 2;
			if (escaped >= '0' && escaped <= '9') {
				continue;
			}
		} else if (c == '[') {
			i = SkipSet(p, i);
		} else {
			++i;
		}

		if (i >= p.size()) {
			break;
		}
		const char quantifier = p[i];
		if (quantifier == '*' || quantifier == '+' || quantifier == '-') {
			++trailing_unbounded;
			++i;
		} else if (quantifier == '?') {
			++trailing_optional;
			++i;
		}
	}

	return shape;
}

// log2 of the number of placements the matcher may have to try. The
// start position and the end of every repeated item form a
// non-decreasing sequence of offsets into the subject; there are
// C(n + k, k) of those for k positions over n bytes. An unanchored
// search tries every start, which is one more position. gsub and gmatch
// rescan from each match end, so they count as unanchored too.
double PatternCostBits(const PatternShape& shape, const size_t subject_len)
{
	const int positions = shape.unbounded + (shape.anchored ? 0 : 1);
	const auto n        = static_cast<double>(subject_len);

	double bits = shape.optional;
	for (int i = 1; i <= positions; ++i) {
		bits += std::log2((n + i) / i);
	}
	return bits;
}

// Validates argument 1 (subject) and argument 2 (pattern) for all
// four pattern functions before the matcher runs.
void CheckPatternComplexity(lua_State* L, const PatternFunction function)
{
	size_t subject_len = 0;
	luaL_checklstring(L, 1, &subject_len);

	size_t pattern_len    = 0;
	const char* pattern_p = luaL_checklstring(L, 2, &pattern_len);

	if (subject_len > MaxPatternSubjectLen) {
		luaL_error(L,
		           "string too long for pattern operation (%d bytes, limit %d)",
		           static_cast<int>(subject_len),
		           static_cast<int>(MaxPatternSubjectLen));
	}

	if (pattern_len > MaxPatternLen) {
		luaL_error(L,
		           "pattern too long (%d bytes, limit %d)",
		           static_cast<int>(pattern_len),
		           static_cast<int>(MaxPatternLen));
	}

	// string.find(s, p, init, true) is a plain substring search.
	const bool plain = function == PatternFunction::Find && lua_toboolean(L, 4);

	PatternShape shape = {};
	if (!plain) {
		shape = AnalysePattern(std::string_view(pattern_p, pattern_len),
		                       function != PatternFunction::Gmatch);
	}

	if (PatternCostBits(shape, subject_len) > MaxPatternCostBits) {
		luaL_error(L,
		           "pattern too complex for subject length "
		           "(%d quantifiers over %d bytes)",
		           shape.unbounded + shape.optional,
		           static_cast<int>(subject_len));
	}
}

} // namespace

namespace Lua {

std::string TruncateMessage(const std::string_view text, const size_t max_bytes)
{
	if (text.size() <= max_bytes) {
		return std::string(text);
	}
	return std::string(text.substr(0, max_bytes)) + "... (truncated)";
}

std::string ErrorString(lua_State* L, const int idx)
{
	switch (lua_type(L, idx)) {
	case LUA_TSTRING: {
		size_t len       = 0;
		const char* text = lua_tolstring(L, idx, &len);
		return TruncateMessage(std::string_view(text, len));
	}
	case LUA_TNUMBER: {
		// Not lua_tostring: it converts the stack slot to a string,
		// and that allocation can raise.
		if (lua_isinteger(L, idx)) {
			return std::to_string(lua_tointeger(L, idx));
		}
		char buf[40] = {};
		std::snprintf(buf, sizeof(buf), LUA_NUMBER_FMT, lua_tonumber(L, idx));
		return buf;
	}
	default:
		return std::string("(non-string error: ") +
		       lua_typename(L, lua_type(L, idx)) + ")";
	}
}

ScriptResult CallProtected(lua_State* L, const ProtectedFn fn, void* arg)
{
	if (!L) {
		return {false, "Lua state not initialized"};
	}

	// lua_checkstack reports failure instead of raising, and pushing a
	// C function without upvalues or a light userdata allocates nothing.
	if (!lua_checkstack(L, 3)) {
		return {false, "Lua stack exhausted"};
	}

	lua_pushcfunction(L, fn);
	lua_pushlightuserdata(L, arg);
	if (lua_pcall(L, 1, 0, 0) != LUA_OK) {
		ScriptResult result = {false, ErrorString(L, -1)};
		lua_pop(L, 1);
		return result;
	}
	return {true, {}};
}

// The engine pointer lives in the state's extra space. Lua copies it
// into every new thread, and reading it never allocates, so the limit
// path still works with the memory cap exhausted.
static LuaEngine* EngineFromState(lua_State* L)
{
	return *static_cast<LuaEngine**>(lua_getextraspace(L));
}

static void InstructionHook(lua_State* L, lua_Debug* ar);

// Raises the limit error on L and drops L's count interval to 1. From
// then on the hook fires before every VM instruction of this thread,
// so whatever catches the error (pcall, a __close handler run while
// unwinding, the code after a failed coroutine.resume) cannot execute
// anything and the unwind only ever consumes frames.
static int RaiseLimitError(lua_State* L, const char* reason)
{
	lua_sethook(L, InstructionHook, LUA_MASKCOUNT, 1);
	lua_pushstring(L, reason);
	return lua_error(L);
}

static void CheckLimitsOrRaise(lua_State* L, const int instruction_count = HookInterval)
{
	auto* engine = EngineFromState(L);
	if (!engine) {
		return;
	}

	const auto* reason = engine->CheckLimits(instruction_count);
	if (reason) {
		RaiseLimitError(L, reason);
	}
}

static void InstructionHook(lua_State* L, [[maybe_unused]] lua_Debug* ar)
{
	CheckLimitsOrRaise(L);
}

// Wraps a string library function (upvalue 1) with the complexity check,
// then tail-calls it. Upvalue 2 says which function it is.
static int GuardedPatternFunc(lua_State* L)
{
	// A loop of matcher calls runs few VM instructions per call, so the
	// count hook would see the wall clock only once every few hundred
	// calls. Look at it on every call instead.
	CheckLimitsOrRaise(L, 1);

	CheckPatternComplexity(L,
	                       static_cast<PatternFunction>(
	                               lua_tointeger(L, lua_upvalueindex(2))));
	lua_pushvalue(L, lua_upvalueindex(1));
	lua_insert(L, 1);
	lua_call(L, lua_gettop(L) - 1, LUA_MULTRET);
	return lua_gettop(L);
}

// Lua calls an xpcall message handler before it unwinds, so for an error
// raised by the hook the handler would run inside the hook, where Lua
// keeps hooks disabled (ldo.c luaD_hook). A handler that loops there
// could never be stopped. Once a limit has tripped the script's handler
// is skipped and the error object passes through as is.
static int GuardedMessageHandler(lua_State* L)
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

static int ReturnAll(lua_State* L, [[maybe_unused]] int status,
                     [[maybe_unused]] lua_KContext ctx)
{
	return lua_gettop(L);
}

// Stock xpcall (upvalue 1) with the handler swapped for the guarded one.
static int GuardedXpcall(lua_State* L)
{
	luaL_checktype(L, 2, LUA_TFUNCTION);
	lua_pushvalue(L, 2);
	lua_pushcclosure(L, GuardedMessageHandler, 1);
	lua_replace(L, 2);

	lua_pushvalue(L, lua_upvalueindex(1));
	lua_insert(L, 1);
	lua_callk(L, lua_gettop(L) - 1, LUA_MULTRET, 0, ReturnAll);
	return ReturnAll(L, LUA_OK, 0);
}

static int FinishCoroutineBody(lua_State* L, const int status,
                               [[maybe_unused]] lua_KContext ctx)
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
static int GuardedCoroutineBody(lua_State* L)
{
	lua_pushvalue(L, lua_upvalueindex(1));
	lua_insert(L, 1);
	const auto status = lua_pcallk(
	        L, lua_gettop(L) - 1, LUA_MULTRET, 0, 0, FinishCoroutineBody);
	return FinishCoroutineBody(L, status, 0);
}

// Wraps coroutine.create and coroutine.wrap (upvalue 1). Every thread
// has its own hook countdown, so up to HookInterval - 1 instructions of
// each one go unseen; a tree of short-lived coroutines could run without
// ever reaching the hook. A new thread is charged a full interval up
// front, which also refuses new threads once a limit has tripped.
static int GuardedCoroutineFactory(lua_State* L)
{
	luaL_checktype(L, 1, LUA_TFUNCTION);
	CheckLimitsOrRaise(L);

	lua_pushvalue(L, lua_upvalueindex(1));
	lua_pushvalue(L, 1);
	lua_pushcclosure(L, GuardedCoroutineBody, 1);
	lua_call(L, 1, 1);
	return 1;
}

// Last resort. Every host-side call that can raise is meant to run
// under CallProtected; if one does not, Lua calls this and then abort().
static int Panic(lua_State* L)
{
	const char* msg = lua_type(L, -1) == LUA_TSTRING
	                        ? lua_tostring(L, -1)
	                        : "(error object is not a string)";
	LOG_ERR("LUA: Unprotected error in the Lua host code, aborting: %s", msg);
	return 0;
}

// Opens the safe subset of the standard libraries and installs the
// guards. Runs under CallProtected: with a small memory cap the library
// tables alone can exhaust it.
static int OpenLibraries(lua_State* L)
{
	// os, io, debug, package are deliberately excluded.
	luaL_requiref(L, "_G", luaopen_base, 1);
	lua_getfield(L, -1, "xpcall");
	lua_pushcclosure(L, GuardedXpcall, 1);
	lua_setfield(L, -2, "xpcall");
	lua_pop(L, 1);
	luaL_requiref(L, LUA_TABLIBNAME, luaopen_table, 1);
	lua_pop(L, 1);
	luaL_requiref(L, LUA_STRLIBNAME, luaopen_string, 1);

	// Pattern matcher runs in C, invisible to both instruction
	// hook and wall-clock watchdog - bound cost before entry.
	const std::pair<const char*, PatternFunction> pattern_funcs[] = {
	        {  "find",   PatternFunction::Find},
	        { "match",  PatternFunction::Match},
	        {"gmatch", PatternFunction::Gmatch},
	        {  "gsub",   PatternFunction::Gsub},
	};
	for (const auto& [name, function] : pattern_funcs) {
		lua_getfield(L, -1, name);
		lua_pushinteger(L, static_cast<lua_Integer>(function));
		lua_pushcclosure(L, GuardedPatternFunc, 2);
		lua_setfield(L, -2, name);
	}

	// string.dump serializes a function to bytecode. load is
	// blocked but string.dump still leaks internals and creates
	// an exfil channel. Remove it.
	lua_pushnil(L);
	lua_setfield(L, -2, "dump");

	lua_pop(L, 1);
	luaL_requiref(L, LUA_MATHLIBNAME, luaopen_math, 1);
	lua_pop(L, 1);
	luaL_requiref(L, LUA_COLIBNAME, luaopen_coroutine, 1);
	const char* thread_funcs[] = {"create", "wrap", nullptr};
	for (const char** fn = thread_funcs; *fn; ++fn) {
		lua_getfield(L, -1, *fn);
		lua_pushcclosure(L, GuardedCoroutineFactory, 1);
		lua_setfield(L, -2, *fn);
	}
	lua_pop(L, 1);
	luaL_requiref(L, LUA_UTF8LIBNAME, luaopen_utf8, 1);
	lua_pop(L, 1);

	// getmetatable('') reaches the string metatable -> _G escape.
	// setmetatable must stay blocked for the limits as well: Lua runs
	// __gc finalizers with hooks disabled (lgc.c GCTM), so a finalizer
	// that loops could not be stopped, not even by lua_close.
	const char* blocked[] = {"dofile",
	                         "loadfile",
	                         "load",
	                         "require",
	                         "getmetatable",
	                         "setmetatable",
	                         "collectgarbage",
	                         "rawset",
	                         "rawget",
	                         "rawlen",
	                         "rawequal",
	                         nullptr};
	for (const char** fn = blocked; *fn; ++fn) {
		lua_pushnil(L);
		lua_setglobal(L, *fn);
	}
	return 0;
}

LuaEngine::LuaEngine(const size_t memory_cap) : memory_cap(memory_cap)
{
	AdoptState(NewState(memory_cap));
	SetInstructionLimit(DefaultInstructionLimit);
}

LuaEngine::~LuaEngine()
{
	DestroyState();
}

// A state that could not be set up completely is closed again, so the
// handle either holds a usable state or the reason there is none. The
// reason is not logged here: every caller has someone to report it to,
// and an engine with a cap too small for the libraries is not an event.
LuaEngine::StateHandle LuaEngine::NewState(const size_t cap)
{
	StateHandle fresh = {};
	fresh.alloc       = std::make_unique<AllocState>();
	fresh.alloc->cap  = cap;

#if LUA_VERSION_NUM >= 505
	fresh.state = lua_newstate(LuaAllocator, fresh.alloc.get(), 0);
#else
	fresh.state = lua_newstate(LuaAllocator, fresh.alloc.get());
#endif
	if (!fresh.state) {
		fresh.error = "not enough memory";
		return fresh;
	}

	lua_atpanic(fresh.state, Panic);
	*static_cast<LuaEngine**>(lua_getextraspace(fresh.state)) = this;

	const auto opened = CallProtected(fresh.state, OpenLibraries, nullptr);
	if (!opened.ok) {
		lua_close(fresh.state);
		fresh.state = nullptr;
		fresh.error = opened.error;
	}
	return fresh;
}

void LuaEngine::AdoptState(StateHandle fresh)
{
	DestroyState();

	alloc_state = std::move(fresh.alloc);
	state       = fresh.state;
	state_error = std::move(fresh.error);
	state_used  = false;

	// A state compiled into under CompileBudgetBytes runs under the
	// full cap.
	alloc_state->cap = memory_cap;
	++state_generation;
}

void LuaEngine::DestroyState()
{
	if (state) {
		lua_close(state);
		state = nullptr;
	}
}

void* LuaEngine::LuaAllocator(void* ud, void* ptr, size_t osize, size_t nsize)
{
	auto* as = static_cast<AllocState*>(ud);

	if (nsize == 0) {
		as->current -= osize;
		std::free(ptr);
		return nullptr;
	}

	if (ptr == nullptr) {
		if (as->current + nsize > as->cap) {
			return nullptr;
		}
		void* block = std::malloc(nsize);
		if (block) {
			as->current += nsize;
			if (as->current > as->peak) {
				as->peak = as->current;
			}
		}
		return block;
	}

	// Reallocation.
	const auto delta = nsize > osize ? nsize - osize : 0;
	if (delta > 0 && as->current + delta > as->cap) {
		return nullptr;
	}

	void* block = std::realloc(ptr, nsize);
	if (block) {
		as->current = as->current - osize + nsize;
		if (as->current > as->peak) {
			as->peak = as->current;
		}
	}
	return block;
}

void LuaEngine::Reset()
{
	// The old state goes first so the two never exist side by side.
	DestroyState();
	AdoptState(NewState(memory_cap));

	instructions_executed = 0;
	has_loaded_script     = false;
	loaded_source.clear();
	loaded_name.clear();

	RearmLimits();
}

void LuaEngine::ResetTimers()
{
	instructions_executed = 0;
	exec_start            = Clock::now();
	RearmLimits();
}

// Clears a tripped limit and puts the main thread's hook back on the
// normal interval; a trip leaves it at 1 (see RaiseLimitError). Threads
// created afterwards inherit the interval from the main thread.
void LuaEngine::RearmLimits()
{
	limit_error = nullptr;

	if (!state) {
		return;
	}

	if (instruction_limit > 0) {
		lua_sethook(state, InstructionHook, LUA_MASKCOUNT, HookInterval);
	} else {
		lua_sethook(state, nullptr, 0, 0);
	}
}

// The wall clock bounds one continuous execution slice on the emulation
// thread. Yielded time must not count, so each resume restarts the clock;
// the per-lifetime instruction budget is untouched.
void LuaEngine::MarkResumeStart()
{
	exec_start = Clock::now();
}

static int SeedMathRandom(lua_State* L)
{
	const auto* seed = static_cast<const int64_t*>(lua_touserdata(L, 1));

	lua_getglobal(L, "math");
	if (!lua_istable(L, -1)) {
		return 0;
	}
	lua_getfield(L, -1, "randomseed");
	lua_pushinteger(L, static_cast<lua_Integer>(*seed));
	lua_call(L, 1, 0);
	return 0;
}

ScriptResult LuaEngine::SeedRandom(int64_t seed)
{
	return CallProtected(state, SeedMathRandom, &seed);
}

const char* LuaEngine::CheckLimits(const int count)
{
	if (limit_error) {
		return limit_error;
	}

	instructions_executed += count;
	if (instruction_limit > 0 && instructions_executed > instruction_limit) {
		limit_error = "instruction limit exceeded";
		return limit_error;
	}

	if (wall_clock_limit_ms > 0) {
		const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
		        Clock::now() - exec_start);
		if (elapsed.count() > wall_clock_limit_ms) {
			limit_error = "wall-clock time limit exceeded";
			return limit_error;
		}
	}

	return nullptr;
}

void LuaEngine::SetWallClockLimit(const int64_t max_ms)
{
	wall_clock_limit_ms = max_ms;
}

void LuaEngine::SetInstructionLimit(const int64_t max_instructions)
{
	instruction_limit     = max_instructions;
	instructions_executed = 0;
	RearmLimits();
}

namespace {

struct CompileRequest {
	const std::string* source = nullptr;
	const std::string* name   = nullptr;
};

// Compiles the chunk and stores it in the registry for coroutine use.
// The parser protects itself, but storing the result can allocate.
int CompileChunk(lua_State* L)
{
	const auto* request = static_cast<const CompileRequest*>(
	        lua_touserdata(L, 1));

	// "t" flag: reject bytecode, accept only text source.
	const auto status = luaL_loadbufferx(L,
	                                     request->source->data(),
	                                     request->source->size(),
	                                     request->name->c_str(),
	                                     "t");
	if (status != LUA_OK) {
		return lua_error(L);
	}

	lua_setfield(L, LUA_REGISTRYINDEX, LoadedChunkKey);
	return 0;
}

ScriptResult Compile(lua_State* L, const std::string& source, const std::string& name)
{
	CompileRequest request = {&source, &name};
	return CallProtected(L, CompileChunk, &request);
}

} // namespace

ScriptResult LuaEngine::LoadScript(const std::string& source, const std::string& name)
{
	if (!state) {
		return {false, "Lua state not initialized"};
	}

	instructions_executed = 0;
	exec_start            = Clock::now();
	RearmLimits();

	auto result = Compile(state, source, name);
	if (!result.ok) {
		return result;
	}

	loaded_source     = source;
	loaded_name       = name;
	has_loaded_script = true;
	return result;
}

ScriptResult LuaEngine::ReplaceScript(const std::string& source,
                                      const std::string& name)
{
	// The current state has to outlive the compile: a failed load keeps
	// the loaded script, and status still reads the output table of its
	// last run. So two states exist until the swap, and the new one gets
	// a smaller cap for that time, which bounds the pair at
	// memory_cap + CompileBudgetBytes instead of twice memory_cap.
	auto fresh = NewState(std::min(memory_cap, CompileBudgetBytes));
	if (!fresh.state) {
		return {false, "could not create a Lua state: " + fresh.error};
	}

	auto result = Compile(fresh.state, source, name);
	if (!result.ok) {
		lua_close(fresh.state);
		return result;
	}

	// ReloadScript passes the stored strings themselves; the copies
	// are taken before anything is cleared.
	auto source_copy = source;
	auto name_copy   = name;

	AdoptState(std::move(fresh));
	loaded_source     = std::move(source_copy);
	loaded_name       = std::move(name_copy);
	has_loaded_script = true;

	instructions_executed = 0;
	exec_start            = Clock::now();
	RearmLimits();
	return result;
}

ScriptResult LuaEngine::ReloadScript()
{
	if (!has_loaded_script) {
		return {false, "no script loaded"};
	}
	return ReplaceScript(loaded_source, loaded_name);
}

static int RunLoadedChunk(lua_State* L)
{
	lua_getfield(L, LUA_REGISTRYINDEX, LoadedChunkKey);
	if (lua_isnil(L, -1)) {
		return luaL_error(L, "no script loaded");
	}
	lua_call(L, 0, 0);
	return 0;
}

ScriptResult LuaEngine::RunScript(const std::string& source, const std::string& name)
{
	auto load_result = LoadScript(source, name);
	if (!load_result.ok) {
		return load_result;
	}

	exec_start            = Clock::now();
	instructions_executed = 0;
	state_used            = true;

	auto result = CallProtected(state, RunLoadedChunk, nullptr);

	// The error object can be replaced on the way out (a __close handler
	// failing in turn, out of memory), so report the limit itself.
	if (limit_error) {
		return {false, limit_error};
	}
	return result;
}

} // namespace Lua
