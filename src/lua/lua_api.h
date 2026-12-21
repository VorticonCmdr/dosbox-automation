// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#ifndef DOSBOX_LUA_API_H
#define DOSBOX_LUA_API_H

#include <cstddef>
#include <string>

struct lua_State;

namespace Lua {

class LuaCoroutine;
class DebugLog;

// Registers all dosbox.* API functions into the Lua state. Allocates in
// the state and raises a Lua error when that fails, so it has to run
// inside a protected call: LuaCoroutine::StartThread calls it after the
// dosbox table and coroutine context are set up.
void RegisterDosboxApi(lua_State* L, LuaCoroutine* coroutine, DebugLog* debug_log);

// Tag of the overlay dosbox.osd shows. There is one at a time.
inline constexpr const char* ScriptOsdTag = "lua-osd";

// The script's print(): its arguments as text, joined by tabs, written
// where dosbox.log writes, with the same length cap and escaping.
int LuaPrint(lua_State* L);

// Bounds for reading the text screen. The column and row counts come
// from the BIOS data area, which the guest controls, so they are clamped
// to the largest text mode there is (132 columns, 60 rows) before use.
// Anyone reporting a text geometry next to the text must clamp the same
// way, or the numbers will not describe the text.
inline constexpr int MaxTextColumns = 132;
inline constexpr int MaxTextRows    = 60;

// Every row is followed by a newline.
inline constexpr size_t MaxScreenTextBytes = static_cast<size_t>(MaxTextColumns + 1) *
                                             MaxTextRows;

struct TextGeometry {
	int columns = 0;
	int rows    = 0;
};

TextGeometry ClampTextGeometry(int columns, int rows);

struct TextScreen {
	// Zero by zero when there is no text to report.
	TextGeometry geometry = {};
	std::string text      = {};
};

// Read the visible text page with the geometry it was read at: the live
// BIOS column count and row count (43 and 50 line modes included). Empty
// outside text modes, when the buffer is not mapped, and when the BIOS
// data places the page outside text memory.
TextScreen ReadTextScreen();

// The text of ReadTextScreen(). Works for VGA, CGA, Hercules, and Tandy
// text modes.
std::string ReadScreenText();

// Substring match with optional case-insensitive mode.
bool MatchSubstring(const std::string& haystack, const std::string& needle,
                    bool ignorecase);

} // namespace Lua

#endif
