// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "lua/lua_coroutine.h"
#include "lua/lua_engine.h"

#include <chrono>
#include <string>
#include <thread>

#include <gtest/gtest.h>

extern "C" {
#include <lua.h>
}

namespace {

class LuaCoroutineTest : public ::testing::Test {
protected:
	Lua::LuaEngine engine;
	Lua::LuaCoroutine coroutine{engine};
};

TEST_F(LuaCoroutineTest, StartsIdle)
{
	EXPECT_EQ(coroutine.State(), Lua::ScriptState::Idle);
}

TEST_F(LuaCoroutineTest, StartFailsWithoutLoadedScript)
{
	EXPECT_FALSE(coroutine.Start());
	EXPECT_EQ(coroutine.State(), Lua::ScriptState::Idle);
}

TEST_F(LuaCoroutineTest, StartSucceedsWithLoadedScript)
{
	auto result = engine.LoadScript("return 42", "test");
	ASSERT_TRUE(result.ok) << result.error;

	EXPECT_TRUE(coroutine.Start());
	EXPECT_EQ(coroutine.State(), Lua::ScriptState::Running);
}

TEST_F(LuaCoroutineTest, ScriptCompletesOnFirstDispatch)
{
	engine.LoadScript("return 42", "test");
	coroutine.Start();

	auto state = coroutine.DispatchFrame(1);
	EXPECT_EQ(state, Lua::ScriptState::Completed);
}

TEST_F(LuaCoroutineTest, WaitFramesYieldsCoroutine)
{
	engine.LoadScript("dosbox.wait_frames(3)", "wait-test");
	coroutine.Start();

	auto state = coroutine.DispatchFrame(1);
	EXPECT_EQ(state, Lua::ScriptState::Yielded);
}

TEST_F(LuaCoroutineTest, WaitFramesResumesAfterEnoughFrames)
{
	engine.LoadScript(
	        "dosbox.wait_frames(3)\n"
	        "return 1\n",
	        "wait-resume");
	coroutine.Start();

	EXPECT_EQ(coroutine.DispatchFrame(1), Lua::ScriptState::Yielded);
	EXPECT_EQ(coroutine.DispatchFrame(2), Lua::ScriptState::Yielded);
	EXPECT_EQ(coroutine.DispatchFrame(3), Lua::ScriptState::Yielded);
	EXPECT_EQ(coroutine.DispatchFrame(4), Lua::ScriptState::Completed);
}

TEST_F(LuaCoroutineTest, MultipleWaits)
{
	engine.LoadScript(
	        "dosbox.wait_frames(2)\n"
	        "dosbox.wait_frames(3)\n"
	        "return 1\n",
	        "multi-wait");
	coroutine.Start();

	// First wait: yield at frame 1, wait_until = 3
	EXPECT_EQ(coroutine.DispatchFrame(1), Lua::ScriptState::Yielded);
	EXPECT_EQ(coroutine.DispatchFrame(2), Lua::ScriptState::Yielded);
	// Frame 3: resumes, hits second wait_frames(3), yields again.
	// wait_until = 3 + 3 = 6
	EXPECT_EQ(coroutine.DispatchFrame(3), Lua::ScriptState::Yielded);
	EXPECT_EQ(coroutine.DispatchFrame(4), Lua::ScriptState::Yielded);
	EXPECT_EQ(coroutine.DispatchFrame(5), Lua::ScriptState::Yielded);
	EXPECT_EQ(coroutine.DispatchFrame(6), Lua::ScriptState::Completed);
}

TEST_F(LuaCoroutineTest, FrameReturnsCurrentFrame)
{
	engine.LoadScript(
	        "dosbox.wait_frames(1)\n"
	        "local f = dosbox.frame()\n"
	        "assert(f > 0, 'frame should be > 0, got ' .. tostring(f))\n",
	        "frame-test");
	coroutine.Start();

	coroutine.DispatchFrame(1);
	auto state = coroutine.DispatchFrame(2);
	EXPECT_EQ(state, Lua::ScriptState::Completed);
}

TEST_F(LuaCoroutineTest, ScriptErrorReportsMessage)
{
	engine.LoadScript("error('deliberate error')", "error-test");
	coroutine.Start();

	auto state = coroutine.DispatchFrame(1);
	EXPECT_EQ(state, Lua::ScriptState::Error);
	EXPECT_NE(coroutine.ErrorMessage().find("deliberate error"),
	          std::string::npos);
}

TEST_F(LuaCoroutineTest, StopAbortsRunningScript)
{
	engine.LoadScript("while true do dosbox.wait_frames(1) end", "stop-test");
	coroutine.Start();

	coroutine.DispatchFrame(1);
	EXPECT_EQ(coroutine.State(), Lua::ScriptState::Yielded);

	coroutine.Stop();
	EXPECT_EQ(coroutine.State(), Lua::ScriptState::Idle);
}

TEST_F(LuaCoroutineTest, DispatchFrameNoOpWhenIdle)
{
	auto state = coroutine.DispatchFrame(1);
	EXPECT_EQ(state, Lua::ScriptState::Idle);
}

TEST_F(LuaCoroutineTest, DispatchFrameNoOpWhenCompleted)
{
	engine.LoadScript("return 1", "done");
	coroutine.Start();
	coroutine.DispatchFrame(1);

	EXPECT_EQ(coroutine.State(), Lua::ScriptState::Completed);
	auto state = coroutine.DispatchFrame(2);
	EXPECT_EQ(state, Lua::ScriptState::Completed);
}

TEST_F(LuaCoroutineTest, WaitFramesZeroResumesNextFrame)
{
	engine.LoadScript(
	        "dosbox.wait_frames(0)\n"
	        "return 1\n",
	        "wait-zero");
	coroutine.Start();

	EXPECT_EQ(coroutine.DispatchFrame(1), Lua::ScriptState::Yielded);
	EXPECT_EQ(coroutine.DispatchFrame(2), Lua::ScriptState::Completed);
}

TEST_F(LuaCoroutineTest, WaitFramesNegativeIsError)
{
	engine.LoadScript("dosbox.wait_frames(-1)", "neg-wait");
	coroutine.Start();

	auto state = coroutine.DispatchFrame(1);
	EXPECT_EQ(state, Lua::ScriptState::Error);
	EXPECT_NE(coroutine.ErrorMessage().find("non-negative"), std::string::npos);
}

TEST_F(LuaCoroutineTest, SequentialScriptsWork)
{
	engine.LoadScript("dosbox.wait_frames(1)", "script-1");
	coroutine.Start();
	coroutine.DispatchFrame(1);
	coroutine.DispatchFrame(2);
	EXPECT_EQ(coroutine.State(), Lua::ScriptState::Completed);

	coroutine.Stop();
	engine.Reset();

	engine.LoadScript("return 42", "script-2");
	Lua::LuaCoroutine coroutine2(engine);
	coroutine2.Start();
	auto state = coroutine2.DispatchFrame(1);
	EXPECT_EQ(state, Lua::ScriptState::Completed);
}

// -- Off-frame wall-deadline reaper (aug-5wu4) --

TEST_F(LuaCoroutineTest, ReapNoOpWhenNotYielded)
{
	// Nothing is yielded, so the reaper must do nothing and not crash.
	EXPECT_EQ(coroutine.ReapStalledWaits(), Lua::ScriptState::Idle);
}

TEST_F(LuaCoroutineTest, ReapTimesOutWaitForTextWhenFramesStall)
{
	// A large frame timeout means only the wall deadline can end this wait.
	// After the script yields we stop dispatching frames (a render stall);
	// the frame path can no longer fire, so the off-frame reaper must.
	coroutine.SetWallCeiling(std::chrono::milliseconds(5));
	engine.LoadScript("dosbox.wait_for_text('NEVERAPPEARS', 1000000)\n",
	                  "reap-wft");
	coroutine.Start();

	EXPECT_EQ(coroutine.DispatchFrame(1), Lua::ScriptState::Yielded);

	std::this_thread::sleep_for(std::chrono::milliseconds(30));

	// No further DispatchFrame: frames have stalled. The reaper resumes the
	// script with a false result, which then runs to completion.
	EXPECT_EQ(coroutine.ReapStalledWaits(), Lua::ScriptState::Completed);
}

TEST_F(LuaCoroutineTest, ReapTimesOutTypeWhenFramesStall)
{
	coroutine.SetWallCeiling(std::chrono::milliseconds(5));
	engine.LoadScript("dosbox.type('hi')\n", "reap-type");
	coroutine.Start();

	EXPECT_EQ(coroutine.DispatchFrame(1), Lua::ScriptState::Yielded);

	std::this_thread::sleep_for(std::chrono::milliseconds(30));

	EXPECT_EQ(coroutine.ReapStalledWaits(), Lua::ScriptState::Completed);
}

TEST_F(LuaCoroutineTest, WaitForTextLongPatternYieldsAndReaps)
{
	// aug-zj8l regression. A pattern longer than the std::string SSO buffer
	// (>15 chars) forces heap storage, so the parameter temporary and the
	// screen-text local in the yielding frame are real allocations. This
	// exercises the full wait_for_text yield path with heap-backed strings;
	// under a sanitizer build it guards against the leak/double-free that a
	// destructible local crossing the yield used to cause. The Windows
	// page-heap repro (developer-docs handoff) is the platform-specific gate.
	coroutine.SetWallCeiling(std::chrono::milliseconds(5));
	engine.LoadScript(
	        "dosbox.wait_for_text('NEVERAPPEARS-0123456789-padding', 1000000)\n",
	        "reap-wft-long");
	coroutine.Start();

	EXPECT_EQ(coroutine.DispatchFrame(1), Lua::ScriptState::Yielded);

	std::this_thread::sleep_for(std::chrono::milliseconds(30));

	EXPECT_EQ(coroutine.ReapStalledWaits(), Lua::ScriptState::Completed);
}

TEST_F(LuaCoroutineTest, ReapLeavesWaitForTextAloneBeforeDeadline)
{
	// With frames stalled but the wall deadline far off, the reaper must
	// not prematurely time out a legitimately waiting script.
	coroutine.SetWallCeiling(std::chrono::seconds(30));
	engine.LoadScript("dosbox.wait_for_text('NEVERAPPEARS', 1000000)\n",
	                  "reap-early");
	coroutine.Start();

	EXPECT_EQ(coroutine.DispatchFrame(1), Lua::ScriptState::Yielded);
	EXPECT_EQ(coroutine.ReapStalledWaits(), Lua::ScriptState::Yielded);
}

TEST_F(LuaCoroutineTest, ReapDoesNotTouchWaitFrames)
{
	// wait_frames has no wall ceiling, so even a tiny ceiling plus a sleep
	// must leave it yielded; that stall is the frame path's concern.
	coroutine.SetWallCeiling(std::chrono::milliseconds(1));
	engine.LoadScript("dosbox.wait_frames(100)\n", "reap-frames");
	coroutine.Start();

	EXPECT_EQ(coroutine.DispatchFrame(1), Lua::ScriptState::Yielded);

	std::this_thread::sleep_for(std::chrono::milliseconds(20));

	EXPECT_EQ(coroutine.ReapStalledWaits(), Lua::ScriptState::Yielded);
}

TEST_F(LuaCoroutineTest, WallClockIgnoresYieldedTime)
{
	// The wall clock bounds one continuous execution slice on the
	// emulation thread, not script lifetime. A script that sits
	// yielded past the limit and then does a short burst of work
	// (enough instructions to fire the count hook) must complete.
	engine.SetWallClockLimit(100);
	engine.LoadScript(
	        "dosbox.wait_frames(1)\n"
	        "local acc = 0\n"
	        "for i = 1, 2000 do acc = acc + i end\n",
	        "yield-then-burst");
	coroutine.Start();

	EXPECT_EQ(coroutine.DispatchFrame(1), Lua::ScriptState::Yielded);

	std::this_thread::sleep_for(std::chrono::milliseconds(150));

	EXPECT_EQ(coroutine.DispatchFrame(2), Lua::ScriptState::Completed)
	        << coroutine.ErrorMessage();
}

TEST_F(LuaCoroutineTest, WallClockStopsLongRunningResume)
{
	// The ceiling must still fire when a single resume really does
	// execute past the limit. The instruction budget is raised out of
	// the way so the wall clock is the limit that trips.
	engine.SetInstructionLimit(1'000'000'000'000);
	engine.SetWallClockLimit(50);
	engine.LoadScript("for i = 1, 1000000000 do end\n", "busy-loop");
	coroutine.Start();

	EXPECT_EQ(coroutine.DispatchFrame(1), Lua::ScriptState::Error);
	EXPECT_EQ(coroutine.ErrorMessage(), "wall-clock time limit exceeded");
}

// -- Limits cannot be caught or outlasted --

// The sandbox withholds setmetatable; hand it back to cover __close.
int LeakedSetMetatable(lua_State* L)
{
	lua_settop(L, 2);
	lua_setmetatable(L, 1);
	return 1;
}

class LuaCoroutineLimitTest : public LuaCoroutineTest {
protected:
	void SetUp() override
	{
		engine.SetInstructionLimit(20000);
		lua_pushcfunction(engine.GetState(), LeakedSetMetatable);
		lua_setglobal(engine.GetState(), "setmt");
	}

