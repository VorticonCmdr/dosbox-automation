// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "private/dos.h"
#include "bridge.h"
#include "guest_memory.h"
#include "private/json_int.h"
#include "private/memory.h"
#include "webserver.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <limits>
#include <mutex>
#include <span>

#include "http/http.h"
#include "json/json.h"

#include "cpu/paging.h"
#include "cpu/registers.h"
#include "dos/dos.h"
#include "dos/dos_memory.h"
#include "utils/string_utils.h"

using json = nlohmann::json;

namespace Webserver {

constexpr int DosBlockSize = 16;

static_assert(ApiMcbOwner == MCB_DOS);

std::vector<McbBlock> WalkMcbChain(const uint16_t start_segment,
                                   const McbReader& reader, const int max_blocks)
{
	std::vector<McbBlock> chain;
	uint16_t seg = start_segment;

	for (int i = 0; i < max_blocks; ++i) {
		auto block    = reader(seg);
		block.segment = seg;

		if (block.type == 0x5A) {
			block.is_last = true;
			chain.push_back(block);
			break;
		}
		if (block.type != 0x4D) {
			break;
		}

		chain.push_back(block);

		// A block that claims to run past segment 0xFFFF would wrap
		// the walk back into low memory, where it can meet the same
		// blocks again and never reach a 'Z'.
		const int next_seg = seg + block.size_paras + 1;
		if (next_seg > std::numeric_limits<uint16_t>::max()) {
			break;
		}
		seg = static_cast<uint16_t>(next_seg);
	}
	return chain;
}

std::string McbTypeLetter(const uint8_t type)
{
	switch (type) {
	case 0x4D: return "M";
	case 0x5A: return "Z";
	default: return "?";
	}
}

bool McbChainTruncated(const std::vector<McbBlock>& chain)
{
	return chain.empty() || !chain.back().is_last;
}

bool McbChainWellFormed(const uint16_t start_segment, const McbReader& reader)
{
	return !McbChainTruncated(
	        WalkMcbChain(start_segment, reader, MaxMcbWalkBlocks));
}

McbFreeTotals SumFreeBlocks(const std::vector<McbBlock>& chain,
                            const uint16_t end_segment)
{
	McbFreeTotals totals = {};
	for (const auto& block : chain) {
		if (block.segment >= end_segment) {
			break;
		}
		if (block.psp_segment != MCB_FREE) {
			continue;
		}
		const auto free_bytes = static_cast<uint32_t>(block.size_paras) *
		                        DosBlockSize;
		totals.free_bytes += free_bytes;
		totals.largest_block_bytes = std::max(totals.largest_block_bytes,
		                                      free_bytes);
	}
	return totals;
}

bool McbMatchesAllocation(const McbBlock& mcb, const AllocationInfo& info)
{
	const bool valid_type = mcb.type == 0x4D || mcb.type == 0x5A;
	return valid_type && mcb.psp_segment == ApiMcbOwner &&
	       static_cast<uint32_t>(mcb.size_paras) * DosBlockSize == info.size;
}

// MS-DOS memory control block: type byte, owner PSP (word at 1), size in
// paragraphs (word at 3), three unused bytes, eight bytes of program name.
// The same layout as DOS_MCB's sMCB (dos/dos.h).
constexpr size_t McbHeaderBytes   = 16;
constexpr size_t McbOwnerOffset   = 1;
constexpr size_t McbSizeOffset    = 3;
constexpr size_t McbNameOffset    = 8;
constexpr size_t McbNameMaxLength = 8;

McbBlock DecodeMcbHeader(const uint16_t segment, const std::span<const uint8_t> raw)
{
	McbBlock block = {};
	block.segment  = segment;
	if (raw.size() < McbHeaderBytes) {
		return block;
	}
	const auto word_at = [&](const size_t offset) {
		return static_cast<uint16_t>(raw[offset] | (raw[offset + 1] << 8));
	};
	block.type        = raw[0];
	block.psp_segment = word_at(McbOwnerOffset);
	block.size_paras  = word_at(McbSizeOffset);

	for (size_t i = 0; i < McbNameMaxLength; ++i) {
		const auto c = static_cast<char>(raw[McbNameOffset + i]);
		if (c == '\0') {
			break;
		}
		block.filename += c;
	}
	return block;
}

// A header on a page that is not mapped reads as type 0, which no walk
// takes for a block. Callers rule that case out up front with
// GuestMemory::RealModeAreaMapped(), where it has its own answer.
static McbBlock ReadMcbFromGuest(const uint16_t segment)
{
	std::array<uint8_t, McbHeaderBytes> raw = {};
	if (!GuestMemory::Read(PhysicalMake(segment, 0), raw)) {
		McbBlock unreadable = {};
		unreadable.segment  = segment;
		return unreadable;
	}
	return DecodeMcbHeader(segment, raw);
}

void DosInternalsCommand::Execute()
{
	list_of_lists      = RealToPhysical(dos_infoblock.GetPointer());
	dos_swappable_area = PhysicalMake(DOS_SDA_SEG, DOS_SDA_OFS);
	first_shell        = PhysicalMake(DOS_FIRST_SHELL, 0);

	if (!GuestMemory::RealModeAreaMapped()) {
		page_not_present = true;
		return;
	}

	memory_map = WalkMcbChain(dos.firstMCB, ReadMcbFromGuest, MaxMcbWalkBlocks);
	memory_map_truncated = McbChainTruncated(memory_map);

	LOG_DEBUG("API: DosInternalsCommand()");
}

// Every route here that reads or changes DOS memory structures answers
// the same way when the guest's first megabyte is not fully mapped.
static void SendLowMemoryNotPresent(httplib::Response& res)
{
	SendPageNotPresent(res,
	                   GuestMemory::PageNotPresentMessage(
	                           0, GuestMemory::RealModeAreaBytes));
}

void DosInternalsCommand::Get(const httplib::Request&, httplib::Response& res)
{
	DosInternalsCommand cmd;
	cmd.WaitForCompletion();

	if (cmd.page_not_present) {
		SendLowMemoryNotPresent(res);
		return;
	}

	json j;
	j["listOfLists"]      = cmd.list_of_lists;
	j["dosSwappableArea"] = cmd.dos_swappable_area;
	j["firstShell"]       = cmd.first_shell;

	json map = json::array();
	for (const auto& b : cmd.memory_map) {
		json entry;
		entry["segment"]    = b.segment;
		entry["type"]       = McbTypeLetter(b.type);
		entry["pspSegment"] = b.psp_segment;
		entry["sizeParas"]  = b.size_paras;
		entry["sizeBytes"]  = static_cast<uint32_t>(b.size_paras) * 16;
		entry["filename"]   = b.filename;
		entry["isLast"]     = b.is_last;
		map.push_back(entry);
	}
	j["memoryMap"]          = map;
	j["memoryMapTruncated"] = cmd.memory_map_truncated;

	send_json(res, j);
}

std::string SanitizeDosHandleName(const std::array<char, 8>& raw)
{
	std::string name;
	for (const char c : raw) {
		if (c == '\0' || !std::isprint(static_cast<unsigned char>(c))) {
			break;
		}
		name += c;
	}
	return name;
}

void EmsInternalsCommand::Execute()
{
	status  = EMS_GetStatus();
	handles = EMS_GetHandles();

	LOG_DEBUG("API: EmsInternalsCommand()");
}

void EmsInternalsCommand::Get(const httplib::Request&, httplib::Response& res)
{
	EmsInternalsCommand cmd;
	cmd.WaitForCompletion();

	json j;
	j["enabled"]    = cmd.status.enabled;
	j["totalPages"] = cmd.status.total_pages;
	j["freePages"]  = cmd.status.free_pages;

	json handles = json::array();
	for (const auto& h : cmd.handles) {
		json entry;
		entry["handle"] = h.handle;
		entry["name"]   = SanitizeDosHandleName(h.name);
		entry["pages"]  = h.pages;

		json page_mappings = json::array();
		for (const auto& m : h.page_mappings) {
			json mapping;
			mapping["physicalPage"] = m.physical_page;
			mapping["logicalPage"]  = m.logical_page;
			page_mappings.push_back(mapping);
		}
		entry["pageMappings"] = page_mappings;

		handles.push_back(entry);
	}
	j["handles"] = handles;

	send_json(res, j);
}

void XmsInternalsCommand::Execute()
{
	status  = XMS_GetStatus();
	handles = XMS_GetHandles();

	LOG_DEBUG("API: XmsInternalsCommand()");
}

void XmsInternalsCommand::Get(const httplib::Request&, httplib::Response& res)
{
	XmsInternalsCommand cmd;
	cmd.WaitForCompletion();

	json j;
	j["enabled"]       = cmd.status.enabled;
	j["totalKb"]       = cmd.status.total_kb;
	j["largestFreeKb"] = cmd.status.largest_free_kb;

	json a20;
	a20["enabled"]      = cmd.status.a20_enabled;
	a20["timesEnabled"] = cmd.status.a20_times_enabled;
	j["a20"]            = a20;

	json hma;
	hma["available"]     = cmd.status.hma_available;
	hma["dosHasControl"] = cmd.status.hma_dos_has_control;
	hma["appHasControl"] = cmd.status.hma_app_has_control;
	j["hma"]             = hma;

	json umb;
	umb["available"] = cmd.status.umb_available;
	j["umb"]         = umb;

	json handles = json::array();
	for (const auto& h : cmd.handles) {
		json entry;
		entry["handle"]    = h.handle;
		entry["sizeKb"]    = h.size_kb;
		entry["lockCount"] = h.lock_count;
		handles.push_back(entry);
	}
	j["handles"] = handles;

	send_json(res, j);
}

std::string_view AreaName(const MemoryArea area)
{
	switch (area) {
	case MemoryArea::Conv: return "CONV";
	case MemoryArea::Uma: return "UMA";
	case MemoryArea::Xms: return "XMS";
	}
	return "UNKNOWN";
}

AllocationRegistry& AllocationRegistry::Instance()
{
	static AllocationRegistry instance;
	return instance;
}

bool AllocationRegistry::IsFull() const
{
	std::lock_guard<std::mutex> lock(mtx);
	return live_addrs.size() >= MaxEntries;
}

void AllocationRegistry::Add(const uint32_t addr, const uint32_t size,
                             const MemoryArea area)
{
	std::lock_guard<std::mutex> lock(mtx);
	live_addrs[addr] = AllocationInfo{size, area};
}

size_t AllocationRegistry::RemoveIf(
        const std::function<bool(uint32_t, const AllocationInfo&)>& is_stale)
{
	std::lock_guard<std::mutex> lock(mtx);
	return std::erase_if(live_addrs, [&](const auto& entry) {
		return is_stale(entry.first, entry.second);
	});
}

std::optional<AllocationInfo> AllocationRegistry::Remove(const uint32_t addr)
{
	std::lock_guard<std::mutex> lock(mtx);
	auto it = live_addrs.find(addr);
	if (it == live_addrs.end()) {
		return std::nullopt;
	}
	auto info = it->second;
	live_addrs.erase(it);
	return info;
}

std::optional<AllocationInfo> AllocationRegistry::Find(const uint32_t addr) const
{
	std::lock_guard<std::mutex> lock(mtx);
	const auto it = live_addrs.find(addr);
	if (it == live_addrs.end()) {
		return std::nullopt;
	}
	return it->second;
}

std::vector<std::pair<uint32_t, AllocationInfo>> AllocationRegistry::List() const
{
	std::lock_guard<std::mutex> lock(mtx);
	std::vector<std::pair<uint32_t, AllocationInfo>> result(live_addrs.begin(),
	                                                        live_addrs.end());
	std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) {
		return a.first < b.first;
	});
	return result;
}

