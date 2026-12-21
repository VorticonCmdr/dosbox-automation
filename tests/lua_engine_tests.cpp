// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "lua/lua_engine.h"
#include "lua/lua_guard.h"
#include "lua/lua_sandbox.h"
#include "lua/pattern_cost.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iterator>
#include <limits>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
}

namespace {

TEST(LuaEngine, ConstructsAndDestroys)
{
	auto engine = Lua::LuaEngine();
}

TEST(LuaEngine, MemoryCapEnforced)
{
	auto engine = Lua::LuaEngine();

	// A script that tries to keep more than the 16 MB cap. Every string
	// is within the cap on a single one.
	const auto result = engine.RunScript(
	        "local t = {}\n"
	        "for i = 1, 64 do t[i] = string.rep(tostring(i % 10), 1024 * 1024) .. i end\n",
	        "oom-test");
	EXPECT_FALSE(result.ok);
	EXPECT_NE(result.error.find("memory"), std::string::npos);
}

TEST(LuaEngine, MemoryUsageTracked)
{
	auto engine = Lua::LuaEngine();

	const auto baseline = engine.MemoryUsage();
	EXPECT_GT(baseline, 0u);

	auto result = engine.RunScript("local t = {} for i=1,10000 do t[i] = i end",
	                                "alloc-test");
	EXPECT_TRUE(result.ok);
	EXPECT_GT(engine.MemoryUsage(), baseline);
}

// -- Sandbox: blocked modules and functions --

TEST(LuaEngine, SandboxBlocksOsModule)
{
	auto engine = Lua::LuaEngine();
	const auto result = engine.RunScript("os.execute('echo pwned')", "os-escape");
	EXPECT_FALSE(result.ok);
}

TEST(LuaEngine, SandboxBlocksIoModule)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript("io.open('/etc/passwd', 'r')",
	                                      "io-escape");
	EXPECT_FALSE(result.ok);
}

TEST(LuaEngine, SandboxBlocksDebugModule)
{
	auto engine = Lua::LuaEngine();
	const auto result = engine.RunScript("debug.getinfo(1)", "debug-escape");
	EXPECT_FALSE(result.ok);
}

TEST(LuaEngine, SandboxBlocksPackageModule)
{
	auto engine = Lua::LuaEngine();
	const auto result = engine.RunScript("package.path = '.'", "package-escape");
	EXPECT_FALSE(result.ok);
}

TEST(LuaEngine, SandboxBlocksRequire)
{
	auto engine = Lua::LuaEngine();
	const auto result = engine.RunScript("require('os')", "require-escape");
	EXPECT_FALSE(result.ok);
}

TEST(LuaEngine, SandboxBlocksDofile)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript("dofile('/etc/passwd')",
	                                      "dofile-escape");
	EXPECT_FALSE(result.ok);
}

TEST(LuaEngine, SandboxBlocksLoadfile)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript("loadfile('/etc/passwd')()",
	                                      "loadfile-escape");
	EXPECT_FALSE(result.ok);
}

TEST(LuaEngine, SandboxBlocksLoad)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript("load('os.execute(\"echo\")')",
	                                      "load-escape");
	EXPECT_FALSE(result.ok);
}

// -- Sandbox: allowed libraries --

TEST(LuaEngine, SandboxAllowsStringLib)
{
	auto engine = Lua::LuaEngine();
	const auto result = engine.RunScript("local s = string.format('%d', 42)",
	                                      "string-ok");
	EXPECT_TRUE(result.ok);
}

TEST(LuaEngine, SandboxAllowsTableLib)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript("local t = {3,1,2} table.sort(t)",
	                                      "table-ok");
	EXPECT_TRUE(result.ok);
}

TEST(LuaEngine, SandboxAllowsMathLib)
{
	auto engine = Lua::LuaEngine();
	const auto result = engine.RunScript("local x = math.floor(3.14)", "math-ok");
	EXPECT_TRUE(result.ok);
}

TEST(LuaEngine, SandboxAllowsCoroutineLib)
{
	auto engine = Lua::LuaEngine();
	const auto result = engine.RunScript("local co = coroutine.create(function() end)",
	                                      "coroutine-ok");
	EXPECT_TRUE(result.ok);
}

TEST(LuaEngine, SandboxAllowsBaseFunctions)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "local n = tonumber('42')\n"
	        "local s = tostring(42)\n"
	        "local t = type(42)\n"
	        "local ok, err = pcall(function() error('test') end)\n"
	        "assert(not ok)\n",
	        "base-ok");
	EXPECT_TRUE(result.ok);
}

// -- Bytecode rejection --

TEST(LuaEngine, RejectsBytecode)
{
	auto engine = Lua::LuaEngine();

	// Lua bytecode header starts with \x1bLua
	const std::string bytecode = "\x1b\x4c\x75\x61\x54\x00\x00\x00";
	const auto result = engine.RunScript(bytecode, "bytecode-attack");
	EXPECT_FALSE(result.ok);
}

// -- Instruction limit --

TEST(LuaEngine, DefaultInstructionLimitStopsInfiniteLoop)
{
	auto engine = Lua::LuaEngine();

	// No explicit SetInstructionLimit - the default must stop this.
	const auto result = engine.RunScript("while true do end",
	                                      "default-limit-loop");
	EXPECT_FALSE(result.ok);
	EXPECT_NE(result.error.find("instruction"), std::string::npos);
}

TEST(LuaEngine, InstructionLimitStopsInfiniteLoop)
{
	auto engine = Lua::LuaEngine();
	engine.SetInstructionLimit(10000);

	const auto result = engine.RunScript("while true do end", "infinite-loop");
	EXPECT_FALSE(result.ok);
	EXPECT_NE(result.error.find("instruction"), std::string::npos);
}

TEST(LuaEngine, InstructionLimitAllowsShortScripts)
{
	auto engine = Lua::LuaEngine();
	engine.SetInstructionLimit(100000);

	const auto result = engine.RunScript(
	        "local sum = 0\n"
	        "for i = 1, 1000 do sum = sum + i end\n",
	        "short-script");
	EXPECT_TRUE(result.ok);
}

// -- Limits cannot be caught or outlasted --

constexpr auto InstructionLimitError = "instruction limit exceeded";

// The sandbox withholds setmetatable. These tests hand it back so they
// can cover __close handlers, as if some API leaked a metatable.
int LeakedSetMetatable(lua_State* L)
{
	lua_settop(L, 2);
	lua_setmetatable(L, 1);
	return 1;
}

bool GlobalIsNil(const Lua::LuaEngine& engine, const char* name)
{
	auto* L = engine.GetState();
	lua_getglobal(L, name);
	const bool is_nil = lua_isnil(L, -1);
	lua_pop(L, 1);
	return is_nil;
}

// Runs a script that must die on the instruction limit, then checks the
// engine still runs a normal script. The scripts only use bounded loops
// around the endless one, so a regression fails instead of hanging.
// Globals the script would set by outliving the limit are passed in
// must_stay_nil.
void ExpectStoppedByInstructionLimit(const std::string& script,
                                     const std::vector<const char*>& must_stay_nil = {})
{
	auto engine = Lua::LuaEngine();
	engine.SetInstructionLimit(20000);

	lua_pushcfunction(engine.GetState(), LeakedSetMetatable);
	lua_setglobal(engine.GetState(), "setmt");

	const auto result = engine.RunScript(script, "limit-bypass");
	EXPECT_FALSE(result.ok);
	EXPECT_EQ(result.error, InstructionLimitError);
	EXPECT_STREQ(engine.LimitError(), InstructionLimitError);

	for (const auto* name : must_stay_nil) {
		EXPECT_TRUE(GlobalIsNil(engine, name)) << name << " was set";
	}

	const auto next = engine.RunScript(
	        "local sum = 0\n"
	        "for i = 1, 5000 do sum = sum + i end\n"
	        "local ok = pcall(error, 'x')\n"
	        "assert(not ok)\n"
	        "assert(coroutine.wrap(function() return 7 end)() == 7)\n",
	        "after-limit");
	EXPECT_TRUE(next.ok) << next.error;
	EXPECT_EQ(engine.LimitError(), nullptr);
}

TEST(LuaEngine, LimitNotCaughtByPcallLoop)
{
	ExpectStoppedByInstructionLimit(
	        "for i = 1, 100 do\n"
	        "  pcall(function() while true do end end)\n"
	        "  rounds = i\n"
	        "end\n"
	        "survived = true\n",
	        {"rounds", "survived"});
}

TEST(LuaEngine, LimitNotCaughtByNestedPcall)
{
	ExpectStoppedByInstructionLimit(
	        "local function spin() while true do end end\n"
	        "pcall(pcall, pcall, spin)\n"
	        "pcall(function()\n"
	        "  pcall(spin)\n"
	        "  inner = true\n"
	        "  pcall(spin)\n"
	        "end)\n"
	        "survived = true\n",
	        {"inner", "survived"});
}

TEST(LuaEngine, LimitSkipsXpcallMessageHandler)
{
	// Lua calls the handler inside the hook, where hooks are off, so a
	// handler that got to run could spin unchecked.
	ExpectStoppedByInstructionLimit(
	        "xpcall(function() while true do end end, function(msg)\n"
	        "  handler_ran = true\n"
	        "  for i = 1, 20000000 do end\n"
	        "  return msg\n"
	        "end)\n"
	        "survived = true\n",
	        {"handler_ran", "survived"});
}

TEST(LuaEngine, LimitNotCaughtByFailingXpcallHandler)
{
	ExpectStoppedByInstructionLimit(
	        "for i = 1, 100 do\n"
	        "  xpcall(function() while true do end end,\n"
	        "         function() error('again') end)\n"
	        "  rounds = i\n"
	        "end\n",
	        {"rounds"});
}

TEST(LuaEngine, LimitTripsInsideXpcallHandler)
{
	ExpectStoppedByInstructionLimit(
	        "local function spin() for i = 1, 20000000 do end end\n"
	        "xpcall(error, function()\n"
	        "  xpcall(error, spin)\n"
	        "  inner = true\n"
	        "  spin()\n"
	        "end)\n"
	        "survived = true\n",
	        {"inner", "survived"});
}

TEST(LuaEngine, XpcallHandlerStillRunsBelowLimit)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "local ok, msg = xpcall(function() error('boom', 0) end,\n"
	        "                       function(m) return 'handled ' .. m end)\n"
	        "assert(not ok and msg == 'handled boom', tostring(msg))\n"
	        "local ok2, a, b = xpcall(function(x, y) return y, x end,\n"
	        "                         print, 1, 2)\n"
	        "assert(ok2 and a == 2 and b == 1)\n"
	        "assert(not pcall(xpcall, print))\n",
	        "xpcall-ok");
	EXPECT_TRUE(result.ok) << result.error;
}

TEST(LuaEngine, LimitNotCaughtByCoroutineWrapLoop)
{
	ExpectStoppedByInstructionLimit(
	        "for i = 1, 100 do\n"
	        "  pcall(coroutine.wrap(function() while true do end end))\n"
	        "  for j = 1, 1000 do end\n"
	        "  rounds = i\n"
	        "end\n",
	        {"rounds"});
}

TEST(LuaEngine, LimitNotCaughtByCoroutineResume)
{
	ExpectStoppedByInstructionLimit(
	        "local co = coroutine.create(function()\n"
	        "  coroutine.yield()\n"
	        "  while true do end\n"
	        "end)\n"
	        "coroutine.resume(co)\n"
	        "-- The resuming thread has its own countdown and may run up to\n"
	        "-- one hook interval before the limit reaches it too.\n"
	        "for i = 1, 100 do\n"
	        "  coroutine.resume(co)\n"
	        "  for j = 1, 1000 do end\n"
	        "  rounds = i\n"
	        "end\n",
	        {"rounds"});
}

TEST(LuaEngine, LimitCountsShortLivedCoroutines)
{
	// Each thread has its own hook countdown. No coroutine here runs
	// long enough to reach it, so only the charge per new thread stops
	// the tree.
	ExpectStoppedByInstructionLimit(
	        "local function spawn(depth)\n"
	        "  if depth == 0 then return end\n"
	        "  for i = 1, 20 do coroutine.wrap(spawn)(depth - 1) end\n"
	        "end\n"
	        "spawn(3)\n"
	        "survived = true\n",
	        {"survived"});
}

TEST(LuaEngine, NoNewCoroutinesAfterLimit)
{
	ExpectStoppedByInstructionLimit(
	        "local mt = {__close = coroutine.wrap}\n"
	        "pcall(function()\n"
	        "  local x <close> = setmt({}, mt)\n"
	        "  while true do end\n"
	        "end)\n"
	        "survived = true\n",
	        {"survived"});
}

TEST(LuaEngine, LimitNotOutlastedByCloseHandler)
{
	// The handler re-arms itself with a fresh to-be-closed variable,
	// which would restart it on every unwind if it got to run at all.
	ExpectStoppedByInstructionLimit(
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
	        "survived = true\n",
	        {"closes", "survived"});
}

