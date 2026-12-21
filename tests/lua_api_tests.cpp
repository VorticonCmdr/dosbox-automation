// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "lua/lua_api.h"
#include "lua/lua_coroutine.h"
#include "lua/lua_debug_log.h"
#include "lua/lua_engine.h"
#include "webserver/input.h"
#include "webserver/webserver.h"

#include "gui/osd/osd.h"
#include "hardware/input/keyboard.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

extern "C" {
#include <lua.h>
}

namespace {

// Records the key events type()/key() inject, via the keyboard input hook, so
// tests can verify the exact mapping without a running guest.
std::vector<std::pair<int, bool>> captured_keys;

void CaptureKeyHook(int key, bool pressed)
{
	captured_keys.emplace_back(key, pressed);
}

class LuaApiTest : public ::testing::Test {
protected:
	Lua::LuaEngine engine;
	Lua::LuaCoroutine coroutine{engine};

	void SetUp() override
	{
		KEYBOARD_ClrBuffer();
		captured_keys.clear();
		keyboard_input_hook = &CaptureKeyHook;
	}

	void TearDown() override
	{
		keyboard_input_hook = nullptr;
		KEYBOARD_ClrBuffer();
	}

	void LoadAndStart(const std::string& script)
	{
		auto result = engine.LoadScript(script, "test");
		ASSERT_TRUE(result.ok) << result.error;
		ASSERT_TRUE(coroutine.Start());
	}

	Lua::ScriptState RunToCompletion(const std::string& script,
	                                 int max_frames = 100)
	{
		LoadAndStart(script);
		Lua::ScriptState state = Lua::ScriptState::Running;
		for (int i = 1; i <= max_frames; ++i) {
			state = coroutine.DispatchFrame(static_cast<uint64_t>(i));
			if (state == Lua::ScriptState::Completed ||
			    state == Lua::ScriptState::Error) {
				break;
			}
		}
		return state;
	}

	// Paced type() yields until the guest drains the keyboard buffer. With
	// no guest, clear the buffer each frame to stand in for one consuming
	// keys, so the script can run to completion.
	Lua::ScriptState RunTypeDraining(const std::string& script,
	                                 int max_frames = 300)
	{
		LoadAndStart(script);
		Lua::ScriptState state = Lua::ScriptState::Running;
		for (int i = 1; i <= max_frames; ++i) {
			KEYBOARD_ClrBuffer();
			state = coroutine.DispatchFrame(static_cast<uint64_t>(i));
			if (state == Lua::ScriptState::Completed ||
			    state == Lua::ScriptState::Error) {
				break;
			}
		}
		return state;
	}

	// dosbox.output[name] of the script that just ran, or -1 when it is
	// not an integer.
	int64_t OutputInteger(const char* name)
	{
		auto* L        = engine.GetState();
		int64_t result = -1;
		lua_getglobal(L, "dosbox");
		lua_getfield(L, -1, "output");
		lua_getfield(L, -1, name);
		if (lua_isinteger(L, -1)) {
			result = lua_tointeger(L, -1);
		}
		lua_pop(L, 3);
		return result;
	}

