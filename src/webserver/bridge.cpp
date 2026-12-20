// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "bridge.h"

#include <chrono>
#include <deque>
#include <mutex>

namespace Webserver {

namespace {
uint64_t SteadyNowMs()
{
	return static_cast<uint64_t>(
	        std::chrono::duration_cast<std::chrono::milliseconds>(
	                std::chrono::steady_clock::now().time_since_epoch())
	                .count());
}

constexpr auto ShuttingDownMessage = "The emulator is shutting down";
} // namespace

Bridge& Bridge::Instance()
{
	static Bridge instance;
	return instance;
}

Bridge::Bridge()
{
	// Treat "never pumped yet" as fresh, not stale: WEBSERVER_Init() can
	// start accepting connections slightly before normal_loop()'s first
	// tick, and a command queued in that window should get its normal
	// timeout, not an immediate not_pumping refusal.
	last_pump_ms = SteadyNowMs();
}

void Command::WaitForCompletion(const uint32_t timeout_ms)
{
	Bridge::Instance().ExecuteCommand(*this, timeout_ms);
}

void Bridge::ExecuteCommand(Command& cmd, const uint32_t timeout_ms)
{
	std::unique_lock<std::mutex> lock(mtx);

	if (closed) {
		throw BridgeNotPumping(ShuttingDownMessage);
	}

	if (PumpAgeMs() > StalePumpThresholdMs) {
		throw BridgeNotPumping(
		        executing ? "The emulation thread is busy with a "
		                    "long-running command"
			          : "The emulation thread has not processed "
			            "requests recently - it may be paused, "
			            "minimized, or unresponsive");
	}

	if (queue.size() >= MaxQueueDepth) {
		throw BridgeQueueFull(
		        "Too many commands are already queued for the "
		        "emulation thread");
	}

	cmd.done = false;
	queue.push_back(&cmd);

	cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] {
		return cmd.done || closed;
	});

	if (cmd.done) {
		return;
	}

	// Execute() is running on the emulation thread and uses cmd, which
	// lives in our caller's stack frame. Giving up now would destroy it
	// under the emulation thread, so the deadline no longer applies.
	if (executing == &cmd) {
		cv.wait(lock, [&] { return cmd.done; });
		return;
	}

	// Still queued: take it back so no later pump can reach it.
	std::erase(queue, &cmd);

	if (closed) {
		throw BridgeNotPumping(ShuttingDownMessage);
	}
	throw BridgeTimeout(executing ? "Command execution timed out - the emulation "
	                                "thread is busy with another command"
	                              : "Command execution timed out - the emulator may "
	                                "be paused, minimized, or unresponsive");
}

void Bridge::ProcessRequests()
{
	std::unique_lock<std::mutex> lock(mtx);

	// Reached from inside an Execute() that runs guest code. The
	// outer call owns the batch.
	if (executing) {
		return;
	}

	last_pump_ms = SteadyNowMs();

	// Only what is queued now. Commands arriving while these run wait
	// for the next pump, so a steady stream of requests cannot keep
	// the emulation thread in here.
	for (auto remaining = queue.size(); remaining > 0 && !queue.empty();
	     --remaining) {
		if (closed) {
			break;
		}
		auto* cmd = queue.front();
		queue.pop_front();
		executing = cmd;
		is_busy   = true;

		lock.unlock();
		try {
			cmd->Execute();
		} catch (const std::exception& e) {
			cmd->error = e.what();
		} catch (...) {
			cmd->error = "Unknown error executing command";
		}
		lock.lock();

		cmd->done = true;
		executing = nullptr;
		is_busy   = false;
		// The waiter may destroy cmd as soon as it sees done
		cv.notify_all();

		// A long Execute() is not a stalled pump
		last_pump_ms = SteadyNowMs();
	}
}

void Bridge::Close()
{
	{
		const std::lock_guard<std::mutex> lock(mtx);
		closed = true;
	}
	cv.notify_all();
}

void Bridge::Open()
{
	const std::lock_guard<std::mutex> lock(mtx);
	closed       = false;
	last_pump_ms = SteadyNowMs();
}

bool Bridge::IsBusy() const
{
	return is_busy;
}

uint64_t Bridge::PumpAgeMs() const
{
	// The pump can store a newer timestamp between the two reads.
	// Unsigned subtraction would then wrap to a huge age.
	const uint64_t last_ms = last_pump_ms.load();
	const uint64_t now_ms  = SteadyNowMs();
	return now_ms > last_ms ? now_ms - last_ms : 0;
}

size_t Bridge::QueueDepth() const
{
	std::lock_guard<std::mutex> lock(mtx);
	return queue.size();
}

} // namespace Webserver