TEST(LuaEngine, LimitNotOutlastedByCloseHandlerInCoroutine)
{
	// coroutine.wrap and coroutine.close run a dead coroutine's pending
	// __close handlers. After a hook error that used to happen with
	// hooks off.
	ExpectStoppedByInstructionLimit(
	        "local mt = {__close = function()\n"
	        "  close_ran = true\n"
	        "  for i = 1, 20000000 do end\n"
	        "end}\n"
	        "local function body()\n"
	        "  local x <close> = setmt({}, mt)\n"
	        "  while true do end\n"
	        "end\n"
	        "pcall(coroutine.wrap(body))\n"
	        "local co = coroutine.create(body)\n"
	        "coroutine.resume(co)\n"
	        "coroutine.close(co)\n"
	        "survived = true\n",
	        {"close_ran", "survived"});
}

TEST(LuaEngine, LimitNotCaughtInsideStringCallback)
{
	ExpectStoppedByInstructionLimit(
	        "string.gsub(string.rep('a', 100), 'a', function()\n"
	        "  pcall(function() while true do end end)\n"
	        "  calls = (calls or 0) + 1\n"
	        "end)\n"
	        "survived = true\n",
	        {"calls", "survived"});
}

TEST(LuaEngine, LimitNotCaughtInsideSortComparator)
{
	ExpectStoppedByInstructionLimit(
	        "local t = {}\n"
	        "for i = 1, 50 do t[i] = i end\n"
	        "pcall(table.sort, t, function(a, b)\n"
	        "  pcall(function() while true do end end)\n"
	        "  compared = true\n"
	        "  return a < b\n"
	        "end)\n"
	        "survived = true\n",
	        {"compared", "survived"});
}

TEST(LuaEngine, WallClockLimitNotCaughtByPcallLoop)
{
	auto engine = Lua::LuaEngine();
	engine.SetInstructionLimit(1'000'000'000'000);
	engine.SetWallClockLimit(50);

	const auto result = engine.RunScript(
	        "for i = 1, 100 do\n"
	        "  pcall(function() while true do end end)\n"
	        "end\n",
	        "wall-clock-pcall");
	EXPECT_FALSE(result.ok);
	EXPECT_EQ(result.error, "wall-clock time limit exceeded");

	const auto next = engine.RunScript("local x = 1", "after-wall-clock");
	EXPECT_TRUE(next.ok) << next.error;
}

TEST(LuaEngine, CoroutineErrorsStillPropagate)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "local co = coroutine.create(function(a)\n"
	        "  local b = coroutine.yield(a + 1)\n"
	        "  error('boom ' .. b, 0)\n"
	        "end)\n"
	        "local ok, v = coroutine.resume(co, 1)\n"
	        "assert(ok and v == 2)\n"
	        "local ok2, err = coroutine.resume(co, 'x')\n"
	        "assert(not ok2 and err == 'boom x', tostring(err))\n"
	        "assert(coroutine.status(co) == 'dead')\n"
	        "local gen = coroutine.wrap(function()\n"
	        "  for i = 1, 3 do coroutine.yield(i) end\n"
	        "end)\n"
	        "assert(gen() == 1 and gen() == 2 and gen() == 3)\n"
	        "assert(not pcall(coroutine.create, 42))\n",
	        "coroutine-semantics");
	EXPECT_TRUE(result.ok) << result.error;
}

TEST(LuaEngine, ResetTimersClearsTrippedLimit)
{
	auto engine = Lua::LuaEngine();
	engine.SetInstructionLimit(10000);

	const auto r1 = engine.RunScript("while true do end", "trip");
	EXPECT_FALSE(r1.ok);
	EXPECT_STREQ(engine.LimitError(), InstructionLimitError);

	engine.ResetTimers();
	EXPECT_EQ(engine.LimitError(), nullptr);

	engine.Reset();
	EXPECT_EQ(engine.LimitError(), nullptr);
}

// -- Reset and sequential script isolation --

TEST(LuaEngine, ResetClearsScriptState)
{
	auto engine = Lua::LuaEngine();

	auto result = engine.RunScript("my_global = 42", "set-global");
	EXPECT_TRUE(result.ok);

	engine.Reset();

	result = engine.RunScript("assert(my_global == nil, 'leaked: ' .. tostring(my_global))",
	                           "check-leak");
	EXPECT_TRUE(result.ok) << result.error;
}

TEST(LuaEngine, ResetKeepsSandbox)
{
	auto engine = Lua::LuaEngine();
	engine.Reset();

	auto result = engine.RunScript("os.execute('echo pwned')",
	                                "post-reset-escape");
	EXPECT_FALSE(result.ok);
}

TEST(LuaEngine, SequentialScriptsIsolated)
{
	auto engine = Lua::LuaEngine();

	auto r1 = engine.RunScript("shared = 'first'", "script-1");
	EXPECT_TRUE(r1.ok);

	engine.Reset();

	auto r2 = engine.RunScript("assert(shared == nil, 'leaked from script-1')",
	                            "script-2");
	EXPECT_TRUE(r2.ok) << r2.error;
}

TEST(LuaEngine, ResetPreservesInstructionLimit)
{
	auto engine = Lua::LuaEngine();
	engine.SetInstructionLimit(10000);

	engine.Reset();

	const auto result = engine.RunScript("while true do end", "post-reset-loop");
	EXPECT_FALSE(result.ok);
	EXPECT_NE(result.error.find("instruction"), std::string::npos);
}

// -- Pattern calls on long subjects --

TEST(LuaEngine, PatternFindAllowsShortStrings)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "local pos = string.find('hello world', 'world')\n"
	        "assert(pos == 7)\n",
	        "find-short");
	EXPECT_TRUE(result.ok) << result.error;
}

// The length of the subject alone is no reason to refuse: these are all
// one pass over it.
TEST(LuaEngine, PatternCallsThatAreCheapWorkOnTheLargestString)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "local s = string.rep('a', 2 * 1024 * 1024 - 1) .. 'b'\n"
	        "assert(string.find(s, 'b') == #s)\n"
	        "assert(string.find(s, 'b', 1, true) == #s)\n"
	        "assert(string.match(s, 'b$') == 'b')\n"
	        "assert(string.find(s, '%d') == nil)\n"
	        "local out, n = string.gsub(string.rep('a', 100000), 'a', 'b')\n"
	        "assert(n == 100000 and #out == 100000)\n",
	        "long-subjects");
	EXPECT_TRUE(result.ok) << result.error;
}

// -- Pattern complexity guard --

TEST(LuaEngine, PatternRejectsCatastrophicPattern)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "local s = string.rep('a', 40)\n"
	        "local p = string.rep('.-', 8) .. 'z'\n"
	        "return string.find(s, p)\n",
	        "redos");
	EXPECT_FALSE(result.ok);
	EXPECT_NE(result.error.find("too complex"), std::string::npos);
}

TEST(LuaEngine, PatternRejectsRuntimeBuiltComplexPattern)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "local s = string.rep('a', 200)\n"
	        "local p = string.rep('.-', 12) .. 'z'\n"
	        "return string.match(s, p)\n",
	        "redos-runtime");
	EXPECT_FALSE(result.ok);
	EXPECT_NE(result.error.find("too complex"), std::string::npos);
}

TEST(LuaEngine, PatternAllowsSimpleOnLargeSubject)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "local s = string.rep('a', 60 * 1024) .. 'b'\n"
	        "return (string.find(s, 'b') ~= nil)\n",
	        "simple-large");
	EXPECT_TRUE(result.ok) << result.error;
}

TEST(LuaEngine, PatternAllowsComplexOnSmallSubject)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "local s = 'Drive C: ready  Insert disk 2'\n"
	        "return string.match(s, 'disk%%s*(%%d+)')\n",
	        "screen-text");
	EXPECT_TRUE(result.ok) << result.error;
}

TEST(LuaEngine, PatternQuantifierInsideSetIsLiteral)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "local s = string.rep('x', 60 * 1024)\n"
	        "return (string.find(s, '[*+-]') == nil)\n",
	        "set-literal");
	EXPECT_TRUE(result.ok) << result.error;
}

TEST(LuaEngine, PatternEscapedQuantifierIsLiteral)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "local s = string.rep('a', 60 * 1024) .. '*'\n"
	        "return (string.find(s, '%%*') ~= nil)\n",
	        "escaped-literal");
	EXPECT_TRUE(result.ok) << result.error;
}

// -- Metatable escape --

TEST(LuaEngine, SandboxBlocksGetmetatable)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript("local mt = getmetatable('')\n",
	                                      "metatable-escape");
	EXPECT_FALSE(result.ok);
}

// S1: setmetatable allows __gc, __index, __tostring injection
TEST(LuaEngine, SandboxBlocksSetmetatable)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "local t = {}\n"
	        "setmetatable(t, {__tostring = function() return 'injected' end})\n",
	        "setmetatable-escape");
	EXPECT_FALSE(result.ok);
}

// S2: string.dump leaks bytecode representation
TEST(LuaEngine, SandboxBlocksStringDump)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "local bc = string.dump(function() return 1 end)\n",
	        "string-dump-escape");
	EXPECT_FALSE(result.ok);
}

// S3: collectgarbage does unbounded C-side work, bypasses instruction hook
TEST(LuaEngine, SandboxBlocksCollectgarbage)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript("collectgarbage('count')\n",
	                                      "collectgarbage-escape");
	EXPECT_FALSE(result.ok);
}

// S4: raw* functions bypass metamethods
TEST(LuaEngine, SandboxBlocksRawset)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript("rawset({}, 'k', 'v')\n",
	                                      "rawset-escape");
	EXPECT_FALSE(result.ok);
}

TEST(LuaEngine, SandboxBlocksRawget)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript("rawget({}, 'k')\n",
	                                      "rawget-escape");
	EXPECT_FALSE(result.ok);
}

TEST(LuaEngine, SandboxBlocksRawlen)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript("rawlen({})\n",
	                                      "rawlen-escape");
	EXPECT_FALSE(result.ok);
}

TEST(LuaEngine, SandboxBlocksRawequal)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript("rawequal({}, {})\n",
	                                      "rawequal-escape");
	EXPECT_FALSE(result.ok);
}

// S5: timers must reset at start, not just at load
TEST(LuaEngine, ResetTimersClearsCounters)
{
	auto engine = Lua::LuaEngine();
	engine.SetInstructionLimit(50000);

	// Burn through most of the instruction budget.
	auto r1 = engine.RunScript(
	        "local sum = 0 for i = 1, 10000 do sum = sum + i end",
	        "burn-budget");
	EXPECT_TRUE(r1.ok) << r1.error;

	// Without ResetTimers, a second run would start with the
	// accumulated count and might exceed the limit.
	engine.ResetTimers();

	auto r2 = engine.RunScript(
	        "local sum = 0 for i = 1, 10000 do sum = sum + i end",
	        "after-reset");
	EXPECT_TRUE(r2.ok) << r2.error;
}

// A1: non-string error objects must not crash
TEST(LuaEngine, NonStringErrorTableDoesNotCrash)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript("error({})", "table-error");
	EXPECT_FALSE(result.ok);
	EXPECT_NE(result.error.find("non-string error"), std::string::npos);
}

TEST(LuaEngine, NonStringErrorNilDoesNotCrash)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript("error(nil)", "nil-error");
	EXPECT_FALSE(result.ok);
}

TEST(LuaEngine, NonStringErrorBoolDoesNotCrash)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript("error(true)", "bool-error");
	EXPECT_FALSE(result.ok);
	EXPECT_NE(result.error.find("non-string error"), std::string::npos);
}

// D1: seed parameter produces deterministic random output
TEST(LuaEngine, SeedRandomProducesDeterministicOutput)
{
	auto run_seeded = [](int64_t seed) -> std::string {
		auto engine = Lua::LuaEngine();
		engine.SeedRandom(seed);
		auto result = engine.RunScript(
		        "result = ''\n"
		        "for i = 1, 5 do\n"
		        "  result = result .. tostring(math.random(1, 1000)) .. ','\n"
		        "end\n",
		        "seed-test");
		if (!result.ok) {
			return "ERROR: " + result.error;
		}

		auto* L = engine.GetState();
		lua_getglobal(L, "result");
		const char* s = lua_tostring(L, -1);
		std::string out = s ? s : "";
		lua_pop(L, 1);
		return out;
	};

	// Same seed must produce same sequence.
	const auto seq1 = run_seeded(42);
	const auto seq2 = run_seeded(42);
	EXPECT_EQ(seq1, seq2);
	EXPECT_FALSE(seq1.empty());

	// Different seed must produce different sequence.
	const auto seq3 = run_seeded(99);
	EXPECT_NE(seq1, seq3);
}

// -- Pattern cost accounts for the start position --

// An unanchored search retries the pattern at every start position, so
// one lazy quantifier is already quadratic. On 64 KB that is 2e9 steps
// in a single C call no hook can interrupt.
TEST(LuaEngine, PatternRejectsUnanchoredQuantifierOnLargeSubject)
{
	auto engine = Lua::LuaEngine();
	const auto result = engine.RunScript("return string.find(string.rep('a', 65536), '.-b')\n",
	                                     "quadratic-find");
	EXPECT_FALSE(result.ok);
	EXPECT_NE(result.error.find("too complex"), std::string::npos)
	        << result.error;
}

