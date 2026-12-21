// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#ifndef DOSBOX_LUA_SANDBOX_H
#define DOSBOX_LUA_SANDBOX_H

#include "lua/lua_engine.h"

#include <cstddef>
#include <cstdint>

struct lua_State;

// The standard library as a script gets to see it.
//
// The instruction count hook is what enforces a script's limits, and it
// only runs between VM instructions. A library function is one
// instruction however long it takes, so every function a script can call
// is reached through a guard that checks the limits first and charges the
// work the call is about to do against the instruction budget. Calls
// whose cost cannot be kept small that way are refused above a size cap.
//
// Functions are exposed by name. A function this file does not list is
// not there, whatever a later Lua version adds to its libraries.

namespace Lua {

// Opens the libraries and installs the guards. A lua_CFunction: it
// allocates and has to run under CallProtected.
int OpenSandboxLibraries(lua_State* L);

// Pushes fn the way every host function is handed to a script: behind
// the guard, which charges its string arguments and checks the limits
// before each call. fn runs in the guard's own stack frame, so it may
// yield and its error messages name the calling script line as usual.
void PushGuardedFunction(lua_State* L, int (*fn)(lua_State*));

namespace Sandbox {

// What one unit of the instruction budget buys in library work. The
// rates put a unit at a few microseconds at most, so the default budget
// of a million is worth a few seconds of it in total, while an operation
// on a screenful of text still costs about what the call itself does.
inline constexpr int64_t BytesPerUnit        = 1024;
inline constexpr int64_t PatternStepsPerUnit = 1024;
inline constexpr int64_t ElementsPerUnit     = 64;
inline constexpr int64_t ComparesPerUnit     = 16;
inline constexpr int64_t UnitsPerFormatItem  = 4;

// String bytes one call may be handed in total. Any argument can end up
// being read to its end, if only to turn a string of digits into a
// number.
inline constexpr size_t MaxArgumentBytes = 4 * LuaEngine::MaxStringBytes;

// Matcher steps (see pattern_cost.h) one pattern call may take. The trim
// idioms ("^%s*(.-)%s*$", "%s+$") are quadratic in the longest run of
// blanks that is followed by something else: 4 million steps for an 80x25
// screen that is blank but for its corners, under a million for a 132x60
// screen of text, and within the limit for any run up to 4096 blanks.
// A step was measured at 0.25 to 4.3 ns in the matcher, slowest for the
// %s and %w classes, and about the same in the count that precedes it,
// so the slowest accepted call takes about 130 ms.
inline constexpr int64_t MaxPatternSteps = int64_t{1} << 24;

// table.sort with the default order runs without a single callback. 65536
// integers take 10 to 17 ms.
inline constexpr int64_t MaxSortElements = 65536;

// Strings are compared byte by byte up to the first difference, so their
// total length bounds the work of sorting them.
inline constexpr size_t MaxSortStringBytes = 2 * LuaEngine::MaxStringBytes;

// More elements than a table within the block cap can hold. table.move
// takes any range, and moving nils is as slow as moving values.
inline constexpr int64_t MaxMoveElements = 262144;

// Each conversion can produce some 400 characters ("%99.99f"), which
// takes about 15 microseconds.
inline constexpr int MaxFormatArguments = 1024;

} // namespace Sandbox

} // namespace Lua

#endif