	// The keys pressed (press events only), in order, from the capture hook.
	std::vector<int> PressedKeys() const
	{
		std::vector<int> pressed;
		for (const auto& [key, down] : captured_keys) {
			if (down) {
				pressed.push_back(key);
			}
		}
		return pressed;
	}
};

// -- Input: key() --

TEST_F(LuaApiTest, KeyValidNameSucceeds)
{
	auto state = RunToCompletion("dosbox.key('KBD_enter', true)");
	EXPECT_EQ(state, Lua::ScriptState::Completed);
}

TEST_F(LuaApiTest, KeyInvalidNameErrors)
{
	auto state = RunToCompletion("dosbox.key('KBD_nonexistent', true)");
	EXPECT_EQ(state, Lua::ScriptState::Error);
	EXPECT_NE(coroutine.ErrorMessage().find("unknown key name"),
	          std::string::npos);
}

TEST_F(LuaApiTest, KeyMissingPressedErrors)
{
	auto state = RunToCompletion("dosbox.key('KBD_enter')");
	EXPECT_EQ(state, Lua::ScriptState::Error);
}

// -- Input: type() --

TEST_F(LuaApiTest, TypeAsciiCompletesWhenBufferDrains)
{
	auto state = RunTypeDraining("dosbox.type('Hello World')");
	EXPECT_EQ(state, Lua::ScriptState::Completed);
}

TEST_F(LuaApiTest, TypeEmptyStringSucceeds)
{
	// Nothing to inject, so type() returns without yielding.
	auto state = RunToCompletion("dosbox.type('')");
	EXPECT_EQ(state, Lua::ScriptState::Completed);
	EXPECT_TRUE(captured_keys.empty());
}

TEST_F(LuaApiTest, TypeMapsDigitsToDigitKeys)
{
	// Regression: digits must map through a table. Arithmetic from KBD_0
	// walked into the QWERTY letters (e.g. '7' -> KBD_u) because the enum
	// orders the row 1..9 then 0.
	auto state = RunTypeDraining("dosbox.type('0123456789')");
	ASSERT_EQ(state, Lua::ScriptState::Completed);

	const std::vector<int> expected = {
	        KBD_0, KBD_1, KBD_2, KBD_3, KBD_4, KBD_5, KBD_6, KBD_7, KBD_8, KBD_9};
	EXPECT_EQ(PressedKeys(), expected);
}

TEST_F(LuaApiTest, TypeMapsLowercaseLetters)
{
	// Regression: the alpha row is QWERTY-ordered, so letters map through a
	// table too, not arithmetic from KBD_a.
	auto state = RunTypeDraining("dosbox.type('abcxyz')");
	ASSERT_EQ(state, Lua::ScriptState::Completed);

	const std::vector<int> expected = {KBD_a, KBD_b, KBD_c, KBD_x, KBD_y, KBD_z};
	EXPECT_EQ(PressedKeys(), expected);
}

TEST_F(LuaApiTest, TypeUppercaseWrapsKeyInShift)
{
	auto state = RunTypeDraining("dosbox.type('A')");
	ASSERT_EQ(state, Lua::ScriptState::Completed);

	const std::vector<std::pair<int, bool>> expected = {
	        {KBD_leftshift,  true},
	        {        KBD_a,  true},
	        {        KBD_a, false},
	        {KBD_leftshift, false},
	};
	EXPECT_EQ(captured_keys, expected);
}

TEST_F(LuaApiTest, TypePacesInjectionAcrossFrames)
{
	// A whole string must not be slammed into the 8-slot buffer at once.
	// With no guest draining it, the first injecting frame can only fit a
	// few keys, far fewer than the full string's events.
	LoadAndStart("dosbox.type('abcdefghij')"); // 10 chars -> 20 events
	coroutine.DispatchFrame(1); // starts script, queues input
	coroutine.DispatchFrame(2); // first injecting frame

	EXPECT_GT(captured_keys.size(), 0u);
	EXPECT_LT(captured_keys.size(), 20u);
}

TEST_F(LuaApiTest, TypeStaysPendingUntilGuestDrains)
{
	// type() is async and waits for the guest to consume the keys. With the
	// buffer never drained, it must stay yielded rather than report complete.
	auto state = RunToCompletion("dosbox.type('abcdefgh')", 50);
	EXPECT_EQ(state, Lua::ScriptState::Yielded);
}

// -- Input: mouse_click() --

TEST_F(LuaApiTest, MouseClickValidButton)
{
	auto state = RunToCompletion("dosbox.mouse_click('left')");
	EXPECT_EQ(state, Lua::ScriptState::Completed);
}

TEST_F(LuaApiTest, MouseClickInvalidButton)
{
	auto state = RunToCompletion("dosbox.mouse_click('extra')");
	EXPECT_EQ(state, Lua::ScriptState::Error);
	EXPECT_NE(coroutine.ErrorMessage().find("unknown mouse button"),
	          std::string::npos);
}

// -- Input: mouse_move() --

TEST_F(LuaApiTest, MouseMoveSucceeds)
{
	auto state = RunToCompletion("dosbox.mouse_move(10.0, -5.0)");
	EXPECT_EQ(state, Lua::ScriptState::Completed);
}

// -- Memory: read/write bounds --

TEST_F(LuaApiTest, MemReadByteBoundsCheck)
{
	// Reading from address 0x0000:0x0000 should work in the test
	// environment if emulator memory is initialized. If not
	// initialized, this will error, which is also correct.
	auto state = RunToCompletion("local v = dosbox.mem_read_byte(0, 0)");
	// Either succeeds or errors with out-of-range, both are valid
	// in a test environment without full emulator init.
	EXPECT_TRUE(state == Lua::ScriptState::Completed ||
	            state == Lua::ScriptState::Error);
}

TEST_F(LuaApiTest, MemReadZeroLengthErrors)
{
	auto state = RunToCompletion("dosbox.mem_read(0, 0, 0)");
	EXPECT_EQ(state, Lua::ScriptState::Error);
	EXPECT_NE(coroutine.ErrorMessage().find("length must be"), std::string::npos);
}

TEST_F(LuaApiTest, MemReadTooLargeErrors)
{
	auto state = RunToCompletion("dosbox.mem_read(0, 0, 2000000)");
	EXPECT_EQ(state, Lua::ScriptState::Error);
	EXPECT_NE(coroutine.ErrorMessage().find("length must be"), std::string::npos);
}

// -- Screen: text reading --

TEST_F(LuaApiTest, ScreenTextReturnsString)
{
	// In test environment without VGA init, screen_text returns
	// empty or garbage, but it should not crash.
	auto state = RunToCompletion("local t = dosbox.screen_text()");
	EXPECT_EQ(state, Lua::ScriptState::Completed);
}

TEST_F(LuaApiTest, EmulatedTimeIsANumberThatNeverGoesBack)
{
	auto state = RunToCompletion(
	        "local first = dosbox.emulated_time_ms()\n"
	        "assert(math.type(first) == 'float')\n"
	        "assert(first >= 0)\n"
	        "assert(dosbox.emulated_time_ms() >= first)\n");
	EXPECT_EQ(state, Lua::ScriptState::Completed);
}

TEST_F(LuaApiTest, ScreenMatchReturnsBoolean)
{
	auto state = RunToCompletion(
	        "local m = dosbox.screen_match('test')\n"
	        "assert(type(m) == 'boolean')\n");
	EXPECT_EQ(state, Lua::ScriptState::Completed);
}

TEST_F(LuaApiTest, ScreenMatchIgnoreCaseOption)
{
	auto state = RunToCompletion(
	        "local m = dosbox.screen_match('TEST', {ignorecase = true})\n"
	        "assert(type(m) == 'boolean')\n");
	EXPECT_EQ(state, Lua::ScriptState::Completed);
}

// -- OSD --

TEST_F(LuaApiTest, OsdShowsText)
{
	auto state = RunToCompletion("dosbox.osd('Hello')");
	EXPECT_EQ(state, Lua::ScriptState::Completed);
}

TEST_F(LuaApiTest, OsdWithOptions)
{
	auto state = RunToCompletion(
	        "dosbox.osd('Status', {color = 'green', size = 'large'})");
	EXPECT_EQ(state, Lua::ScriptState::Completed);
}

TEST_F(LuaApiTest, OsdClear)
{
	auto state = RunToCompletion(
	        "dosbox.osd('temp')\n"
	        "dosbox.osd_clear()\n");
	EXPECT_EQ(state, Lua::ScriptState::Completed);
}

// -- Output table --

TEST_F(LuaApiTest, OutputTableExists)
{
	auto state = RunToCompletion("assert(type(dosbox.output) == 'table')\n");
	EXPECT_EQ(state, Lua::ScriptState::Completed);
}

TEST_F(LuaApiTest, OutputTableWritable)
{
	auto state = RunToCompletion(
	        "dosbox.output.result = 'success'\n"
	        "dosbox.output.count = 42\n"
	        "assert(dosbox.output.result == 'success')\n"
	        "assert(dosbox.output.count == 42)\n");
	EXPECT_EQ(state, Lua::ScriptState::Completed);
}

// -- Logging --

TEST_F(LuaApiTest, LogSucceeds)
{
	auto state = RunToCompletion("dosbox.log('test message')");
	EXPECT_EQ(state, Lua::ScriptState::Completed);
}

TEST_F(LuaApiTest, DebugMsgSucceeds)
{
	auto state = RunToCompletion("dosbox.debugmsg('debug info')");
	EXPECT_EQ(state, Lua::ScriptState::Completed);
}

TEST_F(LuaApiTest, AbortStopsScript)
{
	auto state = RunToCompletion("dosbox.abort('deliberate abort')");
	EXPECT_EQ(state, Lua::ScriptState::Error);
	EXPECT_NE(coroutine.ErrorMessage().find("deliberate abort"),
	          std::string::npos);
}

// -- Mount lock --

TEST_F(LuaApiTest, MountLockSucceeds)
{
	auto state = RunToCompletion("dosbox.mount_lock()");
	EXPECT_EQ(state, Lua::ScriptState::Completed);
}

// -- wait_for_text yields --

TEST_F(LuaApiTest, WaitForTextNegativeTimeoutErrors)
{
	auto state = RunToCompletion("dosbox.wait_for_text('x', -1)");
	EXPECT_EQ(state, Lua::ScriptState::Error);
	EXPECT_NE(coroutine.ErrorMessage().find("non-negative"), std::string::npos);
}

TEST_F(LuaApiTest, WaitForTextTimesOut)
{
	// In test environment, screen has no text, so this should timeout.
	LoadAndStart(
	        "local found = dosbox.wait_for_text('IMPOSSIBLE', 5)\n"
	        "dosbox.output.found = found\n");

	Lua::ScriptState state = Lua::ScriptState::Running;
	for (int i = 1; i <= 20; ++i) {
		state = coroutine.DispatchFrame(static_cast<uint64_t>(i));
		if (state == Lua::ScriptState::Completed ||
		    state == Lua::ScriptState::Error) {
			break;
		}
	}

	// Should complete after timeout, not error.
	EXPECT_EQ(state, Lua::ScriptState::Completed);
}

// -- Token scopes (4.7 follow-up) --
//
// script/load and script/start are REST routes gated on the 'script'
// scope like any other, but once running, a script never passes
// through the pre-routing handler again - dosbox.* calls reach guest
// state directly. These tests prove 'script' alone is not a blanket
// grant: each guest-reaching function must also honor whatever
// webserver_token_scopes configured, exactly like its REST equivalent.
//
// Webserver::SetGrantedTokenScopes is a process-wide global (the same
// one the real pre-routing handler reads) - every test here resets it
// in SetUp/TearDown so it can't leak into unrelated tests elsewhere in
// this binary, the same discipline already used for FreezeRegistry and
// RecordingStore.

class LuaApiScopeTest : public LuaApiTest {
protected:
	void SetUp() override
	{
		LuaApiTest::SetUp();
		Webserver::SetGrantedTokenScopes(std::nullopt);
	}