TEST(LuaEngine, PatternAllowsUnanchoredQuantifierOnScreenSizedSubject)
{
	// 132 columns by 60 rows plus newlines, the largest text screen.
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "local s = string.rep('x', 7979) .. '7'\n"
	        "assert(string.match(s, '(%d+)$') == '7')\n",
	        "screen-sized");
	EXPECT_TRUE(result.ok) << result.error;
}

TEST(LuaEngine, PatternAnchoredSearchIsCheaperThanUnanchored)
{
	auto engine = Lua::LuaEngine();

	auto result = engine.RunScript("return string.find(string.rep('a', 60000), '^a-b')\n",
	                               "anchored");
	EXPECT_TRUE(result.ok) << result.error;

	result = engine.RunScript("return string.find(string.rep('a', 60000), 'a-b')\n",
	                          "unanchored");
	EXPECT_FALSE(result.ok);
	EXPECT_NE(result.error.find("too complex"), std::string::npos)
	        << result.error;
}

// gmatch has no anchor: a leading ^ is an ordinary character there and
// the iteration still rescans from every position.
TEST(LuaEngine, PatternGmatchCaretDoesNotAnchor)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "local n = 0\n"
	        "for _ in string.gmatch(string.rep('a', 60000), '^a-b') do n = n + 1 end\n"
	        "assert(n == 0)\n"
	        "for m in string.gmatch('a^b ^ab', '^a') do n = n + 1 end\n"
	        "assert(n == 1)\n",
	        "gmatch-caret");
	// No ^ in the subject: every position fails on its first character.
	EXPECT_TRUE(result.ok) << result.error;
}

TEST(LuaEngine, PatternGmatchIsMeasuredOnEveryStep)
{
	auto engine = Lua::LuaEngine();
	auto result = engine.RunScript(
	        "local it = string.gmatch(string.rep('a', 60000), 'a-b')\n"
	        "local ok, err = pcall(it)\n"
	        "assert(not ok)\n"
	        "error(err, 0)\n",
	        "gmatch-quadratic");
	EXPECT_FALSE(result.ok);
	EXPECT_NE(result.error.find("too complex"), std::string::npos)
	        << result.error;

	result = engine.RunScript(
	        "local words = {}\n"
	        "for w, n in string.gmatch(string.rep('key=12 ', 2000), '(%a+)=(%d+)') do\n"
	        "  words[#words + 1] = w .. n\n"
	        "end\n"
	        "assert(#words == 2000 and words[2000] == 'key12')\n"
	        "local empty = 0\n"
	        "for m in string.gmatch('abc', 'x*') do empty = empty + 1 end\n"
	        "assert(empty == 4)\n"
	        "local it = string.gmatch('ab', '%a')\n"
	        "assert(it() == 'a' and it() == 'b' and it() == nil and it() == nil)\n"
	        "local from = {}\n"
	        "for m in string.gmatch('abcdef', '%a', 5) do from[#from + 1] = m end\n"
	        "assert(table.concat(from) == 'ef')\n"
	        "for m in string.gmatch('abcdef', '%a', -1) do from[#from + 1] = m end\n"
	        "assert(table.concat(from) == 'eff')\n",
	        "gmatch-ordinary");
	EXPECT_TRUE(result.ok) << result.error;
}

TEST(LuaEngine, PatternGsubRescansLikeAnUnanchoredSearch)
{
	auto engine = Lua::LuaEngine();
	// Blanks to the very end are matched in one go...
	auto result = engine.RunScript(
	        "local out, n = string.gsub(string.rep(' ', 60000), '%s+$', '')\n"
	        "assert(out == '' and n == 1)\n",
	        "gsub-trim");
	EXPECT_TRUE(result.ok) << result.error;

	// ...but with something behind them the search starts over at
	// every one of them.
	result = engine.RunScript("return string.gsub(string.rep(' ', 60000) .. 'x', '%s+$', '')\n",
	                          "gsub-trim-quadratic");
	EXPECT_FALSE(result.ok);
	EXPECT_NE(result.error.find("too complex"), std::string::npos)
	        << result.error;
}

// A quantifier on the last pattern item cannot backtrack, so the common
// "collapse whitespace" call stays usable on large strings.
TEST(LuaEngine, PatternAllowsTrailingQuantifierOnLargeSubject)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "local s = string.rep('a  ', 20000)\n"
	        "local out, n = string.gsub(s, '%s+', ' ')\n"
	        "assert(n == 20000 and #out == 40000)\n"
	        "assert(string.find(s, '(a+)') == 1)\n",
	        "trailing-quantifier");
	EXPECT_TRUE(result.ok) << result.error;
}

// Every optional item doubles the paths: 40 of them is 2^40.
TEST(LuaEngine, PatternRejectsManyOptionalItems)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "local s = string.rep('a', 40)\n"
	        "return string.find(s, string.rep('a?', 40) .. 'b')\n",
	        "optional-blowup");
	EXPECT_FALSE(result.ok);
	EXPECT_NE(result.error.find("too complex"), std::string::npos)
	        << result.error;
}

// %b scans to the end of the subject from every start position.
TEST(LuaEngine, PatternCountsBalancedMatchAsQuantifier)
{
	auto engine = Lua::LuaEngine();
	const auto result = engine.RunScript("return string.find(string.rep('(', 60000), '%b()')\n",
	                                     "balanced");
	EXPECT_FALSE(result.ok);
	EXPECT_NE(result.error.find("too complex"), std::string::npos)
	        << result.error;
}

// After a quantifier, - is a plain character: '%d+-%d+' has one
// quantifier that can backtrack, not three.
TEST(LuaEngine, PatternLiteralMinusAfterQuantifierIsNotCounted)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "local s = string.rep('x', 5000) .. '10-20'\n"
	        "assert(string.match(s, '%d+-%d+') == '10-20')\n",
	        "literal-minus");
	EXPECT_TRUE(result.ok) << result.error;
}

TEST(LuaEngine, PatternPlainFindIgnoresPatternCharacters)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "local s = string.rep('a', 60000) .. '.-.-.-b'\n"
	        "assert(string.find(s, '.-.-.-b', 1, true) == 60001)\n",
	        "plain-find");
	EXPECT_TRUE(result.ok) << result.error;
}

TEST(LuaEngine, PatternMalformedPatternsStillReachTheMatcherSafely)
{
	auto engine = Lua::LuaEngine();
	for (const char* pattern :
	     {"'%'", "'['", "'[^'", "'[%'", "'%b'", "'%bx'", "'%f'", "'(('", "'a*+-?'", "'[a-'", "'%f['"}) {
		const auto result = engine.RunScript(
		        std::string("return pcall(string.find, 'abc', ") +
		                pattern + ")",
		        "malformed");
		EXPECT_TRUE(result.ok) << pattern << ": " << result.error;
	}
}

// With the instruction hook off, only the check in the guard itself can
// stop a loop of matcher calls.
TEST(LuaEngine, PatternCallLoopStopsAtWallClockLimit)
{
	auto engine = Lua::LuaEngine();
	engine.SetInstructionLimit(0);
	engine.SetWallClockLimit(50);

	const auto result = engine.RunScript(
	        "local s = string.rep('a', 2000)\n"
	        "for i = 1, 100000 do string.find(s, '.-b') end\n",
	        "matcher-loop");
	EXPECT_FALSE(result.ok);
	EXPECT_NE(result.error.find("wall-clock"), std::string::npos) << result.error;
}

// -- Error messages are bounded and never allocate --

TEST(LuaEngine, HugeErrorMessageIsTruncated)
{
	auto engine = Lua::LuaEngine();
	const auto result = engine.RunScript("error(string.rep('x', 1024 * 1024))",
	                                     "huge-error");
	EXPECT_FALSE(result.ok);
	EXPECT_LE(result.error.size(), Lua::MaxErrorMessageBytes + 32);
	EXPECT_NE(result.error.find("(truncated)"), std::string::npos);
}

TEST(LuaEngine, NumericErrorObjectsAreReported)
{
	auto engine = Lua::LuaEngine();

	auto result = engine.RunScript("error(42)", "int-error");
	EXPECT_FALSE(result.ok);
	EXPECT_EQ(result.error, "42");

	result = engine.RunScript("error(1.5)", "float-error");
	EXPECT_FALSE(result.ok);
	EXPECT_EQ(result.error, "1.5");
}

TEST(LuaEngine, TruncateMessageKeepsShortTextAndMarksLongText)
{
	EXPECT_EQ(Lua::TruncateMessage("short", 16), "short");
	const auto cut = Lua::TruncateMessage(std::string(100, 'x'), 16);
	EXPECT_EQ(cut.substr(0, 16), std::string(16, 'x'));
	EXPECT_NE(cut.find("(truncated)"), std::string::npos);
}

// -- Host-side calls survive an exhausted memory cap --

// Each cap leaves the host a different amount of room, so the sweep
// makes the allocation fail at every step of state setup, compile and
// seeding in turn. None of them may reach the panic handler and abort.
TEST(LuaEngine, HostCallsNeverAbortWhenMemoryRunsOut)
{
	int usable = 0;
	for (size_t cap = 0; cap <= 64 * 1024; cap += 256) {
		Lua::LuaEngine engine(cap);

		const auto loaded = engine.LoadScript(
		        "local t = {} for i = 1, 100 do t[i] = tostring(i) end",
		        "sweep");
		if (!loaded.ok) {
			EXPECT_FALSE(loaded.error.empty());
			continue;
		}

		const auto seeded = engine.SeedRandom(1234);
		EXPECT_TRUE(seeded.ok || !seeded.error.empty());
		EXPECT_EQ(lua_gettop(engine.GetState()), 0);

		const auto replaced = engine.ReplaceScript("return 1", "sweep-2");
		EXPECT_TRUE(replaced.ok || !replaced.error.empty());
		++usable;
	}
	EXPECT_GT(usable, 0);
}

TEST(LuaEngine, EngineWithoutRoomForAStateReportsErrors)
{
	Lua::LuaEngine engine(16);
	EXPECT_EQ(engine.GetState(), nullptr);

	EXPECT_FALSE(engine.LoadScript("return 1", "no-state").ok);
	EXPECT_FALSE(engine.RunScript("return 1", "no-state").ok);
	EXPECT_FALSE(engine.ReplaceScript("return 1", "no-state").ok);
	EXPECT_FALSE(engine.SeedRandom(1).ok);
	engine.Reset();
	EXPECT_EQ(engine.GetState(), nullptr);
}

TEST(LuaEngine, SeedRandomFailureLeavesTheStackBalanced)
{
	auto engine = Lua::LuaEngine();
	ASSERT_TRUE(engine.RunScript("math.randomseed = nil", "break-math").ok);

	const auto seeded = engine.SeedRandom(7);
	EXPECT_FALSE(seeded.ok);
	EXPECT_EQ(lua_gettop(engine.GetState()), 0);

	ASSERT_TRUE(engine.RunScript("math = nil", "remove-math").ok);
	EXPECT_TRUE(engine.SeedRandom(7).ok);
	EXPECT_EQ(lua_gettop(engine.GetState()), 0);
}

// -- Replacing and reloading the script --

TEST(LuaEngine, ReplaceScriptKeepsTheOldScriptWhenTheNewOneDoesNotCompile)
{
	auto engine = Lua::LuaEngine();
	ASSERT_TRUE(engine.ReplaceScript("kept = true", "first").ok);
	const auto generation = engine.StateGeneration();
	auto* state           = engine.GetState();

	const auto result = engine.ReplaceScript("this is not lua (((", "second");
	EXPECT_FALSE(result.ok);
	EXPECT_FALSE(result.error.empty());

	EXPECT_TRUE(engine.HasLoadedScript());
	EXPECT_EQ(engine.StateGeneration(), generation);
	EXPECT_EQ(engine.GetState(), state);
}

TEST(LuaEngine, ReplaceScriptStartsFromACleanState)
{
	auto engine = Lua::LuaEngine();
	ASSERT_TRUE(engine.RunScript("leaked = 1 string.rep = nil", "dirty").ok);
	EXPECT_TRUE(engine.StateIsUsed());
	const auto generation = engine.StateGeneration();

	ASSERT_TRUE(engine.ReplaceScript("return 1", "clean").ok);
	EXPECT_FALSE(engine.StateIsUsed());
	EXPECT_NE(engine.StateGeneration(), generation);

	auto* L = engine.GetState();
	EXPECT_EQ(lua_getglobal(L, "leaked"), LUA_TNIL);
	lua_pop(L, 1);
	lua_getglobal(L, "string");
	EXPECT_EQ(lua_getfield(L, -1, "rep"), LUA_TFUNCTION);
	lua_pop(L, 2);
}

TEST(LuaEngine, ReloadScriptNeedsALoadedScript)
{
	auto engine = Lua::LuaEngine();
	EXPECT_FALSE(engine.ReloadScript().ok);

	ASSERT_TRUE(engine.LoadScript("return 1", "loaded").ok);
	EXPECT_TRUE(engine.ReloadScript().ok);
	EXPECT_TRUE(engine.HasLoadedScript());

	engine.Reset();
	EXPECT_FALSE(engine.ReloadScript().ok);
}

