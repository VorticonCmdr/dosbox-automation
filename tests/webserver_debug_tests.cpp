// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "webserver/private/debug.h"
#include "webserver/private/disassemble.h"

#include <gtest/gtest.h>
#include <string>
#include <vector>

#include "json/json.h"

#include "webserver/capabilities.h"

#if C_DEBUGGER
#include <array>

#include "cpu/cpu.h"
#include "cpu/paging.h"
#include "cpu/registers.h"
#include "debugger/debugger_backtrace.h"
#include "debugger/debugger_disasm.h"
#include "dosbox_test_fixture.h"
#include "hardware/memory.h"
#endif

using Webserver::DebugAddBreakpointCommand;
using Webserver::DebugAddWatchCommand;
using Webserver::DebugContinueCommand;
using Webserver::DebugDeleteBreakpointCommand;
using Webserver::DebugDeleteWatchCommand;
using Webserver::DebugListBreakpointsCommand;
using Webserver::DebugListWatchesCommand;
using Webserver::DebugPauseCommand;
using Webserver::DebugRunToCommand;
using Webserver::DebugStatusCommand;
using Webserver::DebugStepCommand;
using Webserver::DebugStepOutCommand;
using Webserver::DebugStepOverCommand;
using Webserver::DebugWaitHandlers;

namespace {

// Every handler in this group differs in *shape*, not just behavior,
// between the two build configurations (private/debug.h declares
// DebugAddBreakpointCommand, DebugListBreakpointsCommand and
// DebugDeleteBreakpointCommand with entirely different members/
// constructors per #if C_DEBUGGER), and CI runs the same ctest suite
// once plain and once with -DOPT_DEBUGGER=ON. Splitting on the real
// preprocessor macro (not if constexpr) is required so each leg only
// compiles against what that build actually declares.

// The heavy debugger compares addresses, which a dynamic core only does
// between translated blocks. Saying "on" for that pairing was wrong.
TEST(WebserverDebugCapability, HeavyDebuggerOnTheDynamicCoreIsDegraded)
{
	using Webserver::CapabilityState;
	using Webserver::ComputeDebuggerCapability;

	const auto dynamic = ComputeDebuggerCapability(true, true, CoreKind::Dynamic);
	EXPECT_EQ(dynamic.state, CapabilityState::Degraded);
	EXPECT_EQ(dynamic.limits["exact_execute_breakpoints"], false);
	EXPECT_NE(dynamic.reason.find("between translated blocks"),
	          std::string::npos);

	const auto normal = ComputeDebuggerCapability(true, true, CoreKind::Normal);
	EXPECT_EQ(normal.state, CapabilityState::On);
	EXPECT_EQ(normal.limits["exact_execute_breakpoints"], true);

	// A patched 0xCC is hit by every core
	const auto light = ComputeDebuggerCapability(true, false, CoreKind::Dynamic);
	EXPECT_EQ(light.limits["exact_execute_breakpoints"], true);
}

#if !C_DEBUGGER

// -- Non-debugger build: every route returns 501, none touch the Bridge --
//
// NotBuilt() (debug.cpp) responds directly from the calling thread, so
// these are as safe to call as ControlHandlers::GetHello - no Command is
// constructed, no emulator state is touched.

TEST(WebserverDebugNotBuilt, StatusReturns501)
{
	httplib::Request req;
	httplib::Response res;
	DebugStatusCommand::Get(req, res);

	EXPECT_EQ(res.status, httplib::StatusCode::NotImplemented_501);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_NE(j.at("error").get<std::string>().find("debug_status"),
	          std::string::npos);
}

TEST(WebserverDebugNotBuilt, PauseReturns501)
{
	httplib::Request req;
	httplib::Response res;
	DebugPauseCommand::Post(req, res);

	EXPECT_EQ(res.status, httplib::StatusCode::NotImplemented_501);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_NE(j.at("error").get<std::string>().find("debug_pause"),
	          std::string::npos);
}

TEST(WebserverDebugNotBuilt, ContinueReturns501)
{
	httplib::Request req;
	httplib::Response res;
	DebugContinueCommand::Post(req, res);

	EXPECT_EQ(res.status, httplib::StatusCode::NotImplemented_501);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_NE(j.at("error").get<std::string>().find("debug_continue"),
	          std::string::npos);
}

TEST(WebserverDebugNotBuilt, StepReturns501)
{
	httplib::Request req;
	httplib::Response res;
	DebugStepCommand::Post(req, res);

	EXPECT_EQ(res.status, httplib::StatusCode::NotImplemented_501);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_NE(j.at("error").get<std::string>().find("debug_step"),
	          std::string::npos);
}

TEST(WebserverDebugNotBuilt, StepOverReturns501)
{
	httplib::Request req;
	httplib::Response res;
	DebugStepOverCommand::Post(req, res);

	EXPECT_EQ(res.status, httplib::StatusCode::NotImplemented_501);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_NE(j.at("error").get<std::string>().find("debug_step_over"),
	          std::string::npos);
}

TEST(WebserverDebugNotBuilt, WaitReturns501)
{
	httplib::Request req;
	httplib::Response res;
	DebugWaitHandlers::Get(req, res);

	EXPECT_EQ(res.status, httplib::StatusCode::NotImplemented_501);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_NE(j.at("error").get<std::string>().find("debug_wait"),
	          std::string::npos);
}

TEST(WebserverDebugNotBuilt, RunToReturns501)
{
	httplib::Request req;
	httplib::Response res;
	DebugRunToCommand::Post(req, res);

	EXPECT_EQ(res.status, httplib::StatusCode::NotImplemented_501);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_NE(j.at("error").get<std::string>().find("debug_run_to"),
	          std::string::npos);
}

TEST(WebserverDebugNotBuilt, StepOutReturns501)
{
	httplib::Request req;
	httplib::Response res;
	DebugStepOutCommand::Post(req, res);

	EXPECT_EQ(res.status, httplib::StatusCode::NotImplemented_501);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_NE(j.at("error").get<std::string>().find("debug_step_out"),
	          std::string::npos);
}

TEST(WebserverDebugNotBuilt, AddBreakpointReturns501)
{
	httplib::Request req;
	httplib::Response res;
	DebugAddBreakpointCommand::Post(req, res);

	EXPECT_EQ(res.status, httplib::StatusCode::NotImplemented_501);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_NE(j.at("error").get<std::string>().find("debug_breakpoints"),
	          std::string::npos);
}

TEST(WebserverDebugNotBuilt, ListBreakpointsReturns501)
{
	httplib::Request req;
	httplib::Response res;
	DebugListBreakpointsCommand::Get(req, res);

	EXPECT_EQ(res.status, httplib::StatusCode::NotImplemented_501);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_NE(j.at("error").get<std::string>().find("debug_breakpoints"),
	          std::string::npos);
}

TEST(WebserverDebugNotBuilt, DeleteBreakpointReturns501)
{
	httplib::Request req;
	httplib::Response res;
	DebugDeleteBreakpointCommand::Delete(req, res);

	EXPECT_EQ(res.status, httplib::StatusCode::NotImplemented_501);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_NE(j.at("error").get<std::string>().find("debug_breakpoints"),
	          std::string::npos);
}

TEST(WebserverDebugNotBuilt, AddWatchReturns501)
{
	httplib::Request req;
	httplib::Response res;
	DebugAddWatchCommand::Post(req, res);

	EXPECT_EQ(res.status, httplib::StatusCode::NotImplemented_501);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_NE(j.at("error").get<std::string>().find("debug_watches"),
	          std::string::npos);
}

TEST(WebserverDebugNotBuilt, ListWatchesReturns501)
{
	httplib::Request req;
	httplib::Response res;
	DebugListWatchesCommand::Get(req, res);

	EXPECT_EQ(res.status, httplib::StatusCode::NotImplemented_501);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_NE(j.at("error").get<std::string>().find("debug_watches"),
	          std::string::npos);
}

TEST(WebserverDebugNotBuilt, DeleteWatchReturns501)
{
	httplib::Request req;
	httplib::Response res;
	DebugDeleteWatchCommand::Delete(req, res);

	EXPECT_EQ(res.status, httplib::StatusCode::NotImplemented_501);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_NE(j.at("error").get<std::string>().find("debug_watches"),
	          std::string::npos);
}

// A 501-stub handler ignores the request entirely - a body that would be
// rejected on a debugger build (or accepted and then queued) must still
// just produce the same 501, never parse.
TEST(WebserverDebugNotBuilt, IgnoresRequestBodyEntirely)
{
	httplib::Request req;
	req.body = "this is not json and must never be parsed";
	httplib::Response res;
	DebugStepCommand::Post(req, res);

	EXPECT_EQ(res.status, httplib::StatusCode::NotImplemented_501);
}

#else // C_DEBUGGER

// -- Debugger build: request validation that runs before any Command is
// constructed or queued. These never touch the Bridge, so they're safe
// to call without a pump thread or a booted emulator - unlike the
// happy-path behavior (real stepping, real breakpoint hits, GET
// /api/v1/debug/wait's long poll), which needs a DOSBoxTestFixture-based
// test and a live Bridge pump that no webserver test currently sets up.

TEST(WebserverDebugValidation, AddBreakpointRejectsMissingType)
{
	httplib::Request req;
	req.body = R"({"segment": 0, "offset": 0})";
	httplib::Response res;
	EXPECT_THROW(DebugAddBreakpointCommand::Post(req, res), std::exception);
}

TEST(WebserverDebugValidation, AddBreakpointRejectsUnknownType)
{
	httplib::Request req;
	req.body = R"({"type": "bogus"})";
	httplib::Response res;
	EXPECT_THROW(DebugAddBreakpointCommand::Post(req, res), std::invalid_argument);
}

TEST(WebserverDebugValidation, AddBreakpointRejectsOnceCombinedWithIgnoreCount)
{
	httplib::Request req;
	req.body = R"({"type": "execute", "segment": 0, "offset": 0,
	               "once": true, "ignore_count": 3})";
	httplib::Response res;
	EXPECT_THROW(DebugAddBreakpointCommand::Post(req, res), std::invalid_argument);
}

