// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#ifndef DOSBOX_LUA_COROUTINE_H
#define DOSBOX_LUA_COROUTINE_H

#include "lua/lua_engine.h"
#include "lua/text_input.h"

#include "hardware/input/keyboard.h"

#include <bitset>
#include <chrono>
#include <cstdint>
#include <deque>
#include <string>
#include <string_view>
#include <vector>

struct lua_State;

namespace Lua {

class DebugLog;

enum class ScriptState { Idle, Loaded, Running, Yielded, Completed, Error };

const char* ScriptStateName(ScriptState s);

class LuaCoroutine {
public:
	explicit LuaCoroutine(LuaEngine& engine);
	~LuaCoroutine();

	LuaCoroutine(const LuaCoroutine&)            = delete;
	LuaCoroutine& operator=(const LuaCoroutine&) = delete;

	// Starts the loaded script. When an earlier run has used the Lua
	// state, the script is first reloaded into a new one, so every run
	// sees the same clean globals. Returns false when nothing is loaded
	// (state unchanged) or the start failed (state Error, with message).
	bool Start(DebugLog* debug_log = nullptr);

	// A new script has been loaded: forget the previous run, its error
	// included, and report Loaded until the script is started.
	void MarkLoaded();
	ScriptState DispatchFrame(uint64_t frame_number);

	// Off-frame wall-clock timeout for a yielded wait/type, for when frames
	// have stalled and DispatchFrame no longer runs. Call between frames.
	ScriptState ReapStalledWaits();

	void Stop();

	ScriptState State() const
	{
		return state;
	}
	uint64_t CurrentFrame() const
	{
		return current_frame;
	}
	const std::string& ErrorMessage() const
	{
		return error_msg;
	}

	// Why a dosbox.* function that waits by yielding to the host cannot
	// do so from L right now, or nullptr when it can. Only the thread the
	// host resumes may yield to it: a yield inside a coroutine the script
	// created just returns to the script, and one below a C function
	// such as string.gsub raises an error. The wait and type state below
	// must not be set unless this returned nullptr.
	const char* YieldRefusal(lua_State* L) const;

	void SetWaitForText(std::string_view pattern, bool ignorecase,
	                    uint64_t deadline);

	// Paced keystroke queue; drains across frames gated on buffer room.
	// skipped_count is what type() returns once the queue has drained.
	void QueueTypeInput(std::vector<KeyStroke> strokes, int skipped_count = 0);

	// What dosbox.key and dosbox.osd leave behind is recorded here, so
	// the end of the run can take it back: a key the script pressed and
	// never released would repeat for as long as the emulator runs, and
	// an overlay without a duration would never go away.
	void NoteKey(KBD_KEYS key, bool pressed);
	void NoteOsd(bool persistent);

	// Override the wall-clock ceiling (default 30s); tests use a short value.
	void SetWallCeiling(std::chrono::steady_clock::duration ceiling)
	{
		wall_ceiling = ceiling;
	}

private:
	LuaEngine& engine;
	DebugLog* debug_log       = nullptr;
	lua_State* coroutine      = nullptr;
	int coroutine_ref         = 0;
	// Engine state generation coroutine and coroutine_ref belong to.
	uint64_t state_generation = 0;
	ScriptState state         = ScriptState::Idle;
	uint64_t current_frame    = 0;
	uint64_t wait_until_frame = 0;
	std::string error_msg     = {};

	// wait_for_text polling state
	bool waiting_for_text                                         = false;
	std::string wait_text_pattern                                 = {};
	std::string wait_text_pattern_lower                           = {};
	bool wait_text_ignorecase                                     = false;
	uint64_t wait_text_deadline                                   = 0;
	std::chrono::steady_clock::time_point wait_text_wall_deadline = {};

	// Paced text injection (dosbox.type) state
	bool injecting_type                                      = false;
	std::deque<KeyStroke> pending_keys                       = {};
	int type_skipped_count                                   = 0;
	std::chrono::steady_clock::time_point type_wall_deadline = {};

	// Wall-clock ceiling for a yielded wait/type so a stalled guest or
	// frame clock can't hang the script. Enforced by DispatchFrame and
	// ReapStalledWaits.
	static constexpr auto DefaultWallCeiling = std::chrono::seconds(30);
	std::chrono::steady_clock::duration wall_ceiling = DefaultWallCeiling;

	std::bitset<KBD_LAST> held_keys = {};
	bool persistent_osd             = false;

	static int StartThread(lua_State* L);
	bool FailStart(const std::string& reason);
	void Cleanup();

	// Releases what the run still holds in the emulator. Called when the
	// script completes, fails or is stopped; does nothing the second
	// time.
	void EndRun();
	bool CheckWaitForText();

	// Drop queued type() keys and resume the script. Shared by the
	// completion path and the reaper.
	ScriptState FinishTypeInjection();

	// Inject as many queued keystrokes as currently fit in the keyboard
	// buffer, keeping each stroke's press/release together so a key is
	// never held across frames. Returns true once the queue is empty.
	bool DrainPendingKeys();

	// Resume the coroutine with nargs results already on its stack and fold
	// the resume status into state/error_msg.
	ScriptState ResumeWith(int nargs);

	static int LuaWaitFrames(lua_State* L);
	static int LuaFrame(lua_State* L);
};

} // namespace Lua

#endif
