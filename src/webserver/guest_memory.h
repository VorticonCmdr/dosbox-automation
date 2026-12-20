// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#ifndef DOSBOX_WEBSERVER_GUEST_MEMORY_H
#define DOSBOX_WEBSERVER_GUEST_MEMORY_H

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>

// Guest memory access on behalf of the host: REST routes, Lua scripts,
// freezes, waits, the disassembler. Addresses are linear, like the paged
// mem_readb()/MEM_BlockRead() family these replace.
//
// The plain accessors behave like the guest CPU. With guest paging on, a
// page that is not present makes them inject #PF into the guest and run
// the guest's fault handler nested (PAGING_PageFault). That is wrong for
// an access the guest never made, and a deadlock when it happens inside a
// Bridge command. Everything here fails cleanly instead: callers get
// false/nullopt and guest state is left alone.
//
// Emulation thread only.
namespace Webserver::GuestMemory {

// What the REST routes report in 'error_code' for an unmapped range.
inline constexpr std::string_view PageNotPresentCode = "page_not_present";

// True when every page touched by [addr, addr + len) is present in the
// guest's page tables. Always true while guest paging is off. Read-only
// and looks at nothing but the tables, so it is safe to call at any time.
bool IsMapped(uint32_t addr, uint64_t len);

// Segment 0xFFFF is the last a real-mode structure can start in, and its
// first paragraph ends at 1 MiB.
inline constexpr uint64_t RealModeAreaBytes = 0x100000;

// True when the whole first megabyte is mapped. The engine's DOS and BIOS
// helpers (DOS_MCB, the DOS allocator, the drive tables) reach their data
// there with the plain accessors, so host code checks this before calling
// into them, and holds an AccessScope over the area while it does.
bool RealModeAreaMapped();

// Caller-facing text for a range that failed IsMapped().
std::string PageNotPresentMessage(uint32_t addr, uint64_t len);

// Lets engine code that uses the plain accessors (the DOS allocator, the
// MCB and drive table helpers) run over a range without faulting. The
// range must have passed IsMapped() first; the scope only takes care of
// privilege.
//
// Access runs at supervisor level through cpu.mpl, the same switch the CPU
// core uses for its own descriptor table reads, so the result does not
// depend on the guest's current CPL and a host write goes through to a
// page the guest mapped read-only. Pages the access pulled into the TLB
// are dropped again on exit: they were linked with supervisor rights and
// must not let later user-mode guest code skip its own protection checks.
//
// Known limitation: the page walk still sets the accessed and dirty bits
// in the guest's page tables, as a supervisor access by the guest would.
class AccessScope {
public:
	AccessScope(uint32_t addr, uint64_t len);
	~AccessScope();

	AccessScope(const AccessScope&)            = delete;
	AccessScope& operator=(const AccessScope&) = delete;

private:
	bool active         = false;
	uint64_t saved_mpl  = 0;
	uint32_t first_page = 0;
	uint32_t last_page  = 0;
};

// Fill 'out' from guest memory at 'addr'. Returns false, leaving 'out'
// untouched, when any page of the range is not mapped. Does not trip the
// debugger's memory-read watchpoints.
//
// Reads return the program's own bytes: where an armed execute breakpoint
// has put its 0xCC trap (debugger builds without the heavy debugger), the
// byte it replaced is returned instead. See HideBreakpointPatches().
bool Read(uint32_t addr, std::span<uint8_t> out);
bool Read(uint32_t addr, std::string& out);

// Write 'data' to guest memory at 'addr'. The whole range is checked
// before the first byte goes out, so a false return means nothing was
// written.
//
// A write over an armed breakpoint's trap byte replaces the trap: the new
// byte is what reads return from then on and what stays when the
// breakpoint is disarmed, but the breakpoint does not fire again until it
// is next armed. Writing 0xCC itself there is the one value that cannot be
// told from the trap and is dropped at disarm.
bool Write(uint32_t addr, std::span<const uint8_t> data);
bool Write(uint32_t addr, std::string_view data);

// Puts the bytes back that armed breakpoints replaced. 'bytes' was read
// from guest memory at 'addr'; 'originals' maps a patched linear address
// to the byte its breakpoint saved. Only a byte that still holds the 0xCC
// trap is swapped: anything else was written over the trap since and is
// the current content. Addresses outside the range are ignored.
//
// Read() does this itself. Exposed for testing.
void HideBreakpointPatches(uint32_t addr, std::span<uint8_t> bytes,
                           const std::unordered_map<uint32_t, uint8_t>& originals);

// Little-endian scalar reads; nullopt when the range is not mapped.
std::optional<uint8_t> ReadByte(uint32_t addr);
std::optional<uint16_t> ReadWord(uint32_t addr);
std::optional<uint32_t> ReadDword(uint32_t addr);

} // namespace Webserver::GuestMemory

#endif // DOSBOX_WEBSERVER_GUEST_MEMORY_H
