// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "debugger_backtrace.h"

#include "debugger.h"
#include "debugger_disasm.h"

#include "cpu/cpu.h"
#include "cpu/paging.h"
#include "hardware/memory.h"
#include "webserver/guest_memory.h"

#include <array>
#include <cstring>
#include <optional>
#include <span>

namespace {

// Candidate backward-decode lengths, in bytes - the shortest common near-
// CALL encodings: FF /2 register-indirect with no displacement (2, e.g.
// "call eax"), E8 rel16 (3, the ordinary 16-bit near call), E8 rel32 or
// 9A ptr16:16 (5 - ambiguous by length alone, resolved below by rejecting
// the far opcode/keyword), FF /2 with a SIB byte and a disp32 (7, a jump-
// table-style indirect call). Deliberately a small, bounded heuristic set
// (this is where 2.7's "max_frames * 4 DasmI386 calls" budget comes
// from), not an attempt to enumerate every legal CALL encoding.
constexpr uint32_t ProbeLengths[] = {2, 3, 5, 7};

// How far up from the stack pointer frame 1 is checked for the return
// address of a routine without a frame of its own (see HasNearerReturn).
constexpr uint32_t MaxScannedStackSlots = 32;

constexpr uint64_t LinearSpaceBytes = uint64_t{1} << 32;

// Whether [address, address + length) can hold guest data at all. With
// paging on any linear address may be mapped; the reads themselves say
// whether it is. Without, memory ends where emulated RAM does.
bool IsAddressable(const uint64_t address, const uint64_t length)
{
	const uint64_t limit = paging.enabled
	                             ? LinearSpaceBytes
	                             : static_cast<uint64_t>(MEM_TotalPages()) *
	                                       MemPageSize;
	return address + length <= limit;
}

// The live CS resolves through its real base, which is right in every CPU
// mode. Any other segment value (a far caller's) can only be taken as a
// real-mode paragraph - see debugger_backtrace.h.
uint64_t CodeAddress(const uint16_t segment, const uint32_t offset)
{
	const uint64_t base = (segment == SegValue(cs))
	                            ? SegPhys(cs)
	                            : static_cast<uint64_t>(segment) << 4;
	return base + offset;
}

uint64_t StackAddress(const uint32_t offset)
{
	return static_cast<uint64_t>(SegPhys(ss)) + offset;
}

// A near call found to end right at a return address. For a direct call
// (E8) the offset it calls is known, which is where the called routine
// starts, unless the call goes to a thunk (see RoutineStart).
struct NearCallSite {
	std::optional<uint32_t> target_offset = {};
};

bool ReadCode(uint64_t address, std::span<uint8_t> out);

// How many jumps in a row are followed from a call target
constexpr int MaxThunkHops = 4;

// Where the routine a call to `offset` runs really starts. Linkers, overlay
// managers and import tables put a bare jump in between: the call goes to
// the jump, which may sit anywhere, and the routine is where the jump
// leads. Comparing the PC with the address of the jump says nothing about
// which routine the PC is in.
//
// Nothing when the jump is indirect or leaves the segment: the routine
// then starts somewhere this cannot tell.
std::optional<uint32_t> RoutineStart(const uint16_t segment, uint32_t offset,
                                     const bool bit32)
{
	constexpr uint8_t OpJmpShort    = 0xEB;
	constexpr uint8_t OpJmpNear     = 0xE9;
	constexpr uint8_t OpJmpFar      = 0xEA;
	constexpr uint8_t OpGroup5      = 0xFF;
	constexpr uint8_t ModRmRegShift = 3;
	constexpr uint8_t ModRmRegMask  = 7;
	constexpr uint8_t Group5JmpNear = 4;
	constexpr uint8_t Group5JmpFar  = 5;

	const uint32_t ip_mask = bit32 ? 0xFFFFFFFF : 0xFFFF;
	for (int hop = 0; hop < MaxThunkHops; ++hop) {
		// The longest of these is E9 with a 32-bit displacement
		std::array<uint8_t, 5> code = {};
		if (!ReadCode(CodeAddress(segment, offset), code)) {
			return offset;
		}
		uint32_t next        = 0;
		int32_t displacement = 0;
		switch (code[0]) {
		case OpJmpShort:
			next         = offset + 2;
			displacement = static_cast<int8_t>(code[1]);
			break;
		case OpJmpNear:
			if (bit32) {
				next         = offset + 5;
				displacement = static_cast<int32_t>(
				        code[1] | (code[2] << 8) | (code[3] << 16) |
				        (static_cast<uint32_t>(code[4]) << 24));
			} else {
				next         = offset + 3;
				displacement = static_cast<int16_t>(
				        code[1] | (code[2] << 8));
			}
			break;
		case OpJmpFar: return std::nullopt;
		case OpGroup5: {
			const auto operation = (code[1] >> ModRmRegShift) &
			                       ModRmRegMask;
			if (operation == Group5JmpNear || operation == Group5JmpFar) {
				return std::nullopt;
			}
			return offset;
		}
		default: return offset;
		}
		offset = (next + static_cast<uint32_t>(displacement)) & ip_mask;
	}
	return offset;
}

// Backward-decodes candidate call sites ending exactly at return_offset
// within `segment`, confirming a *near* call only - far calls (the CS
// pushed alongside IP) aren't chased: disambiguating them would mean
// treating an arbitrary stack slot as a plausible segment selector and
// decoding whatever happens to be there, which trades a small
// false-negative rate (far-called frames stay low_confidence) for
// avoiding a real false-positive risk. Confirms a call the same way
// DEBUG_StepOver already trusts DasmI386's rendered text to recognise
// one (debugger.cpp) - matched against "call " with the trailing space,
// not a bare substring search, since the decoder also renders an
// unrelated "callback %Iw" mnemonic (DOSBox's own DOS/BIOS callback
// trampoline opcode) that a plain search for "call" would also match.
//
// Far calls are rejected from the rendered text alone, not by peeking at
// the raw byte(s) at candidate_offset: a direct far call (opcode 0x9A)
// preceded by prefix bytes (a segment override, say) has its opcode byte
// somewhere *inside* the candidate window, not at the start of it, so a
// fixed-position raw-byte check can miss it entirely while the decode
// still lands exactly on return_offset and renders a plausible-looking
// "call ..." mnemonic - a false near-call confirmation for what's
// actually a far call. FF /3 far-indirect always renders its "far "
// keyword regardless of any prefix (checked below); the direct 0x9A form
// never does, but its %Ap operand format always renders as two colon-
// joined hex groups ("call 5678:1234") - checked here instead, which
// stays correct no matter how many prefix bytes precede the opcode. This
// also rejects the rarer near form of a segment-overridden memory
// operand (e.g. "call near ds:[1234]"), which also contains a colon -
// an accepted, conservative false negative (stays low_confidence rather
// than risk a wrong high-confidence far-call match).
std::optional<NearCallSite> ConfirmNearCallSite(const uint16_t segment,
                                                const uint32_t return_offset,
                                                const bool bit32)
{
	for (const uint32_t len : ProbeLengths) {
		if (return_offset < len) {
			continue;
		}
		const uint32_t candidate_offset = return_offset - len;
		const uint64_t candidate_address = CodeAddress(segment,
		                                               candidate_offset);
		if (!IsAddressable(candidate_address, len)) {
			continue;
		}

		char text[256];
		const Bitu length = DasmI386(text,
		                             sizeof(text),
		                             static_cast<PhysPt>(candidate_address),
		                             candidate_offset,
		                             bit32);
		if (DasmHitUnreadableByte()) {
			continue;
		}
		if (length != len) {
			// Didn't land exactly on return_offset.
			continue;
		}
		if (std::strncmp(text, "call ", 5) != 0) {
			continue;
		}
		if (std::strstr(text, "far") != nullptr) {
			// FF /3 far indirect - out of scope, see above.
			continue;
		}
		if (std::strchr(text, ':') != nullptr) {
			// Direct far call (CALL ptr16:16/32) - out of scope,
			// see above.
			continue;
		}
		NearCallSite site = {};
		if (DasmHasRelativeTarget()) {
			// cur_ip was the offset, so this is one too. A 16-bit
			// call wraps inside the segment.
			const auto target = static_cast<uint32_t>(
			        DasmLastRelativeTarget());
			site.target_offset = RoutineStart(segment,
			                                  (DasmLastOperandSize() == 16)
			                                          ? (target & 0xFFFF)
			                                          : target,
			                                  bit32);
		}
		return site;
	}
	return std::nullopt;
}

// One stack slot: a word or dword at an offset into SS. Not the
// mem_read*_checked accessors: those judge the access by the guest's
// current CPL and leave CR2 and the pending exception state modified when
// they report a fault.
std::optional<uint32_t> ReadStackSlot(const uint32_t offset, const uint32_t width)
{
	const uint64_t address = StackAddress(offset);
	if (!IsAddressable(address, width)) {
		return std::nullopt;
	}
	const auto linear = static_cast<uint32_t>(address);
	if (width == 4) {
		return Webserver::GuestMemory::ReadDword(linear);
	}
	return Webserver::GuestMemory::ReadWord(linear);
}

// Code bytes as the program has them: an armed breakpoint's 0xCC is
// replaced by the byte it stands on.
bool ReadCode(const uint64_t address, const std::span<uint8_t> out)
{
	if (!IsAddressable(address, out.size())) {
		return false;
	}
	const auto linear = static_cast<uint32_t>(address);
	if (!Webserver::GuestMemory::Read(linear, out)) {
		return false;
	}
	const auto end = static_cast<PhysPt>(linear + out.size());
	constexpr uint8_t Int3Opcode = 0xCC;
	for (const auto& [patched, original] :
	     DEBUG_GetOriginalBytesInRange(linear, end)) {
		// Anything but 0xCC is code the guest wrote there since
		if (out[patched - linear] == Int3Opcode) {
			out[patched - linear] = original;
		}
	}
	return true;
}

// Where the return address of the routine at CS:EIP is, going by the
// instruction about to execute. BP only describes the routine's own frame
// between its prologue and its epilogue; before `mov bp, sp` and from the
// `ret` on, BP is still or again the caller's, and a walk that starts from
// it skips the caller.
enum class ReturnLocation {
	// At the routine's first instruction, or at its near ret
	StackTop,
	// After `push bp`, before `mov bp, sp`
	AboveSavedBp,
	// At a far ret or an iret: offset on top, segment above it
	FarStackTop,
	// Nothing recognised. BP is taken to be this routine's frame.
	Frame,
};

constexpr uint8_t OpPushBp = 0x55;
constexpr uint8_t OpIncBp  = 0x45;
constexpr uint8_t OpEnter  = 0xC8;

// 8B EC and 89 E5 both encode `mov bp, sp`
bool IsMovBpSp(const uint8_t first, const uint8_t second)
{
	return (first == 0x8B && second == 0xEC) ||
	       (first == 0x89 && second == 0xE5);
}

ReturnLocation ClassifyReturnLocation(const uint64_t pc)
{
	std::array<uint8_t, 4> code = {};
	if (!ReadCode(pc, code)) {
		return ReturnLocation::Frame;
	}
	switch (code[0]) {
	case 0xC3: // ret
	case 0xC2: // ret imm16
		return ReturnLocation::StackTop;
	case 0xCB: // retf
	case 0xCA: // retf imm16
	case 0xCF: // iret
		return ReturnLocation::FarStackTop;
	case OpEnter: return ReturnLocation::StackTop;
	default: break;
	}
	if (code[0] == OpPushBp && IsMovBpSp(code[1], code[2])) {
		return ReturnLocation::StackTop;
	}
	// The far-routine prologue of 16-bit Windows-era compilers:
	// inc bp / push bp / mov bp, sp
	if (code[0] == OpIncBp && code[1] == OpPushBp &&
	    IsMovBpSp(code[2], code[3])) {
		return ReturnLocation::StackTop;
	}
	if (IsMovBpSp(code[0], code[1]) && pc > 0) {
		std::array<uint8_t, 1> previous = {};
		if (ReadCode(pc - 1, previous) && previous[0] == OpPushBp) {
			return ReturnLocation::AboveSavedBp;
		}
	}
	return ReturnLocation::Frame;
}

struct WalkContext {
	bool bit32          = false;
	uint32_t width      = 2;
	uint32_t live_sp    = 0;
	uint64_t stack_mask = 0xFFFF;
};

// True when the stack between SP and the frame at `bp` holds the return
// address of a routine nearer to `pc_offset` than the one that frame
// belongs to. That is what a routine without a frame of its own looks
// like: BP is still its caller's, and its own return address sits a few
// slots above SP.
//
// Decided by the routine each return address was called into: for the
// frame's own routine that start is `frame_start` (unknown when the frame
// was reached through an indirect call), and a slot counts when its call
// went to a routine that starts after that and not after the PC. Stale
// return addresses in uninitialised locals fail this, since the routines
// they were called into lie outside the one that is executing. A slot
// whose call was indirect says nothing either way, except on top of the
// stack: a routine with a frame has its locals or saved registers there.
bool HasNearerReturn(const WalkContext& ctx, const uint16_t segment,
                     const uint32_t pc_offset, const uint32_t bp,
                     const std::optional<uint32_t> frame_start)
{
	uint32_t slot = ctx.live_sp;
	for (uint32_t i = 0; i < MaxScannedStackSlots && slot < bp;
	     ++i, slot += ctx.width) {
		if (static_cast<uint64_t>(slot) + ctx.width - 1 > ctx.stack_mask) {
			break;
		}
		const auto value = ReadStackSlot(slot, ctx.width);
		if (!value) {
			break;
		}
		const auto site = ConfirmNearCallSite(segment, *value, ctx.bit32);
		if (!site) {
			continue;
		}
		if (!site->target_offset) {
			if (slot == ctx.live_sp) {
				return true;
			}
			continue;
		}
		const uint32_t start = *site->target_offset;
		if (start <= pc_offset && (!frame_start || start > *frame_start)) {
			return true;
		}
	}
	return false;
}

// The caller of the routine at CS:EIP when its return address is on top of
// the stack rather than in a BP frame. Nothing when the slot cannot be
// read.
std::optional<DebugStackFrame> FrameFromStackTop(const WalkContext& ctx,
                                                 const ReturnLocation location,
                                                 const DebugStackFrame& frame0)
{
	const uint32_t skip = (location == ReturnLocation::AboveSavedBp) ? ctx.width
	                                                                 : 0;
	const uint32_t slots = (location == ReturnLocation::FarStackTop) ? 2 : 1;
	const uint64_t last_byte = static_cast<uint64_t>(ctx.live_sp) + skip +
	                           slots * ctx.width - 1;
	if (last_byte > ctx.stack_mask) {
		return std::nullopt;
	}
	const auto return_ip = ReadStackSlot(ctx.live_sp + skip, ctx.width);
	if (!return_ip) {
		return std::nullopt;
	}

	DebugStackFrame frame;
	// BP has not been touched yet (or is restored already): it is the
	// caller's, and the walk carries on from it.
	frame.bp      = frame0.bp;
	frame.segment = frame0.segment;
	frame.offset  = *return_ip;
	if (location == ReturnLocation::FarStackTop) {
		const auto return_cs = ReadStackSlot(ctx.live_sp + ctx.width,
		                                     ctx.width);
		if (!return_cs) {
			return std::nullopt;
		}
		// Far call sites are not confirmed (see ConfirmNearCallSite)
		frame.segment         = static_cast<uint16_t>(*return_cs);
		frame.high_confidence = false;
		return frame;
	}
	frame.high_confidence =
	        ConfirmNearCallSite(frame.segment, frame.offset, ctx.bit32).has_value();
	return frame;
}

} // namespace

