// SPDX-FileCopyrightText:  2021-2026 The DOSBox Staging Team
// SPDX-FileCopyrightText:  2002-2021 The DOSBox Team
// SPDX-License-Identifier: GPL-2.0-or-later

#include "dosbox.h"

#if C_DEBUGGER

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <fstream>
#include <functional>
#include <iomanip>
#include <list>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "audio/mixer.h"
#include "config/setup.h"
#include "cpu/callback.h"
#include "cpu/cpu.h"
#include "cpu/lazyflags.h"
#include "cpu/paging.h"
#include "debugger.h"
#include "debugger_backtrace.h"
#include "debugger_inc.h"
#include "dos/programs.h"
#include "gui/common.h"
#include "gui/mapper.h"
#include "hardware/input/keyboard.h"
#include "hardware/pic.h"
#include "hardware/port.h"
#include "hardware/timer.h"
#include "lua/lua_bridge_commands.h"
#include "misc/cross.h" //snprintf
#include "misc/std_filesystem.h"
#include "misc/support.h"
#include "misc/video.h"
#include "shell/shell.h"
#include "utils/checks.h"
#include "utils/string_utils.h"
#include "webserver/bridge.h"
#include "webserver/debug_events.h"
#include "webserver/guest_memory.h"
#include "webserver/wait.h"
#include "webserver/webserver.h"

#include <imgui.h>

// forward declarations
static void DrawCode(void);
static void DEBUG_RaiseTimerIrq(void);
static void SaveMemory(uint16_t seg, uint32_t ofs1, uint32_t num);
static void SaveMemoryBin(uint16_t seg, uint32_t ofs1, uint32_t num);
static void LogMCBS(void);
static void LogGDT(void);
static void LogLDT(void);
static void LogIDT(void);
static void LogPages(char* selname);
static void LogCPUInfo(void);
static void OutputVecTable(char* filename);
static void DrawVariables(void);

char* AnalyzeInstruction(char* inst, bool saveSelector);
uint32_t GetHexValue(char* str, char*& hex);

#if 0
class DebugPageHandler final : public PageHandler {
public:
	Bitu readb(PhysPt /*addr*/) {
	}
	Bitu readw(PhysPt /*addr*/) {
	}
	Bitu readd(PhysPt /*addr*/) {
	}
	void writeb(PhysPt /*addr*/,Bitu /*val*/) {
	}
	void writew(PhysPt /*addr*/,Bitu /*val*/) {
	}
	void writed(PhysPt /*addr*/,Bitu /*val*/) {
	}
};
#endif

class DEBUG;

DEBUG* pDebugcom = nullptr;
bool exitLoop    = false;

// Heavy Debugging Vars for logging
#if C_HEAVY_DEBUGGER
static std::ofstream cpuLogFile;
static bool cpuLog       = false;
static int cpuLogCounter = 0;
static int cpuLogType    = 1; // log detail
static bool zeroProtect  = false;
bool logHeavy            = false;
#endif

static struct {
	uint32_t eax = 0;
	uint32_t ebx = 0;
	uint32_t ecx = 0;
	uint32_t edx = 0;
	uint32_t esi = 0;
	uint32_t edi = 0;
	uint32_t ebp = 0;
	uint32_t esp = 0;
	uint32_t eip = 0;
} oldregs = {};

static char curSelectorName[3] = {0, 0, 0};

static Segment oldsegs[6] = {};

static auto oldflags  = cpu_regs.flags;
static auto oldcpucpl = cpu.cpl;

DBGBlock dbg     = {};
Bitu cycle_count = 0;

// Atomic because DEBUG_IsDebugging() (via GET /api/v1/debug/wait) is now
// read from a web thread, not just the emulation thread that writes it -
// a plain bool would be an unsynchronized cross-thread read, the same
// class of bug rendered_frame_count (sdl_gui.cpp) and active_core_kind
// (cpu.cpp) already had to be fixed for.
static std::atomic<bool> debugging{false};

#define MAXCMDLEN 254
struct SCodeViewData {
	int cursorPos          = 0;
	uint16_t firstInstSize = 0;
	uint16_t useCS         = 0;
	uint32_t useEIPlast    = 0;
	uint32_t useEIPmid     = 0;
	uint32_t useEIP        = 0;
	uint16_t cursorSeg     = 0;
	uint32_t cursorOfs     = 0;

	bool ovrMode = false;

	char inputStr[MAXCMDLEN + 1]     = {};
	char suspInputStr[MAXCMDLEN + 1] = {};

	int inputPos = 0;
} codeViewData = {};

static uint16_t dataSeg = 0;
static uint32_t dataOfs = 0;

static bool showExtend    = true;
static bool showPrintable = true;

static void ClearInputLine(void)
{
	codeViewData.inputStr[0] = 0;
	codeViewData.inputPos    = 0;
}

// History stuff
#define MAX_HIST_BUFFER 50
static std::list<std::string> histBuff = {};
static auto histBuffPos                = histBuff.end();

/***********/
/* Helpers */
/***********/

namespace GuestMemory = Webserver::GuestMemory;

static bool ReadDescriptorAt(const uint64_t address, Descriptor& desc)
{
	if (address > UINT32_MAX) {
		return false;
	}
	std::array<uint8_t, sizeof(desc.saved)> raw = {};
	if (!GuestMemory::Read(static_cast<uint32_t>(address), raw)) {
		return false;
	}
	std::memcpy(&desc.saved, raw.data(), raw.size());
	return true;
}

// cpu.gdt.GetDescriptor() for a selector the guest did not load itself: one
// a client named, or one looked at while the guest is stopped. The CPU's
// own lookup reads the table like the guest would, and a table page that is
// not present (the LDT of a task that is paged out) raises a page fault in
// the guest for it. Here that is a selector without a descriptor.
static bool ReadDescriptor(const uint16_t selector, Descriptor& desc)
{
	constexpr uint16_t LocalTableBit = 0x4;
	constexpr uint16_t IndexMask     = 0xFFF8;

	uint64_t table_base  = cpu.gdt.GetBase();
	uint64_t table_limit = cpu.gdt.GetLimit();
	if (selector & LocalTableBit) {
		// The CPU keeps the LDT's base and limit to itself. They
		// come from the descriptor LLDT loaded them from.
		const auto ldt_selector = static_cast<uint16_t>(cpu.gdt.SLDT());
		Descriptor ldt;
		if ((ldt_selector & IndexMask) == 0 ||
		    (ldt_selector & LocalTableBit) ||
		    (ldt_selector & IndexMask) >= table_limit ||
		    !ReadDescriptorAt(table_base + (ldt_selector & IndexMask), ldt) ||
		    ldt.Type() != DESC_LDT) {
			return false;
		}
		table_base  = ldt.GetBase();
		table_limit = ldt.GetLimit();
	}
	const uint16_t index = selector & IndexMask;
	return index < table_limit && ReadDescriptorAt(table_base + index, desc);
}

// The checked accessors report a page that is not present, or not
// accessible at the guest's privilege level, by filling in CR2 and the
// pending exception, as the first half of a fault the guest is about to
// take. For an access the guest never made both are put back.
class FaultStateKeeper {
public:
	FaultStateKeeper() = default;
	~FaultStateKeeper()
	{
		paging.cr2          = cr2;
		cpu.exception.which = which;
		cpu.exception.error = error;
	}

	FaultStateKeeper(const FaultStateKeeper&)            = delete;
	FaultStateKeeper& operator=(const FaultStateKeeper&) = delete;

private:
	const uint32_t cr2 = paging.cr2;
	const Bitu which   = cpu.exception.which;
	const Bitu error   = cpu.exception.error;
};

// The byte that is in guest memory. GuestMemory::Read is the wrong tool
// where the debugger looks at its own patches: it shows the program's
// code, with the 0xCC of an armed breakpoint already swapped back.
static std::optional<uint8_t> ReadRawByte(const PhysPt address)
{
	const FaultStateKeeper keeper;
	uint8_t value = 0;
	if (mem_readb_checked(address, &value)) {
		return std::nullopt;
	}
	return value;
}

uint32_t PhysMakeProt(uint16_t selector, uint32_t offset)
{
	Descriptor desc;
	if (ReadDescriptor(selector, desc)) {
		return desc.GetBase() + offset;
	}
	return 0;
}

uint32_t GetAddress(uint16_t seg, uint32_t offset)
{
	if (seg == SegValue(cs)) {
		return SegPhys(cs) + offset;
	}
	if (cpu.pmode && !(reg_flags & FLAG_VM)) {
		Descriptor desc;
		if (ReadDescriptor(seg, desc)) {
			return desc.GetBase() + offset;
		}
	}
	return (seg << 4) + offset;
}

// Same cases as GetAddress above, in 64 bits so a wrap shows.
std::optional<uint32_t> DEBUG_ResolveAddress(const uint16_t seg, const uint32_t off)
{
	uint64_t base = static_cast<uint64_t>(seg) << 4;
	if (seg == SegValue(cs)) {
		base = SegPhys(cs);
	} else if (cpu.pmode && !(reg_flags & FLAG_VM)) {
		Descriptor desc;
		if (ReadDescriptor(seg, desc)) {
			base = desc.GetBase();
		}
	}
	const uint64_t address = base + off;
	if (address > UINT32_MAX) {
		return std::nullopt;
	}
	// With paging on the address is linear and may be mapped anywhere.
	// Arming and reading never fault, so a page that is not present
	// does no harm.
	const uint64_t mem_total = static_cast<uint64_t>(MEM_TotalPages()) *
	                           MemPageSize;
	if (!paging.enabled && address >= mem_total) {
		return std::nullopt;
	}
	return static_cast<uint32_t>(address);
}

static char empty_sel[] = {' ', ' ', 0};

bool GetDescriptorInfo(char* selname, char* out1, char* out2)
{
	Bitu sel;
	Descriptor desc;

	if (strstr(selname, "cs") || strstr(selname, "CS")) {
		sel = SegValue(cs);
	} else if (strstr(selname, "ds") || strstr(selname, "DS")) {
		sel = SegValue(ds);
	} else if (strstr(selname, "es") || strstr(selname, "ES")) {
		sel = SegValue(es);
	} else if (strstr(selname, "fs") || strstr(selname, "FS")) {
		sel = SegValue(fs);
	} else if (strstr(selname, "gs") || strstr(selname, "GS")) {
		sel = SegValue(gs);
	} else if (strstr(selname, "ss") || strstr(selname, "SS")) {
		sel = SegValue(ss);
	} else {
		sel = GetHexValue(selname, selname);
		if (*selname == 0) {
			selname = empty_sel;
		}
	}
	// Drawn with the registers on every frame of a stop
	if (sel <= UINT16_MAX && ReadDescriptor(static_cast<uint16_t>(sel), desc)) {
		switch (desc.Type()) {
		case DESC_TASK_GATE:
			sprintf(out1,
			        "%s: s:%08X type:%02X p",
			        selname,
			        desc.GetSelector(),
			        desc.saved.gate.type);
			sprintf(out2,
			        "    TaskGate   dpl : %01X %1X",
			        desc.saved.gate.dpl,
			        desc.saved.gate.p);
			return true;
		case DESC_LDT:
		case DESC_286_TSS_A:
		case DESC_286_TSS_B:
		case DESC_386_TSS_A:
		case DESC_386_TSS_B:
			sprintf(out1,
			        "%s: b:%08X type:%02X pag",
			        selname,
			        desc.GetBase(),
			        desc.saved.seg.type);
			sprintf(out2,
			        "    l:%08X dpl : %01X %1X%1X%1X",
			        desc.GetLimit(),
			        desc.saved.seg.dpl,
			        desc.saved.seg.p,
			        desc.saved.seg.avl,
			        desc.saved.seg.g);
			return true;
		case DESC_286_CALL_GATE:
		case DESC_386_CALL_GATE:
			sprintf(out1,
			        "%s: s:%08X type:%02X p params: %02X",
			        selname,
			        desc.GetSelector(),
			        desc.saved.gate.type,
			        desc.saved.gate.paramcount);
			sprintf(out2,
			        "    o:%08X dpl : %01X %1X",
			        desc.GetOffset(),
			        desc.saved.gate.dpl,
			        desc.saved.gate.p);
			return true;
		case DESC_286_INT_GATE:
		case DESC_286_TRAP_GATE:
		case DESC_386_INT_GATE:
		case DESC_386_TRAP_GATE:
			sprintf(out1,
			        "%s: s:%08X type:%02X p",
			        selname,
			        desc.GetSelector(),
			        desc.saved.gate.type);
			sprintf(out2,
			        "    o:%08X dpl : %01X %1X",
			        desc.GetOffset(),
			        desc.saved.gate.dpl,
			        desc.saved.gate.p);
			return true;
		}
		sprintf(out1,
		        "%s: b:%08X type:%02X parbg",
		        selname,
		        desc.GetBase(),
		        desc.saved.seg.type);
		sprintf(out2,
		        "    l:%08X dpl : %01X %1X%1X%1X%1X%1X",
		        desc.GetLimit(),
		        desc.saved.seg.dpl,
		        desc.saved.seg.p,
		        desc.saved.seg.avl,
		        desc.saved.seg.r,
		        desc.saved.seg.big,
		        desc.saved.seg.g);
		return true;
	} else {
		strcpy(out1, "                                     ");
		strcpy(out2, "                                     ");
	}
	return false;
}

/********************/
/* DebugVar   stuff */
/********************/

class CDebugVar {
public:
	CDebugVar(const char* vname, PhysPt address) : adr(address)
	{
		safe_strcpy(name, vname);
	}
	// Segment:offset is known here (the caller resolved it, rather than
	// handing over an already-flat address) - kept alongside adr purely
	// as metadata for callers that want to report it back (the REST
	// watch API), not consulted by anything that reads the variable's
	// value.
	CDebugVar(const char* vname, uint16_t segment, uint32_t offset)
	        : adr(GetAddress(segment, offset)),
	          seg(segment),
	          off(offset),
	          has_seg_off(true)
	{
		safe_strcpy(name, vname);
	}

	char* GetName(void)
	{
		return name;
	}
	PhysPt GetAdr(void)
	{
		return adr;
	}
	uint16_t GetSegment(void)
	{
		return seg;
	}
	uint32_t GetOffset(void)
	{
		return off;
	}
	// False for a variable inserted through the address-only constructor
	// (CDebugVar::LoadVars - the persisted format only ever stored the
	// flat address, never segment:offset).
	bool HasSegmentOffset(void)
	{
		return has_seg_off;
	}
	void SetValue(bool has, uint16_t val)
	{
		hasvalue = has;
		value    = val;
	}
	uint16_t GetValue(void)
	{
		return value;
	}
	bool HasValue(void)
	{
		return hasvalue;
	}

private:
	const PhysPt adr = 0;
	uint16_t seg     = 0;
	uint32_t off     = 0;
	bool has_seg_off = false;
	char name[16]    = {};
	bool hasvalue    = false;
	uint16_t value   = 0;

public:
	static void InsertVariable(char* name, PhysPt adr);
	static void InsertVariable(char* name, uint16_t segment, uint32_t offset);
	static CDebugVar* FindVar(PhysPt adr);
	static void DeleteAll();
	static bool SaveVars(char* name);
	static bool LoadVars(char* name);
};

static std::vector<CDebugVar*> varList = {};

/********************/
/* Breakpoint stuff */
/********************/

bool skipFirstInstruction = false;

enum EBreakpoint {
	BKPNT_UNKNOWN,
	BKPNT_PHYSICAL,
	BKPNT_INTERRUPT,
	BKPNT_MEMORY,
	BKPNT_MEMORY_READ,
	BKPNT_MEMORY_PROT,
	BKPNT_MEMORY_LINEAR
};

#define BPINT_ALL 0x100

// Assigns each CBreakpoint's stable id. No mutex needed: every
// CBreakpoint construction happens inside a Command::Execute() or the
// interactive debugger's own key handlers, both already serialized on
// the emulation thread.
static uint64_t next_breakpoint_id = 0;

class CBreakpoint {
public:
	CBreakpoint(void);
	void SetAddress(uint16_t seg, uint32_t off)
	{
		location = GetAddress(seg, off);
		type     = BKPNT_PHYSICAL;
		segment  = seg;
		offset   = off;
	}
	void SetAddress(PhysPt adr)
	{
		location = adr;
		type     = BKPNT_PHYSICAL;
	}
	void SetInt(uint8_t _intNr, uint16_t ah, uint16_t al)
	{
		intNr = _intNr, ahValue = ah;
		alValue = al;
		type    = BKPNT_INTERRUPT;
	}
	void SetOnce(bool _once)
	{
		once = _once;
	}
	// Planted by run-to, step-over and step-out. Deleted at the next
	// stop whatever its reason, so a target that was never reached does
	// not stay behind armed.
	void SetTransient(bool is_transient) noexcept
	{
		transient = is_transient;
	}
	bool IsTransient() const noexcept
	{
		return transient;
	}
	// The debugger's own, behind the interrupt detour of DEBUG_Loop.
	// Never listed, counted or reported as the reason for a stop.
	bool IsInternal() const noexcept
	{
		return internal;
	}
	void SetType(EBreakpoint _type)
	{
		type = _type;
	}
	void SetValue(uint8_t value)
	{
		ahValue = value;
	}
	void SetOther(uint8_t other)
	{
		alValue = other;
	}

	bool IsActive(void)
	{
		return active;
	}
	void Activate(bool _active);
	DebugUnarmedReason GetUnarmedReason() const;

	EBreakpoint GetType() const noexcept
	{
		return type;
	}
	bool GetOnce() const noexcept
	{
		return once;
	}
	PhysPt GetLocation() const noexcept
	{
		return location;
	}
	uint16_t GetSegment() const noexcept
	{
		return segment;
	}
	uint32_t GetOffset() const noexcept
	{
		return offset;
	}
	uint8_t GetIntNr() const noexcept
	{
		return intNr;
	}
	uint16_t GetValue() const noexcept
	{
		return ahValue;
	}
	uint16_t GetOther() const noexcept
	{
		return alValue;
	}
	uint64_t GetId() const noexcept
	{
		return id;
	}
	void SetIgnoreCount(int32_t count) noexcept
	{
		ignore_count = count;
	}
	void SetCondition(const DebugBreakpointCondition& cond) noexcept
	{
		condition = cond;
	}
	uint32_t GetHitCount() const noexcept
	{
		return hit_count;
	}
	int32_t GetIgnoreCount() const noexcept
	{
		return ignore_count;
	}
	const DebugBreakpointCondition& GetCondition() const noexcept
	{
		return condition;
	}
	void IncrementHitCount() noexcept
	{
		++hit_count;
	}
	// Decrements and returns true only when there was something left to
	// ignore; a caller that gets false should treat this hit as a real
	// stop rather than skip it again.
	bool ConsumeIgnore() noexcept
	{
		if (ignore_count > 0) {
			--ignore_count;
			return true;
		}
		return false;
	}
	// Reads condition.reg/segment:offset:width against live CPU state and
	// compares against condition.value with condition.op. A memory
	// operand that can't be read (e.g. an unmapped page) evaluates to
	// true - fail toward stopping, not toward a condition that can never
	// be observed and so never actually stops the emulator.
	bool EvaluateCondition() const;
#if C_HEAVY_DEBUGGER
	void FlagMemoryAsRead()
	{
		memory_was_read = true;
	}

	void FlagMemoryAsUnread()
	{
		memory_was_read = false;
	}

	bool WasMemoryRead() const
	{
		return memory_was_read;
	}
#endif

	// statics
	static CBreakpoint* AddBreakpoint(
	        uint16_t seg, uint32_t off, bool once, int32_t ignore_count = 0,
	        const DebugBreakpointCondition& condition = {});
	static CBreakpoint* AddIntBreakpoint(
	        uint8_t intNum, uint16_t ah, uint16_t al, bool once,
	        int32_t ignore_count                      = 0,
	        const DebugBreakpointCondition& condition = {});
	static CBreakpoint* AddMemBreakpoint(
	        uint16_t seg, uint32_t off, bool once = false,
	        int32_t ignore_count                      = 0,
	        const DebugBreakpointCondition& condition = {});
	static CBreakpoint* AddInternalBreakpoint(uint16_t seg, uint32_t off,
	                                          PhysPt adr);
	static void DeactivateBreakpoints();
	static void ActivateBreakpoints();
	static void ActivateBreakpointsExceptAt(PhysPt adr);
	static void RetryRestores();
	enum class Rearm { MissingPagesOnly, AlsoOverwritten };
	static void RefreshArming(Rearm which);
	static bool CheckBreakpoint(PhysPt adr);
	static bool CheckBreakpoint(Bitu seg, Bitu off);
	static bool CheckIntBreakpoint(PhysPt adr, uint8_t intNr,
	                               uint16_t ahValue, uint16_t alValue);
	static CBreakpoint* FindPhysBreakpoint(uint16_t seg, uint32_t off, bool once);
	static CBreakpoint* FindOtherActiveBreakpoint(PhysPt adr, CBreakpoint* skip);
	static bool IsBreakpoint(uint16_t seg, uint32_t off);
	static bool DeleteBreakpoint(uint16_t seg, uint32_t off);
	static bool DeleteByIndex(uint32_t index);
	static bool DeleteById(uint64_t id);
	static CBreakpoint* FindById(uint64_t id);
	static void DeleteAll(void);
	static void DeleteIf(bool (*is_doomed)(const CBreakpoint&));
	static int CountVisible();
#if C_HEAVY_DEBUGGER
	static void ActivateReadWatches();
#endif
	static void ShowList(void);

private:
	EBreakpoint type = {};
	// Physical
	PhysPt location  = 0;
	uint16_t segment = 0;
	uint32_t offset  = 0;
	// Int
	uint8_t intNr    = 0;
	uint16_t ahValue = 0;
	uint16_t alValue = 0;
	// Shared
	bool active    = 0;
	bool once      = 0;
	bool transient = false;
	bool internal  = false;
	// Armed as far as the debugger is concerned. An execute breakpoint
	// can be wanted and still not active, see DebugUnarmedReason.
	bool is_wanted                    = false;
	DebugUnarmedReason unarmed_reason = DebugUnarmedReason::Disarmed;
	// Monotonic, assigned once at construction (see next_breakpoint_id) -
	// unlike list position (DEBUG_ListBreakpoints' index), this never
	// changes as other breakpoints are added or removed.
	uint64_t id = 0;
	uint32_t hit_count                 = 0;
	int32_t ignore_count               = 0;
	DebugBreakpointCondition condition = {};
#if C_HEAVY_DEBUGGER
	bool memory_was_read = false;

	friend bool DEBUG_HeavyIsBreakpoint(void);
#endif
};

CBreakpoint::CBreakpoint(void)
        : type(BKPNT_UNKNOWN),
          location(0),
          segment(0),
          offset(0),
          intNr(0),
          ahValue(0),
          alValue(0),
          active(false),
          once(false),
          id(++next_breakpoint_id),
          hit_count(0),
          ignore_count(0),
          condition{}
{}

// Statics
static std::list<CBreakpoint*> BPoints = {};

#if !C_HEAVY_DEBUGGER

// An execute breakpoint is a 0xCC over the first byte of its instruction.
// This is every code byte replaced that way and not put back yet, by
// linear address. It outlives the breakpoint when the page is not present
// at the moment the breakpoint is disarmed or deleted: the byte cannot be
// written then, and without this record the 0xCC would stay in the
// program for good. Such a restore stays pending and is retried whenever
// breakpoints are armed or disarmed, which includes every stop.
struct CodePatch {
	uint8_t original = 0;
	// Order of patching, to tell the oldest pending restores
	uint64_t sequence = 0;
};
static std::unordered_map<PhysPt, CodePatch> code_patches = {};
static uint64_t next_patch_sequence                       = 0;
static bool has_pending_restores                          = false;

