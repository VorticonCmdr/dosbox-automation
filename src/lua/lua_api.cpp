// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "lua/lua_api.h"

#include "lua/lua_coroutine.h"
#include "lua/lua_debug_log.h"
#include "lua/lua_guard.h"
#include "lua/lua_sandbox.h"
#include "lua/text_input.h"

#include "capture/capture.h"
#include "gui/osd/osd.h"

#include "dos/programs/mount_policy.h"
#include "dosbox.h"
#include "hardware/input/keyboard.h"
#include "hardware/input/mouse.h"
#include "hardware/memory.h"
#include "hardware/pic.h"
#include "ints/int10.h"
#include "misc/logging.h"
#include "webserver/guest_memory.h"
#include "webserver/input.h"
#include "webserver/webserver.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
}

#include <algorithm>
#include <array>
#include <cctype>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Lua {

static constexpr const char* CoroutineKey = "LuaCoroutine";
static constexpr const char* DebugLogKey  = "LuaDebugLog";

static LuaCoroutine* GetCoroutine(lua_State* L)
{
	lua_getfield(L, LUA_REGISTRYINDEX, CoroutineKey);
	auto* co = static_cast<LuaCoroutine*>(lua_touserdata(L, -1));
	lua_pop(L, 1);
	return co;
}

static DebugLog* GetDebugLog(lua_State* L)
{
	lua_getfield(L, LUA_REGISTRYINDEX, DebugLogKey);
	auto* dl = static_cast<DebugLog*>(lua_touserdata(L, -1));
	lua_pop(L, 1);
	return dl;
}

static uint64_t CurrentFrame(lua_State* L)
{
	auto* co = GetCoroutine(L);
	return co ? co->CurrentFrame() : 0;
}

// -- Key name map (shared with webserver/input.cpp) --
//
// KBD_NONE is not in it: it names no key, and the keyboard code exits
// the emulator when asked to press one it has no scan code for.

static const std::unordered_map<std::string, KBD_KEYS> key_name_map = {
        {           "KBD_1",            KBD_1},
        {           "KBD_2",            KBD_2},
        {           "KBD_3",            KBD_3},
        {           "KBD_4",            KBD_4},
        {           "KBD_5",            KBD_5},
        {           "KBD_6",            KBD_6},
        {           "KBD_7",            KBD_7},
        {           "KBD_8",            KBD_8},
        {           "KBD_9",            KBD_9},
        {           "KBD_0",            KBD_0},
        {           "KBD_q",            KBD_q},
        {           "KBD_w",            KBD_w},
        {           "KBD_e",            KBD_e},
        {           "KBD_r",            KBD_r},
        {           "KBD_t",            KBD_t},
        {           "KBD_y",            KBD_y},
        {           "KBD_u",            KBD_u},
        {           "KBD_i",            KBD_i},
        {           "KBD_o",            KBD_o},
        {           "KBD_p",            KBD_p},
        {           "KBD_a",            KBD_a},
        {           "KBD_s",            KBD_s},
        {           "KBD_d",            KBD_d},
        {           "KBD_f",            KBD_f},
        {           "KBD_g",            KBD_g},
        {           "KBD_h",            KBD_h},
        {           "KBD_j",            KBD_j},
        {           "KBD_k",            KBD_k},
        {           "KBD_l",            KBD_l},
        {           "KBD_z",            KBD_z},
        {           "KBD_x",            KBD_x},
        {           "KBD_c",            KBD_c},
        {           "KBD_v",            KBD_v},
        {           "KBD_b",            KBD_b},
        {           "KBD_n",            KBD_n},
        {           "KBD_m",            KBD_m},
        {          "KBD_f1",           KBD_f1},
        {          "KBD_f2",           KBD_f2},
        {          "KBD_f3",           KBD_f3},
        {          "KBD_f4",           KBD_f4},
        {          "KBD_f5",           KBD_f5},
        {          "KBD_f6",           KBD_f6},
        {          "KBD_f7",           KBD_f7},
        {          "KBD_f8",           KBD_f8},
        {          "KBD_f9",           KBD_f9},
        {         "KBD_f10",          KBD_f10},
        {         "KBD_f11",          KBD_f11},
        {         "KBD_f12",          KBD_f12},
        {         "KBD_esc",          KBD_esc},
        {         "KBD_tab",          KBD_tab},
        {   "KBD_backspace",    KBD_backspace},
        {       "KBD_enter",        KBD_enter},
        {       "KBD_space",        KBD_space},
        {     "KBD_leftalt",      KBD_leftalt},
        {    "KBD_rightalt",     KBD_rightalt},
        {    "KBD_leftctrl",     KBD_leftctrl},
        {   "KBD_rightctrl",    KBD_rightctrl},
        {     "KBD_leftgui",      KBD_leftgui},
        {    "KBD_rightgui",     KBD_rightgui},
        {   "KBD_leftshift",    KBD_leftshift},
        {  "KBD_rightshift",   KBD_rightshift},
        {    "KBD_capslock",     KBD_capslock},
        {  "KBD_scrolllock",   KBD_scrolllock},
        {     "KBD_numlock",      KBD_numlock},
        {       "KBD_grave",        KBD_grave},
        {       "KBD_minus",        KBD_minus},
        {      "KBD_equals",       KBD_equals},
        {   "KBD_backslash",    KBD_backslash},
        { "KBD_leftbracket",  KBD_leftbracket},
        {"KBD_rightbracket", KBD_rightbracket},
        {   "KBD_semicolon",    KBD_semicolon},
        {       "KBD_quote",        KBD_quote},
        {      "KBD_oem102",       KBD_oem102},
        {      "KBD_period",       KBD_period},
        {       "KBD_comma",        KBD_comma},
        {       "KBD_slash",        KBD_slash},
        {       "KBD_abnt1",        KBD_abnt1},
        { "KBD_printscreen",  KBD_printscreen},
        {       "KBD_pause",        KBD_pause},
        {      "KBD_insert",       KBD_insert},
        {        "KBD_home",         KBD_home},
        {      "KBD_pageup",       KBD_pageup},
        {      "KBD_delete",       KBD_delete},
        {         "KBD_end",          KBD_end},
        {    "KBD_pagedown",     KBD_pagedown},
        {        "KBD_left",         KBD_left},
        {          "KBD_up",           KBD_up},
        {        "KBD_down",         KBD_down},
        {       "KBD_right",        KBD_right},
        {         "KBD_kp1",          KBD_kp1},
        {         "KBD_kp2",          KBD_kp2},
        {         "KBD_kp3",          KBD_kp3},
        {         "KBD_kp4",          KBD_kp4},
        {         "KBD_kp5",          KBD_kp5},
        {         "KBD_kp6",          KBD_kp6},
        {         "KBD_kp7",          KBD_kp7},
        {         "KBD_kp8",          KBD_kp8},
        {         "KBD_kp9",          KBD_kp9},
        {         "KBD_kp0",          KBD_kp0},
        {    "KBD_kpdivide",     KBD_kpdivide},
        {  "KBD_kpmultiply",   KBD_kpmultiply},
        {     "KBD_kpminus",      KBD_kpminus},
        {      "KBD_kpplus",       KBD_kpplus},
        {     "KBD_kpenter",      KBD_kpenter},
        {    "KBD_kpperiod",     KBD_kpperiod},
};

