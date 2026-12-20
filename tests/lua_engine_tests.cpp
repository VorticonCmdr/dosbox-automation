// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "lua/lua_engine.h"
#include "lua/lua_guard.h"

#include <new>
#include <stdexcept>
#include <string>
#include <vector>

#include <gtest/gtest.h>

extern "C" {
#include <lua.h>
}

namespace {

TEST(LuaEngine, ConstructsAndDestroys)
{
	auto engine = Lua::LuaEngine();
}

TEST(LuaEngine, MemoryCapEnforced)
{
	auto engine = Lua::LuaEngine();

	// A script that tries to allocate more than the 16 MB cap.
	const auto result = engine.RunScript("local s = string.rep('x', 32 * 1024 * 1024)",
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

// -- Pattern function length guard --

TEST(LuaEngine, PatternFindAllowsShortStrings)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "local pos = string.find('hello world', 'world')\n"
	        "assert(pos == 7)\n",
	        "find-short");
	EXPECT_TRUE(result.ok) << result.error;
}

TEST(LuaEngine, PatternFindRejectsOversizedSubject)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "local s = string.rep('a', 65 * 1024)\n"
	        "string.find(s, 'b')\n",
	        "find-oversize");
	EXPECT_FALSE(result.ok);
	EXPECT_NE(result.error.find("too long"), std::string::npos);
}

TEST(LuaEngine, PatternMatchRejectsOversizedSubject)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "local s = string.rep('a', 65 * 1024)\n"
	        "string.match(s, 'b')\n",
	        "match-oversize");
	EXPECT_FALSE(result.ok);
	EXPECT_NE(result.error.find("too long"), std::string::npos);
}

TEST(LuaEngine, PatternGsubRejectsOversizedSubject)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "local s = string.rep('a', 65 * 1024)\n"
	        "string.gsub(s, 'a', 'b')\n",
	        "gsub-oversize");
	EXPECT_FALSE(result.ok);
	EXPECT_NE(result.error.find("too long"), std::string::npos);
}

TEST(LuaEngine, PatternFindAllowsAtLimit)
{
	auto engine       = Lua::LuaEngine();
	const auto result = engine.RunScript(
	        "local s = string.rep('a', 64 * 1024)\n"
	        "string.find(s, 'b')\n",
	        "find-at-limit");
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
	        "for _ in string.gmatch(string.rep('a', 60000), '^a-b') do end\n",
	        "gmatch-caret");
	EXPECT_FALSE(result.ok);
	EXPECT_NE(result.error.find("too complex"), std::string::npos)
	        << result.error;
}

TEST(LuaEngine, PatternGsubRescansLikeAnUnanchoredSearch)
{
	auto engine = Lua::LuaEngine();
	const auto result = engine.RunScript("return string.gsub(string.rep(' ', 60000), '%s+$', '')\n",
	                                     "gsub-trim");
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
	const auto result = engine.RunScript("error(string.rep('x', 4 * 1024 * 1024))",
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
	EXPECT_NE(result.error.find("memory"), std::string::npos) << result.error;

	EXPECT_TRUE(engine.HasLoadedScript());
	EXPECT_EQ(engine.StateGeneration(), generation);
}

TEST(LuaEngine, ReplacedScriptRunsUnderTheFullMemoryCap)
{
	auto engine = Lua::LuaEngine();
	ASSERT_TRUE(engine.ReplaceScript("return 1", "small").ok);

	const auto beyond_budget = Lua::LuaEngine::CompileBudgetBytes + 1024 * 1024;
	ASSERT_LT(beyond_budget, engine.MemoryCap());

	const auto result = engine.RunScript("kept = string.rep('x', " +
	                                             std::to_string(beyond_budget) + ")",
	                                     "big-string");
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

} // namespace