// Both chains DOS_AllocateMemory can walk. Its own loops, and
// DOS_CompressMemory before them, follow size fields until they meet a 'Z'
// block with no bound: a guest-corrupted chain that wraps around hangs the
// emulation thread, and a bad type byte can end
// in E_Exit under mcb_fault_strategy=deny.
static bool DosMcbChainsWellFormed()
{
	if (!McbChainWellFormed(dos.firstMCB, ReadMcbFromGuest)) {
		return false;
	}
	const uint16_t umb_start = dos_infoblock.GetStartOfUMBChain();
	return umb_start != UmbStartSegment ||
	       McbChainWellFormed(umb_start, ReadMcbFromGuest);
}

static McbBlock ReadMcbOfAllocation(const uint32_t addr)
{
	return ReadMcbFromGuest(static_cast<uint16_t>(addr / DosBlockSize - 1));
}

// Drops DOS-area entries whose block the guest has since freed, resized
// or overwritten, so they are neither listed as live nor counted toward
// MaxEntries. Only with the first megabyte mapped: a header that cannot
// be read looks like one that was overwritten.
static void PruneStaleAllocations()
{
	AllocationRegistry::Instance().RemoveIf([](const uint32_t addr,
	                                           const AllocationInfo& info) {
		return info.area != MemoryArea::Xms &&
		       !McbMatchesAllocation(ReadMcbOfAllocation(addr), info);
	});
}