	void ExpectLimitError()
	{
		EXPECT_EQ(coroutine.State(), Lua::ScriptState::Error);
		EXPECT_EQ(coroutine.ErrorMessage(), "instruction limit exceeded");
	}

	void ExpectNextScriptRuns()
	{
		const auto result = engine.LoadScript(
		        "dosbox.wait_frames(1)\n"
		        "local ok = pcall(error, 'x')\n"
		        "assert(not ok)\n",
		        "after-limit");
		ASSERT_TRUE(result.ok) << result.error;
		ASSERT_TRUE(coroutine.Start());

		EXPECT_EQ(coroutine.DispatchFrame(1), Lua::ScriptState::Yielded);
		EXPECT_EQ(coroutine.DispatchFrame(2), Lua::ScriptState::Completed)
		        << coroutine.ErrorMessage();
	}
};

// The scripts keep the loops around the endless one bounded, so a
// regression ends in the wrong state instead of hanging the test run.
TEST_F(LuaCoroutineLimitTest, PcallLoopEndsInLimitError)
{
	engine.LoadScript(
	        "for i = 1, 100 do\n"
	        "  pcall(function() while true do end end)\n"
	        "end\n",
	        "pcall-loop");
	coroutine.Start();

	coroutine.DispatchFrame(1);
	ExpectLimitError();
	ExpectNextScriptRuns();
}

TEST_F(LuaCoroutineLimitTest, PcallLoopAfterYieldEndsInLimitError)
{
	// The pcall is suspended across the yield, so the error is caught
	// on the resume path (ldo.c precover) and not by a live lua_pcall.
	engine.LoadScript(
	        "for i = 1, 100 do\n"
	        "  pcall(function()\n"
	        "    dosbox.wait_frames(1)\n"
	        "    while true do end\n"
	        "  end)\n"
	        "end\n",
	        "pcall-yield-loop");
	coroutine.Start();

	EXPECT_EQ(coroutine.DispatchFrame(1), Lua::ScriptState::Yielded);
	coroutine.DispatchFrame(2);
	ExpectLimitError();
	ExpectNextScriptRuns();
}

TEST_F(LuaCoroutineLimitTest, XpcallHandlerLoopEndsInLimitError)
{
	engine.LoadScript(
	        "xpcall(function() while true do end end, function()\n"
	        "  for i = 1, 20000000 do end\n"
	        "end)\n"
	        "dosbox.wait_frames(1)\n",
	        "xpcall-handler");
	coroutine.Start();

	coroutine.DispatchFrame(1);
	ExpectLimitError();
	ExpectNextScriptRuns();
}

TEST_F(LuaCoroutineLimitTest, CoroutineWrapLoopEndsInLimitError)
{
	engine.LoadScript(
	        "for i = 1, 100 do\n"
	        "  pcall(coroutine.wrap(function() while true do end end))\n"
	        "  for j = 1, 1000 do end\n"
	        "end\n"
	        "dosbox.wait_frames(1)\n",
	        "wrap-loop");
	coroutine.Start();

	coroutine.DispatchFrame(1);
	ExpectLimitError();
	ExpectNextScriptRuns();
}

TEST_F(LuaCoroutineLimitTest, CloseHandlerLoopEndsInLimitError)
{
	engine.LoadScript(
	        "local mt = {}\n"
	        "mt.__close = function()\n"
	        "  closes = (closes or 0) + 1\n"
	        "  if closes > 50 then return end\n"
	        "  local again <close> = setmt({}, mt)\n"
	        "  while true do end\n"
	        "end\n"
	        "pcall(function()\n"
	        "  local x <close> = setmt({}, mt)\n"
	        "  while true do end\n"
	        "end)\n"
	        "dosbox.wait_frames(1)\n",
	        "close-loop");
	coroutine.Start();

	coroutine.DispatchFrame(1);
	ExpectLimitError();

	auto* L = engine.GetState();
	lua_getglobal(L, "closes");
	EXPECT_TRUE(lua_isnil(L, -1));
	lua_pop(L, 1);

	ExpectNextScriptRuns();
}

TEST_F(LuaCoroutineLimitTest, YieldAfterLimitDoesNotReviveScript)
{
	// A __close handler that yields while the limit error unwinds a
	// suspended pcall would hand the engine a plain yield.
	engine.LoadScript(
	        "local mt = {__close = coroutine.yield}\n"
	        "pcall(function()\n"
	        "  local x <close> = setmt({}, mt)\n"
	        "  dosbox.wait_frames(1)\n"
	        "  while true do end\n"
	        "end)\n"
	        "dosbox.wait_frames(1)\n",
	        "yield-after-limit");
	coroutine.Start();

	EXPECT_EQ(coroutine.DispatchFrame(1), Lua::ScriptState::Yielded);
	coroutine.DispatchFrame(2);
	ExpectLimitError();
	EXPECT_EQ(coroutine.DispatchFrame(3), Lua::ScriptState::Error);
	ExpectNextScriptRuns();
}

TEST_F(LuaCoroutineTest, ScriptStateNames)
{
	EXPECT_STREQ(Lua::ScriptStateName(Lua::ScriptState::Idle), "idle");
	EXPECT_STREQ(Lua::ScriptStateName(Lua::ScriptState::Running), "running");
	EXPECT_STREQ(Lua::ScriptStateName(Lua::ScriptState::Yielded), "yielded");
	EXPECT_STREQ(Lua::ScriptStateName(Lua::ScriptState::Completed), "completed");
	EXPECT_STREQ(Lua::ScriptStateName(Lua::ScriptState::Error), "error");
}

} // namespace
