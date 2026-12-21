// SPDX-FileCopyrightText:  2002-2025 The DOSBox Team
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef DOSBOX_DEBUG_H
#define DOSBOX_DEBUG_H

#include "config/config.h"
#include "config/setup.h"
#include "dosbox.h"
#include "hardware/memory.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#if C_DEBUGGER

void DEBUG_AddConfigSection(const ConfigPtr& conf);
void DEBUG_Init();
void DEBUG_Destroy();

void DEBUG_DrawScreen();
bool DEBUG_Breakpoint();
bool DEBUG_IntBreakpoint(uint8_t intNum);

// Disarms every breakpoint (patched INT3 bytes go back to the original
// code) and returns the ids of those that were armed, for
// DEBUG_RearmBreakpoints to arm exactly those again. Used around code that
// must see and snapshot the unpatched guest memory (DebugCall).
std::vector<uint64_t> DEBUG_DisarmBreakpoints();
void DEBUG_RearmBreakpoints(const std::vector<uint64_t>& ids);
// Both stop the guest, and do nothing when it is stopped already: the
// current stop stays the current stop. DEBUG_Enable is the Pause hotkey's
// handler and also empties the guest's keyboard buffer, so the hotkey's own
// keys do not reach the guest. DEBUG_Pause is for callers without a key
// press behind them (debug/pause) and leaves the buffer alone: keys queued
// through the input API are still delivered after the resume.
void DEBUG_Enable(bool pressed);
void DEBUG_Pause();
void DEBUG_CheckExecuteBreakpoint(uint16_t seg, uint32_t off);
bool DEBUG_ExitLoop(void);
bool DEBUG_IsDebugging();

// Resume and step entry points for callers other than the interactive
// debugger UI (the automation API). They only record the request and
// return whether it was accepted (false when not paused, or when another
// request is still waiting). The debugger loop carries it out right after
// the Bridge pump that delivered it, so the instruction has not run yet
// when these return. One rule holds for all of them: the instruction at
// the current address executes for real, exactly once, also when a
// breakpoint sits on it, and breakpoints are armed after that.
//
// After DEBUG_Resume the guest counts as running (DEBUG_IsDebugging() is
// false) and the next stop is published by whatever causes it.
bool DEBUG_Resume(void);

// Runs `count` instructions (1..DEBUG_MaxStepCount) and stays paused. A
// callback instruction (the stub behind an INT 21h, say) runs its handler
// as part of the step. From the second instruction on a breakpoint ends
// the burst early; that stop is published as "breakpoint", with the
// instruction it sits on not yet executed. Everything else is published
// as "step". The burst also ends early after a callback that ends a nested
// machine loop. Callers wait for the stop like for any other.
//
// An instruction is one instruction on every core: the dynamic cores step
// through the normal core.
bool DEBUG_SingleStep(int32_t count = 1);
constexpr int32_t DEBUG_MaxStepCount = 64;

// Runs to the next call/int/loop/rep by planting a one-shot breakpoint
// past it and resuming (matches the F10 key handler); returns false when
// the current instruction isn't one of those, so the caller can fall back
// to DEBUG_SingleStep(). Like DEBUG_Resume, the actual stop happens
// arbitrarily later, published by whatever runs next - callers poll
// debug/wait for it.
bool DEBUG_StepOver();

// Plants a one-shot breakpoint at seg:off and resumes - the run-to-cursor
// pattern, with an explicit target instead of StepOver's disassembly-based
// detection. Same "actual stop happens later" caveat as DEBUG_StepOver.
//
// The breakpoints these three plant are transient: whatever stops the guest
// next, the target or something else, takes them out again.
//
// False as well when no breakpoint can ever be armed at the target, see
// DEBUG_CanBreakAt: the guest would run on with nothing to stop it.
bool DEBUG_RunToAddress(uint16_t seg, uint32_t off);

// Whether an execute breakpoint at seg:off can stop the guest. Always for
// an address that resolves, except in ROM in a build without the heavy
// debugger: its breakpoints are a 0xCC written over the instruction, and
// ROM does not take one. An address whose page is not present counts as
// possible, since arming is retried while the guest runs.
// Emulation thread only.
bool DEBUG_CanBreakAt(uint16_t seg, uint32_t off);