void AllocMemoryCommand::AllocDos()
{
	if (!DosMcbChainsWellFormed()) {
		failure = AllocFailure::McbChainCorrupt;
		return;
	}
	if (area == MemoryArea::Uma &&
	    dos_infoblock.GetStartOfUMBChain() != UmbStartSegment) {
		// The allocator would search conventional memory instead.
		failure = AllocFailure::UmbUnavailable;
		return;
	}

	uint16_t blocks = static_cast<uint16_t>((bytes + DosBlockSize - 1) /
	                                        DosBlockSize);
	const auto old_strategy = DOS_GetMemAllocStrategy();
	uint16_t segment  = 0;

	uint16_t new_strategy = 0;

	switch (area) {
	case MemoryArea::Conv:
		switch (strategy) {
		case AllocStrategy::FirstFit:
			new_strategy = DosMemAllocStrategy::LowMemoryFirstFit;
			break;
		case AllocStrategy::BestFit:
			new_strategy = DosMemAllocStrategy::LowMemoryBestFit;
			break;
		case AllocStrategy::LastFit:
			new_strategy = DosMemAllocStrategy::LowMemoryLastFit;
			break;
		default: assertm(false, "Invalid alloc strategy"); break;
		}
		break;

	case MemoryArea::Uma:
		switch (strategy) {
		case AllocStrategy::FirstFit:
			new_strategy = DosMemAllocStrategy::UmbMemoryFirstFit;
			break;
		case AllocStrategy::BestFit:
			new_strategy = DosMemAllocStrategy::UmbMemoryBestFit;
			break;
		case AllocStrategy::LastFit:
			new_strategy = DosMemAllocStrategy::UmbMemoryLastFit;
			break;
		default: assertm(false, "Invalid alloc strategy"); break;
		}
		break;
	default: assertm(false, "Invalid memory area"); break;
	}

	// The guest did not make this call, so it must not find a DOS error
	// code it never caused.
	const auto saved_errorcode = dos.errorcode;

	DOS_SetMemAllocStrategy(new_strategy);
	const auto ok = DOS_AllocateMemory(&segment, &blocks);
	DOS_SetMemAllocStrategy(old_strategy);

	dos.errorcode = saved_errorcode;

	LOG_DEBUG("API: AllocMemoryCommand(%d): result=%d, %d bytes at segment %04x (DOS allocator)",
	          bytes,
	          ok,
	          blocks * DosBlockSize,
	          segment);

	if (!ok) {
		failure = AllocFailure::InsufficientMemory;
		return;
	}

	// DOS_AllocateMemory hands the block to the running program. See
	// ApiMcbOwner for why it must not stay there.
	DOS_MCB(static_cast<uint16_t>(segment - 1)).SetPSPSeg(ApiMcbOwner);

	addr            = PhysicalMake(segment, 0);
	allocated_bytes = static_cast<uint32_t>(blocks) * DosBlockSize;
}