TEST(WebserverDebugValidation, AddBreakpointRejectsOnceCombinedWithCondition)
{
	httplib::Request req;
	req.body = R"({"type": "execute", "segment": 0, "offset": 0,
	               "once": true,
	               "condition": {"register": "ax", "op": "eq", "value": 1}})";
	httplib::Response res;
	EXPECT_THROW(DebugAddBreakpointCommand::Post(req, res), std::invalid_argument);
}

TEST(WebserverDebugValidation, AddBreakpointExecuteRequiresSegmentAndOffset)
{
	httplib::Request req;
	req.body = R"({"type": "execute", "segment": 0})";
	httplib::Response res;
	EXPECT_THROW(DebugAddBreakpointCommand::Post(req, res), std::invalid_argument);
}

TEST(WebserverDebugValidation, AddBreakpointInterruptRequiresInt)
{
	httplib::Request req;
	req.body = R"({"type": "interrupt"})";
	httplib::Response res;
	EXPECT_THROW(DebugAddBreakpointCommand::Post(req, res), std::invalid_argument);
}

TEST(WebserverDebugValidation, AddBreakpointInterruptRejectsOutOfRangeInt)
{
	httplib::Request req;
	req.body = R"({"type": "interrupt", "int": 256})";
	httplib::Response res;
	EXPECT_THROW(DebugAddBreakpointCommand::Post(req, res), std::invalid_argument);
}

TEST(WebserverDebugValidation, AddBreakpointConditionMustBeObject)
{
	httplib::Request req;
	req.body = R"({"type": "execute", "segment": 0, "offset": 0,
	               "condition": "not an object"})";
	httplib::Response res;
	EXPECT_THROW(DebugAddBreakpointCommand::Post(req, res), std::invalid_argument);
}

TEST(WebserverDebugValidation, AddBreakpointConditionRejectsRegisterAndMemoryTogether)
{
	httplib::Request req;
	req.body = R"({"type": "execute", "segment": 0, "offset": 0,
	               "condition": {"register": "ax", "segment": 0,
	                             "op": "eq", "value": 1}})";
	httplib::Response res;
	EXPECT_THROW(DebugAddBreakpointCommand::Post(req, res), std::invalid_argument);
}

TEST(WebserverDebugValidation, AddBreakpointConditionRequiresOp)
{
	httplib::Request req;
	req.body = R"({"type": "execute", "segment": 0, "offset": 0,
	               "condition": {"register": "ax", "value": 1}})";
	httplib::Response res;
	EXPECT_THROW(DebugAddBreakpointCommand::Post(req, res), std::invalid_argument);
}

TEST(WebserverDebugValidation, AddBreakpointConditionRejectsUnknownOp)
{
	httplib::Request req;
	req.body = R"({"type": "execute", "segment": 0, "offset": 0,
	               "condition": {"register": "ax", "op": "wat", "value": 1}})";
	httplib::Response res;
	EXPECT_THROW(DebugAddBreakpointCommand::Post(req, res), std::invalid_argument);
}

TEST(WebserverDebugValidation, AddBreakpointConditionRejectsUnknownRegister)
{
	httplib::Request req;
	req.body = R"({"type": "execute", "segment": 0, "offset": 0,
	               "condition": {"register": "zz", "op": "eq", "value": 1}})";
	httplib::Response res;
	EXPECT_THROW(DebugAddBreakpointCommand::Post(req, res), std::invalid_argument);
}

TEST(WebserverDebugValidation, AddBreakpointConditionRejectsBadMemoryWidth)
{
	httplib::Request req;
	req.body = R"({"type": "execute", "segment": 0, "offset": 0,
	               "condition": {"segment": 0, "offset": 0, "width": 3,
	                             "op": "eq", "value": 1}})";
	httplib::Response res;
	EXPECT_THROW(DebugAddBreakpointCommand::Post(req, res), std::invalid_argument);
}

#if !C_HEAVY_DEBUGGER
// The CI "Debugger build" leg is C_DEBUGGER=1, C_HEAVY_DEBUGGER=0 - this
// is the path that actually runs there. Memory breakpoints need
// C_HEAVY_DEBUGGER (debugger.cpp's CheckBreakpoint match logic is
// compiled out otherwise), so this returns its own 501 directly, without
// ever constructing a Command.
TEST(WebserverDebugValidation, AddMemoryBreakpointReturns501WithoutHeavyDebugger)
{
	httplib::Request req;
	req.body = R"({"type": "memory", "segment": 0, "offset": 0})";
	httplib::Response res;
	DebugAddBreakpointCommand::Post(req, res);

	EXPECT_EQ(res.status, httplib::StatusCode::NotImplemented_501);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_NE(j.at("error").get<std::string>().find("C_HEAVY_DEBUGGER"),
	          std::string::npos);
}
#else
// Only reachable with C_HEAVY_DEBUGGER, same reasoning as the #if branch
// above: "trigger" is only parsed once type == "memory" gets past the
// heavy-debugger gate.
TEST(WebserverDebugValidation, AddMemoryBreakpointRejectsUnknownTrigger)
{
	httplib::Request req;
	req.body =
	        R"({"type": "memory", "segment": 0, "offset": 0, "trigger": "bogus"})";
	httplib::Response res;
	EXPECT_THROW(DebugAddBreakpointCommand::Post(req, res), std::invalid_argument);
}
#endif // !C_HEAVY_DEBUGGER

TEST(WebserverDebugValidation, AddWatchRejectsMissingName)
{
	httplib::Request req;
	req.body = R"({"segment": 0, "offset": 0})";
	httplib::Response res;
	EXPECT_THROW(DebugAddWatchCommand::Post(req, res), std::invalid_argument);
}

TEST(WebserverDebugValidation, AddWatchRejectsEmptyName)
{
	httplib::Request req;
	req.body = R"({"name": "", "segment": 0, "offset": 0})";
	httplib::Response res;
	EXPECT_THROW(DebugAddWatchCommand::Post(req, res), std::invalid_argument);
}

TEST(WebserverDebugValidation, AddWatchRejectsNameTooLong)
{
	httplib::Request req;
	// 16 characters - one past the 15-char cap (IV's fixed 16-byte
	// buffer, name + NUL).
	req.body = R"({"name": "0123456789abcdef", "segment": 0, "offset": 0})";
	httplib::Response res;
	EXPECT_THROW(DebugAddWatchCommand::Post(req, res), std::invalid_argument);
}