static const std::unordered_map<std::string, MouseButtonId> button_name_map = {
        {  "left",   MouseButtonId::Left},
        { "right",  MouseButtonId::Right},
        {"middle", MouseButtonId::Middle},
};

// Longer than any name in key_name_map or button_name_map. A longer
// argument cannot name anything and is not worth copying for the lookup.
constexpr size_t MaxNameLen = 32;

// OsdManager cuts overlay text to 256 bytes itself. Cutting here as well
// keeps a multi-megabyte script string from being copied first.
constexpr size_t MaxOsdTextBytes = 256;

// The helpers below own every C++ object the API functions need. Lua is
// built as C, so luaL_error, lua_yield and any allocation failure leave a
// lua_CFunction by longjmp without running destructors. The functions
// called by Lua therefore keep only plain values in scope and do their
// argument checks and Lua allocations before or after a helper, never
// while one of its objects is alive.
//
// The helpers and the emulator calls can throw in turn (std::bad_alloc
// at the least), and an exception must not reach Lua's C frames either.
// Each function runs them inside RunGuarded (lua_guard.h), which turns
// an exception into a Lua error. Nothing inside a guarded section may
// call into Lua in a way that can raise.

static std::optional<KBD_KEYS> FindKey(const std::string_view name)
{
	if (name.size() > MaxNameLen) {
		return std::nullopt;
	}
	const auto it = key_name_map.find(std::string(name));
	if (it == key_name_map.end()) {
		return std::nullopt;
	}
	return it->second;
}

static std::optional<MouseButtonId> FindButton(const std::string_view name)
{
	if (name.size() > MaxNameLen) {
		return std::nullopt;
	}
	const auto it = button_name_map.find(std::string(name));
	if (it == button_name_map.end()) {
		return std::nullopt;
	}
	return it->second;
}

static void ShowCommand(const std::string_view label,
                        const std::string_view detail, const uint64_t frame)
{
	std::string command(label);
	command += detail.substr(0, MaxOsdTextBytes);
	OSD_ShowCommand(command, frame);
}

// Length for a "%.*s" trace argument.
static int TraceLength(const std::string_view text)
{
	return static_cast<int>(std::min(text.size(), DebugLog::MaxLineBytes));
}

// A running script never passes through the webserver's pre-routing
// handler - script/load and script/start are REST routes gated on the
// 'script' scope like any other, but once running, dosbox.* calls
// reach memory/input/capture directly on the emulation thread. Every
// function below that reaches guest state or captured output calls
// this first with the same scope an equivalent REST route would
// require (RequiredScopeFor in webserver.cpp), so 'script' alone is
// not a blanket grant of everything else. Host-only functions (osd,
// log, debugmsg, abort) are deliberately never gated - they never
// reach the guest or return guest data.
static void RequireScope(lua_State* L, const Webserver::TokenScope scope,
                         const char* fn_name)
{
	bool allowed = false;
	RunGuarded(L, fn_name, [&] { allowed = Webserver::ScopeAllowed(scope); });
	if (allowed) {
		return;
	}

	char scope_name[32] = {};
	{
		const auto name = Webserver::TokenScopeName(scope);
		name.copy(scope_name, sizeof(scope_name) - 1);
	}
	luaL_error(L, "%s: token lacks the '%s' scope", fn_name, scope_name);
}

// ================================================================
// Input functions
// ================================================================

// dosbox.key(name, pressed)
static int LuaKey(lua_State* L)
{
	RequireScope(L, Webserver::TokenScope::Input, "key");
	size_t name_len  = 0;
	const char* name = luaL_checklstring(L, 1, &name_len);
	luaL_checktype(L, 2, LUA_TBOOLEAN);
	const bool pressed = lua_toboolean(L, 2);

	const std::string_view name_view(name, name_len);
	std::optional<KBD_KEYS> key = {};
	RunGuarded(L, "key", [&] { key = FindKey(name_view); });
	if (!key) {
		return luaL_error(L, "unknown key name: %s", name);
	}

	const auto frame = CurrentFrame(L);
	auto* dl         = GetDebugLog(L);
	auto* co         = GetCoroutine(L);

	RunGuarded(L, "key", [&] {
		if (pressed) {
			ShowCommand("key: ", name_view, frame);
		}

		KEYBOARD_AddKey(*key, pressed);
		if (co) {
			co->NoteKey(*key, pressed);
		}

		if (dl && dl->IsOpen()) {
			dl->Trace(frame,
			          "dosbox.key(%s, %s)",
			          name,
			          pressed ? "true" : "false");
		}
	});

	return 0;
}

