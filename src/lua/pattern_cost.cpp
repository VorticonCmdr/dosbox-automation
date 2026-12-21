// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "lua/pattern_cost.h"

#include "utils/checks.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>

CHECK_NARROWING();

namespace Lua {

namespace {

constexpr size_t NoMatch = PatternWork::NoMatch;

// LUA_MAXCAPTURES (luaconf.h) and MAXCCALLS (lstrlib.c). The matcher
// raises an error past either; the walk stops there as well.
constexpr int MaxCaptures   = 32;
constexpr int MaxMatchDepth = 200;

constexpr ptrdiff_t CaptureUnfinished = -1;
constexpr ptrdiff_t CapturePosition   = -2;

// memcmp and memchr get through several bytes in the time the matcher
// needs for one character test.
constexpr int64_t BytesPerCompareStep = 8;
constexpr int64_t BytesPerScanStep    = 16;

// The character classes of match_class() in lstrlib.c, answered from a
// table. The table is filled from the same <cctype> functions, once: the
// emulator never changes the C locale after start, and a table lookup
// makes the count several times cheaper than the match it precedes.
enum ClassBit : uint16_t {
	Alpha  = 1 << 0,
	Cntrl  = 1 << 1,
	Digit  = 1 << 2,
	Graph  = 1 << 3,
	Lower  = 1 << 4,
	Punct  = 1 << 5,
	Space  = 1 << 6,
	Upper  = 1 << 7,
	Alnum  = 1 << 8,
	Xdigit = 1 << 9,
	Zero   = 1 << 10,
};

using ClassTable = std::array<uint16_t, 256>;

ClassTable BuildClassTable()
{
	ClassTable table = {};
	for (int c = 0; c < 256; ++c) {
		int bits = 0;
		bits |= std::isalpha(c) != 0 ? Alpha : 0;
		bits |= std::iscntrl(c) != 0 ? Cntrl : 0;
		bits |= std::isdigit(c) != 0 ? Digit : 0;
		bits |= std::isgraph(c) != 0 ? Graph : 0;
		bits |= std::islower(c) != 0 ? Lower : 0;
		bits |= std::ispunct(c) != 0 ? Punct : 0;
		bits |= std::isspace(c) != 0 ? Space : 0;
		bits |= std::isupper(c) != 0 ? Upper : 0;
		bits |= std::isalnum(c) != 0 ? Alnum : 0;
		bits |= std::isxdigit(c) != 0 ? Xdigit : 0;
		bits |= c == 0 ? Zero : 0;
		table[static_cast<size_t>(c)] = static_cast<uint16_t>(bits);
	}
	return table;
}

// The table bit for a class letter in lower case, zero when it is none.
constexpr int ClassBitFor(const int letter)
{
	switch (letter) {
	case 'a': return Alpha;
	case 'c': return Cntrl;
	case 'd': return Digit;
	case 'g': return Graph;
	case 'l': return Lower;
	case 'p': return Punct;
	case 's': return Space;
	case 'u': return Upper;
	case 'w': return Alnum;
	case 'x': return Xdigit;
	case 'z': return Zero;
	default: return 0;
	}
}

bool MatchClass(const int c, const int cl)
{
	static const ClassTable table = BuildClassTable();

	const bool is_upper = cl >= 'A' && cl <= 'Z';
	const int bit       = ClassBitFor(is_upper ? cl - 'A' + 'a' : cl);
	if (bit == 0) {
		return cl == c;
	}
	const bool res = (table[static_cast<size_t>(c)] & bit) != 0;
	return is_upper ? !res : res;
}

int ToByte(const char c)
{
	return static_cast<unsigned char>(c);
}

// The matcher of lstrlib.c with offsets in place of pointers. Every
// function mirrors the one of the same name there, including what it
// does at the end of the subject and the pattern, where the C code reads
// the terminating zero byte.
class Walker {
public:
	Walker(const std::string_view subject, const std::string_view pattern,
	       const int64_t step_limit)
	        : subject(subject),
	          pattern(pattern),
	          step_limit(step_limit)
	{}

	size_t Match(size_t s, size_t p);

	void ResetCaptures()
	{
		level = 0;
	}

	// False once the walk has to stop.
	bool Step(const int64_t count = 1)
	{
		steps += count;
		if (steps > step_limit) {
			over_limit = true;
		}
		return !Stopped();
	}

	bool Stopped() const
	{
		return over_limit || malformed;
	}

	bool HasOpenCapture() const
	{
		return std::any_of(captures.begin(),
		                   captures.begin() + level,
		                   [](const Capture& capture) {
			                   return capture.len == CaptureUnfinished;
		                   });
	}

