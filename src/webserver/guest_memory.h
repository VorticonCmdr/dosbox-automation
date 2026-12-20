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

// Caller-facing text for a range that failed IsMapped().
std::string PageNotPresentMessage(uint32_t addr, uint64_t len);

// Lets existing code that uses the plain accessors (the disassembler's
// byte fetcher) run over a range without faulting. The range must have
// passed IsMapped() first; the scope only takes care of privilege.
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
bool Read(uint32_t addr, std::span<uint8_t> out);
bool Read(uint32_t addr, std::string& out);

// Write 'data' to guest memory at 'addr'. The whole range is checked
// before the first byte goes out, so a false return means nothing was
// written.
bool Write(uint32_t addr, std::span<const uint8_t> data);
bool Write(uint32_t addr, std::string_view data);

// Little-endian scalar reads; nullopt when the range is not mapped.
std::optional<uint8_t> ReadByte(uint32_t addr);
std::optional<uint16_t> ReadWord(uint32_t addr);
std::optional<uint32_t> ReadDword(uint32_t addr);

} // namespace Webserver::GuestMemory

#endif // DOSBOX_WEBSERVER_GUEST_MEMORY_H