// Translates text and hands the strokes to the coroutine. Returns the
// number of strokes queued.
static size_t QueueTyping(LuaCoroutine& co, const std::string_view text,
                          const uint64_t frame, DebugLog* dl, int& skipped)
{
	ShowCommand("type: ", text, frame);

	if (dl && dl->IsOpen()) {
		dl->Trace(frame, "dosbox.type(\"%.*s\")", TraceLength(text), text.data());
	}

	auto translation = TranslateText(text);
	skipped          = translation.skipped;

	const auto queued = translation.strokes.size();
	if (queued > 0) {
		co.QueueTypeInput(std::move(translation.strokes), skipped);
	}
	return queued;
}

// dosbox.type(text) -> integer
// Async: queues paced keystrokes and yields. Keys drain across frames,
// gated on i8042 buffer headroom. Call wait_for_text after. Returns the
// number of characters that have no key on the US layout and were
// skipped.
static int LuaType(lua_State* L)
{
	RequireScope(L, Webserver::TokenScope::Input, "type");
	size_t text_len  = 0;
	const char* text = luaL_checklstring(L, 1, &text_len);

	// Same cap as /api/v1/input/type.
	if (text_len > Webserver::MaxTypedTextChars) {
		return luaL_error(L,
		                  "type: text too long (%I bytes, limit %I)",
		                  static_cast<lua_Integer>(text_len),
		                  static_cast<lua_Integer>(
		                          Webserver::MaxTypedTextChars));
	}

	auto* co = GetCoroutine(L);
	if (!co) {
		return luaL_error(L, "type: no coroutine context");
	}
	if (const auto* refusal = co->YieldRefusal(L)) {
		return luaL_error(L, "type: %s", refusal);
	}

	auto* dl      = GetDebugLog(L);
	int skipped   = 0;
	size_t queued = 0;
	RunGuarded(L, "type", [&] {
		queued = QueueTyping(*co,
		                     std::string_view(text, text_len),
		                     co->CurrentFrame(),
		                     dl,
		                     skipped);
	});

	// Nothing mappable to send: return without yielding so an empty or
	// all-unsupported string is a no-op rather than a stalled wait.
	if (queued == 0) {
		lua_pushinteger(L, skipped);
		return 1;
	}

	// The coroutine resumes this call with the skipped count as result.
	return lua_yield(L, 0);
}

// dosbox.mouse_move(dx, dy)
static int LuaMouseMove(lua_State* L)
{
	RequireScope(L, Webserver::TokenScope::Input, "mouse_move");
	const auto dx = luaL_checknumber(L, 1);
	const auto dy = luaL_checknumber(L, 2);

	// Same bound as relative moves in /api/v1/input/sequence. The
	// comparisons are false for NaN, which rejects it as well.
	const auto in_range = [](const lua_Number delta) {
		return delta >= -Webserver::MaxMouseDelta &&
		       delta <= Webserver::MaxMouseDelta;
	};
	if (!in_range(dx) || !in_range(dy)) {
		return luaL_error(L,
		                  "mouse_move: dx and dy must be numbers within +-%d",
		                  static_cast<int>(Webserver::MaxMouseDelta));
	}

	const auto frame = CurrentFrame(L);
	auto* dl         = GetDebugLog(L);

	RunGuarded(L, "mouse_move", [&] {
		MOUSE_InjectMoved(static_cast<float>(dx), static_cast<float>(dy));

		if (dl && dl->IsOpen()) {
			dl->Trace(frame, "dosbox.mouse_move(%.1f, %.1f)", dx, dy);
		}
	});

	return 0;
}

// dosbox.mouse_click(button)
static int LuaMouseClick(lua_State* L)
{
	RequireScope(L, Webserver::TokenScope::Input, "mouse_click");
	size_t name_len  = 0;
	const char* name = luaL_checklstring(L, 1, &name_len);

	std::optional<MouseButtonId> button = {};
	RunGuarded(L, "mouse_click", [&] {
		button = FindButton(std::string_view(name, name_len));
	});
	if (!button) {
		return luaL_error(L, "unknown mouse button: %s", name);
	}

	const auto frame = CurrentFrame(L);
	auto* dl         = GetDebugLog(L);

	RunGuarded(L, "mouse_click", [&] {
		MOUSE_InjectButton(*button, true);
		MOUSE_InjectButton(*button, false);

		if (dl && dl->IsOpen()) {
			dl->Trace(frame, "dosbox.mouse_click(%s)", name);
		}
	});

	return 0;
}

// ================================================================
// Memory functions
// ================================================================

// A real-mode address part. Anything outside 16 bits is a script bug;
// wrapping it silently would read or write some other address.
static uint16_t CheckAddressPart(lua_State* L, const int idx, const char* what)
{
	const auto value = luaL_checkinteger(L, idx);
	if (value < 0 || value > 0xFFFF) {
		luaL_error(L, "%s out of range: %I (must be 0..65535)", what, value);
	}
	return static_cast<uint16_t>(value);
}

static uint32_t ResolveAddress(lua_State* L, int seg_idx, int off_idx)
{
	const auto seg = CheckAddressPart(L, seg_idx, "segment");
	const auto off = CheckAddressPart(L, off_idx, "offset");
	return PhysicalMake(seg, off);
}

// Raised when the range is inside emulated memory but the guest's page
// tables do not map it. Call with no C++ object that needs its destructor
// still alive: luaL_error does not return.
static int RaisePageNotPresent(lua_State* L, const char* function_name,
                               uint32_t addr, size_t len)
{
	// lua_pushfstring has no %x; %I takes a lua_Integer.
	return luaL_error(L,
	                  "%s: page not present: address %I, length %I",
	                  function_name,
	                  static_cast<lua_Integer>(addr),
	                  static_cast<lua_Integer>(len));
}

static void ValidateMemRange(lua_State* L, uint32_t addr, size_t len)
{
	const uint64_t mem_total = static_cast<uint64_t>(MEM_TotalPages()) *
	                           MemPageSize;
	const uint64_t end       = static_cast<uint64_t>(addr) + len;
	if (end > mem_total) {
		luaL_error(L,
		           "memory access out of range: address %I, length %I",
		           static_cast<lua_Integer>(addr),
		           static_cast<lua_Integer>(len));
	}
}

