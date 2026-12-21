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

// Deletes the oldest debug logs in directory until at most max_logs
// files and max_bytes bytes are left. Only regular files directly in
// directory named lua-debug-*.log are counted or touched. Returns the
// number of files removed.
size_t PruneDebugLogs(const std::string& directory, size_t max_logs,
                      int64_t max_bytes);

class DebugLog {
public:
	DebugLog() = default;
	~DebugLog();

	// A trace line is cut to this many bytes before escaping.
	static constexpr size_t MaxLineBytes = 1024;

	// Per-run size cap. A script can trace on every frame for hours;
	// once the file reaches this size the rest of the run is dropped.
	static constexpr int64_t MaxFileBytes = 8 * 1024 * 1024;

	// Every start of a debug script writes a log of its own, so old
	// ones are removed when a new one is opened: the directory keeps
	// at most this many logs and this many bytes, the new one included.
	static constexpr size_t MaxKeptLogs      = 16;
	static constexpr int64_t MaxKeptLogBytes = 64 * 1024 * 1024;

	DebugLog(const DebugLog&)            = delete;
	DebugLog& operator=(const DebugLog&) = delete;

	// Creates lua-debug-<timestamp>-<script_name>.log in directory and
	// never reuses an existing file: when the name is taken, the
	// timestamp gets an ordinal (<timestamp>.2, .3, ...). Removes the
	// oldest logs in directory first when there are too many.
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
