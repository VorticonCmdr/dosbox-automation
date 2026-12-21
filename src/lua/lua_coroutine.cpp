// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "lua/lua_coroutine.h"
#include "lua/lua_api.h"
#include "lua/lua_debug_log.h"
#include "lua/lua_sandbox.h"

#include "gui/osd/osd.h"
#include "hardware/input/keyboard.h"
#include "misc/logging.h"

#include <algorithm>
#include <cctype>
#include <utility>

extern "C" {
#include "lauxlib.h"
#include "lua.h"
}

namespace Lua {

static constexpr const char* CoroutineKey = "LuaCoroutine";

// How much of a wait_for_text pattern goes into a host log line.
static constexpr size_t MaxLoggedPatternBytes = 200;

const char* ScriptStateName(const ScriptState s)
{
	switch (s) {
	case ScriptState::Idle: return "idle";
	case ScriptState::Loaded: return "loaded";
	case ScriptState::Running: return "running";
	case ScriptState::Yielded: return "yielded";
	case ScriptState::Completed: return "completed";
	case ScriptState::Error: return "error";
	}
	return "unknown";
}

LuaCoroutine::LuaCoroutine(LuaEngine& engine) : engine(engine) {}

LuaCoroutine::~LuaCoroutine()
{
	Cleanup();
}

void LuaCoroutine::Cleanup()
{
	// The reference is only valid in the state it was taken in. After
	// the engine has replaced its state the thread is gone with the old
	// one, and the number may name something else in the new registry.
	auto* L = engine.GetState();
	if (L && coroutine_ref != 0 && state_generation == engine.StateGeneration()) {
		luaL_unref(L, LUA_REGISTRYINDEX, coroutine_ref);
	}
	coroutine_ref = 0;
	coroutine     = nullptr;

	EndRun();

	wait_until_frame        = 0;
	wait_text_wall_deadline = {};
	wait_text_pattern.clear();
	wait_text_pattern_lower.clear();
	injecting_type = false;
	pending_keys.clear();
	type_wall_deadline = {};
	type_skipped_count = 0;
	error_msg.clear();
}

void LuaCoroutine::EndRun()
{
	// The "wait:" overlay has no expiry; without the wait it belongs to
	// nothing would ever remove it.
	if (std::exchange(waiting_for_text, false)) {
		OSD_ClearCommand();
	}

	// An overlay with a duration is left to run out: a script's last
	// message is often shown that way.
	if (std::exchange(persistent_osd, false)) {
		OSD::OsdManager::Instance().ClearByTag(ScriptOsdTag);
	}

	for (size_t key = 0; key < held_keys.size(); ++key) {
		if (held_keys.test(key)) {
			KEYBOARD_AddKey(static_cast<KBD_KEYS>(key), false);
		}
	}
	held_keys.reset();
}

void LuaCoroutine::NoteKey(const KBD_KEYS key, const bool pressed)
{
	const auto index = static_cast<size_t>(key);
	if (index < held_keys.size()) {
		held_keys.set(index, pressed);
	}
}

void LuaCoroutine::NoteOsd(const bool persistent)
{
	persistent_osd = persistent;
}

const char* LuaCoroutine::YieldRefusal(lua_State* L) const
{
	if (L != coroutine) {
		return "cannot be called from inside a coroutine";
	}
	if (!lua_isyieldable(L)) {
		return "cannot be called from a callback run by a C function";
	}
	return nullptr;
}

void LuaCoroutine::SetWaitForText(const std::string_view pattern,
                                  const bool ignorecase, const uint64_t deadline)
{
	// The copies can throw. The wait only counts as set once they are
	// done, so a caller that gets an exception has nothing to undo.
	wait_text_pattern = pattern;
	if (ignorecase) {
		wait_text_pattern_lower = wait_text_pattern;
		std::transform(wait_text_pattern_lower.begin(),
		               wait_text_pattern_lower.end(),
		               wait_text_pattern_lower.begin(),
		               [](unsigned char c) {
			               return static_cast<char>(std::tolower(c));
		               });
	} else {
		wait_text_pattern_lower.clear();
	}

	waiting_for_text     = true;
	wait_text_ignorecase = ignorecase;
	wait_text_deadline   = deadline;
	wait_text_wall_deadline = std::chrono::steady_clock::now() + wall_ceiling;
}

void LuaCoroutine::QueueTypeInput(std::vector<KeyStroke> strokes,
                                  const int skipped_count)
{
	// The copy can throw; see SetWaitForText.
	pending_keys.assign(std::make_move_iterator(strokes.begin()),
	                    std::make_move_iterator(strokes.end()));
	injecting_type     = true;
	type_skipped_count = skipped_count;
	type_wall_deadline = std::chrono::steady_clock::now() + wall_ceiling;
}

bool LuaCoroutine::DrainPendingKeys()
{
	// Each press or release is one buffer slot; a shifted stroke needs four
	// (shift down, key down, key up, shift up), an unshifted one needs two.
	// Inject a whole stroke only when it fits, so a key's press and release
	// always land in the same frame and the key is never held long enough
	// to trigger typematic repeat.
	while (!pending_keys.empty()) {
		const auto& stroke   = pending_keys.front();
		const uint8_t needed = stroke.shift ? 4 : 2;
		if (KEYBOARD_GetBufferFreeSlots() < needed) {
			break;
		}

		if (stroke.shift) {
			KEYBOARD_AddKey(KBD_leftshift, true);
		}
		KEYBOARD_AddKey(stroke.key, true);
		KEYBOARD_AddKey(stroke.key, false);
		if (stroke.shift) {
			KEYBOARD_AddKey(KBD_leftshift, false);
		}

		pending_keys.pop_front();
	}

	return pending_keys.empty();
}

bool LuaCoroutine::CheckWaitForText()
{
	auto text = ReadScreenText();

	if (wait_text_ignorecase) {
		std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) {
			return static_cast<char>(std::tolower(c));
		});
		if (text.find(wait_text_pattern_lower) != std::string::npos) {
			waiting_for_text = false;
			OSD_ClearCommand();
			lua_pushboolean(coroutine, true);
			return true;
		}
	} else if (text.find(wait_text_pattern) != std::string::npos) {
		waiting_for_text = false;
		OSD_ClearCommand();
		lua_pushboolean(coroutine, true);
		return true;
	}

	if (current_frame >= wait_text_deadline ||
	    std::chrono::steady_clock::now() >= wait_text_wall_deadline) {
		waiting_for_text = false;
		OSD_ClearCommand();
		lua_pushboolean(coroutine, false);
		return true;
	}

	return false;
}