// dosbox.mem_read(seg, off, len) -> string
static int LuaMemRead(lua_State* L)
{
	RequireScope(L, Webserver::TokenScope::Read, "mem_read");
	const auto addr      = ResolveAddress(L, 1, 2);
	const auto requested = luaL_checkinteger(L, 3);

	if (requested < 1 || requested > 1024 * 1024) {
		return luaL_error(L, "mem_read: length must be 1..1048576");
	}
	const auto len = static_cast<size_t>(requested);

	ValidateMemRange(L, addr, len);

	// The guard has charged the arguments; the bytes read come on top.
	ChargeWork(L, static_cast<int64_t>(len) / Sandbox::BytesPerUnit);

	const auto seg   = static_cast<int>(lua_tointeger(L, 1));
	const auto off   = static_cast<int>(lua_tointeger(L, 2));
	const auto frame = CurrentFrame(L);
	auto* dl         = GetDebugLog(L);

	// Read straight into a Lua buffer rather than a std::string, so
	// nothing with a destructor is alive if the error below is raised.
	luaL_Buffer buffer;
	char* dest = luaL_buffinitsize(L, &buffer, len);

	bool mapped = false;
	RunGuarded(L, "mem_read", [&] {
		mapped = Webserver::GuestMemory::Read(
		        addr,
		        std::span<uint8_t>(reinterpret_cast<uint8_t*>(dest), len));

		if (mapped && dl && dl->IsOpen()) {
			dl->Trace(frame,
			          "dosbox.mem_read(0x%04x, 0x%04x, %d)",
			          seg,
			          off,
			          static_cast<int>(len));
		}
	});
	if (!mapped) {
		return RaisePageNotPresent(L, "mem_read", addr, len);
	}
	luaL_pushresultsize(&buffer, len);

	return 1;
}

// dosbox.mem_write(seg, off, data)
static int LuaMemWrite(lua_State* L)
{
	RequireScope(L, Webserver::TokenScope::Write, "mem_write");
	const auto addr  = ResolveAddress(L, 1, 2);
	size_t len       = 0;
	const char* data = luaL_checklstring(L, 3, &len);

	if (len == 0 || len > 1024 * 1024) {
		return luaL_error(L, "mem_write: data must be 1..1048576 bytes");
	}

	ValidateMemRange(L, addr, len);

	const auto seg   = static_cast<int>(lua_tointeger(L, 1));
	const auto off   = static_cast<int>(lua_tointeger(L, 2));
	const auto frame = CurrentFrame(L);
	auto* dl         = GetDebugLog(L);

	bool mapped = false;
	RunGuarded(L, "mem_write", [&] {
		mapped = Webserver::GuestMemory::Write(addr,
		                                       std::string_view(data, len));

		if (mapped && dl && dl->IsOpen()) {
			dl->Trace(frame,
			          "dosbox.mem_write(0x%04x, 0x%04x, %d bytes)",
			          seg,
			          off,
			          static_cast<int>(len));
		}
	});
	if (!mapped) {
		return RaisePageNotPresent(L, "mem_write", addr, len);
	}

	return 0;
}

// dosbox.mem_read_byte(seg, off) -> integer
static int LuaMemReadByte(lua_State* L)
{
	RequireScope(L, Webserver::TokenScope::Read, "mem_read_byte");
	const auto addr = ResolveAddress(L, 1, 2);
	ValidateMemRange(L, addr, 1);
	std::optional<uint8_t> value = {};
	RunGuarded(L, "mem_read_byte", [&] {
		value = Webserver::GuestMemory::ReadByte(addr);
	});
	if (!value) {
		return RaisePageNotPresent(L, "mem_read_byte", addr, 1);
	}
	lua_pushinteger(L, *value);
	return 1;
}

// dosbox.mem_read_word(seg, off) -> integer
static int LuaMemReadWord(lua_State* L)
{
	RequireScope(L, Webserver::TokenScope::Read, "mem_read_word");
	const auto addr = ResolveAddress(L, 1, 2);
	ValidateMemRange(L, addr, 2);
	std::optional<uint16_t> value = {};
	RunGuarded(L, "mem_read_word", [&] {
		value = Webserver::GuestMemory::ReadWord(addr);
	});
	if (!value) {
		return RaisePageNotPresent(L, "mem_read_word", addr, 2);
	}
	lua_pushinteger(L, *value);
	return 1;
}

// ================================================================
// Screen reading
// ================================================================

static bool IsTextMode()
{
	return INT10_IsTextMode(*CurMode);
}

// Text memory is a 32 KB window at pstart (B800:0000, or B000:0000 for
// monochrome modes). Every page of every text mode lies inside it.
constexpr uint32_t TextBufferBytes = 0x8000;

TextGeometry ClampTextGeometry(const int columns, const int rows)
{
	return {std::clamp(columns, 0, MaxTextColumns),
	        std::clamp(rows, 0, MaxTextRows)};
}

