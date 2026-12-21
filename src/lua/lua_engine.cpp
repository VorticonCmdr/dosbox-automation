// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "lua/lua_engine.h"

#include "lua/lua_sandbox.h"

#include "misc/logging.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <utility>

extern "C" {
#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"
}

namespace {

constexpr const char* LoadedChunkKey = "LoadedChunk";

static_assert(LUA_EXTRASPACE >= sizeof(void*));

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
LuaEngine* EngineFromState(lua_State* L)
{
	return *static_cast<LuaEngine**>(lua_getextraspace(L));
}

static void InstructionHook(lua_State* L, lua_Debug* ar);

// Raises the limit error on L and drops L's count interval to 1. From
// then on the hook fires before every VM instruction of this thread,
// so whatever catches the error (a __close handler run while unwinding,
// the code after a failed coroutine.resume) cannot execute anything and
// the unwind only ever consumes frames.
//
// That stops one thread. The others are stopped where they could get
// control back: pcall, xpcall, coroutine.resume and every other guarded
// call raise the error again when they see a tripped limit, before they
// start and after they return (lua_sandbox.cpp).
static int RaiseLimitError(lua_State* L, const char* reason)
{
	lua_sethook(L, InstructionHook, LUA_MASKCOUNT, 1);
	lua_pushstring(L, reason);
	return lua_error(L);
}

void ChargeWork(lua_State* L, const int64_t units)
{
	auto* engine = EngineFromState(L);
	if (!engine) {
		return;
	}

	const auto* reason = engine->CheckLimits(units);
	if (reason) {
		RaiseLimitError(L, reason);
	}
}

void RaiseIfLimitTripped(lua_State* L)
{
	const auto* engine = EngineFromState(L);
	if (engine && engine->LimitError()) {
		RaiseLimitError(L, engine->LimitError());
	}
}

static void InstructionHook(lua_State* L, [[maybe_unused]] lua_Debug* ar)
{
	ChargeWork(L, LuaEngine::HookInterval);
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

// A seed for the string hash that a script cannot know in advance. With
// a fixed one, keys that all land in the same hash chain can be worked
// out once and reused against every instance.
static uint32_t RandomHashSeed()
{
	try {
		return std::random_device{}();
	} catch (...) {
		// No entropy source. The clock is a weak seed, but still not
		// one a script author can predict.
		const auto ticks =
		        std::chrono::steady_clock::now().time_since_epoch().count();
		return static_cast<uint32_t>(ticks ^ (ticks >> 32));
	}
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
LuaEngine::StateHandle LuaEngine::NewState(const size_t cap,
                                           const std::optional<uint32_t> hash_seed)
{
	StateHandle fresh = {};
	fresh.alloc       = std::make_unique<AllocState>();
	fresh.alloc->cap  = cap;

#if LUA_VERSION_NUM >= 505
	fresh.state = lua_newstate(LuaAllocator,
	                           fresh.alloc.get(),
	                           hash_seed ? *hash_seed : RandomHashSeed());
#else
	fresh.state = lua_newstate(LuaAllocator, fresh.alloc.get());
#endif
	if (!fresh.state) {
		fresh.error = "not enough memory";
		return fresh;
	}

	lua_atpanic(fresh.state, Panic);
	*static_cast<LuaEngine**>(lua_getextraspace(fresh.state)) = this;

	const auto opened = CallProtected(fresh.state, OpenSandboxLibraries, nullptr);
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
	// full cap, and from here on under the block cap.
	alloc_state->cap       = memory_cap;
	alloc_state->block_cap = MaxBlockBytes;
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

	// Shrinking a block must never fail (Lua relies on it), so only
	// requests that grow are held against the caps.
	const bool grows = ptr == nullptr || nsize > osize;
	if (grows && nsize > as->block_cap) {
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
	loaded_hash_seed.reset();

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
	// math.randomseed is reached through its guard like any other
	// library function, and the guard looks at the wall clock. This is
	// the host calling, with no slice running.
	exec_start = Clock::now();
	return CallProtected(state, SeedMathRandom, &seed);
}

const char* LuaEngine::CheckLimits(const int64_t count)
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

// The parser reads the chunk through this, a piece at a time. Between
// two pieces it has parsed one of them, which is the only place a
// compile can be stopped: lua_load runs no hook.
struct ChunkReader {
	// Small enough that the slowest piece measured (identifiers looked
	// up through 200 nested functions of 200 locals each) stays in the
	// low milliseconds.
	static constexpr size_t PieceBytes = 256;

	std::string_view rest                          = {};
	std::chrono::steady_clock::time_point deadline = {};
};

// A lua_Reader. Raising from a reader is safe: lua_load runs the parser
// in protected mode and frees its buffers whatever the outcome
// (ldo.c luaD_protectedparser).
const char* ReadChunkPiece(lua_State* L, void* data, size_t* size)
{
	auto* reader = static_cast<ChunkReader*>(data);

	if (std::chrono::steady_clock::now() > reader->deadline) {
		luaL_error(L,
		           "script takes too long to compile (limit %d ms)",
		           static_cast<int>(LuaEngine::CompileTimeLimitMs));
	}

	const auto piece = reader->rest.substr(0, ChunkReader::PieceBytes);
	reader->rest.remove_prefix(piece.size());

	*size = piece.size();
	return piece.empty() ? nullptr : piece.data();
}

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

	ChunkReader reader = {};
	reader.rest        = *request->source;
	reader.deadline = std::chrono::steady_clock::now() +
	                  std::chrono::milliseconds(LuaEngine::CompileTimeLimitMs);

	// Editors on Windows put a UTF-8 byte order mark in front of the
	// text. The parser takes it for a stray character.
	constexpr std::string_view ByteOrderMark = "\xEF\xBB\xBF";
	if (reader.rest.starts_with(ByteOrderMark)) {
		reader.rest.remove_prefix(ByteOrderMark.size());
	}

	// "t" flag: reject bytecode, accept only text source.
	const auto status =
	        lua_load(L, ReadChunkPiece, &reader, request->name->c_str(), "t");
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

	// The block cap is for running scripts; see AllocState.
	alloc_state->block_cap = NoBlockCap;
	auto result            = Compile(state, source, name);
	alloc_state->block_cap = MaxBlockBytes;
	if (!result.ok) {
		return result;
	}

	loaded_source     = source;
	loaded_name       = name;
	has_loaded_script = true;
	return result;
}

ScriptResult LuaEngine::ReplaceScript(const std::string& source,
                                      const std::string& name,
                                      const std::optional<uint32_t> hash_seed)
{
	// The current state has to outlive the compile: a failed load keeps
	// the loaded script, and status still reads the output table of its
	// last run. So two states exist until the swap, and the new one gets
	// a smaller cap for that time, which bounds the pair at
	// memory_cap + CompileBudgetBytes instead of twice memory_cap.
	auto fresh = NewState(std::min(memory_cap, CompileBudgetBytes), hash_seed);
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
	loaded_hash_seed  = hash_seed;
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
	return ReplaceScript(loaded_source, loaded_name, loaded_hash_seed);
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