namespace {

struct StartRequest {
	LuaCoroutine* self   = nullptr;
	DebugLog* debug_log  = nullptr;
	lua_State* thread    = nullptr;
	int thread_reference = 0;
};

} // namespace

// Registers the API and creates the thread the script runs on. Runs under
// CallProtected: every step allocates, and the previous script may have
// left the state at its memory cap. The request is filled in last, so a
// failure half way leaves nothing behind but garbage for the collector.
int LuaCoroutine::StartThread(lua_State* L)
{
	auto* request = static_cast<StartRequest*>(lua_touserdata(L, 1));

	lua_pushlightuserdata(L, request->self);
	lua_setfield(L, LUA_REGISTRYINDEX, CoroutineKey);

	lua_getglobal(L, "dosbox");
	if (!lua_istable(L, -1)) {
		lua_pop(L, 1);
		lua_newtable(L);
		lua_pushvalue(L, -1);
		lua_setglobal(L, "dosbox");
	}

	PushGuardedFunction(L, LuaWaitFrames);
	lua_setfield(L, -2, "wait_frames");

	PushGuardedFunction(L, LuaFrame);
	lua_setfield(L, -2, "frame");

	lua_pop(L, 1);

	RegisterDosboxApi(L, request->self, request->debug_log);

	lua_getfield(L, LUA_REGISTRYINDEX, "LoadedChunk");
	if (!lua_isfunction(L, -1)) {
		return luaL_error(L, "no script loaded");
	}

	auto* thread = lua_newthread(L);

	// The chunk goes to the thread's stack, the thread into the registry.
	lua_pushvalue(L, -2);
	lua_xmove(L, thread, 1);
	const auto reference = luaL_ref(L, LUA_REGISTRYINDEX);

	request->thread           = thread;
	request->thread_reference = reference;
	return 0;
}

bool LuaCoroutine::FailStart(const std::string& reason)
{
	state     = ScriptState::Error;
	error_msg = "could not start script: " + reason;
	return false;
}

bool LuaCoroutine::Start(DebugLog* log)
{
	if (!engine.GetState() || !engine.HasLoadedScript()) {
		return false;
	}

	debug_log = log;
	Cleanup();

	// A second start without a load in between must not see what the
	// first run left behind: its globals, or string and math tables it
	// modified.
	if (engine.StateIsUsed()) {
		const auto reloaded = engine.ReloadScript();
		if (!reloaded.ok) {
			return FailStart(reloaded.error);
		}
	}

	StartRequest request = {this, debug_log};
	const auto started = CallProtected(engine.GetState(), StartThread, &request);
	if (!started.ok) {
		return FailStart(started.error);
	}

	coroutine        = request.thread;
	coroutine_ref    = request.thread_reference;
	state_generation = engine.StateGeneration();
	engine.MarkStateUsed();

	state         = ScriptState::Running;
	current_frame = 0;
	return true;
}

void LuaCoroutine::MarkLoaded()
{
	Cleanup();
	state         = ScriptState::Loaded;
	current_frame = 0;
}