// Writes the visible page as rows of characters, each followed by '\n',
// and returns the number of bytes written. Zero means there is no text
// to report: a graphics mode, an unmapped buffer, or BIOS data that
// places the page outside text memory.
//
// The column count, row count, page number and page size all come from
// the BIOS data area, which the guest can write at will. They are
// clamped and checked here so the read never leaves the text buffer.
static size_t ReadScreenTextInto(const std::span<char, MaxScreenTextBytes> out,
                                 TextGeometry& geometry)
{
	geometry = {};

	if (!IsTextMode()) {
		return 0;
	}

	// Live BIOS data area, not mode-table defaults: the guest can flip
	// display page or change column count at runtime.
	// Mirrors ReadCharAttr M_TEXT case (src/ints/int10_char.cpp).
	//
	// Not real_readw(): despite the name it goes through the paged
	// accessors and can fault the guest like any other linear read.
	const uint32_t bios_data = PhysicalMake(BIOSMEM_SEG, 0);
	const auto cols_raw = Webserver::GuestMemory::ReadWord(bios_data +
	                                                       BIOSMEM_NB_COLS);
	const auto rows_raw = Webserver::GuestMemory::ReadByte(bios_data +
	                                                       BIOSMEM_NB_ROWS);
	const auto page = Webserver::GuestMemory::ReadByte(bios_data +
	                                                   BIOSMEM_CURRENT_PAGE);
	const auto page_size = Webserver::GuestMemory::ReadWord(
	        bios_data + BIOSMEM_PAGE_SIZE);
	if (!cols_raw || !rows_raw || !page || !page_size) {
		return 0;
	}

	// Row count as INT10_GetTextRows() (src/ints/int10_char.cpp) has it:
	// the BIOS only keeps one from EGA on. The mode table's theight
	// stays at 25 when a program switches to 43 or 50 lines.
	const int rows_live = is_machine_ega_or_better() ? *rows_raw + 1 : 25;

	const auto clamped = ClampTextGeometry(*cols_raw, rows_live);
	const auto cols    = static_cast<size_t>(clamped.columns);
	const auto rows    = static_cast<size_t>(clamped.rows);
	if (cols == 0 || rows == 0) {
		return 0;
	}

	const auto cell_bytes  = cols * rows * 2;
	const auto page_offset = static_cast<uint64_t>(*page) * *page_size;
	if (page_offset + cell_bytes > TextBufferBytes) {
		return 0;
	}

	// Character/attribute pairs, fetched in one go. The text buffer is a
	// linear address like any other: a guest with paging on can leave it
	// unmapped, and then there is no text to report.
	std::array<uint8_t, static_cast<size_t>(MaxTextColumns) * MaxTextRows * 2> cells = {};
	const PhysPt page_base = CurMode->pstart + static_cast<uint32_t>(page_offset);
	if (!Webserver::GuestMemory::Read(page_base,
	                                  std::span<uint8_t>(cells.data(),
	                                                     cell_bytes))) {
		return 0;
	}

	size_t written = 0;
	for (size_t row = 0; row < rows; ++row) {
		for (size_t col = 0; col < cols; ++col) {
			out[written++] = static_cast<char>(
			        cells[(row * cols + col) * 2]);
		}
		out[written++] = '\n';
	}

	geometry = clamped;
	return written;
}

TextScreen ReadTextScreen()
{
	std::array<char, MaxScreenTextBytes> buffer = {};

	TextScreen screen;
	const auto length = ReadScreenTextInto(buffer, screen.geometry);
	screen.text.assign(buffer.data(), length);
	return screen;
}

std::string ReadScreenText()
{
	return ReadTextScreen().text;
}

// dosbox.emulated_time_ms() -> number
//
// The emulated clock, in milliseconds since the machine started. It is
// the scheduler's own time, so it stands still while the guest is paused
// and does not follow the host's clock. Reading it schedules nothing and
// costs the guest no cycles.
static int LuaEmulatedTimeMs(lua_State* L)
{
	lua_pushnumber(L, PIC_FullIndex());
	return 1;
}

// dosbox.screen_text() -> string
static int LuaScreenText(lua_State* L)
{
	RequireScope(L, Webserver::TokenScope::Media, "screen_text");

	// Straight into a Lua buffer: a std::string here would be alive
	// while lua_pushlstring allocates, and leak if that raises.
	luaL_Buffer buffer;
	char* dest = luaL_buffinitsize(L, &buffer, MaxScreenTextBytes);

	const auto frame = CurrentFrame(L);
	auto* dl         = GetDebugLog(L);

	size_t length = 0;
	RunGuarded(L, "screen_text", [&] {
		TextGeometry geometry = {};
		length = ReadScreenTextInto(std::span<char, MaxScreenTextBytes>(
		                                    dest, MaxScreenTextBytes),
		                            geometry);

		if (dl && dl->IsOpen()) {
			dl->Trace(frame,
			          "dosbox.screen_text() -> %d bytes",
			          static_cast<int>(length));
		}
	});
	luaL_pushresultsize(&buffer, length);

	return 1;
}

static char LowerChar(const char c)
{
	return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
}

bool MatchSubstring(const std::string& haystack, const std::string& needle,
                    bool ignorecase)
{
	if (ignorecase) {
		auto lower_haystack = haystack;
		auto lower_needle   = needle;
		std::transform(lower_haystack.begin(),
		               lower_haystack.end(),
		               lower_haystack.begin(),
		               LowerChar);
		std::transform(lower_needle.begin(),
		               lower_needle.end(),
		               lower_needle.begin(),
		               LowerChar);
		return lower_haystack.find(lower_needle) != std::string::npos;
	}
	return haystack.find(needle) != std::string::npos;
}

// Whether pattern occurs in the current screen text. Works on the stack
// only.
static bool ScreenContains(const std::string_view pattern, const bool ignorecase)
{
	if (pattern.size() > MaxScreenTextBytes) {
		return false;
	}

	std::array<char, MaxScreenTextBytes> text = {};
	TextGeometry geometry                     = {};
	const auto length = ReadScreenTextInto(text, geometry);

	if (!ignorecase) {
		return std::string_view(text.data(), length).find(pattern) !=
		       std::string_view::npos;
	}

	std::array<char, MaxScreenTextBytes> needle = {};
	std::transform(pattern.begin(), pattern.end(), needle.begin(), LowerChar);
	std::transform(text.data(), text.data() + length, text.data(), LowerChar);

	return std::string_view(text.data(), length)
	               .find(std::string_view(needle.data(), pattern.size())) !=
	       std::string_view::npos;
}

// The pattern argument of screen_match and wait_for_text. A pattern
// longer than a full screen can never match, so it is an error instead
// of a wait that runs into its timeout.
static std::string_view CheckScreenPattern(lua_State* L, const int idx,
                                           const char* fn_name)
{
	size_t len       = 0;
	const char* text = luaL_checklstring(L, idx, &len);
	if (len > MaxScreenTextBytes) {
		luaL_error(L,
		           "%s: pattern longer than the screen (%I bytes, limit %I)",
		           fn_name,
		           static_cast<lua_Integer>(len),
		           static_cast<lua_Integer>(MaxScreenTextBytes));
	}
	return {text, len};
}

