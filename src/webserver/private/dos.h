// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#ifndef DOSBOX_WEBSERVER_DOS_H
#define DOSBOX_WEBSERVER_DOS_H

#include "webserver/bridge.h"

#include <array>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "hardware/memory.h"
#include "http/http.h"
#include "ints/ems.h"
#include "ints/xms.h"

namespace Webserver {

struct McbBlock {
	uint16_t segment     = 0;
	uint8_t type         = 0;
	uint16_t psp_segment = 0;
	uint16_t size_paras  = 0;
	std::string filename = {};
	bool is_last         = false;
};

using McbReader = std::function<McbBlock(uint16_t segment)>;

// The block described by the 16 header bytes found at `segment`. Fewer
// bytes give a block of type 0, which no chain walk accepts. The name
// stops at its first NUL or after eight characters.
//
// Exposed for testing.
McbBlock DecodeMcbHeader(uint16_t segment, std::span<const uint8_t> raw);

// Upper bound on blocks followed in one walk of a guest MCB chain. Real
// chains hold a few dozen blocks.
constexpr int MaxMcbWalkBlocks = 1000;

// Follows the chain from `start_segment` until its 'Z' block. Stops early,
// leaving the chain without a last block, on a bad type byte, after
// `max_blocks`, or when a block's size would carry the walk past segment
// 0xFFFF.
std::vector<McbBlock> WalkMcbChain(uint16_t start_segment,
                                   const McbReader& reader, int max_blocks);

// A block's type the way dos/internals reports it: "M" for a block with
// more behind it, "Z" for the last one. The walk only ever keeps those
// two; anything else comes out as "?" and never as a raw byte, which
// need not be printable.
//
// Exposed for testing.
std::string McbTypeLetter(uint8_t type);

// True when the walk stopped before a proper terminating ('Z') block -
// either max_blocks was hit, or an invalid type byte aborted it early.
// Either way, `chain` is not the whole picture: a caller summing or
// searching it (free-memory totals, dos/internals' memoryMap) should
// surface that rather than silently reporting a partial result as
// complete.
bool McbChainTruncated(const std::vector<McbBlock>& chain);

// True when the chain at `start_segment` reaches its 'Z' block within
// MaxMcbWalkBlocks. The DOS allocator must not be run on a chain that
// fails this: it walks with no bound of its own.
bool McbChainWellFormed(uint16_t start_segment, const McbReader& reader);

struct McbFreeTotals {
	uint32_t free_bytes          = 0;
	uint32_t largest_block_bytes = 0;
};

// Free bytes in the blocks of `chain` that start below `end_segment`.
McbFreeTotals SumFreeBlocks(const std::vector<McbBlock>& chain,
                            uint16_t end_segment = 0xFFFF);

// Get pointers to interesting data structures, this command is just to prevent
// breakages if these ever change and users hard-code these offsets. It's not
// a place to pull random info that can also be read by the client from these
// addresses directly.
class DosInternalsCommand : public Command {
	PhysPt list_of_lists             = {};
	PhysPt dos_swappable_area        = {};
	PhysPt first_shell               = {};
	std::vector<McbBlock> memory_map = {};
	bool memory_map_truncated        = false;
	// The guest has paging on and part of its first megabyte, where the
	// MCB chain lives, is not mapped. Nothing was read.
	bool page_not_present = false;

public:
	void Execute() override;
	static void Get(const httplib::Request& req, httplib::Response& res);
};

// A DOS handle's raw 8-byte name field (ems.h's EmsHandleInfo::name)
// is not NUL-terminated and may hold arbitrary bytes (uninitialized,
// or leftover from a previous handle) - stop at the first NUL or
// non-printable byte, matching how DOS itself treats it as an 8-char
// field, not a C string. A pure function (not a Command) so it's
// unit-testable with synthetic byte arrays.
std::string SanitizeDosHandleName(const std::array<char, 8>& raw);

class EmsInternalsCommand : public Command {
	EmsStatus status                   = {};
	std::vector<EmsHandleInfo> handles = {};

public:
	void Execute() override;
	static void Get(const httplib::Request& req, httplib::Response& res);
};

class XmsInternalsCommand : public Command {
	XmsStatus status                   = {};
	std::vector<XmsHandleInfo> handles = {};

public:
	void Execute() override;
	static void Get(const httplib::Request& req, httplib::Response& res);
};

enum class MemoryArea { Conv, Uma, Xms };

enum class AllocStrategy { FirstFit, BestFit, LastFit };

// The name AllocMemoryCommand::Post accepts/reports for each MemoryArea
// value ("CONV"/"UMA"/"XMS") - shared with MemoryAllocationsCommand so
// a listed allocation's area matches what a caller would have sent to
// mem_alloc.
std::string_view AreaName(MemoryArea area);

struct AllocationInfo {
	// Bytes actually reserved (paragraph/page-rounded), not the raw
	// request size - what DOS/the page allocator itself thinks it gave
	// out, matching the LOG_DEBUG lines in AllocDos/AllocXms.
	uint32_t size   = 0;
	MemoryArea area = MemoryArea::Conv;
};

// MCB owner given to every block allocated in the Conv and Uma areas: the
// value DOS uses for memory that belongs to the system (MCB_DOS).
//
// DOS_AllocateMemory hands a new block to whichever program is running.
// Left like that, DOS_FreeProcessMemory takes the block back when that
// program exits without this registry hearing of it, and a relaunched
// program gets the same PSP segment, so an owner check cannot tell the
// API's block from one the new program allocated at the same place.
// Owned by the system instead, a block lives until memory/free releases
// it, whatever programs start or exit in between.
constexpr uint16_t ApiMcbOwner = 0x0008;

// True when `mcb`, the header in front of a Conv/Uma allocation, still
// describes that allocation: valid type byte, the recorded size, owned
// by ApiMcbOwner. False once the guest has freed, resized or overwritten
// the block.
bool McbMatchesAllocation(const McbBlock& mcb, const AllocationInfo& info);

// Tracks addresses this API has allocated and not yet freed, so
// FreeMemoryCommand can refuse to reach DOS_FreeMemory/MEM_ReleasePages
// with an address the API never minted. Without this gate, an
// unvalidated address from the request body reaches
// MEM_ReleasePages(addr / MEM_PAGE_SIZE), which indexes its internal
// handle vector with no bounds check.
//
// Mutex-guarded even though today's only callers (AllocMemoryCommand
// and FreeMemoryCommand::Execute) are already serialized on the
// emulation thread via the Bridge, matching FreezeRegistry's pattern in
// case that changes.
class AllocationRegistry {
public:
	static constexpr size_t MaxEntries = 4096;