// A source far beyond what the API accepts, made of distinct global
// names so the compiled chunk is many times its own size.
std::string SourceCompilingBeyond(const size_t bytes)
{
	std::string source = {};
	for (int i = 0; source.size() < bytes / 8; ++i) {
		source += "g" + std::to_string(i) + "=1\n";
	}
	return source;
}

TEST(LuaEngine, ReplaceScriptCompilesUnderTheCompileBudget)
{
	auto engine = Lua::LuaEngine();
	ASSERT_GT(engine.MemoryCap(), Lua::LuaEngine::CompileBudgetBytes);
	ASSERT_TRUE(engine.ReplaceScript("kept = true", "first").ok);
	const auto generation = engine.StateGeneration();

	const auto result = engine.ReplaceScript(
	        SourceCompilingBeyond(Lua::LuaEngine::CompileBudgetBytes), "huge");
	EXPECT_FALSE(result.ok);
	// A source this large can also run into the compile deadline first
	// on a busy machine. Either way it must not be adopted.
	const auto hit_memory = result.error.find("memory") != std::string::npos;
	const auto hit_deadline = result.error.find("too long") != std::string::npos;
	EXPECT_TRUE(hit_memory || hit_deadline) << result.error;

	EXPECT_TRUE(engine.HasLoadedScript());
	EXPECT_EQ(engine.StateGeneration(), generation);
}

TEST(LuaEngine, ReplacedScriptRunsUnderTheFullMemoryCap)
{
	auto engine = Lua::LuaEngine();
	ASSERT_TRUE(engine.ReplaceScript("return 1", "small").ok);

	const auto beyond_budget = Lua::LuaEngine::CompileBudgetBytes + 1024 * 1024;
	ASSERT_LT(beyond_budget, engine.MemoryCap());

	const auto megabytes = beyond_budget / (1024 * 1024) + 1;
	const auto result    = engine.RunScript(
	        "kept = {}\n"
	        "for i = 1, " +
	                std::to_string(megabytes) +
	                " do\n"
	                "  kept[i] = string.rep(tostring(i % 10), 1024 * 1024) .. i\n"
	                "end\n",
	        "big-strings");
	EXPECT_TRUE(result.ok) << result.error;
	EXPECT_GT(engine.MemoryUsage(), Lua::LuaEngine::CompileBudgetBytes);
}

TEST(LuaEngine, MissingStateCarriesItsReason)
{
	Lua::LuaEngine usable;
	EXPECT_TRUE(usable.StateError().empty());

	Lua::LuaEngine too_small(16);
	ASSERT_EQ(too_small.GetState(), nullptr);
	EXPECT_FALSE(too_small.StateError().empty());

	const auto replaced = too_small.ReplaceScript("return 1", "no-state");
	EXPECT_FALSE(replaced.ok);
	EXPECT_NE(replaced.error.find(too_small.StateError()), std::string::npos)
	        << replaced.error;
}

// -- Exceptions from host code called by Lua (lua_guard.h) --

struct DestructionWitness {
	bool* destroyed = nullptr;
	~DestructionWitness()
	{
		*destroyed = true;
	}
};

bool witness_destroyed = false;

int ThrowsRuntimeError(lua_State* L)
{
	Lua::RunGuarded(L, "helper", [] {
		const DestructionWitness witness = {&witness_destroyed};
		const std::string text(64, 'x');
		throw std::runtime_error("helper failed on " + text);
	});
	return 0;
}

int ThrowsBadAlloc(lua_State* L)
{
	Lua::RunGuarded(L, "helper", [] {
		const std::vector<int> values(16, 1);
		throw std::bad_alloc();
	});
	return 0;
}

int ThrowsNonException(lua_State* L)
{
	Lua::RunGuarded(L, "helper", [] { throw 42; });
	return 0;
}

int ThrowsLongMessage(lua_State* L)
{
	Lua::RunGuarded(L, "helper", [] {
		throw std::runtime_error(std::string(100000, 'm'));
	});
	return 0;
}

int ReturnsAHelperResult(lua_State* L)
{
	lua_Integer length = 0;
	Lua::RunGuarded(L, "helper", [&] {
		const std::string text = "four";
		length                 = static_cast<lua_Integer>(text.size());
	});
	lua_pushinteger(L, length);
	return 1;
}

class LuaGuardTest : public testing::Test {
protected:
	Lua::LuaEngine engine;

	void Register(const char* name, const lua_CFunction function)
	{
		lua_pushcfunction(engine.GetState(), function);
		lua_setglobal(engine.GetState(), name);
	}

	// The error message of script, empty when it ran.
	std::string ErrorOf(const std::string& script)
	{
		const auto result = engine.RunScript(script, "guard");
		return result.ok ? std::string() : result.error;
	}
};

TEST_F(LuaGuardTest, ExceptionBecomesALuaError)
{
	Register("throws", ThrowsRuntimeError);
	witness_destroyed = false;

	const auto error = ErrorOf("throws()");
	EXPECT_NE(error.find("helper: helper failed on xxx"), std::string::npos)
	        << error;
	EXPECT_TRUE(witness_destroyed);
}

TEST_F(LuaGuardTest, ScriptCanCatchTheErrorAndCarryOn)
{
	Register("throws", ThrowsRuntimeError);
	Register("works", ReturnsAHelperResult);

	const auto error = ErrorOf(
	        "for i = 1, 100 do\n"
	        "  local ok, message = pcall(throws)\n"
	        "  assert(not ok)\n"
	        "  assert(string.find(message, 'helper failed', 1, true))\n"
	        "end\n"
	        "assert(works() == 4)\n");
	EXPECT_TRUE(error.empty()) << error;
	EXPECT_EQ(lua_gettop(engine.GetState()), 0);
}

TEST_F(LuaGuardTest, OutOfHostMemoryBecomesALuaError)
{
	Register("throws", ThrowsBadAlloc);
	const auto error = ErrorOf("throws()");
	EXPECT_NE(error.find("helper: out of memory in the host"), std::string::npos)
	        << error;
}

TEST_F(LuaGuardTest, NonStandardExceptionBecomesALuaError)
{
	Register("throws", ThrowsNonException);
	const auto error = ErrorOf("throws()");
	EXPECT_NE(error.find("helper: unknown error in the host"), std::string::npos)
	        << error;
}

TEST_F(LuaGuardTest, ExceptionMessageIsCut)
{
	Register("throws", ThrowsLongMessage);
	const auto error = ErrorOf("throws()");
	EXPECT_NE(error.find("mmmm"), std::string::npos) << error;
	EXPECT_LT(error.size(), Lua::HostFailure::MaxMessageBytes + 64);
}

TEST_F(LuaGuardTest, ErrorIsRaisedInsideACoroutineToo)
{
	Register("throws", ThrowsRuntimeError);
	const auto error = ErrorOf(
	        "local co = coroutine.create(function() throws() end)\n"
	        "local ok, message = coroutine.resume(co)\n"
	        "assert(not ok)\n"
	        "assert(string.find(message, 'helper failed', 1, true))\n");
	EXPECT_TRUE(error.empty()) << error;
}

TEST(LuaGuard, GuardedReportsSuccessAndFailure)
{
	int ran       = 0;
	const auto ok = Lua::Guarded([&] { ++ran; });
	EXPECT_FALSE(ok.failed);
	EXPECT_EQ(ran, 1);

	const auto failed = Lua::Guarded([] { throw std::out_of_range("gone"); });
	EXPECT_TRUE(failed.failed);
	EXPECT_EQ(std::string(failed.message.data()), "gone");
}

TEST(LuaEngine, InstructionLimitSurvivesAStateReplacement)
{
	auto engine = Lua::LuaEngine();
	engine.SetInstructionLimit(5000);
	ASSERT_TRUE(engine.ReplaceScript("return 1", "replaced").ok);

	const auto result = engine.RunScript("while true do end", "loop");
	EXPECT_FALSE(result.ok);
	EXPECT_NE(result.error.find("instruction"), std::string::npos);
}

// -- Library calls are bounded and paid for --

std::string GlobalString(const Lua::LuaEngine& engine, const char* name)
{
	auto* L = engine.GetState();
	lua_getglobal(L, name);
	size_t len       = 0;
	const char* text = lua_tolstring(L, -1, &len);
	std::string out  = text ? std::string(text, len) : std::string();
	lua_pop(L, 1);
	return out;
}

// Instructions a script is charged, with the budget lifted out of the
// way. Every run starts counting from zero.
int64_t ChargeFor(const std::string& setup, const std::string& call)
{
	auto engine = Lua::LuaEngine();
	engine.SetInstructionLimit(int64_t{1} << 40);
	engine.SetWallClockLimit(60000);

	auto result = engine.RunScript(setup, "setup");
	EXPECT_TRUE(result.ok) << result.error;

	result = engine.RunScript(call, "call");
	EXPECT_TRUE(result.ok) << call << ": " << result.error;
	return engine.InstructionsExecuted();
}

// Runs script, which must fail, and returns the error.
std::string ErrorOf(const std::string& script)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(script, "hostile");
	EXPECT_FALSE(result.ok) << script;
	return result.error;
}

// The names a script can reach. A function that is not on this list has
// no guard and no cost model; adding one means writing both.
TEST(LuaEngine, SandboxExposesExactlyTheListedFunctions)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "local names = {}\n"
	        "for k, v in pairs(_G) do\n"
	        "  if type(v) == 'table' and k ~= '_G' then\n"
	        "    for k2 in pairs(v) do names[#names + 1] = k .. '.' .. k2 end\n"
	        "  else\n"
	        "    names[#names + 1] = k\n"
	        "  end\n"
	        "end\n"
	        "table.sort(names)\n"
	        "reachable = table.concat(names, ' ')\n",
	        "enumerate");
	ASSERT_TRUE(result.ok) << result.error;

	EXPECT_EQ(GlobalString(engine, "reachable"),
	          "_G _VERSION assert "
	          "coroutine.close coroutine.create coroutine.isyieldable "
	          "coroutine.resume coroutine.running coroutine.status "
	          "coroutine.wrap coroutine.yield "
	          "error ipairs "
	          "math.abs math.acos math.asin math.atan math.ceil math.cos "
	          "math.deg math.exp math.floor math.fmod math.frexp math.huge "
	          "math.ldexp math.log math.max math.maxinteger math.min "
	          "math.mininteger math.modf math.pi math.rad math.random "
	          "math.randomseed math.sin math.sqrt math.tan math.tointeger "
	          "math.type math.ult "
	          "next pairs pcall print select "
	          "string.byte string.char string.find string.format "
	          "string.gmatch string.gsub string.len string.lower "
	          "string.match string.pack string.packsize string.rep "
	          "string.reverse string.sub string.unpack string.upper "
	          "table.concat table.create table.insert table.move table.pack "
	          "table.remove table.sort table.unpack "
	          "tonumber tostring type "
	          "utf8.char utf8.charpattern utf8.codepoint utf8.codes utf8.len "
	          "utf8.offset "
	          "warn xpcall");
}

// The guards must not change what the library functions do or say.
TEST(LuaEngine, GuardedLibraryFunctionsBehaveLikeTheStockOnes)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "assert(('x'):rep(3) == 'xxx' and ('abc'):upper() == 'ABC')\n"
	        "assert(string.rep('ab', 3, '-') == 'ab-ab-ab')\n"
	        "assert(string.rep('x', 0) == '' and string.rep('x', -5) == '')\n"
	        "assert(string.format('%5.2f|%s|%q|%d', 3.14159, 'a', 'b', 7) == ' 3.14|a|\"b\"|7')\n"
	        "assert(select('#', string.byte('hello', 1, -1)) == 5)\n"
	        "assert(table.concat({1, 2, 3}, ',') == '1,2,3')\n"
	        "local t = {5, 3, 9, 1}\n"
	        "table.sort(t)\n"
	        "assert(table.concat(t) == '1359')\n"
	        "table.sort(t, function(a, b) return a > b end)\n"
	        "assert(table.concat(t) == '9531')\n"
	        "table.sort(t, math.ult)\n"
	        "assert(table.concat(t) == '1359')\n"
	        "local words = {'pear', 'apple', 'fig'}\n"
	        "table.sort(words)\n"
	        "assert(table.concat(words, ' ') == 'apple fig pear')\n"
	        "assert(table.concat(table.move({1, 2, 3}, 1, 3, 2)) == '1123')\n"
	        "assert(select('#', table.unpack({1, 2, 3})) == 3)\n"
	        "table.insert(t, 1, 0) assert(table.remove(t, 1) == 0)\n"
	        "assert(utf8.len('h\\u{e9}llo') == 5 and utf8.char(233) == '\\u{e9}')\n"
	        "assert(tonumber('0x10') == 16 and tonumber('z', 36) == 35)\n"
	        "assert(tostring(1.5) == '1.5' and '10' + 5 == 15)\n"
	        "assert(math.max(1, 9, 3) == 9 and math.type(1) == 'integer')\n"
	        "local r = math.random(1, 10) assert(r >= 1 and r <= 10)\n"
	        "assert(select(2, pcall(error, 'boom', 0)) == 'boom')\n"
	        "assert(select(2, xpcall(error, function(m) return m .. '!' end, 'e')) == 'e!')\n"
	        "assert(select('#', pcall(function() return 1, 2, 3 end)) == 4)\n"
	        "local co = coroutine.wrap(function(a) local b = coroutine.yield(a + 1) return b * 2 end)\n"
	        "assert(co(1) == 2 and co(5) == 10)\n"
	        "local th = coroutine.create(function() coroutine.yield(1) end)\n"
	        "assert(coroutine.resume(th) and coroutine.status(th) == 'suspended')\n"
	        "assert(coroutine.close(th) and coroutine.status(th) == 'dead')\n"
	        "local n = 0 for _, c in utf8.codes('ab') do n = n + c end assert(n == 195)\n"
	        "for i, v in ipairs({4, 5}) do n = n + v end assert(n == 204)\n"
	        "assert(next({}) == nil and type(print) == 'function')\n"
	        "assert(string.pack('<i4', 7) == '\\7\\0\\0\\0' and string.unpack('<i4', '\\7\\0\\0\\0') == 7)\n",
	        "stock-behaviour");
	EXPECT_TRUE(result.ok) << result.error;
}