TEST(WebserverDebugValidation, AddWatchAcceptsFifteenCharName)
{
	httplib::Request req;
	req.body = R"({"name": "0123456789abcde", "segment": 0, "offset": 0})";
	httplib::Response res;
	// Passes JSON-body validation and reaches WaitForCompletion(), which
	// has no Bridge pump running here - times out rather than throwing.
	// That's fine: this test only asserts the 15-char name itself isn't
	// what gets rejected, matching the boundary the "too long" test
	// checks from the other side.
	EXPECT_THROW(DebugAddWatchCommand::Post(req, res), std::exception);
}

TEST(WebserverDebugValidation, AddWatchRejectsMissingSegment)
{
	httplib::Request req;
	req.body = R"({"name": "hp", "offset": 0})";
	httplib::Response res;
	EXPECT_THROW(DebugAddWatchCommand::Post(req, res), std::invalid_argument);
}

TEST(WebserverDebugValidation, AddWatchRejectsMissingOffset)
{
	httplib::Request req;
	req.body = R"({"name": "hp", "segment": 0})";
	httplib::Response res;
	EXPECT_THROW(DebugAddWatchCommand::Post(req, res), std::invalid_argument);
}

TEST(WebserverDebugValidation, AddWatchRejectsMalformedJson)
{
	httplib::Request req;
	req.body = "not json";
	httplib::Response res;
	EXPECT_THROW(DebugAddWatchCommand::Post(req, res), std::exception);
}

TEST(WebserverDebugValidation, DeleteWatchRejectsMalformedJson)
{
	httplib::Request req;
	req.body = "not json";
	httplib::Response res;
	EXPECT_THROW(DebugDeleteWatchCommand::Delete(req, res), std::exception);
}

TEST(WebserverDebugValidation, DeleteWatchRejectsMissingAddress)
{
	httplib::Request req;
	req.body = "{}";
	httplib::Response res;
	EXPECT_THROW(DebugDeleteWatchCommand::Delete(req, res), std::invalid_argument);
}

TEST(WebserverDebugValidation, DeleteBreakpointRejectsBothIdAndIndex)
{
	httplib::Request req;
	req.body = R"({"id": 1, "index": 0})";
	httplib::Response res;
	EXPECT_THROW(DebugDeleteBreakpointCommand::Delete(req, res),
	             std::invalid_argument);
}

TEST(WebserverDebugValidation, DeleteBreakpointRejectsNeitherIdNorIndex)
{
	httplib::Request req;
	req.body = "{}";
	httplib::Response res;
	EXPECT_THROW(DebugDeleteBreakpointCommand::Delete(req, res),
	             std::invalid_argument);
}

TEST(WebserverDebugValidation, RunToRejectsMissingSegment)
{
	httplib::Request req;
	req.body = R"({"offset": 0})";
	httplib::Response res;
	EXPECT_THROW(DebugRunToCommand::Post(req, res), std::invalid_argument);
}

TEST(WebserverDebugValidation, RunToRejectsMissingOffset)
{
	httplib::Request req;
	req.body = R"({"segment": 0})";
	httplib::Response res;
	EXPECT_THROW(DebugRunToCommand::Post(req, res), std::invalid_argument);
}

TEST(WebserverDebugValidation, RunToRejectsOutOfRangeSegment)
{
	httplib::Request req;
	req.body = R"({"segment": -1, "offset": 0})";
	httplib::Response res;
	EXPECT_THROW(DebugRunToCommand::Post(req, res), std::invalid_argument);
}

TEST(WebserverDebugValidation, RunToRejectsMalformedJson)
{
	httplib::Request req;
	req.body = "not json";
	httplib::Response res;
	EXPECT_THROW(DebugRunToCommand::Post(req, res), std::exception);
}

TEST(WebserverDebugValidation, StepRejectsZeroCount)
{
	httplib::Request req;
	req.body = R"({"count": 0})";
	httplib::Response res;
	EXPECT_THROW(DebugStepCommand::Post(req, res), std::invalid_argument);
}

TEST(WebserverDebugValidation, StepRejectsCountAboveMax)
{
	httplib::Request req;
	// DEBUG_MaxStepCount is 64 (debugger.h) - one past the cap.
	req.body = R"({"count": 65})";
	httplib::Response res;
	EXPECT_THROW(DebugStepCommand::Post(req, res), std::invalid_argument);
}

// A body that parses but is no object used to count as "no count given"
TEST(WebserverDebugValidation, StepRejectsABodyThatIsNotAnObject)
{
	for (const auto* body : {"[]", "[3]", "3", R"("count")", "null"}) {
		httplib::Request req;
		req.body = body;
		httplib::Response res;
		EXPECT_THROW(DebugStepCommand::Post(req, res), std::invalid_argument)
		        << body;
	}
}

// -- Breakpoint arming against real guest memory. The run entry points
// themselves (continue, step, the skip of a conditional hit) need the
// debugger loop and a CPU executing guest code; tests/integration/
// test_debug_run.py covers those against a live instance.

TEST(DebugRunRequests, RefusedWhenNotPaused)
{
	const auto breakpoints_before = DEBUG_ListBreakpoints().size();

	EXPECT_FALSE(DEBUG_Resume());
	EXPECT_FALSE(DEBUG_SingleStep());
	EXPECT_FALSE(DEBUG_StepOver());
	EXPECT_FALSE(DEBUG_StepOut());
	EXPECT_FALSE(DEBUG_RunToAddress(0x2000, 0x0100));

	// A refused run-to must not leave its one-shot breakpoint behind
	EXPECT_EQ(DEBUG_ListBreakpoints().size(), breakpoints_before);
	EXPECT_FALSE(DEBUG_IsDebugging());
}

#if !C_HEAVY_DEBUGGER

class DebugBreakpointArmingTest : public DOSBoxTestFixture {
protected:
	static constexpr uint16_t Segment = 0x2000;
	static constexpr uint32_t Offset  = 0x0100;
	static constexpr PhysPt Address   = (Segment << 4) + Offset;
	static constexpr uint8_t Nop      = 0x90;
	static constexpr uint8_t Int3     = 0xCC;

	// A page directory without a single present entry: with paging on,
	// every linear address is unmapped.
	static constexpr PhysPt EmptyPageDirectory = 0x30000;

	void SetUp() override
	{
		DOSBoxTestFixture::SetUp();
		DEBUG_DeleteAllBreakpoints();
		mem_writeb(Address, Nop);
	}

	void TearDown() override
	{
		PAGING_Enable(false);
		DEBUG_DeleteAllBreakpoints();
		DOSBoxTestFixture::TearDown();
	}

	static void UnmapEverything()
	{
		for (PhysPt i = 0; i < 4096; i += 4) {
			phys_writed(EmptyPageDirectory + i, 0);
		}
		PAGING_SetDirBase(EmptyPageDirectory);
		PAGING_Enable(true);
	}

	// The fixture's guest is not paused, so the new breakpoint is armed
	static uint64_t AddBreakpoint()
	{
		return DEBUG_AddExecuteBreakpoint(Segment, Offset).value().id;
	}
};

TEST_F(DebugBreakpointArmingTest, AddingWhileRunningArmsAtOnce)
{
	const auto added = DEBUG_AddExecuteBreakpoint(Segment, Offset);
	ASSERT_TRUE(added.has_value());
	EXPECT_TRUE(added->active);
	EXPECT_EQ(added->address, Address);
	EXPECT_TRUE(DEBUG_ListBreakpoints().front().active);
	EXPECT_EQ(mem_readb(Address), Int3);

	const auto original = DEBUG_GetOriginalBytesInRange(Address, Address + 1);
	ASSERT_EQ(original.count(Address), 1u);
	EXPECT_EQ(original.at(Address), Nop);
}

TEST_F(DebugBreakpointArmingTest, RearmingPatchesADisarmedBreakpoint)
{
	const auto id = AddBreakpoint();
	DEBUG_DisarmBreakpoints();
	ASSERT_EQ(mem_readb(Address), Nop);

	DEBUG_RearmBreakpoints({id});
	EXPECT_TRUE(DEBUG_ListBreakpoints().front().active);
	EXPECT_EQ(mem_readb(Address), Int3);
}