void AllocMemoryCommand::AllocXms()
{
	auto num_pages = (bytes + MEM_PAGE_SIZE - 1) / MEM_PAGE_SIZE;
	auto handle    = MEM_AllocatePages(num_pages, true);

	// Returns 0 on error or out of memory, nullptr is handled as error below.
	addr            = handle * MEM_PAGE_SIZE;
	allocated_bytes = static_cast<uint32_t>(num_pages) * MEM_PAGE_SIZE;
	LOG_DEBUG("API: AllocMemoryCommand(%d), handle=%d: %d bytes at %p (XMS/page allocator)",
	          bytes,
	          handle,
	          num_pages * MEM_PAGE_SIZE,
	          addr);

	if (!addr) {
		failure = AllocFailure::InsufficientMemory;
	}
}

void AllocMemoryCommand::Execute()
{
	const auto low_memory_mapped = GuestMemory::RealModeAreaMapped();
	const auto is_dos_area       = area < MemoryArea::Xms;

	if (is_dos_area && !low_memory_mapped) {
		failure = AllocFailure::LowMemoryUnmapped;
		return;
	}
	if (low_memory_mapped) {
		PruneStaleAllocations();
	}

	if (AllocationRegistry::Instance().IsFull()) {
		// Refuse rather than mint an address the registry cannot
		// track: FreeMemoryCommand would never be able to free it.
		failure = AllocFailure::RegistryFull;
		return;
	}

	if (is_dos_area) {
		// The DOS allocator uses the plain accessors, at whatever
		// privilege the guest happens to run.
		const GuestMemory::AccessScope low_memory(0, GuestMemory::RealModeAreaBytes);
		AllocDos();
	} else {
		AllocXms();
	}

	if (failure == AllocFailure::None) {
		AllocationRegistry::Instance().Add(addr, allocated_bytes, area);
	}
}

