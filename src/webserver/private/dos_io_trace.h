// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#ifndef DOSBOX_WEBSERVER_DOS_IO_TRACE_H
#define DOSBOX_WEBSERVER_DOS_IO_TRACE_H

#include "webserver/bridge.h"

#include <string_view>
#include <vector>

#include "dos/dos_io_trace.h"
#include "http/http.h"
#include "json/json.h"

// REST control of the DOS read and seek journal (dos/dos_io_trace.h). The
// journal belongs to the emulation thread, so every route goes through a
// Bridge command.
namespace Webserver {

// Most records one GET returns. A record is about 400 bytes of JSON, which
// keeps a page near 100 KiB; the whole journal in one answer would be 1.6
// MiB.
inline constexpr int MaxIoTracePageRecords = 256;

// The limit a POST body asks for. An empty body or {} means the default.
// Throws std::invalid_argument for anything else that is not
// {"limit": 1..Recorder::MaxSamples}: an unknown key is refused so that a
// misspelt "limit" does not quietly record with the default.
int ParseIoTraceStartLimit(std::string_view body);

struct IoTracePage {
	int since = 0;
	int count = MaxIoTracePageRecords;
};

// ?since=<sequence>&count=<records>, both optional. Throws
// std::invalid_argument when one is not a number in range.
IoTracePage ParseIoTracePage(const httplib::Request& req);

nlohmann::json IoTraceStatusToJson(const DosIoTrace::Status& status);
nlohmann::json IoTraceRecordToJson(const DosIoTrace::Sample& sample, int sequence);

class IoTraceStartCommand : public Command {
public:
	enum class Outcome {
		Started,
		AlreadyActive,
		GuestBooted,
		InvalidLimit
	};

	explicit IoTraceStartCommand(const int limit) : limit(limit) {}

	void Execute() override;

	Outcome outcome           = Outcome::InvalidLimit;
	DosIoTrace::Status status = {};

private:
	int limit = 0;
};

class IoTraceReadCommand : public Command {
public:
	explicit IoTraceReadCommand(const IoTracePage page) : page(page) {}

	void Execute() override;

	DosIoTrace::Status status               = {};
	std::vector<DosIoTrace::Sample> samples = {};

private:
	IoTracePage page = {};
};

class IoTraceClearCommand : public Command {
public:
	void Execute() override;

	// The journal as it was before it was dropped
	DosIoTrace::Status status = {};
};

struct DosIoTraceHandlers {
	static void Post(const httplib::Request&, httplib::Response&);
	static void Get(const httplib::Request&, httplib::Response&);
	static void Delete(const httplib::Request&, httplib::Response&);
};

} // namespace Webserver

#endif // DOSBOX_WEBSERVER_DOS_IO_TRACE_H
