// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "lua/lua_coroutine.h"
#include "lua/lua_engine.h"

#include <chrono>
#include <memory>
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

// -- Restart without a reload --

TEST_F(LuaCoroutineTest, SecondStartRunsInACleanState)
{
	// The first run leaves a global behind and breaks two library
	// tables. A second start must not see any of it.
	engine.LoadScript(
	        "assert(leaked == nil, 'globals of the previous run are visible')\n"
	        "assert(string.rep and math.floor, 'library tables were not restored')\n"
	        "leaked = true\n"
	        "string.rep = nil\n"
	        "math.floor = nil\n",
	        "rerun");

	ASSERT_TRUE(coroutine.Start());
	EXPECT_EQ(coroutine.DispatchFrame(1), Lua::ScriptState::Completed)
	        << coroutine.ErrorMessage();

	ASSERT_TRUE(coroutine.Start());
	EXPECT_EQ(coroutine.DispatchFrame(1), Lua::ScriptState::Completed)
	        << coroutine.ErrorMessage();
}

TEST_F(LuaCoroutineTest, StartAfterStopRunsInACleanState)
{
	engine.LoadScript(
	        "assert(leaked == nil)\n"
	        "leaked = true\n"
	        "dosbox.wait_frames(100)\n",
	        "stop-rerun");

	ASSERT_TRUE(coroutine.Start());
	EXPECT_EQ(coroutine.DispatchFrame(1), Lua::ScriptState::Yielded);
	coroutine.Stop();
	EXPECT_EQ(coroutine.State(), Lua::ScriptState::Idle);

	ASSERT_TRUE(coroutine.Start());
	EXPECT_EQ(coroutine.DispatchFrame(1), Lua::ScriptState::Yielded)
	        << coroutine.ErrorMessage();
}

TEST_F(LuaCoroutineTest, MarkLoadedForgetsThePreviousRun)
{
	engine.LoadScript("error('old failure')", "old");
	coroutine.Start();
	ASSERT_EQ(coroutine.DispatchFrame(7), Lua::ScriptState::Error);
	ASSERT_FALSE(coroutine.ErrorMessage().empty());

	ASSERT_TRUE(engine.ReplaceScript("return 1", "new").ok);
	coroutine.MarkLoaded();

	EXPECT_EQ(coroutine.State(), Lua::ScriptState::Loaded);
	EXPECT_TRUE(coroutine.ErrorMessage().empty());
	EXPECT_EQ(coroutine.CurrentFrame(), 0u);

	// A loaded script does not run until it is started.
	EXPECT_EQ(coroutine.DispatchFrame(8), Lua::ScriptState::Loaded);
	EXPECT_EQ(coroutine.ReapStalledWaits(), Lua::ScriptState::Loaded);
	coroutine.Stop();
	EXPECT_EQ(coroutine.State(), Lua::ScriptState::Loaded);

	ASSERT_TRUE(coroutine.Start());
	EXPECT_EQ(coroutine.DispatchFrame(1), Lua::ScriptState::Completed);
}

// A coroutine that outlives an engine reset holds a registry reference
// from the old state. Releasing that number in the new state would free
// whatever now owns it - here the second coroutine's thread.
TEST_F(LuaCoroutineTest, StaleReferenceIsNotReleasedInANewState)
{
	auto first = std::make_unique<Lua::LuaCoroutine>(engine);
	engine.LoadScript("return 1", "first");
	ASSERT_TRUE(first->Start());
	EXPECT_EQ(first->DispatchFrame(1), Lua::ScriptState::Completed);

	engine.Reset();
	engine.LoadScript(
	        "dosbox.wait_frames(1)\n"
	        "local t = {}\n"
	        "for i = 1, 20000 do t[i] = {i} end\n"
	        "dosbox.wait_frames(1)\n"
	        "return #t\n",
	        "second");
	ASSERT_TRUE(coroutine.Start());
	EXPECT_EQ(coroutine.DispatchFrame(1), Lua::ScriptState::Yielded);

	first.reset();

	// The allocations give the collector every chance to free an
	// unreferenced thread.
	EXPECT_EQ(coroutine.DispatchFrame(2), Lua::ScriptState::Yielded)
	        << coroutine.ErrorMessage();
	EXPECT_EQ(coroutine.DispatchFrame(3), Lua::ScriptState::Completed)
	        << coroutine.ErrorMessage();
}