constexpr uint8_t Int3Opcode = 0xCC;

enum class RawWrite {
	Done,
	// The page is not present, or takes no write at the privilege level
	// the guest is at
	NoAccess,
	// ROM, or nothing behind the address: a byte written does not stay
	NotKept,
};

// For an address that was just read: the read has linked its page, so the
// read handler is the handler of its memory.
static bool IsRomPage(const PhysPt address)
{
	return (get_tlb_readhandler(address)->flags & PFLAG_HASROM) != 0;
}

// Through the page handlers like a guest write, which is what makes a
// dynamic core drop its translation of patched code.
//
// The byte itself does not go through the checked accessor. A dynamic
// core's handler refuses a checked write into the translated block that
// CS:EIP is in, and wants the block left first: that is for an instruction
// that modifies the code it runs in. The debugger writes between
// instructions, also into the block the guest is stopped in, and the plain
// accessor drops the translation and stores the byte.
//
// Never the plain accessor alone: this runs from Bridge commands and from
// the debugger loop, where a guest page fault would start a nested machine
// loop instead of failing.
static RawWrite WriteRawByte(const PhysPt address, const uint8_t value)
{
	const auto current = ReadRawByte(address);
	if (!current) {
		return RawWrite::NoAccess;
	}
	if (*current == value) {
		return RawWrite::Done;
	}
	// Known without the write, which ROM would log
	if (IsRomPage(address)) {
		return RawWrite::NotKept;
	}
	{
		// Putting back the byte that is there tells whether the
		// page takes a write, without the fault the plain accessor
		// would raise.
		const FaultStateKeeper keeper;
		if (mem_writeb_checked(address, *current)) {
			return RawWrite::NoAccess;
		}
	}
	mem_writeb(address, value);
	return ReadRawByte(address) == value ? RawWrite::Done : RawWrite::NotKept;
}

static DebugUnarmedReason ToUnarmedReason(const RawWrite result)
{
	switch (result) {
	case RawWrite::NoAccess: return DebugUnarmedReason::PageNotPresent;
	case RawWrite::NotKept: return DebugUnarmedReason::ReadOnlyMemory;
	case RawWrite::Done: break;
	}
	return DebugUnarmedReason::None;
}

// Puts the 0xCC in place. Anything but None says why there is none now.
static DebugUnarmedReason PatchCode(const PhysPt location)
{
	const auto current = ReadRawByte(location);
	if (!current) {
		return DebugUnarmedReason::PageNotPresent;
	}
	// Ours from an earlier arming, or an INT3 of the program's own.
	// Either way it traps as it is.
	if (*current == Int3Opcode) {
		return DebugUnarmedReason::None;
	}
	// A record that is here already is out of date: the guest has put
	// other code in this place since (the page was loaded again, or the
	// program modifies itself).
	const auto result = WriteRawByte(location, Int3Opcode);
	if (result == RawWrite::Done) {
		code_patches[location] = {*current, ++next_patch_sequence};
	}
	return ToUnarmedReason(result);
}

// True when PatchCode could not put a 0xCC here, now or later
static bool IsUnpatchableCode(const PhysPt location)
{
	const auto current = ReadRawByte(location);
	return current && *current != Int3Opcode && IsRomPage(location);
}

static void RestoreCode(const PhysPt location)
{
	const auto patch = code_patches.find(location);
	if (patch == code_patches.end()) {
		return;
	}
	const auto current = ReadRawByte(location);
	if (!current) {
		has_pending_restores = true;
		return;
	}
	// Only over the 0xCC itself. Anything else is code the guest wrote
	// there in the meantime, and the saved byte is history.
	if (*current == Int3Opcode &&
	    WriteRawByte(location, patch->second.original) != RawWrite::Done) {
		has_pending_restores = true;
		return;
	}
	code_patches.erase(patch);
}

// Second chance for the restores that failed, see code_patches.
static void RetryPendingRestores()
{
	if (!has_pending_restores) {
		return;
	}
	std::unordered_map<PhysPt, bool> is_armed_at = {};
	for (auto* bp : BPoints) {
		if (bp->GetType() == BKPNT_PHYSICAL) {
			is_armed_at[bp->GetLocation()] |= bp->IsActive();
		}
	}

	// Patches no armed breakpoint needs. Of those, the ones without
	// any breakpoint are orphans: nothing but this list knows of them.
	std::vector<PhysPt> unneeded = {};
	for (const auto& [location, patch] : code_patches) {
		const auto it = is_armed_at.find(location);
		if (it == is_armed_at.end() || !it->second) {
			unneeded.push_back(location);
		}
	}
	has_pending_restores = false;
	for (const auto location : unneeded) {
		RestoreCode(location);
	}

	std::vector<std::pair<uint64_t, PhysPt>> orphans = {};
	for (const auto& [location, patch] : code_patches) {
		if (!is_armed_at.contains(location)) {
			orphans.emplace_back(patch.sequence, location);
		}
	}
	// Orphans come from deleting breakpoints whose pages went away. A
	// client can keep doing that, so their number is bounded and the
	// oldest go first.
	constexpr size_t MaxOrphans = DEBUG_MaxOrphanedRestores;
	if (orphans.size() <= MaxOrphans) {
		return;
	}
	std::sort(orphans.begin(), orphans.end());
	orphans.resize(orphans.size() - MaxOrphans);
	for (const auto& [sequence, location] : orphans) {
		LOG_WARNING(
		        "DEBUG: Giving up on restoring the code byte at %08X, "
		        "its page stayed unmapped. A 0xCC is left there.",
		        location);
		code_patches.erase(location);
	}
}

// No look at guest memory from here: GuestMemory::Read calls this for what
// it has just read.
std::unordered_map<PhysPt, uint8_t> DEBUG_GetOriginalBytesInRange(const PhysPt start,
                                                                  const PhysPt end)
{
	std::unordered_map<PhysPt, uint8_t> result;
	for (const auto& [location, patch] : code_patches) {
		if (location >= start && location < end) {
			result[location] = patch.original;
		}
	}
	return result;
}

// Reads the byte under each patch raw, never through GuestMemory, which
// calls this from its write.
std::vector<PhysPt> DEBUG_StoreUnderBreakpoints(const PhysPt start,
                                                const std::span<const uint8_t> data)
{
	std::vector<PhysPt> kept = {};
	if (code_patches.empty()) {
		return kept;
	}
	for (auto& [location, patch] : code_patches) {
		if (location < start || location - start >= data.size()) {
			continue;
		}
		// Without the 0xCC the record is history, see RestoreCode,
		// and the write is an ordinary one.
		if (ReadRawByte(location) != Int3Opcode) {
			continue;
		}
		patch.original = data[location - start];
		kept.push_back(location);
	}
	std::sort(kept.begin(), kept.end());
	return kept;
}
#endif // !C_HEAVY_DEBUGGER

void CBreakpoint::Activate(bool _active)
{
	is_wanted      = _active;
	unarmed_reason = _active ? DebugUnarmedReason::None
	                         : DebugUnarmedReason::Disarmed;
#if !C_HEAVY_DEBUGGER
	if (GetType() == BKPNT_PHYSICAL) {
		if (_active) {
			unarmed_reason = PatchCode(location);
			active = unarmed_reason == DebugUnarmedReason::None;
			return;
		}
		active = false;
		// The last armed breakpoint at this location takes the 0xCC
		// with it
		if (!FindOtherActiveBreakpoint(location, this)) {
			RestoreCode(location);
		}
		return;
	}
#endif
	active = _active;
#if C_HEAVY_DEBUGGER
	// A read noted before the disarm is not reported after the next arm
	if (!_active) {
		memory_was_read = false;
	}
#endif
}

// For a disarmed execute breakpoint this looks ahead: one that cannot be
// armed at all says so while the guest is stopped, not only once it runs.
DebugUnarmedReason CBreakpoint::GetUnarmedReason() const
{
#if !C_HEAVY_DEBUGGER
	if (type == BKPNT_PHYSICAL && unarmed_reason == DebugUnarmedReason::Disarmed &&
	    IsUnpatchableCode(location)) {
		return DebugUnarmedReason::ReadOnlyMemory;
	}
#endif
	return unarmed_reason;
}

#if C_HEAVY_DEBUGGER
template <typename T>
void DEBUG_UpdateMemoryReadBreakpoints(const PhysPt addr)
{
	static_assert(std::is_unsigned_v<T>);
	static_assert(std::is_integral_v<T>);

	for (CBreakpoint* bp : BPoints) {
		// Only guest reads while armed count. Everything is disarmed
		// around debug/call, whose reads belong to the caller's
		// experiment and not to the program being debugged.
		if (bp->GetType() == BKPNT_MEMORY_READ && bp->IsActive()) {
			const PhysPt location_begin = bp->GetLocation();
			const PhysPt location_end = location_begin + sizeof(T);
			if ((addr >= location_begin) && (addr < location_end)) {
				DEBUG_ShowMsg("bpmr hit: %04X:%04X, cs:ip = %04X:%04X",
				              bp->GetSegment(),
				              bp->GetOffset(),
				              SegValue(cs),
				              reg_eip);
				bp->FlagMemoryAsRead();
			}
		}
	}
}
// Explicit instantiations
template void DEBUG_UpdateMemoryReadBreakpoints<uint8_t>(const PhysPt addr);
template void DEBUG_UpdateMemoryReadBreakpoints<uint16_t>(const PhysPt addr);
template void DEBUG_UpdateMemoryReadBreakpoints<uint32_t>(const PhysPt addr);
template void DEBUG_UpdateMemoryReadBreakpoints<uint64_t>(const PhysPt addr);
#endif

CBreakpoint* CBreakpoint::AddBreakpoint(uint16_t seg, uint32_t off, bool once,
                                        int32_t ignore_count,
                                        const DebugBreakpointCondition& condition)
{
	auto bp = new CBreakpoint();
	bp->SetAddress(seg, off);
	bp->SetOnce(once);
	bp->SetIgnoreCount(ignore_count);
	bp->SetCondition(condition);
	BPoints.push_front(bp);
	return bp;
}

CBreakpoint* CBreakpoint::AddIntBreakpoint(uint8_t intNum, uint16_t ah, uint16_t al,
                                           bool once, int32_t ignore_count,
                                           const DebugBreakpointCondition& condition)
{
	auto bp = new CBreakpoint();
	bp->SetInt(intNum, ah, al);
	bp->SetOnce(once);
	bp->SetIgnoreCount(ignore_count);
	bp->SetCondition(condition);
	BPoints.push_front(bp);
	return bp;
}

CBreakpoint* CBreakpoint::AddMemBreakpoint(uint16_t seg, uint32_t off,
                                           bool once, int32_t ignore_count,
                                           const DebugBreakpointCondition& condition)
{
	auto bp = new CBreakpoint();
	bp->SetAddress(seg, off);
	bp->SetOnce(once);
	bp->SetIgnoreCount(ignore_count);
	bp->SetCondition(condition);
	bp->SetType(BKPNT_MEMORY);
	// Seed the watched byte with whatever is there now. CheckBreakpoint
	// fires on "the byte differs from the last value seen", so a watchpoint
	// left at the constructor's 0 reports a spurious hit the first time it
	// is checked on any address whose byte is already non-zero. An address
	// that cannot be read stays at 0 and is handled by CheckBreakpoint's
	// own read check rather than guessed at here.
	if (const auto current_value = ReadRawByte(GetAddress(seg, off))) {
		bp->SetValue(*current_value);
	}
	BPoints.push_front(bp);
	return bp;
}

// Takes the linear address as well: by the time this is planted CS:EIP is
// in the interrupt handler, and in V86 mode that is protected-mode code,
// where GetAddress would read the old real-mode segment as a selector.
// Goes to the front so it matches before a client's breakpoint at the same
// address, which then neither counts a hit nor spends its ignore count.
CBreakpoint* CBreakpoint::AddInternalBreakpoint(const uint16_t seg,
                                                const uint32_t off, const PhysPt adr)
{
	auto bp = new CBreakpoint();
	bp->SetAddress(adr);
	bp->segment  = seg;
	bp->offset   = off;
	bp->once     = true;
	bp->internal = true;
	BPoints.push_front(bp);
	return bp;
}

#if C_HEAVY_DEBUGGER
void CBreakpoint::ActivateReadWatches()
{
	for (auto& bp : BPoints) {
		if (bp->GetType() == BKPNT_MEMORY_READ) {
			bp->Activate(true);
		}
	}
}
#endif

int CBreakpoint::CountVisible()
{
	int count = 0;
	for (const auto& bp : BPoints) {
		if (!bp->IsInternal()) {
			++count;
		}
	}
	return count;
}

void CBreakpoint::ActivateBreakpoints()
{
	// activate all breakpoints
	std::list<CBreakpoint*>::iterator i;
	for (auto& bp : BPoints) {
		bp->Activate(true);
	}
	RetryRestores();
}

void CBreakpoint::DeactivateBreakpoints()
{
	// deactivate all breakpoints
	for (auto& bp : BPoints) {
		bp->Activate(false);
	}
	RetryRestores();
}

// After the breakpoints have been dealt with: a patch one of them has just
// taken over again is no longer one to undo.
void CBreakpoint::RetryRestores()
{
#if !C_HEAVY_DEBUGGER
	RetryPendingRestores();
#endif
}

// A 0xCC does not stay put by itself while the guest runs: loading a
// program over the address, unpacking code or a host write replaces it,
// and a page that was not present when the breakpoint was armed has no
// 0xCC yet.
//
// Between time slices only the second kind is armed. A byte the guest has
// written over is left alone there and reported as such: the memory may
// hold data now (a file buffer, say), and patching it again every slice
// would corrupt whatever passes through. Those are armed again where code
// is known to be in place: when DOS has loaded a program, and at a resume.
//
// Not for memory that does not keep the byte: the answer stays the same,
// and every try costs a write to ROM.
void CBreakpoint::RefreshArming(const Rearm which)
{
#if !C_HEAVY_DEBUGGER
	for (auto* bp : BPoints) {
		if (bp->type != BKPNT_PHYSICAL || !bp->is_wanted) {
			continue;
		}
		if (bp->active && ReadRawByte(bp->location) != Int3Opcode) {
			bp->active         = false;
			bp->unarmed_reason = DebugUnarmedReason::Overwritten;
		}
		const bool is_due = bp->unarmed_reason ==
		                            DebugUnarmedReason::PageNotPresent ||
		                    (which == Rearm::AlsoOverwritten &&
		                     bp->unarmed_reason ==
		                             DebugUnarmedReason::Overwritten);
		if (is_due) {
			bp->Activate(true);
		}
	}
#else
	(void)which;
#endif
}

void CBreakpoint::ActivateBreakpointsExceptAt(PhysPt adr)
{
	// activate all breakpoints, except those at adr
	std::list<CBreakpoint*>::iterator i;
	for (auto& bp : BPoints) {
		// Do not activate breakpoints at adr
		if (bp->GetType() == BKPNT_PHYSICAL && bp->GetLocation() == adr) {
			continue;
		}
		bp->Activate(true);
	}
	RetryRestores();
}

// A breakpoint's index is its position in DEBUG_ListBreakpoints() at the
// moment this runs - not a stable identifier (see the caveat on
// DebugBreakpointInfo::index in debugger.h; a real stable id is 2.4's
// job). Snapshotting into a plain DebugBreakpointInfo here, rather than
// keeping the CBreakpoint* around, matters because CheckBreakpoint's
// once-only handling deletes the matched breakpoint before returning -
// reading bp's fields after that would be a use-after-free.
static DebugBreakpointInfo ToDebugBreakpointInfo(CBreakpoint* bp, uint32_t index)
{
	DebugBreakpointInfo info;
	info.id           = bp->GetId();
	info.index        = index;
	info.once         = bp->GetOnce();
	info.active       = bp->IsActive();
	info.unarmed_reason = bp->IsActive() ? DebugUnarmedReason::None
	                                     : bp->GetUnarmedReason();
	info.hit_count    = bp->GetHitCount();
	info.ignore_count = bp->GetIgnoreCount();
	info.condition    = bp->GetCondition();
	switch (bp->GetType()) {
	case BKPNT_INTERRUPT:
		info.type    = DebugBreakpointType::Interrupt;
		info.int_num = bp->GetIntNr();
		info.ah      = bp->GetValue();
		info.al      = bp->GetOther();
		break;
	case BKPNT_MEMORY:
	case BKPNT_MEMORY_READ:
	case BKPNT_MEMORY_PROT:
	case BKPNT_MEMORY_LINEAR:
		info.type    = DebugBreakpointType::Memory;
		info.segment = bp->GetSegment();
		info.offset  = bp->GetOffset();
		info.address        = bp->GetLocation();
		info.memory_trigger = (bp->GetType() == BKPNT_MEMORY_READ)
		                            ? DebugMemoryTrigger::Read
		                            : DebugMemoryTrigger::Write;
		break;
	case BKPNT_PHYSICAL:
	default:
		info.type    = DebugBreakpointType::Execute;
		info.segment = bp->GetSegment();
		info.offset  = bp->GetOffset();
		info.address = bp->GetLocation();
		break;
	}
	return info;
}

static Webserver::DebugStopBreakpoint ToDebugStopBreakpoint(const DebugBreakpointInfo& info)
{
	Webserver::DebugStopBreakpoint out;
	switch (info.type) {
	case DebugBreakpointType::Interrupt: out.type = "interrupt"; break;
	case DebugBreakpointType::Memory: out.type = "memory"; break;
	case DebugBreakpointType::Execute:
	default: out.type = "execute"; break;
	}
	out.segment = info.segment;
	out.offset  = info.offset;
	out.int_num = info.int_num;
	out.ah      = info.ah;
	out.al      = info.al;
	out.id        = info.id;
	out.index     = info.index;
	out.once      = info.once;
	out.hit_count = info.hit_count;
	return out;
}

// Set by CheckBreakpoint/CheckIntBreakpoint's match sites. A plain
// file-static is safe here: every reader and writer runs synchronously on
// the emulation thread.
//
// A match leaves the matched instruction unexecuted and is consumed by
// whoever ran the core: DEBUG_EnableDebugger for a hit in the running
// guest (the core returns debugCallback and the loop dispatches it), or
// StepGuest for a hit in the middle of a step burst. Both either report it
// as the stop's breakpoint or, when a condition or ignore count says to
// skip, run the instruction and carry on. A manual pause (PauseGuest)
// drops whatever is left here, so a match nobody consumed cannot be
// reported as the reason for an unrelated stop.
static std::optional<Webserver::DebugStopBreakpoint> pending_breakpoint_hit;

// Set instead when the match was the debugger's own breakpoint at the
// address a serviced interrupt returns to (see IrqDetour).
static bool irq_return_reached = false;

// Checks if breakpoint is valid and should stop execution
bool CBreakpoint::CheckBreakpoint(Bitu seg, Bitu off)
{
	// Quick exit if there are no breakpoints
	if (BPoints.empty()) {
		return false;
	}

	// Search matching breakpoint
	// idx advances with the iterator rather than at the end of the body:
	// the memory branch below skips breakpoints it cannot evaluate, and a
	// body-tail increment would silently desync idx from the list position
	// every reported breakpoint index is built from.
	// Internal breakpoints have no index: they are not in the list a
	// client sees.
	uint32_t idx = 0;
	for (auto i = BPoints.begin(); i != BPoints.end();
	     idx += (*i)->IsInternal() ? 0 : 1, ++i) {
		auto bp = (*i);

		if ((bp->GetType() == BKPNT_PHYSICAL) && bp->IsActive() &&
		    (bp->GetLocation() == GetAddress(seg, off))) {
			// Found - snapshot before any of the once-only handling
			// below can delete bp.
			bp->IncrementHitCount();
			irq_return_reached = bp->IsInternal();
			if (!bp->IsInternal() && WEBSERVER_IsEnabled()) {
				pending_breakpoint_hit = ToDebugStopBreakpoint(
				        ToDebugBreakpointInfo(bp, idx));
			}
			if (bp->GetOnce()) {
				// delete it, if it should only be used once
				BPoints.erase(i);
				bp->Activate(false);
				delete bp;
			} else {
				// Also look for once-only breakpoints at this
				// address
				bp = FindPhysBreakpoint(seg, off, true);
				if (bp) {
					BPoints.remove(bp);
					bp->Activate(false);
					delete bp;
				}
			}
			return true;
		}
#if C_HEAVY_DEBUGGER
		// Memory breakpoint support
		else if (bp->IsActive()) {
			if ((bp->GetType() == BKPNT_MEMORY) ||
			    (bp->GetType() == BKPNT_MEMORY_PROT) ||
			    (bp->GetType() == BKPNT_MEMORY_LINEAR)) {
				// Watch Protected Mode Memoryonly in pmode
				if (bp->GetType() == BKPNT_MEMORY_PROT) {
					// Check if pmode is active
					if (!cpu.pmode) {
						continue;
					}
					// Check if descriptor is valid
					Descriptor desc;
					if (!cpu.gdt.GetDescriptor(bp->GetSegment(),
					                           desc)) {
						continue;
					}
					if (desc.GetLimit() == 0) {
						continue;
					}
				}

				Bitu address;
				if (bp->GetType() == BKPNT_MEMORY_LINEAR) {
					address = bp->GetOffset();
				} else {
					address = GetAddress(bp->GetSegment(),
					                     bp->GetOffset());
				}
				// Ahead of every instruction, the guest's fault
				// handler included: a miss here must not cost
				// it the CR2 it is about to read.
				const auto watched = ReadRawByte(address);
				if (!watched) {
					continue;
				}
				const uint8_t value = *watched;
				if (bp->GetValue() != value) {
					// Yup, memory value changed
					DEBUG_ShowMsg("DEBUG: Memory breakpoint %s: %04X:%04X - %02X -> %02X\n",
					              (bp->GetType() == BKPNT_MEMORY_PROT)
					                      ? "(Prot)"
					                      : "",
					              bp->GetSegment(),
					              bp->GetOffset(),
					              bp->GetValue(),
					              value);
					bp->SetValue(value);
					bp->IncrementHitCount();
					if (WEBSERVER_IsEnabled()) {
						pending_breakpoint_hit = ToDebugStopBreakpoint(
						        ToDebugBreakpointInfo(bp, idx));
					}
					// Snapshot above, delete below, the same ordering the physical
					// branch documents: a once-only stop record must not be built
					// from freed memory. No Activate(false) to match that branch
					// either - a memory breakpoint plants nothing in guest memory,
					// so there is nothing to undo.
					if (bp->GetOnce()) {
						BPoints.erase(i);
						delete bp;
					}
					return true;
				}
			} else if (bp->GetType() == BKPNT_MEMORY_READ) {
				if (bp->WasMemoryRead()) {
					// Yup, memory value was read
					DEBUG_ShowMsg("DEBUG: Memory read breakpoint: %04X:%04X\n",
					              bp->GetSegment(),
					              bp->GetOffset());
					bp->FlagMemoryAsUnread();
					bp->IncrementHitCount();
					if (WEBSERVER_IsEnabled()) {
						pending_breakpoint_hit = ToDebugStopBreakpoint(
						        ToDebugBreakpointInfo(bp, idx));
					}
					// Snapshot above, delete below, the same ordering the physical
					// branch documents: a once-only stop record must not be built
					// from freed memory. No Activate(false) to match that branch
					// either - a memory breakpoint plants nothing in guest memory,
					// so there is nothing to undo.
					if (bp->GetOnce()) {
						BPoints.erase(i);
						delete bp;
					}
					return true;
				}
			}
		}
#endif
	}
	return false;
}