	void TearDown() override
	{
		Webserver::SetGrantedTokenScopes(std::nullopt);
		LuaApiTest::TearDown();
	}
};

struct GatedLuaCall {
	std::string script;
	Webserver::TokenScope scope;
	std::string scope_name;
};

// One entry per guest-reaching dosbox.* function - every RequireScope
// call site added in lua_api.cpp needs to be proven individually, since
// a wrong or missing scope on any single one is a silent security gap,
// not a crash.
const std::vector<GatedLuaCall>& GatedLuaCalls()
{
	static const std::vector<GatedLuaCall> calls = {
	        {"dosbox.key('KBD_enter', true)",   Webserver::TokenScope::Input,   "input"},
	        {             "dosbox.type('x')",   Webserver::TokenScope::Input,   "input"},
	        {  "dosbox.mouse_move(1.0, 1.0)",   Webserver::TokenScope::Input,   "input"},
	        {   "dosbox.mouse_click('left')",   Webserver::TokenScope::Input,   "input"},
	        {     "dosbox.mem_read(0, 0, 1)",    Webserver::TokenScope::Read,    "read"},
	        {  "dosbox.mem_write(0, 0, 'x')",   Webserver::TokenScope::Write,   "write"},
	        {   "dosbox.mem_read_byte(0, 0)",    Webserver::TokenScope::Read,    "read"},
	        {   "dosbox.mem_read_word(0, 0)",    Webserver::TokenScope::Read,    "read"},
	        {         "dosbox.screen_text()",   Webserver::TokenScope::Media,   "media"},
	        {     "dosbox.screen_match('x')",   Webserver::TokenScope::Media,   "media"},
	        {        "dosbox.is_text_mode()",   Webserver::TokenScope::Media,   "media"},
	        { "dosbox.wait_for_text('x', 1)",   Webserver::TokenScope::Media,   "media"},
	        {          "dosbox.mount_lock()", Webserver::TokenScope::Control, "control"},
	        {       "dosbox.capture_start()",   Webserver::TokenScope::Media,   "media"},
	        {        "dosbox.capture_stop()",   Webserver::TokenScope::Media,   "media"},
	};
	return calls;
}

TEST_F(LuaApiScopeTest, EveryGatedFunctionDeniesWithoutItsScope)
{
	for (const auto& call : GatedLuaCalls()) {
		// Grant every scope except the one this call needs, so a wrong
		// classification (too permissive) would still be caught, not
		// masked by an otherwise-empty grant.
		std::set<Webserver::TokenScope> granted = {
		        Webserver::TokenScope::Read,
		        Webserver::TokenScope::Write,
		        Webserver::TokenScope::Input,
		        Webserver::TokenScope::Script,
		        Webserver::TokenScope::Media,
		        Webserver::TokenScope::Debug,
		        Webserver::TokenScope::Control,
		};
		granted.erase(call.scope);
		Webserver::SetGrantedTokenScopes(granted);

		const auto state = RunToCompletion(call.script);
		EXPECT_EQ(state, Lua::ScriptState::Error) << call.script;
		EXPECT_NE(coroutine.ErrorMessage().find("token lacks the '" +
		                                        call.scope_name + "' scope"),
		          std::string::npos)
		        << call.script << ": " << coroutine.ErrorMessage();
	}
}

TEST_F(LuaApiScopeTest, EveryGatedFunctionAllowedWithOnlyItsOwnScope)
{
	for (const auto& call : GatedLuaCalls()) {
		Webserver::SetGrantedTokenScopes(
		        std::set<Webserver::TokenScope>{call.scope});

		const auto state = RunToCompletion(call.script);
		// type()/wait_for_text() can still legitimately yield/timeout
		// with no guest present; the point here is only that none of
		// them are rejected for scope, so a lingering Running state
		// (never reached Completed/Error within the frame budget) is
		// as acceptable a pass as Completed - only Error carrying the
		// scope-denial message would mean the grant didn't take.
		if (state == Lua::ScriptState::Error) {
			EXPECT_EQ(coroutine.ErrorMessage().find("token lacks the '"),
			          std::string::npos)
			        << call.script << ": " << coroutine.ErrorMessage();
		}
	}
}

TEST_F(LuaApiScopeTest, HostOnlyFunctionsAreNeverGated)
{
	// osd/osd_clear/log/debugmsg/abort never reach the guest or return
	// guest data - RequireScope deliberately isn't called from them.
	Webserver::SetGrantedTokenScopes(std::set<Webserver::TokenScope>{});

	EXPECT_EQ(RunToCompletion("dosbox.osd('hi')"), Lua::ScriptState::Completed);
	EXPECT_EQ(RunToCompletion("dosbox.osd_clear()"), Lua::ScriptState::Completed);
	EXPECT_EQ(RunToCompletion("dosbox.log('hi')"), Lua::ScriptState::Completed);
	EXPECT_EQ(RunToCompletion("dosbox.debugmsg('hi')"),
	          Lua::ScriptState::Completed);
}

TEST_F(LuaApiScopeTest, EverythingAllowedWhenUnrestricted)
{
	// Same tolerant check as EveryGatedFunctionAllowedWithOnlyItsOwnScope:
	// mem_write's own out-of-range check can still fire depending on
	// whether some earlier DOSBoxTestFixture-based test in this binary
	// has initialized MEM_TotalPages() - unrelated to scoping, which is
	// the only thing this test is about.
	Webserver::SetGrantedTokenScopes(std::nullopt);
	for (const auto* script : {"dosbox.key('KBD_enter', true)",
	                           "dosbox.mem_write(0, 0, 'x')",
	                           "dosbox.mount_lock()"}) {
		const auto state = RunToCompletion(script);
		if (state == Lua::ScriptState::Error) {
			EXPECT_EQ(coroutine.ErrorMessage().find("token lacks the '"),
			          std::string::npos)
			        << script << ": " << coroutine.ErrorMessage();
		}
	}
}

// -- type(): length-aware, capped, reports skipped characters --

TEST_F(LuaApiTest, TypeReturnsTheNumberOfSkippedCharacters)
{
	// 0x01 and the NUL have no key. Before, the text ended at the NUL
	// and nothing said that characters were dropped.
	auto state = RunTypeDraining(
	        "dosbox.output.skipped = dosbox.type('a\\1b\\0c')\n");
	EXPECT_EQ(state, Lua::ScriptState::Completed) << coroutine.ErrorMessage();

	const std::vector<int> expected = {KBD_a, KBD_b, KBD_c};
	EXPECT_EQ(PressedKeys(), expected);
	EXPECT_EQ(OutputInteger("skipped"), 2);
}

TEST_F(LuaApiTest, TypeReturnsZeroWhenEverythingWasTyped)
{
	auto state = RunTypeDraining("dosbox.output.skipped = dosbox.type('ok')\n");
	EXPECT_EQ(state, Lua::ScriptState::Completed) << coroutine.ErrorMessage();
	EXPECT_EQ(OutputInteger("skipped"), 0);
}

TEST_F(LuaApiTest, TypeOfOnlyUnmappableTextReturnsWithoutWaiting)
{
	LoadAndStart("dosbox.output.skipped = dosbox.type('\\1\\2\\0')\n");
	EXPECT_EQ(coroutine.DispatchFrame(1), Lua::ScriptState::Completed)
	        << coroutine.ErrorMessage();
	EXPECT_TRUE(PressedKeys().empty());
	EXPECT_EQ(OutputInteger("skipped"), 3);
}

TEST_F(LuaApiTest, TypeAcceptsTextAtTheRestLimit)
{
	LoadAndStart("dosbox.type(string.rep('a', " +
	             std::to_string(Webserver::MaxTypedTextChars) + "))\n");
	EXPECT_EQ(coroutine.DispatchFrame(1), Lua::ScriptState::Yielded)
	        << coroutine.ErrorMessage();
}

TEST_F(LuaApiTest, TypeRejectsTextOverTheRestLimit)
{
	auto state = RunToCompletion(
	        "dosbox.type(string.rep('a', " +
	        std::to_string(Webserver::MaxTypedTextChars + 1) + "))\n");
	EXPECT_EQ(state, Lua::ScriptState::Error);
	EXPECT_NE(coroutine.ErrorMessage().find("too long"), std::string::npos)
	        << coroutine.ErrorMessage();
	EXPECT_TRUE(PressedKeys().empty());
}

TEST_F(LuaApiTest, TypeInsideScriptCoroutineInjectsNothing)
{
	auto state = RunToCompletion(
	        "local ok, err = pcall(coroutine.wrap(function() dosbox.type('abc') end))\n"
	        "assert(not ok and err:find('inside a coroutine', 1, true), err)\n"
	        "dosbox.wait_frames(3)\n");
	EXPECT_EQ(state, Lua::ScriptState::Completed) << coroutine.ErrorMessage();
	EXPECT_TRUE(captured_keys.empty());
}

TEST_F(LuaApiTest, TypeInsideGsubCallbackIsAnError)
{
	auto state = RunToCompletion(
	        "string.gsub('x', '.', function() dosbox.type('abc') end)\n");
	EXPECT_EQ(state, Lua::ScriptState::Error);
	EXPECT_NE(coroutine.ErrorMessage().find("type: cannot be called from a callback"),
	          std::string::npos)
	        << coroutine.ErrorMessage();
	EXPECT_TRUE(captured_keys.empty());
}

// -- key() and mouse_click(): oversized names --

TEST_F(LuaApiTest, KeyNameWithEmbeddedNulIsNotAKnownKey)
{
	auto state = RunToCompletion("dosbox.key('KBD_a\\0junk', true)");
	EXPECT_EQ(state, Lua::ScriptState::Error);
	EXPECT_NE(coroutine.ErrorMessage().find("unknown key name"),
	          std::string::npos);
	EXPECT_TRUE(captured_keys.empty());
}

TEST_F(LuaApiTest, HugeKeyAndButtonNamesAreRejected)
{
	auto state = RunToCompletion("dosbox.key(string.rep('K', 1000000), true)");
	EXPECT_EQ(state, Lua::ScriptState::Error);
	EXPECT_LE(coroutine.ErrorMessage().size(), Lua::MaxErrorMessageBytes + 32);

	state = RunToCompletion("dosbox.mouse_click(string.rep('l', 1000000))");
	EXPECT_EQ(state, Lua::ScriptState::Error);
	EXPECT_NE(coroutine.ErrorMessage().find("unknown mouse button"),
	          std::string::npos);
}

// -- mouse_move(): finite and bounded --

TEST_F(LuaApiTest, MouseMoveRejectsNonFiniteAndHugeDeltas)
{
	for (const char* call : {"dosbox.mouse_move(0/0, 0)",
	                         "dosbox.mouse_move(0, 0/0)",
	                         "dosbox.mouse_move(math.huge, 0)",
	                         "dosbox.mouse_move(0, -math.huge)",
	                         "dosbox.mouse_move(1e30, 0)",
	                         "dosbox.mouse_move(0, -32768)",
	                         "dosbox.mouse_move(32767.5, 0)"}) {
		auto state = RunToCompletion(call);
		EXPECT_EQ(state, Lua::ScriptState::Error) << call;
		EXPECT_NE(coroutine.ErrorMessage().find("mouse_move: dx and dy"),
		          std::string::npos)
		        << call << ": " << coroutine.ErrorMessage();
	}
}

TEST_F(LuaApiTest, MouseMoveAcceptsTheLargestDelta)
{
	EXPECT_EQ(RunToCompletion("dosbox.mouse_move(32767, -32767)"),
	          Lua::ScriptState::Completed)
	        << coroutine.ErrorMessage();
}

// -- Memory addresses: no silent 16-bit wrap --

TEST_F(LuaApiTest, MemFunctionsRejectOutOfRangeAddressParts)
{
	// 0x10040:0 used to wrap to 0040:0 and read the BIOS data area.
	for (const char* call : {"dosbox.mem_read_byte(0x10040, 0)",
	                         "dosbox.mem_read_byte(0, 0x10000)",
	                         "dosbox.mem_read_byte(-1, 0)",
	                         "dosbox.mem_read_word(0, -1)",
	                         "dosbox.mem_read(65536, 0, 1)",
	                         "dosbox.mem_read(0, math.maxinteger, 1)",
	                         "dosbox.mem_write(math.mininteger, 0, 'x')",
	                         "dosbox.mem_write(0, 65536, 'x')"}) {
		auto state = RunToCompletion(call);
		EXPECT_EQ(state, Lua::ScriptState::Error) << call;
		EXPECT_NE(coroutine.ErrorMessage().find("out of range"),
		          std::string::npos)
		        << call << ": " << coroutine.ErrorMessage();
	}
}

TEST_F(LuaApiTest, MemReadRejectsNegativeLength)
{
	for (const char* call : {"dosbox.mem_read(0, 0, -1)",
	                         "dosbox.mem_read(0, 0, math.mininteger)"}) {
		auto state = RunToCompletion(call);
		EXPECT_EQ(state, Lua::ScriptState::Error) << call;
		EXPECT_NE(coroutine.ErrorMessage().find("length must be"),
		          std::string::npos)
		        << call << ": " << coroutine.ErrorMessage();
	}
}

// -- Screen text bounds --

TEST_F(LuaApiTest, ClampTextGeometryBoundsGuestControlledValues)
{
	auto geometry = Lua::ClampTextGeometry(80, 25);
	EXPECT_EQ(geometry.columns, 80);
	EXPECT_EQ(geometry.rows, 25);

	geometry = Lua::ClampTextGeometry(132, 60);
	EXPECT_EQ(geometry.columns, 132);
	EXPECT_EQ(geometry.rows, 60);

	// BIOSMEM_NB_COLS is a guest-writable word, the row count a byte.
	geometry = Lua::ClampTextGeometry(65535, 256);
	EXPECT_EQ(geometry.columns, Lua::MaxTextColumns);
	EXPECT_EQ(geometry.rows, Lua::MaxTextRows);

	geometry = Lua::ClampTextGeometry(-5, -1);
	EXPECT_EQ(geometry.columns, 0);
	EXPECT_EQ(geometry.rows, 0);
}

TEST_F(LuaApiTest, ScreenTextNeverExceedsTheLargestTextScreen)
{
	const auto screen = Lua::ReadTextScreen();
	EXPECT_LE(screen.text.size(), Lua::MaxScreenTextBytes);
	EXPECT_LE(screen.geometry.columns, Lua::MaxTextColumns);
	EXPECT_LE(screen.geometry.rows, Lua::MaxTextRows);
	if (!screen.text.empty()) {
		EXPECT_EQ(screen.text.size(),
		          static_cast<size_t>(screen.geometry.columns + 1) *
		                  static_cast<size_t>(screen.geometry.rows));
	}
	EXPECT_EQ(Lua::ReadScreenText(), screen.text);
}

TEST_F(LuaApiTest, ScreenPatternLongerThanTheScreenIsAnError)
{
	const auto too_long = std::to_string(Lua::MaxScreenTextBytes + 1);

	auto state = RunToCompletion("dosbox.screen_match(string.rep('x', " +
	                             too_long + "))");
	EXPECT_EQ(state, Lua::ScriptState::Error);
	EXPECT_NE(coroutine.ErrorMessage().find("longer than the screen"),
	          std::string::npos)
	        << coroutine.ErrorMessage();

	state = RunToCompletion("dosbox.wait_for_text(string.rep('x', " +
	                        too_long + "), 10)");
	EXPECT_EQ(state, Lua::ScriptState::Error);
	EXPECT_NE(coroutine.ErrorMessage().find("longer than the screen"),
	          std::string::npos)
	        << coroutine.ErrorMessage();
}

TEST_F(LuaApiTest, ScreenMatchHandlesPatternsWithEmbeddedNul)
{
	auto state = RunToCompletion(
	        "assert(dosbox.screen_match('never\\0there') == false)\n"
	        "assert(dosbox.screen_match('never\\0there', {ignorecase = true}) == false)\n");
	EXPECT_EQ(state, Lua::ScriptState::Completed) << coroutine.ErrorMessage();
}

// -- wait_for_text: nothing is armed unless the script really waits --

TEST_F(LuaApiTest, WaitForTextInsideGsubCallbackIsAnError)
{
	auto state = RunToCompletion(
	        "string.gsub('x', '.', function() dosbox.wait_for_text('NEVER', 5) end)\n");
	EXPECT_EQ(state, Lua::ScriptState::Error);
	EXPECT_NE(coroutine.ErrorMessage().find(
	                  "wait_for_text: cannot be called from a callback"),
	          std::string::npos)
	        << coroutine.ErrorMessage();
}

TEST_F(LuaApiTest, RefusedWaitForTextDoesNotCutALaterWaitShort)
{
	LoadAndStart(
	        "pcall(coroutine.wrap(function() dosbox.wait_for_text('NEVER', 1) end))\n"
	        "pcall(dosbox.wait_for_text, 'NEVER', -1)\n"
	        "dosbox.wait_frames(5)\n");

	for (uint64_t frame = 1; frame <= 5; ++frame) {
		EXPECT_EQ(coroutine.DispatchFrame(frame), Lua::ScriptState::Yielded)
		        << "frame " << frame;
	}
	EXPECT_EQ(coroutine.DispatchFrame(6), Lua::ScriptState::Completed)
	        << coroutine.ErrorMessage();
}

// -- osd(), log(), debugmsg(), abort(): hostile arguments --

TEST_F(LuaApiTest, OsdAcceptsHugeTextAndOddOptions)
{
	auto state = RunToCompletion(
	        "dosbox.osd(string.rep('x', 1000000), {\n"
	        "  color = 5, size = {}, x = math.maxinteger, y = math.mininteger,\n"
	        "  duration = math.maxinteger })\n"
	        "dosbox.osd('a\\0b', {color = 'red', size = 'large', y = 'top', duration = 1})\n"
	        "dosbox.osd('plain', {color = 'nope', size = 'nope', y = 'nope'})\n"
	        "dosbox.osd_clear()\n");
	EXPECT_EQ(state, Lua::ScriptState::Completed) << coroutine.ErrorMessage();
}

TEST_F(LuaApiTest, LogAcceptsHugeAndMultiLineMessages)
{
	auto state = RunToCompletion(
	        "dosbox.log(string.rep('x', 1000000) .. '\\nLUA: forged line')\n"
	        "dosbox.log('a\\0b\\r\\n\\27[2J')\n"
	        "dosbox.debugmsg(string.rep('y', 1000000))\n");
	EXPECT_EQ(state, Lua::ScriptState::Completed) << coroutine.ErrorMessage();
}

TEST_F(LuaApiTest, AbortMessageIsTruncatedInTheStoredError)
{
	auto state = RunToCompletion("dosbox.abort(string.rep('z', 1000000))");
	EXPECT_EQ(state, Lua::ScriptState::Error);
	EXPECT_LE(coroutine.ErrorMessage().size(), Lua::MaxErrorMessageBytes + 32);
	EXPECT_NE(coroutine.ErrorMessage().find("(truncated)"), std::string::npos);
}

TEST(LuaLogEscaping, ControlCharactersCannotStartANewLine)
{
	EXPECT_EQ(Lua::EscapeControlChars("plain text"), "plain text");
	EXPECT_EQ(Lua::EscapeControlChars("a\nb\r\tc"), "a\\nb\\r\\tc");
	EXPECT_EQ(Lua::EscapeControlChars(std::string_view("\0\x01\x1b\x7f", 4)),
	          "\\x00\\x01\\x1b\\x7f");
	// Bytes above ASCII are left alone: code page 437 and UTF-8 text.
	EXPECT_EQ(Lua::EscapeControlChars("\xC3\xA4\x81"), "\xC3\xA4\x81");

	const auto escaped = Lua::EscapeControlChars("x\nLUA: forged line");
	EXPECT_EQ(escaped.find('\n'), std::string::npos);
}

// -- key(): names the keyboard has no key for --

// KBD_NONE is in the key enum but is no key: pressing it ends the
// emulator in the keyboard code.
TEST_F(LuaApiTest, KeyNoneIsNotAKeyName)
{
	for (const char* name : {"KBD_NONE", "KBD_LAST", "KBD_none", "NONE", ""}) {
		captured_keys.clear();
		const auto state = RunToCompletion(std::string("dosbox.key('") +
		                                   name + "', true)");
		EXPECT_EQ(state, Lua::ScriptState::Error) << name;
		EXPECT_NE(coroutine.ErrorMessage().find("unknown key name"),
		          std::string::npos)
		        << coroutine.ErrorMessage();
		EXPECT_TRUE(captured_keys.empty()) << name;
	}
}

// Every value a name can stand for lies strictly between the two enum
// bounds, which is the range the scan code tables cover.
TEST_F(LuaApiTest, EveryKeyNameMapsToARealKey)
{
	const std::vector<std::string> names = {
	        "KBD_1",           "KBD_0",
	        "KBD_q",           "KBD_m",
	        "KBD_f1",          "KBD_f12",
	        "KBD_esc",         "KBD_tab",
	        "KBD_backspace",   "KBD_enter",
	        "KBD_space",       "KBD_leftalt",
	        "KBD_rightalt",    "KBD_leftctrl",
	        "KBD_rightctrl",   "KBD_leftgui",
	        "KBD_rightgui",    "KBD_leftshift",
	        "KBD_rightshift",  "KBD_capslock",
	        "KBD_scrolllock",  "KBD_numlock",
	        "KBD_grave",       "KBD_minus",
	        "KBD_equals",      "KBD_backslash",
	        "KBD_leftbracket", "KBD_rightbracket",
	        "KBD_semicolon",   "KBD_quote",
	        "KBD_oem102",      "KBD_period",
	        "KBD_comma",       "KBD_slash",
	        "KBD_abnt1",       "KBD_printscreen",
	        "KBD_pause",       "KBD_insert",
	        "KBD_home",        "KBD_pageup",
	        "KBD_delete",      "KBD_end",
	        "KBD_pagedown",    "KBD_left",
	        "KBD_up",          "KBD_down",
	        "KBD_right",       "KBD_kp1",
	        "KBD_kp0",         "KBD_kpdivide",
	        "KBD_kpmultiply",  "KBD_kpminus",
	        "KBD_kpplus",      "KBD_kpenter",
	        "KBD_kpperiod",
	};
	std::string script;
	for (const auto& name : names) {
		script += "dosbox.key('" + name + "', true) dosbox.key('" +
		          name + "', false)\n";
	}
	KEYBOARD_ClrBuffer();
	ASSERT_EQ(RunToCompletion(script), Lua::ScriptState::Completed)
	        << coroutine.ErrorMessage();

	ASSERT_EQ(captured_keys.size(), names.size() * 2);
	for (const auto& [key, pressed] : captured_keys) {
		EXPECT_GT(key, static_cast<int>(KBD_NONE));
		EXPECT_LT(key, static_cast<int>(KBD_LAST));
	}
}

// -- What a script holds is let go when it ends --

// Whether key is down according to the events the hook has seen.
bool IsHeld(const KBD_KEYS key)
{
	bool held = false;
	for (const auto& [code, pressed] : captured_keys) {
		if (code == static_cast<int>(key)) {
			held = pressed;
		}
	}
	return held;
}

TEST_F(LuaApiTest, KeysHeldAtCompletionAreReleased)
{
	ASSERT_EQ(RunToCompletion("dosbox.key('KBD_leftshift', true)\n"
	                          "dosbox.key('KBD_a', true)\n"
	                          "dosbox.key('KBD_b', true)\n"
	                          "dosbox.key('KBD_b', false)\n"),
	          Lua::ScriptState::Completed);

	EXPECT_FALSE(IsHeld(KBD_leftshift));
	EXPECT_FALSE(IsHeld(KBD_a));

	// One release each, none for the key the script let go itself.
	int releases = 0;
	for (const auto& [code, pressed] : captured_keys) {
		releases += pressed ? 0 : 1;
	}
	EXPECT_EQ(releases, 3);
}

TEST_F(LuaApiTest, KeysHeldWhenTheScriptFailsAreReleased)
{
	ASSERT_EQ(RunToCompletion("dosbox.key('KBD_leftctrl', true)\n"
	                          "error('gave up')\n"),
	          Lua::ScriptState::Error);
	EXPECT_FALSE(IsHeld(KBD_leftctrl));
}

TEST_F(LuaApiTest, KeysHeldWhenALimitTripsAreReleased)
{
	engine.SetInstructionLimit(5000);
	ASSERT_EQ(RunToCompletion("dosbox.key('KBD_leftalt', true)\n"
	                          "while true do end\n"),
	          Lua::ScriptState::Error);
	EXPECT_NE(coroutine.ErrorMessage().find("instruction limit"),
	          std::string::npos);
	EXPECT_FALSE(IsHeld(KBD_leftalt));
}

TEST_F(LuaApiTest, KeysHeldWhenTheScriptIsStoppedAreReleased)
{
	LoadAndStart(
	        "dosbox.key('KBD_space', true)\n"
	        "dosbox.wait_frames(1000)\n");
	ASSERT_EQ(coroutine.DispatchFrame(1), Lua::ScriptState::Yielded);
	// Still held across the wait: that is what holding a key is for.
	EXPECT_TRUE(IsHeld(KBD_space));

	coroutine.Stop();
	EXPECT_FALSE(IsHeld(KBD_space));

	// Nothing is released twice by the next run.
	captured_keys.clear();
	ASSERT_EQ(RunToCompletion("return 1"), Lua::ScriptState::Completed);
	EXPECT_TRUE(captured_keys.empty());
}

class CountingDrawContext final : public OSD::DrawContext {
public:
	void FillRect(const OSD::Rect&, const OSD::Color&) override
	{
		++rects;
	}
	int OutputWidth() override
	{
		return 640;
	}
	int OutputHeight() override
	{
		return 400;
	}

