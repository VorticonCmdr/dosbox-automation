// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "dos/dos_io_trace.h"

#include <limits>

#include <gtest/gtest.h>

using DosIoTrace::Recorder;
using DosIoTrace::Sample;
using DosIoTrace::StartResult;

namespace {

// A sample of the recorder's current session. Samples are told apart by
// their request.
Sample MakeSample(const Recorder& recorder, const uint32_t request)
{
	Sample sample      = {};
	sample.session_id  = recorder.SessionId();
	sample.request     = request;
	sample.raw_request = request;
	return sample;
}

void RecordMany(Recorder& recorder, const int count)
{
	for (int i = 0; i < count; ++i) {
		recorder.Record(MakeSample(recorder, static_cast<uint32_t>(i)));
	}
}

TEST(DosIoTraceRecorder, StartsIdleAndEmpty)
{
	Recorder recorder;
	EXPECT_FALSE(recorder.IsActive());

	const auto status = recorder.GetStatus();
	EXPECT_FALSE(status.is_active);
	EXPECT_EQ(status.limit, 0);
	EXPECT_EQ(status.saved, 0);
	EXPECT_EQ(status.dropped, 0);
	EXPECT_EQ(status.session_id, 0);
	EXPECT_TRUE(recorder.Samples(0, 10).empty());
}

TEST(DosIoTraceRecorder, IgnoresSamplesWhileIdle)
{
	Recorder recorder;
	recorder.Record(MakeSample(recorder, 1));

	EXPECT_EQ(recorder.GetStatus().saved, 0);
	EXPECT_EQ(recorder.GetStatus().dropped, 0);
}

TEST(DosIoTraceRecorder, SavesSamplesInOrder)
{
	Recorder recorder;
	ASSERT_EQ(recorder.Start(8), StartResult::Started);
	EXPECT_TRUE(recorder.IsActive());
	RecordMany(recorder, 3);

	const auto status = recorder.GetStatus();
	EXPECT_TRUE(status.is_active);
	EXPECT_EQ(status.limit, 8);
	EXPECT_EQ(status.saved, 3);
	EXPECT_EQ(status.dropped, 0);

	const auto samples = recorder.Samples(0, 8);
	ASSERT_EQ(samples.size(), 3u);
	EXPECT_EQ(samples[0].request, 0u);
	EXPECT_EQ(samples[2].request, 2u);
}

TEST(DosIoTraceRecorder, KeepsTheFirstSamplesAndCountsTheRest)
{
	Recorder recorder;
	ASSERT_EQ(recorder.Start(2), StartResult::Started);
	RecordMany(recorder, 7);

	const auto status = recorder.GetStatus();
	EXPECT_EQ(status.saved, 2);
	EXPECT_EQ(status.dropped, 5);

	const auto samples = recorder.Samples(0, 10);
	ASSERT_EQ(samples.size(), 2u);
	EXPECT_EQ(samples[0].request, 0u);
	EXPECT_EQ(samples[1].request, 1u);
}

TEST(DosIoTraceRecorder, HoldsNoMoreThanTheMaximum)
{
	Recorder recorder;
	ASSERT_EQ(recorder.Start(Recorder::MaxSamples), StartResult::Started);
	RecordMany(recorder, Recorder::MaxSamples + 10);

	EXPECT_EQ(recorder.GetStatus().saved, Recorder::MaxSamples);
	EXPECT_EQ(recorder.GetStatus().dropped, 10);
}

TEST(DosIoTraceRecorder, RefusesLimitsOutsideTheRange)
{
	Recorder recorder;
	for (const int limit : {0,
	                        -1,
	                        Recorder::MaxSamples + 1,
	                        std::numeric_limits<int>::max(),
	                        std::numeric_limits<int>::min()}) {
		EXPECT_EQ(recorder.Start(limit), StartResult::InvalidLimit) << limit;
		EXPECT_FALSE(recorder.IsActive()) << limit;
		EXPECT_EQ(recorder.GetStatus().session_id, 0) << limit;
	}
	EXPECT_EQ(recorder.Start(1), StartResult::Started);
}

TEST(DosIoTraceRecorder, SecondStartLeavesTheRunningJournalAlone)
{
	Recorder recorder;
	ASSERT_EQ(recorder.Start(4), StartResult::Started);
	RecordMany(recorder, 2);

	EXPECT_EQ(recorder.Start(100), StartResult::AlreadyActive);
	// Checked ahead of the limit, so a bad one does not hide it
	EXPECT_EQ(recorder.Start(0), StartResult::AlreadyActive);

	const auto status = recorder.GetStatus();
	EXPECT_TRUE(status.is_active);
	EXPECT_EQ(status.limit, 4);
	EXPECT_EQ(status.saved, 2);
	EXPECT_EQ(status.session_id, 1);
}

TEST(DosIoTraceRecorder, StopKeepsTheJournalReadable)
{
	Recorder recorder;
	ASSERT_EQ(recorder.Start(4), StartResult::Started);
	RecordMany(recorder, 2);
	recorder.Stop();
	recorder.Stop();

	EXPECT_FALSE(recorder.IsActive());
	recorder.Record(MakeSample(recorder, 99));

	const auto status = recorder.GetStatus();
	EXPECT_EQ(status.saved, 2);
	EXPECT_EQ(status.dropped, 0);
	EXPECT_EQ(status.limit, 4);
	EXPECT_EQ(recorder.Samples(0, 10).size(), 2u);
}

TEST(DosIoTraceRecorder, ClearDropsTheJournal)
{
	Recorder recorder;
	ASSERT_EQ(recorder.Start(1), StartResult::Started);
	RecordMany(recorder, 3);
	recorder.Clear();
	recorder.Clear();

	const auto status = recorder.GetStatus();
	EXPECT_FALSE(status.is_active);
	EXPECT_EQ(status.limit, 0);
	EXPECT_EQ(status.saved, 0);
	EXPECT_EQ(status.dropped, 0);
	EXPECT_EQ(status.session_id, 1);
	EXPECT_TRUE(recorder.Samples(0, 10).empty());
}

TEST(DosIoTraceRecorder, RestartBeginsEmptyUnderANewSession)
{
	Recorder recorder;
	ASSERT_EQ(recorder.Start(1), StartResult::Started);
	RecordMany(recorder, 3);

	// Once after a stop, which kept the journal, and once after a clear
	recorder.Stop();
	ASSERT_EQ(recorder.Start(5), StartResult::Started);
	auto status = recorder.GetStatus();
	EXPECT_EQ(status.session_id, 2);
	EXPECT_EQ(status.limit, 5);
	EXPECT_EQ(status.saved, 0);
	EXPECT_EQ(status.dropped, 0);

	recorder.Record(MakeSample(recorder, 42));
	recorder.Clear();
	ASSERT_EQ(recorder.Start(5), StartResult::Started);
	status = recorder.GetStatus();
	EXPECT_EQ(status.session_id, 3);
	EXPECT_EQ(status.saved, 0);

	recorder.Record(MakeSample(recorder, 7));
	ASSERT_EQ(recorder.Samples(0, 1).size(), 1u);
	EXPECT_EQ(recorder.Samples(0, 1)[0].request, 7u);
}

TEST(DosIoTraceRecorder, LeavesOutACallThatBeganUnderAnotherSession)
{
	Recorder recorder;
	ASSERT_EQ(recorder.Start(4), StartResult::Started);
	const auto begun_in_first = MakeSample(recorder, 1);

	// The recording is replaced while the call is still in its disk delay
	recorder.Clear();
	ASSERT_EQ(recorder.Start(4), StartResult::Started);
	recorder.Record(begun_in_first);

	EXPECT_EQ(recorder.GetStatus().saved, 0);
	EXPECT_EQ(recorder.GetStatus().dropped, 0);

	// Also when the journal is full: it is not one of its drops
	RecordMany(recorder, 4);
	recorder.Record(begun_in_first);
	EXPECT_EQ(recorder.GetStatus().dropped, 0);

	// A sample that never saw a recording
	recorder.Record(Sample{});
	EXPECT_EQ(recorder.GetStatus().dropped, 0);
}

TEST(DosIoTraceRecorder, PagesThroughTheJournal)
{
	Recorder recorder;
	ASSERT_EQ(recorder.Start(10), StartResult::Started);
	RecordMany(recorder, 10);

	const auto first = recorder.Samples(0, 4);
	ASSERT_EQ(first.size(), 4u);
	EXPECT_EQ(first[0].request, 0u);
	EXPECT_EQ(first[3].request, 3u);

	const auto middle = recorder.Samples(4, 4);
	ASSERT_EQ(middle.size(), 4u);
	EXPECT_EQ(middle[0].request, 4u);

	const auto last = recorder.Samples(8, 4);
	ASSERT_EQ(last.size(), 2u);
	EXPECT_EQ(last[1].request, 9u);

	EXPECT_TRUE(recorder.Samples(10, 4).empty());
}

TEST(DosIoTraceRecorder, PagingSurvivesHostileArguments)
{
	Recorder recorder;
	ASSERT_EQ(recorder.Start(4), StartResult::Started);
	RecordMany(recorder, 4);

	constexpr auto IntMax = std::numeric_limits<int>::max();
	constexpr auto IntMin = std::numeric_limits<int>::min();

	EXPECT_TRUE(recorder.Samples(-1, 4).empty());
	EXPECT_TRUE(recorder.Samples(IntMin, 4).empty());
	EXPECT_TRUE(recorder.Samples(IntMax, 4).empty());
	EXPECT_TRUE(recorder.Samples(4, 1).empty());
	EXPECT_TRUE(recorder.Samples(0, 0).empty());
	EXPECT_TRUE(recorder.Samples(0, -1).empty());
	EXPECT_TRUE(recorder.Samples(0, IntMin).empty());

	// first + max_count must not be added up: it would overflow
	EXPECT_EQ(recorder.Samples(0, IntMax).size(), 4u);
	EXPECT_EQ(recorder.Samples(3, IntMax).size(), 1u);
}

} // namespace