	bool IsFull() const;
	void Add(uint32_t addr, uint32_t size, MemoryArea area);

	// nullopt if addr was never allocated through this API, or was
	// already freed - the caller must not proceed to free it. Otherwise
	// the removed entry, so the caller can still check it against the
	// block's MCB (McbMatchesAllocation) without a second lookup of an
	// entry this call has already erased.
	std::optional<AllocationInfo> Remove(uint32_t addr);

	// The entry for addr, left in place. nullopt as for Remove().
	std::optional<AllocationInfo> Find(uint32_t addr) const;

	// Every currently-live allocation, address ascending - the order is
	// otherwise unspecified (unordered_map iteration), and a stable
	// order matters for a route a caller might poll repeatedly.
	std::vector<std::pair<uint32_t, AllocationInfo>> List() const;

	// Removes every entry `is_stale` returns true for and returns how
	// many went. `is_stale` runs with the registry locked and must not
	// call back into it.
	size_t RemoveIf(const std::function<bool(uint32_t, const AllocationInfo&)>& is_stale);

	static AllocationRegistry& Instance();

private:
	mutable std::mutex mtx                                  = {};
	std::unordered_map<uint32_t, AllocationInfo> live_addrs = {};
};

enum class AllocFailure {
	None,
	// AllocationRegistry::MaxEntries live allocations already.
	RegistryFull,
	InsufficientMemory,
	// The guest's MCB chain does not reach a proper end, so the DOS
	// allocator was not run on it.
	McbChainCorrupt,
	// Area Uma on a machine without an upper memory chain.
	UmbUnavailable,
	// Area Conv or Uma while the guest has paging on and part of its
	// first megabyte is not mapped: the DOS allocator would raise a page
	// fault in the guest.
	LowMemoryUnmapped,
};

class AllocMemoryCommand : public Command {
public:
	AllocMemoryCommand(const uint16_t bytes, const MemoryArea area,
	                   const AllocStrategy strategy)
	        : area(area),
	          strategy(strategy),
	          bytes(bytes)

	{}

	void Execute() override;
	static void Post(const httplib::Request& req, httplib::Response& res);

	// Physical address of the new block. 0 unless Failure() is None.
	uint32_t Addr() const
	{
		return addr;
	}
	AllocFailure Failure() const
	{
		return failure;
	}

private:
	MemoryArea area          = {};
	AllocStrategy strategy   = AllocStrategy::BestFit;
	uint32_t addr            = 0;
	uint16_t bytes           = 0;
	uint32_t allocated_bytes = 0;
	AllocFailure failure     = AllocFailure::None;

	void AllocDos();
	void AllocXms();
};

class FreeMemoryCommand : public Command {
public:
	FreeMemoryCommand(const uint32_t addr) : addr(addr) {}

	void Execute() override;
	static void Post(const httplib::Request& req, httplib::Response& res);

	bool Succeeded() const
	{
		return success;
	}
	bool OwnerChanged() const
	{
		return owner_changed;
	}
	bool PageNotPresent() const
	{
		return page_not_present;
	}

private:
	uint32_t addr = 0;
	bool success  = false;
	// Set instead of success staying false for the ordinary "never
	// allocated/already freed" case, so Post can report the more
	// specific reason: the block's MCB no longer matches the allocation
	// (McbMatchesAllocation). The name is the error_code clients know.
	bool owner_changed = false;
	// A Conv/Uma block while part of the guest's first megabyte is not
	// mapped. The block is still allocated and still in the registry.
	bool page_not_present = false;
};

// Free-memory totals plus a snapshot of what this API has allocated -
// deliberately not part of DosInternalsCommand (dos/internals exists to
// hand out pointers, not to aggregate information already readable from
// the memory it points at).
class MemoryAllocationsCommand : public Command {
public:
	void Execute() override;
	static void Get(const httplib::Request& req, httplib::Response& res);

	std::vector<std::pair<uint32_t, AllocationInfo>> allocations = {};

	uint32_t conventional_free_bytes          = 0;
	uint32_t conventional_largest_block_bytes = 0;
	bool conventional_truncated               = false;

	uint32_t umb_free_bytes = 0;
	bool umb_truncated      = false;

	uint32_t xms_free_bytes = 0;

	// Part of the guest's first megabyte is not mapped, so the MCB
	// chains could not be read. Nothing above is filled in.
	bool page_not_present = false;
};

} // namespace Webserver

#endif // DOSBOX_WEBSERVER_DOS_H