// Runs until the current frame returns, by backtracing (debugger_backtrace.h)
// to the caller's return address and delegating to DEBUG_RunToAddress.
// Only proceeds when that frame resolves with high confidence - the same
// shaky-frame-pointer heuristics that make the walk uncertain would make
// the planted breakpoint just as likely to land somewhere nonsensical, so
// returns false instead of guessing. Same "actual stop happens later"
// caveat as DEBUG_StepOver/DEBUG_RunToAddress.
bool DEBUG_StepOut();

void DEBUG_RefreshPage(int scroll);
Bitu DEBUG_EnableDebugger();

// Breakpoint API for callers other than the interactive debugger UI (e.g.
// the automation API). AH/AL values equal to DEBUG_BPINT_ANY are wildcards,
// matching any interrupt AH/AL respectively; mirrors the BPINT_ALL sentinel
// used by the BPINT command.
constexpr uint16_t DEBUG_BPINT_ANY = 0x100;

// Caps for what the automation API may add. Every add, list and match walks
// the whole list, and the lists are filled from untrusted requests.
constexpr int DEBUG_MaxBreakpoints = 256;
constexpr int DEBUG_MaxWatches     = 256;

// The linear address seg:off stands for right now, resolved the way
// breakpoints and watches resolve it: the live CS base for the current code
// segment, the descriptor base for another valid selector in protected
// mode, seg * 16 otherwise (real mode, V86 mode, unknown selectors).
// Nothing when base + offset runs past 4 GiB or, without guest paging, past
// emulated memory: 32-bit arithmetic would wrap such an address into low
// memory, and a breakpoint there patches a byte the caller never named.
// Depends on the CPU mode, so emulation thread only.
std::optional<uint32_t> DEBUG_ResolveAddress(uint16_t seg, uint32_t off);

enum class DebugBreakpointType { Execute, Interrupt, Memory };

// Why a breakpoint is not armed. Only execute breakpoints in a build
// without the heavy debugger know the last two: they are armed by writing
// a 0xCC over the instruction.
enum class DebugUnarmedReason {
	// It is armed
	None,
	// Nothing is armed while the guest is stopped. The resume arms it.
	Disarmed,
	// The page is not present, or takes no write at the guest's
	// privilege level. Retried while the guest runs.
	PageNotPresent,
	// ROM, or an address with no memory behind it: the 0xCC does not
	// stay. Cannot fire in this build.
	ReadOnlyMemory,
	// The guest has written over the 0xCC. Armed again when a program
	// is loaded or the guest is next resumed.
	Overwritten,
};

// Only meaningful when type == Memory: which access the breakpoint fires
// on. Write matches the interactive console's BPM command (the long-
// standing default - a plain watched-value-changed check); Read matches
// BPMR. BPPM/BPLM (protected-mode and linear-address memory breakpoints)
// have no REST equivalent yet and aren't reachable through this enum.
enum class DebugMemoryTrigger { Write, Read };

// Registers a breakpoint condition can compare against. Deliberately a
// small, self-contained set rather than a reuse/extension of
// Webserver::RegisterKind (webserver/cpu.cpp): that table backs
// PUT /api/v1/cpu/register, and widening it with 8/16-bit sub-registers
// for this read-only purpose risks also widening what that write route
// silently accepts (it did, when tried - WriteRegisterCommand::Execute has
// no width handling and would overwrite the whole 32-bit register). Kept
// separate on purpose; a real sub-register write API is independent work.
enum class ConditionRegister : uint8_t {
	Eax,
	Ebx,
	Ecx,
	Edx,
	Esi,
	Edi,
	Esp,
	Ebp,
	Ax,
	Bx,
	Cx,
	Dx,
	Si,
	Di,
	Sp,
	Bp,
	Al,
	Bl,
	Cl,
	Dl,
	Ah,
	Bh,
	Ch,
	Dh,
	Cs,
	Ds,
	Es,
	Ss,
	Fs,
	Gs,
};

enum class ConditionOp : uint8_t { Eq, Ne, Lt, Le, Gt, Ge };