	void Report(PatternWork& work) const
	{
		work.steps      = steps;
		work.over_limit = over_limit;
		work.malformed  = malformed;
	}

private:
	struct Capture {
		size_t init   = 0;
		ptrdiff_t len = CaptureUnfinished;
	};

	char SubjectAt(const size_t i) const
	{
		return i < subject.size() ? subject[i] : '\0';
	}
	char PatternAt(const size_t i) const
	{
		return i < pattern.size() ? pattern[i] : '\0';
	}

	size_t Malformed()
	{
		malformed = true;
		return NoMatch;
	}

	size_t ClassEnd(size_t p);
	bool MatchBracketClass(int c, size_t p, size_t ec);
	bool SingleMatch(size_t s, size_t p, size_t ep);
	size_t MatchBalance(size_t s, size_t p);
	size_t MaxExpand(size_t s, size_t p, size_t ep);
	size_t MinExpand(size_t s, size_t p, size_t ep);
	size_t StartCapture(size_t s, size_t p, ptrdiff_t what);
	size_t EndCapture(size_t s, size_t p);
	size_t MatchCapture(size_t s, char digit);

	std::string_view subject;
	std::string_view pattern;
	int64_t step_limit = 0;

	int64_t steps   = 0;
	bool over_limit = false;
	bool malformed  = false;