// -- Start cannot take the process down --

TEST_F(LuaCoroutineTest, StartFailsCleanlyWhenMemoryRunsOut)
{
	// The sweep makes the allocation fail at each step of the start in
	// turn: the API tables, the thread, the registry reference.
	int started = 0;
	int failed  = 0;
	for (size_t cap = 8 * 1024; cap <= 64 * 1024; cap += 128) {
		Lua::LuaEngine small_engine(cap);
		if (!small_engine.LoadScript("return 1", "small").ok) {
			continue;
		}

		Lua::LuaCoroutine small_coroutine(small_engine);
		if (small_coroutine.Start()) {
			++started;
			small_coroutine.DispatchFrame(1);
			continue;
		}

		++failed;
		EXPECT_EQ(small_coroutine.State(), Lua::ScriptState::Error);
		EXPECT_NE(small_coroutine.ErrorMessage().find("could not start script"),
		          std::string::npos);
		EXPECT_EQ(lua_gettop(small_engine.GetState()), 0);
	}
	EXPECT_GT(started, 0);
	EXPECT_GT(failed, 0);
}

TEST_F(LuaCoroutineTest, ScriptThatFillsMemoryDoesNotBreakTheNextStart)
{
	// Globals keep the memory in use after the script has finished.
	engine.LoadScript(
	        "hog = {}\n"
	        "local ok = true\n"
	        "while ok do\n"
	        "  ok = pcall(function() hog[#hog + 1] = string.rep('x', 65536) end)\n"
	        "end\n",
	        "hog");
	ASSERT_TRUE(coroutine.Start());
	EXPECT_EQ(coroutine.DispatchFrame(1), Lua::ScriptState::Completed)
	        << coroutine.ErrorMessage();
	EXPECT_GT(engine.MemoryUsage(), engine.MemoryCap() / 2);

	ASSERT_TRUE(coroutine.Start()) << coroutine.ErrorMessage();
	EXPECT_LT(engine.MemoryUsage(), engine.MemoryCap() / 2);
}

// -- Stored error message is bounded --

TEST_F(LuaCoroutineTest, HugeErrorMessageIsTruncated)
{
	engine.LoadScript("error(string.rep('x', 4 * 1024 * 1024))", "huge-error");
	coroutine.Start();

	EXPECT_EQ(coroutine.DispatchFrame(1), Lua::ScriptState::Error);
	EXPECT_LE(coroutine.ErrorMessage().size(), Lua::MaxErrorMessageBytes + 32);
	EXPECT_NE(coroutine.ErrorMessage().find("(truncated)"), std::string::npos);
}

TEST_F(LuaCoroutineTest, NumericErrorObjectIsReported)
{
	engine.LoadScript("error(42)", "number-error");
	coroutine.Start();

	EXPECT_EQ(coroutine.DispatchFrame(1), Lua::ScriptState::Error);
	EXPECT_EQ(coroutine.ErrorMessage(), "42");
}

// -- Waiting is only possible where the yield reaches the host --

TEST_F(LuaCoroutineTest, WaitFramesInsideScriptCoroutineIsAnError)
{
	engine.LoadScript(
	        "local ok, err = pcall(coroutine.wrap(function()\n"
	        "  dosbox.wait_frames(1000)\n"
	        "end))\n"
	        "assert(not ok)\n"
	        "error(err, 0)\n",
	        "nested-wait");
	coroutine.Start();

	EXPECT_EQ(coroutine.DispatchFrame(1), Lua::ScriptState::Error);
	EXPECT_NE(coroutine.ErrorMessage().find("wait_frames: cannot be called "
	                                        "from inside a coroutine"),
	          std::string::npos)
	        << coroutine.ErrorMessage();
}