// Errors still name the function and the line of the script, as if no
// guard stood in between.
TEST(LuaEngine, GuardedFunctionsKeepTheirErrorMessages)
{
	EXPECT_EQ(ErrorOf("local x = 1\nstring.rep()"),
	          "[string \"hostile\"]:2: bad argument #1 to 'rep' (string "
	          "expected, got no value)");
	EXPECT_EQ(ErrorOf("return ('x'):rep({})"),
	          "[string \"hostile\"]:1: bad argument #1 to 'rep' (number "
	          "expected, got table)");
	EXPECT_EQ(ErrorOf("table.concat({{}})"),
	          "[string \"hostile\"]:1: invalid value (table) at index 1 in "
	          "table for 'concat'");
	EXPECT_EQ(ErrorOf("math.floor('x')"),
	          "[string \"hostile\"]:1: bad argument #1 to 'floor' (number "
	          "expected, got string)");
	EXPECT_EQ(ErrorOf("error('mine')"), "[string \"hostile\"]:1: mine");
	EXPECT_EQ(ErrorOf("error('plain', 0)"), "plain");
	EXPECT_EQ(ErrorOf("\n\nassert(false, 'said so')"),
	          "[string \"hostile\"]:3: said so");
	EXPECT_EQ(ErrorOf("assert(nil)"), "[string \"hostile\"]:1: assertion failed!");
	EXPECT_EQ(ErrorOf("coroutine.wrap(function() error('inner', 0) end)()"),
	          "[string \"hostile\"]:1: inner");
	EXPECT_EQ(ErrorOf("for w in string.gmatch('a', '%') do end"),
	          "[string \"hostile\"]:1: malformed pattern (ends with '%')");
}

TEST(LuaEngine, SortRefusesTablesAboveTheElementCap)
{
	const auto setup =
	        "local chunk = table.pack(string.byte(string.rep('x', 16384), 1, -1))\n"
	        "big = {}\n"
	        "for i = 0, 3 do table.move(chunk, 1, 16384, i * 16384 + 1, big) end\n";

	auto engine = Lua::LuaEngine();
	auto result = engine.RunScript(std::string(setup) +
	                                       "table.sort(big)\n"
	                                       "assert(#big == 65536)\n",
	                               "sort-at-cap");
	EXPECT_TRUE(result.ok) << result.error;

	const auto error = ErrorOf(std::string(setup) +
	                           "big[65537] = 1\n"
	                           "table.sort(big)\n");
	EXPECT_NE(error.find("table.sort: too many elements (65537, limit 65536)"),
	          std::string::npos)
	        << error;

	// A comparison function does not lift the cap.
	const auto with_function = ErrorOf(std::string(setup) +
	                                   "big[65537] = 1\n"
	                                   "table.sort(big, math.ult)\n");
	EXPECT_NE(with_function.find("too many elements"), std::string::npos)
	        << with_function;
}

TEST(LuaEngine, SortIsChargedForItsComparisons)
{
	const auto setup = "t = table.pack(string.byte(string.rep('x', 4096), 1, -1))\n";

	// 4096 elements: 4096 * 13 / 16 units.
	const auto charge = ChargeFor(setup, "table.sort(t)");
	EXPECT_GE(charge, 4096 * 13 / Lua::Sandbox::ComparesPerUnit);
	EXPECT_LT(charge, 4096 * 13 / Lua::Sandbox::ComparesPerUnit + 64);

	EXPECT_LT(ChargeFor("t = {3, 1, 2}", "table.sort(t)"), 32);
}

// math.ult is C code: comparing through it runs no VM instruction, so
// only what the guards charge can stop a loop of such sorts.
TEST(LuaEngine, SortWithALibraryComparatorCannotDodgeTheBudget)
{
	ExpectStoppedByInstructionLimit(
	        "local t = table.pack(string.byte(string.rep('x', 2048), 1, -1))\n"
	        "for i = 1, 200 do table.sort(t, math.ult) end\n"
	        "survived = true\n",
	        {"survived"});
}

TEST(LuaEngine, SortRefusesLongStringsWithoutAComparisonFunction)
{
	const auto error = ErrorOf(
	        "local t = {}\n"
	        "for i = 1, 5 do t[i] = string.rep('a', 1024 * 1024) .. i end\n"
	        "table.sort(t)\n");
	EXPECT_NE(error.find("strings too long to sort"), std::string::npos) << error;

	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "local t = {}\n"
	        "for i = 1, 3 do t[i] = string.rep('a', 1024 * 1024) .. (4 - i) end\n"
	        "table.sort(t)\n"
	        "assert(string.sub(t[1], -1) == '1')\n",
	        "sort-long-strings");
	EXPECT_TRUE(result.ok) << result.error;
}

// string.rep copies in a loop of n rounds even when there is nothing to
// copy. Unbounded, this call would not return for years.
TEST(LuaEngine, RepOfAnEmptyStringIsBoundedByItsCount)
{
	const auto error = ErrorOf("return string.rep('', math.maxinteger)");
	EXPECT_NE(error.find("string.rep: result too long"), std::string::npos)
	        << error;

	EXPECT_NE(ErrorOf("return string.rep('', 2 * 1024 * 1024 + 1)").find("too long"),
	          std::string::npos);
	EXPECT_NE(ErrorOf("return string.rep('', math.maxinteger, '')").find("too long"),
	          std::string::npos);

	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "assert(string.rep('', 2 * 1024 * 1024) == '')\n"
	        "assert(string.rep('', math.mininteger) == '')\n",
	        "rep-empty");
	EXPECT_TRUE(result.ok) << result.error;
}

TEST(LuaEngine, RepIsCappedAtTheLargestString)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "assert(#string.rep('x', 2 * 1024 * 1024) == 2 * 1024 * 1024)\n"
	        "assert(#string.rep('ab', 1024 * 1024) == 2 * 1024 * 1024)\n"
	        "assert(#string.rep('a', 1024 * 1024, 'b') == 2 * 1024 * 1024 - 1)\n",
	        "rep-at-cap");
	EXPECT_TRUE(result.ok) << result.error;

	for (const char* call :
	     {"string.rep('x', 2 * 1024 * 1024 + 1)",
	      "string.rep('ab', 1024 * 1024 + 1)",
	      "string.rep('a', 1024 * 1024 + 1, 'b')",
	      "string.rep('x', math.maxinteger)",
	      "string.rep(string.rep('x', 65536), math.maxinteger // 65536 + 1)",
	      "string.rep('x', 1 << 62, 'yy')"}) {
		const auto error = ErrorOf(std::string("return ") + call);
		EXPECT_NE(error.find("string.rep: result too long"), std::string::npos)
		        << call << ": " << error;
	}
}

// No string and no table part can be larger than one block, whatever
// builds it.
TEST(LuaEngine, NoSingleBlockAboveTheBlockCap)
{
	for (const char* script :
	     {"local s = string.rep('x', 2 * 1024 * 1024) return s .. s",
	      "local s = string.rep('x', 2 * 1024 * 1024) return string.format('%s%s', s, s)",
	      "local s = string.rep('x', 2 * 1024 * 1024) return (string.gsub(s, 'x', 'yy'))",
	      "local s = string.rep('x', 1024 * 1024) return table.concat({s, s, s})",
	      "return table.create(1 << 30)",
	      "return string.pack('c2147483647', '')",
	      "local t = {} for i = 1, 400000 do t[i] = i end"}) {
		auto engine = Lua::LuaEngine();
		engine.SetInstructionLimit(int64_t{1} << 40);
		const auto result = engine.RunScript(script, "block-cap");
		EXPECT_FALSE(result.ok) << script;
		EXPECT_NE(result.error.find("not enough memory"), std::string::npos)
		        << script << ": " << result.error;

		// The state is intact and the memory is back.
		EXPECT_TRUE(engine.RunScript("assert(#string.rep('x', 1000) == 1000)",
		                             "after")
		                    .ok);
	}
}

TEST(LuaEngine, MoveRefusesRangesAboveTheCap)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "local t = table.move({}, 1, 262144, 1)\n"
	        "assert(next(t) == nil)\n",
	        "move-at-cap");
	EXPECT_TRUE(result.ok) << result.error;

	for (const char* call : {"table.move({}, 1, 262145, 1)",
	                         "table.move({}, 1, math.maxinteger, 1)",
	                         "table.move({}, math.mininteger, math.maxinteger, 1)",
	                         "table.move({}, -5, 1 << 40, 1)"}) {
		const auto error = ErrorOf(call);
		EXPECT_NE(error.find("table.move: too many elements"),
		          std::string::npos)
		        << call << ": " << error;
	}
}

TEST(LuaEngine, FormatRefusesTooManyItems)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "local args = table.pack(string.byte(string.rep('x', 1024), 1, -1))\n"
	        "assert(#string.format(string.rep('%d', 1024), table.unpack(args)) == 3072)\n",
	        "format-at-cap");
	EXPECT_TRUE(result.ok) << result.error;

	const auto error = ErrorOf(
	        "local args = table.pack(string.byte(string.rep('x', 1025), 1, -1))\n"
	        "return string.format(string.rep('%99.99f', 1025), table.unpack(args))\n");
	EXPECT_NE(error.find("string.format: too many arguments (1025, limit 1024)"),
	          std::string::npos)
	        << error;
}

// Any string argument may be read to its end, a long numeral by the
// conversion to a number for one. The strings of one call are capped
// together.
TEST(LuaEngine, StringArgumentsOfOneCallAreCappedTogether)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "local n = string.rep('9', 2 * 1024 * 1024)\n"
	        "assert(select(4, n, n, n, n) == n)\n",
	        "arguments-at-cap");
	EXPECT_TRUE(result.ok) << result.error;

	for (const char* call : {"math.max(n, n, n, n, n)",
	                         "string.format('%s%s%s%s%s', n, n, n, n, n)",
	                         "select('#', n, n, n, n, n)",
	                         "print(n, n, n, n, n)"}) {
		const auto error = ErrorOf(
		        std::string("local n = string.rep('9', 2 * 1024 * 1024)\n") +
		        call);
		EXPECT_NE(error.find("arguments too long"), std::string::npos)
		        << call << ": " << error;
	}
}

// What a call costs grows with what it works on, at the documented rate.
TEST(LuaEngine, LibraryCallsAreChargedByTheWorkTheyDo)
{
	using namespace Lua::Sandbox;
	constexpr int64_t Megabyte = 1024 * 1024;
	constexpr int64_t Slack    = 64;

	const auto setup =
	        "s = string.rep('x', 1024 * 1024)\n"
	        "d = string.rep('7', 1024 * 1024)\n"
	        "t = table.pack(string.byte(s, 1, 65536))\n";

	const struct {
		const char* call;
		int64_t units;
	} cases[] = {
	        {                         "return string.upper(s)",Megabyte / BytesPerUnit                                                                   },
	        {                         "return string.lower(s)", Megabyte / BytesPerUnit},
	        {                       "return string.reverse(s)", Megabyte / BytesPerUnit},
	        {                        "return string.sub(s, 2)", Megabyte / BytesPerUnit},
	        {                             "return utf8.len(s)", Megabyte / BytesPerUnit},
	        {                      "return utf8.offset(s, -1)", Megabyte / BytesPerUnit},
	        {                             "return tonumber(d)", Megabyte / BytesPerUnit},
	        {                          "return tonumber(d, 8)", Megabyte / BytesPerUnit},
	        {                           "return math.floor(d)", Megabyte / BytesPerUnit},
	        {                  "return string.format('%s', s)", Megabyte / BytesPerUnit},
	        {            "return string.rep('x', 1024 * 1024)", Megabyte / BytesPerUnit},
	        {             "return string.rep('', 1024 * 1024)", Megabyte / BytesPerUnit},
	        {            "return string.find(s, 'y', 1, true)", Megabyte / BytesPerUnit},
	        {   "return select('#', string.byte(s, 1, 65536))",
		 Megabyte / BytesPerUnit + 65536 / ElementsPerUnit                         },
	        {"return select('#', utf8.codepoint(s, 1, 65536))",
		 Megabyte / BytesPerUnit + 65536 / ElementsPerUnit                         },
	        {            "return select('#', table.unpack(t))", 65536 / ElementsPerUnit},
	        {                        "return #table.concat(t)", 65536 / ElementsPerUnit},
	        {          "return table.move(t, 1, 65536, 1, {})", 65536 / ElementsPerUnit},
	        {             "return table.move({}, 1, 65536, 1)", 65536 / ElementsPerUnit},
	        {                          "table.insert(t, 1, 0)", 65536 / ElementsPerUnit},
	        {                             "table.remove(t, 1)", 65536 / ElementsPerUnit},
	        {                     "return table.create(65536)", 65536 / ElementsPerUnit},
	};
	for (const auto& test : cases) {
		const auto charge = ChargeFor(setup, test.call);
		EXPECT_GE(charge, test.units) << test.call;
		EXPECT_LT(charge, 2 * test.units + Slack) << test.call;
	}

	// The same calls on small values cost next to nothing.
	for (const char* call : {"return string.upper('abc')",
	                         "return tonumber('12')",
	                         "return table.concat({1, 2, 3})",
	                         "return string.format('%d %s', 1, 'x')",
	                         "return string.find('hello world', 'wor')",
	                         "return string.gsub('a b c', '%s', '_')",
	                         "return table.unpack({1, 2, 3})",
	                         "local t = {} table.insert(t, 1)",
	                         "return select('#', string.byte('abc', 1, -1))"}) {
		EXPECT_LT(ChargeFor("", call), Slack) << call;
	}
}