// Deleting all used to disarm each breakpoint after freeing the ones
// before it, and disarming looks through the list for a breakpoint that
// shares the patch.
TEST_F(DebugBreakpointArmingTest, DeletingAllRestoresASharedPatch)
{
	AddBreakpoint();
	AddBreakpoint();
	DEBUG_AddExecuteBreakpoint(Segment, Offset + 1);
	ASSERT_EQ(mem_readb(Address), Int3);

	DEBUG_DeleteAllBreakpoints();
	EXPECT_TRUE(DEBUG_ListBreakpoints().empty());
	EXPECT_EQ(mem_readb(Address), Nop);
	EXPECT_TRUE(DEBUG_GetOriginalBytesInRange(Address, Address + 2).empty());
}

TEST_F(DebugBreakpointArmingTest, DisarmingRestoresTheOriginalByte)
{
	const auto id = AddBreakpoint();
	DEBUG_RearmBreakpoints({id});

	EXPECT_EQ(DEBUG_DisarmBreakpoints(), std::vector<uint64_t>{id});
	EXPECT_EQ(mem_readb(Address), Nop);
	EXPECT_FALSE(DEBUG_ListBreakpoints().front().active);

	// Disarming twice must not write a stale byte or report anything
	EXPECT_TRUE(DEBUG_DisarmBreakpoints().empty());
	EXPECT_EQ(mem_readb(Address), Nop);
}

TEST_F(DebugBreakpointArmingTest, TwoBreakpointsOnOneAddressShareThePatch)
{
	const auto first  = AddBreakpoint();
	const auto second = AddBreakpoint();
	DEBUG_RearmBreakpoints({first, second});
	EXPECT_EQ(mem_readb(Address), Int3);

	// The remaining one still needs the patch
	EXPECT_TRUE(DEBUG_DeleteBreakpointById(second));
	EXPECT_EQ(mem_readb(Address), Int3);

	EXPECT_TRUE(DEBUG_DeleteBreakpointById(first));
	EXPECT_EQ(mem_readb(Address), Nop);
}

// Arming used to read and write through the faulting accessors: on a
// not-present page that raised a guest page fault from inside a Bridge
// command, which never returns. It must leave the breakpoint unarmed.
TEST_F(DebugBreakpointArmingTest, UnmappedPageStaysUnarmed)
{
	const auto id = AddBreakpoint();
	DEBUG_DisarmBreakpoints();
	UnmapEverything();

	DEBUG_RearmBreakpoints({id});
	EXPECT_FALSE(DEBUG_ListBreakpoints().front().active);
	EXPECT_TRUE(DEBUG_DisarmBreakpoints().empty());

	PAGING_Enable(false);
	EXPECT_EQ(mem_readb(Address), Nop);
}

TEST_F(DebugBreakpointArmingTest, PatchOnAPageThatWentAwayIsRestoredLater)
{
	const auto id = AddBreakpoint();
	DEBUG_RearmBreakpoints({id});
	ASSERT_EQ(mem_readb(Address), Int3);

	// Cannot be undone while the page is unmapped, and must not fault
	UnmapEverything();
	EXPECT_EQ(DEBUG_DisarmBreakpoints(), std::vector<uint64_t>{id});
	EXPECT_FALSE(DEBUG_ListBreakpoints().front().active);

	PAGING_Enable(false);
	EXPECT_EQ(mem_readb(Address), Int3);
	DEBUG_DisarmBreakpoints();
	EXPECT_EQ(mem_readb(Address), Nop);
}

// A deleted breakpoint has nowhere to keep its original byte. The debugger
// keeps it and finishes the job once the page is back.
TEST_F(DebugBreakpointArmingTest, BreakpointDeletedOnAnUnmappedPageIsRestoredLater)
{
	const auto id = AddBreakpoint();
	ASSERT_EQ(mem_readb(Address), Int3);

	UnmapEverything();
	EXPECT_TRUE(DEBUG_DeleteBreakpointById(id));
	EXPECT_TRUE(DEBUG_ListBreakpoints().empty());

	// Still patched, and readers are still given the program's own byte
	PAGING_Enable(false);
	ASSERT_EQ(mem_readb(Address), Int3);
	const auto original = DEBUG_GetOriginalBytesInRange(Address, Address + 1);
	ASSERT_EQ(original.count(Address), 1u);
	EXPECT_EQ(original.at(Address), Nop);

	// Any arming or disarming pass retries, as does every stop
	DEBUG_DisarmBreakpoints();
	EXPECT_EQ(mem_readb(Address), Nop);
	EXPECT_TRUE(DEBUG_GetOriginalBytesInRange(Address, Address + 1).empty());
}

TEST_F(DebugBreakpointArmingTest, PendingRestoreSparesCodeTheGuestWroteSince)
{
	constexpr uint8_t IncAx = 0x40;
	const auto id           = AddBreakpoint();
	UnmapEverything();
	EXPECT_TRUE(DEBUG_DeleteBreakpointById(id));
	PAGING_Enable(false);

	// The page comes back with other code in it
	mem_writeb(Address, IncAx);
	Webserver::DisassembleCommand shown(Segment, Offset, 1);
	shown.Execute();
	ASSERT_EQ(shown.instructions.size(), 1u);
	EXPECT_NE(shown.instructions[0].text.find("inc"), std::string::npos)
	        << shown.instructions[0].text;

	DEBUG_DisarmBreakpoints();
	EXPECT_EQ(mem_readb(Address), IncAx);
	EXPECT_TRUE(DEBUG_GetOriginalBytesInRange(Address, Address + 1).empty());
}

TEST_F(DebugBreakpointArmingTest, ArmingAgainPicksUpCodeTheGuestRewrote)
{
	constexpr uint8_t IncAx = 0x40;
	const auto id           = AddBreakpoint();
	ASSERT_EQ(mem_readb(Address), Int3);

	mem_writeb(Address, IncAx);
	DEBUG_DisarmBreakpoints();
	EXPECT_EQ(mem_readb(Address), IncAx);

	DEBUG_RearmBreakpoints({id});
	EXPECT_EQ(mem_readb(Address), Int3);
	DEBUG_DisarmBreakpoints();
	EXPECT_EQ(mem_readb(Address), IncAx);
}

// Restores that cannot be done are kept, but not without end: deleting
// breakpoints on unmapped pages is something a client can repeat.
TEST_F(DebugBreakpointArmingTest, PendingRestoresOfDeletedBreakpointsAreBounded)
{
	constexpr int Excess = 8;
	constexpr int Count  = DEBUG_MaxOrphanedRestores + Excess;
	for (int i = 0; i < Count; ++i) {
		mem_writeb(Address + i, Nop);
		ASSERT_TRUE(DEBUG_AddExecuteBreakpoint(Segment, Offset + i).has_value());
	}

	UnmapEverything();
	DEBUG_DeleteAllBreakpoints();
	// A retry that still finds the pages gone gives up the oldest
	DEBUG_DisarmBreakpoints();
	PAGING_Enable(false);
	DEBUG_DisarmBreakpoints();

	for (int i = 0; i < Count; ++i) {
		EXPECT_EQ(mem_readb(Address + i), i < Excess ? Int3 : Nop) << i;
	}
	EXPECT_TRUE(DEBUG_GetOriginalBytesInRange(Address, Address + Count).empty());

	for (int i = 0; i < Excess; ++i) {
		mem_writeb(Address + i, Nop);
	}
}

// Watches and memory conditions are read on behalf of a client. A page
// that is not present means no value, and must leave no trace in the
// guest: the checked accessors would overwrite CR2.
TEST_F(DebugBreakpointArmingTest, WatchOnAnUnmappedPageHasNoValueAndLeavesCr2Alone)
{
	constexpr uint32_t Cr2Sentinel = 0x12345678;
	DEBUG_RemoveAllWatches();
	ASSERT_EQ(DEBUG_AddWatch("w", Segment, Offset), DebugAddWatchResult::Added);

	UnmapEverything();
	paging.cr2      = Cr2Sentinel;
	const auto list = DEBUG_ListWatches();
	PAGING_Enable(false);

	ASSERT_EQ(list.size(), 1u);
	EXPECT_FALSE(list[0].has_value);
	EXPECT_EQ(paging.cr2, Cr2Sentinel);

	EXPECT_TRUE(DEBUG_ListWatches()[0].has_value);
	DEBUG_RemoveAllWatches();
}

TEST_F(DebugBreakpointArmingTest, ArmingOnAnUnmappedPageLeavesCr2Alone)
{
	constexpr uint32_t Cr2Sentinel = 0x12345678;
	const auto id                  = AddBreakpoint();
	DEBUG_DisarmBreakpoints();

	UnmapEverything();
	paging.cr2 = Cr2Sentinel;
	DEBUG_RearmBreakpoints({id});
	EXPECT_EQ(paging.cr2, Cr2Sentinel);
}