// The optional {ignorecase=true} table at idx.
static bool OptIgnoreCase(lua_State* L, const int idx)
{
	bool ignorecase = false;
	if (lua_istable(L, idx)) {
		lua_getfield(L, idx, "ignorecase");
		if (lua_isboolean(L, -1)) {
			ignorecase = lua_toboolean(L, -1);
		}
		lua_pop(L, 1);
	}
	return ignorecase;
}

// dosbox.screen_match(pattern [, {ignorecase=true}]) -> bool
static int LuaScreenMatch(lua_State* L)
{
	RequireScope(L, Webserver::TokenScope::Media, "screen_match");
	const auto pattern    = CheckScreenPattern(L, 1, "screen_match");
	const bool ignorecase = OptIgnoreCase(L, 2);

	const auto frame = CurrentFrame(L);
	auto* dl         = GetDebugLog(L);

	bool match = false;
	RunGuarded(L, "screen_match", [&] {
		match = ScreenContains(pattern, ignorecase);

		if (dl && dl->IsOpen()) {
			dl->Trace(frame,
			          "dosbox.screen_match('%.*s'%s) -> %s",
			          TraceLength(pattern),
			          pattern.data(),
			          ignorecase ? ", ignorecase" : "",
			          match ? "true" : "false");
		}
	});
	lua_pushboolean(L, match);

	return 1;
}

// dosbox.is_text_mode() -> bool
static int LuaIsTextMode(lua_State* L)
{
	RequireScope(L, Webserver::TokenScope::Media, "is_text_mode");
	const auto frame = CurrentFrame(L);
	auto* dl         = GetDebugLog(L);

	bool text_mode = false;
	RunGuarded(L, "is_text_mode", [&] {
		text_mode = IsTextMode();

		if (dl && dl->IsOpen()) {
			dl->Trace(frame,
			          "dosbox.is_text_mode() -> %s",
			          text_mode ? "true" : "false");
		}
	});
	lua_pushboolean(L, text_mode);

	return 1;
}

// Persistent overlay - stays until the wait resolves or the script
// stops (LuaCoroutine clears it) rather than expiring after 90 frames.
static void ShowWaitOverlay(const std::string_view pattern)
{
	OSD::TextOverlay overlay;
	overlay.text = "wait: ";
	overlay.text += pattern.substr(0, MaxOsdTextBytes);
	overlay.color    = OSD::ColorGreen();
	overlay.position = OSD::Position::TopLeft;
	overlay.size     = OSD::FontSize::Medium;
	overlay.tag      = "lua-cmd";
	OSD::OsdManager::Instance().ShowText(std::move(overlay));
}

// dosbox.wait_for_text(pattern, timeout [, {ignorecase=true}])
// Yields until pattern appears or timeout (in frames) expires.
// Returns true if found, false on timeout.
static int LuaWaitForText(lua_State* L)
{
	RequireScope(L, Webserver::TokenScope::Media, "wait_for_text");
	const auto pattern = CheckScreenPattern(L, 1, "wait_for_text");
	const auto timeout = static_cast<int64_t>(luaL_checkinteger(L, 2));
	if (timeout < 0) {
		return luaL_error(L, "wait_for_text: timeout must be non-negative");
	}
	const bool ignorecase = OptIgnoreCase(L, 3);

	// Checked before looking at the screen, so a call from a place that
	// cannot wait fails every time and not only when the text is absent.
	auto* co = GetCoroutine(L);
	if (!co) {
		return luaL_error(L, "wait_for_text: no coroutine context");
	}
	if (const auto* refusal = co->YieldRefusal(L)) {
		return luaL_error(L, "wait_for_text: %s", refusal);
	}

	const auto frame = co->CurrentFrame();
	auto* dl         = GetDebugLog(L);

	bool found = false;
	RunGuarded(L, "wait_for_text", [&] {
		if (dl && dl->IsOpen()) {
			dl->Trace(frame,
			          "dosbox.wait_for_text('%.*s', %lld%s)",
			          TraceLength(pattern),
			          pattern.data(),
			          static_cast<long long>(timeout),
			          ignorecase ? ", ignorecase" : "");
		}

		found = ScreenContains(pattern, ignorecase);

		if (found && dl && dl->IsOpen()) {
			dl->Trace(frame, "dosbox.wait_for_text -> true (immediate)");
		}
	});
	if (found) {
		lua_pushboolean(L, true);
		return 1;
	}

	// From here the yield cannot fail, so the overlay and the wait state
	// are only ever set for a wait the host will resolve. The overlay
	// comes first because it can be taken back: SetWaitForText changes
	// nothing when it throws, and the overlay is removed again then.
	RunGuarded(L, "wait_for_text", [&] { ShowWaitOverlay(pattern); });

	const auto failure = Guarded([&] {
		co->SetWaitForText(pattern,
		                   ignorecase,
		                   frame + static_cast<uint64_t>(timeout));
	});
	if (failure.failed) {
		RunGuarded(L, "wait_for_text", [] { OSD_ClearCommand(); });
		return RaiseHostFailure(L, "wait_for_text", failure);
	}

	return lua_yield(L, 0);
}

// ================================================================
// Drive management
// ================================================================

// dosbox.mount_lock()
static int LuaMountLock(lua_State* L)
{
	RequireScope(L, Webserver::TokenScope::Control, "mount_lock");
	const auto frame = CurrentFrame(L);
	auto* dl         = GetDebugLog(L);

	RunGuarded(L, "mount_lock", [&] {
		MountPolicy::Lock();

		if (dl && dl->IsOpen()) {
			dl->Trace(frame, "dosbox.mount_lock()");
		}
	});

	return 0;
}

// ================================================================
// OSD
// ================================================================

