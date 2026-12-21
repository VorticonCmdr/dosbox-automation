// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#ifndef DOSBOX_LUA_ENGINE_H
#define DOSBOX_LUA_ENGINE_H

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

struct lua_State;

namespace Lua {

struct ScriptResult {
	bool ok           = false;
	std::string error = {};
};

// Error messages are script-controlled and end up in status responses and
// log lines, so they are cut to this size wherever they are stored.
inline constexpr size_t MaxErrorMessageBytes = 4096;

// Returns text cut to max_bytes with a marker appended when it was longer.
std::string TruncateMessage(std::string_view text,
                            size_t max_bytes = MaxErrorMessageBytes);

// The error object at idx as a capped string. Never allocates in the Lua
// state, so it is safe to call outside a protected call.
std::string ErrorString(lua_State* L, int idx);

// Runs fn under lua_pcall with arg as its only argument (a light
// userdata) and no results. Every host-side sequence that can allocate
// in the Lua state goes through this: outside a protected call an
// out-of-memory error ends in the panic handler and abort().
using ProtectedFn = int (*)(lua_State* L);
ScriptResult CallProtected(lua_State* L, ProtectedFn fn, void* arg);

// Adds units of work to the instruction count of the script that runs in
// L and checks both limits. Once a limit has tripped this raises the
// limit error in L and does not return, so it has the same rules as any
// other call that can raise: nothing with a destructor in scope.
//
// The count hook only sees VM instructions. Whatever does its work inside
// a C function accounts for it here, before the work starts.
void ChargeWork(lua_State* L, int64_t units);

// Raises the limit error in L when a limit has tripped, in whichever
// thread that happened. Called wherever control comes back to a thread
// that was waiting on another one or on a protected call, so that no
// thread runs script code after the trip.
void RaiseIfLimitTripped(lua_State* L);

class LuaEngine;

// The engine that owns L, or nullptr for a state no engine has set up.
LuaEngine* EngineFromState(lua_State* L);

class LuaEngine {
public:
	static constexpr size_t DefaultMemoryCapBytes    = 16 * 1024 * 1024;

	// Cap of a new state while ReplaceScript compiles into it. The
	// largest source the API accepts (ScriptValidator::MaxBodySize,
	// 256 KB) compiles in about 4 MB at worst: a chunk of nothing but
	// distinct global names or string constants.
	static constexpr size_t CompileBudgetBytes = 8 * 1024 * 1024;

	static constexpr int64_t DefaultInstructionLimit = 1000000;
	static constexpr int64_t DefaultWallClockLimitMs = 5000;

	// VM instructions between two runs of the count hook, in every
	// thread. The hook is the only place the wall clock is looked at
	// while plain Lua code runs, and one instruction is not always
	// cheap: joining or comparing two strings, or turning a string of
	// digits into a number, takes time in proportion to their length
	// (about 9 ms for the longest string MaxBlockBytes allows). The
	// interval times that is how far a script can overrun the wall
	// clock limit without calling a single library function.
	static constexpr int HookInterval = 16;

	// Largest single block a running script can allocate. This caps
	// the length of a string, the size of a table part and the depth
	// of the stack, and with them what one VM instruction or one
	// library call can cost. 2 MB holds two joined memory reads of the
	// largest size the API returns (1 MB each).
	static constexpr size_t MaxStringBytes = 2 * 1024 * 1024;
	static constexpr size_t MaxBlockBytes  = MaxStringBytes + 64 * 1024;

	// A script that has not compiled after this long is refused. The
	// parser cannot be interrupted, but it asks for its input in pieces
	// and the clock is checked between them. The largest body the API
	// accepts compiles in a few milliseconds unless it is built to be
	// slow (deeply nested functions with hundreds of locals each).
	static constexpr int64_t CompileTimeLimitMs = 250;

	explicit LuaEngine(size_t memory_cap = DefaultMemoryCapBytes);
	~LuaEngine();

	LuaEngine(const LuaEngine&)            = delete;
	LuaEngine& operator=(const LuaEngine&) = delete;

	// Compiles source into the current state. Whatever earlier scripts
	// left in the state stays visible to the new one.
	ScriptResult LoadScript(const std::string& source, const std::string& name);