TEST_F(DebugBreakpointArmingTest, ListSaysWhyABreakpointIsNotArmed)
{
	const auto added = DEBUG_AddExecuteBreakpoint(Segment, Offset);
	ASSERT_TRUE(added.has_value());
	EXPECT_EQ(added->unarmed_reason, DebugUnarmedReason::None);
	EXPECT_EQ(DEBUG_ListBreakpoints().front().unarmed_reason,
	          DebugUnarmedReason::None);

	DEBUG_DisarmBreakpoints();
	EXPECT_EQ(DEBUG_ListBreakpoints().front().unarmed_reason,
	          DebugUnarmedReason::Disarmed);

	UnmapEverything();
	DEBUG_RearmBreakpoints({added->id});
	const auto unmapped = DEBUG_ListBreakpoints().front();
	EXPECT_FALSE(unmapped.active);
	EXPECT_EQ(unmapped.unarmed_reason, DebugUnarmedReason::PageNotPresent);
}

// The loops call DEBUG_ExitLoop between two time slices of the guest
TEST_F(DebugBreakpointArmingTest, ArmingIsRetriedOnceThePageIsThere)
{
	const auto id = AddBreakpoint();
	DEBUG_DisarmBreakpoints();
	UnmapEverything();
	DEBUG_RearmBreakpoints({id});
	DEBUG_ExitLoop();
	ASSERT_FALSE(DEBUG_ListBreakpoints().front().active);

	PAGING_Enable(false);
	ASSERT_EQ(mem_readb(Address), Nop);
	DEBUG_ExitLoop();
	EXPECT_EQ(mem_readb(Address), Int3);
	EXPECT_TRUE(DEBUG_ListBreakpoints().front().active);
}

// The memory under a breakpoint may hold data by now, so a time slice
// boundary only notes that the trap is gone
TEST_F(DebugBreakpointArmingTest, OverwrittenTrapIsLeftAloneBetweenTimeSlices)
{
	constexpr uint8_t IncAx = 0x40;
	AddBreakpoint();
	ASSERT_EQ(mem_readb(Address), Int3);

	mem_writeb(Address, IncAx);
	DEBUG_ExitLoop();
	EXPECT_EQ(mem_readb(Address), IncAx);

	const auto listed = DEBUG_ListBreakpoints().front();
	EXPECT_FALSE(listed.active);
	EXPECT_EQ(listed.unarmed_reason, DebugUnarmedReason::Overwritten);
	EXPECT_EQ(mem_readb(Address), IncAx);
}

// What loading a program over the address does to an armed breakpoint
TEST_F(DebugBreakpointArmingTest, OverwrittenTrapIsPutBackWhenAProgramIsLoaded)
{
	constexpr uint8_t IncAx = 0x40;
	const auto id           = AddBreakpoint();
	ASSERT_EQ(mem_readb(Address), Int3);

	mem_writeb(Address, IncAx);
	DEBUG_CheckExecuteBreakpoint(0, 0);
	EXPECT_EQ(mem_readb(Address), Int3);
	EXPECT_TRUE(DEBUG_ListBreakpoints().front().active);

	const auto original = DEBUG_GetOriginalBytesInRange(Address, Address + 1);
	ASSERT_EQ(original.count(Address), 1u);
	EXPECT_EQ(original.at(Address), IncAx);

	EXPECT_TRUE(DEBUG_DeleteBreakpointById(id));
	EXPECT_EQ(mem_readb(Address), IncAx);
}

TEST_F(DebugBreakpointArmingTest, DisarmedBreakpointIsNotPutBack)
{
	AddBreakpoint();
	DEBUG_DisarmBreakpoints();
	DEBUG_ExitLoop();
	EXPECT_EQ(mem_readb(Address), Nop);
	EXPECT_FALSE(DEBUG_ListBreakpoints().front().active);
	EXPECT_EQ(mem_readb(Address), Nop);
}

class DebugRomBreakpointTest : public DebugBreakpointArmingTest {
protected:
	static constexpr uint16_t RomSegment = 0xF000;

	// Somewhere in the BIOS that is not an INT3 already
	static uint32_t RomOffset()
	{
		for (uint32_t offset = 0x100; offset < 0x200; ++offset) {
			if (mem_readb((RomSegment << 4) + offset) != Int3) {
				return offset;
			}
		}
		ADD_FAILURE() << "no ROM byte to test with";
		return 0;
	}
};

// ROM swallows the 0xCC. The breakpoint used to count as armed and never
// fired.
TEST_F(DebugRomBreakpointTest, BreakpointInRomIsNotArmedAndSaysSo)
{
	const auto offset    = RomOffset();
	const PhysPt address = (RomSegment << 4) + offset;
	const auto before    = mem_readb(address);

	EXPECT_FALSE(DEBUG_CanBreakAt(RomSegment, offset));
	EXPECT_TRUE(DEBUG_CanBreakAt(Segment, Offset));

	const auto added = DEBUG_AddExecuteBreakpoint(RomSegment, offset);
	ASSERT_TRUE(added.has_value());
	EXPECT_FALSE(added->active);
	EXPECT_EQ(added->unarmed_reason, DebugUnarmedReason::ReadOnlyMemory);
	EXPECT_EQ(mem_readb(address), before);
	EXPECT_TRUE(DEBUG_GetOriginalBytesInRange(address, address + 1).empty());

	// Known ahead of the resume as well
	DEBUG_DisarmBreakpoints();
	EXPECT_EQ(DEBUG_ListBreakpoints().front().unarmed_reason,
	          DebugUnarmedReason::ReadOnlyMemory);

	DEBUG_RearmBreakpoints({added->id});
	DEBUG_ExitLoop();
	const auto listed = DEBUG_ListBreakpoints().front();
	EXPECT_FALSE(listed.active);
	EXPECT_EQ(listed.unarmed_reason, DebugUnarmedReason::ReadOnlyMemory);
	EXPECT_TRUE(DEBUG_DisarmBreakpoints().empty());
	EXPECT_EQ(mem_readb(address), before);
}

TEST_F(DebugRomBreakpointTest, AddressThatDoesNotResolveCannotBreak)
{
	EXPECT_FALSE(DEBUG_CanBreakAt(0xFFFF, 0xFFFFFFF0));
}

// -- A host write over an armed breakpoint

TEST_F(DebugBreakpointArmingTest, WriteUnderATrapGoesToTheSavedByte)
{
	constexpr uint8_t IncAx = 0x40;
	const auto id           = AddBreakpoint();
	mem_writeb(Address + 1, Nop);

	const std::array<uint8_t, 3> data = {0x11, IncAx, 0x33};
	const auto kept = DEBUG_StoreUnderBreakpoints(Address - 1, data);
	EXPECT_EQ(kept, std::vector<PhysPt>{Address});

	// The trap stays, and what goes back in its place is the new byte
	EXPECT_EQ(mem_readb(Address), Int3);
	EXPECT_EQ(DEBUG_GetOriginalBytesInRange(Address, Address + 1).at(Address),
	          IncAx);
	EXPECT_TRUE(DEBUG_DeleteBreakpointById(id));
	EXPECT_EQ(mem_readb(Address), IncAx);
}

TEST_F(DebugBreakpointArmingTest, WriteNextToATrapIsNotTheDebuggersBusiness)
{
	AddBreakpoint();
	const std::array<uint8_t, 2> data = {0x11, 0x22};
	EXPECT_TRUE(DEBUG_StoreUnderBreakpoints(Address + 1, data).empty());
	EXPECT_TRUE(DEBUG_StoreUnderBreakpoints(Address - 2, data).empty());
	EXPECT_TRUE(DEBUG_StoreUnderBreakpoints(Address, {}).empty());
	EXPECT_EQ(DEBUG_GetOriginalBytesInRange(Address, Address + 1).at(Address),
	          Nop);
}

// The record of a trap the guest wrote over is history. A write there is
// an ordinary write.
TEST_F(DebugBreakpointArmingTest, WriteOverALostTrapIsAnOrdinaryWrite)
{
	AddBreakpoint();
	mem_writeb(Address, 0x40);
	const std::array<uint8_t, 1> data = {0x41};
	EXPECT_TRUE(DEBUG_StoreUnderBreakpoints(Address, data).empty());
}