static OSD::Color ParseColor(const std::string_view name)
{
	if (name == "green") {
		return OSD::ColorGreen();
	}
	if (name == "yellow") {
		return OSD::ColorYellow();
	}
	if (name == "red") {
		return OSD::ColorRed();
	}
	if (name == "cyan") {
		return OSD::ColorCyan();
	}
	return OSD::ColorWhite();
}

// What dosbox.osd() was asked to show, as plain values. Filled from the
// Lua arguments first; the overlay itself is built afterwards.
struct OsdRequest {
	OSD::Color color       = OSD::ColorGreen();
	OSD::Position position = OSD::Position::BottomCenter;
	OSD::FontSize size     = OSD::FontSize::Medium;
	int custom_x           = 0;
	int custom_y           = 0;
	int64_t expire_frame   = -1;
};

static void ShowOsd(const OsdRequest& request, const std::string_view text)
{
	OSD::TextOverlay overlay;
	overlay.text         = text.substr(0, MaxOsdTextBytes);
	overlay.tag          = ScriptOsdTag;
	overlay.color        = request.color;
	overlay.position     = request.position;
	overlay.size         = request.size;
	overlay.custom_x     = request.custom_x;
	overlay.custom_y     = request.custom_y;
	overlay.expire_frame = request.expire_frame;
	OSD::OsdManager::Instance().ShowText(std::move(overlay));
}

// The string at the top of the stack; valid until it is popped.
static std::string_view StringAtTop(lua_State* L)
{
	size_t len       = 0;
	const char* text = lua_tolstring(L, -1, &len);
	return {text, len};
}

static int ToScreenCoordinate(const lua_Integer value)
{
	constexpr lua_Integer Limit = 32767;
	return static_cast<int>(std::clamp<lua_Integer>(value, -Limit, Limit));
}

static void ReadOsdOptions(lua_State* L, const int idx, OsdRequest& request)
{
	lua_getfield(L, idx, "color");
	if (lua_isstring(L, -1)) {
		request.color = ParseColor(StringAtTop(L));
	}
	lua_pop(L, 1);

	lua_getfield(L, idx, "size");
	if (lua_isstring(L, -1)) {
		const auto size = StringAtTop(L);
		if (size == "small") {
			request.size = OSD::FontSize::Small;
		} else if (size == "large") {
			request.size = OSD::FontSize::Large;
		}
	}
	lua_pop(L, 1);

	lua_getfield(L, idx, "x");
	if (lua_isinteger(L, -1)) {
		request.custom_x = ToScreenCoordinate(lua_tointeger(L, -1));
		request.position = OSD::Position::Custom;
	}
	lua_pop(L, 1);

	lua_getfield(L, idx, "y");
	if (lua_isinteger(L, -1)) {
		request.custom_y = ToScreenCoordinate(lua_tointeger(L, -1));
		request.position = OSD::Position::Custom;
	} else if (lua_isstring(L, -1)) {
		const auto position = StringAtTop(L);
		if (position == "bottom") {
			request.position = OSD::Position::BottomCenter;
		} else if (position == "top") {
			request.position = OSD::Position::TopLeft;
		}
	}
	lua_pop(L, 1);

	lua_getfield(L, idx, "duration");
	if (lua_isinteger(L, -1)) {
		// Bounded so the sum with the frame counter cannot overflow.
		constexpr lua_Integer MaxDurationFrames = 1'000'000'000;
		const auto frames                       = lua_tointeger(L, -1);
		if (frames > 0) {
			request.expire_frame = static_cast<int64_t>(CurrentFrame(L)) +
			                       std::min(frames, MaxDurationFrames);
		}
	}
	lua_pop(L, 1);
}

// dosbox.osd(text [, opts])
static int LuaOsd(lua_State* L)
{
	size_t text_len  = 0;
	const char* text = luaL_checklstring(L, 1, &text_len);
	const std::string_view text_view(text, text_len);

	OsdRequest request = {};
	if (lua_istable(L, 2)) {
		ReadOsdOptions(L, 2, request);
	}

	const auto frame = CurrentFrame(L);
	auto* dl         = GetDebugLog(L);
	auto* co         = GetCoroutine(L);

	RunGuarded(L, "osd", [&] {
		ShowOsd(request, text_view);
		if (co) {
			co->NoteOsd(request.expire_frame < 0);
		}

		if (dl && dl->IsOpen()) {
			dl->Trace(frame,
			          "dosbox.osd(\"%.*s\")",
			          TraceLength(text_view),
			          text);
		}
	});

	return 0;
}

// dosbox.osd_clear()
static int LuaOsdClear(lua_State* L)
{
	const auto frame = CurrentFrame(L);
	auto* dl         = GetDebugLog(L);
	auto* co         = GetCoroutine(L);

	RunGuarded(L, "osd_clear", [&] {
		OSD::OsdManager::Instance().ClearByTag(ScriptOsdTag);
		if (co) {
			co->NoteOsd(false);
		}

		if (dl && dl->IsOpen()) {
			dl->Trace(frame, "dosbox.osd_clear()");
		}
	});

	return 0;
}

// ================================================================
// Logging
// ================================================================

// A script could otherwise write megabytes per call into the host log,
// or use newlines to make its output look like lines from elsewhere.
constexpr size_t MaxLogMessageBytes = 1024;

static void LogScriptMessage(const std::string_view msg)
{
	const bool cut  = msg.size() > MaxLogMessageBytes;
	const auto text = EscapeControlChars(msg.substr(0, MaxLogMessageBytes));
	LOG_MSG("LUA: %s%s", text.c_str(), cut ? "... (truncated)" : "");
}

// dosbox.log(msg)
static int LuaLog(lua_State* L)
{
	size_t msg_len  = 0;
	const char* msg = luaL_checklstring(L, 1, &msg_len);
	const std::string_view msg_view(msg, msg_len);

	const auto frame = CurrentFrame(L);
	auto* dl         = GetDebugLog(L);

	RunGuarded(L, "log", [&] {
		LogScriptMessage(msg_view);

		if (dl && dl->IsOpen()) {
			dl->Trace(frame,
			          "dosbox.log(\"%.*s\")",
			          TraceLength(msg_view),
			          msg);
		}
	});

	return 0;
}