DebugBacktrace DEBUG_Backtrace(uint32_t max_frames)
{
	DebugBacktrace result;
	if (max_frames == 0) {
		return result;
	}

	WalkContext ctx;
	ctx.bit32 = cpu.code.big;
	// Width is governed by CS's operand-size attribute (what actually
	// determines how many bytes `push bp`/a near call's return address
	// transfer), not SS's address-size attribute (cpu.stack.big, used
	// below only for the separate "leaves SS" bound). The two normally
	// move together but aren't the same thing and can diverge - e.g. the
	// "big real mode stack" trick (load SS from a 32-bit descriptor in
	// protected mode, then drop CR0.PE without reloading SS) leaves
	// cpu.pmode false with cpu.stack.big true but cpu.code.big false.
	ctx.width = cpu.code.big ? 4 : 2;
	// cpu.stack.mask is the same 0xffff/0xffffffff bound the CPU core
	// itself uses to wrap SP-relative addressing (cpu.cpp's push/pop) -
	// reused here as the "leaves SS" bound: BP is addressed exactly like
	// SP for this purpose.
	ctx.stack_mask = cpu.stack.mask;
	ctx.live_sp    = reg_esp & cpu.stack.mask;

	const uint32_t width = ctx.width;

	DebugStackFrame frame0;
	frame0.bp              = reg_ebp & cpu.stack.mask;
	frame0.segment         = SegValue(cs);
	frame0.offset          = reg_eip;
	frame0.high_confidence = true;
	result.frames.push_back(frame0);

	uint32_t bp            = frame0.bp;
	uint16_t frame_segment = frame0.segment;

	// Frame 1 comes off the top of the stack where the instruction at
	// CS:EIP says BP is not this routine's frame. The BP chain then
	// continues with the caller's frame, which BP still describes.
	const auto location = ClassifyReturnLocation(
	        CodeAddress(frame0.segment, frame0.offset));
	const bool is_return_on_stack = location != ReturnLocation::Frame;
	if (is_return_on_stack && result.frames.size() < max_frames) {
		const auto frame1 = FrameFromStackTop(ctx, location, frame0);
		if (!frame1) {
			result.stop_reason = DebugBacktraceStopReason::StackReadFault;
			return result;
		}
		result.frames.push_back(*frame1);
		frame_segment = frame1->segment;
	}

	while (result.frames.size() < max_frames) {
		if (bp == 0) {
			result.stop_reason = DebugBacktraceStopReason::BpZero;
			break;
		}
		if (bp < ctx.live_sp) {
			result.stop_reason = DebugBacktraceStopReason::BpBelowStackPointer;
			break;
		}
		// The highest byte this frame touches is the last byte of the
		// return-IP word/dword, at bp + width + width - 1.
		if (static_cast<uint64_t>(bp) + (2ull * width) - 1 > ctx.stack_mask) {
			result.stop_reason = DebugBacktraceStopReason::BpOutOfRange;
			break;
		}
		if (!IsAddressable(StackAddress(bp), 2ull * width)) {
			result.stop_reason = DebugBacktraceStopReason::BpOutOfRange;
			break;
		}

		const auto saved_bp_slot  = ReadStackSlot(bp, width);
		const auto return_ip_slot = ReadStackSlot(bp + width, width);
		if (!saved_bp_slot || !return_ip_slot) {
			result.stop_reason = DebugBacktraceStopReason::StackReadFault;
			break;
		}
		const uint32_t saved_bp  = *saved_bp_slot;
		const uint32_t return_ip = *return_ip_slot;

		if (saved_bp <= bp) {
			result.stop_reason = DebugBacktraceStopReason::BpNotIncreasing;
			break;
		}

		DebugStackFrame frame;
		frame.bp      = saved_bp;
		frame.segment = frame_segment; // assumed near - see header
		frame.offset  = return_ip;
		const auto site = ConfirmNearCallSite(frame_segment,
		                                      return_ip,
		                                      ctx.bit32);
		frame.high_confidence = site.has_value();

		// The first frame taken from BP stands or falls with BP being
		// the frame of the routine at CS:EIP. A routine without one
		// leaves BP at its caller's, and this frame would then be the
		// caller's caller: confirmed call site and all, one level too
		// far out. Two things give that away. The call went to a
		// routine that starts after the PC, so the PC is not in it. Or
		// the stack below the frame holds a return address into a
		// routine nearer to the PC. Where neither shows, the frame is
		// trusted as before.
		const bool is_first_from_live_bp = result.frames.size() == 1;
		if (is_first_from_live_bp && site) {
			const bool starts_after_pc = site->target_offset &&
			                           *site->target_offset >
			                                     frame0.offset;
			if (starts_after_pc || HasNearerReturn(ctx,
			                                       frame0.segment,
			                                       frame0.offset,
			                                       bp,
			                                       site->target_offset)) {
				frame.high_confidence = false;
			}
		}
		result.frames.push_back(frame);

		bp = saved_bp;
		// frame_segment is left unchanged: the near-call assumption
		// propagates to the next transition regardless of whether
		// this one was confirmed, so a single unconfirmed far call
		// doesn't also poison every frame above it with a segment
		// that's obviously wrong.
	}

	return result;
}
