// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#ifndef DOSBOX_LUA_PATTERN_COST_H
#define DOSBOX_LUA_PATTERN_COST_H

#include <cstddef>
#include <cstdint>
#include <string_view>

// How much work a Lua pattern function will do, found out before it runs.
//
// The matcher in lstrlib.c backtracks, runs inside one C call and cannot
// be interrupted. What it costs depends on the subject as much as on the
// pattern: "^%s*(.-)%s*$" is linear on ordinary text and quadratic on a
// long run of blanks between two words. A rule that looks at the pattern
// alone has to refuse both or allow both.
//
// So the call is measured instead. The functions here walk the pattern
// over the subject exactly the way match() in lstrlib.c does, count one
// step for every character test, set member, balanced-scan character and
// pattern item visited, and give up once the count passes a limit. They
// produce no captures and never touch a Lua state.

namespace Lua {

struct PatternWork {
	static constexpr size_t NoMatch = static_cast<size_t>(-1);

	int64_t steps = 0;

	// The walk stopped at the step limit; steps is then just past it.
	bool over_limit = false;

	// The pattern is one the matcher raises an error for. The steps up
	// to that point are counted; the matcher gets there no later.
	bool malformed = false;

	// The match left a capture open, as "(a" does. find, match and a
	// gmatch step raise an error for it when they collect the captures.
	bool open_capture = false;

	// Outcome, for find and match: the first match, as byte offsets.
	// For gsub: the number of replacements. For one gmatch step: the
	// match the iterator returns next.
	size_t match_start = NoMatch;
	size_t match_end   = NoMatch;
	int64_t matches    = 0;
};

// Where a gmatch iterator stands (GMatchState in lstrlib.c).
struct GmatchCursor {
	size_t position   = 0;
	size_t last_match = PatternWork::NoMatch;
};

// string.find(subject, pattern, init, plain) and string.match. init is
// the zero-based start offset, already clamped the way the library does
// it. search_plain is what string.find does for plain = true and for a
// pattern without special characters.
PatternWork MeasureFind(std::string_view subject, std::string_view pattern,
                        size_t init, bool search_plain, int64_t step_limit);

// True when string.find treats pattern as plain text on its own.
bool PatternHasNoSpecials(std::string_view pattern);

// string.gsub(subject, pattern, repl, max_replacements).
PatternWork MeasureGsub(std::string_view subject, std::string_view pattern,
                        int64_t max_replacements, int64_t step_limit);

// One call of the iterator string.gmatch returned. Moves the cursor the
// way the iterator moves its own state.
PatternWork MeasureGmatchStep(std::string_view subject, std::string_view pattern,
                              GmatchCursor& cursor, int64_t step_limit);

} // namespace Lua

#endif