// Hostile loops over library calls that never run a slow VM instruction
// of their own. The budget ends each after the rounds it pays for.
TEST(LuaEngine, LoopsOverBigLibraryCallsEndOnTheInstructionLimit)
{
	constexpr int64_t Limit = 50000;

	const struct {
		const char* body;
		int64_t units;
	} cases[] = {
	        {                               "utf8.len(s)",        1024},
	        {                           "string.upper(s)",        1024},
	        {              "string.rep('x', 1024 * 1024)",        1024},
	        {               "string.rep('', 1024 * 1024)",        1024},
	        {                               "tonumber(d)",        1024},
	        {              "string.find(s, 'y', 1, true)",        1024},
	        {                      "string.find(s, '%d')",        3072},
	        {                  "string.byte(s, 1, 16384)",  1024 + 256},
	        {              "table.move({}, 1, 262144, 1)",        4096},
	        {"table.sort(table.move(t, 1, 16384, 1, {}))", 256 + 15360},
	        {                           "table.concat(t)",         256},
	};
	for (const auto& test : cases) {
		auto engine = Lua::LuaEngine();
		engine.SetInstructionLimit(Limit);
		engine.SetWallClockLimit(60000);
		const auto result = engine.RunScript(
		        std::string("local s = string.rep('x', 1024 * 1024)\n"
			            "local d = string.rep('7', 1024 * 1024)\n"
			            "local t = table.pack(string.byte(s, 1, 16384))\n"
			            "for i = 1, 100000 do rounds = i ") +
		                test.body + " end\n",
		        "library-loop");
		EXPECT_FALSE(result.ok) << test.body;
		EXPECT_EQ(result.error, InstructionLimitError) << test.body;

		auto* L = engine.GetState();
		lua_getglobal(L, "rounds");
		EXPECT_LE(lua_tointeger(L, -1), Limit / test.units + 1) << test.body;
		lua_pop(L, 1);
	}
}

// One VM instruction can be slow too: converting a string of digits for
// arithmetic, concatenating, comparing. The hook comes round often enough
// and each of these is bounded by the block cap.
TEST(LuaEngine, LoopsOverSlowInstructionsEndOnALimit)
{
	for (const char* body : {"x = d + 0",
	                         "x = d * 1.5",
	                         "x = s .. s2",
	                         "x = s < s2",
	                         "x = s == s2",
	                         "x = #(d .. i)"}) {
		auto engine = Lua::LuaEngine();
		engine.SetWallClockLimit(100);
		const auto begin  = std::chrono::steady_clock::now();
		const auto result = engine.RunScript(
		        std::string("local s = string.rep('x', 1024 * 1024 - 1)\n"
			            "local s2 = s .. 'y'\n"
			            "s = s .. 'x'\n"
			            "local d = string.rep('7', 2 * 1024 * 1024)\n"
			            "local x\n"
			            "for i = 1, 10000000 do ") +
		                body + " end\n",
		        "slow-instructions");
		const auto elapsed = std::chrono::steady_clock::now() - begin;
		EXPECT_FALSE(result.ok) << body;
		EXPECT_NE(engine.LimitError(), nullptr)
		        << body << ": " << result.error;
		// Generous: the point is that it ends in the order of the
		// limit, not seconds later, also under a sanitizer.
		EXPECT_LT(elapsed, std::chrono::seconds(5)) << body;
	}
}

TEST(LuaEngine, HookRunsOftenEnoughForSlowInstructions)
{
	// The budget is exact to within one hook interval.
	auto engine = Lua::LuaEngine();
	engine.SetInstructionLimit(10000);
	const auto result = engine.RunScript("n = 0 while true do n = n + 1 end",
	                                     "count");
	EXPECT_FALSE(result.ok);
	EXPECT_GE(engine.InstructionsExecuted(), 10000);
	EXPECT_LE(engine.InstructionsExecuted(), 10000 + Lua::LuaEngine::HookInterval);
}

// -- A tripped limit stops every thread --

// Coroutines created before the limit trips each have their own hook
// countdown. Resuming them afterwards must not run any of their code.
TEST(LuaEngine, NoCoroutineRunsAfterTheLimitTripped)
{
	auto engine = Lua::LuaEngine();
	engine.SetInstructionLimit(20000);

	const auto result = engine.RunScript(
	        "ran_after = 0\n"
	        "tripped = false\n"
	        "local threads = {}\n"
	        "for i = 1, 60 do\n"
	        "  threads[i] = coroutine.create(function()\n"
	        "    coroutine.yield()\n"
	        "    if tripped then ran_after = ran_after + 1 end\n"
	        "    for j = 1, 900 do end\n"
	        "  end)\n"
	        "  coroutine.resume(threads[i])\n"
	        "end\n"
	        "local wrapped = coroutine.wrap(function()\n"
	        "  coroutine.yield()\n"
	        "  ran_after = ran_after + 1\n"
	        "end)\n"
	        "wrapped()\n"
	        "pcall(function() tripped = true while true do end end)\n"
	        "for i = 1, 60 do pcall(coroutine.resume, threads[i]) end\n"
	        "pcall(wrapped)\n"
	        "survived = true\n",
	        "threads");
	EXPECT_FALSE(result.ok);
	EXPECT_EQ(result.error, InstructionLimitError);
	EXPECT_TRUE(GlobalIsNil(engine, "survived"));

	auto* L = engine.GetState();
	lua_getglobal(L, "ran_after");
	EXPECT_EQ(lua_tointeger(L, -1), 0);
	lua_pop(L, 1);

	// Nothing ran past the budget by more than one hook interval and
	// the calls that noticed the trip.
	EXPECT_LE(engine.InstructionsExecuted(), 20000 + 200);
}

// The same from inside: a coroutine trips the limit, and neither its
// resumer nor a sibling gets to run on.
TEST(LuaEngine, LimitTrippedInACoroutineStopsItsResumerAndSiblings)
{
	ExpectStoppedByInstructionLimit(
	        "local sibling = coroutine.wrap(function()\n"
	        "  coroutine.yield()\n"
	        "  sibling_ran = true\n"
	        "end)\n"
	        "sibling()\n"
	        "local runaway = coroutine.create(function() while true do end end)\n"
	        "pcall(coroutine.resume, runaway)\n"
	        "pcall(sibling)\n"
	        "pcall(function() resumer_ran = true end)\n"
	        "survived = true\n",
	        {"sibling_ran", "survived"});
}

// No library function does anything for a script once a limit tripped:
// its guard raises first. Covers the functions a script could use to keep
// the thread busy from a __close handler or a message handler.
TEST(LuaEngine, NoLibraryCallRunsAfterTheLimitTripped)
{
	ExpectStoppedByInstructionLimit(
	        "local s = string.rep('x', 100000)\n"
	        "local mt = {__close = function()\n"
	        "  closing = true\n"
	        "  string.rep('x', 1000000)\n"
	        "  after_rep = true\n"
	        "end}\n"
	        "do\n"
	        "  local x <close> = setmt({}, mt)\n"
	        "  while true do end\n"
	        "end\n"
	        "survived = true\n",
	        {"after_rep", "survived"});
}

// Creating a coroutine costs as much as one hook interval, so a script
// cannot get instructions for free by spreading them over threads that
// each stop short of their first hook.
TEST(LuaEngine, CoroutineCreationCostsOneHookInterval)
{
	const auto charge = ChargeFor("f = function() end",
	                              "return coroutine.create(f)");
	EXPECT_GE(charge, Lua::LuaEngine::HookInterval);
	EXPECT_LT(charge, Lua::LuaEngine::HookInterval + 32);

	// 10000 short coroutines fit the default budget with room to spare.
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "local sum = 0\n"
	        "for i = 1, 10000 do\n"
	        "  sum = sum + coroutine.wrap(function() return i end)()\n"
	        "end\n"
	        "assert(sum == 50005000)\n",
	        "many-coroutines");
	EXPECT_TRUE(result.ok) << result.error;
	EXPECT_LT(engine.InstructionsExecuted(),
	          Lua::LuaEngine::DefaultInstructionLimit);
}

// -- Pattern cost is measured, not estimated --

constexpr auto NoStepLimit = std::numeric_limits<int64_t>::max();

std::string Repeat(const std::string_view piece, const int count)
{
	std::string out;
	for (int i = 0; i < count; ++i) {
		out += piece;
	}
	return out;
}

// A text screen: rows of columns characters and a newline each.
std::string BlankScreen(const int columns, const int rows)
{
	return Repeat(std::string(static_cast<size_t>(columns), ' ') + "\n", rows);
}

// The step counts below were taken from the walk itself and stand for
// time: the matcher needs 0.25 to 4.3 ns a step (see lua_sandbox.h).

// The common idioms on 16 KB of ordinary text are far below the limit.
TEST(PatternCost, CommonIdiomsAreCheapOnSixteenKilobytes)
{
	const auto text = std::string(10, ' ') + Repeat("word ", 3300) +
	                  std::string(10, ' ');
	ASSERT_GT(text.size(), 16u * 1024);

	const auto trim = Lua::MeasureFind(text, "^%s*(.-)%s*$", 0, false, NoStepLimit);
	EXPECT_EQ(trim.steps, 92424);
	EXPECT_EQ(trim.match_start, 0u);
	EXPECT_EQ(trim.match_end, text.size());

	EXPECT_EQ(Lua::MeasureFind(text, "%s+$", 0, false, NoStepLimit).steps, 39740);
	EXPECT_EQ(Lua::MeasureGsub(text, "(%w+)=(%w+)", 1 << 30, NoStepLimit).steps,
	          181563);
	EXPECT_EQ(Lua::MeasureGsub(text, "%s+", 1 << 30, NoStepLimit).steps, 39625);

	auto engine = Lua::LuaEngine();
	auto* L     = engine.GetState();
	lua_pushlstring(L, text.data(), text.size());
	lua_setglobal(L, "text");
	const auto result = engine.RunScript(
	        "local trimmed = string.match(text, '^%s*(.-)%s*$')\n"
	        "assert(#trimmed == #text - 21)\n"
	        "assert(string.find(text, '%s+$') == #text - 10)\n"
	        "assert(select(2, string.gsub(text, '(%w+)=(%w+)', '%2=%1')) == 0)\n"
	        "assert(select(2, string.gsub(text, '%s+', ' ')) == 3301)\n",
	        "idioms");
	EXPECT_TRUE(result.ok) << result.error;
	// All four together cost less than 400 instructions' worth.
	EXPECT_LT(engine.InstructionsExecuted(), 800);
}

// The trim idioms are quadratic in the longest run of blanks that has
// something behind it. The worst 80x25 screen passes; so does a full
// 132x60 screen of text.
TEST(PatternCost, TrimIdiomsOnWholeScreens)
{
	auto corners                = BlankScreen(80, 25);
	corners.front()             = 'x';
	corners[corners.size() - 2] = 'x';
	const auto worst = Lua::MeasureFind(corners, "^%s*(.-)%s*$", 0, false, NoStepLimit);
	EXPECT_EQ(worst.steps, 4102659);
	EXPECT_LT(worst.steps, Lua::Sandbox::MaxPatternSteps);
	EXPECT_EQ(Lua::MeasureFind(corners, "%s+$", 0, false, NoStepLimit).steps,
	          4094558);
	EXPECT_EQ(Lua::MeasureGsub(corners, "%s+$", 1 << 30, NoStepLimit).steps,
	          4094560);

	std::string row = "C:\\GAMES\\INSTALL> dir /w";
	row.resize(132, ' ');
	const auto text = Repeat(row + "\n", 60);
	EXPECT_EQ(Lua::MeasureFind(text, "^%s*(.-)%s*$", 0, false, NoStepLimit).steps,
	          753675);
	EXPECT_EQ(Lua::MeasureFind(text, "%s+$", 0, false, NoStepLimit).steps, 723504);
	EXPECT_EQ(Lua::MeasureGsub(text, "[^\n]+", 1 << 30, NoStepLimit).steps, 16262);

	// A 132x60 screen that is blank but for its corners is refused:
	// 64 million steps, a quarter of a second in the matcher.
	auto wide             = BlankScreen(132, 60);
	wide.front()          = 'x';
	wide[wide.size() - 2] = 'x';
	const auto refused    = Lua::MeasureFind(
	        wide, "%s+$", 0, false, Lua::Sandbox::MaxPatternSteps);
	EXPECT_TRUE(refused.over_limit);
	EXPECT_EQ(refused.steps, Lua::Sandbox::MaxPatternSteps + 1);
}