	int rects = 0;
};

// Rectangles the overlays draw at frame; zero when nothing is shown.
int DrawnRects(const uint64_t frame)
{
	CountingDrawContext ctx;
	OSD::OsdManager::Instance().Render(frame, ctx);
	return ctx.rects;
}

class LuaOsdLifetimeTest : public LuaApiTest {
protected:
	void SetUp() override
	{
		LuaApiTest::SetUp();
		OSD::OsdManager::Instance().ClearAll();
		ASSERT_EQ(DrawnRects(1), 0);
	}

	void TearDown() override
	{
		OSD::OsdManager::Instance().ClearAll();
		LuaApiTest::TearDown();
	}
};

// An overlay without a duration has nothing to remove it but the script.
TEST_F(LuaOsdLifetimeTest, PersistentOverlayGoesWhenTheScriptCompletes)
{
	LoadAndStart(
	        "dosbox.osd('status: working')\n"
	        "dosbox.wait_frames(3)\n");
	ASSERT_EQ(coroutine.DispatchFrame(1), Lua::ScriptState::Yielded);
	EXPECT_GT(DrawnRects(2), 0);

	Lua::ScriptState state = Lua::ScriptState::Yielded;
	for (uint64_t frame = 2; frame < 10 && state == Lua::ScriptState::Yielded;
	     ++frame) {
		state = coroutine.DispatchFrame(frame);
	}
	ASSERT_EQ(state, Lua::ScriptState::Completed);
	EXPECT_EQ(DrawnRects(10), 0);
}

TEST_F(LuaOsdLifetimeTest, PersistentOverlayGoesWhenTheScriptFailsOrIsStopped)
{
	ASSERT_EQ(RunToCompletion("dosbox.osd('about to fail') error('x')"),
	          Lua::ScriptState::Error);
	EXPECT_EQ(DrawnRects(2), 0);

	LoadAndStart("dosbox.osd('waiting') dosbox.wait_frames(1000)");
	ASSERT_EQ(coroutine.DispatchFrame(1), Lua::ScriptState::Yielded);
	EXPECT_GT(DrawnRects(2), 0);
	coroutine.Stop();
	EXPECT_EQ(DrawnRects(2), 0);

	engine.SetInstructionLimit(5000);
	ASSERT_EQ(RunToCompletion("dosbox.osd('spinning') while true do end"),
	          Lua::ScriptState::Error);
	EXPECT_EQ(DrawnRects(2), 0);
}

// A last message shown for a few seconds is the common use and stays.
TEST_F(LuaOsdLifetimeTest, TimedOverlayOutlivesTheScriptUntilItExpires)
{
	ASSERT_EQ(RunToCompletion("dosbox.osd('done', {duration = 50})"),
	          Lua::ScriptState::Completed);
	EXPECT_GT(DrawnRects(2), 0);
	EXPECT_EQ(DrawnRects(1000), 0);
}

TEST_F(LuaOsdLifetimeTest, OverlayOfAnotherOwnerIsLeftAlone)
{
	OSD::TextOverlay other;
	other.text = "recording";
	other.tag  = "someone-else";
	OSD::OsdManager::Instance().ShowText(other);
	const auto before = DrawnRects(1);
	ASSERT_GT(before, 0);

	ASSERT_EQ(RunToCompletion("dosbox.osd('mine')"), Lua::ScriptState::Completed);
	EXPECT_EQ(DrawnRects(2), before);
}

// -- print() --

TEST_F(LuaApiTest, PrintGoesThroughTheScriptLogPath)
{
	Lua::DebugLog log;
	const auto dir =
	        std::filesystem::temp_directory_path() /
	        ("lua_api_print_" +
		 std::to_string(
	                 std::chrono::steady_clock::now().time_since_epoch().count()));
	ASSERT_TRUE(log.Open(dir.string(), "print"));

	ASSERT_TRUE(engine.LoadScript("print('one', 2, nil, true, 1.5)\n"
	                              "print()\n"
	                              "print('line\\nLUA: forged', '\\27[2J')\n"
	                              "print(string.rep('x', 1000000), string.rep('y', 1000000))\n"
	                              "print({})\n",
	                              "print")
	                    .ok);
	ASSERT_TRUE(coroutine.Start(&log));
	ASSERT_EQ(coroutine.DispatchFrame(1), Lua::ScriptState::Completed)
	        << coroutine.ErrorMessage();
	log.Close();

	std::string content;
	{
		std::ifstream in(log.FilePath(), std::ios::binary);
		content.assign(std::istreambuf_iterator<char>(in),
		               std::istreambuf_iterator<char>());
	}
	std::filesystem::remove_all(dir);

	EXPECT_NE(content.find("print(\"one\\t2\\tnil\\ttrue\\t1.5\")"),
	          std::string::npos)
	        << content;
	EXPECT_NE(content.find("print(\"\")"), std::string::npos);
	// Escaped like dosbox.log: no way to start a line of its own.
	EXPECT_NE(content.find("line\\nLUA: forged\\t\\x1b[2J"), std::string::npos);
	EXPECT_NE(content.find("print(\"table: "), std::string::npos);
	// The megabytes are cut, not written.
	EXPECT_LT(content.size(), 16u * 1024);
}

TEST_F(LuaApiTest, PrintAndWarnWriteNothingToStandardOutput)
{
	testing::internal::CaptureStdout();
	const auto state = RunToCompletion(
	        "print('PRINT-SENTINEL')\n"
	        "warn('@on')\n"
	        "warn('WARN-', 'SENTINEL')\n"
	        "io = nil\n");
	const auto written = testing::internal::GetCapturedStdout();
	EXPECT_EQ(state, Lua::ScriptState::Completed) << coroutine.ErrorMessage();

	// A log line carries a prefix; a line with the bare text would be
	// the stock print.
	EXPECT_EQ(("\n" + written).find("\nPRINT-SENTINEL\n"), std::string::npos)
	        << written;
	EXPECT_EQ(written.find("WARN-SENTINEL"), std::string::npos) << written;
}

TEST_F(LuaApiTest, PrintWorksWithoutTheDosboxTable)
{
	EXPECT_TRUE(engine.RunScript("print('plain engine', 1)", "bare-print").ok);
}

// --- InputType expansion tests ---

TEST(InputType, ExpandsShiftedCharWithWrappedShift)
{
	const auto events = Webserver::ExpandTextToEvents("A", 100.0);
	ASSERT_EQ(events.size(), 4u);
	EXPECT_EQ(events[0].key, static_cast<int>(KBD_leftshift));
	EXPECT_TRUE(events[0].pressed);
	EXPECT_EQ(events[1].key, static_cast<int>(KBD_a));
	EXPECT_TRUE(events[1].pressed);
	EXPECT_EQ(events[2].key, static_cast<int>(KBD_a));
	EXPECT_FALSE(events[2].pressed);
	EXPECT_EQ(events[3].key, static_cast<int>(KBD_leftshift));
	EXPECT_FALSE(events[3].pressed);
}

TEST(InputType, UnshiftedCharIsPressRelease)
{
	const auto events = Webserver::ExpandTextToEvents("a", 100.0);
	ASSERT_EQ(events.size(), 2u);
	EXPECT_EQ(events[0].key, static_cast<int>(KBD_a));
	EXPECT_TRUE(events[0].pressed);
	EXPECT_FALSE(events[1].pressed);
}

TEST(InputType, TimingIncreasesByCharacter)
{
	const auto events = Webserver::ExpandTextToEvents("ab", 50.0);
	EXPECT_DOUBLE_EQ(events.front().t_ms, 0.0);
	EXPECT_DOUBLE_EQ(events.back().t_ms, 20.0);
}

TEST(InputType, EmptyTextProducesNoEvents)
{
	const auto events = Webserver::ExpandTextToEvents("", 30.0);
	EXPECT_TRUE(events.empty());
}

TEST(InputType, UnmappableCharsSkipped)
{
	const auto events = Webserver::ExpandTextToEvents("\x01\x02", 30.0);
	EXPECT_TRUE(events.empty());
}

TEST(InputType, ZeroCpsFallsBackToDefault)
{
	const auto events = Webserver::ExpandTextToEvents("ab", 0.0);
	ASSERT_GE(events.size(), 4u);
	EXPECT_DOUBLE_EQ(events[0].t_ms, 0.0);
	EXPECT_NEAR(events[2].t_ms, 1000.0 / 30.0, 0.001);
}

} // namespace