bool CBreakpoint::CheckIntBreakpoint([[maybe_unused]] PhysPt adr, uint8_t intNr,
                                     uint16_t ahValue, uint16_t alValue)
// Checks if interrupt breakpoint is valid and should stop execution
{
	if (BPoints.empty()) {
		return false;
	}

	// Search matching breakpoint
	uint32_t idx = 0;
	for (auto i = BPoints.begin(); i != BPoints.end(); ++i) {
		auto bp = (*i);
		if ((bp->GetType() == BKPNT_INTERRUPT) && bp->IsActive() &&
		    (bp->GetIntNr() == intNr)) {
			if (((bp->GetValue() == BPINT_ALL) ||
			     (bp->GetValue() == ahValue)) &&
			    ((bp->GetOther() == BPINT_ALL) ||
			     (bp->GetOther() == alValue))) {
				// Ignore it once ?
				// Found - snapshot before the once-only
				// handling below can delete bp.
				bp->IncrementHitCount();
				irq_return_reached = false;
				if (WEBSERVER_IsEnabled()) {
					pending_breakpoint_hit = ToDebugStopBreakpoint(
					        ToDebugBreakpointInfo(bp, idx));
				}
				if (bp->GetOnce()) {
					// delete it, if it should only be used
					// once
					BPoints.erase(i);
					bp->Activate(false);
					delete bp;
				}
				return true;
			}
		}
		if (!bp->IsInternal()) {
			++idx;
		}
	}
	return false;
}

void CBreakpoint::DeleteIf(bool (*is_doomed)(const CBreakpoint&))
{
	// Off the list before any of them is disarmed or freed: Activate
	// looks through the list for another breakpoint sharing its patched
	// byte, and must only find ones that stay.
	std::vector<CBreakpoint*> doomed = {};
	for (auto it = BPoints.begin(); it != BPoints.end();) {
		if (is_doomed(**it)) {
			doomed.push_back(*it);
			it = BPoints.erase(it);
		} else {
			++it;
		}
	}
	for (auto* bp : doomed) {
		bp->Activate(false);
	}
	for (auto* bp : doomed) {
		delete bp;
	}
}

void CBreakpoint::DeleteAll()
{
	DeleteIf([](const CBreakpoint&) { return true; });
}

// index counts the breakpoints DEBUG_ListBreakpoints() shows
bool CBreakpoint::DeleteByIndex(uint32_t index)
{
	for (auto it = BPoints.begin(); it != BPoints.end(); ++it) {
		auto bp = *it;
		if (bp->IsInternal()) {
			continue;
		}
		if (index > 0) {
			--index;
			continue;
		}
		BPoints.erase(it);
		bp->Activate(false);
		delete bp;
		return true;
	}
	return false;
}

bool CBreakpoint::DeleteById(uint64_t id)
{
	for (auto it = BPoints.begin(); it != BPoints.end(); ++it) {
		// The debugger's own are not a client's to delete, whatever id
		// it sends
		if ((*it)->GetId() == id && !(*it)->IsInternal()) {
			auto bp = *it;
			BPoints.erase(it);
			bp->Activate(false);
			delete bp;
			return true;
		}
	}
	return false;
}

CBreakpoint* CBreakpoint::FindById(uint64_t id)
{
	for (auto* bp : BPoints) {
		if (bp->GetId() == id) {
			return bp;
		}
	}
	return nullptr;
}

CBreakpoint* CBreakpoint::FindPhysBreakpoint(uint16_t seg, uint32_t off, bool once)
{
	if (BPoints.empty()) {
		return nullptr;
	}
#if !C_HEAVY_DEBUGGER
	PhysPt adr = GetAddress(seg, off);
#endif
	// Search for matching breakpoint
	for (auto& bp : BPoints) {
#if C_HEAVY_DEBUGGER
		// Heavy debugging breakpoints are triggered by matching seg:off
		bool atLocation = bp->GetSegment() == seg && bp->GetOffset() == off;
#else
		// Normal debugging breakpoints are triggered at an address
		bool atLocation = bp->GetLocation() == adr;
#endif

		if (bp->GetType() == BKPNT_PHYSICAL && atLocation &&
		    bp->GetOnce() == once) {
			return bp;
		}
	}

	return nullptr;
}

CBreakpoint* CBreakpoint::FindOtherActiveBreakpoint(PhysPt adr, CBreakpoint* skip)
{
	for (auto& bp : BPoints) {
		if (bp != skip && bp->GetType() == BKPNT_PHYSICAL &&
		    bp->GetLocation() == adr && bp->IsActive()) {
			return bp;
		}
	}
	return nullptr;
}

static uint32_t ReadConditionRegister(ConditionRegister reg)
{
	switch (reg) {
	case ConditionRegister::Eax: return reg_eax;
	case ConditionRegister::Ebx: return reg_ebx;
	case ConditionRegister::Ecx: return reg_ecx;
	case ConditionRegister::Edx: return reg_edx;
	case ConditionRegister::Esi: return reg_esi;
	case ConditionRegister::Edi: return reg_edi;
	case ConditionRegister::Esp: return reg_esp;
	case ConditionRegister::Ebp: return reg_ebp;
	case ConditionRegister::Ax: return reg_ax;
	case ConditionRegister::Bx: return reg_bx;
	case ConditionRegister::Cx: return reg_cx;
	case ConditionRegister::Dx: return reg_dx;
	case ConditionRegister::Si: return reg_si;
	case ConditionRegister::Di: return reg_di;
	case ConditionRegister::Sp: return reg_sp;
	case ConditionRegister::Bp: return reg_bp;
	case ConditionRegister::Al: return reg_al;
	case ConditionRegister::Bl: return reg_bl;
	case ConditionRegister::Cl: return reg_cl;
	case ConditionRegister::Dl: return reg_dl;
	case ConditionRegister::Ah: return reg_ah;
	case ConditionRegister::Bh: return reg_bh;
	case ConditionRegister::Ch: return reg_ch;
	case ConditionRegister::Dh: return reg_dh;
	case ConditionRegister::Cs: return SegValue(cs);
	case ConditionRegister::Ds: return SegValue(ds);
	case ConditionRegister::Es: return SegValue(es);
	case ConditionRegister::Ss: return SegValue(ss);
	case ConditionRegister::Fs: return SegValue(fs);
	case ConditionRegister::Gs: return SegValue(gs);
	}
	return 0;
}

static bool EvaluateConditionOp(ConditionOp op, uint32_t observed, uint32_t value)
{
	switch (op) {
	case ConditionOp::Eq: return observed == value;
	case ConditionOp::Ne: return observed != value;
	case ConditionOp::Lt: return observed < value;
	case ConditionOp::Le: return observed <= value;
	case ConditionOp::Gt: return observed > value;
	case ConditionOp::Ge: return observed >= value;
	}
	return true;
}

bool CBreakpoint::EvaluateCondition() const
{
	if (condition.kind == DebugBreakpointCondition::Kind::None) {
		return true;
	}
	if (condition.kind == DebugBreakpointCondition::Kind::Register) {
		return EvaluateConditionOp(condition.op,
		                           ReadConditionRegister(condition.reg),
		                           condition.value);
	}

	const PhysPt address = GetAddress(condition.segment, condition.offset);
	std::optional<uint32_t> observed = {};
	switch (condition.width) {
	case 2: observed = GuestMemory::ReadWord(address); break;
	case 4: observed = GuestMemory::ReadDword(address); break;
	default: observed = GuestMemory::ReadByte(address); break;
	}
	if (!observed) {
		return true;
	}
	return EvaluateConditionOp(condition.op, *observed, condition.value);
}

// is there a permanent breakpoint at address ?
bool CBreakpoint::IsBreakpoint(uint16_t seg, uint32_t off)
{
	return FindPhysBreakpoint(seg, off, false) != nullptr;
}

bool CBreakpoint::DeleteBreakpoint(uint16_t seg, uint32_t off)
{
	CBreakpoint* bp = FindPhysBreakpoint(seg, off, false);
	if (bp) {
		BPoints.remove(bp);
		bp->Activate(false);
		delete bp;
		return true;
	}

	return false;
}

void CBreakpoint::ShowList(void)
{
	// iterate list
	int nr = 0;
	for (auto& bp : BPoints) {
		if (bp->IsInternal()) {
			continue;
		}
		if (bp->GetType() == BKPNT_PHYSICAL) {
			DEBUG_ShowMsg("%02X. BP %04X:%04X\n",
			              nr,
			              bp->GetSegment(),
			              bp->GetOffset());
		} else if (bp->GetType() == BKPNT_INTERRUPT) {
			if (bp->GetValue() == BPINT_ALL) {
				DEBUG_ShowMsg("%02X. BPINT %02X\n", nr, bp->GetIntNr());
			} else if (bp->GetOther() == BPINT_ALL) {
				DEBUG_ShowMsg("%02X. BPINT %02X AH=%02X\n",
				              nr,
				              bp->GetIntNr(),
				              bp->GetValue());
			} else {
				DEBUG_ShowMsg("%02X. BPINT %02X AH=%02X AL=%02X\n",
				              nr,
				              bp->GetIntNr(),
				              bp->GetValue(),
				              bp->GetOther());
			}
		} else if (bp->GetType() == BKPNT_MEMORY) {
			DEBUG_ShowMsg("%02X. BPMEM %04X:%04X (%02X)\n",
			              nr,
			              bp->GetSegment(),
			              bp->GetOffset(),
			              bp->GetValue());
		} else if (bp->GetType() == BKPNT_MEMORY_READ) {
			DEBUG_ShowMsg("%02X. BPMR %04X:%04X\n",
			              nr,
			              bp->GetSegment(),
			              bp->GetOffset());
		} else if (bp->GetType() == BKPNT_MEMORY_PROT) {
			DEBUG_ShowMsg("%02X. BPPM %04X:%08X (%02X)\n",
			              nr,
			              bp->GetSegment(),
			              bp->GetOffset(),
			              bp->GetValue());
		} else if (bp->GetType() == BKPNT_MEMORY_LINEAR) {
			DEBUG_ShowMsg("%02X. BPLM %08X (%02X)\n",
			              nr,
			              bp->GetOffset(),
			              bp->GetValue());
		}
		nr++;
	}
}

bool DEBUG_Breakpoint(void)
{
	/* First get the physical address and check for a set Breakpoint */
	if (!CBreakpoint::CheckBreakpoint(SegValue(cs), reg_eip)) {
		return false;
	}
	// Found. Breakpoint is valid
	// PhysPt where=GetAddress(SegValue(cs),reg_eip); -- "where" is unused
	CBreakpoint::DeactivateBreakpoints(); // Deactivate all breakpoints
	return true;
}

bool DEBUG_IntBreakpoint(uint8_t intNum)
{
	/* First get the physical address and check for a set Breakpoint */
	PhysPt where = GetAddress(SegValue(cs), reg_eip);
	if (!CBreakpoint::CheckIntBreakpoint(where, intNum, reg_ah, reg_al)) {
		return false;
	}
	// Found. Breakpoint is valid
	CBreakpoint::DeactivateBreakpoints(); // Deactivate all breakpoints
	return true;
}

std::vector<uint64_t> DEBUG_DisarmBreakpoints()
{
	std::vector<uint64_t> armed = {};
	for (const auto bp : BPoints) {
		if (bp->IsActive()) {
			armed.push_back(bp->GetId());
		}
	}
	CBreakpoint::DeactivateBreakpoints();
	return armed;
}

void DEBUG_RearmBreakpoints(const std::vector<uint64_t>& ids)
{
	for (const auto id : ids) {
		if (auto bp = CBreakpoint::FindById(id)) {
			bp->Activate(true);
		}
	}
	CBreakpoint::RetryRestores();
}

// The one-shot breakpoint behind run-to, step-over and step-out.
static void PlantTransientBreakpoint(const uint16_t seg, const uint32_t off)
{
	// Don't add a temporary breakpoint if there's already one here
	if (CBreakpoint::FindPhysBreakpoint(seg, off, true)) {
		return;
	}
	CBreakpoint::AddBreakpoint(seg, off, true)->SetTransient(true);
}

static bool StepOver()
{
	exitLoop     = false;
	PhysPt start = GetAddress(SegValue(cs), reg_eip);
	char dline[200];
	Bitu size;
	size = DasmI386(dline, sizeof(dline), start, reg_eip, cpu.code.big);

	if (strstr(dline, "call") || strstr(dline, "int") ||
	    strstr(dline, "loop") || strstr(dline, "rep")) {
		// In ROM this build has nothing to stop the guest with past
		// the instruction. The caller steps into it instead.
		if (!DEBUG_CanBreakAt(SegValue(cs), reg_eip + size)) {
			return false;
		}
		PlantTransientBreakpoint(SegValue(cs), reg_eip + size);
		debugging = false;
		return true;
	}
	return false;
}

// The loops call this between two time slices of the guest, which is also
// the place to look after the breakpoints' patches.
bool DEBUG_ExitLoop(void)
{
	CBreakpoint::RefreshArming(CBreakpoint::Rearm::MissingPagesOnly);
	if (exitLoop) {
		exitLoop = false;
		return true;
	}
	return false;
}

// Stays true while a pending interrupt is serviced on the side (see
// IrqDetour): for everyone outside this is one unbroken pause.
bool DEBUG_IsDebugging()
{
	return debugging;
}

/********************/
/*   Draw windows   */
/********************/

static void DrawData(void)
{
	if (!DBGUI_IsInitialized()) {
		return;
	}

	// Calculate window dimensions based on character rows/columns
	float line_height      = ImGui::GetTextLineHeightWithSpacing();
	float title_bar_height = ImGui::GetFrameHeight();
	float padding          = ImGui::GetStyle().WindowPadding.y * 2;
	float window_width     = DBGUI_GetWindowWidth();
	float window_height = (dbg.rows_data * line_height) + title_bar_height +
	                      padding;

	ImGui::SetNextWindowPos(ImVec2(0, DBGUI_GetWindowY(1)),
	                        ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowSize(ImVec2(window_width, window_height),
	                         ImGuiCond_FirstUseEver);

	if (DBGUI_BeginWindowWithStyledTitle(
	            "-----(Data Overview   Scroll: mousewheel,page up/down)-----",
	            ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize |
	                    ImGuiWindowFlags_NoMove)) {
		// Handle mouse wheel scrolling when hovering over this window
		if (ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows)) {
			float wheel = ImGui::GetIO().MouseWheel;
			if (wheel > 0) {
				dataOfs -= 16; // Scroll up
			} else if (wheel < 0) {
				dataOfs += 16; // Scroll down
			}
		}

		uint8_t ch;
		uint32_t add = dataOfs;
		uint32_t address;

		for (auto y = 0; y < dbg.rows_data; ++y) {
			char line[128];
			char* ptr = line;

			// Address
			if (add < 0x10000) {
				ptr += sprintf(ptr, "%04X:%04X  ", dataSeg, add);
			} else {
				ptr += sprintf(ptr, "%04X:%08X  ", dataSeg, add);
			}

			// Hex values
			for (int x = 0; x < 16; x++) {
				address = GetAddress(dataSeg, add + x);
				if (mem_readb_checked(address, &ch)) {
					ch = 0;
				}
				ptr += sprintf(ptr, "%02X ", ch);
			}

			// ASCII representation
			*ptr++ = ' ';
			for (int x = 0; x < 16; x++) {
				address = GetAddress(dataSeg, add + x);
				if (mem_readb_checked(address, &ch)) {
					ch = 0;
				}
				if (showPrintable) {
					if (ch < 32 ||
					    !isprint(static_cast<unsigned char>(ch))) {
						ch = '.';
					}
				} else {
					if (ch < 32) {
						ch = '.';
					}
				}
				*ptr++ = ch;
			}
			*ptr = '\0';

			ImGui::TextUnformatted(line);
			add += 16;
		}
	}
	DBGUI_EndWindowWithStyledTitle();
}