// Fixed-shape breakpoint condition, never an expression parser: either a
// register comparison or a memory-operand comparison, validated entirely
// on the web thread before it ever reaches CBreakpoint. Kind::None means
// no condition - the breakpoint always stops, as before this existed.
struct DebugBreakpointCondition {
	enum class Kind { None, Register, Memory };
	Kind kind = Kind::None;
	// Register form
	ConditionRegister reg = ConditionRegister::Eax;
	// Memory form
	uint16_t segment = 0;
	uint32_t offset  = 0;
	uint8_t width    = 1; // 1, 2, or 4 bytes
	// Shared
	ConditionOp op = ConditionOp::Eq;
	uint32_t value = 0;
};

struct DebugBreakpointInfo {
	// Monotonic, assigned once at construction, never reused or
	// renumbered - the stable identifier index deliberately isn't. Use
	// this, not index, to refer to a breakpoint across calls that add or
	// remove others.
	uint64_t id               = 0;
	uint32_t index            = 0;
	DebugBreakpointType type  = DebugBreakpointType::Execute;
	uint16_t segment          = 0;
	uint32_t offset           = 0;
	// What segment:offset resolved to when the breakpoint was created.
	// Two breakpoints are at the same place when this matches, however
	// their segment:offset pairs are spelled. Not set for interrupts.
	uint32_t address          = 0;
	uint8_t int_num           = 0;
	uint16_t ah               = 0;
	uint16_t al               = 0;
	bool once                 = false;
	// For an execute breakpoint without the heavy debugger: its 0xCC is
	// in guest memory right now.
	bool active                       = false;
	DebugUnarmedReason unarmed_reason = DebugUnarmedReason::Disarmed;
	// Counts every genuine match at this breakpoint's location, whether
	// or not a condition/ignore_count went on to silently skip it.
	uint32_t hit_count = 0;
	// Remaining skips: decremented (not touched by a false condition)
	// each time the condition holds but this is still being ignored.
	int32_t ignore_count               = 0;
	DebugBreakpointCondition condition = {};
	// Only meaningful when type == DebugBreakpointType::Memory.
	DebugMemoryTrigger memory_trigger = DebugMemoryTrigger::Write;
};

// Once-only breakpoints delete themselves the moment they match, before a
// condition/ignore_count could ever be consulted - combining once=true
// with either is rejected at validation time rather than silently
// ignored (see DebugAddBreakpointCommand::Post).
//
// All three return the new breakpoint, or nothing when
// DEBUG_MaxBreakpoints are set already. One added while the guest is
// running is armed at once; while paused nothing is armed and the resume
// arms it.
std::optional<DebugBreakpointInfo> DEBUG_AddExecuteBreakpoint(
        uint16_t seg, uint32_t off, bool once = false, int32_t ignore_count = 0,
        const DebugBreakpointCondition& condition = {});
std::optional<DebugBreakpointInfo> DEBUG_AddIntBreakpoint(
        uint8_t int_num, uint16_t ah, uint16_t al, bool once = false,
        int32_t ignore_count = 0, const DebugBreakpointCondition& condition = {});
std::optional<DebugBreakpointInfo> DEBUG_AddMemBreakpoint(
        uint16_t seg, uint32_t off, bool once = false, int32_t ignore_count = 0,
        const DebugBreakpointCondition& condition = {},
        DebugMemoryTrigger trigger                = DebugMemoryTrigger::Write);
// Index is the breakpoint's position in DEBUG_ListBreakpoints(), which
// shifts whenever a breakpoint is added or removed -- it is not a stable
// identifier across calls that mutate the breakpoint list. Prefer
// DEBUG_DeleteBreakpointById where the caller has an id.
bool DEBUG_DeleteBreakpointByIndex(uint32_t index);
// Never one of the debugger's own breakpoints, which have ids as well.
bool DEBUG_DeleteBreakpointById(uint64_t id);
void DEBUG_DeleteAllBreakpoints(void);
std::vector<DebugBreakpointInfo> DEBUG_ListBreakpoints(void);

// Watched variables: the interactive console's IV/SV/LV commands, exposed
// for automation. Address is the only real identity a watch has (matches
// CDebugVar, which is keyed on the resolved linear address, not name) -
// there is no id like breakpoints have. value/has_value are read live at
// list time (a direct memory probe, the same one the interactive variable
// panel itself performs) rather than trusting any previously cached
// value, since nothing keeps that cache warm when the panel isn't being
// drawn.
struct DebugWatchInfo {
	std::string name;
	// Only meaningful when has_segment_offset is true - a watch loaded
	// from a console-saved variable file only ever has the flat address
	// (the persisted format never stored segment:offset), never both.
	uint16_t segment        = 0;
	uint32_t offset         = 0;
	bool has_segment_offset = false;
	uint32_t address        = 0;
	bool has_value          = false;
	uint16_t value          = 0;
};

