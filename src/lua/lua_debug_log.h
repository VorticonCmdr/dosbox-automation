// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#ifndef DOSBOX_LUA_DEBUG_LOG_H
#define DOSBOX_LUA_DEBUG_LOG_H

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

namespace Lua {

// Replaces control characters with \n, \r, \t or \xNN so text a script
// controls stays on the log line it was written to.
std::string EscapeControlChars(std::string_view text);

class DebugLog {
public:
	DebugLog() = default;
	~DebugLog();

	// A trace line is cut to this many bytes before escaping.
	static constexpr size_t MaxLineBytes = 1024;

	// Per-run size cap. A script can trace on every frame for hours;
	// once the file reaches this size the rest of the run is dropped.
	static constexpr int64_t MaxFileBytes = 8 * 1024 * 1024;

	DebugLog(const DebugLog&)            = delete;
	DebugLog& operator=(const DebugLog&) = delete;

	// Creates lua-debug-<timestamp>-<script_name>.log in directory and
	// never reuses an existing file: when the name is taken, the
	// timestamp gets an ordinal (<timestamp>.2, .3, ...).
	// Returns false when the directory or file cannot be created.
	// Does not throw for file system errors.
	bool Open(const std::string& directory, const std::string& script_name);
	void Close();
	bool IsOpen() const
	{
		return file != nullptr;
	}

	void Trace(uint64_t frame, const char* fmt, ...)
	        __attribute__((format(printf, 3, 4)));
	void TraceMessage(uint64_t frame, std::string_view msg);

	const std::string& FilePath() const
	{
		return file_path;
	}

private:
	FILE* file            = nullptr;
	std::string file_path = {};
	int64_t bytes_written = 0;
	bool size_cap_reached = false;

	using Clock             = std::chrono::steady_clock;
	Clock::time_point start = {};

	std::string FormatTimestamp() const;
};

} // namespace Lua

#endif
