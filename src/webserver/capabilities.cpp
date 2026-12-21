// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "capabilities.h"

#include "private/debug_call.h"

#include "bridge.h"
#include "drive.h"
#include "input.h"
#include "private/backtrace.h"
#include "private/batch.h"
#include "private/debug_call.h"
#include "private/disassemble.h"
#include "private/dos.h"
#include "private/dos_io_trace.h"
#include "private/freeze.h"
#include "private/memory.h"
#include "private/memory_snapshot.h"
#include "wait.h"
#include "webserver.h"

#include "lua/lua_bridge_commands.h"
#include "lua/lua_engine.h"
#include "lua/script_validator.h"

#include "cpu/cpu.h"
#include "dosbox.h"

using json = nlohmann::json;

namespace Webserver {

std::string CapabilityStateName(const CapabilityState state)
{
	switch (state) {
	case CapabilityState::On: return "on";
	case CapabilityState::Off: return "off";
	case CapabilityState::Degraded: return "degraded";
	}
	return "off";
}

namespace {

std::string CoreKindName(const CoreKind core)
{
	switch (core) {
	case CoreKind::Normal: return "normal";
	case CoreKind::Simple: return "simple";
	case CoreKind::Full: return "full";
	case CoreKind::Dynamic: return "dynamic";
	}
	return "normal";
}

json ToJson(const CapabilityInfo& info)
{
	json j;
	j["state"]  = CapabilityStateName(info.state);
	j["reason"] = info.reason;
	j["limits"] = info.limits;
	return j;
}

CapabilityInfo AlwaysOn(std::string reason, json limits = json::object())
{
	CapabilityInfo info;
	info.state  = CapabilityState::On;
	info.reason = std::move(reason);
	info.limits = std::move(limits);
	return info;
}

} // namespace

CapabilityInfo ComputeDebuggerCapability(const bool built, const bool heavy,
                                         const CoreKind core)
{
	CapabilityInfo info;
	info.limits["built"]                = built;
	info.limits["heavy_debugger_built"] = heavy;
	info.limits["effective_core"]       = CoreKindName(core);

	if (!built) {
		info.state = CapabilityState::Off;
		info.reason = "debugger not built into this binary (C_DEBUGGER=0)";
		return info;
	}

	// The heavy debugger compares addresses ahead of every instruction
	// an interpreting core runs. A dynamic core only asks between
	// translated blocks. Without the heavy debugger a breakpoint is a
	// 0xCC in the code, which every core runs into.
	const bool is_exact = !heavy || core != CoreKind::Dynamic;
	info.limits["exact_execute_breakpoints"] = is_exact;

	if (heavy) {
		if (is_exact) {
			info.state = CapabilityState::On;
			info.reason =
			        "heavy debugger built: execute, interrupt and "
			        "memory breakpoints are checked before every "
			        "instruction";
			return info;
		}
		info.state = CapabilityState::Degraded;
		info.reason =
		        "heavy debugger built, but the dynamic core checks "
		        "breakpoints only between translated blocks: an "
		        "execute breakpoint on an instruction inside a "
		        "block does not fire, and a memory breakpoint is "
		        "reported when the block ends. Interrupt "
		        "breakpoints and single steps are exact. Run with "
		        "core=normal for exact breakpoints";
		return info;
	}

	info.state = CapabilityState::Degraded;
	if (core == CoreKind::Dynamic) {
		info.reason =
		        "memory breakpoints unavailable (needs a heavy-debugger "
		        "build); execute/interrupt breakpoints fire indirectly on "
		        "the dynamic core via a per-instruction interpreter "
		        "fallback, not a native JIT check; single steps run one "
		        "instruction on the normal core";
	} else {
		info.reason =
		        "memory breakpoints unavailable (needs a heavy-debugger "
		        "build); execute/interrupt breakpoints fire normally on "
		        "the " +
		        CoreKindName(core) + " core";
	}
	return info;
}

CapabilityInfo ComputeDebugCallCapability(const bool built)
{
	CapabilityInfo info;
	info.limits["max_cases"]               = MaxCallCases;
	info.limits["max_patches_per_case"]    = MaxCallPatchesPerCase;
	info.limits["max_patch_bytes"]         = MaxCallPatchBytes;
	info.limits["max_ranges"]              = MaxCallRanges;
	info.limits["max_range_bytes"]         = MaxCallRangeBytes;
	info.limits["max_response_diff_bytes"] = MaxCallResponseDiffBytes;
	info.limits["max_cycles"]              = MaxCallCycles;
	info.limits["max_timeout_ms"]          = MaxCallTimeoutMs;
	if (!built) {
		info.state = CapabilityState::Off;
		info.reason = "needs the debugger (C_DEBUGGER=0 in this binary)";
		return info;
	}
	info.state = CapabilityState::On;
	info.reason =
	        "runs a guest routine from the paused state and restores RAM, VRAM and CPU state; "
	        "real mode near16/far16, protected mode near32 without paging";
	return info;
}

json BuildCapabilitiesBlock()
{
	json memory_limits;
	memory_limits["max_transfer_bytes"]      = MaxMemoryTransferBytes;
	memory_limits["max_search_span_bytes"]   = MaxSearchSpanBytes;
	memory_limits["default_search_limit"]    = DefaultSearchLimit;
	memory_limits["max_search_limit"]        = MaxSearchLimit;
	memory_limits["max_scan_pattern_bytes"]  = MaxScanPatternBytes;
	memory_limits["max_scan_worst_case_ops"] = MaxScanWorstCaseOps;
	memory_limits["max_snapshot_total_bytes"] = SnapshotRegistry::MaxTotalBytes;
	memory_limits["max_snapshot_entries"] = SnapshotRegistry::MaxEntries;
	memory_limits["max_snapshot_candidates"] = SnapshotRegistry::MaxCandidates;
	memory_limits["max_dos_allocations"] = AllocationRegistry::MaxEntries;

	json input_limits;
	input_limits["max_events"]                = MaxInputEvents;
	input_limits["max_typed_text_chars"]      = MaxTypedTextChars;
	input_limits["max_event_time_ms"]         = MaxEventTimeMs;
	input_limits["max_event_frame"]           = MaxEventFrame;
	input_limits["min_typing_cps"]            = MinTypingCps;
	input_limits["max_typing_cps"]            = MaxTypingCps;
	input_limits["replay_stall_threshold_ms"] = ReplayStallThresholdMs;
	input_limits["max_recording_name_length"] = MaxRecordingNameLength;
	input_limits["max_stored_recordings"]     = MaxStoredRecordings;
	input_limits["max_mouse_coordinate"]      = MaxMouseCoordinate;

	json cpu_control_limits;
	cpu_control_limits["cycles_min"] = CpuCyclesMin;
	cpu_control_limits["cycles_max"] = CpuCyclesMax;

	json freeze_limits;
	freeze_limits["max_entries"] = FreezeRegistry::MaxEntries;

	json script_limits;
	script_limits["max_body_bytes"] = Lua::ScriptValidator::MaxBodySize;
	script_limits["max_memory_bytes"] = Lua::LuaEngine::DefaultMemoryCapBytes;
	script_limits["instruction_limit"] = Lua::LuaEngine::DefaultInstructionLimit;
	script_limits["wall_clock_limit_ms"] = Lua::LuaEngine::DefaultWallClockLimitMs;
	script_limits["max_log_tail_bytes"] = Lua::MaxLogTailBytes;
	script_limits["max_output_nodes"]   = Lua::MaxOutputNodes;
	script_limits["max_output_bytes"]   = Lua::MaxOutputBytes;

	json wait_limits;
	wait_limits["min_timeout_ms"]     = MinWaitTimeoutMs;
	wait_limits["max_timeout_ms"]     = MaxWaitTimeoutMs;
	wait_limits["default_timeout_ms"] = DefaultWaitTimeoutMs;
	wait_limits["max_pattern_len"]    = MaxPatternLen;
	wait_limits["max_waiters"]        = MaxWaiters;

	json j;
	j["memory"] = ToJson(AlwaysOn("always available", memory_limits));
	j["input"]  = ToJson(AlwaysOn("always available", input_limits));
	j["cpu_registers"] = ToJson(AlwaysOn("always available"));
	j["cpu_control"] = ToJson(AlwaysOn("always available", cpu_control_limits));
	j["port_io"]  = ToJson(AlwaysOn("always available"));
	j["freeze"]   = ToJson(AlwaysOn("always available", freeze_limits));
	j["debugger"] = ToJson(
	        ComputeDebuggerCapability(static_cast<bool>(C_DEBUGGER),
	                                  static_cast<bool>(C_HEAVY_DEBUGGER),
	                                  CPU_GetActiveCoreKind()));
	j["debug_call"] = ToJson(
	        ComputeDebugCallCapability(static_cast<bool>(C_DEBUGGER)));
	j["script"] = ToJson(AlwaysOn("always available", script_limits));
	json disassemble_limits;
	disassemble_limits["max_count"] = MaxDisassembleCount;
	// Unlike every other debugger.* facility, decoding instruction bytes
	// into text doesn't need C_DEBUGGER (2.5) - the interactive debugger
	// UI and the disassembler underneath it are separate concerns.
	j["disassemble"] = ToJson(
	        AlwaysOn("always available, regardless of the debugger capability",
	                 disassemble_limits));
	json backtrace_limits;
	backtrace_limits["max_frames"]     = MaxBacktraceFrames;
	backtrace_limits["default_frames"] = DefaultBacktraceFrames;
	// Same reasoning as disassemble: walking SS:BP and decoding bytes to
	// confirm a call site doesn't need C_DEBUGGER either. debug_step_out
	// is a different story - it plants a breakpoint, so it stays behind
	// the debugger capability above like every other execution-control
	// tool.
	j["backtrace"] = ToJson(
	        AlwaysOn("always available, regardless of the debugger capability",
	                 backtrace_limits));
	json drive_limits;
	drive_limits["max_images_per_root"]   = MaxImagesPerRoot;
	drive_limits["max_directory_entries"] = MaxDirEntriesPerListing;
	j["drive"]   = ToJson(AlwaysOn("always available", drive_limits));

	json dos_io_trace_limits;
	dos_io_trace_limits["max_records"] = DosIoTrace::Recorder::MaxSamples;
	dos_io_trace_limits["default_records"] = DosIoTrace::Recorder::DefaultLimit;
	dos_io_trace_limits["max_page_records"] = MaxIoTracePageRecords;
	j["dos_io_trace"] = ToJson(AlwaysOn("always available", dos_io_trace_limits));
	j["capture"] = ToJson(AlwaysOn("always available"));
	j["wait"]    = ToJson(AlwaysOn("always available", wait_limits));

	json batch_limits;
	batch_limits["max_ops"]           = MaxBatchOps;
	batch_limits["max_read_bytes"]    = MaxBatchReadBytes;
	batch_limits["max_write_bytes"]   = MaxBatchWriteBytes;
	batch_limits["base_timeout_ms"]   = BatchBaseTimeoutMs;
	batch_limits["per_op_timeout_ms"] = BatchPerOpTimeoutMs;
	batch_limits["max_timeout_ms"]    = BatchMaxTimeoutMs;
	j["batch"] = ToJson(AlwaysOn("always available", batch_limits));

	return j;
}

json FeaturesProjection(const json& capabilities)
{
	json features;
	for (const auto& [group, info] : capabilities.items()) {
		features[group] = info.value("state", "off") != "off";
	}
	return features;
}

json BuildServerLimits()
{
	json j;
	j["max_request_body_bytes"]    = MaxRequestBodyBytes;
	j["bridge_default_timeout_ms"] = DefaultBridgeTimeoutMs;
	return j;
}

} // namespace Webserver
