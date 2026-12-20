// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "lua/lua_engine.h"

#include <cstdlib>

extern "C" {
#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"
}

namespace {

constexpr int HookInterval = 1000;

static_assert(LUA_EXTRASPACE >= sizeof(void*));

// Subject and pattern caps for the pattern-matching functions.
// The Lua pattern matcher runs entirely in one C call, which neither
// the instruction hook nor the wall-clock watchdog can preempt, so
// the cost has to be bounded before the call runs.
constexpr size_t MaxPatternSubjectLen = 64 * 1024;
constexpr size_t MaxPatternLen        = 1024;

// Worst-case backtracking cost is ~ subject_len ^ quantifiers. We
// bound it in bits: quantifiers * bit_length(subject_len). 24 bits
// is roughly 1.6e7 match steps, well under a second.
constexpr int MaxPatternCostBits = 24;

static int BitLength(size_t n)
{
	int bits = 0;
	while (n > 0) {
		++bits;
		n >>= 1;
	}
	return bits;
}

// Counts the unbounded quantifiers (* + -) that act as pattern
// operators. Escaped quantifiers (%* etc.) and any * + - inside a
// [set] are literals and are skipped. These are the only constructs
// that drive n^q backtracking; ? is bounded and ignored.
static int CountUnboundedQuantifiers(const char* p, size_t len)
{
	int count   = 0;
	bool in_set = false;

	for (size_t i = 0; i < len; ++i) {
		const char c = p[i];

		if (c == '%') {
			++i;
			continue;
		}

		if (in_set) {
			if (c == ']') {
				in_set = false;
			}
			continue;
		}

		if (c == '[') {
			in_set = true;
			if (i + 1 < len && p[i + 1] == '^') {
				++i;
			}
			if (i + 1 < len && p[i + 1] == ']') {
				++i;
			}
			continue;
		}

		if (c == '*' || c == '+' || c == '-') {
			++count;
		}
	}
	return count;
}

// Validates argument 1 (subject) and argument 2 (pattern) for all
// four pattern functions before the matcher runs.
static void CheckPatternComplexity(lua_State* L)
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

	const int quantifiers = CountUnboundedQuantifiers(pattern_p, pattern_len);
	const long long cost_bits = static_cast<long long>(quantifiers) *
	                            BitLength(subject_len);
	if (cost_bits > MaxPatternCostBits) {
		luaL_error(L,
		           "pattern too complex for subject length "
		           "(%d quantifiers over %d bytes)",
		           quantifiers,
		           static_cast<int>(subject_len));
	}
}

// Wraps a string library function with the complexity check. Stores
// the original as an upvalue, checks, then tail-calls the original.
static int GuardedPatternFunc(lua_State* L)
{
	CheckPatternComplexity(L);
	lua_pushvalue(L, lua_upvalueindex(1));
	lua_insert(L, 1);
	lua_call(L, lua_gettop(L) - 1, LUA_MULTRET);
	return lua_gettop(L);
}

} // namespace