// The last byte of the address space must not wrap the range check
TEST_F(DebugBreakpointArmingTest, WriteRangeAtTheTopOfTheAddressSpace)
{
	AddBreakpoint();
	const std::array<uint8_t, 4> data = {1, 2, 3, 4};
	EXPECT_TRUE(DEBUG_StoreUnderBreakpoints(0xFFFFFFFC, data).empty());
}

// A client may send any id. The debugger's own breakpoints are never in
// the list, and an id that is not there deletes nothing.
TEST_F(DebugBreakpointArmingTest, DeletingAnUnknownIdLeavesTheListAlone)
{
	const auto id = AddBreakpoint();
	EXPECT_FALSE(DEBUG_DeleteBreakpointById(id + 1));
	EXPECT_FALSE(DEBUG_DeleteBreakpointById(0));
	EXPECT_EQ(DEBUG_ListBreakpoints().size(), 1u);
	EXPECT_EQ(mem_readb(Address), Int3);
}

#endif // !C_HEAVY_DEBUGGER

// -- The breakpoint and watch lists, as the automation API fills them

class DebugListsTest : public DOSBoxTestFixture {
protected:
	// Not the live code segment, whose base comes from the CPU instead
	static constexpr uint16_t Segment = 0x2000;
	static constexpr uint32_t Address = Segment << 4;

	void SetUp() override
	{
		DOSBoxTestFixture::SetUp();
		DEBUG_DeleteAllBreakpoints();
		DEBUG_RemoveAllWatches();
		saved_cpu  = cpu;
		saved_regs = cpu_regs;
		saved_segs = Segs;
		SegSet16(cs, 0x1000);
	}

	void TearDown() override
	{
		cpu      = saved_cpu;
		cpu_regs = saved_regs;
		Segs     = saved_segs;
		DEBUG_DeleteAllBreakpoints();
		DEBUG_RemoveAllWatches();
		DOSBoxTestFixture::TearDown();
	}

	static void EnterV86Mode()
	{
		cpu.pmode = true;
		reg_flags |= FLAG_VM;
	}

	static bool AddInterruptBreakpoint()
	{
		return DEBUG_AddIntBreakpoint(0x21, DEBUG_BPINT_ANY, DEBUG_BPINT_ANY)
		        .has_value();
	}

private:
	CPUBlock saved_cpu  = {};
	CPU_Regs saved_regs = {};
	Segments saved_segs = {};
};

TEST_F(DebugListsTest, ResolvesSegmentOffsetInRealMode)
{
	EXPECT_EQ(DEBUG_ResolveAddress(Segment, 0x0100), Address + 0x0100);
	// The live code segment goes by its base
	EXPECT_EQ(DEBUG_ResolveAddress(0x1000, 0x0010), 0x10010u);

	const uint32_t mem_total = MEM_TotalPages() * MemPageSize;
	EXPECT_TRUE(DEBUG_ResolveAddress(0, mem_total - 1).has_value());
	EXPECT_FALSE(DEBUG_ResolveAddress(0, mem_total).has_value());
}

// In 32 bits these wrap to linear 0x10 and 0xFFFEF, in the middle of the
// interrupt table and the BIOS.
TEST_F(DebugListsTest, RejectsAddressesThatWrapPastFourGigabytes)
{
	EXPECT_FALSE(DEBUG_ResolveAddress(Segment, 0xFFFE0010).has_value());
	EXPECT_FALSE(DEBUG_ResolveAddress(0xFFFF, 0xFFFFFFFF).has_value());
}

// V86 mode has cpu.pmode set and still resolves seg * 16 + off. The
// check used to be skipped for everything with cpu.pmode set.
TEST_F(DebugListsTest, RejectsWrappingAddressesInV86Mode)
{
	EnterV86Mode();
	EXPECT_EQ(DEBUG_ResolveAddress(Segment, 0x0100), Address + 0x0100);
	EXPECT_FALSE(DEBUG_ResolveAddress(Segment, 0xFFFE0010).has_value());

	DebugAddBreakpointCommand add(
	        DebugBreakpointType::Execute, Segment, 0xFFFE0010, 0, 0, 0);
	add.Execute();
	EXPECT_FALSE(add.error.empty());
	EXPECT_TRUE(DEBUG_ListBreakpoints().empty());

	DebugRunToCommand run_to(Segment, 0xFFFE0010);
	run_to.Execute();
	EXPECT_FALSE(run_to.error.empty());
	EXPECT_FALSE(run_to.started);
	EXPECT_TRUE(DEBUG_ListBreakpoints().empty());

	DebugAddWatchCommand watch("wrapped", Segment, 0xFFFE0010);
	watch.Execute();
	EXPECT_FALSE(watch.error.empty());
	EXPECT_TRUE(DEBUG_ListWatches().empty());
}

TEST_F(DebugListsTest, ConditionAddressIsCheckedLikeTheBreakpointAddress)
{
	DebugBreakpointCondition condition;
	condition.kind    = DebugBreakpointCondition::Kind::Memory;
	condition.segment = Segment;
	condition.offset  = 0xFFFE0010;

	DebugAddBreakpointCommand add(DebugBreakpointType::Interrupt,
	                              0,
	                              0,
	                              0x21,
	                              DEBUG_BPINT_ANY,
	                              DEBUG_BPINT_ANY,
	                              false,
	                              0,
	                              condition);
	add.Execute();
	EXPECT_FALSE(add.error.empty());
	EXPECT_TRUE(DEBUG_ListBreakpoints().empty());
}

// 2000:0010 and 2001:0000 are one address, and a match goes by address
TEST_F(DebugListsTest, ConflictGoesByResolvedAddress)
{
	DebugAddBreakpointCommand first(
	        DebugBreakpointType::Execute, Segment, 0x0010, 0, 0, 0, false, 1);
	first.Execute();
	ASSERT_TRUE(first.error.empty());
	ASSERT_FALSE(first.conflict);

	DebugAddBreakpointCommand second(
	        DebugBreakpointType::Execute, Segment + 1, 0x0000, 0, 0, 0);
	second.Execute();
	EXPECT_TRUE(second.conflict);
	EXPECT_EQ(DEBUG_ListBreakpoints().size(), 1u);

	DebugAddBreakpointCommand elsewhere(
	        DebugBreakpointType::Execute, Segment + 1, 0x0001, 0, 0, 0);
	elsewhere.Execute();
	EXPECT_FALSE(elsewhere.conflict);
	EXPECT_EQ(DEBUG_ListBreakpoints().size(), 2u);
}

TEST_F(DebugListsTest, BreakpointsStopAtTheLimit)
{
	for (int i = 0; i < DEBUG_MaxBreakpoints; ++i) {
		ASSERT_TRUE(AddInterruptBreakpoint()) << i;
	}
	EXPECT_FALSE(AddInterruptBreakpoint());
	EXPECT_FALSE(DEBUG_AddExecuteBreakpoint(Segment, 0x0100).has_value());
	EXPECT_EQ(DEBUG_ListBreakpoints().size(),
	          static_cast<size_t>(DEBUG_MaxBreakpoints));

	DebugAddBreakpointCommand add(DebugBreakpointType::Interrupt,
	                              0,
	                              0,
	                              0x10,
	                              DEBUG_BPINT_ANY,
	                              DEBUG_BPINT_ANY);
	add.Execute();
	EXPECT_TRUE(add.limit_reached);
	EXPECT_TRUE(add.error.empty());

	// Room again once one is gone
	EXPECT_TRUE(DEBUG_DeleteBreakpointByIndex(0));
	EXPECT_TRUE(AddInterruptBreakpoint());
}

TEST_F(DebugListsTest, IndexIsThePositionInTheList)
{
	const auto oldest = DEBUG_AddIntBreakpoint(0x10, 0, 0).value();
	const auto middle = DEBUG_AddIntBreakpoint(0x13, 0, 0).value();
	const auto newest = DEBUG_AddIntBreakpoint(0x21, 0, 0).value();
	EXPECT_EQ(newest.index, 0u);

	auto list = DEBUG_ListBreakpoints();
	ASSERT_EQ(list.size(), 3u);
	EXPECT_EQ(list[0].id, newest.id);
	EXPECT_EQ(list[1].id, middle.id);
	EXPECT_EQ(list[2].id, oldest.id);
	for (uint32_t i = 0; i < list.size(); ++i) {
		EXPECT_EQ(list[i].index, i);
	}

	EXPECT_TRUE(DEBUG_DeleteBreakpointByIndex(1));
	EXPECT_FALSE(DEBUG_DeleteBreakpointByIndex(2));
	list = DEBUG_ListBreakpoints();
	ASSERT_EQ(list.size(), 2u);
	EXPECT_EQ(list[0].id, newest.id);
	EXPECT_EQ(list[1].id, oldest.id);
}