static void DrawRegisters(void)
{
	if (!DBGUI_IsInitialized()) {
		return;
	}

	// Calculate window dimensions based on character rows/columns
	float line_height      = ImGui::GetTextLineHeightWithSpacing();
	float title_bar_height = ImGui::GetFrameHeight();
	float padding          = ImGui::GetStyle().WindowPadding.y * 2;
	float window_width     = DBGUI_GetWindowWidth();
	float window_height    = (dbg.rows_registers * line_height) +
	                      title_bar_height + padding;

	ImGui::SetNextWindowPos(ImVec2(0, DBGUI_GetWindowY(0)),
	                        ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowSize(ImVec2(window_width, window_height),
	                         ImGuiCond_FirstUseEver);

	if (DBGUI_BeginWindowWithStyledTitle(
	            "-----(Register Overview                              )-----",
	            ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize |
	                    ImGuiWindowFlags_NoMove)) {
		ImVec4 highlight_color = ImVec4(1.0f, 1.0f, 0.0f, 1.0f);

		// Row 1: EAX, ESI, DS, ES, FS, GS, SS, Mode
		ImGui::Text("EAX=");
		ImGui::SameLine(0, 0);
		if (reg_eax != oldregs.eax) {
			ImGui::PushStyleColor(ImGuiCol_Text, highlight_color);
		}
		ImGui::Text("%08X", reg_eax);
		if (reg_eax != oldregs.eax) {
			ImGui::PopStyleColor();
		}
		oldregs.eax = reg_eax;

		ImGui::SameLine();
		ImGui::Text("ESI=");
		ImGui::SameLine(0, 0);
		if (reg_esi != oldregs.esi) {
			ImGui::PushStyleColor(ImGuiCol_Text, highlight_color);
		}
		ImGui::Text("%08X", reg_esi);
		if (reg_esi != oldregs.esi) {
			ImGui::PopStyleColor();
		}
		oldregs.esi = reg_esi;

		ImGui::SameLine();
		ImGui::Text("DS=");
		ImGui::SameLine(0, 0);
		if (SegValue(ds) != oldsegs[ds].val) {
			ImGui::PushStyleColor(ImGuiCol_Text, highlight_color);
		}
		ImGui::Text("%04X", SegValue(ds));
		if (SegValue(ds) != oldsegs[ds].val) {
			ImGui::PopStyleColor();
		}
		oldsegs[ds].val = SegValue(ds);

		ImGui::SameLine();
		ImGui::Text("ES=");
		ImGui::SameLine(0, 0);
		if (SegValue(es) != oldsegs[es].val) {
			ImGui::PushStyleColor(ImGuiCol_Text, highlight_color);
		}
		ImGui::Text("%04X", SegValue(es));
		if (SegValue(es) != oldsegs[es].val) {
			ImGui::PopStyleColor();
		}
		oldsegs[es].val = SegValue(es);

		ImGui::SameLine();
		ImGui::Text("FS=");
		ImGui::SameLine(0, 0);
		if (SegValue(fs) != oldsegs[fs].val) {
			ImGui::PushStyleColor(ImGuiCol_Text, highlight_color);
		}
		ImGui::Text("%04X", SegValue(fs));
		if (SegValue(fs) != oldsegs[fs].val) {
			ImGui::PopStyleColor();
		}
		oldsegs[fs].val = SegValue(fs);

		ImGui::SameLine();
		ImGui::Text("GS=");
		ImGui::SameLine(0, 0);
		if (SegValue(gs) != oldsegs[gs].val) {
			ImGui::PushStyleColor(ImGuiCol_Text, highlight_color);
		}
		ImGui::Text("%04X", SegValue(gs));
		if (SegValue(gs) != oldsegs[gs].val) {
			ImGui::PopStyleColor();
		}
		oldsegs[gs].val = SegValue(gs);

		ImGui::SameLine();
		ImGui::Text("SS=");
		ImGui::SameLine(0, 0);
		if (SegValue(ss) != oldsegs[ss].val) {
			ImGui::PushStyleColor(ImGuiCol_Text, highlight_color);
		}
		ImGui::Text("%04X", SegValue(ss));
		if (SegValue(ss) != oldsegs[ss].val) {
			ImGui::PopStyleColor();
		}
		oldsegs[ss].val = SegValue(ss);

		ImGui::SameLine();
		const char* mode_str = "Real";
		if (cpu.pmode) {
			if (reg_flags & FLAG_VM) {
				mode_str = "VM86";
			} else if (cpu.code.big) {
				mode_str = "Pr32";
			} else {
				mode_str = "Pr16";
			}
		}
		ImGui::Text("%s", mode_str);

		// Row 2: EBX, EDI, CS, EIP, Flags
		ImGui::Text("EBX=");
		ImGui::SameLine(0, 0);
		if (reg_ebx != oldregs.ebx) {
			ImGui::PushStyleColor(ImGuiCol_Text, highlight_color);
		}
		ImGui::Text("%08X", reg_ebx);
		if (reg_ebx != oldregs.ebx) {
			ImGui::PopStyleColor();
		}
		oldregs.ebx = reg_ebx;

		ImGui::SameLine();
		ImGui::Text("EDI=");
		ImGui::SameLine(0, 0);
		if (reg_edi != oldregs.edi) {
			ImGui::PushStyleColor(ImGuiCol_Text, highlight_color);
		}
		ImGui::Text("%08X", reg_edi);
		if (reg_edi != oldregs.edi) {
			ImGui::PopStyleColor();
		}
		oldregs.edi = reg_edi;

		ImGui::SameLine();
		ImGui::Text("CS=");
		ImGui::SameLine(0, 0);
		if (SegValue(cs) != oldsegs[cs].val) {
			ImGui::PushStyleColor(ImGuiCol_Text, highlight_color);
		}
		ImGui::Text("%04X", SegValue(cs));
		if (SegValue(cs) != oldsegs[cs].val) {
			ImGui::PopStyleColor();
		}
		oldsegs[cs].val = SegValue(cs);

		ImGui::SameLine();
		ImGui::Text("EIP=");
		ImGui::SameLine(0, 0);
		if (reg_eip != oldregs.eip) {
			ImGui::PushStyleColor(ImGuiCol_Text, highlight_color);
		}
		ImGui::Text("%08X", reg_eip);
		if (reg_eip != oldregs.eip) {
			ImGui::PopStyleColor();
		}
		oldregs.eip = reg_eip;

		Bitu changed_flags = reg_flags ^ oldflags;
		oldflags           = reg_flags;

		ImGui::SameLine();
		ImGui::Text("C=");
		ImGui::SameLine(0, 0);
		if (changed_flags & FLAG_CF) {
			ImGui::PushStyleColor(ImGuiCol_Text, highlight_color);
		}
		ImGui::Text("%d", GETFLAG(CF) ? 1 : 0);
		if (changed_flags & FLAG_CF) {
			ImGui::PopStyleColor();
		}

		ImGui::SameLine();
		ImGui::Text("Z=");
		ImGui::SameLine(0, 0);
		if (changed_flags & FLAG_ZF) {
			ImGui::PushStyleColor(ImGuiCol_Text, highlight_color);
		}
		ImGui::Text("%d", GETFLAG(ZF) ? 1 : 0);
		if (changed_flags & FLAG_ZF) {
			ImGui::PopStyleColor();
		}

		ImGui::SameLine();
		ImGui::Text("S=");
		ImGui::SameLine(0, 0);
		if (changed_flags & FLAG_SF) {
			ImGui::PushStyleColor(ImGuiCol_Text, highlight_color);
		}
		ImGui::Text("%d", GETFLAG(SF) ? 1 : 0);
		if (changed_flags & FLAG_SF) {
			ImGui::PopStyleColor();
		}

		ImGui::SameLine();
		ImGui::Text("O=");
		ImGui::SameLine(0, 0);
		if (changed_flags & FLAG_OF) {
			ImGui::PushStyleColor(ImGuiCol_Text, highlight_color);
		}
		ImGui::Text("%d", GETFLAG(OF) ? 1 : 0);
		if (changed_flags & FLAG_OF) {
			ImGui::PopStyleColor();
		}

		ImGui::SameLine();
		ImGui::Text("A=");
		ImGui::SameLine(0, 0);
		if (changed_flags & FLAG_AF) {
			ImGui::PushStyleColor(ImGuiCol_Text, highlight_color);
		}
		ImGui::Text("%d", GETFLAG(AF) ? 1 : 0);
		if (changed_flags & FLAG_AF) {
			ImGui::PopStyleColor();
		}

		ImGui::SameLine();
		ImGui::Text("P=");
		ImGui::SameLine(0, 0);
		if (changed_flags & FLAG_PF) {
			ImGui::PushStyleColor(ImGuiCol_Text, highlight_color);
		}
		ImGui::Text("%d", GETFLAG(PF) ? 1 : 0);
		if (changed_flags & FLAG_PF) {
			ImGui::PopStyleColor();
		}

		ImGui::SameLine();
		ImGui::Text("D=");
		ImGui::SameLine(0, 0);
		if (changed_flags & FLAG_DF) {
			ImGui::PushStyleColor(ImGuiCol_Text, highlight_color);
		}
		ImGui::Text("%d", GETFLAG(DF) ? 1 : 0);
		if (changed_flags & FLAG_DF) {
			ImGui::PopStyleColor();
		}

		ImGui::SameLine();
		ImGui::Text("I=");
		ImGui::SameLine(0, 0);
		if (changed_flags & FLAG_IF) {
			ImGui::PushStyleColor(ImGuiCol_Text, highlight_color);
		}
		ImGui::Text("%d", GETFLAG(IF) ? 1 : 0);
		if (changed_flags & FLAG_IF) {
			ImGui::PopStyleColor();
		}

		ImGui::SameLine();
		ImGui::Text("T=");
		ImGui::SameLine(0, 0);
		if (changed_flags & FLAG_TF) {
			ImGui::PushStyleColor(ImGuiCol_Text, highlight_color);
		}
		ImGui::Text("%d", GETFLAG(TF) ? 1 : 0);
		if (changed_flags & FLAG_TF) {
			ImGui::PopStyleColor();
		}

		// Row 3: ECX, EBP, IOPL, CPL
		ImGui::Text("ECX=");
		ImGui::SameLine(0, 0);
		if (reg_ecx != oldregs.ecx) {
			ImGui::PushStyleColor(ImGuiCol_Text, highlight_color);
		}
		ImGui::Text("%08X", reg_ecx);
		if (reg_ecx != oldregs.ecx) {
			ImGui::PopStyleColor();
		}
		oldregs.ecx = reg_ecx;

		ImGui::SameLine();
		ImGui::Text("EBP=");
		ImGui::SameLine(0, 0);
		if (reg_ebp != oldregs.ebp) {
			ImGui::PushStyleColor(ImGuiCol_Text, highlight_color);
		}
		ImGui::Text("%08X", reg_ebp);
		if (reg_ebp != oldregs.ebp) {
			ImGui::PopStyleColor();
		}
		oldregs.ebp = reg_ebp;

		ImGui::SameLine();
		ImGui::Text("IOPL=");
		ImGui::SameLine(0, 0);
		if (changed_flags & FLAG_IOPL) {
			ImGui::PushStyleColor(ImGuiCol_Text, highlight_color);
		}
		ImGui::Text("%d", (int)(GETFLAG(IOPL) >> 12));
		if (changed_flags & FLAG_IOPL) {
			ImGui::PopStyleColor();
		}

		ImGui::SameLine();
		ImGui::Text("CPL=");
		ImGui::SameLine(0, 0);
		if (cpu.cpl != oldcpucpl) {
			ImGui::PushStyleColor(ImGuiCol_Text, highlight_color);
		}
		ImGui::Text("%d", (int)cpu.cpl);
		if (cpu.cpl != oldcpucpl) {
			ImGui::PopStyleColor();
		}
		oldcpucpl = cpu.cpl;

		// Selector info, if available
		if ((cpu.pmode) && curSelectorName[0]) {
			char out1[200], out2[200];
			GetDescriptorInfo(curSelectorName, out1, out2);
			ImGui::SameLine();
			ImGui::Text("%s", out1);
		}

		// Row 4: EDX, ESP, Cycles
		ImGui::Text("EDX=");
		ImGui::SameLine(0, 0);
		if (reg_edx != oldregs.edx) {
			ImGui::PushStyleColor(ImGuiCol_Text, highlight_color);
		}
		ImGui::Text("%08X", reg_edx);
		if (reg_edx != oldregs.edx) {
			ImGui::PopStyleColor();
		}
		oldregs.edx = reg_edx;

		ImGui::SameLine();
		ImGui::Text("ESP=");
		ImGui::SameLine(0, 0);
		if (reg_esp != oldregs.esp) {
			ImGui::PushStyleColor(ImGuiCol_Text, highlight_color);
		}
		ImGui::Text("%08X", reg_esp);
		if (reg_esp != oldregs.esp) {
			ImGui::PopStyleColor();
		}
		oldregs.esp = reg_esp;

		ImGui::SameLine();
		ImGui::Text("Cycles: %" PRIuPTR, cycle_count);
	}
	DBGUI_EndWindowWithStyledTitle();
}

static void DrawCode(void)
{
	if (!DBGUI_IsInitialized()) {
		return;
	}

	// Calculate window dimensions based on character rows/columns
	// (code rows + 1 for input line)
	float line_height      = ImGui::GetTextLineHeightWithSpacing();
	float title_bar_height = ImGui::GetFrameHeight();
	float padding          = ImGui::GetStyle().WindowPadding.y * 2;
	float window_width     = DBGUI_GetWindowWidth();
	float window_height = (dbg.rows_code * line_height) + title_bar_height +
	                      padding + DBGUI::WindowSeparatorSpacing;

	ImGui::SetNextWindowPos(ImVec2(0, DBGUI_GetWindowY(2)),
	                        ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowSize(ImVec2(window_width, window_height),
	                         ImGuiCond_FirstUseEver);

	if (DBGUI_BeginWindowWithStyledTitle(
	            "-----(Code Overview        Scroll: mousewheel,up/down)-----",
	            ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize |
	                    ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar |
	                    ImGuiWindowFlags_NoScrollWithMouse)) {
		// Handle mouse wheel scrolling when hovering over this window
		if (ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows)) {
			float wheel = ImGui::GetIO().MouseWheel;
			if (wheel > 0) {
				// Scroll up - move cursor up or scroll code
				if (codeViewData.cursorPos > 0) {
					codeViewData.cursorPos--;
				} else {
					codeViewData.useEIP -= 1;
				}
			} else if (wheel < 0) {
				// Scroll down - move cursor down or scroll code
				if (codeViewData.cursorPos < dbg.rows_code - 2) {
					codeViewData.cursorPos++;
				} else {
					codeViewData.useEIP += codeViewData.firstInstSize;
				}
			}
		}

		ImVec4 green_color  = ImVec4(0.0f, 1.0f, 0.0f, 1.0f);
		ImVec4 grey_color   = ImVec4(0.75f, 0.75f, 0.75f, 1.0f);
		ImVec4 red_bg_color = ImVec4(1.0f, 0.0f, 0.0f, 1.0f);

		// Reserve space at the bottom for the input line
		float input_line_height = ImGui::GetTextLineHeightWithSpacing() + 4.0f;
		float available_height = ImGui::GetContentRegionAvail().y -
		                         input_line_height;

		// Scrollable code region
		ImGui::BeginChild("CodeScrolling",
		                  ImVec2(0, available_height),
		                  false,
		                  ImGuiWindowFlags_NoScrollbar |
		                          ImGuiWindowFlags_NoScrollWithMouse);

		bool saveSel;
		uint32_t disEIP = codeViewData.useEIP;
		PhysPt start = GetAddress(codeViewData.useCS, codeViewData.useEIP);
		char dline[200];
		Bitu size;
		Bitu c;

		for (auto i = 0; i < dbg.rows_code - 1; ++i) {
			saveSel = false;
			bool is_current_ip = (codeViewData.useCS == SegValue(cs)) &&
			                     (disEIP == reg_eip);
			bool is_cursor     = (i == codeViewData.cursorPos);
			bool is_breakpoint = CBreakpoint::IsBreakpoint(
			        codeViewData.useCS, disEIP);

			if (is_current_ip) {
				if (codeViewData.cursorPos == -1) {
					codeViewData.cursorPos = i;
				}
				if (is_cursor) {
					codeViewData.cursorSeg = SegValue(cs);
					codeViewData.cursorOfs = disEIP;
				}
				saveSel = is_cursor;
			} else if (is_cursor) {
				codeViewData.cursorSeg = codeViewData.useCS;
				codeViewData.cursorOfs = disEIP;
				saveSel                = true;
			}

			// Build the line
			char line[256];
			char* ptr = line;
			ptr += sprintf(ptr, "%04X:%04X  ", codeViewData.useCS, disEIP);

			Bitu drawsize = size = DasmI386(
			        dline, sizeof(dline), start, disEIP, cpu.code.big);
			bool toolarge = false;

			if (drawsize > check_cast<uint32_t>(dbg.rows_code - 1)) {
				toolarge = true;
				drawsize = dbg.rows_code - 2;
			}

			// Hex bytes
			for (c = 0; c < drawsize; c++) {
				uint8_t value;
				if (mem_readb_checked(start + c, &value)) {
					value = 0;
				}
				ptr += sprintf(ptr, "%02X", value);
			}
			if (toolarge) {
				ptr += sprintf(ptr, "..");
				drawsize++;
			}

			// Pad hex to fixed width
			int hex_len = drawsize * 2 + (toolarge ? 2 : 0);
			while (hex_len < 20) {
				*ptr++ = ' ';
				hex_len++;
			}

			// Disassembly
			char empty_res[] = {0};
			char* res        = empty_res;
			if (showExtend) {
				res = AnalyzeInstruction(dline, saveSel);
			}

			// Pad disassembly
			size_t dline_len = safe_strlen(dline);
			if (dline_len > 28) {
				dline_len = 28;
			}
			memcpy(ptr, dline, dline_len);
			ptr += dline_len;
			for (size_t pad = dline_len; pad < 28; pad++) {
				*ptr++ = ' ';
			}

			// Result
			if (res && res[0]) {
				size_t res_len = strlen(res);
				if (res_len > 20) {
					res_len = 20;
				}
				memcpy(ptr, res, res_len);
				ptr += res_len;
			}
			*ptr = '\0';

			// Determine color
			if (is_current_ip) {
				ImGui::PushStyleColor(ImGuiCol_Text, green_color);
			} else if (is_breakpoint) {
				ImGui::PushStyleColor(ImGuiCol_Text, red_bg_color);
			} else if (is_cursor) {
				ImGui::PushStyleColor(ImGuiCol_Text, grey_color);
			}

			// Make line selectable
			bool selected = is_cursor;
			if (ImGui::Selectable(line, selected)) {
				codeViewData.cursorPos = i;
				codeViewData.cursorSeg = codeViewData.useCS;
				codeViewData.cursorOfs = disEIP;
			}

			if (is_current_ip || is_breakpoint || is_cursor) {
				ImGui::PopStyleColor();
			}

			start += size;
			disEIP += size;

			if (i == 0) {
				codeViewData.firstInstSize = size;
			}
			if (i == 4) {
				codeViewData.useEIPmid = disEIP;
			}
		}

		codeViewData.useEIPlast = disEIP;

		ImGui::EndChild();

		// Input line or running indicator (fixed at bottom)
		ImGui::Separator();
		if (!debugging) {
			ImGui::PushStyleColor(ImGuiCol_Text, green_color);
			ImGui::Text("(Running)");
			ImGui::PopStyleColor();
		} else {
			char* dispPtr = codeViewData.inputStr;
			ImGui::Text("%c-> %s_",
			            (codeViewData.ovrMode ? 'O' : 'I'),
			            dispPtr);
		}
	}
	DBGUI_EndWindowWithStyledTitle();
}

static void SetCodeWinStart()
{
	if ((SegValue(cs) == codeViewData.useCS) && (reg_eip >= codeViewData.useEIP) &&
	    (reg_eip <= codeViewData.useEIPlast)) {
		// in valid window - scroll ?
		if (reg_eip >= codeViewData.useEIPmid) {
			codeViewData.useEIP += codeViewData.firstInstSize;
		}

	} else {
		// totally out of range.
		codeViewData.useCS  = SegValue(cs);
		codeViewData.useEIP = reg_eip;
	}
	codeViewData.cursorPos = -1; // Recalc Cursor position
}

/********************/
/*    User input    */
/********************/

uint32_t GetHexValue(char* str, char*& hex)
{
	uint32_t value  = 0;
	uint32_t regval = 0;
	hex             = str;
	while (*hex == ' ') {
		hex++;
	}
	if (strncmp(hex, "EAX", 3) == 0) {
		hex += 3;
		regval = reg_eax;
	} else if (strncmp(hex, "EBX", 3) == 0) {
		hex += 3;
		regval = reg_ebx;
	} else if (strncmp(hex, "ECX", 3) == 0) {
		hex += 3;
		regval = reg_ecx;
	} else if (strncmp(hex, "EDX", 3) == 0) {
		hex += 3;
		regval = reg_edx;
	} else if (strncmp(hex, "ESI", 3) == 0) {
		hex += 3;
		regval = reg_esi;
	} else if (strncmp(hex, "EDI", 3) == 0) {
		hex += 3;
		regval = reg_edi;
	} else if (strncmp(hex, "EBP", 3) == 0) {
		hex += 3;
		regval = reg_ebp;
	} else if (strncmp(hex, "ESP", 3) == 0) {
		hex += 3;
		regval = reg_esp;
	} else if (strncmp(hex, "EIP", 3) == 0) {
		hex += 3;
		regval = reg_eip;
	} else if (strncmp(hex, "AX", 2) == 0) {
		hex += 2;
		regval = reg_ax;
	} else if (strncmp(hex, "BX", 2) == 0) {
		hex += 2;
		regval = reg_bx;
	} else if (strncmp(hex, "CX", 2) == 0) {
		hex += 2;
		regval = reg_cx;
	} else if (strncmp(hex, "DX", 2) == 0) {
		hex += 2;
		regval = reg_dx;
	} else if (strncmp(hex, "SI", 2) == 0) {
		hex += 2;
		regval = reg_si;
	} else if (strncmp(hex, "DI", 2) == 0) {
		hex += 2;
		regval = reg_di;
	} else if (strncmp(hex, "BP", 2) == 0) {
		hex += 2;
		regval = reg_bp;
	} else if (strncmp(hex, "SP", 2) == 0) {
		hex += 2;
		regval = reg_sp;
	} else if (strncmp(hex, "IP", 2) == 0) {
		hex += 2;
		regval = reg_ip;
	} else if (strncmp(hex, "CS", 2) == 0) {
		hex += 2;
		regval = SegValue(cs);
	} else if (strncmp(hex, "DS", 2) == 0) {
		hex += 2;
		regval = SegValue(ds);
	} else if (strncmp(hex, "ES", 2) == 0) {
		hex += 2;
		regval = SegValue(es);
	} else if (strncmp(hex, "FS", 2) == 0) {
		hex += 2;
		regval = SegValue(fs);
	} else if (strncmp(hex, "GS", 2) == 0) {
		hex += 2;
		regval = SegValue(gs);
	} else if (strncmp(hex, "SS", 2) == 0) {
		hex += 2;
		regval = SegValue(ss);
	}

	while (*hex) {
		if ((*hex >= '0') && (*hex <= '9')) {
			value = (value << 4) + *hex - '0';
		} else if ((*hex >= 'A') && (*hex <= 'F')) {
			value = (value << 4) + *hex - 'A' + 10;
		} else {
			if (*hex == '+') {
				hex++;
				return regval + value + GetHexValue(hex, hex);
			} else if (*hex == '-') {
				hex++;
				return regval + value - GetHexValue(hex, hex);
			} else {
				break; // No valid char
			}
		}
		hex++;
	}
	return regval + value;
}

bool ChangeRegister(char* str)
{
	char* hex = str;
	while (*hex == ' ') {
		hex++;
	}
	if (strncmp(hex, "EAX", 3) == 0) {
		hex += 3;
		reg_eax = GetHexValue(hex, hex);
	} else if (strncmp(hex, "EBX", 3) == 0) {
		hex += 3;
		reg_ebx = GetHexValue(hex, hex);
	} else if (strncmp(hex, "ECX", 3) == 0) {
		hex += 3;
		reg_ecx = GetHexValue(hex, hex);
	} else if (strncmp(hex, "EDX", 3) == 0) {
		hex += 3;
		reg_edx = GetHexValue(hex, hex);
	} else if (strncmp(hex, "ESI", 3) == 0) {
		hex += 3;
		reg_esi = GetHexValue(hex, hex);
	} else if (strncmp(hex, "EDI", 3) == 0) {
		hex += 3;
		reg_edi = GetHexValue(hex, hex);
	} else if (strncmp(hex, "EBP", 3) == 0) {
		hex += 3;
		reg_ebp = GetHexValue(hex, hex);
	} else if (strncmp(hex, "ESP", 3) == 0) {
		hex += 3;
		reg_esp = GetHexValue(hex, hex);
	} else if (strncmp(hex, "EIP", 3) == 0) {
		hex += 3;
		reg_eip = GetHexValue(hex, hex);
	} else if (strncmp(hex, "AX", 2) == 0) {
		hex += 2;
		reg_ax = (uint16_t)GetHexValue(hex, hex);
	} else if (strncmp(hex, "BX", 2) == 0) {
		hex += 2;
		reg_bx = (uint16_t)GetHexValue(hex, hex);
	} else if (strncmp(hex, "CX", 2) == 0) {
		hex += 2;
		reg_cx = (uint16_t)GetHexValue(hex, hex);
	} else if (strncmp(hex, "DX", 2) == 0) {
		hex += 2;
		reg_dx = (uint16_t)GetHexValue(hex, hex);
	} else if (strncmp(hex, "SI", 2) == 0) {
		hex += 2;
		reg_si = (uint16_t)GetHexValue(hex, hex);
	} else if (strncmp(hex, "DI", 2) == 0) {
		hex += 2;
		reg_di = (uint16_t)GetHexValue(hex, hex);
	} else if (strncmp(hex, "BP", 2) == 0) {
		hex += 2;
		reg_bp = (uint16_t)GetHexValue(hex, hex);
	} else if (strncmp(hex, "SP", 2) == 0) {
		hex += 2;
		reg_sp = (uint16_t)GetHexValue(hex, hex);
	} else if (strncmp(hex, "IP", 2) == 0) {
		hex += 2;
		reg_ip = (uint16_t)GetHexValue(hex, hex);
	} else if (strncmp(hex, "CS", 2) == 0) {
		hex += 2;
		SegSet16(cs, (uint16_t)GetHexValue(hex, hex));
	} else if (strncmp(hex, "DS", 2) == 0) {
		hex += 2;
		SegSet16(ds, (uint16_t)GetHexValue(hex, hex));
	} else if (strncmp(hex, "ES", 2) == 0) {
		hex += 2;
		SegSet16(es, (uint16_t)GetHexValue(hex, hex));
	} else if (strncmp(hex, "FS", 2) == 0) {
		hex += 2;
		SegSet16(fs, (uint16_t)GetHexValue(hex, hex));
	} else if (strncmp(hex, "GS", 2) == 0) {
		hex += 2;
		SegSet16(gs, (uint16_t)GetHexValue(hex, hex));
	} else if (strncmp(hex, "SS", 2) == 0) {
		hex += 2;
		SegSet16(ss, (uint16_t)GetHexValue(hex, hex));
	} else if (strncmp(hex, "AF", 2) == 0) {
		hex += 2;
		SETFLAGBIT(AF, GetHexValue(hex, hex));
	} else if (strncmp(hex, "CF", 2) == 0) {
		hex += 2;
		SETFLAGBIT(CF, GetHexValue(hex, hex));
	} else if (strncmp(hex, "DF", 2) == 0) {
		hex += 2;
		SETFLAGBIT(DF, GetHexValue(hex, hex));
	} else if (strncmp(hex, "IF", 2) == 0) {
		hex += 2;
		SETFLAGBIT(IF, GetHexValue(hex, hex));
	} else if (strncmp(hex, "OF", 2) == 0) {
		hex += 2;
		SETFLAGBIT(OF, GetHexValue(hex, hex));
	} else if (strncmp(hex, "ZF", 2) == 0) {
		hex += 2;
		SETFLAGBIT(ZF, GetHexValue(hex, hex));
	} else if (strncmp(hex, "PF", 2) == 0) {
		hex += 2;
		SETFLAGBIT(PF, GetHexValue(hex, hex));
	} else if (strncmp(hex, "SF", 2) == 0) {
		hex += 2;
		SETFLAGBIT(SF, GetHexValue(hex, hex));
	} else {
		return false;
	}
	return true;
}

bool ParseCommand(char* str)
{
	char* found = str;
	for (char* idx = found; *idx != 0; idx++) {
		*idx = ascii_to_upper(*idx);
	}

	found = trim(found);
	std::string s_found(found);
	std::istringstream stream(s_found);
	std::string command;
	stream >> command;
	std::string::size_type next = s_found.find_first_not_of(' ', command.size());
	if (next == std::string::npos) {
		next = command.size();
	}
	(s_found.erase)(0, next);
	found = const_cast<char*>(s_found.c_str());

	if (command == "MEMDUMP") { // Dump memory to file
		auto seg = (uint16_t)GetHexValue(found, found);
		found++;
		uint32_t ofs = GetHexValue(found, found);
		found++;
		uint32_t num = GetHexValue(found, found);
		found++;
		SaveMemory(seg, ofs, num);
		return true;
	}

	if (command == "MEMDUMPBIN") { // Dump memory to file binary
		auto seg = (uint16_t)GetHexValue(found, found);
		found++;
		uint32_t ofs = GetHexValue(found, found);
		found++;
		uint32_t num = GetHexValue(found, found);
		found++;
		SaveMemoryBin(seg, ofs, num);
		return true;
	}

	if (command == "IV") { // Insert variable
		auto seg = (uint16_t)GetHexValue(found, found);
		found++;
		uint32_t ofs = GetHexValue(found, found); // Do not truncate; IV must support 32-bit addresses like SV/LV.
		found++;
		char name[16];
		for (int i = 0; i < 16; i++) {
			if (found[i] && (found[i] != ' ')) {
				name[i] = found[i];
			} else {
				name[i] = 0;
				break;
			}
		}
		name[15] = 0;

		if (!name[0]) {
			return false;
		}
		DEBUG_ShowMsg("DEBUG: Created debug var %s at %04X:%08X\n", name, seg, ofs);
		CDebugVar::InsertVariable(name, seg, ofs);
		return true;
	}

	if (command == "SV") { // Save variables
		char name[13];
		for (int i = 0; i < 12; i++) {
			if (found[i] && (found[i] != ' ')) {
				name[i] = found[i];
			} else {
				name[i] = 0;
				break;
			}
		}
		name[12] = 0;
		if (!name[0]) {
			return false;
		}
		DEBUG_ShowMsg("DEBUG: Variable list save (%s) : %s.\n",
		              name,
		              (CDebugVar::SaveVars(name) ? "ok" : "failure"));
		return true;
	}

	if (command == "LV") { // load variables
		char name[13];
		for (int i = 0; i < 12; i++) {
			if (found[i] && (found[i] != ' ')) {
				name[i] = found[i];
			} else {
				name[i] = 0;
				break;
			}
		}
		name[12] = 0;
		if (!name[0]) {
			return false;
		}
		DEBUG_ShowMsg("DEBUG: Variable list load (%s) : %s.\n",
		              name,
		              (CDebugVar::LoadVars(name) ? "ok" : "failure"));
		return true;
	}

	if (command == "ADDLOG") {
		if (found && *found) {
			DEBUG_ShowMsg("NOTICE: %s\n", found);
		}
		return true;
	}

	if (command == "SR") { // Set register value
		DEBUG_ShowMsg("DEBUG: Set Register %s.\n",
		              (ChangeRegister(found) ? "success" : "failure"));
		return true;
	}

	if (command == "SM") { // Set memory with following values
		auto seg = (uint16_t)GetHexValue(found, found);
		found++;
		uint32_t ofs = GetHexValue(found, found);
		found++;
		uint16_t count = 0;
		while (*found) {
			while (*found == ' ') {
				found++;
			}
			if (*found) {
				auto value = (uint8_t)GetHexValue(found, found);
				if (*found) {
					found++;
				}
				mem_writeb_checked(GetAddress(seg, ofs + count),
				                   value);
				count++;
			}
		}
		DEBUG_ShowMsg("DEBUG: Memory changed.\n");
		return true;
	}

	if (command == "BP") { // Add new breakpoint
		auto seg = (uint16_t)GetHexValue(found, found);
		found++; // skip ":"
		uint32_t ofs = GetHexValue(found, found);
		CBreakpoint::AddBreakpoint(seg, ofs, false);
		DEBUG_ShowMsg("DEBUG: Set breakpoint at %04X:%04X\n", seg, ofs);
		return true;
	}

#if C_HEAVY_DEBUGGER

	if (command == "BPM") { // Add new breakpoint
		auto seg = (uint16_t)GetHexValue(found, found);
		found++; // skip ":"
		uint32_t ofs = GetHexValue(found, found);
		CBreakpoint::AddMemBreakpoint(seg, ofs);
		DEBUG_ShowMsg("DEBUG: Set memory breakpoint at %04X:%04X\n", seg, ofs);
		return true;
	}

	if (command == "BPMR") { // Add new breakpoint
		auto seg = (uint16_t)GetHexValue(found, found);
		found++; // skip ":"
		uint32_t ofs    = GetHexValue(found, found);
		CBreakpoint* bp = CBreakpoint::AddMemBreakpoint(seg, ofs);
		bp->SetType(BKPNT_MEMORY_READ);
		bp->FlagMemoryAsUnread();
		DEBUG_ShowMsg("DEBUG: Set memory read breakpoint at %04X:%04X\n",
		              seg,
		              ofs);
		return true;
	}

	if (command == "BPPM") { // Add new breakpoint
		auto seg = (uint16_t)GetHexValue(found, found);
		found++; // skip ":"
		uint32_t ofs    = GetHexValue(found, found);
		CBreakpoint* bp = CBreakpoint::AddMemBreakpoint(seg, ofs);
		if (bp) {
			bp->SetType(BKPNT_MEMORY_PROT);
			DEBUG_ShowMsg("DEBUG: Set prot-mode memory breakpoint at %04X:%08X\n",
			              seg,
			              ofs);
		}
		return true;
	}

	if (command == "BPLM") { // Add new breakpoint
		uint32_t ofs    = GetHexValue(found, found);
		CBreakpoint* bp = CBreakpoint::AddMemBreakpoint(0, ofs);
		if (bp) {
			bp->SetType(BKPNT_MEMORY_LINEAR);
		}
		DEBUG_ShowMsg("DEBUG: Set linear memory breakpoint at %08X\n", ofs);
		return true;
	}

#endif

	if (command == "BPINT") { // Add Interrupt Breakpoint
		auto intNr = (uint8_t)GetHexValue(found, found);
		bool all   = !(*found);
		auto valAH = (uint8_t)GetHexValue(found, found);
		if ((valAH == 0x00) && (*found == '*' || all)) {
			CBreakpoint::AddIntBreakpoint(intNr, BPINT_ALL, BPINT_ALL, false);
			DEBUG_ShowMsg("DEBUG: Set interrupt breakpoint at INT %02X\n",
			              intNr);
		} else {
			all        = !(*found);
			auto valAL = (uint8_t)GetHexValue(found, found);
			if ((valAL == 0x00) && (*found == '*' || all)) {
				CBreakpoint::AddIntBreakpoint(intNr,
				                              valAH,
				                              BPINT_ALL,
				                              false);
				DEBUG_ShowMsg("DEBUG: Set interrupt breakpoint at INT %02X AH=%02X\n",
				              intNr,
				              valAH);
			} else {
				CBreakpoint::AddIntBreakpoint(intNr, valAH, valAL, false);
				DEBUG_ShowMsg("DEBUG: Set interrupt breakpoint at INT %02X AH=%02X AL=%02X\n",
				              intNr,
				              valAH,
				              valAL);
			}
		}
		return true;
	}

	if (command == "BPLIST") {
		DEBUG_ShowMsg("Breakpoint list:\n");
		DEBUG_ShowMsg("-------------------------------------------------------------------------\n");
		CBreakpoint::ShowList();
		return true;
	}

	if (command == "BPDEL") { // Delete Breakpoints
		auto bpNr = (uint8_t)GetHexValue(found, found);
		if ((bpNr == 0x00) && (*found == '*')) { // Delete all
			CBreakpoint::DeleteAll();
			DEBUG_ShowMsg("DEBUG: Breakpoints deleted.\n");
		} else {
			// delete single breakpoint
			DEBUG_ShowMsg("DEBUG: Breakpoint deletion %s.\n",
			              (CBreakpoint::DeleteByIndex(bpNr) ? "success"
			                                                : "failure"));
		}
		return true;
	}

	if (command == "C") { // Set code overview
		auto codeSeg = (uint16_t)GetHexValue(found, found);
		found++;
		uint32_t codeOfs = GetHexValue(found, found);
		DEBUG_ShowMsg("DEBUG: Set code overview to %04X:%04X\n", codeSeg, codeOfs);
		codeViewData.useCS     = codeSeg;
		codeViewData.useEIP    = codeOfs;
		codeViewData.cursorPos = 0;
		return true;
	}

	if (command == "D") { // Set data overview
		dataSeg = (uint16_t)GetHexValue(found, found);
		found++;
		dataOfs = GetHexValue(found, found);
		DEBUG_ShowMsg("DEBUG: Set data overview to %04X:%04X\n", dataSeg, dataOfs);
		return true;
	}

#if C_HEAVY_DEBUGGER

	if (command == "LOG") { // Create Cpu normal log file
		cpuLogType = 1;
		command    = "logcode";
	}

	if (command == "LOGS") { // Create Cpu short log file
		cpuLogType = 0;
		command    = "logcode";
	}

	if (command == "LOGL") { // Create Cpu long log file
		cpuLogType = 2;
		command    = "logcode";
	}

	if (command == "LOGC") { // Create Cpu coverage log file
		cpuLogType = 3;
		command    = "logcode";
	}

	if (command == "logcode") { // Shared code between all logs
		DEBUG_ShowMsg("DEBUG: Starting log\n");
		const std_fs::path log_cpu_txt = "LOGCPU.TXT";
		cpuLogFile.open(log_cpu_txt.string());
		if (!cpuLogFile.is_open()) {
			DEBUG_ShowMsg("DEBUG: Logfile couldn't be created.\n");
			return false;
		}
		DEBUG_ShowMsg("DEBUG: Logfile '%s' created.\n",
		              std_fs::absolute(log_cpu_txt).string().c_str());
		// Initialize log object
		cpuLogFile << std::hex << std::noshowbase << std::setfill('0')
		           << std::uppercase;
		cpuLog        = true;
		cpuLogCounter = GetHexValue(found, found);

		debugging = false;
		CBreakpoint::ActivateBreakpointsExceptAt(SegPhys(cs) + reg_eip);
		DOSBOX_SetNormalLoop();
		return true;
	}

#endif

	if (command == "INTT") { // trace int.
		auto intNr = (uint8_t)GetHexValue(found, found);
		DEBUG_ShowMsg("DEBUG: Tracing INT %02X\n", intNr);
		CPU_HW_Interrupt(intNr);
		SetCodeWinStart();
		return true;
	}

	if (command == "INT") { // start int.
		auto intNr = (uint8_t)GetHexValue(found, found);
		DEBUG_ShowMsg("DEBUG: Starting INT %02X\n", intNr);
		CBreakpoint::AddBreakpoint(SegValue(cs), reg_eip, true);
		CBreakpoint::ActivateBreakpointsExceptAt(SegPhys(cs) + reg_eip - 1);
		debugging = false;
		DrawCode();
		DOSBOX_SetNormalLoop();
		CPU_HW_Interrupt(intNr);
		return true;
	}

	if (command == "SELINFO") {
		while (found[0] == ' ') {
			found++;
		}
		char out1[200], out2[200];
		GetDescriptorInfo(found, out1, out2);
		DEBUG_ShowMsg("SelectorInfo %s:\n%s\n%s\n", found, out1, out2);
		return true;
	}

	if (command == "DOS") {
		stream >> command;
		if (command == "MCBS") {
			LogMCBS();
		}
		return true;
	}

	if (command == "GDT") {
		LogGDT();
		return true;
	}

	if (command == "LDT") {
		LogLDT();
		return true;
	}

	if (command == "IDT") {
		LogIDT();
		return true;
	}

	if (command == "PAGING") {
		LogPages(found);
		return true;
	}

	if (command == "CPU") {
		LogCPUInfo();
		return true;
	}

	if (command == "INTVEC") {
		if (found[0] != 0) {
			OutputVecTable(found);
			return true;
		}
	}

	if (command == "INTHAND") {
		if (found[0] != 0) {
			auto intNr = (uint8_t)GetHexValue(found, found);
			DEBUG_ShowMsg("DEBUG: Set code overview to interrupt handler %X\n",
			              intNr);
			codeViewData.useCS     = mem_readw(intNr * 4 + 2);
			codeViewData.useEIP    = mem_readw(intNr * 4);
			codeViewData.cursorPos = 0;
			return true;
		}
	}

	if (command == "EXTEND") { // Toggle additional data.
		showExtend = !showExtend;
		return true;
	}

	if (command == "TIMERIRQ") { // Start a timer irq
		DEBUG_RaiseTimerIrq();
		DEBUG_ShowMsg("Debug: Timer Int started.\n");
		return true;
	}

#if C_HEAVY_DEBUGGER
	if (command == "HEAVYLOG") { // Create Cpu log file
		logHeavy = !logHeavy;
		DEBUG_ShowMsg("DEBUG: Heavy cpu logging %s.\n",
		              logHeavy ? "on" : "off");
		return true;
	}

	if (command == "ZEROPROTECT") { // toggle zero protection
		zeroProtect = !zeroProtect;
		DEBUG_ShowMsg("DEBUG: Zero code execution protection %s.\n",
		              zeroProtect ? "on" : "off");
		return true;
	}

#endif
	if (command == "HELP" || command == "?") {
		DEBUG_ShowMsg("Debugger commands (enter all values in hex or as register):\n");
		DEBUG_ShowMsg("Commands------------------------------------------------\n");
		DEBUG_ShowMsg("BP     [segment]:[offset] - Set breakpoint.\n");
		DEBUG_ShowMsg("BPINT  [intNr] *          - Set interrupt breakpoint.\n");
		DEBUG_ShowMsg("BPINT  [intNr] [ah] *     - Set interrupt breakpoint with ah.\n");
		DEBUG_ShowMsg("BPINT  [intNr] [ah] [al]  - Set interrupt breakpoint with ah and al.\n");
#if C_HEAVY_DEBUGGER
		DEBUG_ShowMsg("BPM    [segment]:[offset] - Set memory breakpoint (memory change).\n");
		DEBUG_ShowMsg("BPMR   [segment]:[offset] - Set memory breakpoint (memory read).\n");
		DEBUG_ShowMsg("BPPM   [selector]:[offset]- Set pmode-memory breakpoint (memory change).\n");
		DEBUG_ShowMsg("BPLM   [linear address]   - Set linear memory breakpoint (memory change).\n");
#endif
		DEBUG_ShowMsg("BPLIST                    - List breakpoints.\n");
		DEBUG_ShowMsg("BPDEL  [bpNr] / *         - Delete breakpoint nr / all.\n");
		DEBUG_ShowMsg("C / D  [segment]:[offset] - Set code / data view address.\n");
		DEBUG_ShowMsg("DOS MCBS                  - Show Memory Control Block chain.\n");
		DEBUG_ShowMsg("INT [nr] / INTT [nr]      - Execute / Trace into interrupt.\n");
#if C_HEAVY_DEBUGGER
		DEBUG_ShowMsg("LOG [num]                 - Write cpu log file.\n");
		DEBUG_ShowMsg("LOGS/LOGL/LOGC [num]      - Write short/long/cs:ip-only cpu log file.\n");
		DEBUG_ShowMsg("HEAVYLOG                  - Enable/Disable automatic cpu log when DOSBox exits.\n");
		DEBUG_ShowMsg("ZEROPROTECT               - Enable/Disable zero code execution detection.\n");
#endif
		DEBUG_ShowMsg("SR [reg] [value]          - Set register value.\n");
		DEBUG_ShowMsg("SM [seg]:[off] [val] [.]..- Set memory with following values.\n");

		DEBUG_ShowMsg("IV [seg]:[off] [name]     - Create var name for memory address.\n");
		DEBUG_ShowMsg("SV [filename]             - Save var list in file.\n");
		DEBUG_ShowMsg("LV [filename]             - Load var list from file.\n");

		DEBUG_ShowMsg("ADDLOG [message]          - Add message to the log file.\n");

		DEBUG_ShowMsg("MEMDUMP [seg]:[off] [len] - Write memory to file memdump.txt.\n");
		DEBUG_ShowMsg("MEMDUMPBIN [s]:[o] [len]  - Write memory to file memdump.bin.\n");
		DEBUG_ShowMsg("SELINFO [segName]         - Show selector info.\n");

		DEBUG_ShowMsg("INTVEC [filename]         - Writes interrupt vector table to file.\n");
		DEBUG_ShowMsg("INTHAND [intNum]          - Set code view to interrupt handler.\n");

		DEBUG_ShowMsg("CPU                       - Display CPU status information.\n");
		DEBUG_ShowMsg("GDT                       - Lists descriptors of the GDT.\n");
		DEBUG_ShowMsg("LDT                       - Lists descriptors of the LDT.\n");
		DEBUG_ShowMsg("IDT                       - Lists descriptors of the IDT.\n");
		DEBUG_ShowMsg("PAGING [page]             - Display content of page table.\n");
		DEBUG_ShowMsg("EXTEND                    - Toggle additional info.\n");
		DEBUG_ShowMsg("TIMERIRQ                  - Run the system timer.\n");

		DEBUG_ShowMsg("HELP                      - Help\n");
		DEBUG_ShowMsg("Keys------------------------------------------------\n");
		DEBUG_ShowMsg("F3/F6                     - Previous command in history.\n");
		DEBUG_ShowMsg("F4/F7                     - Next command in history.\n");
		DEBUG_ShowMsg("F5                        - Run.\n");
		DEBUG_ShowMsg("F8                        - Toggle printable characters.\n");
		DEBUG_ShowMsg("F9                        - Set/Remove breakpoint.\n");
		DEBUG_ShowMsg("F10/F11                   - Step over / trace into instruction.\n");
		DEBUG_ShowMsg("ALT + D/E/S/X/B           - Set data view to DS:SI/ES:DI/SS:SP/DS:DX/ES:BX.\n");
		DEBUG_ShowMsg("Escape                    - Clear input line.");
		DEBUG_ShowMsg("Up/Down                   - Move code view cursor.\n");
		DEBUG_ShowMsg("Page Up/Down              - Scroll data view.\n");
		DEBUG_ShowMsg("Home/End                  - Scroll log messages.\n");

		return true;
	}
	return false;
}

char* AnalyzeInstruction(char* inst, bool saveSelector)
{
	static char result[256];

	char instu[256];
	char prefix[3];
	uint16_t seg;

	strcpy(instu, inst);
	upcase(instu);

	result[0] = 0;
	char* pos = strchr(instu, '[');
	if (pos) {
		// Segment prefix ?
		if (*(pos - 1) == ':') {
			char* segpos = pos - 3;
			prefix[0]    = tolower(*segpos);
			prefix[1]    = tolower(*(segpos + 1));
			prefix[2]    = 0;
			seg          = (uint16_t)GetHexValue(segpos, segpos);
		} else {
			if (strstr(pos, "SP") || strstr(pos, "BP")) {
				seg = SegValue(ss);
				strcpy(prefix, "ss");
			} else {
				seg = SegValue(ds);
				strcpy(prefix, "ds");
			}
		}

		pos++;
		uint32_t adr = GetHexValue(pos, pos);
		while (*pos != ']') {
			if (*pos == '+') {
				pos++;
				adr += GetHexValue(pos, pos);
			} else if (*pos == '-') {
				pos++;
				adr -= GetHexValue(pos, pos);
			} else {
				pos++;
			}
		}
		uint32_t address = GetAddress(seg, adr);
		// Drawn every frame while stopped and written to the CPU log
		// while running, so the operand is read without faulting. A
		// word at the end of a present page may reach into one that
		// is not.
		std::optional<uint32_t> val = {};
		char value_digits           = '2';
		switch (DasmLastOperandSize()) {
		case 8:
			val          = GuestMemory::ReadByte(address);
			value_digits = '2';
			break;
		case 16:
			val          = GuestMemory::ReadWord(address);
			value_digits = '4';
			break;
		case 32:
			val          = GuestMemory::ReadDword(address);
			value_digits = '8';
			break;
		}
		if (val) {
			static char outmask[] = "%s:[%04X]=%02X";

			if (cpu.pmode) {
				outmask[6] = '8';
			}
			outmask[12] = value_digits;
			sprintf(result, outmask, prefix, adr, *val);
		} else {
			sprintf(result, "[illegal]");
		}
		// Variable found ?
		CDebugVar* var = CDebugVar::FindVar(address);
		if (var) {
			// Replace occurrence
			char* pos1 = strchr(inst, '[');
			char* pos2 = strchr(inst, ']');
			if (pos1 && pos2) {
				char temp[256];
				strcpy(temp, pos2); // save end
				pos1++;
				*pos1 = 0;                    // cut after '['
				strcat(inst, var->GetName()); // add var name
				strcat(inst, temp);           // add end
			}
		}
		// show descriptor info, if available
		if ((cpu.pmode) && saveSelector) {
			strcpy(curSelectorName, prefix);
		}
	}
	// If it is a callback add additional info
	pos = strstr(inst, "callback");
	if (pos) {
		pos += 9;
		Bitu nr           = GetHexValue(pos, pos);
		const char* descr = CALLBACK_GetDescription(nr);
		if (descr) {
			strcat(inst, "  (");
			strcat(inst, descr);
			strcat(inst, ")");
		}
	}
	// Must be a jump
	if (instu[0] == 'J') {
		bool jmp = false;
		switch (instu[1]) {
		case 'A': {
			jmp = (get_CF() ? false : true) &&
			      (get_ZF() ? false : true); // JA
		} break;
		case 'B': {
			if (instu[2] == 'E') {
				jmp = (get_CF() ? true : false) ||
				      (get_ZF() ? true : false); // JBE
			} else {
				jmp = get_CF() ? true : false; // JB
			}
		} break;
		case 'C': {
			if (instu[2] == 'X') {
				jmp = reg_cx == 0; // JCXZ
			} else {
				jmp = get_CF() ? true : false; // JC
			}
		} break;
		case 'E': {
			jmp = get_ZF() ? true : false; // JE
		} break;
		case 'G': {
			if (instu[2] == 'E') {
				jmp = (get_SF() ? true : false) ==
				      (get_OF() ? true : false); // JGE
			} else {
				jmp = (get_ZF() ? false : true) &&
				      ((get_SF() ? true : false) ==
				       (get_OF() ? true : false)); // JG
			}
		} break;
		case 'L': {
			if (instu[2] == 'E') {
				jmp = (get_ZF() ? true : false) ||
				      ((get_SF() ? true : false) !=
				       (get_OF() ? true : false)); // JLE
			} else {
				jmp = (get_SF() ? true : false) !=
				      (get_OF() ? true : false); // JL
			}
		} break;
		case 'M': {
			jmp = true; // JMP
		} break;
		case 'N': {
			switch (instu[2]) {
			case 'B':
			case 'C': {
				jmp = get_CF() ? false : true; // JNB / JNC
			} break;
			case 'E': {
				jmp = get_ZF() ? false : true; // JNE
			} break;
			case 'O': {
				jmp = get_OF() ? false : true; // JNO
			} break;
			case 'P': {
				jmp = get_PF() ? false : true; // JNP
			} break;
			case 'S': {
				jmp = get_SF() ? false : true; // JNS
			} break;
			case 'Z': {
				jmp = get_ZF() ? false : true; // JNZ
			} break;
			}
		} break;
		case 'O': {
			jmp = get_OF() ? true : false; // JO
		} break;
		case 'P': {
			if (instu[2] == 'O') {
				jmp = get_PF() ? false : true; // JPO
			} else {
				jmp = get_SF() ? true : false; // JP / JPE
			}
		} break;
		case 'S': {
			jmp = get_SF() ? true : false; // JS
		} break;
		case 'Z': {
			jmp = get_ZF() ? true : false; // JZ
		} break;
		}
		if (jmp) {
			pos = strchr(instu, '$');
			if (pos) {
				pos = strchr(instu, '+');
				if (pos) {
					strcpy(result, "(down)");
				} else {
					strcpy(result, "(up)");
				}
			}
		} else {
			sprintf(result, "(no jmp)");
		}
	}
	return result;
}

// Runs the instruction at CS:EIP and nothing else, whatever core is
// configured. For one cycle a dynamic core still runs the whole translated
// block CS:EIP is in: a step would go too far, and the instruction a resume
// runs with every breakpoint disarmed would take the rest of its block
// along, past the breakpoints in it. The dynamic cores hand the single
// instructions they cannot translate to the normal core the same way.
static Bits RunOneInstruction()
{
	CPU_Cycles = 1;
#if C_DYNAMIC_X86
	if (cpudecoder == &CPU_Core_Dyn_X86_Run) {
		return CPU_Core_Normal_Run();
	}
#endif
#if C_DYNREC
	if (cpudecoder == &CPU_Core_Dynrec_Run) {
		return CPU_Core_Normal_Run();
	}
#endif
	return (*cpudecoder)();
}

int32_t DEBUG_Run(int32_t amount, bool quickexit)
{
	skipFirstInstruction = true;
	CPU_Cycles           = amount;
	int32_t ret = (amount == 1) ? RunOneInstruction() : (*cpudecoder)();
	if (quickexit) {
		SetCodeWinStart();
	} else {
		// ensure all breakpoints are activated
		CBreakpoint::ActivateBreakpoints();

		const auto graphics_window = GFX_GetWindow();
		SDL_RaiseWindow(graphics_window);

		DOSBOX_SetNormalLoop();
	}
	return ret;
}

// What a headless client (the automation API) asked the paused debugger to
// do next. The entry points below only record it. DEBUG_Loop carries it out
// after the Bridge pump, the same way it acts on a key press: the
// instruction to run may be a DOS or BIOS callback whose handler runs guest
// code in a nested machine loop, and that loop pumps the Bridge again,
// which cannot work from inside a Bridge command.
struct RunRequest {
	enum class Kind { None, Resume, Step };
	Kind kind     = Kind::None;
	int32_t steps = 0;
};
static RunRequest run_request = {};

static bool CanAcceptRunRequest()
{
	return debugging && run_request.kind == RunRequest::Kind::None;
}

// The guest counts as running from here on, although its first instruction
// only executes once DEBUG_Loop gets to the request.
static void RequestResume()
{
	debugging        = false;
	run_request.kind = RunRequest::Kind::Resume;
}

bool DEBUG_Resume(void)
{
	if (!CanAcceptRunRequest()) {
		return false;
	}
	RequestResume();
	return true;
}

bool DEBUG_SingleStep(int32_t count)
{
	if (!CanAcceptRunRequest() || count < 1 || count > DEBUG_MaxStepCount) {
		return false;
	}
	run_request.kind  = RunRequest::Kind::Step;
	run_request.steps = count;
	return true;
}

// See DEBUG_StepOver's declaration (debugger.h) for the caller-facing
// contract. Same as the F10 key handler (DEBUG_CheckKeys below):
// StepOver() plants the one-shot breakpoint past the call/int/loop/rep,
// then the guest is resumed and runs until that breakpoint (or any other)
// is hit and reported through debugCallback -> DEBUG_EnableDebugger.
bool DEBUG_StepOver()
{
	if (!CanAcceptRunRequest()) {
		return false;
	}
	if (!StepOver()) {
		return false;
	}
	RequestResume();
	return true;
}

bool DEBUG_CanBreakAt(const uint16_t seg, const uint32_t off)
{
	const auto address = DEBUG_ResolveAddress(seg, off);
#if C_HEAVY_DEBUGGER
	return address.has_value();
#else
	return address && !IsUnpatchableCode(*address);
#endif
}

bool DEBUG_RunToAddress(const uint16_t seg, const uint32_t off)
{
	if (!CanAcceptRunRequest() || !DEBUG_CanBreakAt(seg, off)) {
		return false;
	}
	PlantTransientBreakpoint(seg, off);
	RequestResume();
	return true;
}

bool DEBUG_StepOut()
{
	if (!CanAcceptRunRequest()) {
		return false;
	}
	// Only need the caller's frame (index 1) - DEBUG_Backtrace(2) is the
	// cheapest call that can produce it.
	const auto backtrace = DEBUG_Backtrace(2);
	if (backtrace.frames.size() < 2 || !backtrace.frames[1].high_confidence) {
		return false;
	}
	const auto& caller = backtrace.frames[1];
	return DEBUG_RunToAddress(caller.segment, caller.offset);
}

static bool IsBreakpointLimitReached()
{
	return CBreakpoint::CountVisible() >= DEBUG_MaxBreakpoints;
}

// While paused nothing is armed (see PublishStop) and the resume arms the
// new breakpoint with the rest. While the guest runs it is armed here.
// This is called from a Bridge command, between two slices of the core, so
// no instruction is in flight. The 0xCC goes through the page handler like
// any guest write, which is what makes a dynamic core drop its translation
// of the patched code, same as when a resume arms.
static DebugBreakpointInfo FinishAddedBreakpoint(CBreakpoint* bp)
{
	if (!debugging) {
		bp->Activate(true);
	}
	// New breakpoints go to the front of the list
	return ToDebugBreakpointInfo(bp, 0);
}

std::optional<DebugBreakpointInfo> DEBUG_AddExecuteBreakpoint(
        uint16_t seg, uint32_t off, bool once, int32_t ignore_count,
        const DebugBreakpointCondition& condition)
{
	if (IsBreakpointLimitReached()) {
		return std::nullopt;
	}
	return FinishAddedBreakpoint(
	        CBreakpoint::AddBreakpoint(seg, off, once, ignore_count, condition));
}

std::optional<DebugBreakpointInfo> DEBUG_AddIntBreakpoint(
        uint8_t int_num, uint16_t ah, uint16_t al, bool once,
        int32_t ignore_count, const DebugBreakpointCondition& condition)
{
	if (IsBreakpointLimitReached()) {
		return std::nullopt;
	}
	return FinishAddedBreakpoint(CBreakpoint::AddIntBreakpoint(
	        int_num, ah, al, once, ignore_count, condition));
}

std::optional<DebugBreakpointInfo> DEBUG_AddMemBreakpoint(
        uint16_t seg, uint32_t off, bool once, int32_t ignore_count,
        const DebugBreakpointCondition& condition, DebugMemoryTrigger trigger)
{
	if (IsBreakpointLimitReached()) {
		return std::nullopt;
	}
	auto* bp = CBreakpoint::AddMemBreakpoint(seg, off, once, ignore_count, condition);
#if C_HEAVY_DEBUGGER
	if (trigger == DebugMemoryTrigger::Read) {
		bp->SetType(BKPNT_MEMORY_READ);
		bp->FlagMemoryAsUnread();
	}
#else
	(void)trigger;
#endif
	return FinishAddedBreakpoint(bp);
}

bool DEBUG_DeleteBreakpointByIndex(uint32_t index)
{
	return CBreakpoint::DeleteByIndex(index);
}

bool DEBUG_DeleteBreakpointById(uint64_t id)
{
	return CBreakpoint::DeleteById(id);
}

void DEBUG_DeleteAllBreakpoints(void)
{
	CBreakpoint::DeleteIf(
	        [](const CBreakpoint& bp) { return !bp.IsInternal(); });
}

std::vector<DebugBreakpointInfo> DEBUG_ListBreakpoints(void)
{
	// So that `active` is what is in guest memory at this moment
	CBreakpoint::RefreshArming(CBreakpoint::Rearm::MissingPagesOnly);

	std::vector<DebugBreakpointInfo> result;
	uint32_t idx = 0;
	for (auto& bp : BPoints) {
		if (!bp->IsInternal()) {
			result.push_back(ToDebugBreakpointInfo(bp, idx++));
		}
	}
	return result;
}

uint32_t DEBUG_CheckKeys(void)
{
	Bits ret       = 0;
	bool numberrun = false;
	int key        = DBGUI_GetKey();

	if (key >= '1' && key <= '5' && safe_strlen(codeViewData.inputStr) == 0) {
		const int32_t v[] = {5, 500, 1000, 5000, 10000};

		ret = DEBUG_Run(v[key - '1'], true);

		/* Setup variables so we end up at the proper ret processing */
		numberrun = true;
		key       = KEY_NONE;
	}

	if (key != KEY_NONE || numberrun) {
		switch (ascii_to_upper(key)) {
		case 27: // escape (a bit slow): Clears line. and processes alt
		         // commands.
			key = DBGUI_GetKey();
			if (key == KEY_NONE) { // Purely escape Clear line
				ClearInputLine();
				break;
			}

			switch (ascii_to_upper(key)) {
			case 'D': // ALT - D: DS:SI
				dataSeg = SegValue(ds);
				if (cpu.pmode && !(reg_flags & FLAG_VM)) {
					dataOfs = reg_esi;
				} else {
					dataOfs = reg_si;
				}
				break;
			case 'E': // ALT - E: es:di
				dataSeg = SegValue(es);
				if (cpu.pmode && !(reg_flags & FLAG_VM)) {
					dataOfs = reg_edi;
				} else {
					dataOfs = reg_di;
				}
				break;
			case 'X': // ALT - X: ds:dx
				dataSeg = SegValue(ds);
				if (cpu.pmode && !(reg_flags & FLAG_VM)) {
					dataOfs = reg_edx;
				} else {
					dataOfs = reg_dx;
				}
				break;
			case 'B': // ALT -B: es:bx
				dataSeg = SegValue(es);
				if (cpu.pmode && !(reg_flags & FLAG_VM)) {
					dataOfs = reg_ebx;
				} else {
					dataOfs = reg_bx;
				}
				break;
			case 'S': // ALT - S: ss:sp
				dataSeg = SegValue(ss);
				if (cpu.pmode && !(reg_flags & FLAG_VM)) {
					dataOfs = reg_esp;
				} else {
					dataOfs = reg_sp;
				}
				break;
			default: break;
			}
			break;
		case DBGUI_KEY_PPAGE: dataOfs -= 16; break;
		case DBGUI_KEY_NPAGE: dataOfs += 16; break;

		case DBGUI_KEY_DOWN: // down
			if (codeViewData.cursorPos < dbg.rows_code - 2) {
				codeViewData.cursorPos++;
			} else {
				codeViewData.useEIP += codeViewData.firstInstSize;
			}
			break;
		case DBGUI_KEY_UP: // up
			if (codeViewData.cursorPos > 0) {
				codeViewData.cursorPos--;
			} else {
				Bitu bytes = 0;
				char dline[200];
				Bitu size       = 0;
				uint32_t newEIP = codeViewData.useEIP - 1;
				if (codeViewData.useEIP) {
					for (; bytes < 10; bytes++) {
						PhysPt start = GetAddress(
						        codeViewData.useCS, newEIP);
						size = DasmI386(dline,
						                sizeof(dline),
						                start,
						                newEIP,
						                cpu.code.big);
						if (codeViewData.useEIP ==
						    newEIP + size) {
							break;
						}
						newEIP--;
					}
					if (bytes >= 10) {
						newEIP = codeViewData.useEIP - 1;
					}
				}
				codeViewData.useEIP = newEIP;
			}
			break;
		case DBGUI_KEY_HOME: // Home: scroll log page up
			DEBUG_RefreshPage(-1);
			break;
		case DBGUI_KEY_END: // End: scroll log page down
			DEBUG_RefreshPage(1);
			break;
		case DBGUI_KEY_IC: // Insert: toggle insert/overwrite
			codeViewData.ovrMode = !codeViewData.ovrMode;
			break;
		case DBGUI_KEY_LEFT: // move to the left in command line
			if (codeViewData.inputPos > 0) {
				codeViewData.inputPos--;
			}
			break;
		case DBGUI_KEY_RIGHT: // move to the right in command line
			if (codeViewData.inputStr[codeViewData.inputPos]) {
				codeViewData.inputPos++;
			}
			break;
		case DBGUI_KEY_F(6): // previous command (f1-f4 generate rubbish
		                     // at my place)
		case DBGUI_KEY_F(3): // previous command
			if (histBuffPos == histBuff.begin()) {
				break;
			}
			if (histBuffPos == histBuff.end()) {
				// copy inputStr to suspInputStr so we can
				// restore it
				safe_strcpy(codeViewData.suspInputStr,
				            codeViewData.inputStr);
			}
			safe_strcpy(codeViewData.inputStr, (--histBuffPos)->c_str());
			codeViewData.inputPos = safe_strlen(codeViewData.inputStr);
			break;
		case DBGUI_KEY_F(7): // next command (f1-f4 generate rubbish at
		                     // my place)
		case DBGUI_KEY_F(4): // next command
			if (histBuffPos == histBuff.end()) {
				break;
			}
			if (++histBuffPos != histBuff.end()) {
				safe_strcpy(codeViewData.inputStr,
				            histBuffPos->c_str());
			} else {
				// copy suspInputStr back into inputStr
				safe_strcpy(codeViewData.inputStr,
				            codeViewData.suspInputStr);
			}
			codeViewData.inputPos = safe_strlen(codeViewData.inputStr);
			break;
		case DBGUI_KEY_F(5): // Run Program
			debugging = false;
			// Redraw screen to show "(Running)" before entering normal loop
			DBGUI_NewFrame();
			DEBUG_DrawScreen();
			DBGUI_Render();
			ret = DEBUG_Run(1, false);
			break;
		case DBGUI_KEY_F(8): // Toggle printable characters
			showPrintable = !showPrintable;
			break;
		case DBGUI_KEY_F(9): // Set/Remove Breakpoint
			if (CBreakpoint::IsBreakpoint(codeViewData.cursorSeg,
			                              codeViewData.cursorOfs)) {
				if (CBreakpoint::DeleteBreakpoint(codeViewData.cursorSeg,
				                                  codeViewData.cursorOfs)) {
					DEBUG_ShowMsg("DEBUG: Breakpoint deletion success.\n");
				} else {
					DEBUG_ShowMsg("DEBUG: Failed to delete breakpoint.\n");
				}
			} else {
				CBreakpoint::AddBreakpoint(codeViewData.cursorSeg,
				                           codeViewData.cursorOfs,
				                           false);
				DEBUG_ShowMsg("DEBUG: Set breakpoint at %04X:%04X\n",
				              codeViewData.cursorSeg,
				              codeViewData.cursorOfs);
			}
			break;
		case DBGUI_KEY_F(10): // Step over inst
			if (StepOver()) {
				ret = DEBUG_Run(1, false);
				break;
			}
			// If we aren't stepping over something, do a normal step.
			[[fallthrough]];
		case DBGUI_KEY_F(11): // trace into
			exitLoop = false;
			ret      = DEBUG_Run(1, true);
			break;
		case '\n': // Parse typed Command
			codeViewData.inputStr[MAXCMDLEN] = '\0';
			if (ParseCommand(codeViewData.inputStr)) {
				char* cmd = ltrim(codeViewData.inputStr);
				if (histBuff.empty() || *--histBuff.end() != cmd) {
					histBuff.emplace_back(cmd);
				}
				if (histBuff.size() > MAX_HIST_BUFFER) {
					histBuff.pop_front();
				}
				histBuffPos = histBuff.end();
				ClearInputLine();
			} else {
				codeViewData.inputPos = safe_strlen(
				        codeViewData.inputStr);
			}
			break;
		case DBGUI_KEY_BACKSPACE: // backspace
		case 0x7f: // backspace in some terminal emulators (linux)
		case 0x08: // delete
			if (codeViewData.inputPos == 0) {
				break;
			}
			codeViewData.inputPos--;
			[[fallthrough]];
		case DBGUI_KEY_DC: // delete character
			if ((codeViewData.inputPos < 0) ||
			    (codeViewData.inputPos >= MAXCMDLEN)) {
				break;
			}
			if (codeViewData.inputStr[codeViewData.inputPos] != 0) {
				codeViewData.inputStr[MAXCMDLEN] = '\0';
				for (char* p =
				             &codeViewData.inputStr[codeViewData.inputPos];
				     (*p = *(p + 1));
				     p++) {
				}
			}
			break;
		default:
			if ((key >= 32) && (key < 127)) {
				if ((codeViewData.inputPos < 0) ||
				    (codeViewData.inputPos >= MAXCMDLEN)) {
					break;
				}
				codeViewData.inputStr[MAXCMDLEN] = '\0';
				if (codeViewData.inputStr[codeViewData.inputPos] == 0) {
					codeViewData.inputStr[codeViewData.inputPos++] =
					        char(key);
					codeViewData.inputStr[codeViewData.inputPos] = '\0';
				} else if (!codeViewData.ovrMode) {
					auto len = (int)safe_strlen(
					        codeViewData.inputStr);
					if (len < MAXCMDLEN) {
						for (len++;
						     len > codeViewData.inputPos;
						     len--) {
							codeViewData.inputStr[len] =
							        codeViewData.inputStr[len - 1];
						}
						codeViewData
						        .inputStr[codeViewData.inputPos++] =
						        char(key);
					}
				} else {
					codeViewData.inputStr[codeViewData.inputPos++] =
					        char(key);
				}
			}
			break;
		}
		if (ret < 0) {
			return ret;
		}
		if (ret > 0) {
			if (ret >= CB_MAX) {
				ret = 0;
			} else {
				ret = (*Callback_Handlers[ret])();
			}
			if (ret) {
				exitLoop   = true;
				CPU_Cycles = CPU_CycleLeft = 0;
				return ret;
			}
		}
		ret = 0;
		// Drawing is now handled by the main loop
	}
	return ret;
}

// Consulted only for a genuine breakpoint hit (pending_breakpoint_hit set
// by CheckBreakpoint/CheckIntBreakpoint's match sites) - a manual pause has
// nothing to skip. hit_count is already incremented at the match site
// regardless of what this returns: it counts every time execution reached
// the breakpoint, not every time the debugger actually stopped there.
static bool ShouldSkipBreakpointHit()
{
	if (!pending_breakpoint_hit) {
		return false;
	}
	CBreakpoint* bp = CBreakpoint::FindById(pending_breakpoint_hit->id);
	if (!bp) {
		// Most likely a once-only breakpoint that already deleted
		// itself as part of its own match-site bookkeeping (see
		// CheckBreakpoint/CheckIntBreakpoint) - once-only breakpoints
		// always stop on their first and only match, so there's
		// nothing here to consult even if one somehow carried a
		// condition or ignore_count (rejected at validation time,
		// see DebugAddBreakpointCommand::Post).
		return false;
	}
	if (!bp->EvaluateCondition()) {
		return true;
	}
	return bp->ConsumeIgnore();
}

// Runs exactly the instruction at CS:EIP. Every breakpoint is disarmed
// first: an execute breakpoint planted there would run its own 0xCC and
// match again instead of the original byte, and an `int n` would match its
// interrupt breakpoint again instead of reaching the handler. Whoever
// calls this decides what gets armed afterwards.
static Bits RunCurrentInstruction()
{
	CBreakpoint::DeactivateBreakpoints();
#if C_HEAVY_DEBUGGER
	// A read watch has nothing to match on this instruction. It only
	// notes reads, for the check ahead of the next one, and disarmed it
	// would miss a read by the instruction the guest is resumed on.
	CBreakpoint::ActivateReadWatches();
#endif
	skipFirstInstruction = true;
	// A skipped breakpoint hit gets here in the middle of a time slice;
	// the rest of it goes back to the tick instead of being dropped.
	CPU_CycleLeft += CPU_Cycles;
	return RunOneInstruction();
}

// Acts on a core's return value the way normal_loop (dosbox.cpp) does: a
// positive value is a callback to run, e.g. the DOS or BIOS handler behind
// the callback opcode that was just executed. A non-zero result means the
// machine loop that ran the core has to return it (CBRET_STOP ending a
// nested DOSBOX_RunMachine, or a core asking to leave).
static Bitu DispatchCoreReturn(const Bits ret)
{
	if (ret < 0) {
		return 1;
	}
	if (ret == 0 || ret >= CB_MAX) {
		return 0;
	}
	return (*Callback_Handlers[ret])();
}

// A loop function that hands a non-zero result to DOSBOX_RunMachine may be
// running nested inside a callback that an outer normal_loop dispatched.
// That outer loop has to return too, to pick up whichever loop is current
// now, and must not run the rest of its time slice before it does. Same as
// the tail of DEBUG_CheckKeys.
static void LeaveOuterLoop()
{
	exitLoop   = true;
	CPU_Cycles = CPU_CycleLeft = 0;
}

// Leaves the debugger: the current instruction runs once with its original
// byte, then every breakpoint is armed, including one at the address just
// left, and the normal loop takes over.
static Bitu ResumeGuest()
{
	debugging      = false;
	const Bits ret = RunCurrentInstruction();
	CBreakpoint::ActivateBreakpoints();
	DOSBOX_SetNormalLoop();

	const Bitu result = DispatchCoreReturn(ret);
	if (result) {
		LeaveOuterLoop();
	}
	return result;
}

// Set while a step's callback handler runs. If that handler runs guest
// code in a nested machine loop, the debugger stops in there, and the
// nested DEBUG_Loop reports the step and clears this.
static bool step_in_handler = false;

// Set by a step that ended the machine loop it ran in, which is a nested
// one: a host handler started it (CALLBACK_RunRealInt and the like), puts
// CS:EIP back when the loop returns and carries on from there. Where the
// guest is after the step is only known once that handler is done or stops
// in another nested loop, and the DEBUG_Loop that runs then reports it.
static bool is_step_stop_owed = false;

// No interrupt is serviced on the side at a stop that an interrupt handler
// running out of its budget has caused (see IrqDetour).
static bool are_irq_detours_suspended = false;

// An interrupt that is pending when the debugger stops still gets serviced:
// a guest whose timer or keyboard handler never runs sees a stuck clock and
// loses keys. DEBUG_Loop lets the PIC dispatch it, plants a breakpoint of
// its own at the interrupted address and runs the handler until that is
// reached.
//
// For the automation API this is still the same stop. The handler runs
// from IrqDetourLoop, which does not pump the Bridge: no request sees the
// machine halfway through the handler, no tick is added, and nothing is
// published when it returns. An ordinary handler is done well within its
// budget. One that is not (it waits for another interrupt, or a
// multitasker switched tasks in it) must not keep the API waiting, and the
// guest is not let go either: it stays stopped where the handler has got
// to, as a new stop with the reason "irq_handler". At that stop no further
// interrupt is serviced on the side. What is pending waits for the guest
// to be stepped or resumed.
//
// The detour needs its breakpoint at the interrupted address. Where none
// can be armed (ROM, in a build that arms by patching code) the interrupt
// is not dispatched and waits for the resume as well.
struct IrqDetour {
	bool is_active                                 = false;
	int64_t cycles_left                            = 0;
	std::chrono::steady_clock::time_point deadline = {};
};
static IrqDetour irq_detour = {};

constexpr int IrqDetourSliceCycles   = 5'000;
constexpr int64_t IrqDetourMaxCycles = 2'000'000;
// Well below the Bridge's default deadline for a command
constexpr auto IrqDetourMaxDuration = std::chrono::milliseconds(50);

static void PublishStop(const char* reason,
                        const std::optional<Webserver::DebugStopBreakpoint>& breakpoint)
{
	// Whatever a run-to, step-over or step-out was aiming for, this stop
	// ends it, and so it does an interrupt detour that has not come back.
	CBreakpoint::DeleteIf([](const CBreakpoint& bp) {
		return bp.IsTransient() || bp.IsInternal();
	});
	irq_detour                = {};
	irq_return_reached        = false;
	is_step_stop_owed         = false;
	are_irq_detours_suspended = false;

	// Guest memory holds no 0xCC while stopped, so code read, patched or
	// disassembled by a client is the real code.
	CBreakpoint::DeactivateBreakpoints();
	SetCodeWinStart();
	if (WEBSERVER_IsEnabled()) {
		Webserver::PublishDebugStop(reason, debugging, breakpoint);
	}
}

// Runs up to `count` instructions and stays in the debugger. The first one
// always executes, breakpoint or not. From the second on, breakpoints are
// armed: a hit ends the burst early and is reported as a breakpoint stop
// with that instruction not yet executed, unless its condition or ignore
// count says to pass over it.
static Bitu StepGuest(const int32_t count)
{
	exitLoop               = false;
	pending_breakpoint_hit = std::nullopt;

	Bitu result       = 0;
	bool is_reporting = true;
	for (int32_t i = 0; i < count; ++i) {
		Bits ret = 0;
		if (i == 0) {
			ret = RunCurrentInstruction();
		} else {
			CBreakpoint::ActivateBreakpoints();
			skipFirstInstruction = false;
			ret                  = RunOneInstruction();

			// Set by a match, which leaves the instruction
			// unexecuted. Only filled in with the webserver on,
			// which is also the only source of step requests.
			if (pending_breakpoint_hit) {
				if (!ShouldSkipBreakpointHit()) {
					PublishStop("breakpoint",
					            pending_breakpoint_hit);
					pending_breakpoint_hit = std::nullopt;
					return 0;
				}
				pending_breakpoint_hit = std::nullopt;
				ret = RunCurrentInstruction();
			}
		}

		// Only the heavy debugger's CPU log running out gets here:
		// a breakpoint match was dealt with above. The handler is
		// DEBUG_EnableDebugger, which reports that stop itself.
		const bool is_debugger_entry = ret > 0 && static_cast<Bitu>(ret) ==
		                                                  debugCallback;

		step_in_handler = true;
		result          = DispatchCoreReturn(ret);
		is_reporting    = std::exchange(step_in_handler, false) &&
		                  !is_debugger_entry;

		// A handler that ends the current machine loop, or one that the
		// debugger was stopped in and resumed from, ends the burst.
		if (result || !is_reporting || !debugging) {
			break;
		}
	}

	if (result) {
		LeaveOuterLoop();
	}
	if (!debugging) {
		return result;
	}
	if (result) {
		is_step_stop_owed = true;
	} else if (is_reporting) {
		PublishStop("step", std::nullopt);
	}
	return result;
}

static Bitu PerformRunRequest()
{
	const auto request = std::exchange(run_request, {});
	switch (request.kind) {
	case RunRequest::Kind::Resume:
		SDL_RaiseWindow(GFX_GetWindow());
		return ResumeGuest();
	case RunRequest::Kind::Step: return StepGuest(request.steps);
	case RunRequest::Kind::None: break;
	}
	return 0;
}

static void EnterDebuggerFor(const char* reason,
                             const std::optional<Webserver::DebugStopBreakpoint>& breakpoint);

static Bitu IrqDetourLoop()
{
	if (irq_detour.cycles_left <= 0 ||
	    std::chrono::steady_clock::now() > irq_detour.deadline) {
		// Ends the detour and takes its breakpoint out
		EnterDebuggerFor("irq_handler", std::nullopt);
		are_irq_detours_suspended = true;
		return 0;
	}

	// What PIC_RunQueue does for the normal loop: a handler that turns
	// interrupts back on can be interrupted itself.
	PIC_runIRQs();

	// The slice is taken on top of the tick the guest was stopped in, so
	// the PIC's clock moves by what the handler uses and no further.
	CPU_CycleLeft += CPU_Cycles - IrqDetourSliceCycles;
	CPU_Cycles     = IrqDetourSliceCycles;
	const Bits ret = (*cpudecoder)();
	irq_detour.cycles_left -= IrqDetourSliceCycles -
	                          std::max(0, static_cast<int>(CPU_Cycles));

	const Bitu result = DispatchCoreReturn(ret);
	if (result) {
		LeaveOuterLoop();
	} else {
		// Set when a breakpoint brought the debugger back, for loops
		// that carry on after a callback. This one returns anyway.
		DEBUG_ExitLoop();
	}
	return result;
}

// Lets the PIC dispatch a pending interrupt and sets the detour up for its
// handler. False when the guest is where it was.
static bool TryStartIrqDetour()
{
	// The rest is what PIC_runIRQs itself asks before it dispatches.
	// Asked here first because the preparation below is not free, and
	// this runs on every pass of the loop.
	if (are_irq_detours_suspended || !GETFLAG(IF) || !PIC_IRQCheck ||
	    cpudecoder == &CPU_Core_Normal_Trap_Run) {
		return false;
	}
	const uint16_t seg   = SegValue(cs);
	const uint32_t off   = reg_eip;
	const PhysPt address = SegPhys(cs) + reg_eip;
#if !C_HEAVY_DEBUGGER
	// Asked first: this runs once per pass of the loop for as long as
	// the interrupt waits, and a breakpoint made only to be thrown away
	// still uses up an id.
	if (IsUnpatchableCode(address)) {
		return false;
	}
#endif
	// The way back has to be armed before the interrupt is dispatched.
	// There is no undoing a dispatch, and a handler that returns past a
	// breakpoint that is not there runs the guest on from a pause.
	auto* way_back = CBreakpoint::AddInternalBreakpoint(seg, off, address);
	way_back->Activate(true);
	if (way_back->IsActive()) {
		PIC_runIRQs();
	}
	if (SegValue(cs) == seg && reg_eip == off) {
		CBreakpoint::DeleteIf(
		        [](const CBreakpoint& bp) { return bp.IsInternal(); });
		return false;
	}
	CBreakpoint::ActivateBreakpointsExceptAt(SegPhys(cs) + reg_eip);

	irq_detour.is_active   = true;
	irq_detour.cycles_left = IrqDetourMaxCycles;
	irq_detour.deadline = std::chrono::steady_clock::now() + IrqDetourMaxDuration;
	DOSBOX_SetLoop(&IrqDetourLoop);
	return true;
}

// A breakpoint in the handler whose condition or ignore count says to pass
// over it: the trapped instruction runs and the detour goes on, with the
// way back armed again. The match had everything disarmed.
static Bitu ContinueIrqDetour()
{
	const Bits ret = RunCurrentInstruction();
	CBreakpoint::ActivateBreakpoints();

	const Bitu result = DispatchCoreReturn(ret);
	if (result) {
		LeaveOuterLoop();
	}
	return result;
}

Bitu DEBUG_Loop(void)
{
	if (step_in_handler || is_step_stop_owed) {
		step_in_handler = false;
		PublishStop("step", std::nullopt);
	}

	// The debugger runs its own loop while paused, bypassing normal_loop()
	// entirely. Without this, the automation API goes unresponsive for
	// the whole time the emulator is stopped at a breakpoint.
	if (WEBSERVER_IsEnabled()) {
		Webserver::Bridge::Instance().ProcessRequests();
		LuaReapStalledWaits();
		Webserver::EvaluateWaits(false);
	}

	// Recorded by a Bridge command, either just now or by one that ran in
	// normal_loop's pump right after a pause.
	if (run_request.kind != RunRequest::Kind::None) {
		return PerformRunRequest();
	}

	// TODO Disable sound
	GFX_PollAndHandleEvents();

	// Start a new ImGui frame
	DBGUI_NewFrame();

	// Draw debugger windows
	DEBUG_DrawScreen();

	// Render ImGui
	DBGUI_Render();

	// Interrupt started ? - then skip it
	const bool is_irq_started = TryStartIrqDetour();
	Delay(1);
	if (is_irq_started) {
		return 0;
	}
	return DEBUG_CheckKeys();
}

static bool debugger_window_enabled = true;

// Every way into the debugger ends up here: a manual pause (DEBUG_Pause
// from the webserver's DebugPauseCommand, DEBUG_Enable from the Pause
// hotkey) with no breakpoint, a breakpoint hit (DEBUG_EnableDebugger)
// with the one that matched, and an interrupt handler that did not come
// back from its detour.
static void EnterDebuggerFor(const char* reason,
                             const std::optional<Webserver::DebugStopBreakpoint>& breakpoint)
{
	// A run request that has not been carried out yet is void: whoever
	// pauses now expects the guest to stay where it is.
	run_request = {};

	// Maybe construct the debugger's UI. This can fail in headless
	// setups (e.g. no GPU device available for ImGui to render with,
	// such as under a dummy/offscreen video driver) -- that's fine, the
	// debugger's state machine and breakpoint engine below don't depend
	// on the UI, only on-screen interaction does. Every Draw*/DBGUI_*
	// call already no-ops when !DBGUI_IsInitialized().
	// Tried once. What keeps the window from opening (no GPU device,
	// say) does not change from one stop to the next.
	static bool was_ui_tried   = false;
	static bool was_ui_started = false;
	if (debugger_window_enabled && !was_ui_tried) {
		was_ui_tried = true;
		DBGUI_StartUp();
		was_ui_started = DBGUI_IsInitialized();
		if (!was_ui_started) {
			LOG_WARNING(
			        "DEBUG: Failed to start up the debug window; "
			        "continuing in headless mode (no interactive UI)");
		}
	}

	if (was_ui_started) {
		// Defocus the graphical UI and bring the debugger UI into focus
		GFX_LosingFocus();
		SDL_ShowWindow(dbg.win_main);
		SDL_RaiseWindow(dbg.win_main);
	}

	// Maybe show help for the first time in the debugger
	static bool was_help_shown = false;
	if (!was_help_shown) {
		DEBUG_ShowMsg("***| TYPE HELP (+ENTER) TO GET AN OVERVIEW OF ALL COMMANDS |***\n");
		was_help_shown = true;
	}

	// Start the debugging loops
	debugging = true;
	DOSBOX_SetLoop(&DEBUG_Loop);

	PublishStop(reason, breakpoint);
}

static void EnterDebugger(const std::optional<Webserver::DebugStopBreakpoint>& breakpoint)
{
	EnterDebuggerFor(breakpoint ? "breakpoint" : "paused", breakpoint);
}

static void PauseGuest(const bool is_from_hotkey)
{
	// Already stopped and nothing was asked to run: the stop the caller
	// reads back is the current one. A new stop id for the same stop
	// would tell every waiter the guest had moved.
	if (debugging && run_request.kind == RunRequest::Kind::None) {
		return;
	}
	const bool was_debugging = debugging;

	// A manual pause is never a breakpoint hit, so a match nobody
	// consumed must not be reported as the reason for this stop.
	pending_breakpoint_hit = std::nullopt;
	EnterDebugger(std::nullopt);

	// The guest should see nothing of the hotkey: not the scancodes of
	// the keys held for it, and not their releases, which losing focus
	// queued just now. No other stop has keys of its own to hide. What
	// sits in the buffer then was typed for the guest, possibly through
	// the input API, and stays.
	if (is_from_hotkey) {
		KEYBOARD_ClrBuffer();
	}

	// This runs in the middle of normal_loop: from its Bridge pump, or
	// from event handling for the hotkey. The stop just published is
	// only true if the guest executes nothing more before DEBUG_Loop
	// takes over, so drop the rest of the time slice and have
	// normal_loop return, as DEBUG_EnableDebugger does for a breakpoint.
	if (!was_debugging) {
		exitLoop   = true;
		CPU_Cycles = CPU_CycleLeft = 0;
	}
}

void DEBUG_Enable(bool pressed)
{
	if (pressed) {
		PauseGuest(true);
	}
}

void DEBUG_Pause()
{
	PauseGuest(false);
}

// The handler of an interrupt serviced while stopped is back at the
// address the guest was stopped at.
static void ReturnFromIrqDetour()
{
	irq_detour = {};
	// Still the stop every client knows about: nothing to publish.
	CBreakpoint::DeactivateBreakpoints();
	DOSBOX_SetLoop(&DEBUG_Loop);
	SetCodeWinStart();
}

void DEBUG_DrawScreen(void)
{
	DrawData();
	DrawCode();
	DrawRegisters();
	DrawVariables();
	DBGUI_DrawOutputWindow();
}

static void DEBUG_RaiseTimerIrq(void)
{
	PIC_ActivateIRQ(0);
}

// Display the content of the MCB chain starting with the MCB at the specified
// segment.
static void LogMCBChain(uint16_t mcb_segment)
{
	DOS_MCB mcb(mcb_segment);
	char filename[9]; // 8 characters plus a terminating NUL
	const char* psp_seg_note;
	auto DOS_dataOfs = static_cast<uint16_t>(dataOfs);    // Realmode
	                                                      // addressing only
	PhysPt dataAddr = PhysicalMake(dataSeg, DOS_dataOfs); // location being
	                                                      // viewed in the
	                                                      // "Data Overview"

	// loop forever, breaking out of the loop once we've processed the last MCB
	while (true) {
		// verify that the type field is valid
		if (mcb.GetType() != 0x4d && mcb.GetType() != 0x5a) {
			LOG(LOG_MISC, LOG_ERROR)
			("MCB chain broken at %04X:0000!", mcb_segment);
			return;
		}

		mcb.GetFileName(filename);

		// some PSP segment values have special meanings
		switch (mcb.GetPSPSeg()) {
		case MCB_FREE: psp_seg_note = "(free)"; break;
		case MCB_DOS: psp_seg_note = "(DOS)"; break;
		default: psp_seg_note = "";
		}

		LOG(LOG_MISC, LOG_ERROR)
		("   %04X  %12u     %04X %-7s  %s",
		 mcb_segment,
		 mcb.GetSize() << 4,
		 mcb.GetPSPSeg(),
		 psp_seg_note,
		 filename);

		// print a message if dataAddr is within this MCB's memory range
		PhysPt mcbStartAddr = PhysicalMake(mcb_segment + 1, 0);
		PhysPt mcbEndAddr = PhysicalMake(mcb_segment + 1 + mcb.GetSize(), 0);
		if (dataAddr >= mcbStartAddr && dataAddr < mcbEndAddr) {
			LOG(LOG_MISC, LOG_ERROR)
			("   (data addr %04hX:%04X is %u bytes past this MCB)",
			 dataSeg,
			 DOS_dataOfs,
			 dataAddr - mcbStartAddr);
		}

		// if we've just processed the last MCB in the chain, break out
		// of the loop
		if (mcb.GetType() == 0x5a) {
			break;
		}
		// else, move to the next MCB in the chain
		mcb_segment += mcb.GetSize() + 1;
		mcb.SetPt(mcb_segment);
	}
}

// Display the content of all Memory Control Blocks.
static void LogMCBS(void)
{
	LOG(LOG_MISC, LOG_ERROR)
	("MCB Seg  Size (bytes)  PSP Seg (notes)  Filename");
	LOG(LOG_MISC, LOG_ERROR)("Conventional memory:");
	LogMCBChain(dos.firstMCB);

	LOG(LOG_MISC, LOG_ERROR)("Upper memory:");
	LogMCBChain(dos_infoblock.GetStartOfUMBChain());
}

static void LogGDT(void)
{
	char out1[512];
	Descriptor desc;
	Bitu length    = cpu.gdt.GetLimit();
	PhysPt address = cpu.gdt.GetBase();
	PhysPt max     = address + length;
	Bitu i         = 0;
	LOG(LOG_MISC, LOG_ERROR)
	("GDT Base:%08X Limit:%08" sBitfs(X), address, length);
	while (address < max) {
		desc.Load(address);
		sprintf(out1,
		        "%04" sBitfs(X) ": b:%08X type: %02X parbg",
		        (i << 3),
		        desc.GetBase(),
		        desc.saved.seg.type);
		LOG(LOG_MISC, LOG_ERROR)("%s", out1);
		sprintf(out1,
		        "      l:%08X dpl : %01X  %1X%1X%1X%1X%1X",
		        desc.GetLimit(),
		        desc.saved.seg.dpl,
		        desc.saved.seg.p,
		        desc.saved.seg.avl,
		        desc.saved.seg.r,
		        desc.saved.seg.big,
		        desc.saved.seg.g);
		LOG(LOG_MISC, LOG_ERROR)("%s", out1);
		address += 8;
		i++;
	}
}

static void LogLDT(void)
{
	char out1[512];
	Descriptor desc;
	Bitu ldtSelector = cpu.gdt.SLDT();
	if (!cpu.gdt.GetDescriptor(ldtSelector, desc)) {
		return;
	}
	Bitu length    = desc.GetLimit();
	PhysPt address = desc.GetBase();
	PhysPt max     = address + length;
	Bitu i         = 0;
	LOG(LOG_MISC, LOG_ERROR)
	("LDT Base:%08X Limit:%08" sBitfs(X), address, length);
	while (address < max) {
		desc.Load(address);
		sprintf(out1,
		        "%04" sBitfs(X) ": b:%08X type: %02X parbg",
		        (i << 3) | 4,
		        desc.GetBase(),
		        desc.saved.seg.type);
		LOG(LOG_MISC, LOG_ERROR)("%s", out1);
		sprintf(out1,
		        "      l:%08X dpl : %01X  %1X%1X%1X%1X%1X",
		        desc.GetLimit(),
		        desc.saved.seg.dpl,
		        desc.saved.seg.p,
		        desc.saved.seg.avl,
		        desc.saved.seg.r,
		        desc.saved.seg.big,
		        desc.saved.seg.g);
		LOG(LOG_MISC, LOG_ERROR)("%s", out1);
		address += 8;
		i++;
	}
}

static void LogIDT(void)
{
	char out1[512];
	Descriptor desc;
	uint32_t address = 0;
	while (address < 256 * 8) {
		if (cpu.idt.GetDescriptor(address, desc)) {
			sprintf(out1,
			        "%04X: sel:%04X off:%02X",
			        address / 8,
			        desc.GetSelector(),
			        desc.GetOffset());
			LOG(LOG_MISC, LOG_ERROR)("%s", out1);
		}
		address += 8;
	}
}

void LogPages(char* selname)
{
	char out1[512];
	if (paging.enabled) {
		Bitu sel = GetHexValue(selname, selname);
		if ((sel == 0x00) && ((*selname == 0) || (*selname == '*'))) {
			for (int i = 0; i < 0xfffff; i++) {
				Bitu table_addr = (paging.base.page << 12) +
				                  (i >> 10) * 4;
				X86PageEntry table;
				table.set(phys_readd(table_addr));
				if (table.p) {
					X86PageEntry entry;
					Bitu entry_addr = (table.base << 12) +
					                  (i & 0x3ff) * 4;
					entry.set(phys_readd(entry_addr));
					if (entry.p) {
						sprintf(out1,
						        "page %05Xxxx -> %04Xxxx  flags [uw] %x:%x::%x:%x [d=%x|a=%x]",
						        i,
						        entry.base,
						        entry.us,
						        table.us,
						        entry.wr,
						        table.wr,
						        entry.d,
						        entry.a);
						LOG(LOG_MISC, LOG_ERROR)
						("%s", out1);
					}
				}
			}
		} else {
			Bitu table_addr = (paging.base.page << 12) + (sel >> 10) * 4;
			X86PageEntry table;
			table.set(phys_readd(table_addr));
			if (table.p) {
				X86PageEntry entry;
				Bitu entry_addr = (table.base << 12) +
				                  (sel & 0x3ff) * 4;
				entry.set(phys_readd(entry_addr));
				sprintf(out1,
				        "page %05" sBitfs(X) "xxx -> %04Xxxx  flags [puw] %x:%x::%x:%x::%x:%x",
				        sel,
				        entry.base,
				        entry.p,
				        table.p,
				        entry.us,
				        table.us,
				        entry.wr,
				        table.wr);
				LOG(LOG_MISC, LOG_ERROR)("%s", out1);
			} else {
				sprintf(out1,
				        "pagetable %03" sBitfs(X) " not present, flags [puw] %x::%x::%x",
				        (sel >> 10),
				        table.p,
				        table.us,
				        table.wr);
				LOG(LOG_MISC, LOG_ERROR)("%s", out1);
			}
		}
	}
}

static void LogCPUInfo(void)
{
	char out1[512];
	sprintf(out1,
	        "cr0:%08" sBitfs(X) " cr2:%08u cr3:%08u  cpl=%" sBitfs(x),
	        cpu.cr0,
	        paging.cr2,
	        paging.cr3,
	        cpu.cpl);
	LOG(LOG_MISC, LOG_ERROR)("%s", out1);
	sprintf(out1,
	        "eflags:%08x [vm=%x iopl=%x nt=%x]",
	        reg_flags,
	        GETFLAG(VM) >> 17,
	        GETFLAG(IOPL) >> 12,
	        GETFLAG(NT) >> 14);
	LOG(LOG_MISC, LOG_ERROR)("%s", out1);
	sprintf(out1,
	        "GDT base=%08X limit=%08" sBitfs(X),
	        cpu.gdt.GetBase(),
	        cpu.gdt.GetLimit());
	LOG(LOG_MISC, LOG_ERROR)("%s", out1);
	sprintf(out1,
	        "IDT base=%08X limit=%08" sBitfs(X),
	        cpu.idt.GetBase(),
	        cpu.idt.GetLimit());
	LOG(LOG_MISC, LOG_ERROR)("%s", out1);

	Bitu sel = CPU_STR();
	Descriptor desc;
	if (cpu.gdt.GetDescriptor(sel, desc)) {
		sprintf(out1,
		        "TR selector=%04" sBitfs(X) ", base=%08X limit=%08X*%X",
		        sel,
		        desc.GetBase(),
		        desc.GetLimit(),
		        desc.saved.seg.g ? 0x4000 : 1);
		LOG(LOG_MISC, LOG_ERROR)("%s", out1);
	}
	sel = CPU_SLDT();
	if (cpu.gdt.GetDescriptor(sel, desc)) {
		sprintf(out1,
		        "LDT selector=%04" sBitfs(X) ", base=%08X limit=%08X*%X",
		        sel,
		        desc.GetBase(),
		        desc.GetLimit(),
		        desc.saved.seg.g ? 0x4000 : 1);
		LOG(LOG_MISC, LOG_ERROR)("%s", out1);
	}
}

#if C_HEAVY_DEBUGGER
static void LogInstruction(uint16_t segValue, uint32_t eipValue, std::ofstream& out)
{
	static char empty[23] = {32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32,
	                         32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 0};

	using std::setw;
	if (cpuLogType == 3) { // Log only cs:ip.
		out << setw(4) << SegValue(cs) << ":" << setw(8) << reg_eip
		    << std::endl;
		return;
	}

	PhysPt start = GetAddress(segValue, eipValue);
	char dline[200];
	Bitu size;
	size = DasmI386(dline, sizeof(dline), start, reg_eip, cpu.code.big);
	char* res = empty;
	if (showExtend && (cpuLogType > 0)) {
		res = AnalyzeInstruction(dline, false);
		if (!res || !(*res)) {
			res = empty;
		}
		Bitu reslen = strlen(res);
		if (reslen < 22) {
			memset(res + reslen, ' ', 22 - reslen);
		}
		res[22] = 0;
	}
	Bitu len = safe_strlen(dline);
	if (len < 30) {
		memset(dline + len, ' ', 30 - len);
	}
	dline[30] = 0;

	// Get register values

	if (cpuLogType == 0) {
		out << setw(4) << SegValue(cs) << ":" << setw(4) << reg_eip
		    << "  " << dline;
	} else if (cpuLogType == 1) {
		out << setw(4) << SegValue(cs) << ":" << setw(8) << reg_eip
		    << "  " << dline << "  " << res;
	} else if (cpuLogType == 2) {
		char ibytes[200] = "";
		char tmpc[200];
		for (Bitu i = 0; i < size; i++) {
			uint8_t value;
			if (mem_readb_checked(start + i, &value)) {
				sprintf(tmpc, "%s", "?? ");
			} else {
				sprintf(tmpc, "%02X ", value);
			}
			strcat(ibytes, tmpc);
		}
		len = safe_strlen(ibytes);
		if (len < 21) {
			for (Bitu i = 0; i < 21 - len; i++) {
				ibytes[len + i] = ' ';
			}
			ibytes[21] = 0;
		} // NOTE THE BRACKETS
		out << setw(4) << SegValue(cs) << ":" << setw(8) << reg_eip
		    << "  " << dline << "  " << res << "  " << ibytes;
	}

	out << " EAX:" << setw(8) << reg_eax << " EBX:" << setw(8) << reg_ebx
	    << " ECX:" << setw(8) << reg_ecx << " EDX:" << setw(8) << reg_edx
	    << " ESI:" << setw(8) << reg_esi << " EDI:" << setw(8) << reg_edi
	    << " EBP:" << setw(8) << reg_ebp << " ESP:" << setw(8) << reg_esp
	    << " DS:" << setw(4) << SegValue(ds) << " ES:" << setw(4)
	    << SegValue(es);

	if (cpuLogType == 0) {
		out << " SS:" << setw(4) << SegValue(ss) << " C" << (get_CF() > 0)
		    << " Z" << (get_ZF() > 0) << " S" << (get_SF() > 0) << " O"
		    << (get_OF() > 0) << " I" << GETFLAGBOOL(IF);
	} else {
		out << " FS:" << setw(4) << SegValue(fs) << " GS:" << setw(4)
		    << SegValue(gs) << " SS:" << setw(4) << SegValue(ss)
		    << " CF:" << (get_CF() > 0) << " ZF:" << (get_ZF() > 0)
		    << " SF:" << (get_SF() > 0) << " OF:" << (get_OF() > 0)
		    << " AF:" << (get_AF() > 0) << " PF:" << (get_PF() > 0)
		    << " IF:" << GETFLAGBOOL(IF);
	}
	if (cpuLogType == 2) {
		out << " TF:" << GETFLAGBOOL(TF) << " VM:" << GETFLAGBOOL(VM)
		    << " FLG:" << setw(8) << reg_flags << " CR0:" << setw(8)
		    << cpu.cr0;
	}
	out << std::endl;
}
#endif

// DEBUG.COM stuff

class DEBUG final : public Program {
public:
	DEBUG() : active(false)
	{
		pDebugcom = this;
	}

	~DEBUG() override
	{
		pDebugcom = nullptr;
	}

	bool IsActive() const
	{
		return active;
	}

	void Run() override
	{
		if (cmd->FindExist("/NOMOUSE", false)) {
			real_writed(0, 0x33 << 2, 0);
			return;
		}

		uint16_t commandNr = 1;
		if (!cmd->FindCommand(commandNr++, temp_line)) {
			return;
		}
		// Get filename
		char filename[128];
		safe_strcpy(filename, temp_line.c_str());
		// Setup commandline
		char args[256 + 1];
		args[0]    = 0;
		bool found = cmd->FindCommand(commandNr++, temp_line);
		while (found) {
			if (safe_strlen(args) + temp_line.length() + 1 > 256) {
				break;
			}
			strcat(args, temp_line.c_str());
			found = cmd->FindCommand(commandNr++, temp_line);
			if (found) {
				strcat(args, " ");
			}
		}
		// Start new shell and execute prog
		active = true;
		// Save cpu state....
		uint16_t oldcs  = SegValue(cs);
		uint32_t oldeip = reg_eip;
		uint16_t oldss  = SegValue(ss);
		uint32_t oldesp = reg_esp;

		// Start shell
		DOS_Shell shell;
		if (!shell.ExecuteProgram(filename, args)) {
			WriteOut(MSG_Get("PROGRAM_EXECUTABLE_MISSING"), filename);
		}

		// set old reg values
		SegSet16(ss, oldss);
		reg_esp = oldesp;
		SegSet16(cs, oldcs);
		reg_eip = oldeip;
	}

private:
	bool active;
};

void DEBUG_CheckExecuteBreakpoint(uint16_t seg, uint32_t off)
{
	// The program DOS has just loaded may lie over armed breakpoints
	if (!debugging) {
		CBreakpoint::RefreshArming(CBreakpoint::Rearm::AlsoOverwritten);
	}
	if (pDebugcom && pDebugcom->IsActive()) {
		CBreakpoint::AddBreakpoint(seg, off, true);
		CBreakpoint::ActivateBreakpointsExceptAt(SegPhys(cs) + reg_eip);
		pDebugcom = nullptr;
	}
}

Bitu DEBUG_EnableDebugger()
{
	if (std::exchange(irq_return_reached, false)) {
		pending_breakpoint_hit = std::nullopt;
		exitLoop               = true;
		ReturnFromIrqDetour();
		CPU_Cycles = CPU_CycleLeft = 0;
		return 0;
	}
	if (ShouldSkipBreakpointHit()) {
		// A condition or ignore count says this hit is not a stop. The
		// trapped instruction still has to execute, so this costs a
		// full leave-and-reenter of the normal loop per skipped hit
		// (documented on the breakpoint condition API, see debug.cpp).
		// No recursion from here: the instruction runs with everything
		// disarmed and cannot match again.
		pending_breakpoint_hit = std::nullopt;
		// In an interrupt handler serviced while stopped the guest
		// is not running: the stop stands, and so does the detour.
		if (irq_detour.is_active) {
			return ContinueIrqDetour();
		}
		return ResumeGuest();
	}
	exitLoop = true;
	EnterDebugger(std::exchange(pending_breakpoint_hit, std::nullopt));
	CPU_Cycles = CPU_CycleLeft = 0;
	return 0;
}

Bitu debugCallback;

void DEBUG_Init()
{
	debugger_window_enabled = get_section("debug")->GetBool("debugger_window");

	// Add some keyhandlers
	MAPPER_AddHandler(DEBUG_Enable, SDL_SCANCODE_PAUSE, MMOD2, "debugger", "Debugger");

	// Reset code overview and input line
	codeViewData = {};

	// setup debug.com
	PROGRAMS_MakeFile("DEBUG.COM", ProgramCreate<DEBUG>);
	PROGRAMS_MakeFile("DBXDEBUG.COM", ProgramCreate<DEBUG>);

	// Setup callback
	debugCallback = CALLBACK_Allocate();

	CALLBACK_Setup(debugCallback, DEBUG_EnableDebugger, CB_RETF, "debugger");
}

void DEBUG_Destroy()
{
	CBreakpoint::DeleteAll();
	CDebugVar::DeleteAll();

	DBGUI_Shutdown();
}

void DEBUG_AddConfigSection(const ConfigPtr& conf)
{
	assert(conf);

	using enum Property::Changeable::Value;

	auto section = conf->AddSection("debug");

	auto window = section->AddBool("debugger_window", OnlyAtStart, true);
	window->SetHelp(
	        "Show the interactive debugger window (enabled by default). Set to\n"
	        "false to keep the debugger fully functional over the REST API\n"
	        "(breakpoints, stepping, memory/register access) without ever\n"
	        "opening the window - the same headless mode this already falls\n"
	        "back to when no GPU device is available for it to render with.");
}

// DEBUGGING VAR STUFF

void CDebugVar::InsertVariable(char* name, PhysPt adr)
{
	varList.push_back(new CDebugVar(name, adr));
}

void CDebugVar::InsertVariable(char* name, uint16_t segment, uint32_t offset)
{
	varList.push_back(new CDebugVar(name, segment, offset));
}

void CDebugVar::DeleteAll()
{
	std::vector<CDebugVar*>::iterator i;
	CDebugVar* bp;
	for (i = varList.begin(); i != varList.end(); i++) {
		bp = static_cast<CDebugVar*>(*i);
		delete bp;
	}
	(varList.clear)();
}

CDebugVar* CDebugVar::FindVar(PhysPt pt)
{
	if (varList.empty()) {
		return nullptr;
	}

	std::vector<CDebugVar*>::size_type s = varList.size();
	CDebugVar* bp;
	for (std::vector<CDebugVar*>::size_type i = 0; i != s; i++) {
		bp = static_cast<CDebugVar*>(varList[i]);
		if (bp->GetAdr() == pt) {
			return bp;
		}
	}
	return nullptr;
}

DebugAddWatchResult DEBUG_AddWatch(const std::string& name, uint16_t seg, uint32_t off)
{
	if (varList.size() >= static_cast<size_t>(DEBUG_MaxWatches)) {
		return DebugAddWatchResult::LimitReached;
	}
	if (CDebugVar::FindVar(GetAddress(seg, off))) {
		return DebugAddWatchResult::AlreadyWatched;
	}
	char buf[16] = {};
	safe_strcpy(buf, name.c_str());
	CDebugVar::InsertVariable(buf, seg, off);
	return DebugAddWatchResult::Added;
}

bool DEBUG_RemoveWatch(uint32_t address)
{
	const auto is_at_address = [address](CDebugVar* var) {
		return var->GetAdr() == address;
	};
	const auto first = std::stable_partition(varList.begin(),
	                                         varList.end(),
	                                         std::not_fn(is_at_address));
	if (first == varList.end()) {
		return false;
	}
	std::for_each(first, varList.end(), [](CDebugVar* var) { delete var; });
	varList.erase(first, varList.end());
	return true;
}

void DEBUG_RemoveAllWatches()
{
	CDebugVar::DeleteAll();
}

std::vector<DebugWatchInfo> DEBUG_ListWatches()
{
	std::vector<DebugWatchInfo> result;
	for (auto* dv : varList) {
		DebugWatchInfo info;
		info.name               = dv->GetName();
		info.address            = dv->GetAdr();
		info.has_segment_offset = dv->HasSegmentOffset();
		info.segment            = dv->GetSegment();
		info.offset             = dv->GetOffset();
		// Live probe, matching the interactive variable panel's own
		// refresh (DBGUI_DrawVariables) - dv's cached value/hasvalue
		// are only ever updated by that panel, which never runs
		// headless, so trusting them here would show stale or
		// always-empty values in that mode.
		const auto value = GuestMemory::ReadWord(dv->GetAdr());
		info.has_value   = value.has_value();
		info.value       = value.value_or(0);
		result.push_back(info);
	}
	return result;
}

bool CDebugVar::SaveVars(char* name)
{
	if (varList.size() > 65535) {
		return false;
	}
	const std_fs::path vars_file = name;
	FILE* f                      = fopen(vars_file.string().c_str(), "wb+");
	if (!f) {
		DEBUG_ShowMsg("DEBUG: Output of vars failed.\n");
		return false;
	}
	DEBUG_ShowMsg("DEBUG: vars file '%s' created.\n",
	              std_fs::absolute(vars_file).string().c_str());

	// write number of vars
	auto num = (uint16_t)varList.size();
	fwrite(&num, 1, sizeof(num), f);

	std::vector<CDebugVar*>::iterator i;
	CDebugVar* bp;
	for (i = varList.begin(); i != varList.end(); i++) {
		bp = static_cast<CDebugVar*>(*i);
		// name
		fwrite(bp->GetName(), 1, 16, f);
		// adr
		PhysPt adr = bp->GetAdr();
		fwrite(&adr, 1, sizeof(adr), f);
	}
	fclose(f);
	return true;
}

bool CDebugVar::LoadVars(char* name)
{
	const std_fs::path vars_file = name;
	FILE* f                      = fopen(vars_file.string().c_str(), "rb");
	if (!f) {
		DEBUG_ShowMsg("DEBUG: Load of vars from %s failed.\n", name);
		return false;
	}
	DEBUG_ShowMsg("DEBUG: vars file '%s' loaded.\n",
	              std_fs::absolute(vars_file).string().c_str());
	// read number of vars
	uint16_t num;
	if (fread(&num, sizeof(num), 1, f) != 1) {
		fclose(f);
		return false;
	}
	for (uint16_t i = 0; i < num; i++) {
		char name[16];
		// name
		if (fread(name, 16, 1, f) != 1) {
			break;
		}
		// adr
		PhysPt adr;
		if (fread(&adr, sizeof(adr), 1, f) != 1) {
			break;
		}
		// insert
		InsertVariable(name, adr);
	}
	fclose(f);
	return true;
}

static void SaveMemory(uint16_t seg, uint32_t ofs1, uint32_t num)
{
	const std_fs::path memdump_txt = "MEMDUMP.TXT";
	FILE* f = fopen(memdump_txt.string().c_str(), "wt");
	if (!f) {
		DEBUG_ShowMsg("DEBUG: Memory dump failed.\n");
		return;
	}
	DEBUG_ShowMsg("DEBUG: Memory dump file '%s' created.\n",
	              std_fs::absolute(memdump_txt).string().c_str());

	char buffer[128];
	char temp[16];

	while (num > 16) {
		sprintf(buffer, "%04X:%04X   ", seg, ofs1);
		for (uint16_t x = 0; x < 16; x++) {
			uint8_t value;
			if (mem_readb_checked(GetAddress(seg, ofs1 + x), &value)) {
				sprintf(temp, "%s", "?? ");
			} else {
				sprintf(temp, "%02X ", value);
			}
			strcat(buffer, temp);
		}
		ofs1 += 16;
		num -= 16;

		fprintf(f, "%s\n", buffer);
	}
	if (num > 0) {
		sprintf(buffer, "%04X:%04X   ", seg, ofs1);
		for (uint16_t x = 0; x < num; x++) {
			uint8_t value;
			if (mem_readb_checked(GetAddress(seg, ofs1 + x), &value)) {
				sprintf(temp, "%s", "?? ");
			} else {
				sprintf(temp, "%02X ", value);
			}
			strcat(buffer, temp);
		}
		fprintf(f, "%s\n", buffer);
	}
	fclose(f);
	DEBUG_ShowMsg("DEBUG: Memory dump success.\n");
}

static void SaveMemoryBin(uint16_t seg, uint32_t ofs1, uint32_t num)
{
	const std_fs::path memdump_bin = "MEMDUMP.BIN";
	FILE* f = fopen(memdump_bin.string().c_str(), "wb");
	if (!f) {
		DEBUG_ShowMsg("DEBUG: Memory binary dump failed.\n");
		return;
	}
	DEBUG_ShowMsg("DEBUG: Memory binary dump file '%s' created.\n",
	              std_fs::absolute(memdump_bin).string().c_str());

	for (Bitu x = 0; x < num; x++) {
		uint8_t val;
		if (mem_readb_checked(GetAddress(seg, ofs1 + x), &val)) {
			val = 0;
		}
		fwrite(&val, 1, 1, f);
	}

	fclose(f);
	DEBUG_ShowMsg("DEBUG: Memory dump binary success.\n");
}

static void OutputVecTable(char* filename)
{
	const std_fs::path vec_table_file = filename;
	FILE* f = fopen(vec_table_file.string().c_str(), "wt");
	if (!f) {
		DEBUG_ShowMsg("DEBUG: Output of interrupt vector table failed.\n");
		return;
	}
	DEBUG_ShowMsg("DEBUG: Interrupt vector table file '%s' created.\n",
	              std_fs::absolute(vec_table_file).string().c_str());

	for (int i = 0; i < 256; i++) {
		fprintf(f,
		        "INT %02X:  %04X:%04X\n",
		        i,
		        mem_readw(i * 4 + 2),
		        mem_readw(i * 4));
	}

	fclose(f);
	DEBUG_ShowMsg("DEBUG: Interrupt vector table written to %s.\n",
	              vec_table_file.string().c_str());
}

#define DEBUG_VAR_BUF_LEN 16
static void DrawVariables()
{
	if (!DBGUI_IsInitialized()) {
		return;
	}

	// Calculate window dimensions based on character rows/columns
	float line_height      = ImGui::GetTextLineHeightWithSpacing();
	float title_bar_height = ImGui::GetFrameHeight();
	float padding          = ImGui::GetStyle().WindowPadding.y * 2;
	float window_width     = DBGUI_GetWindowWidth();
	float window_height    = (dbg.rows_variables * line_height) +
	                      title_bar_height + padding;

	ImGui::SetNextWindowPos(ImVec2(0, DBGUI_GetWindowY(3)),
	                        ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowSize(ImVec2(window_width, window_height),
	                         ImGuiCond_FirstUseEver);

	if (DBGUI_BeginWindowWithStyledTitle(
	            "-----(Variable Overview                              )-----",
	            ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize |
	                    ImGuiWindowFlags_NoMove)) {
		if (varList.empty()) {
			ImGui::TextDisabled("(no variables defined)");
		} else {
			char buffer[DEBUG_VAR_BUF_LEN] = {};

			for (size_t i = 0; i != varList.size(); ++i) {
				if (i == 4 * 3) {
					break;
				}

				auto dv = varList[i];
				const auto value = GuestMemory::ReadWord(
				        dv->GetAdr());

				if (!value) {
					snprintf(buffer, DEBUG_VAR_BUF_LEN, "%s", "??????");
					dv->SetValue(false, 0);
				} else {
					if (!dv->HasValue() ||
					    dv->GetValue() != *value) {
						dv->SetValue(true, *value);
					}
					snprintf(buffer,
					         DEBUG_VAR_BUF_LEN,
					         "0x%04x",
					         *value);
				}

				if (i % 3 != 0) {
					ImGui::SameLine();
				}
				ImGui::Text("%s: %s", dv->GetName(), buffer);
			}
		}
	}
	DBGUI_EndWindowWithStyledTitle();
}
#undef DEBUG_VAR_BUF_LEN
// HEAVY DEBUGGING STUFF

#if C_HEAVY_DEBUGGER

const uint32_t LOGCPUMAX = 20000;

static uint32_t logCount = 0;

struct TLogInst {
	uint16_t s_cs;
	uint32_t eip;
	uint32_t eax;
	uint32_t ebx;
	uint32_t ecx;
	uint32_t edx;
	uint32_t esi;
	uint32_t edi;
	uint32_t ebp;
	uint32_t esp;
	uint16_t s_ds;
	uint16_t s_es;
	uint16_t s_fs;
	uint16_t s_gs;
	uint16_t s_ss;
	bool c;
	bool z;
	bool s;
	bool o;
	bool a;
	bool p;
	bool i;
	char dline[31];
	char res[23];
};

TLogInst logInst[LOGCPUMAX];

void DEBUG_HeavyLogInstruction()
{
	static char empty[23] = {32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32,
	                         32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 0};

	PhysPt start = GetAddress(SegValue(cs), reg_eip);
	char dline[200];
	DasmI386(dline, sizeof(dline), start, reg_eip, cpu.code.big);
	char* res = empty;
	if (showExtend) {
		res = AnalyzeInstruction(dline, false);
		if (!res || !(*res)) {
			res = empty;
		}
		Bitu reslen = strlen(res);
		if (reslen < 22) {
			memset(res + reslen, ' ', 22 - reslen);
		}
		res[22] = 0;
	}

	Bitu len = safe_strlen(dline);
	if (len < 30) {
		memset(dline + len, ' ', 30 - len);
	}
	dline[30] = 0;

	TLogInst& inst = logInst[logCount];
	strcpy(inst.dline, dline);
	inst.s_cs = SegValue(cs);
	inst.eip  = reg_eip;
	strcpy(inst.res, res);
	inst.eax  = reg_eax;
	inst.ebx  = reg_ebx;
	inst.ecx  = reg_ecx;
	inst.edx  = reg_edx;
	inst.esi  = reg_esi;
	inst.edi  = reg_edi;
	inst.ebp  = reg_ebp;
	inst.esp  = reg_esp;
	inst.s_ds = SegValue(ds);
	inst.s_es = SegValue(es);
	inst.s_fs = SegValue(fs);
	inst.s_gs = SegValue(gs);
	inst.s_ss = SegValue(ss);
	inst.c    = get_CF() > 0;
	inst.z    = get_ZF() > 0;
	inst.s    = get_SF() > 0;
	inst.o    = get_OF() > 0;
	inst.a    = get_AF() > 0;
	inst.p    = get_PF() > 0;
	inst.i    = GETFLAGBOOL(IF);

	if (++logCount >= LOGCPUMAX) {
		logCount = 0;
	}
}

void DEBUG_HeavyWriteLogInstruction()
{
	if (!logHeavy) {
		return;
	}
	logHeavy = false;

	DEBUG_ShowMsg("DEBUG: Creating cpu log LOGCPU_INT_CD.TXT\n");

	std::ofstream out("LOGCPU_INT_CD.TXT");
	if (!out.is_open()) {
		DEBUG_ShowMsg("DEBUG: Failed.\n");
		return;
	}
	out << std::hex << std::noshowbase << std::setfill('0') << std::uppercase;
	uint32_t startLog = logCount;
	do {
		// Write Instructions
		TLogInst& inst = logInst[startLog];
		using std::setw;
		out << setw(4) << inst.s_cs << ":" << setw(8) << inst.eip << "  "
		    << inst.dline << "  " << inst.res << " EAX:" << setw(8)
		    << inst.eax << " EBX:" << setw(8) << inst.ebx
		    << " ECX:" << setw(8) << inst.ecx << " EDX:" << setw(8)
		    << inst.edx << " ESI:" << setw(8) << inst.esi
		    << " EDI:" << setw(8) << inst.edi << " EBP:" << setw(8)
		    << inst.ebp << " ESP:" << setw(8) << inst.esp
		    << " DS:" << setw(4) << inst.s_ds << " ES:" << setw(4)
		    << inst.s_es << " FS:" << setw(4) << inst.s_fs
		    << " GS:" << setw(4) << inst.s_gs << " SS:" << setw(4)
		    << inst.s_ss << " CF:" << inst.c << " ZF:" << inst.z
		    << " SF:" << inst.s << " OF:" << inst.o << " AF:" << inst.a
		    << " PF:" << inst.p << " IF:" << inst.i << std::endl;

		/*		fprintf(f,"%04X:%08X   %s  %s  EAX:%08X EBX:%08X
		   ECX:%08X EDX:%08X ESI:%08X EDI:%08X EBP:%08X ESP:%08X DS:%04X
		   ES:%04X FS:%04X GS:%04X SS:%04X CF:%01X ZF:%01X SF:%01X
		   OF:%01X AF:%01X PF:%01X IF:%01X\n",
		                        logInst[startLog].s_cs,logInst[startLog].eip,logInst[startLog].dline,logInst[startLog].res,logInst[startLog].eax,logInst[startLog].ebx,logInst[startLog].ecx,logInst[startLog].edx,logInst[startLog].esi,logInst[startLog].edi,logInst[startLog].ebp,logInst[startLog].esp,
		                        logInst[startLog].s_ds,logInst[startLog].s_es,logInst[startLog].s_fs,logInst[startLog].s_gs,logInst[startLog].s_ss,
		                        logInst[startLog].c,logInst[startLog].z,logInst[startLog].s,logInst[startLog].o,logInst[startLog].a,logInst[startLog].p,logInst[startLog].i);*/
		if (++startLog >= LOGCPUMAX) {
			startLog = 0;
		}
	} while (startLog != logCount);

	out.close();
	DEBUG_ShowMsg("DEBUG: Done.\n");
}

bool DEBUG_HeavyIsBreakpoint(void)
{
	static Bitu zero_count = 0;
	if (cpuLog) {
		if (cpuLogCounter > 0) {
			LogInstruction(SegValue(cs), reg_eip, cpuLogFile);
			cpuLogCounter--;
		}
		if (cpuLogCounter <= 0) {
			cpuLogFile.flush();
			cpuLogFile.close();
			DEBUG_ShowMsg("DEBUG: cpu log LOGCPU.TXT created\n");
			cpuLog = false;
			DEBUG_EnableDebugger();
			return true;
		}
	}
	// LogInstruction
	if (logHeavy) {
		DEBUG_HeavyLogInstruction();
	}
	if (zeroProtect) {
		uint32_t value = 0;
		if (!mem_readd_checked(SegPhys(cs) + reg_eip, &value)) {
			if (value == 0) {
				zero_count++;
			} else {
				zero_count = 0;
			}
		}
		if (zero_count == 10) {
			E_Exit("running zeroed code");
		}
	}

	if (skipFirstInstruction) {
		skipFirstInstruction = false;
		return false;
	}
	if (BPoints.size() && CBreakpoint::CheckBreakpoint(SegValue(cs), reg_eip)) {
		return true;
	}

	return false;
}

#endif // HEAVY DEBUG

#endif // DEBUG