// A set is gone through member by member for every character tested.
// With 1000 bytes of set, one find over 8000 bytes took 48 seconds.
TEST(PatternCost, LongSetsAreCountedMemberByMember)
{
	std::string pattern = "[^";
	for (int i = 1; i <= 500; ++i) {
		pattern += '%';
		pattern += static_cast<char>(33 + (i % 14));
	}
	pattern += "]*X";
	const std::string subject(8000, 'z');

	const auto limited = Lua::MeasureFind(
	        subject, pattern, 0, false, Lua::Sandbox::MaxPatternSteps);
	EXPECT_TRUE(limited.over_limit);

	// 500 members for each of 32 million character tests.
	const std::string shorter(200, 'z');
	const auto work = Lua::MeasureFind(shorter, pattern, 0, false, NoStepLimit);
	EXPECT_GT(work.steps, 500 * 200 * 200 / 2);
	EXPECT_EQ(work.match_start, Lua::PatternWork::NoMatch);

	auto engine = Lua::LuaEngine();
	auto* L     = engine.GetState();
	lua_pushlstring(L, pattern.data(), pattern.size());
	lua_setglobal(L, "pattern");
	const auto result = engine.RunScript("return string.find(string.rep('z', 8000), pattern)",
	                                     "long-set");
	EXPECT_FALSE(result.ok);
	EXPECT_NE(result.error.find("pattern too complex for this subject"),
	          std::string::npos)
	        << result.error;

	// The same set on a line of text is fine.
	EXPECT_TRUE(engine.RunScript("assert(string.find(string.rep('z', 60) .. 'X', pattern) == 1)",
	                             "long-set-short-subject")
	                    .ok);
}

// A back-reference compares the capture again at every position tried.
TEST(PatternCost, BackReferencesAreCounted)
{
	const std::string subject(8000, 'a');
	const auto limited = Lua::MeasureFind(
	        subject, "(a*)%1%1%1b", 0, false, Lua::Sandbox::MaxPatternSteps);
	EXPECT_TRUE(limited.over_limit);

	// The compare itself is counted by its length.
	const std::string half(4000, 'a');
	const auto once = Lua::MeasureFind(
	        half + half, "^(" + half + ")%1$", 0, false, NoStepLimit);
	EXPECT_EQ(once.match_end, 8000u);
	EXPECT_GE(once.steps, 4000 + 4000 / 8);

	const auto error = ErrorOf(
	        "return string.find(string.rep('a', 8000), '(a*)%1%1%1b')");
	EXPECT_NE(error.find("too complex"), std::string::npos) << error;

	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "assert(string.match('say \"hi\" now', '([\"\\'])(.-)%1') == '\"')\n"
	        "assert(string.find('abcabc', '(abc)%1') == 1)\n",
	        "back-reference");
	EXPECT_TRUE(result.ok) << result.error;
}

TEST(PatternCost, HostilePatternsRunPastTheLimit)
{
	const struct {
		std::string subject;
		std::string pattern;
	} cases[] = {
	        {std::string(65536, 'a'), ".-b"},
	        {std::string(65536, 'a'), "a*b"},
	        {std::string(40, 'a'), Repeat("a?", 40) + "b"},
	        {std::string(60000, '('), "%b()x"},
	        {std::string(200, 'a'), "a-a-a-a-a-b"},
	        {std::string(300, 'a'), "^(.-)(.-)(.-)(.-)b"},
	        {Repeat("ab", 20000), "[ab]-[ab]-c"},
	};
	for (const auto& test : cases) {
		const auto work = Lua::MeasureFind(test.subject,
		                                   test.pattern,
		                                   0,
		                                   false,
		                                   Lua::Sandbox::MaxPatternSteps);
		EXPECT_TRUE(work.over_limit) << test.pattern;
		EXPECT_EQ(work.steps, Lua::Sandbox::MaxPatternSteps + 1)
		        << test.pattern;

		// The other two entry points stop at their limit as well.
		constexpr int64_t SmallLimit = 1 << 16;
		const auto gsub              = Lua::MeasureGsub(test.subject,
		                                                test.pattern,
		                                                1 << 30,
		                                                SmallLimit);
		EXPECT_TRUE(gsub.over_limit) << test.pattern;
		EXPECT_GT(gsub.steps, SmallLimit) << test.pattern;
		EXPECT_LT(gsub.steps, SmallLimit + 8) << test.pattern;

		// For gmatch a leading ^ is a character like any other.
		if (test.pattern.front() == '^') {
			continue;
		}
		Lua::GmatchCursor cursor = {};
		const auto gmatch        = Lua::MeasureGmatchStep(test.subject,
		                                                  test.pattern,
		                                                  cursor,
		                                                  SmallLimit);
		EXPECT_TRUE(gmatch.over_limit) << test.pattern;
	}
}

// A plain search compares the pattern at every candidate position.
TEST(PatternCost, PlainSearchIsCountedByWhatItCompares)
{
	const std::string subject(2 * 1024 * 1024, 'a');

	const auto miss = Lua::MeasureFind(subject, "b", 0, true, NoStepLimit);
	EXPECT_EQ(miss.steps, 131073);
	EXPECT_EQ(miss.match_start, Lua::PatternWork::NoMatch);

	// A needle that almost matches everywhere: 126 steps a position.
	const std::string shorter(64 * 1024, 'a');
	const auto worst = Lua::MeasureFind(
	        shorter, std::string(1000, 'a') + "b", 0, true, NoStepLimit);
	EXPECT_EQ(worst.steps, (64 * 1024 - 1000) * (1 + 1 + 999 / 8));

	const auto small = Lua::MeasureFind("hello world", "world", 0, true, NoStepLimit);
	EXPECT_EQ(small.match_start, 6u);
	EXPECT_EQ(small.match_end, 11u);
	EXPECT_LE(small.steps, 4);

	EXPECT_TRUE(Lua::PatternHasNoSpecials("hello world"));
	EXPECT_FALSE(Lua::PatternHasNoSpecials("hello.world"));
	EXPECT_FALSE(Lua::PatternHasNoSpecials("100%"));

	const auto error = ErrorOf(
	        "local s = string.rep('a', 2 * 1024 * 1024)\n"
	        "return string.find(s, string.rep('a', 1000) .. 'b', 1, true)\n");
	EXPECT_NE(error.find("too complex"), std::string::npos) << error;
}

// The walk has to agree with the matcher on every outcome, or its count
// belongs to some other match. Compared here against the stock library
// over patterns and subjects from a small alphabet, which makes matches,
// near matches and malformed patterns all common.
class StockLua {
public:
	StockLua() : state(luaL_newstate())
	{
		luaL_openlibs(state);
	}
	~StockLua()
	{
		lua_close(state);
	}
	StockLua(const StockLua&)            = delete;
	StockLua& operator=(const StockLua&) = delete;

	struct Found {
		bool error   = false;
		size_t start = Lua::PatternWork::NoMatch;
		size_t end   = Lua::PatternWork::NoMatch;
	};

	Found Find(const std::string& subject, const std::string& pattern,
	           const size_t init, const bool plain)
	{
		lua_settop(state, 0);
		lua_getglobal(state, "string");
		lua_getfield(state, -1, "find");
		lua_pushlstring(state, subject.data(), subject.size());
		lua_pushlstring(state, pattern.data(), pattern.size());
		lua_pushinteger(state, static_cast<lua_Integer>(init) + 1);
		lua_pushboolean(state, plain);

		Found found = {};
		if (lua_pcall(state, 4, 2, 0) != LUA_OK) {
			found.error = true;
		} else if (lua_isinteger(state, -2)) {
			found.start = static_cast<size_t>(lua_tointeger(state, -2)) - 1;
			found.end = static_cast<size_t>(lua_tointeger(state, -1));
		}
		lua_settop(state, 0);
		return found;
	}

	// Number of replacements, or -1 for an error.
	int64_t GsubCount(const std::string& subject, const std::string& pattern)
	{
		lua_settop(state, 0);
		lua_getglobal(state, "string");
		lua_getfield(state, -1, "gsub");
		lua_pushlstring(state, subject.data(), subject.size());
		lua_pushlstring(state, pattern.data(), pattern.size());
		lua_pushliteral(state, "");

		const int64_t count = lua_pcall(state, 3, 2, 0) == LUA_OK
		                            ? lua_tointeger(state, -1)
		                            : -1;
		lua_settop(state, 0);
		return count;
	}

	// What a gmatch loop yields: the first value of every round,
	// joined with '|', or "error".
	std::string GmatchValues(const std::string& subject, const std::string& pattern)
	{
		lua_settop(state, 0);
		const auto chunk =
		        "local s, p = ... local out = {} "
		        "for a in string.gmatch(s, p) do "
		        "out[#out + 1] = tostring(a) end "
		        "return table.concat(out, '|')";
		if (luaL_loadstring(state, chunk) != LUA_OK) {
			return "load failed";
		}
		lua_pushlstring(state, subject.data(), subject.size());
		lua_pushlstring(state, pattern.data(), pattern.size());
		std::string values = "error";
		if (lua_pcall(state, 2, 1, 0) == LUA_OK) {
			values = lua_tostring(state, -1);
		}
		lua_settop(state, 0);
		return values;
	}

private:
	lua_State* state = nullptr;
};

class PatternCorpus {
public:
	explicit PatternCorpus(const uint32_t seed) : state(seed) {}

	uint32_t Next(const uint32_t bound)
	{
		state = state * 1664525u + 1013904223u;
		return (state >> 8) % bound;
	}

	std::string Subject()
	{
		static constexpr std::string_view Alphabet = "aab (),1=\n";
		std::string out;
		const auto len = Next(14);
		for (uint32_t i = 0; i < len; ++i) {
			out += Alphabet[Next(static_cast<uint32_t>(Alphabet.size()))];
		}
		return out;
	}

	std::string Pattern()
	{
		static constexpr std::string_view Pieces[] = {
		        "a",    "b",    ".",      "%a",   "%s",     "%d",
		        "%w",   "%S",   "[ab]",   "[^a]", "[%s,]",  "[a-b1]",
		        "*",    "+",    "-",      "?",    "(",      ")",
		        "()",   "%1",   "%2",     "%b()", "%f[%a]", "%f[%s]",
		        "^",    "$",    "%",      "[",    "]",      "=",
		        " ",    "%(",   "%)",     "a*",   ".-",     "%s*",
		        "(a*)", "(.-)", "[^%s]+", "%b",   "%f",     "1",
		        ",",    "\n",   "[]]",    "[^]]", "[a-]",   "%z",
		};
		std::string out;
		const auto count = 1 + Next(6);
		for (uint32_t i = 0; i < count; ++i) {
			out += Pieces[Next(static_cast<uint32_t>(std::size(Pieces)))];
		}
		return out;
	}

private:
	uint32_t state = 0;
};

TEST(PatternCost, WalkAgreesWithTheMatcherOnFind)
{
	StockLua stock;
	PatternCorpus corpus(20260101);

	int matches   = 0;
	int malformed = 0;
	for (int round = 0; round < 40000; ++round) {
		const auto subject = corpus.Subject();
		const auto pattern = corpus.Pattern();
		const auto init = std::min<size_t>(corpus.Next(4), subject.size());

		const auto real  = stock.Find(subject, pattern, init, false);
		const bool plain = Lua::PatternHasNoSpecials(pattern);
		const auto work = Lua::MeasureFind(subject, pattern, init, plain, NoStepLimit);

		ASSERT_EQ(work.malformed || work.open_capture, real.error)
		        << "pattern '" << pattern << "' subject '" << subject
		        << "'";
		if (real.error) {
			++malformed;
			continue;
		}
		ASSERT_EQ(work.match_start, real.start)
		        << "pattern '" << pattern << "' subject '" << subject
		        << "' init " << init;
		ASSERT_EQ(work.match_end, real.end)
		        << "pattern '" << pattern << "' subject '" << subject
		        << "' init " << init;
		ASSERT_GE(work.steps, 0);
		matches += real.start != Lua::PatternWork::NoMatch ? 1 : 0;
	}
	// The corpus exercises all three outcomes.
	EXPECT_GT(matches, 4000);
	EXPECT_GT(malformed, 4000);
}