void AllocMemoryCommand::Post(const httplib::Request& req, httplib::Response& res)
{
	const auto j = json::parse(req.body);
	RequireJsonObject(j);

	// DOS memory blocks are counted in paragraphs with a 16-bit count,
	// and AllocMemoryCommand takes the byte count as uint16_t.
	const auto size = RequireJsonInt<uint16_t>(j, "size", 1);

	const auto area = [&]() {
		using enum MemoryArea;

		if (j.contains("area")) {
			auto req_area = RequireJsonString(j, "area");
			upcase(req_area);

			if (req_area == "CONV") {
				return Conv;
			} else if (req_area == "UMA") {
				return Uma;
			} else if (req_area == "XMS") {
				return Xms;
			} else {
				throw std::invalid_argument(
				        "Invalid memory area: " + req_area);
			}
		} else {
			return Conv;
		}
	}();

	const auto strategy = [&]() {
		using enum AllocStrategy;

		if (j.contains("strategy")) {
			auto req_strategy = RequireJsonString(j, "strategy");
			upcase(req_strategy);

			if (req_strategy == "FIRST_FIT") {
				return FirstFit;
			} else if (req_strategy == "BEST_FIT") {
				return BestFit;
			} else if (req_strategy == "LAST_FIT") {
				return LastFit;
			} else {
				throw std::invalid_argument(
				        "Invalid alloc strategy: " + req_strategy);
			}
		} else {
			return BestFit;
		}
	}();

	if (area == MemoryArea::Xms && strategy != AllocStrategy::BestFit) {
		throw std::invalid_argument("XMS allocator only supports best_fit");
	}

	AllocMemoryCommand cmd(size, area, strategy);
	cmd.WaitForCompletion();

	if (cmd.failure == AllocFailure::None) {
		json result;
		result["addr"] = cmd.addr;
		send_json(res, result);
		return;
	}

	if (cmd.failure == AllocFailure::LowMemoryUnmapped) {
		SendLowMemoryNotPresent(res);
		return;
	}

	// error_code/retryable are added by hand to match the shape the
	// central exception handler gives every other route (webserver.cpp's
	// send_error is file-local). Clients tell the causes apart by
	// error_code. None of them clears by waiting, so retryable is false.
	json err;
	switch (cmd.failure) {
	case AllocFailure::RegistryFull:
		res.status   = httplib::StatusCode::ServiceUnavailable_503;
		err["error"] = "allocation registry is full (" +
		               std::to_string(AllocationRegistry::MaxEntries) +
		               " live entries) - free some allocations first";
		err["error_code"] = "registry_full";
		break;
	case AllocFailure::McbChainCorrupt:
		res.status = httplib::StatusCode::Conflict_409;
		err["error"] =
		        "the guest's DOS memory chain is not well formed, so "
		        "the DOS allocator was not run";
		err["error_code"] = "mcb_chain_corrupt";
		break;
	case AllocFailure::UmbUnavailable:
		res.status = httplib::StatusCode::Conflict_409;
		err["error"] =
		        "area UMA is not available: this machine has no upper "
		        "memory blocks";
		err["error_code"] = "umb_unavailable";
		break;
	case AllocFailure::InsufficientMemory:
	case AllocFailure::LowMemoryUnmapped:
	case AllocFailure::None:
		res.status   = httplib::StatusCode::ServiceUnavailable_503;
		err["error"] = "insufficient free memory for this allocation";
		err["error_code"] = "insufficient_memory";
		break;
	}
	err["retryable"] = false;
	send_json(res, err);
}