enum class DebugAddWatchResult {
	Added,
	// DEBUG_MaxWatches are set already
	LimitReached,
	// The address has a watch. A second one would only be reachable
	// through the first: address is all a watch is known by.
	AlreadyWatched,
};

// name is capped at 15 characters (+ NUL), matching the IV command's
// fixed 16-byte buffer; longer names are the caller's (webserver layer's)
// job to reject before reaching here.
DebugAddWatchResult DEBUG_AddWatch(const std::string& name, uint16_t seg,
                                   uint32_t off);
// Removes every watch at the address (the console can still create
// several); false when there was none.
bool DEBUG_RemoveWatch(uint32_t address);
void DEBUG_RemoveAllWatches();
std::vector<DebugWatchInfo> DEBUG_ListWatches();

void LOG_StartUp();
void LOG_Init();
void LOG_Destroy();

// Strips trailing CR/LF so each log sink can apply its own line ending.
std::string_view DBGUI_TrimTrailingNewlines(const std::string_view text);

extern Bitu cycle_count;
extern Bitu debugCallback;

#endif // C_DEBUGGER

#if C_DEBUGGER && C_HEAVY_DEBUGGER
bool DEBUG_HeavyIsBreakpoint();
void DEBUG_HeavyWriteLogInstruction();

template <typename T>
void DEBUG_UpdateMemoryReadBreakpoints(const PhysPt addr);

#else

template <typename T>
constexpr void DEBUG_UpdateMemoryReadBreakpoints(const PhysPt)
{
	// no-op
}
#endif // C_DEBUGGER && C_HEAVY_DEBUGGER

#if C_DEBUGGER && !C_HEAVY_DEBUGGER
// How many restores of deleted breakpoints are kept waiting for their page
// to come back. Past that the oldest is given up and its 0xCC stays.
constexpr int DEBUG_MaxOrphanedRestores = 64;

// Returns the original byte for every location in [start, end) where a
// breakpoint's 0xCC stands in guest memory right now, as address -> byte.
// That is every armed execute breakpoint, and also a breakpoint that was
// disarmed or deleted while its page was not present: its 0xCC is still
// there until the restore can be done (retried whenever breakpoints are
// armed or disarmed).
// A location is listed for as long as the debugger has a byte to put back
// there. The guest may have written other code over the 0xCC since, so a
// reader swaps a byte in only where it read 0xCC (GuestMemory::Read does).
// One pass over the patches regardless of the range size, so a
// caller reading a large span (e.g. a memory pattern scan) can
// substitute bytes with an O(1) lookup per address instead of
// re-scanning the whole breakpoint list once per byte - the latter
// costs range_size * breakpoint_count, which no per-request CPU budget
// aimed at the read itself would anticipate. Only meaningful on this
// build: the heavy debugger checks breakpoints without patching guest
// memory, so there is nothing to substitute there.
std::unordered_map<PhysPt, uint8_t> DEBUG_GetOriginalBytesInRange(PhysPt start,
                                                                  PhysPt end);

// For a host write of `data` to guest memory at `start`. Where a
// breakpoint's 0xCC stands in that range, the byte meant for the address
// becomes the byte the debugger puts back later, and the 0xCC stays: the
// breakpoint keeps firing, and reads (which swap the saved byte in) show
// what was written. Returns those addresses in ascending order. The
// caller writes every other byte of the range itself and leaves these
// alone.
// Like DEBUG_GetOriginalBytesInRange this stays away from GuestMemory.
std::vector<PhysPt> DEBUG_StoreUnderBreakpoints(PhysPt start,
                                                std::span<const uint8_t> data);

#else

inline std::unordered_map<PhysPt, uint8_t> DEBUG_GetOriginalBytesInRange(PhysPt, PhysPt)
{
	return {};
}

inline std::vector<PhysPt> DEBUG_StoreUnderBreakpoints(PhysPt,
                                                       std::span<const uint8_t>)
{
	return {};
}
#endif // C_DEBUGGER && !C_HEAVY_DEBUGGER

#endif // DOSBOX_DEBUG_H