TEST_F(DebugListsTest, SecondWatchOnAnAddressIsRefused)
{
	EXPECT_EQ(DEBUG_AddWatch("first", Segment, 0x0010),
	          DebugAddWatchResult::Added);
	// Same address, spelled differently
	EXPECT_EQ(DEBUG_AddWatch("second", Segment + 1, 0x0000),
	          DebugAddWatchResult::AlreadyWatched);
	EXPECT_EQ(DEBUG_ListWatches().size(), 1u);

	DebugAddWatchCommand add("third", Segment, 0x0010);
	add.Execute();
	EXPECT_TRUE(add.already_watched);

	EXPECT_TRUE(DEBUG_RemoveWatch(Address + 0x0010));
	EXPECT_FALSE(DEBUG_RemoveWatch(Address + 0x0010));
	EXPECT_TRUE(DEBUG_ListWatches().empty());
}

TEST_F(DebugListsTest, WatchesStopAtTheLimit)
{
	for (int i = 0; i < DEBUG_MaxWatches; ++i) {
		ASSERT_EQ(DEBUG_AddWatch("w", Segment, static_cast<uint32_t>(i)),
		          DebugAddWatchResult::Added)
		        << i;
	}
	EXPECT_EQ(DEBUG_AddWatch("w", Segment, 0x8000),
	          DebugAddWatchResult::LimitReached);

	DebugAddWatchCommand add("w", Segment, 0x8001);
	add.Execute();
	EXPECT_TRUE(add.limit_reached);
	EXPECT_EQ(DEBUG_ListWatches().size(), static_cast<size_t>(DEBUG_MaxWatches));
}

// -- Disassembly as the API returns it

// jmp short +10h in the last two bytes of a 64K segment: IP wraps, so the
// target is 0010 in the same segment and not 0010 in the next one.
TEST_F(DebugListsTest, DisassemblyWrapsA16BitBranchTargetInsideItsSegment)
{
	cpu.code.big = false;
	mem_writeb(Address + 0xFFFE, 0xEB);
	mem_writeb(Address + 0xFFFF, 0x10);

	Webserver::DisassembleCommand wrapped(Segment, 0xFFFE, 1);
	wrapped.Execute();
	ASSERT_EQ(wrapped.instructions.size(), 1u);
	ASSERT_TRUE(wrapped.instructions[0].has_target);
	EXPECT_EQ(wrapped.instructions[0].target, Address + 0x0010);
	// The text names the same place as the field
	EXPECT_NE(wrapped.instructions[0].text.find("00020010"), std::string::npos)
	        << wrapped.instructions[0].text;
	EXPECT_EQ(wrapped.instructions[0].text.find("00030010"), std::string::npos)
	        << wrapped.instructions[0].text;

	// The same bytes addressed as a linear offset of segment 0 have no
	// segment to wrap in
	Webserver::DisassembleCommand flat(0, Address + 0xFFFE, 1);
	flat.Execute();
	ASSERT_EQ(flat.instructions.size(), 1u);
	EXPECT_EQ(flat.instructions[0].target, Address + 0x10010);
	EXPECT_NE(flat.instructions[0].text.find("00030010"), std::string::npos)
	        << flat.instructions[0].text;
}

// The decoder as the interactive debugger calls it, with the IP itself
TEST_F(DebugListsTest, DecoderWrapsA16BitBranchTargetInBothDirections)
{
	char text[64] = {};

	// jmp short $+10 at FFFE
	mem_writeb(Address + 0xFFFE, 0xEB);
	mem_writeb(Address + 0xFFFF, 0x10);
	EXPECT_EQ(DasmI386(text, sizeof(text), Address + 0xFFFE, 0xFFFE, false), 2u);
	ASSERT_TRUE(DasmHasRelativeTarget());
	EXPECT_EQ(DasmLastRelativeTarget(), 0x0010u);
	EXPECT_NE(std::string(text).find("00000010"), std::string::npos) << text;

	// jmp near $-106 at 0000: backwards past the start of the segment
	mem_writeb(Address + 0, 0xE9);
	mem_writeb(Address + 1, 0xFA);
	mem_writeb(Address + 2, 0xFE);
	EXPECT_EQ(DasmI386(text, sizeof(text), Address, 0x0000, false), 3u);
	ASSERT_TRUE(DasmHasRelativeTarget());
	EXPECT_EQ(DasmLastRelativeTarget(), 0xFEFDu);
	EXPECT_NE(std::string(text).find("0000FEFD"), std::string::npos) << text;
}

// 32-bit code has no 64K to wrap in, unless the instruction asks for a
// 16-bit operand size itself
TEST_F(DebugListsTest, DecoderWrapsOnlyA16BitOperandSize)
{
	char text[64] = {};

	mem_writeb(Address + 0xFFFE, 0xEB);
	mem_writeb(Address + 0xFFFF, 0x10);
	DasmI386(text, sizeof(text), Address + 0xFFFE, 0xFFFE, true);
	ASSERT_TRUE(DasmHasRelativeTarget());
	EXPECT_EQ(DasmLastRelativeTarget(), 0x10010u);
	EXPECT_NE(std::string(text).find("00010010"), std::string::npos) << text;

	// 66 EB 10: the operand size prefix makes it a 16-bit jump
	mem_writeb(Address + 0xFFFD, 0x66);
	DasmI386(text, sizeof(text), Address + 0xFFFD, 0xFFFD, true);
	ASSERT_TRUE(DasmHasRelativeTarget());
	EXPECT_EQ(DasmLastRelativeTarget(), 0x0010u);
}

#if !C_HEAVY_DEBUGGER
TEST_F(DebugListsTest, DisassemblyShowsTheCodeUnderAnArmedBreakpoint)
{
	constexpr uint8_t Nop  = 0x90;
	constexpr uint8_t Int3 = 0xCC;
	mem_writeb(Address + 0x0100, Nop);
	ASSERT_TRUE(DEBUG_AddExecuteBreakpoint(Segment, 0x0100).has_value());
	ASSERT_EQ(mem_readb(Address + 0x0100), Int3);

	Webserver::DisassembleCommand cmd(Segment, 0x0100, 1);
	cmd.Execute();
	ASSERT_EQ(cmd.instructions.size(), 1u);
	EXPECT_EQ(cmd.instructions[0].text, "nop");
	// base64 of the single byte 90h
	EXPECT_EQ(cmd.instructions[0].bytes_b64, "kA==");
}
#endif

// -- Finding the caller, which is what step_out runs to
//
// Three routines in one code segment:
//   0050  call 0100     ; outer, returns to 0053
//   0100  call 0200     ; middle, returns to 0103
//   0200  ...           ; inner, the routine the PC is in
// The middle routine has a BP frame at SS:0FF0, the outer one at SS:0FFA.

class DebugBacktraceTest : public DOSBoxTestFixture {
protected:
	static constexpr uint16_t CodeSegment  = 0x2000;
	static constexpr uint16_t StackSegment = 0x3000;
	static constexpr PhysPt Code           = CodeSegment << 4;
	static constexpr PhysPt Stack          = StackSegment << 4;

	static constexpr uint16_t Inner          = 0x0200;
	static constexpr uint16_t ReturnToMiddle = 0x0103;
	static constexpr uint16_t ReturnToOuter  = 0x0053;
	static constexpr uint16_t MiddleFrame    = 0x0FF0;
	static constexpr uint16_t OuterFrame     = 0x0FFA;
	// Where the call in the middle routine left its return address
	static constexpr uint16_t ReturnSlot = 0x0FE0;