void FreeMemoryCommand::Execute()
{
	auto& registry = AllocationRegistry::Instance();

	// Looked up before it is removed: a DOS block that cannot be freed
	// right now has to stay registered, or it could never be freed.
	const auto found = registry.Find(addr);
	if (found && found->area != MemoryArea::Xms &&
	    !GuestMemory::RealModeAreaMapped()) {
		page_not_present = true;
		success          = false;
		return;
	}

	const auto removed = registry.Remove(addr);
	if (!removed) {
		// Never allocated through this API (or already freed): never
		// reach DOS_FreeMemory/MEM_ReleasePages with an address the
		// API did not mint, whether that address is simply wrong,
		// out of range, or a double free.
		success = false;
		return;
	}

	if (removed->area != MemoryArea::Xms) {
		// DOS_FreeMemory only looks at the type byte. Type, size and
		// owner together say the block is still the one this API
		// allocated; if the guest freed, resized or overwrote it, the
		// memory may be someone else's by now.
		if (!McbMatchesAllocation(ReadMcbOfAllocation(addr), *removed)) {
			owner_changed = true;
			success       = false;
			return;
		}

		const auto saved_errorcode = dos.errorcode;
		{
			const GuestMemory::AccessScope low_memory(
			        0, GuestMemory::RealModeAreaBytes);
			success = DOS_FreeMemory(
			        static_cast<uint16_t>(addr / DosBlockSize));
		}
		dos.errorcode = saved_errorcode;

		LOG_DEBUG("API: FreeMemoryCommand(%p): success=%d (DOS allocator)",
		          addr,
		          success);
	} else {
		auto free_before = MEM_FreeTotal();
		MEM_ReleasePages(addr / MEM_PAGE_SIZE);

		auto released = static_cast<int64_t>(MEM_FreeTotal()) - free_before;
		success = released > 0;

		LOG_DEBUG("API: FreeMemoryCommand(%p): released=%d (page allocator)",
		          addr,
		          released);
	}
}

void FreeMemoryCommand::Post(const httplib::Request& req, httplib::Response& res)
{
	const auto j = json::parse(req.body);
	RequireJsonObject(j);
	const auto addr = RequireJsonInt<uint32_t>(j, "addr");

	FreeMemoryCommand cmd(addr);
	cmd.WaitForCompletion();

	if (cmd.success) {
		json result;
		result["status"] = "ok";
		result["addr"]   = addr;
		send_json(res, result);
		return;
	}

	if (cmd.page_not_present) {
		SendLowMemoryNotPresent(res);
		return;
	}

	res.status = httplib::StatusCode::BadRequest_400;
	json err;
	// See AllocMemoryCommand::Post's comment on why error_code/retryable
	// are added by hand.
	if (cmd.owner_changed) {
		err["error"] =
		        "the DOS memory block at addr is no longer the one this "
		        "API allocated: the guest has freed, resized or "
		        "overwritten it. Freeing it now could release memory "
		        "that belongs to a running program, so this has been "
		        "refused";
		err["error_code"] = "owner_changed";
	} else {
		err["error"] =
		        "addr was not allocated through this API, was "
		        "already freed, or the engine could not free it";
		err["error_code"] = "not_allocated";
	}
	err["retryable"] = false;
	send_json(res, err);
}