TEST_F(LuaCoroutineTest, WaitFramesInsideCoroutineLeavesNoWaitBehind)
{
	// The refused call must not arm a 1000 frame wait that the next
	// yield of the script would then sit out.
	engine.LoadScript(
	        "local co = coroutine.create(function() dosbox.wait_frames(1000) end)\n"
	        "assert(coroutine.resume(co) == false)\n"
	        "coroutine.yield()\n",
	        "nested-wait-state");
	coroutine.Start();

	EXPECT_EQ(coroutine.DispatchFrame(1), Lua::ScriptState::Yielded);
	EXPECT_EQ(coroutine.DispatchFrame(2), Lua::ScriptState::Completed)
	        << coroutine.ErrorMessage();
}

TEST_F(LuaCoroutineTest, WaitFramesInsideGsubCallbackIsAnError)
{
	engine.LoadScript("string.gsub('abc', '.', function() dosbox.wait_frames(1) end)\n",
	                  "callback-wait");
	coroutine.Start();

	EXPECT_EQ(coroutine.DispatchFrame(1), Lua::ScriptState::Error);
	EXPECT_NE(coroutine.ErrorMessage().find("wait_frames: cannot be called "
	                                        "from a callback"),
	          std::string::npos)
	        << coroutine.ErrorMessage();
}

TEST_F(LuaCoroutineTest, WaitFramesInsidePcallStillWorks)
{
	engine.LoadScript(
	        "assert(pcall(dosbox.wait_frames, 2))\n"
	        "assert(xpcall(dosbox.wait_frames, print, 1))\n",
	        "pcall-wait");
	coroutine.Start();

	EXPECT_EQ(coroutine.DispatchFrame(1), Lua::ScriptState::Yielded);
	EXPECT_EQ(coroutine.DispatchFrame(2), Lua::ScriptState::Yielded);
	EXPECT_EQ(coroutine.DispatchFrame(3), Lua::ScriptState::Yielded);
	EXPECT_EQ(coroutine.DispatchFrame(4), Lua::ScriptState::Completed)
	        << coroutine.ErrorMessage();
}

TEST_F(LuaCoroutineTest, WaitForTextInsideCoroutineDoesNotCutTheNextWaitShort)
{
	// Before the check, the refused call left the text wait armed. The
	// wait_frames below then resumed as soon as that stale wait timed
	// out instead of after its own 5 frames.
	engine.LoadScript(
	        "local ok, err = pcall(coroutine.wrap(function()\n"
	        "  dosbox.wait_for_text('NEVERAPPEARS', 1)\n"
	        "end))\n"
	        "assert(not ok and err:find('inside a coroutine', 1, true), err)\n"
	        "dosbox.wait_frames(5)\n",
	        "nested-wait-for-text");
	coroutine.Start();

	for (uint64_t frame = 1; frame <= 5; ++frame) {
		EXPECT_EQ(coroutine.DispatchFrame(frame), Lua::ScriptState::Yielded)
		        << "frame " << frame << ": " << coroutine.ErrorMessage();
	}
	EXPECT_EQ(coroutine.DispatchFrame(6), Lua::ScriptState::Completed)
	        << coroutine.ErrorMessage();
}

TEST_F(LuaCoroutineTest, TypeInsideCoroutineQueuesNothing)
{
	engine.LoadScript(
	        "local ok, err = pcall(coroutine.wrap(function() dosbox.type('abc') end))\n"
	        "assert(not ok and err:find('inside a coroutine', 1, true), err)\n"
	        "dosbox.wait_frames(3)\n",
	        "nested-type");
	coroutine.Start();

	// A queued type() would resume the script on the first frame the
	// keyboard buffer is empty, not after 3 frames.
	EXPECT_EQ(coroutine.DispatchFrame(1), Lua::ScriptState::Yielded);
	EXPECT_EQ(coroutine.DispatchFrame(2), Lua::ScriptState::Yielded);
	EXPECT_EQ(coroutine.DispatchFrame(3), Lua::ScriptState::Yielded);
	EXPECT_EQ(coroutine.DispatchFrame(4), Lua::ScriptState::Completed)
	        << coroutine.ErrorMessage();
}

} // namespace