// print(...)
int LuaPrint(lua_State* L)
{
	// One byte more than a log line holds, so the logger can tell
	// that the text was cut.
	std::array<char, MaxLogMessageBytes + 1> text = {};
	size_t used                                   = 0;

	const int count = lua_gettop(L);
	for (int i = 1; i <= count && used < text.size(); ++i) {
		if (i > 1) {
			text[used++] = '\t';
		}
		// Not copied as a whole: an argument can be megabytes long.
		size_t len        = 0;
		const char* piece = luaL_tolstring(L, i, &len);
		const auto taken  = std::min(len, text.size() - used);
		std::copy_n(piece, taken, text.data() + used);
		used += taken;
		lua_pop(L, 1);
	}
	const std::string_view msg_view(text.data(), used);

	const auto frame = CurrentFrame(L);
	auto* dl         = GetDebugLog(L);

	RunGuarded(L, "print", [&] {
		LogScriptMessage(msg_view);

		if (dl && dl->IsOpen()) {
			dl->Trace(frame,
			          "print(\"%.*s\")",
			          TraceLength(msg_view),
			          msg_view.data());
		}
	});

	return 0;
}

// dosbox.debugmsg(msg)
static int LuaDebugMsg(lua_State* L)
{
	size_t msg_len  = 0;
	const char* msg = luaL_checklstring(L, 1, &msg_len);

	const auto frame = CurrentFrame(L);
	auto* dl         = GetDebugLog(L);
	RunGuarded(L, "debugmsg", [&] {
		if (dl && dl->IsOpen()) {
			dl->TraceMessage(frame, std::string_view(msg, msg_len));
		}
	});

	return 0;
}

// dosbox.abort(msg)
static int LuaAbort(lua_State* L)
{
	const char* msg = luaL_checkstring(L, 1);

	const auto frame = CurrentFrame(L);
	auto* dl         = GetDebugLog(L);

	RunGuarded(L, "abort", [&] {
		if (dl && dl->IsOpen()) {
			dl->Trace(frame, "dosbox.abort(\"%s\")", msg);
		}
	});

	return luaL_error(L, "%s", msg);
}

// ================================================================
// Capture
// ================================================================

// dosbox.capture_start([mode]) - start ZMBV video recording; mode is
// "raw" (default, native-resolution framebuffer) or "rendered"
// (post-shader output as shown on screen)
static int LuaCaptureStart(lua_State* L)
{
	RequireScope(L, Webserver::TokenScope::Media, "capture_start");

	size_t mode_len      = 0;
	const char* mode_str = luaL_optlstring(L, 1, "raw", &mode_len);
	const std::string_view mode_name(mode_str, mode_len);

	auto mode = VideoCaptureMode::Raw;
	if (mode_name == "rendered") {
		mode = VideoCaptureMode::Rendered;
	} else if (mode_name != "raw") {
		return luaL_error(L, "capture_start: mode must be 'raw' or 'rendered'");
	}

	const auto frame = CurrentFrame(L);
	auto* dl         = GetDebugLog(L);

	RunGuarded(L, "capture_start", [&] {
		ShowCommand("capture_start", {}, frame);
		CAPTURE_StartVideoCapture(mode);

		if (dl && dl->IsOpen()) {
			dl->Trace(frame, "dosbox.capture_start(\"%s\")", mode_str);
		}
	});
	return 0;
}

// dosbox.capture_stop() - stop ZMBV video recording
static int LuaCaptureStop(lua_State* L)
{
	RequireScope(L, Webserver::TokenScope::Media, "capture_stop");

	const auto frame = CurrentFrame(L);
	auto* dl         = GetDebugLog(L);

	RunGuarded(L, "capture_stop", [&] {
		ShowCommand("capture_stop", {}, frame);
		CAPTURE_StopVideoCapture();

		if (dl && dl->IsOpen()) {
			dl->Trace(frame, "dosbox.capture_stop()");
		}
	});
	return 0;
}

// ================================================================
// Registration
// ================================================================

// Allocates in the Lua state and can raise; LuaCoroutine::StartThread
// calls it inside a protected call.
void RegisterDosboxApi(lua_State* L, LuaCoroutine*, DebugLog* debug_log)
{
	// Store pointers for the C callbacks.
	lua_pushlightuserdata(L, debug_log);
	lua_setfield(L, LUA_REGISTRYINDEX, DebugLogKey);

	// The dosbox table must already exist (created by
	// LuaCoroutine::StartThread).
	lua_getglobal(L, "dosbox");
	if (!lua_istable(L, -1)) {
		lua_pop(L, 1);
		return;
	}

	const luaL_Reg functions[] = {
	        {             "key",            LuaKey},
	        {            "type",           LuaType},
	        {      "mouse_move",      LuaMouseMove},
	        {     "mouse_click",     LuaMouseClick},
	        {        "mem_read",        LuaMemRead},
	        {       "mem_write",       LuaMemWrite},
	        {   "mem_read_byte",    LuaMemReadByte},
	        {   "mem_read_word",    LuaMemReadWord},
	        {     "screen_text",     LuaScreenText},
	        {"emulated_time_ms", LuaEmulatedTimeMs},
	        {    "screen_match",    LuaScreenMatch},
	        {   "wait_for_text",    LuaWaitForText},
	        {    "is_text_mode",     LuaIsTextMode},
	        {      "mount_lock",      LuaMountLock},
	        {             "osd",            LuaOsd},
	        {       "osd_clear",       LuaOsdClear},
	        {   "capture_start",   LuaCaptureStart},
	        {    "capture_stop",    LuaCaptureStop},
	        {             "log",            LuaLog},
	        {        "debugmsg",       LuaDebugMsg},
	        {           "abort",          LuaAbort},
	};
	for (const auto& [name, function] : functions) {
		PushGuardedFunction(L, function);
		lua_setfield(L, -2, name);
	}

	lua_newtable(L);
	lua_setfield(L, -2, "output");

	lua_pop(L, 1); // pop dosbox table
}

} // namespace Lua
