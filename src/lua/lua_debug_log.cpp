// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "lua/lua_debug_log.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <system_error>

namespace Lua {

// Logs one process, or several sharing a config directory, can start
// under the same script name within one second.
constexpr int MaxSameSecondLogs = 1000;

std::string EscapeControlChars(const std::string_view text)
{
	static constexpr char hex_digits[] = "0123456789abcdef";

	std::string out;
	out.reserve(text.size());

	for (const char c : text) {
		const auto u = static_cast<unsigned char>(c);
		if (c == '\n') {
			out += "\\n";
		} else if (c == '\r') {
			out += "\\r";
		} else if (c == '\t') {
			out += "\\t";
		} else if (u < 0x20 || u == 0x7f) {
			out += "\\x";
			out += hex_digits[u >> 4];
			out += hex_digits[u & 0x0f];
		} else {
			out += c;
		}
	}
	return out;
}

DebugLog::~DebugLog()
{
	Close();
}

bool DebugLog::Open(const std::string& directory, const std::string& script_name)
{
	Close();
	file_path.clear();
	bytes_written    = 0;
	size_cap_reached = false;

	std::error_code ec;
	std::filesystem::create_directories(directory, ec);
	if (ec) {
		return false;
	}

	const auto now    = std::chrono::system_clock::now();
	const auto time_t = std::chrono::system_clock::to_time_t(now);
	struct tm tm_buf  = {};
#if defined(WIN32)
	localtime_s(&tm_buf, &time_t);
#else
	localtime_r(&time_t, &tm_buf);
#endif

	char timestamp[32] = {};
	std::strftime(timestamp, sizeof(timestamp), "%Y%m%d-%H%M%S", &tm_buf);

	// "x" makes the open fail when the file exists. The timestamp has
	// one-second resolution, so a reload or a restarted process inside
	// the same second would otherwise truncate the log written just
	// before. A taken name gets an ordinal after the timestamp.
	//
	// Binary mode: script/log (lua_bridge_commands.cpp) reads this file
	// back with a second, independent "rb" handle. Text mode would let
	// Windows' CRT translate every "\n" Trace() writes into "\r\n" on
	// disk, so the API's content field would carry an extra \r per line
	// only on Windows for otherwise byte-identical Trace() calls.
	for (int ordinal = 1; ordinal <= MaxSameSecondLogs && !file; ++ordinal) {
		auto name = "lua-debug-" + std::string(timestamp);
		if (ordinal > 1) {
			name += "." + std::to_string(ordinal);
		}
		name += "-" + script_name + ".log";

		file_path = (std::filesystem::path(directory) / name).string();

		errno = 0;
		file  = std::fopen(file_path.c_str(), "wbx");
		if (!file && errno != EEXIST) {
			break;
		}
	}
	if (!file) {
		file_path.clear();
		return false;
	}

	start = Clock::now();

	const auto header = std::fprintf(file,
	                                 "# lua debug log: %s\n# started: %s\n\n",
	                                 script_name.c_str(),
	                                 timestamp);
	if (header > 0) {
		bytes_written = header;
	}
	std::fflush(file);
	return true;
}

void DebugLog::Close()
{
	if (file) {
		std::fflush(file);
		std::fclose(file);
		file = nullptr;
	}
	// file_path is deliberately left set: FilePath() must keep naming
	// the log after a script completes and closes it (script/log and
	// script/status's log_path both read it post-close), and Open()
	// always overwrites it with a fresh path before the next debug run
	// starts, so nothing goes stale.
}

std::string DebugLog::FormatTimestamp() const
{
	const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
	        Clock::now() - start);
	const auto total_ms = elapsed.count();
	const auto h        = total_ms / 3600000;
	const auto m        = (total_ms % 3600000) / 60000;
	const auto s        = (total_ms % 60000) / 1000;
	const auto ms       = total_ms % 1000;

	char buf[32] = {};
	std::snprintf(buf,
	              sizeof(buf),
	              "%02lld:%02lld:%02lld.%03lld",
	              static_cast<long long>(h),
	              static_cast<long long>(m),
	              static_cast<long long>(s),
	              static_cast<long long>(ms));
	return buf;
}

void DebugLog::Trace(const uint64_t frame, const char* fmt, ...)
{
	if (!file || size_cap_reached) {
		return;
	}

	// Arguments are script-controlled strings of any length. Formatting
	// into a fixed buffer bounds the line without copying them first.
	char line[MaxLineBytes] = {};

	va_list args;
	va_start(args, fmt);
	const auto needed = std::vsnprintf(line, sizeof(line), fmt, args);
	va_end(args);

	if (needed < 0) {
		return;
	}
	const bool cut   = static_cast<size_t>(needed) >= sizeof(line);
	const auto shown = cut ? sizeof(line) - 1 : static_cast<size_t>(needed);

	const auto written = std::fprintf(
	        file,
	        "[F:%05llu T:%s] %s%s\n",
	        static_cast<unsigned long long>(frame),
	        FormatTimestamp().c_str(),
	        EscapeControlChars(std::string_view(line, shown)).c_str(),
	        cut ? "... (truncated)" : "");
	if (written > 0) {
		bytes_written += written;
	}

	if (bytes_written >= MaxFileBytes) {
		size_cap_reached = true;
		std::fprintf(file, "# log size limit reached, rest of the run not logged\n");
	}
	std::fflush(file);
}

void DebugLog::TraceMessage(const uint64_t frame, const std::string_view msg)
{
	const auto shown = static_cast<int>(std::min(msg.size(), MaxLineBytes));
	Trace(frame, "debugmsg: %.*s", shown, msg.data());
}

} // namespace Lua
