// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#ifndef DOSBOX_DEBUGGER_BACKTRACE_H
#define DOSBOX_DEBUGGER_BACKTRACE_H

#include <cstdint>
#include <vector>

// Call-stack walking, available unconditionally (not gated behind
// C_DEBUGGER - same reasoning as debugger_disasm.h: walking SS:BP and
// decoding bytes to confirm a call site has nothing to do with breakpoints
// or single-stepping). The stack and near frames resolve through the
// live SS and CS bases, so they are right in every CPU mode. A far frame's
// segment (read off the stack at a far return) can only be taken as a
// real-mode paragraph (seg << 4): there is no telling which descriptor
// table a selector found on the stack belongs to, so in protected mode
// everything above a far frame is unreliable.
//
// This is inherently a heuristic, best-effort feature (see mcp-plan.md
// 2.7): DOS real-mode code is full of hand-written asm, interrupt
// handlers and leaf routines with no BP-based frame at all. A frame is
// only ever reported as high_confidence when its return address was
// independently confirmed - everything else is a plausible-looking guess
// and should be treated as such.
enum class DebugBacktraceStopReason : uint8_t {
	MaxFrames, // hit the caller's requested/max frame count - the chain may
	           // continue further
	BpZero,    // saved BP was 0
	BpNotIncreasing,     // saved BP didn't move to a strictly higher offset
	                     // (cycle/corruption guard)
	BpBelowStackPointer, // saved BP was below the live stack pointer
	BpOutOfRange,   // offset wraps past the stack segment's own range, or
	                // outside emulated memory
	StackReadFault, // reading the saved BP/return IP faulted
};

struct DebugStackFrame {
	// This frame's own BP (its saved-BP value read from the callee's
	// frame, or the live register for frame 0). Purely informational -
	// callers who want the frame's contents can read it back via the
	// memory API.
	uint32_t bp      = 0;
	uint16_t segment = 0;
	uint32_t offset  = 0;
	// True only for frame 0 (the live PC - not a guess at all) or a
	// frame whose return address was confirmed by backward-decoding a
	// matching *near* CALL instruction ending exactly there. False means
	// the BP chain looked structurally sound but nothing confirmed it's
	// a real frame - the common case for hand-written asm, leaf
	// routines, and far calls (deliberately not chased - see
	// debugger_backtrace.cpp). A false frame's segment is a same-segment
	// guess, propagated from its caller, and may be wrong.
	//
	// Frame 1 is also false when its call site is confirmed but there
	// are signs that BP is not the frame of the routine at the PC (a
	// routine without a frame leaves BP at its caller's), since the
	// frame is then the caller's caller.
	bool high_confidence = false;
};

struct DebugBacktrace {
	std::vector<DebugStackFrame> frames = {};
	DebugBacktraceStopReason stop_reason = DebugBacktraceStopReason::MaxFrames;
};

// Walks SS:BP starting at the live CS:EIP/EBP, up to max_frames deep
// (frame 0 is always the live position; max_frames == 0 returns no
// frames at all). Runs entirely within the caller's own Bridge Command -
// reads live CPU/memory state directly, does not queue one itself.
//
// Where the instruction at CS:EIP shows that BP is not this routine's
// frame yet or any more (its first instruction, between `push bp` and
// `mov bp, sp`, at its ret), frame 1 is read off the top of the stack
// instead and the BP chain continues from there.
DebugBacktrace DEBUG_Backtrace(uint32_t max_frames);

#endif // DOSBOX_DEBUGGER_BACKTRACE_H
