// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "webserver/bridge.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using Webserver::Bridge;
using Webserver::BridgeNotPumping;
using Webserver::BridgeQueueFull;
using Webserver::BridgeTimeout;
using Webserver::Command;
using Webserver::MaxQueueDepth;
using Webserver::StalePumpThresholdMs;

namespace {

struct ThrowingCommand : Command {
	void Execute() override
	{
		throw std::runtime_error("boom");
	}
};

struct CountingCommand : Command {
	void Execute() override
	{
		executed = true;
	}
	bool executed = false;
};

struct BlockingCommand : Command {
	void Execute() override {}
};

// Every test refreshes the pump timestamp itself rather than relying on
// leftover state from whichever test ran before it - Bridge is a
// process-wide singleton shared across this whole binary.
void RefreshPump()
{
	Bridge::Instance().Open();
	Bridge::Instance().ProcessRequests();
}

// Stays inside Execute() until released, like a long debug/call.
struct GatedCommand : Command {
	void Execute() override
	{
		started = true;
		while (!released) {
			std::this_thread::sleep_for(1ms);
		}
		executed = true;
	}
	std::atomic<bool> started  = false;
	std::atomic<bool> released = false;
	std::atomic<bool> executed = false;
};

struct NestedPumpCommand : Command {
	void Execute() override
	{
		Bridge::Instance().ProcessRequests();
		++num_executions;
	}
	int num_executions = 0;
};

void WaitForQueueDepth(const size_t depth)
{
	while (Bridge::Instance().QueueDepth() < depth) {
		std::this_thread::sleep_for(1ms);
	}
}

void WaitUntil(const std::atomic<bool>& flag)
{
	while (!flag) {
		std::this_thread::sleep_for(1ms);
	}
}

std::string TimeoutMessage(Command& cmd, const uint32_t timeout_ms)
{
	try {
		cmd.WaitForCompletion(timeout_ms);
	} catch (const BridgeTimeout& e) {
		return e.what();
	}
	return {};
}

std::string NotPumpingMessage(Command& cmd, const uint32_t timeout_ms)
{
	try {
		cmd.WaitForCompletion(timeout_ms);
	} catch (const BridgeNotPumping& e) {
		return e.what();
	}
	return {};
}

TEST(BridgeTest, ThrowingExecuteStillDrainsTheBatch)
{
	RefreshPump();

	ThrowingCommand a;
	CountingCommand b;

	std::thread ta([&] { a.WaitForCompletion(2000); });
	std::thread tb([&] { b.WaitForCompletion(2000); });

	while (Bridge::Instance().QueueDepth() < 2) {
		std::this_thread::sleep_for(1ms);
	}
	Bridge::Instance().ProcessRequests();

	ta.join();
	tb.join();

	// b queued after the throwing command a - its Execute() must still
	// run, and the batch must still fully drain (done set, queue
	// cleared, waiters notified) despite a's exception.
	EXPECT_TRUE(b.executed);
	EXPECT_FALSE(a.error.empty());
	EXPECT_NE(a.error.find("boom"), std::string::npos);
}

TEST(BridgeTest, TimedOutCommandIsErasedAndNeverExecutedAfterwards)
{
	RefreshPump();

	CountingCommand cmd;
	EXPECT_THROW(cmd.WaitForCompletion(10), BridgeTimeout);

	// A pump well after the deadline must not reach back and execute a
	// command whose caller already gave up - ExecuteCommand erases a
	// timed-out command from the queue before returning.
	Bridge::Instance().ProcessRequests();
	EXPECT_FALSE(cmd.executed);
}

TEST(BridgeTest, QueueFullIsRefusedWithoutDroppingQueuedCommands)
{
	RefreshPump();

	std::vector<std::unique_ptr<BlockingCommand>> blockers;
	std::vector<std::thread> threads;
	for (size_t i = 0; i < MaxQueueDepth; ++i) {
		blockers.push_back(std::make_unique<BlockingCommand>());
		auto* cmd = blockers.back().get();
		threads.emplace_back([cmd] { cmd->WaitForCompletion(5000); });
	}

	while (Bridge::Instance().QueueDepth() < MaxQueueDepth) {
		std::this_thread::sleep_for(1ms);
	}

	CountingCommand overflow;
	EXPECT_THROW(overflow.WaitForCompletion(1000), BridgeQueueFull);

	// The MaxQueueDepth commands already accepted must still make it
	// through a later pump - refusing the new arrival must not corrupt
	// or drop what was already queued.
	Bridge::Instance().ProcessRequests();
	for (auto& t : threads) {
		t.join();
	}
	for (auto& b : blockers) {
		EXPECT_TRUE(b->error.empty());
	}
}

TEST(BridgeTest, StalePumpIsRefusedFastWithoutQueuing)
{
	// Establish a known-fresh baseline before measuring staleness from
	// it. Without this, a test runner that isolates this test in its
	// own process (ctest's default, one gtest_filter invocation per
	// test) never constructs the Bridge singleton until the sleep
	// below has already elapsed, and the constructor's own
	// last_pump_ms = now() reads as fresh regardless of how long the
	// sleep was - the sleep was never measured against anything.
	RefreshPump();

	// Let the pump go quiet long enough to cross the staleness
	// threshold, then confirm ExecuteCommand refuses immediately -
	// never enqueues, never waits out the command's own timeout -
	// rather than discovering the same fact 5 seconds later.
	std::this_thread::sleep_for(
	        std::chrono::milliseconds(StalePumpThresholdMs + 100));

	CountingCommand cmd;
	const auto start = std::chrono::steady_clock::now();
	EXPECT_THROW(cmd.WaitForCompletion(5000), BridgeNotPumping);
	const auto elapsed = std::chrono::steady_clock::now() - start;

	EXPECT_LT(elapsed, 1000ms);
	EXPECT_EQ(Bridge::Instance().QueueDepth(), 0u);

	RefreshPump(); // leave the singleton fresh for tests that run after
	               // this one
}

// A long Execute() used to hold the mutex ExecuteCommand needs just to
// queue, so a 50 ms request sat there for as long as the other command
// ran.
TEST(BridgeTest, TimeoutIsHonoredWhileAnotherCommandExecutes)
{
	RefreshPump();

	GatedCommand slow;
	std::thread waiter([&] { slow.WaitForCompletion(10000); });
	WaitForQueueDepth(1);
	std::thread pump([] { Bridge::Instance().ProcessRequests(); });
	WaitUntil(slow.started);

	EXPECT_TRUE(Bridge::Instance().IsBusy());

	CountingCommand cmd;
	const auto start   = std::chrono::steady_clock::now();
	const auto message = TimeoutMessage(cmd, 50);
	const auto elapsed = std::chrono::steady_clock::now() - start;

	EXPECT_NE(message.find("busy"), std::string::npos) << message;
	EXPECT_GE(elapsed, 50ms);
	EXPECT_LT(elapsed, 1000ms);
	EXPECT_EQ(Bridge::Instance().QueueDepth(), 0u);

	slow.released = true;
	pump.join();
	waiter.join();
	EXPECT_TRUE(slow.executed);
	EXPECT_FALSE(Bridge::Instance().IsBusy());

	// Its caller is gone, and so is its stack frame in real use
	Bridge::Instance().ProcessRequests();
	EXPECT_FALSE(cmd.executed);
}

TEST(BridgeTest, CommandQueuedDuringExecuteWaitsForTheNextPump)
{
	RefreshPump();

	GatedCommand slow;
	std::thread slow_waiter([&] { slow.WaitForCompletion(10000); });
	WaitForQueueDepth(1);
	std::thread pump([] { Bridge::Instance().ProcessRequests(); });
	WaitUntil(slow.started);

	CountingCommand late;
	std::thread late_waiter([&] { late.WaitForCompletion(10000); });
	WaitForQueueDepth(1);

	slow.released = true;
	pump.join();
	slow_waiter.join();
	EXPECT_EQ(Bridge::Instance().QueueDepth(), 1u);

	Bridge::Instance().ProcessRequests();
	late_waiter.join();
	EXPECT_TRUE(late.executed);
	EXPECT_TRUE(late.error.empty());
}

// The caller owns the command. Returning at the deadline while the
// emulation thread is inside Execute() would destroy it under that
// thread, so the caller has to see the execution through.
TEST(BridgeTest, WaiterOutlastsItsDeadlineWhileItsOwnCommandExecutes)
{
	RefreshPump();

	GatedCommand slow;
	std::atomic<bool> returned = false;
	std::atomic<bool> threw    = false;
	std::thread waiter([&] {
		try {
			slow.WaitForCompletion(20);
		} catch (...) {
			threw = true;
		}
		returned = true;
	});
	WaitForQueueDepth(1);
	std::thread pump([] { Bridge::Instance().ProcessRequests(); });
	WaitUntil(slow.started);

	std::this_thread::sleep_for(100ms);
	EXPECT_FALSE(returned);

	slow.released = true;
	pump.join();
	waiter.join();
	EXPECT_FALSE(threw);
	EXPECT_TRUE(slow.executed);
}

TEST(BridgeTest, BusyPumpIsReportedAsBusyNotPaused)
{
	RefreshPump();

	GatedCommand slow;
	std::thread waiter([&] { slow.WaitForCompletion(10000); });
	WaitForQueueDepth(1);
	std::thread pump([] { Bridge::Instance().ProcessRequests(); });
	WaitUntil(slow.started);

	std::this_thread::sleep_for(
	        std::chrono::milliseconds(StalePumpThresholdMs + 100));

	CountingCommand cmd;
	const auto start   = std::chrono::steady_clock::now();
	const auto message = NotPumpingMessage(cmd, 5000);
	const auto elapsed = std::chrono::steady_clock::now() - start;

	EXPECT_NE(message.find("busy"), std::string::npos) << message;
	EXPECT_EQ(message.find("paused"), std::string::npos) << message;
	EXPECT_LT(elapsed, 1000ms);

	slow.released = true;
	pump.join();
	waiter.join();

	// The time spent executing does not count as a stalled pump
	EXPECT_LE(Bridge::Instance().PumpAgeMs(), StalePumpThresholdMs);
	EXPECT_FALSE(cmd.executed);
}

TEST(BridgeTest, PumpFromInsideExecuteDoesNothing)
{
	RefreshPump();

	NestedPumpCommand nested;
	CountingCommand other;
	std::thread ta([&] { nested.WaitForCompletion(10000); });
	WaitForQueueDepth(1);
	std::thread tb([&] { other.WaitForCompletion(10000); });
	WaitForQueueDepth(2);

	Bridge::Instance().ProcessRequests();
	ta.join();
	tb.join();

	EXPECT_EQ(nested.num_executions, 1);
	EXPECT_TRUE(other.executed);
}

// last_pump_ms can move forward between the two clock reads. As an
// unsigned difference that came out near 2^64.
TEST(BridgeTest, PumpAgeNeverWraps)
{
	RefreshPump();

	std::atomic<bool> stop = false;
	std::thread pump([&] {
		while (!stop) {
			Bridge::Instance().ProcessRequests();
		}
	});

	constexpr int NumReads = 200000;
	uint64_t max_age_ms    = 0;
	for (int i = 0; i < NumReads; ++i) {
		max_age_ms = std::max(max_age_ms, Bridge::Instance().PumpAgeMs());
	}
	stop = true;
	pump.join();

	// Far above anything a starved test runner produces, far below 2^64
	constexpr uint64_t SaneAgeMs = 60000;
	EXPECT_LT(max_age_ms, SaneAgeMs);
}

TEST(BridgeTest, CloseWakesQueuedWaitersWithoutExecutingThem)
{
	RefreshPump();

	CountingCommand cmd;
	std::atomic<bool> got_not_pumping = false;
	const auto start                  = std::chrono::steady_clock::now();
	std::thread waiter([&] {
		try {
			cmd.WaitForCompletion(30000);
		} catch (const BridgeNotPumping&) {
			got_not_pumping = true;
		}
	});
	WaitForQueueDepth(1);

	Bridge::Instance().Close();
	waiter.join();
	const auto elapsed = std::chrono::steady_clock::now() - start;

	EXPECT_TRUE(got_not_pumping);
	EXPECT_LT(elapsed, 5000ms);
	EXPECT_EQ(Bridge::Instance().QueueDepth(), 0u);

	Bridge::Instance().ProcessRequests();
	EXPECT_FALSE(cmd.executed);

	// Closed means closed: a fresh pump does not reopen it
	CountingCommand after_close;
	const auto message = NotPumpingMessage(after_close, 5000);
	EXPECT_NE(message.find("shutting down"), std::string::npos) << message;
	EXPECT_EQ(Bridge::Instance().QueueDepth(), 0u);

	Bridge::Instance().Open();

	CountingCommand after_open;
	std::thread reopened([&] { after_open.WaitForCompletion(10000); });
	WaitForQueueDepth(1);
	Bridge::Instance().ProcessRequests();
	reopened.join();
	EXPECT_TRUE(after_open.executed);
	EXPECT_FALSE(after_close.executed);
}

TEST(BridgeTest, CloseLetsAnExecutingCommandFinish)
{
	RefreshPump();

	GatedCommand slow;
	std::atomic<bool> threw = false;
	std::thread waiter([&] {
		try {
			slow.WaitForCompletion(10000);
		} catch (...) {
			threw = true;
		}
	});
	WaitForQueueDepth(1);
	std::thread pump([] { Bridge::Instance().ProcessRequests(); });
	WaitUntil(slow.started);

	Bridge::Instance().Close();
	std::this_thread::sleep_for(50ms);
	slow.released = true;
	pump.join();
	waiter.join();

	EXPECT_FALSE(threw);
	EXPECT_TRUE(slow.executed);

	Bridge::Instance().Open();
}

} // namespace
