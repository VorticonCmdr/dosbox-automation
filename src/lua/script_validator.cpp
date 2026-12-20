// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "lua/script_validator.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <string_view>

namespace Lua {

namespace {

// Length of the well-formed UTF-8 sequence at the start of bytes, or 0.
// Unicode 15, table 3-7 (well-formed UTF-8 byte sequences): the limits
// on the second byte are what exclude overlong forms, the surrogates
// U+D800..U+DFFF and everything above U+10FFFF.
size_t Utf8SequenceLength(const std::string_view bytes)
{
	const auto byte_at = [&](const size_t i) {
		return static_cast<unsigned char>(bytes[i]);
	};
	const auto is_continuation = [&](const size_t i) {
		return i < bytes.size() && (byte_at(i) & 0xC0) == 0x80;
	};
	const auto second_in = [&](const unsigned char low, const unsigned char high) {
		return bytes.size() > 1 && byte_at(1) >= low && byte_at(1) <= high;
	};

	const auto lead = byte_at(0);

	if (lead >= 0xC2 && lead <= 0xDF) {
		return is_continuation(1) ? 2 : 0;
	}

	if (lead >= 0xE0 && lead <= 0xEF) {
		const unsigned char low  = lead == 0xE0 ? 0xA0 : 0x80;
		const unsigned char high = lead == 0xED ? 0x9F : 0xBF;
		return second_in(low, high) && is_continuation(2) ? 3 : 0;
	}

	if (lead >= 0xF0 && lead <= 0xF4) {
		const unsigned char low  = lead == 0xF0 ? 0x90 : 0x80;
		const unsigned char high = lead == 0xF4 ? 0x8F : 0xBF;
		return second_in(low, high) && is_continuation(2) &&
		                       is_continuation(3)
		             ? 4
		             : 0;
	}

	return 0;
}

// U+0080..U+009F, encoded as C2 80..C2 9F.
bool IsC1Control(const std::string_view sequence)
{
	return sequence.size() == 2 &&
	       static_cast<unsigned char>(sequence[0]) == 0xC2 &&
	       static_cast<unsigned char>(sequence[1]) <= 0x9F;
}

// Bytes that do not belong in script text: control characters other
// than tab, LF and CR, and bytes that are not part of a well-formed
// UTF-8 sequence. Well-formed UTF-8 in comments and strings is text.
size_t CountNonTextBytes(const std::string_view body)
{
	size_t non_text = 0;

	for (size_t i = 0; i < body.size();) {
		const auto u = static_cast<unsigned char>(body[i]);

		if (u < 0x80) {
			const bool is_printable  = (u >= 0x20 && u <= 0x7E);
			const bool is_whitespace = (u == 0x09 || u == 0x0A ||
			                            u == 0x0D);
			if (!is_printable && !is_whitespace) {
				++non_text;
			}
			++i;
			continue;
		}

		const auto length = Utf8SequenceLength(body.substr(i));
		if (length == 0) {
			++non_text;
			++i;
			continue;
		}

		if (IsC1Control(body.substr(i, length))) {
			non_text += length;
		}
		i += length;
	}

	return non_text;
}

} // namespace

ValidationResult ScriptValidator::ValidateBody(const std::string& body)
{
	if (body.empty()) {
		return {false, 400, "empty script body"};
	}

	if (body.size() > MaxBodySize) {
		return {false, 413, "script body exceeds 256 KB limit"};
	}

	if (body.find('\0') != std::string::npos) {
		return {false, 400, "body contains null bytes"};
	}

	const auto ratio = static_cast<double>(CountNonTextBytes(body)) /
	                   static_cast<double>(body.size());
	if (ratio > MaxBinaryRatio) {
		return {false, 400, "body contains binary content"};
	}

	return {true, 0, {}};
}

ValidationResult ScriptValidator::ValidateContentType(const std::string& content_type)
{
	if (content_type.empty()) {
		return {false, 415, "missing Content-Type header"};
	}

	// Extract media type before any parameters (semicolon).
	auto media_type = content_type;
	const auto semi = media_type.find(';');
	if (semi != std::string::npos) {
		media_type = media_type.substr(0, semi);
	}

	while (!media_type.empty() && media_type.back() == ' ') {
		media_type.pop_back();
	}

	std::transform(media_type.begin(),
	               media_type.end(),
	               media_type.begin(),
	               [](unsigned char c) {
		               return static_cast<char>(std::tolower(c));
	               });

	if (media_type == "text/plain" || media_type == "application/lua") {
		return {true, 0, {}};
	}

	return {false, 415, "unsupported Content-Type: " + content_type};
}

ValidationResult ScriptValidator::ValidateParams(const std::string& name,
                                                 const std::string& seed,
                                                 const std::string& debug,
                                                 ScriptParams& out)
{
	out = ScriptParams{};

	if (!name.empty()) {
		if (name.size() > 64) {
			return {false, 400, "name exceeds 64 character limit"};
		}
		for (const auto c : name) {
			const bool valid = std::isalnum(
			                           static_cast<unsigned char>(c)) ||
			                   c == '-' || c == '_';
			if (!valid) {
				return {false, 400, "name contains invalid character"};
			}
		}
		out.name = name;
	}

	if (!seed.empty()) {
		int64_t seed_value = 0;
		const char* first  = seed.data();
		const char* last   = seed.data() + seed.size();
		auto [ptr, ec]     = std::from_chars(first, last, seed_value);
		if (ec != std::errc{} || ptr != last) {
			return {false, 400, "seed is not a valid integer"};
		}
		out.seed = seed_value;
	}

	if (!debug.empty()) {
		if (debug == "true" || debug == "1") {
			out.debug = true;
		} else if (debug == "false" || debug == "0") {
			out.debug = false;
		} else {
			return {false, 400, "debug must be true or false"};
		}
	}

	return {true, 0, {}};
}

} // namespace Lua
