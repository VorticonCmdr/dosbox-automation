// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "private/dos_io_trace.h"

#include <stdexcept>
#include <string>

#include "private/json_int.h"
#include "webserver.h"

#include "dos/dos.h"
#include "utils/checks.h"

CHECK_NARROWING();

using json = nlohmann::json;
using httplib::Request, httplib::Response;

namespace Webserver {

namespace {

// Not to_string(DiskType): that one is worded for the log ("hard disk",
// "CD-ROM") and free to change.
std::string_view DiskTypeName(const DiskType type)
{
	switch (type) {
	case DiskType::Floppy: return "floppy";
	case DiskType::HardDisk: return "hard_disk";
	case DiskType::CdRom: return "cdrom";
	}
	return "hard_disk";
}

void ThrowIfExecuteFailed(const Command& cmd)
{
	if (!cmd.error.empty()) {
		throw std::runtime_error(cmd.error);
	}
}

} // namespace

int ParseIoTraceStartLimit(const std::string_view body)
{
	if (body.empty()) {
		return DosIoTrace::Recorder::DefaultLimit;
	}

	const auto j = json::parse(body);
	RequireJsonObject(j);

	for (const auto& [key, value] : j.items()) {
		if (key != "limit") {
			throw std::invalid_argument("unknown field '" + key +
			                            "'; only 'limit' is accepted");
		}
	}

	return OptionalJsonInt<int>(j,
	                            "limit",
	                            DosIoTrace::Recorder::DefaultLimit,
	                            1,
	                            DosIoTrace::Recorder::MaxSamples);
}

IoTracePage ParseIoTracePage(const Request& req)
{
	IoTracePage page = {};
	if (req.has_param("since")) {
		// 'since' may equal the number of saved records: that is what
		// a caller polling for new ones asks with
		page.since = num_param<int>(req,
		                            Source::Param,
		                            "since",
		                            0,
		                            DosIoTrace::Recorder::MaxSamples);
	}
	if (req.has_param("count")) {
		page.count = num_param<int>(
		        req, Source::Param, "count", 1, MaxIoTracePageRecords);
	}
	return page;
}

json IoTraceStatusToJson(const DosIoTrace::Status& status)
{
	json j;
	j["active"]     = status.is_active;
	j["limit"]      = status.limit;
	j["saved"]      = status.saved;
	j["dropped"]    = status.dropped;
	j["session_id"] = status.session_id;
	return j;
}

json IoTraceRecordToJson(const DosIoTrace::Sample& sample, const int sequence)
{
	const bool is_seek = sample.kind == DosIoTrace::Kind::Seek;

	json j;
	j["sequence"]    = sequence;
	j["kind"]        = is_seek ? "seek" : "read";
	j["seek_origin"] = is_seek ? json(sample.seek_origin) : json(nullptr);
	j["handle"]      = sample.handle;

	if (sample.caller) {
		j["caller"] = {
		        {"cs", sample.caller->cs},
                        {"ip", sample.caller->ip}
                };
	} else {
		j["caller"] = nullptr;
	}

	j["raw_request"] = sample.raw_request;
	j["request"]     = sample.request;
	j["success"]     = sample.success;
	// Kept apart so that an error code is never read as a byte count
	j["result"]    = sample.success ? json(sample.result) : json(nullptr);
	j["dos_error"] = sample.success ? json(nullptr) : json(sample.result);

	if (sample.disk) {
		j["drive"] = std::string(1, static_cast<char>('A' + sample.disk->drive));
		j["disk_type"]  = DiskTypeName(sample.disk->type);
		j["disk_speed"] = to_string(sample.disk->speed);
	} else {
		j["drive"]      = nullptr;
		j["disk_type"]  = nullptr;
		j["disk_speed"] = nullptr;
	}

	j["cycles_before_io"]     = sample.cycles_before_io;
	j["cycles_before_modify"] = sample.cycles_before_modify;
	j["cycles_after"]         = sample.cycles_after;
	j["cycle_left"]           = sample.cycle_left;
	j["pic_before_ms"]        = sample.pic_before_ms;
	j["pic_after_ms"]         = sample.pic_after_ms;
	return j;
}

void IoTraceStartCommand::Execute()
{
	auto& recorder = DosIoTrace::recorder;

	if (recorder.IsActive()) {
		outcome = Outcome::AlreadyActive;
	} else if (DOS_IsGuestOsBooted()) {
		outcome = Outcome::GuestBooted;
	} else {
		switch (recorder.Start(limit)) {
		case DosIoTrace::StartResult::Started:
			outcome = Outcome::Started;
			break;
		case DosIoTrace::StartResult::AlreadyActive:
			outcome = Outcome::AlreadyActive;
			break;
		case DosIoTrace::StartResult::InvalidLimit:
			outcome = Outcome::InvalidLimit;
			break;
		}
	}
	status = recorder.GetStatus();
}

void IoTraceReadCommand::Execute()
{
	const auto& recorder = DosIoTrace::recorder;
	status               = recorder.GetStatus();
	const auto saved     = recorder.Samples(page.since, page.count);
	samples.assign(saved.begin(), saved.end());
}

void IoTraceClearCommand::Execute()
{
	auto& recorder = DosIoTrace::recorder;
	status         = recorder.GetStatus();
	recorder.Clear();
}

void DosIoTraceHandlers::Post(const Request& req, Response& res)
{
	const auto limit = ParseIoTraceStartLimit(req.body);

	IoTraceStartCommand cmd(limit);
	cmd.WaitForCompletion();
	ThrowIfExecuteFailed(cmd);

	switch (cmd.outcome) {
	case IoTraceStartCommand::Outcome::Started: break;
	case IoTraceStartCommand::Outcome::AlreadyActive:
		send_error(res,
		           httplib::StatusCode::Conflict_409,
		           "a recording is already active; DELETE it first",
		           "io_trace_active");
		return;
	case IoTraceStartCommand::Outcome::GuestBooted:
		send_error(res,
		           httplib::StatusCode::Conflict_409,
		           "the guest booted its own operating system, whose "
		           "INT 21h calls do not pass through this DOS",
		           "guest_os_booted");
		return;
	case IoTraceStartCommand::Outcome::InvalidLimit:
		// The limit was checked before the command was built
		throw std::runtime_error("io trace refused a validated limit");
	}

	auto result      = IoTraceStatusToJson(cmd.status);
	result["status"] = "ok";
	send_json(res, result);
}

void DosIoTraceHandlers::Get(const Request& req, Response& res)
{
	const auto page = ParseIoTracePage(req);

	IoTraceReadCommand cmd(page);
	cmd.WaitForCompletion();
	ThrowIfExecuteFailed(cmd);

	auto records = json::array();
	int sequence = page.since;
	for (const auto& sample : cmd.samples) {
		records.push_back(IoTraceRecordToJson(sample, sequence));
		++sequence;
	}

	auto result          = IoTraceStatusToJson(cmd.status);
	result["since"]      = page.since;
	result["next_since"] = sequence;
	result["records"]    = std::move(records);
	send_json(res, result);
}

void DosIoTraceHandlers::Delete(const Request&, Response& res)
{
	IoTraceClearCommand cmd;
	cmd.WaitForCompletion();
	ThrowIfExecuteFailed(cmd);

	json result;
	result["status"]     = "ok";
	result["was_active"] = cmd.status.is_active;
	result["discarded"]  = cmd.status.saved;
	result["session_id"] = cmd.status.session_id;
	send_json(res, result);
}

} // namespace Webserver