void MemoryAllocationsCommand::Execute()
{
	if (!GuestMemory::RealModeAreaMapped()) {
		page_not_present = true;
		return;
	}
	// dos_infoblock reads the UMB chain start with the plain accessors.
	const GuestMemory::AccessScope low_memory(0, GuestMemory::RealModeAreaBytes);

	PruneStaleAllocations();
	allocations = AllocationRegistry::Instance().List();

	const auto conv_chain  = WalkMcbChain(dos.firstMCB,
	                                      ReadMcbFromGuest,
	                                      MaxMcbWalkBlocks);
	conventional_truncated = McbChainTruncated(conv_chain);

	// With UMBs linked in (DOS_LinkUMBsToMemChain), this walk carries on
	// through the upper memory blocks, which are counted separately
	// below. Conventional memory ends where the UMB chain starts.
	const auto conv_totals  = SumFreeBlocks(conv_chain, UmbStartSegment);
	conventional_free_bytes = conv_totals.free_bytes;
	conventional_largest_block_bytes = conv_totals.largest_block_bytes;

	// GetStartOfUMBChain() reads UmbStartSegment when a UMB chain is
	// linked, or 0xffff when it isn't - nothing in the engine ever
	// writes a third value there, so require exact equality rather than
	// just "not 0xffff", matching DOS_AllocateMemory/
	// DOS_FreeProcessMemory/DOS_LinkUMBsToMemChain's own identical
	// check (dos_memory.cpp). A guest-corrupted or client-mem_write'd
	// value would otherwise pass WalkMcbChain a segment that is not a
	// real chain at all - WalkMcbChain can't tell a coincidentally
	// type-byte-matching garbage read from a genuine MCB, so it would
	// silently fold fabricated bytes into umb_free_bytes rather than
	// failing safe.
	if (const uint16_t umb_start = dos_infoblock.GetStartOfUMBChain();
	    umb_start == UmbStartSegment) {
		const auto umb_chain = WalkMcbChain(umb_start,
		                                    ReadMcbFromGuest,
		                                    MaxMcbWalkBlocks);
		umb_truncated        = McbChainTruncated(umb_chain);
		umb_free_bytes       = SumFreeBlocks(umb_chain).free_bytes;
	}

	xms_free_bytes = MEM_FreeTotal() * MEM_PAGE_SIZE;

	LOG_DEBUG("API: MemoryAllocationsCommand(): %zu live allocations",
	          allocations.size());
}

void MemoryAllocationsCommand::Get(const httplib::Request&, httplib::Response& res)
{
	MemoryAllocationsCommand cmd;
	cmd.WaitForCompletion();

	if (cmd.page_not_present) {
		SendLowMemoryNotPresent(res);
		return;
	}

	json list = json::array();
	for (const auto& [addr, info] : cmd.allocations) {
		json entry;
		entry["addr"] = addr;
		entry["size"] = info.size;
		entry["area"] = std::string(AreaName(info.area));
		list.push_back(entry);
	}

	json j;
	j["allocations"]           = list;
	j["conventionalFreeBytes"] = cmd.conventional_free_bytes;
	j["conventionalLargestBlockBytes"] = cmd.conventional_largest_block_bytes;
	j["conventionalTruncated"] = cmd.conventional_truncated;
	j["umbFreeBytes"]          = cmd.umb_free_bytes;
	j["umbTruncated"]          = cmd.umb_truncated;
	j["xmsFreeBytes"]          = cmd.xms_free_bytes;

	send_json(res, j);
}

} // namespace Webserver
