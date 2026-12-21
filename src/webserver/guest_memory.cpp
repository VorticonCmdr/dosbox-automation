// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "guest_memory.h"

#include <algorithm>
#include <array>
#include <limits>

#include "cpu/cpu.h"
#include "cpu/paging.h"
#include "debugger/debugger.h"
#include "hardware/memory.h"
#include "utils/checks.h"
#include "utils/string_utils.h"

CHECK_NARROWING();

namespace Webserver::GuestMemory {

namespace {

constexpr uint64_t LinearSpaceBytes = uint64_t{1} << 32;
constexpr int PageShift             = 12;

uint32_t PageOf(const uint64_t addr)
{
	return static_cast<uint32_t>(addr >> PageShift);
}

std::span<uint8_t> AsBytes(std::string& text)
{
	return {reinterpret_cast<uint8_t*>(text.data()), text.size()};
}

std::span<const uint8_t> AsBytes(const std::string_view text)
{
	return {reinterpret_cast<const uint8_t*>(text.data()), text.size()};
}

// The trap opcode (INT3) an armed execute breakpoint patches in.
constexpr uint8_t BreakpointTrapByte = 0xCC;

} // namespace

bool IsMapped(const uint32_t addr, const uint64_t len)
{
	if (len == 0) {
		return true;
	}
	// No wrap-around: a range running off the end of the 4 GiB linear
	// space is a caller bug, not a request for the pages at address 0.
	if (len > LinearSpaceBytes - addr) {
		return false;
	}
	if (!PAGING_Enabled()) {
		return true;
	}
	const uint32_t first_page = PageOf(addr);
	const uint32_t last_page  = PageOf(uint64_t{addr} + len - 1);
	for (uint64_t page = first_page; page <= last_page; ++page) {
		// PAGING_MakePhysPage only reads the directory and table
		// entries. Unlike the *_checked accessors it does not touch
		// CR2 or the pending-exception state on a miss, and does not
		// depend on the guest's CPL.
		Bitu phys_page = static_cast<Bitu>(page);
		if (!PAGING_MakePhysPage(phys_page)) {
			return false;
		}
	}
	return true;
}

bool RealModeAreaMapped()
{
	return IsMapped(0, RealModeAreaBytes);
}

std::string PageNotPresentMessage(const uint32_t addr, const uint64_t len)
{
	return format_str(
	        "address range 0x%x + %llu touches a page the guest "
	        "has not mapped (page not present)",
	        addr,
	        static_cast<unsigned long long>(len));
}

AccessScope::AccessScope(const uint32_t addr, const uint64_t len)
{
	if (len == 0 || !PAGING_Enabled()) {
		return;
	}
	active     = true;
	first_page = PageOf(addr);
	last_page  = PageOf(uint64_t{addr} + len - 1);
	saved_mpl  = cpu.mpl;
	cpu.mpl    = 0;
}

AccessScope::~AccessScope()
{
	if (!active) {
		return;
	}
	cpu.mpl = static_cast<Bitu>(saved_mpl);

	// Links made inside the scope sit at the tail of the link list, so
	// popping from there until a foreign page shows up removes exactly
	// those (and at worst a few the guest had linked itself, which the
	// TLB simply refills on its next access).
	auto& links = paging.links;
	while (links.used > 0) {
		const uint32_t page = links.entries[links.used - 1];
		if (page < first_page || page > last_page) {
			break;
		}
		--links.used;
		PAGING_UnlinkPages(page, 1);
	}
}

bool Read(const uint32_t addr, const std::span<uint8_t> out)
{
	if (!IsMapped(addr, out.size())) {
		return false;
	}
	const AccessScope scope(addr, out.size());
	auto pt = static_cast<PhysPt>(addr);
	for (auto& byte : out) {
		byte = mem_readb_inline<MemOpMode::SkipBreakpoints>(pt);
		++pt;
	}

	// Asking the debugger costs a pass over its breakpoint list, and
	// callers like freezes and sparse snapshot reads come here once per
	// cell. Without a trap byte in what was read there is nothing to put
	// back.
	if (std::ranges::find(out, BreakpointTrapByte) != out.end()) {
		// The debugger takes a half-open range of 32-bit addresses,
		// which cannot name one ending exactly at 4 GiB. Clamping
		// leaves the very last byte of the linear space unchecked.
		const auto end = std::min(uint64_t{addr} + out.size(),
		                          uint64_t{std::numeric_limits<PhysPt>::max()});
		HideBreakpointPatches(
		        addr,
		        out,
		        DEBUG_GetOriginalBytesInRange(static_cast<PhysPt>(addr),
			                              static_cast<PhysPt>(end)));
	}
	return true;
}

void HideBreakpointPatches(const uint32_t addr, const std::span<uint8_t> bytes,
                           const std::unordered_map<uint32_t, uint8_t>& originals)
{
	for (const auto& [patched, original] : originals) {
		if (patched < addr || patched - addr >= bytes.size()) {
			continue;
		}
		auto& byte = bytes[patched - addr];
		if (byte == BreakpointTrapByte) {
			byte = original;
		}
	}
}

bool Read(const uint32_t addr, std::string& out)
{
	return Read(addr, AsBytes(out));
}

bool Write(const uint32_t addr, const std::span<const uint8_t> data)
{
	if (!IsMapped(addr, data.size())) {
		return false;
	}
	const AccessScope scope(addr, data.size());

	// Sorted, and empty unless a breakpoint is armed inside the range
	const auto trapped = DEBUG_StoreUnderBreakpoints(static_cast<PhysPt>(addr),
	                                                 data);
	size_t done = 0;
	for (const auto trap : trapped) {
		const size_t trap_offset = trap - addr;
		MEM_BlockWrite(static_cast<PhysPt>(addr + done),
		               data.data() + done,
		               trap_offset - done);
		done = trap_offset + 1;
	}
	MEM_BlockWrite(static_cast<PhysPt>(addr + done),
	               data.data() + done,
	               data.size() - done);
	return true;
}

bool Write(const uint32_t addr, const std::string_view data)
{
	return Write(addr, AsBytes(data));
}

std::optional<uint8_t> ReadByte(const uint32_t addr)
{
	std::array<uint8_t, 1> raw = {};
	if (!Read(addr, raw)) {
		return std::nullopt;
	}
	return raw[0];
}

std::optional<uint16_t> ReadWord(const uint32_t addr)
{
	std::array<uint8_t, 2> raw = {};
	if (!Read(addr, raw)) {
		return std::nullopt;
	}
	return static_cast<uint16_t>(raw[0] | (raw[1] << 8));
}

std::optional<uint32_t> ReadDword(const uint32_t addr)
{
	std::array<uint8_t, 4> raw = {};
	if (!Read(addr, raw)) {
		return std::nullopt;
	}
	return static_cast<uint32_t>(raw[0]) |
	       (static_cast<uint32_t>(raw[1]) << 8) |
	       (static_cast<uint32_t>(raw[2]) << 16) |
	       (static_cast<uint32_t>(raw[3]) << 24);
}

} // namespace Webserver::GuestMemory