namespace Lua {

static std::string SafeErrorString(lua_State* L, int idx)
{
	const char* s = lua_tostring(L, idx);
	if (s) {
		return s;
	}
	const int t = lua_type(L, idx);
	return std::string("(non-string error: ") + lua_typename(L, t) + ")";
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

static void CheckLimitsOrRaise(lua_State* L)
{
	auto* engine = EngineFromState(L);
	if (!engine) {
		return;
	}

	const auto* reason = engine->CheckLimits(HookInterval);
	if (reason) {
		RaiseLimitError(L, reason);
	}
}

static void InstructionHook(lua_State* L, [[maybe_unused]] lua_Debug* ar)
{
	CheckLimitsOrRaise(L);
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

LuaEngine::LuaEngine(const size_t memory_cap)
{
	alloc_state.cap = memory_cap;
	CreateState();
	SetInstructionLimit(DefaultInstructionLimit);
}

LuaEngine::~LuaEngine()
{
	DestroyState();
}

void LuaEngine::CreateState()
{
#if LUA_VERSION_NUM >= 505
	state = lua_newstate(LuaAllocator, &alloc_state, 0);
#else
	state = lua_newstate(LuaAllocator, &alloc_state);
#endif
	if (!state) {
		return;
	}

	*static_cast<LuaEngine**>(lua_getextraspace(state)) = this;

	// Open only the safe subset of standard libraries.
	// os, io, debug, package are deliberately excluded.
	luaL_requiref(state, "_G", luaopen_base, 1);
	lua_getfield(state, -1, "xpcall");
	lua_pushcclosure(state, GuardedXpcall, 1);
	lua_setfield(state, -2, "xpcall");
	lua_pop(state, 1);
	luaL_requiref(state, LUA_TABLIBNAME, luaopen_table, 1);
	lua_pop(state, 1);
	luaL_requiref(state, LUA_STRLIBNAME, luaopen_string, 1);

	// Pattern matcher runs in C, invisible to both instruction
	// hook and wall-clock watchdog - bound cost before entry.
	const char* pattern_funcs[] = {"find", "match", "gmatch", "gsub", nullptr};
	for (const char** fn = pattern_funcs; *fn; ++fn) {
		lua_getfield(state, -1, *fn);
		lua_pushcclosure(state, GuardedPatternFunc, 1);
		lua_setfield(state, -2, *fn);
	}

	// string.dump serializes a function to bytecode. load is
	// blocked but string.dump still leaks internals and creates
	// an exfil channel. Remove it.
	lua_pushnil(state);
	lua_setfield(state, -2, "dump");

	lua_pop(state, 1);
	luaL_requiref(state, LUA_MATHLIBNAME, luaopen_math, 1);
	lua_pop(state, 1);
	luaL_requiref(state, LUA_COLIBNAME, luaopen_coroutine, 1);
	const char* thread_funcs[] = {"create", "wrap", nullptr};
	for (const char** fn = thread_funcs; *fn; ++fn) {
		lua_getfield(state, -1, *fn);
		lua_pushcclosure(state, GuardedCoroutineFactory, 1);
		lua_setfield(state, -2, *fn);
	}
	lua_pop(state, 1);
	luaL_requiref(state, LUA_UTF8LIBNAME, luaopen_utf8, 1);
	lua_pop(state, 1);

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
		lua_pushnil(state);
		lua_setglobal(state, *fn);
	}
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
	DestroyState();

	alloc_state.current   = 0;
	alloc_state.peak      = 0;
	instructions_executed = 0;
	has_loaded_script     = false;

	CreateState();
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

void LuaEngine::SeedRandom(const int64_t seed)
{
	if (!state) {
		return;
	}

	lua_getglobal(state, "math");
	if (!lua_istable(state, -1)) {
		lua_pop(state, 1);
		return;
	}
	lua_getfield(state, -1, "randomseed");
	lua_pushinteger(state, static_cast<lua_Integer>(seed));
	lua_pcall(state, 1, 0, 0);
	lua_pop(state, 1);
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

ScriptResult LuaEngine::LoadScript(const std::string& source, const std::string& name)
{
	if (!state) {
		return {false, "Lua state not initialized"};
	}

	instructions_executed = 0;
	exec_start            = Clock::now();
	RearmLimits();

	// "t" flag: reject bytecode, accept only text source.
	const auto status = luaL_loadbufferx(
	        state, source.data(), source.size(), name.c_str(), "t");
	if (status != LUA_OK) {
		ScriptResult result = {false, SafeErrorString(state, -1)};
		lua_pop(state, 1);
		return result;
	}

	// Store the compiled chunk in the registry for coroutine use.
	lua_setfield(state, LUA_REGISTRYINDEX, "LoadedChunk");
	has_loaded_script = true;
	return {true, {}};
}

ScriptResult LuaEngine::RunScript(const std::string& source, const std::string& name)
{
	auto load_result = LoadScript(source, name);
	if (!load_result.ok) {
		return load_result;
	}

	lua_getfield(state, LUA_REGISTRYINDEX, "LoadedChunk");
	if (lua_isnil(state, -1)) {
		lua_pop(state, 1);
		return {false, "no script loaded"};
	}

	exec_start            = Clock::now();
	instructions_executed = 0;

	const auto exec_status = lua_pcall(state, 0, 0, 0);

	// The error object can be replaced on the way out (a __close handler
	// failing in turn, out of memory), so report the limit itself.
	if (limit_error) {
		if (exec_status != LUA_OK) {
			lua_pop(state, 1);
		}
		return {false, limit_error};
	}

	if (exec_status != LUA_OK) {
		ScriptResult result = {false, SafeErrorString(state, -1)};
		lua_pop(state, 1);
		return result;
	}

	return {true, {}};
}

} // namespace Lua