	// Compiles source into a new state and switches to it only when that
	// worked. On failure the current state and its loaded script are
	// untouched. The compiled chunk has to fit in CompileBudgetBytes;
	// once loaded, the script runs under the full cap.
	//
	// hash_seed seeds the string hash of the new state. The order pairs()
	// walks string keys in depends on it, so a caller that wants two runs
	// to behave the same passes the same value. Without one the seed is
	// random: a script cannot prepare keys that collide.
	ScriptResult ReplaceScript(const std::string& source, const std::string& name,
	                           std::optional<uint32_t> hash_seed = std::nullopt);

	// ReplaceScript with the source of the loaded script: the same script
	// again, in a state no earlier run has touched.
	ScriptResult ReloadScript();

	size_t MemoryUsage() const
	{
		return alloc_state->current;
	}
	size_t MemoryCap() const
	{
		return memory_cap;
	}

	void Reset();
	void ResetTimers();
	void MarkResumeStart();
	void SetInstructionLimit(int64_t max_instructions);
	void SetWallClockLimit(int64_t max_ms);
	ScriptResult SeedRandom(int64_t seed);

	// True once a script has run in the current state. Its globals and
	// the library tables it could modify are then no longer what a newly
	// loaded script would see.
	bool StateIsUsed() const
	{
		return state_used;
	}
	void MarkStateUsed()
	{
		state_used = true;
	}

	// Changes whenever the lua_State is replaced. Registry references
	// and thread pointers taken under an older value are dead.
	uint64_t StateGeneration() const
	{
		return state_generation;
	}

	int64_t InstructionLimit() const
	{
		return instruction_limit;
	}

	lua_State* GetState() const
	{
		return state;
	}

	// Why GetState() is null: the cap leaves no room for a state with
	// the libraries, or the host is out of memory. Empty otherwise.
	const std::string& StateError() const
	{
		return state_error;
	}

	bool HasLoadedScript() const
	{
		return has_loaded_script;
	}

	// Load and immediately execute a script. Used by tests and
	// non-coroutine callers.
	ScriptResult RunScript(const std::string& source, const std::string& name);

	// Used by the instruction count hook callback (free function in
	// the .cpp file, not a member). Returns nullptr if ok, or an
	// error message if a limit was exceeded. A tripped limit is
	// sticky: every later call returns the same message until the
	// timers are reset or a new script is loaded.
	const char* CheckLimits(int64_t instruction_count);

	int64_t InstructionsExecuted() const
	{
		return instructions_executed;
	}

	// The limit that ended the current script, or nullptr. The script's
	// own error object is not reliable for this; it can be replaced
	// while the error unwinds.
	const char* LimitError() const
	{
		return limit_error;
	}

private:
	struct AllocState {
		size_t current = 0;
		size_t peak    = 0;
		size_t cap     = DefaultMemoryCapBytes;
		// Off while a chunk compiles: the parser's arrays for a
		// 256 KB source can be larger than any block a running
		// script needs.
		size_t block_cap = NoBlockCap;
	};

	static constexpr size_t NoBlockCap = static_cast<size_t>(-1);

	// A lua_State with the allocator bookkeeping it points into. The
	// two are created and replaced together.
	struct StateHandle {
		std::unique_ptr<AllocState> alloc = {};
		lua_State* state                  = nullptr;
		std::string error                 = {};
	};

	static void* LuaAllocator(void* ud, void* ptr, size_t osize, size_t nsize);

	using Clock = std::chrono::steady_clock;

	size_t memory_cap = DefaultMemoryCapBytes;
	std::unique_ptr<AllocState> alloc_state = std::make_unique<AllocState>();
	lua_State* state              = nullptr;
	std::string state_error                 = {};
	uint64_t state_generation     = 0;
	bool state_used               = false;
	std::string loaded_source     = {};
	std::string loaded_name       = {};
	std::optional<uint32_t> loaded_hash_seed = {};
	int64_t instruction_limit     = 0;
	int64_t instructions_executed = 0;
	int64_t wall_clock_limit_ms   = DefaultWallClockLimitMs;
	Clock::time_point exec_start  = {};
	bool has_loaded_script        = false;
	const char* limit_error       = nullptr;

	StateHandle NewState(size_t cap,
	                     std::optional<uint32_t> hash_seed = std::nullopt);
	void AdoptState(StateHandle fresh);
	void DestroyState();
	void RearmLimits();
};

} // namespace Lua

#endif
