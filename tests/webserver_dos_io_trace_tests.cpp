// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "webserver/private/dos_io_trace.h"

#include <stdexcept>
#include <string>

#include <gtest/gtest.h>

#include "json/json.h"

using DosIoTrace::Recorder;
using DosIoTrace::Sample;
using Webserver::DosIoTraceHandlers;
using Webserver::IoTraceClearCommand;
using Webserver::IoTracePage;
using Webserver::IoTraceReadCommand;
using Webserver::IoTraceRecordToJson;
using Webserver::IoTraceStartCommand;
using Webserver::IoTraceStatusToJson;
using Webserver::MaxIoTracePageRecords;
using Webserver::ParseIoTracePage;
using Webserver::ParseIoTraceStartLimit;

namespace {

// -- POST body --

TEST(IoTraceStartLimit, DefaultsWithoutALimit)
{
	EXPECT_EQ(ParseIoTraceStartLimit(""), Recorder::DefaultLimit);
	EXPECT_EQ(ParseIoTraceStartLimit("{}"), Recorder::DefaultLimit);
}

TEST(IoTraceStartLimit, AcceptsTheWholeRange)
{
	EXPECT_EQ(ParseIoTraceStartLimit(R"({"limit": 1})"), 1);
	EXPECT_EQ(ParseIoTraceStartLimit(R"({"limit": 300})"), 300);
	EXPECT_EQ(ParseIoTraceStartLimit(R"({"limit": 4096})"), Recorder::MaxSamples);
}

TEST(IoTraceStartLimit, RejectsLimitsOutsideTheRange)
{
	for (const char* body : {R"({"limit": 0})",
	                         R"({"limit": -1})",
	                         R"({"limit": 4097})",
	                         R"({"limit": 4294967297})",
	                         R"({"limit": 9223372036854775808})",
	                         R"({"limit": 18446744073709551617})",
	                         R"({"limit": -9223372036854775808})"}) {
		EXPECT_THROW(ParseIoTraceStartLimit(body), std::invalid_argument)
		        << body;
	}
}

TEST(IoTraceStartLimit, RejectsValuesThatWouldBeConverted)
{
	for (const char* body : {R"({"limit": "5"})",
	                         R"({"limit": 5.0})",
	                         R"({"limit": 1e2})",
	                         R"({"limit": true})",
	                         R"({"limit": null})",
	                         R"({"limit": [5]})",
	                         R"({"limit": {"value": 5}})"}) {
		EXPECT_THROW(ParseIoTraceStartLimit(body), std::invalid_argument)
		        << body;
	}
}

TEST(IoTraceStartLimit, RejectsUnknownFields)
{
	// A misspelt limit must not record with the default, and there is
	// no way to name an output file
	for (const char* body : {R"({"limt": 5})",
	                         R"({"limit": 5, "path": "/etc/passwd"})",
	                         R"({"LIMIT": 5})"}) {
		EXPECT_THROW(ParseIoTraceStartLimit(body), std::invalid_argument)
		        << body;
	}
}

TEST(IoTraceStartLimit, RejectsBodiesThatAreNotAnObject)
{
	for (const char* body : {"5", "[5]", "\"limit\"", "null", "true"}) {
		EXPECT_THROW(ParseIoTraceStartLimit(body), std::invalid_argument)
		        << body;
	}
	for (const char* body : {"{", R"({"limit": )", "limit=5", " "}) {
		EXPECT_THROW(ParseIoTraceStartLimit(body), nlohmann::json::parse_error)
		        << body;
	}
}

TEST(IoTraceStartHandler, RejectsBeforeACommandIsBuilt)
{
	// No Bridge is pumping here, so reaching the command would time out
	// with a different exception
	httplib::Request req;
	req.body = R"({"limit": 0})";
	httplib::Response res;
	EXPECT_THROW(DosIoTraceHandlers::Post(req, res), std::invalid_argument);
}

// -- GET query --

IoTracePage PageFor(const std::string& since, const std::string& count)
{
	httplib::Request req;
	if (since != "-") {
		req.params.emplace("since", since);
	}
	if (count != "-") {
		req.params.emplace("count", count);
	}
	return ParseIoTracePage(req);
}

TEST(IoTracePageParams, DefaultsToTheFirstFullPage)
{
	const auto page = PageFor("-", "-");
	EXPECT_EQ(page.since, 0);
	EXPECT_EQ(page.count, MaxIoTracePageRecords);
}

TEST(IoTracePageParams, AcceptsTheWholeRange)
{
	EXPECT_EQ(PageFor("0", "1").since, 0);
	EXPECT_EQ(PageFor("0", "1").count, 1);
	EXPECT_EQ(PageFor("4096", "256").since, Recorder::MaxSamples);
	EXPECT_EQ(PageFor("4096", "256").count, MaxIoTracePageRecords);
	EXPECT_EQ(PageFor("17", "-").count, MaxIoTracePageRecords);
}

TEST(IoTracePageParams, RejectsSinceOutsideTheJournal)
{
	for (const char* since :
	     {"-1", "4097", "4294967296", "99999999999999999999", "", "abc", "1.5", "5x", " 5"}) {
		EXPECT_THROW(PageFor(since, "-"), std::invalid_argument) << since;
	}
}

TEST(IoTracePageParams, RejectsCountOutsideOnePage)
{
	for (const char* count :
	     {"0", "-1", "257", "4096", "99999999999999999999", "", "all", "1e2"}) {
		EXPECT_THROW(PageFor("-", count), std::invalid_argument) << count;
	}
}

// -- JSON --

TEST(IoTraceJson, StatusCarriesEveryCounter)
{
	DosIoTrace::Status status = {};
	status.is_active          = true;
	status.limit              = 16;
	status.saved              = 3;
	status.dropped            = 5000000000;
	status.session_id         = 7;

	const auto j = IoTraceStatusToJson(status);
	EXPECT_EQ(j["active"], true);
	EXPECT_EQ(j["limit"], 16);
	EXPECT_EQ(j["saved"], 3);
	EXPECT_EQ(j["dropped"], 5000000000);
	EXPECT_EQ(j["session_id"], 7);
}

TEST(IoTraceJson, SuccessfulReadOnADrive)
{
	Sample sample      = {};
	sample.kind        = DosIoTrace::Kind::Read;
	sample.handle      = 5;
	sample.caller      = DosIoTrace::Caller{0x1234, 0x0129};
	sample.raw_request = 0xFFFF;
	sample.request     = 0xFFF8;
	sample.result      = 1024;
	sample.success     = true;
	sample.disk = DosIoTrace::Disk{2, DiskType::CdRom, DiskSpeed::Slow};
	sample.cycles_before_io     = 3000;
	sample.cycles_before_modify = 2990;
	sample.cycles_after         = 5;
	sample.cycle_left           = 1500;
	sample.pic_before_ms        = 10.25;
	sample.pic_after_ms         = 10.5;

	const auto j = IoTraceRecordToJson(sample, 41);
	EXPECT_EQ(j["sequence"], 41);
	EXPECT_EQ(j["kind"], "read");
	EXPECT_TRUE(j["seek_origin"].is_null());
	EXPECT_EQ(j["handle"], 5);
	EXPECT_EQ(j["caller"]["cs"], 0x1234);
	EXPECT_EQ(j["caller"]["ip"], 0x0129);
	EXPECT_EQ(j["raw_request"], 0xFFFF);
	EXPECT_EQ(j["request"], 0xFFF8);
	EXPECT_EQ(j["success"], true);
	EXPECT_EQ(j["result"], 1024);
	EXPECT_TRUE(j["dos_error"].is_null());
	EXPECT_EQ(j["drive"], "C");
	EXPECT_EQ(j["disk_type"], "cdrom");
	EXPECT_EQ(j["disk_speed"], "slow");
	EXPECT_EQ(j["cycles_before_io"], 3000);
	EXPECT_EQ(j["cycles_before_modify"], 2990);
	EXPECT_EQ(j["cycles_after"], 5);
	EXPECT_EQ(j["cycle_left"], 1500);
	EXPECT_EQ(j["pic_before_ms"], 10.25);
	EXPECT_EQ(j["pic_after_ms"], 10.5);
}

TEST(IoTraceJson, FailedSeekWithoutDriveOrCaller)
{
	Sample sample      = {};
	sample.kind        = DosIoTrace::Kind::Seek;
	sample.seek_origin = 7;
	sample.raw_request = 0xFFFFFFF8;
	sample.request     = 0xFFFFFFF8;
	sample.result      = 6;
	sample.success     = false;

	const auto j = IoTraceRecordToJson(sample, 0);
	EXPECT_EQ(j["kind"], "seek");
	EXPECT_EQ(j["seek_origin"], 7);
	EXPECT_EQ(j["raw_request"], 0xFFFFFFF8u);
	EXPECT_EQ(j["success"], false);
	// The error code is not offered as a result
	EXPECT_TRUE(j["result"].is_null());
	EXPECT_EQ(j["dos_error"], 6);
	EXPECT_TRUE(j["caller"].is_null());
	EXPECT_TRUE(j["drive"].is_null());
	EXPECT_TRUE(j["disk_type"].is_null());
	EXPECT_TRUE(j["disk_speed"].is_null());
}

TEST(IoTraceJson, NamesEveryDiskType)
{
	Sample sample = {};
	sample.disk = DosIoTrace::Disk{0, DiskType::Floppy, DiskSpeed::Maximum};
	EXPECT_EQ(IoTraceRecordToJson(sample, 0)["drive"], "A");
	EXPECT_EQ(IoTraceRecordToJson(sample, 0)["disk_type"], "floppy");

	sample.disk = DosIoTrace::Disk{25, DiskType::HardDisk, DiskSpeed::Fast};
	EXPECT_EQ(IoTraceRecordToJson(sample, 0)["drive"], "Z");
	EXPECT_EQ(IoTraceRecordToJson(sample, 0)["disk_type"], "hard_disk");
	EXPECT_EQ(IoTraceRecordToJson(sample, 0)["disk_speed"], "fast");
}

// -- Commands, run the way the Bridge runs them --

class IoTraceCommands : public ::testing::Test {
protected:
	void SetUp() override
	{
		DosIoTrace::recorder.Clear();
	}
	void TearDown() override
	{
		DosIoTrace::recorder.Clear();
	}
};

TEST_F(IoTraceCommands, StartReadAndClear)
{
	IoTraceStartCommand start(3);
	start.Execute();
	EXPECT_EQ(start.outcome, IoTraceStartCommand::Outcome::Started);
	EXPECT_TRUE(start.status.is_active);
	EXPECT_EQ(start.status.limit, 3);

	for (uint32_t i = 0; i < 5; ++i) {
		Sample sample     = {};
		sample.session_id = DosIoTrace::recorder.SessionId();
		sample.request    = i;
		DosIoTrace::recorder.Record(sample);
	}

	IoTraceReadCommand read(IoTracePage{1, 10});
	read.Execute();
	EXPECT_EQ(read.status.saved, 3);
	EXPECT_EQ(read.status.dropped, 2);
	ASSERT_EQ(read.samples.size(), 2u);
	EXPECT_EQ(read.samples[0].request, 1u);
	EXPECT_EQ(read.samples[1].request, 2u);

	IoTraceClearCommand clear;
	clear.Execute();
	EXPECT_TRUE(clear.status.is_active);
	EXPECT_EQ(clear.status.saved, 3);
	EXPECT_FALSE(DosIoTrace::recorder.IsActive());

	IoTraceClearCommand again;
	again.Execute();
	EXPECT_FALSE(again.status.is_active);
	EXPECT_EQ(again.status.saved, 0);
}

TEST_F(IoTraceCommands, SecondStartIsRefused)
{
	IoTraceStartCommand first(3);
	first.Execute();
	ASSERT_EQ(first.outcome, IoTraceStartCommand::Outcome::Started);

	IoTraceStartCommand second(100);
	second.Execute();
	EXPECT_EQ(second.outcome, IoTraceStartCommand::Outcome::AlreadyActive);
	EXPECT_EQ(second.status.limit, 3);
	EXPECT_EQ(second.status.session_id, first.status.session_id);
}

TEST_F(IoTraceCommands, UnvalidatedLimitDoesNotStart)
{
	// Handlers never build one of these; the recorder checks again
	IoTraceStartCommand start(Recorder::MaxSamples + 1);
	start.Execute();
	EXPECT_EQ(start.outcome, IoTraceStartCommand::Outcome::InvalidLimit);
	EXPECT_FALSE(DosIoTrace::recorder.IsActive());
}

TEST_F(IoTraceCommands, ReadPastTheEndIsEmpty)
{
	IoTraceStartCommand start(3);
	start.Execute();

	IoTraceReadCommand read(
	        IoTracePage{Recorder::MaxSamples, MaxIoTracePageRecords});
	read.Execute();
	EXPECT_TRUE(read.samples.empty());
	EXPECT_TRUE(read.status.is_active);
}

} // namespace