	int depth                                 = MaxMatchDepth;
	int level                                 = 0;
	std::array<Capture, MaxCaptures> captures = {};
};

size_t Walker::ClassEnd(size_t p)
{
	const char c = pattern[p++];
	if (c == '%') {
		if (p == pattern.size()) {
			return Malformed();
		}
		return p + 1;
	}
	if (c == '[') {
		if (PatternAt(p) == '^') {
			++p;
		}
		do {
			if (p == pattern.size()) {
				return Malformed();
			}
			if (pattern[p++] == '%' && p < pattern.size()) {
				++p;
			}
		} while (PatternAt(p) != ']');
		return p + 1;
	}
	return p;
}

// One step per set member looked at: a set can be as long as the pattern,
// and the matcher goes through it for every character it tests.
bool Walker::MatchBracketClass(const int c, size_t p, const size_t ec)
{
	bool sig = true;
	if (PatternAt(p + 1) == '^') {
		sig = false;
		++p;
	}
	while (++p < ec) {
		if (!Step()) {
			return false;
		}
		if (pattern[p] == '%') {
			++p;
			if (MatchClass(c, ToByte(PatternAt(p)))) {
				return sig;
			}
		} else if (PatternAt(p + 1) == '-' && p + 2 < ec) {
			p += 2;
			if (ToByte(pattern[p - 2]) <= c && c <= ToByte(pattern[p])) {
				return sig;
			}
		} else if (ToByte(pattern[p]) == c) {
			return sig;
		}
	}
	return !sig;
}

bool Walker::SingleMatch(const size_t s, const size_t p, const size_t ep)
{
	if (!Step() || s >= subject.size()) {
		return false;
	}
	const int c = ToByte(subject[s]);
	switch (pattern[p]) {
	case '.': return true;
	case '%': return MatchClass(c, ToByte(PatternAt(p + 1)));
	case '[': return MatchBracketClass(c, p, ep - 1);
	default: return ToByte(pattern[p]) == c;
	}
}

size_t Walker::MatchBalance(size_t s, const size_t p)
{
	if (p + 1 >= pattern.size()) {
		return Malformed();
	}
	if (SubjectAt(s) != pattern[p]) {
		return NoMatch;
	}
	const char open  = pattern[p];
	const char close = pattern[p + 1];
	int nesting      = 1;
	while (++s < subject.size()) {
		if (!Step()) {
			return NoMatch;
		}
		if (subject[s] == close) {
			if (--nesting == 0) {
				return s + 1;
			}
		} else if (subject[s] == open) {
			++nesting;
		}
	}
	return NoMatch;
}

size_t Walker::MaxExpand(const size_t s, const size_t p, const size_t ep)
{
	size_t count = 0;
	while (SingleMatch(s + count, p, ep)) {
		++count;
	}
	for (;;) {
		const auto res = Match(s + count, ep + 1);
		if (res != NoMatch) {
			return res;
		}
		if (Stopped() || count == 0) {
			return NoMatch;
		}
		--count;
	}
}

size_t Walker::MinExpand(size_t s, const size_t p, const size_t ep)
{
	for (;;) {
		const auto res = Match(s, ep + 1);
		if (res != NoMatch) {
			return res;
		}
		if (Stopped() || !SingleMatch(s, p, ep)) {
			return NoMatch;
		}
		++s;
	}
}

size_t Walker::StartCapture(const size_t s, const size_t p, const ptrdiff_t what)
{
	if (level >= MaxCaptures) {
		return Malformed();
	}
	captures[level] = {s, what};
	++level;
	const auto res = Match(s, p);
	if (res == NoMatch) {
		--level;
	}
	return res;
}

size_t Walker::EndCapture(const size_t s, const size_t p)
{
	int open = level - 1;
	while (open >= 0 && captures[open].len != CaptureUnfinished) {
		--open;
	}
	if (open < 0) {
		return Malformed();
	}
	captures[open].len = static_cast<ptrdiff_t>(s - captures[open].init);
	const auto res     = Match(s, p);
	if (res == NoMatch) {
		captures[open].len = CaptureUnfinished;
	}
	return res;
}

size_t Walker::MatchCapture(const size_t s, const char digit)
{
	const int index = digit - '1';
	if (index < 0 || index >= level || captures[index].len == CaptureUnfinished) {
		return Malformed();
	}
	// The C code compares a position capture's length of -2 as an
	// unsigned number, which is longer than any subject.
	if (captures[index].len == CapturePosition) {
		return NoMatch;
	}
	const auto len = static_cast<size_t>(captures[index].len);
	if (subject.size() - s < len) {
		return NoMatch;
	}
	if (!Step(1 + static_cast<int64_t>(len) / BytesPerCompareStep)) {
		return NoMatch;
	}
	return subject.substr(captures[index].init, len) == subject.substr(s, len)
	             ? s + len
	             : NoMatch;
}

size_t Walker::Match(size_t s, size_t p)
{
	if (depth == 0) {
		return Malformed();
	}
	--depth;

	// Each pass is one pattern item. Where match() in lstrlib.c says
	// "goto init" this continues; where it breaks out of the switch
	// this leaves the loop.
	for (;;) {
		if (!Step()) {
			s = NoMatch;
			break;
		}
		if (p == pattern.size()) {
			break;
		}

		const char item = pattern[p];

		if (item == '(') {
			s = PatternAt(p + 1) == ')'
			          ? StartCapture(s, p + 2, CapturePosition)
			          : StartCapture(s, p + 1, CaptureUnfinished);
			break;
		}
		if (item == ')') {
			s = EndCapture(s, p + 1);
			break;
		}
		if (item == '$' && p + 1 == pattern.size()) {
			s = (s == subject.size()) ? s : NoMatch;
			break;
		}
		if (item == '%') {
			const char escaped = PatternAt(p + 1);
			if (escaped == 'b') {
				s = MatchBalance(s, p + 2);
				if (s == NoMatch) {
					break;
				}
				p += 4;
				continue;
			}
			if (escaped == 'f') {
				p += 2;
				if (PatternAt(p) != '[') {
					s = Malformed();
					break;
				}
				const auto ep = ClassEnd(p);
				if (ep == NoMatch) {
					s = NoMatch;
					break;
				}
				const int previous = (s == 0)
				                           ? 0
				                           : ToByte(subject[s - 1]);
				const int current = ToByte(SubjectAt(s));
				if (!MatchBracketClass(previous, p, ep - 1) &&
				    MatchBracketClass(current, p, ep - 1)) {
					p = ep;
					continue;
				}
				s = NoMatch;
				break;
			}
			if (escaped >= '0' && escaped <= '9') {
				s = MatchCapture(s, escaped);
				if (s == NoMatch) {
					break;
				}
				p += 2;
				continue;
			}
		}

		// A single character class with an optional suffix.
		const auto ep = ClassEnd(p);
		if (ep == NoMatch) {
			s = NoMatch;
			break;
		}
		const char suffix = PatternAt(ep);

		if (!SingleMatch(s, p, ep)) {
			if (suffix == '*' || suffix == '?' || suffix == '-') {
				p = ep + 1;
				continue;
			}
			s = NoMatch;
			break;
		}

		if (suffix == '?') {
			const auto res = Match(s + 1, ep + 1);
			if (res != NoMatch) {
				s = res;
				break;
			}
			if (Stopped()) {
				s = NoMatch;
				break;
			}
			p = ep + 1;
			continue;
		}
		if (suffix == '+') {
			s = MaxExpand(s + 1, p, ep);
			break;
		}
		if (suffix == '*') {
			s = MaxExpand(s, p, ep);
			break;
		}
		if (suffix == '-') {
			s = MinExpand(s, p, ep);
			break;
		}
		++s;
		p = ep;
	}

	++depth;
	return Stopped() ? NoMatch : s;
}

// lmemfind() in lstrlib.c: memchr for the first byte, memcmp for the
// rest, again from the next byte when that fails.
void MeasurePlainFind(const std::string_view haystack,
                      const std::string_view needle, const size_t init,
                      const int64_t step_limit, PatternWork& work)
{
	const auto charge = [&](const size_t bytes, const int64_t bytes_per_step) {
		work.steps += 1 + static_cast<int64_t>(bytes) / bytes_per_step;
		work.over_limit = work.steps > step_limit;
		return !work.over_limit;
	};

	const auto text = haystack.substr(init);
	if (needle.empty()) {
		work.match_start = init;
		work.match_end   = init;
		return;
	}
	if (needle.size() > text.size()) {
		return;
	}

	const auto rest      = needle.substr(1);
	const auto last_head = text.size() - needle.size();

	size_t from = 0;
	while (from <= last_head) {
		const auto head = text.substr(0, last_head + 1).find(needle.front(), from);
		const auto scanned = (head == std::string_view::npos ? last_head + 1
		                                                     : head + 1) -
		                     from;
		if (!charge(scanned, BytesPerScanStep) ||
		    head == std::string_view::npos) {
			return;
		}

		const auto candidate = text.substr(head + 1, rest.size());
		const auto differ    = std::mismatch(candidate.begin(),
		                                     candidate.end(),
		                                     rest.begin())
		                               .first;
		const auto compared = static_cast<size_t>(differ - candidate.begin());
		if (!charge(compared, BytesPerCompareStep)) {
			return;
		}
		if (compared == rest.size()) {
			work.match_start = init + head;
			work.match_end   = init + head + needle.size();
			return;
		}
		from = head + 1;
	}
}

} // namespace

bool PatternHasNoSpecials(const std::string_view pattern)
{
	return pattern.find_first_of("^$*+?.([%-") == std::string_view::npos;
}

PatternWork MeasureFind(const std::string_view subject,
                        const std::string_view pattern, const size_t init,
                        const bool search_plain, const int64_t step_limit)
{
	PatternWork work = {};
	if (init > subject.size()) {
		return work;
	}

	if (search_plain) {
		MeasurePlainFind(subject, pattern, init, step_limit, work);
		return work;
	}

	const bool anchored = pattern.starts_with('^');
	Walker walker(subject, pattern.substr(anchored ? 1 : 0), step_limit);

	for (size_t start = init; start <= subject.size(); ++start) {
		walker.ResetCaptures();
		const auto end = walker.Match(start, 0);
		if (end != NoMatch) {
			work.match_start  = start;
			work.match_end    = end;
			work.open_capture = walker.HasOpenCapture();
			break;
		}
		if (anchored || walker.Stopped()) {
			break;
		}
	}

	walker.Report(work);
	return work;
}

PatternWork MeasureGsub(const std::string_view subject, const std::string_view pattern,
                        const int64_t max_replacements, const int64_t step_limit)
{
	const bool anchored = pattern.starts_with('^');
	Walker walker(subject, pattern.substr(anchored ? 1 : 0), step_limit);

	PatternWork work  = {};
	size_t position   = 0;
	size_t last_match = NoMatch;

	while (work.matches < max_replacements) {
		walker.ResetCaptures();
		const auto end = walker.Match(position, 0);
		if (walker.Stopped()) {
			break;
		}
		if (end != NoMatch && end != last_match) {
			++work.matches;
			position = last_match = end;
		} else if (position < subject.size()) {
			++position;
		} else {
			break;
		}
		if (anchored) {
			break;
		}
	}

	walker.Report(work);
	return work;
}

PatternWork MeasureGmatchStep(const std::string_view subject,
                              const std::string_view pattern,
                              GmatchCursor& cursor, const int64_t step_limit)
{
	// No anchor handling: a '^' in a gmatch pattern is a literal.
	Walker walker(subject, pattern, step_limit);

	PatternWork work = {};
	for (size_t start = cursor.position; start <= subject.size(); ++start) {
		walker.ResetCaptures();
		const auto end = walker.Match(start, 0);
		if (walker.Stopped()) {
			break;
		}
		if (end != NoMatch && end != cursor.last_match) {
			work.match_start  = start;
			work.match_end    = end;
			work.matches      = 1;
			work.open_capture = walker.HasOpenCapture();
			cursor.position = cursor.last_match = end;
			break;
		}
	}

	walker.Report(work);
	return work;
}

} // namespace Lua