TEST(PatternCost, WalkAgreesWithTheMatcherOnPlainFind)
{
	StockLua stock;
	PatternCorpus corpus(77);

	for (int round = 0; round < 5000; ++round) {
		const auto subject = corpus.Subject() + corpus.Subject();
		auto pattern       = corpus.Subject().substr(0, corpus.Next(4));
		const auto init = std::min<size_t>(corpus.Next(6), subject.size());

		const auto real = stock.Find(subject, pattern, init, true);
		const auto work = Lua::MeasureFind(subject, pattern, init, true, NoStepLimit);
		ASSERT_FALSE(real.error);
		ASSERT_EQ(work.match_start, real.start)
		        << "pattern '" << pattern << "' subject '" << subject
		        << "'";
		ASSERT_EQ(work.match_end, real.end)
		        << "pattern '" << pattern << "' subject '" << subject
		        << "'";
	}
}

TEST(PatternCost, WalkAgreesWithTheMatcherOnGsubAndGmatch)
{
	StockLua stock;
	PatternCorpus corpus(4242);

	int replaced = 0;
	for (int round = 0; round < 20000; ++round) {
		const auto subject = corpus.Subject();
		const auto pattern = corpus.Pattern();

		const auto real = stock.GsubCount(subject, pattern);
		const auto work =
		        Lua::MeasureGsub(subject,
			                 pattern,
			                 static_cast<int64_t>(subject.size()) + 1,
			                 NoStepLimit);
		ASSERT_EQ(work.malformed, real < 0)
		        << "pattern '" << pattern << "' subject '" << subject
		        << "'";
		if (real >= 0) {
			ASSERT_EQ(work.matches, real)
			        << "pattern '" << pattern << "' subject '"
			        << subject << "'";
			replaced += real > 0 ? 1 : 0;
		}

		// gmatch: the same sequence of matches, step by step. A
		// pattern without captures yields the whole match.
		if (pattern.find('(') != std::string::npos) {
			continue;
		}
		const auto values = stock.GmatchValues(subject, pattern);
		if (values == "error") {
			continue;
		}
		std::string walked;
		Lua::GmatchCursor cursor = {};
		for (int step = 0; step < 64; ++step) {
			const auto found = Lua::MeasureGmatchStep(subject,
			                                          pattern,
			                                          cursor,
			                                          NoStepLimit);
			if (found.malformed ||
			    found.match_start == Lua::PatternWork::NoMatch) {
				break;
			}
			walked += (step > 0 ? "|" : "") +
			          subject.substr(found.match_start,
			                         found.match_end - found.match_start);
		}
		ASSERT_EQ(walked, values) << "pattern '" << pattern
		                          << "' subject '" << subject << "'";
	}
	EXPECT_GT(replaced, 2000);
}

// The guard must hand the matcher exactly the call it measured.
TEST(PatternCost, GuardedPatternFunctionsReturnWhatTheStockOnesReturn)
{
	StockLua stock;
	PatternCorpus corpus(99);
	auto engine = Lua::LuaEngine();
	engine.SetInstructionLimit(int64_t{1} << 40);
	engine.SetWallClockLimit(60000);
	auto* L = engine.GetState();

	for (int round = 0; round < 3000; ++round) {
		const auto subject = corpus.Subject();
		const auto pattern = corpus.Pattern();
		const auto init = std::min<size_t>(corpus.Next(4), subject.size());

		lua_pushlstring(L, subject.data(), subject.size());
		lua_setglobal(L, "s");
		lua_pushlstring(L, pattern.data(), pattern.size());
		lua_setglobal(L, "p");
		lua_pushinteger(L, static_cast<lua_Integer>(init) + 1);
		lua_setglobal(L, "init");

		const auto result = engine.RunScript(
		        "local ok, a, b = pcall(string.find, s, p, init)\n"
		        "found = ok and (a and (a - 1) .. '-' .. b or 'none') or 'error'\n"
		        "local ok2, _, n = pcall(string.gsub, s, p, '')\n"
		        "count = ok2 and n or -1\n",
		        "compare");
		ASSERT_TRUE(result.ok) << result.error;

		const auto real     = stock.Find(subject, pattern, init, false);
		const auto expected = real.error ? "error"
		                    : real.start == Lua::PatternWork::NoMatch
		                            ? "none"
		                            : std::to_string(real.start) + "-" +
		                                      std::to_string(real.end);
		ASSERT_EQ(GlobalString(engine, "found"), expected)
		        << "pattern '" << pattern << "' subject '" << subject
		        << "'";

		lua_getglobal(L, "count");
		const auto count = lua_tointeger(L, -1);
		lua_pop(L, 1);
		ASSERT_EQ(count, stock.GsubCount(subject, pattern))
		        << "pattern '" << pattern << "' subject '" << subject
		        << "'";
	}
}

// A refused pattern call is paid for too: counting to the limit was
// work, and pcall would let a script repeat it.
TEST(LuaEngine, RefusedPatternCallsAreCharged)
{
	constexpr auto UnitsPerRefusal = Lua::Sandbox::MaxPatternSteps /
	                                 Lua::Sandbox::PatternStepsPerUnit;

	auto engine = Lua::LuaEngine();
	engine.SetInstructionLimit(3 * UnitsPerRefusal);
	engine.SetWallClockLimit(60000);
	const auto result = engine.RunScript(
	        "local s = string.rep('a', 60000)\n"
	        "for i = 1, 100000 do refused = i pcall(string.find, s, 'a-b') end\n",
	        "refused-loop");
	EXPECT_FALSE(result.ok);
	EXPECT_EQ(result.error, InstructionLimitError);

	auto* L = engine.GetState();
	lua_getglobal(L, "refused");
	EXPECT_EQ(lua_tointeger(L, -1), 3);
	lua_pop(L, 1);
}

// -- Compile time --

// 160 nested functions with 199 locals each: the parser spends seconds
// on resolving names through all of them.
std::string SlowToCompile(const int nesting)
{
	std::string locals = "local ";
	for (int i = 0; i < 199; ++i) {
		locals += (i ? ",v" : "v") + std::to_string(i);
	}
	locals += "\n";

	std::string source;
	for (int depth = 0; depth < nesting; ++depth) {
		source += locals + "local function f" + std::to_string(depth) + "()\n";
	}
	// Every name is looked up through all enclosing functions.
	for (int i = 0; i < 400; ++i) {
		source += "x" + std::to_string(i) + " = undefined_" +
		          std::to_string(i) + "\n";
	}
	for (int depth = 0; depth < nesting; ++depth) {
		source += "end\n";
	}
	return source;
}

TEST(LuaEngine, CompileStopsAtItsDeadline)
{
	auto engine = Lua::LuaEngine();
	ASSERT_TRUE(engine.ReplaceScript("kept = 1", "kept").ok);

	// Big enough to take many times the limit when left alone.
	std::string source;
	for (int copy = 0; copy < 40; ++copy) {
		source += "do\n" + SlowToCompile(150) + "end\n";
	}

	const auto begin   = std::chrono::steady_clock::now();
	const auto result  = engine.ReplaceScript(source, "slow");
	const auto elapsed = std::chrono::steady_clock::now() - begin;

	EXPECT_FALSE(result.ok);
	EXPECT_NE(result.error.find("too long to compile"), std::string::npos)
	        << result.error;
	EXPECT_GE(elapsed,
	          std::chrono::milliseconds(Lua::LuaEngine::CompileTimeLimitMs));
	EXPECT_LT(elapsed,
	          std::chrono::milliseconds(8 * Lua::LuaEngine::CompileTimeLimitMs));

	// The loaded script is untouched and the engine works.
	EXPECT_TRUE(engine.HasLoadedScript());
	EXPECT_TRUE(engine.ReloadScript().ok);
	EXPECT_TRUE(engine.RunScript("return 1", "after").ok);
	EXPECT_LT(engine.MemoryUsage(), 1024u * 1024);
}

TEST(LuaEngine, CompileDeadlineAppliesToEveryWayIn)
{
	std::string source;
	for (int copy = 0; copy < 40; ++copy) {
		source += "do\n" + SlowToCompile(150) + "end\n";
	}

	auto engine = Lua::LuaEngine();
	auto result = engine.LoadScript(source, "slow-load");
	EXPECT_FALSE(result.ok);
	EXPECT_NE(result.error.find("too long to compile"), std::string::npos)
	        << result.error;

	result = engine.RunScript(source, "slow-run");
	EXPECT_FALSE(result.ok);
	EXPECT_NE(result.error.find("too long to compile"), std::string::npos)
	        << result.error;

	EXPECT_TRUE(engine.LoadScript("return 2", "fine").ok);
}

TEST(LuaEngine, OrdinaryScriptsCompileWellInsideTheDeadline)
{
	// 256 KB of plain statements, the largest body the API accepts.
	std::string source;
	while (source.size() < 256 * 1024) {
		source += "function step" + std::to_string(source.size()) +
		          "(a, b) return a + b * 2 end\n";
	}
	auto engine       = Lua::LuaEngine();
	const auto result = engine.LoadScript(source, "large");
	EXPECT_TRUE(result.ok) << result.error;
}

// The chunk reaches the parser in pieces. Sizes around the piece size
// must come through whole.
TEST(LuaEngine, ChunksOfEverySizeAroundThePieceSizeCompile)
{
	auto engine = Lua::LuaEngine();
	for (const size_t size :
	     {1u, 255u, 256u, 257u, 511u, 512u, 513u, 4096u, 70000u}) {
		const std::string tail = " result = 7";
		std::string source     = "--";
		source.resize(size > tail.size() + 3 ? size - tail.size() - 1 : 2,
		              '-');
		source += "\n" + tail;

		const auto result = engine.RunScript(source, "sized");
		ASSERT_TRUE(result.ok) << size << ": " << result.error;
		lua_getglobal(engine.GetState(), "result");
		EXPECT_EQ(lua_tointeger(engine.GetState(), -1), 7) << size;
		lua_pop(engine.GetState(), 1);
		ASSERT_TRUE(engine.RunScript("result = nil", "clear").ok);
	}
}

TEST(LuaEngine, LeadingByteOrderMarkIsSkipped)
{
	auto engine = Lua::LuaEngine();

	auto result = engine.RunScript("\xEF\xBB\xBFmarked = 1", "bom");
	EXPECT_TRUE(result.ok) << result.error;
	EXPECT_FALSE(GlobalIsNil(engine, "marked"));

	result = engine.ReplaceScript("\xEF\xBB\xBF-- comment\nreturn 1",
	                              "bom-replace");
	EXPECT_TRUE(result.ok) << result.error;
	result = engine.LoadScript("\xEF\xBB\xBF", "bom-only");
	EXPECT_TRUE(result.ok) << result.error;

	// Line numbers are not shifted by it.
	result = engine.RunScript("\xEF\xBB\xBF\nerror('here')", "bom-line");
	EXPECT_EQ(result.error, "[string \"bom-line\"]:2: here");

	// Only at the very start, and only the whole mark.
	EXPECT_FALSE(engine.RunScript("x = 1 \xEF\xBB\xBF", "bom-inside").ok);
	EXPECT_FALSE(engine.RunScript("\xEF\xBBx = 1", "bom-partial").ok);
	// Not a way to get bytecode past the text-only check.
	EXPECT_FALSE(engine.RunScript("\xEF\xBB\xBF\x1bLua", "bom-bytecode").ok);
}

// -- String hash seed --

std::string KeyOrder(Lua::LuaEngine& engine)
{
	const auto result = engine.RunScript(
	        "local t = {}\n"
	        "for i = 1, 40 do t['key' .. i] = i end\n"
	        "local order = {}\n"
	        "for k in pairs(t) do order[#order + 1] = k end\n"
	        "order_of_keys = table.concat(order, ' ')\n",
	        "key-order");
	EXPECT_TRUE(result.ok) << result.error;
	return GlobalString(engine, "order_of_keys");
}

// With a fixed seed a script could be written against known collisions.
TEST(LuaEngine, StringHashSeedDiffersBetweenStates)
{
	std::vector<std::string> orders;
	for (int i = 0; i < 6; ++i) {
		auto engine = Lua::LuaEngine();
		orders.push_back(KeyOrder(engine));
	}
	int distinct = 0;
	for (const auto& order : orders) {
		distinct += order != orders.front() ? 1 : 0;
	}
	// Six states with the same order of 40 keys would be the old
	// fixed seed.
	EXPECT_GT(distinct, 0);
}

// A load that asks for a repeatable run gets a repeatable key order.
TEST(LuaEngine, StringHashSeedFollowsTheRequestedSeed)
{
	const auto order_for = [](const uint32_t seed) {
		auto engine = Lua::LuaEngine();
		EXPECT_TRUE(engine.ReplaceScript("return 1", "seeded", seed).ok);
		return KeyOrder(engine);
	};
	EXPECT_EQ(order_for(1234), order_for(1234));
	EXPECT_NE(order_for(1234), order_for(4321));

	// Reloading for the next run keeps it.
	auto engine = Lua::LuaEngine();
	ASSERT_TRUE(engine.ReplaceScript("return 1", "seeded", 1234).ok);
	const auto first = KeyOrder(engine);
	ASSERT_TRUE(engine.ReloadScript().ok);
	EXPECT_EQ(KeyOrder(engine), first);
}

} // namespace