ScriptState LuaCoroutine::ResumeWith(const int nargs)
{
	if (!coroutine) {
		state     = ScriptState::Error;
		error_msg = "coroutine is null";
		return state;
	}

	state = ScriptState::Running;

	engine.MarkResumeStart();

	int nresults      = 0;
	const auto status = lua_resume(coroutine, nullptr, nargs, &nresults);

	// A tripped limit ends the script whatever the resume status says.
	// The thread is never resumed again, so its stack is left alone.
	if (const auto* limit_error = engine.LimitError()) {
		state     = ScriptState::Error;
		error_msg = limit_error;
		EndRun();
		return state;
	}

	if (status == LUA_YIELD) {
		state = ScriptState::Yielded;
		lua_pop(coroutine, nresults);
		return state;
	}

	if (status == LUA_OK) {
		state = ScriptState::Completed;
		lua_pop(coroutine, nresults);
	} else {
		state     = ScriptState::Error;
		error_msg = ErrorString(coroutine, -1);
		lua_pop(coroutine, 1);
	}
	EndRun();

	return state;
}

ScriptState LuaCoroutine::DispatchFrame(const uint64_t frame_number)
{
	if (state != ScriptState::Running && state != ScriptState::Yielded) {
		return state;
	}

	current_frame = frame_number;

	if (state == ScriptState::Yielded) {
		if (waiting_for_text) {
			if (!CheckWaitForText()) {
				return state;
			}
			// CheckWaitForText pushed the result boolean; resume so
			// wait_for_text returns it to the script.
			return ResumeWith(1);
		}

		if (injecting_type) {
			const bool queue_empty = DrainPendingKeys();
			// Resume only once the guest has drained the buffer
			// too, so the script's next key injection starts clean
			// instead of overflowing a buffer type() left full
			// (which would drop type()'s own tail).
			const bool done = queue_empty && KEYBOARD_IsBufferEmpty();
			if (!done && std::chrono::steady_clock::now() <
			                     type_wall_deadline) {
				return state;
			}
			// Done, or the safety ceiling elapsed with the guest
			// never reading keys. Drop any remainder and resume
			// type(), which yielded with no continuation.
			return FinishTypeInjection();
		}

		if (current_frame < wait_until_frame) {
			return state;
		}
		state = ScriptState::Running;
	}

	if (state != ScriptState::Running) {
		return state;
	}

	return ResumeWith(0);
}

ScriptState LuaCoroutine::FinishTypeInjection()
{
	injecting_type = false;
	pending_keys.clear();

	// type() returns how many characters it could not type.
	lua_pushinteger(coroutine,
	                static_cast<lua_Integer>(
	                        std::exchange(type_skipped_count, 0)));
	return ResumeWith(1);
}

ScriptState LuaCoroutine::ReapStalledWaits()
{
	if (state != ScriptState::Yielded) {
		return state;
	}

	// wait_frames has no wall ceiling; only wait_for_text/type() do.
	if (!waiting_for_text && !injecting_type) {
		return state;
	}

	const auto now = std::chrono::steady_clock::now();

	// Only the wall ceiling here; the frame deadline is DispatchFrame's job
	// and current_frame is frozen during the stall this reaper breaks.
	if (waiting_for_text) {
		if (now < wait_text_wall_deadline) {
			return state;
		}
		LOG_MSG("LUA: wait_for_text('%s') wall ceiling elapsed at frame "
		        "%llu; resuming with timeout (off-frame reaper)",
		        EscapeControlChars(std::string_view(wait_text_pattern)
		                                   .substr(0, MaxLoggedPatternBytes))
		                .c_str(),
		        static_cast<unsigned long long>(current_frame));
		waiting_for_text = false;
		OSD_ClearCommand();
		lua_pushboolean(coroutine, false);
		return ResumeWith(1);
	}

	if (now < type_wall_deadline) {
		return state;
	}
	LOG_MSG("LUA: type() wall ceiling elapsed at frame %llu with %zu keys "
	        "undelivered; resuming (off-frame reaper)",
	        static_cast<unsigned long long>(current_frame),
	        pending_keys.size());
	return FinishTypeInjection();
}

void LuaCoroutine::Stop()
{
	if (state == ScriptState::Running || state == ScriptState::Yielded) {
		Cleanup();
		state = ScriptState::Idle;
	}
}

int LuaCoroutine::LuaWaitFrames(lua_State* L)
{
	const auto n = static_cast<int64_t>(luaL_checkinteger(L, 1));
	if (n < 0) {
		return luaL_error(L, "wait_frames: count must be non-negative");
	}

	lua_getfield(L, LUA_REGISTRYINDEX, CoroutineKey);
	auto* self = static_cast<LuaCoroutine*>(lua_touserdata(L, -1));
	lua_pop(L, 1);

	if (!self) {
		return luaL_error(L, "wait_frames: no coroutine context");
	}
	if (const auto* refusal = self->YieldRefusal(L)) {
		return luaL_error(L, "wait_frames: %s", refusal);
	}

	self->wait_until_frame = self->current_frame + static_cast<uint64_t>(n);
	return lua_yield(L, 0);
}

int LuaCoroutine::LuaFrame(lua_State* L)
{
	lua_getfield(L, LUA_REGISTRYINDEX, CoroutineKey);
	auto* self = static_cast<LuaCoroutine*>(lua_touserdata(L, -1));
	lua_pop(L, 1);

	if (!self) {
		return luaL_error(L, "frame: no coroutine context");
	}

	lua_pushinteger(L, static_cast<lua_Integer>(self->current_frame));
	return 1;
}

} // namespace Lua