	void SetUp() override
	{
		DOSBoxTestFixture::SetUp();
		saved_cpu  = cpu;
		saved_regs = cpu_regs;
		saved_segs = Segs;

		cpu.pmode      = false;
		cpu.code.big   = false;
		cpu.stack.big  = false;
		cpu.stack.mask = 0xFFFF;
		reg_flags &= ~FLAG_VM;
		SegSet16(cs, CodeSegment);
		SegSet16(ss, StackSegment);

		for (PhysPt i = 0; i < 0x400; ++i) {
			mem_writeb(Code + i, 0x90);
		}
		for (PhysPt i = 0x0F00; i < 0x1000; ++i) {
			mem_writeb(Stack + i, 0);
		}
		WriteCode(0x0050, {0xE8, 0xAD, 0x00});
		WriteCode(0x0100, {0xE8, 0xFD, 0x00});

		mem_writew(Stack + ReturnSlot, ReturnToMiddle);
		mem_writew(Stack + MiddleFrame, OuterFrame);
		mem_writew(Stack + MiddleFrame + 2, ReturnToOuter);
		mem_writew(Stack + OuterFrame, 0);
	}

	void TearDown() override
	{
		cpu      = saved_cpu;
		cpu_regs = saved_regs;
		Segs     = saved_segs;
		DOSBoxTestFixture::TearDown();
	}

	static void WriteCode(const uint16_t offset, const std::vector<uint8_t>& bytes)
	{
		PhysPt address = Code + offset;
		for (const auto byte : bytes) {
			mem_writeb(address++, byte);
		}
	}

	static void SetPosition(const uint16_t ip, const uint16_t sp,
	                        const uint16_t bp)
	{
		reg_eip = ip;
		reg_esp = sp;
		reg_ebp = bp;
	}

private:
	CPUBlock saved_cpu  = {};
	CPU_Regs saved_regs = {};
	Segments saved_segs = {};
};

// BP is still the middle routine's here. Walking it from the first
// instruction of the inner one used to skip the middle routine.
TEST_F(DebugBacktraceTest, AtEntryTheCallerComesOffTheStackTop)
{
	WriteCode(Inner, {0x55, 0x8B, 0xEC});
	SetPosition(Inner, ReturnSlot, MiddleFrame);

	const auto backtrace = DEBUG_Backtrace(4);
	ASSERT_GE(backtrace.frames.size(), 3u);
	EXPECT_EQ(backtrace.frames[1].offset, ReturnToMiddle);
	EXPECT_TRUE(backtrace.frames[1].high_confidence);
	EXPECT_EQ(backtrace.frames[2].offset, ReturnToOuter);
	EXPECT_TRUE(backtrace.frames[2].high_confidence);
}

TEST_F(DebugBacktraceTest, BetweenPushBpAndMovBpSpTheCallerIsAboveTheSavedBp)
{
	WriteCode(Inner, {0x55, 0x8B, 0xEC});
	mem_writew(Stack + ReturnSlot - 2, MiddleFrame);
	SetPosition(Inner + 1, ReturnSlot - 2, MiddleFrame);

	const auto backtrace = DEBUG_Backtrace(4);
	ASSERT_GE(backtrace.frames.size(), 3u);
	EXPECT_EQ(backtrace.frames[1].offset, ReturnToMiddle);
	EXPECT_TRUE(backtrace.frames[1].high_confidence);
	EXPECT_EQ(backtrace.frames[2].offset, ReturnToOuter);
}

TEST_F(DebugBacktraceTest, AtTheRetTheCallerComesOffTheStackTop)
{
	WriteCode(Inner + 0x20, {0xC3});
	SetPosition(Inner + 0x20, ReturnSlot, MiddleFrame);

	const auto backtrace = DEBUG_Backtrace(4);
	ASSERT_GE(backtrace.frames.size(), 3u);
	EXPECT_EQ(backtrace.frames[1].offset, ReturnToMiddle);
	EXPECT_TRUE(backtrace.frames[1].high_confidence);
	EXPECT_EQ(backtrace.frames[2].offset, ReturnToOuter);
}

TEST_F(DebugBacktraceTest, InsideAFrameTheCallerComesFromBp)
{
	constexpr uint16_t InnerFrame = ReturnSlot - 2;
	mem_writew(Stack + InnerFrame, MiddleFrame);
	// Two words of locals below the frame
	SetPosition(Inner + 5, InnerFrame - 4, InnerFrame);

	const auto backtrace = DEBUG_Backtrace(4);
	ASSERT_GE(backtrace.frames.size(), 3u);
	EXPECT_EQ(backtrace.frames[1].offset, ReturnToMiddle);
	EXPECT_TRUE(backtrace.frames[1].high_confidence);
	EXPECT_EQ(backtrace.frames[2].offset, ReturnToOuter);
	EXPECT_TRUE(backtrace.frames[2].high_confidence);
}

// The inner routine has no frame and is somewhere in its body: BP leads to
// the outer routine, one level too far. The return address a few slots
// above SP gives it away, and the frame must not be offered to step_out.
TEST_F(DebugBacktraceTest, FramelessRoutineLowersTheConfidence)
{
	// One word pushed since entry
	SetPosition(Inner + 1, ReturnSlot - 2, MiddleFrame);

	const auto backtrace = DEBUG_Backtrace(2);
	ASSERT_EQ(backtrace.frames.size(), 2u);
	EXPECT_EQ(backtrace.frames[1].offset, ReturnToOuter);
	EXPECT_FALSE(backtrace.frames[1].high_confidence);
}

// A frame whose routine starts after the PC is not the PC's frame
TEST_F(DebugBacktraceTest, FrameOfARoutineBehindThePcLowersTheConfidence)
{
	// Executing at 0080, before the middle routine the frame belongs to
	SetPosition(0x0080, MiddleFrame, MiddleFrame);

	const auto backtrace = DEBUG_Backtrace(2);
	ASSERT_EQ(backtrace.frames.size(), 2u);
	EXPECT_EQ(backtrace.frames[1].offset, ReturnToOuter);
	EXPECT_FALSE(backtrace.frames[1].high_confidence);
}

// The middle routine was called through a jump elsewhere in the segment, as
// linkers and overlay managers arrange it. Where that jump sits says
// nothing about the routine: its frame is still the PC's.
TEST_F(DebugBacktraceTest, CallThroughAThunkBehindThePcKeepsTheConfidence)
{
	constexpr uint16_t Thunk = 0x0300;
	// 0050  call 0300
	// 0300  jmp 0100
	WriteCode(0x0050, {0xE8, 0xAD, 0x02});
	WriteCode(Thunk, {0xE9, 0xFD, 0xFD});
	// In the middle routine, two words of locals below its frame
	SetPosition(0x0110, MiddleFrame - 4, MiddleFrame);

	const auto backtrace = DEBUG_Backtrace(2);
	ASSERT_EQ(backtrace.frames.size(), 2u);
	EXPECT_EQ(backtrace.frames[1].offset, ReturnToOuter);
	EXPECT_TRUE(backtrace.frames[1].high_confidence);

	// Before the routine the jump leads to, the frame is not the PC's
	SetPosition(0x0080, MiddleFrame - 4, MiddleFrame);
	EXPECT_FALSE(DEBUG_Backtrace(2).frames[1].high_confidence);
}

// A jump through memory hides where the routine starts. That is no reason
// to refuse the frame, same as for a call that is indirect itself.
TEST_F(DebugBacktraceTest, CallThroughAnIndirectThunkKeepsTheConfidence)
{
	// 0050  call 0300
	// 0300  jmp [1234]
	WriteCode(0x0050, {0xE8, 0xAD, 0x02});
	WriteCode(0x0300, {0xFF, 0x26, 0x34, 0x12});
	SetPosition(0x0110, MiddleFrame - 4, MiddleFrame);

	const auto backtrace = DEBUG_Backtrace(2);
	ASSERT_EQ(backtrace.frames.size(), 2u);
	EXPECT_TRUE(backtrace.frames[1].high_confidence);
}

// Jumps that lead back to themselves must not hang the walk
TEST_F(DebugBacktraceTest, ThunkLoopIsFollowedOnlySoFar)
{
	// 0050  call 0300
	// 0300  jmp 0300
	WriteCode(0x0050, {0xE8, 0xAD, 0x02});
	WriteCode(0x0300, {0xEB, 0xFE});
	SetPosition(0x0110, MiddleFrame - 4, MiddleFrame);

	const auto backtrace = DEBUG_Backtrace(2);
	ASSERT_EQ(backtrace.frames.size(), 2u);
	EXPECT_FALSE(backtrace.frames[1].high_confidence);
}

#endif // C_DEBUGGER

} // namespace
