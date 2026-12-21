// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "webserver/guest_memory.h"

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <gtest/gtest.h>

#include "cpu/cpu.h"
#include "cpu/paging.h"
#include "cpu/registers.h"
#include "debugger/debugger.h"
#include "dosbox_test_fixture.h"
#include "hardware/memory.h"
#include "hardware/port.h"
#include "webserver/private/batch.h"
#include "webserver/private/memory.h"
#include "webserver/private/memory_snapshot.h"

namespace GuestMemory = Webserver::GuestMemory;

namespace {

constexpr uint32_t PageBytes = 4096;

// Physical placement of the test's page tables and data pages, all inside
// the first 4 MiB and clear of the DOS kernel's low memory.
constexpr uint32_t DirectoryPhys = 0x200000;
constexpr uint32_t TablePhys     = 0x201000;

// Linear pages in the first 4 MiB (directory slot 0).
constexpr uint32_t MappedLinear       = 0x300000;
constexpr uint32_t UnmappedLinear     = 0x301000;
constexpr uint32_t RemappedLinear     = 0x302000;
constexpr uint32_t RemappedPhys       = 0x280000;
constexpr uint32_t SupervisorRoLinear = 0x303000;
// Directory slot 1 is left empty, so this misses at the table level.
constexpr uint32_t NoTableLinear = 0x400000;

constexpr uint32_t Present    = 0x1;
constexpr uint32_t Writable   = 0x2;
constexpr uint32_t UserAccess = 0x4;

class GuestMemoryTest : public DOSBoxTestFixture {};

// Builds an identity map of the first 4 MiB with a few deliberate holes
// and turns guest paging on. No guest code ever runs here: if a helper
// were to raise a page fault it would start the guest's (non-existent)
// fault handler and the test would crash or hang instead of failing an
// expectation.
class GuestMemoryPagingTest : public DOSBoxTestFixture {
protected:
	void SetUp() override
	{
		DOSBoxTestFixture::SetUp();
		ASSERT_GE(MEM_TotalPages(), 0x400u)
		        << "test needs at least 4 MiB of emulated memory";

		saved_cpl = cpu.cpl;
		saved_mpl = cpu.mpl;

		for (uint32_t i = 0; i < 1024; ++i) {
			phys_writed(DirectoryPhys + i * 4, 0);
			phys_writed(TablePhys + i * 4,
			            (i << 12) | Present | Writable | UserAccess);
		}
		phys_writed(DirectoryPhys,
		            TablePhys | Present | Writable | UserAccess);

		SetEntry(UnmappedLinear, 0);
		SetEntry(RemappedLinear,
		         RemappedPhys | Present | Writable | UserAccess);
		SetEntry(SupervisorRoLinear, SupervisorRoLinear | Present);

		PAGING_SetDirBase(DirectoryPhys);
		PAGING_Enable(true);
	}

	void TearDown() override
	{
		PAGING_Enable(false);
		cpu.cpl = saved_cpl;
		cpu.mpl = saved_mpl;
		DOSBoxTestFixture::TearDown();
	}

	static void SetEntry(const uint32_t linear, const uint32_t value)
	{
		phys_writed(TablePhys + (linear >> 12) * 4, value);
	}

	Bitu saved_cpl = 0;
	Bitu saved_mpl = 0;
};

TEST_F(GuestMemoryTest, WriteThenReadRoundTrips)
{
	const std::vector<uint8_t> written = {0x11, 0x22, 0x33, 0x44, 0x55};
	ASSERT_TRUE(GuestMemory::Write(MappedLinear, written));

	std::vector<uint8_t> read(written.size());
	ASSERT_TRUE(GuestMemory::Read(MappedLinear, read));
	EXPECT_EQ(read, written);
	EXPECT_EQ(phys_readb(MappedLinear + 4), 0x55);
}

TEST_F(GuestMemoryTest, StringOverloadsRoundTrip)
{
	ASSERT_TRUE(GuestMemory::Write(MappedLinear, std::string_view("abc")));

	std::string read(3, '\0');
	ASSERT_TRUE(GuestMemory::Read(MappedLinear, read));
	EXPECT_EQ(read, "abc");
}

TEST_F(GuestMemoryTest, ScalarReadsAreLittleEndian)
{
	const std::array<uint8_t, 4> bytes = {0x78, 0x56, 0x34, 0x12};
	ASSERT_TRUE(GuestMemory::Write(MappedLinear, bytes));

	EXPECT_EQ(GuestMemory::ReadByte(MappedLinear), uint8_t{0x78});
	EXPECT_EQ(GuestMemory::ReadWord(MappedLinear), uint16_t{0x5678});
	EXPECT_EQ(GuestMemory::ReadDword(MappedLinear), uint32_t{0x12345678});
}

TEST_F(GuestMemoryTest, ScalarReadAcrossAPageBoundary)
{
	const std::array<uint8_t, 4> bytes = {0xef, 0xbe, 0xad, 0xde};
	const uint32_t addr                = MappedLinear + PageBytes - 2;
	ASSERT_TRUE(GuestMemory::Write(addr, bytes));
	EXPECT_EQ(GuestMemory::ReadDword(addr), uint32_t{0xdeadbeef});
}

TEST_F(GuestMemoryTest, EmptyRangeIsANoOp)
{
	EXPECT_TRUE(GuestMemory::IsMapped(MappedLinear, 0));
	EXPECT_TRUE(GuestMemory::Read(MappedLinear, std::span<uint8_t>{}));
	EXPECT_TRUE(GuestMemory::Write(MappedLinear, std::span<const uint8_t>{}));
}

TEST_F(GuestMemoryTest, RangeMustNotWrapTheLinearAddressSpace)
{
	// A 32-bit sum of these wraps to a small, mapped-looking address.
	EXPECT_FALSE(GuestMemory::IsMapped(0xfffffff0, 0x20));
	EXPECT_TRUE(GuestMemory::IsMapped(0xfffffff0, 0x10));
	EXPECT_FALSE(GuestMemory::IsMapped(0, uint64_t{1} << 33));

	std::array<uint8_t, 0x20> buf = {};
	EXPECT_FALSE(GuestMemory::Read(0xfffffff0, buf));
	EXPECT_FALSE(GuestMemory::Write(0xfffffff0, buf));
}

TEST_F(GuestMemoryTest, WithoutPagingEverythingCountsAsMapped)
{
	ASSERT_FALSE(PAGING_Enabled());
	EXPECT_TRUE(GuestMemory::IsMapped(UnmappedLinear, PageBytes));
	EXPECT_TRUE(GuestMemory::IsMapped(NoTableLinear, PageBytes));
}

TEST_F(GuestMemoryTest, AccessScopeLeavesPrivilegeAloneWithoutPaging)
{
	const auto mpl_before = cpu.mpl;
	{
		const GuestMemory::AccessScope scope(MappedLinear, PageBytes);
		EXPECT_EQ(cpu.mpl, mpl_before);
	}
	EXPECT_EQ(cpu.mpl, mpl_before);
}

TEST_F(GuestMemoryPagingTest, IsMappedFollowsThePageTables)
{
	EXPECT_TRUE(GuestMemory::IsMapped(MappedLinear, PageBytes));
	EXPECT_TRUE(GuestMemory::IsMapped(RemappedLinear, 1));
	EXPECT_FALSE(GuestMemory::IsMapped(UnmappedLinear, 1));
	EXPECT_FALSE(GuestMemory::IsMapped(NoTableLinear, 1));

	// One byte into the hole is enough to fail the range.
	EXPECT_TRUE(GuestMemory::IsMapped(UnmappedLinear - 4, 4));
	EXPECT_FALSE(GuestMemory::IsMapped(UnmappedLinear - 4, 5));
	// And a range that spans the hole fails even with both ends mapped.
	EXPECT_FALSE(GuestMemory::IsMapped(MappedLinear, 3 * PageBytes));
}

TEST_F(GuestMemoryPagingTest, ReadOfAnUnmappedPageFailsWithoutFaulting)
{
	constexpr uint32_t Cr2Sentinel = 0xcafe0000;
	paging.cr2                     = Cr2Sentinel;
	const auto exception_before    = cpu.exception.which;

	std::array<uint8_t, 4> buf = {0xaa, 0xaa, 0xaa, 0xaa};
	EXPECT_FALSE(GuestMemory::Read(UnmappedLinear, buf));
	EXPECT_FALSE(GuestMemory::Read(NoTableLinear, buf));
	EXPECT_EQ(buf, (std::array<uint8_t, 4>{0xaa, 0xaa, 0xaa, 0xaa}));

	EXPECT_FALSE(GuestMemory::ReadByte(UnmappedLinear).has_value());
	EXPECT_FALSE(GuestMemory::ReadWord(UnmappedLinear - 1).has_value());
	EXPECT_FALSE(GuestMemory::ReadDword(UnmappedLinear - 2).has_value());

	// No trace of a fault in the state the guest's handler would see.
	EXPECT_EQ(paging.cr2, Cr2Sentinel);
	EXPECT_EQ(cpu.exception.which, exception_before);
	EXPECT_EQ(cpu.mpl, saved_mpl);
}

TEST_F(GuestMemoryPagingTest, WriteOfAnUnmappedPageFailsWithoutFaulting)
{
	constexpr uint32_t Cr2Sentinel = 0xcafe0000;
	paging.cr2                     = Cr2Sentinel;
	phys_writeb(UnmappedLinear, 0x00);

	const std::array<uint8_t, 2> data = {0x5a, 0x5a};
	EXPECT_FALSE(GuestMemory::Write(UnmappedLinear, data));
	EXPECT_FALSE(GuestMemory::Write(NoTableLinear, data));

	EXPECT_EQ(paging.cr2, Cr2Sentinel);
	EXPECT_EQ(cpu.mpl, saved_mpl);
	// The frame an identity map would have used was not written behind
	// the guest's back either.
	EXPECT_EQ(phys_readb(UnmappedLinear), 0x00);
}

TEST_F(GuestMemoryPagingTest, WriteStraddlingIntoAHoleWritesNothing)
{
	const uint32_t addr = UnmappedLinear - 2;
	phys_writeb(addr, 0x01);
	phys_writeb(addr + 1, 0x02);

	const std::array<uint8_t, 4> data = {0xf0, 0xf1, 0xf2, 0xf3};
	EXPECT_FALSE(GuestMemory::Write(addr, data));

	EXPECT_EQ(phys_readb(addr), 0x01);
	EXPECT_EQ(phys_readb(addr + 1), 0x02);
}

TEST_F(GuestMemoryPagingTest, AddressesAreLinearNotPhysical)
{
	phys_writeb(RemappedPhys + 7, 0xab);
	phys_writeb(RemappedLinear + 7, 0xcd);
	EXPECT_EQ(GuestMemory::ReadByte(RemappedLinear + 7), uint8_t{0xab});

	const std::array<uint8_t, 1> data = {0x99};
	ASSERT_TRUE(GuestMemory::Write(RemappedLinear + 7, data));
	EXPECT_EQ(phys_readb(RemappedPhys + 7), 0x99);
	EXPECT_EQ(phys_readb(RemappedLinear + 7), 0xcd);
}

TEST_F(GuestMemoryPagingTest, AccessDoesNotDependOnGuestPrivilege)
{
	// A supervisor-only, read-only page while the guest sits in ring 3:
	// the guest itself would fault on either access.
	cpu.cpl = 3;
	cpu.mpl = 3;
	phys_writeb(SupervisorRoLinear, 0x42);

	EXPECT_EQ(GuestMemory::ReadByte(SupervisorRoLinear), uint8_t{0x42});

	const std::array<uint8_t, 1> data = {0x43};
	EXPECT_TRUE(GuestMemory::Write(SupervisorRoLinear, data));
	EXPECT_EQ(phys_readb(SupervisorRoLinear), 0x43);

	EXPECT_EQ(cpu.cpl, Bitu{3});
	EXPECT_EQ(cpu.mpl, Bitu{3});
}

TEST_F(GuestMemoryPagingTest, AccessLeavesNoSupervisorLinkInTheTlb)
{
	cpu.cpl = 3;
	cpu.mpl = 3;

	// A link made with host rights would let ring 3 guest code read and
	// write this page afterwards without its own protection check.
	ASSERT_TRUE(GuestMemory::ReadByte(SupervisorRoLinear).has_value());
	EXPECT_EQ(get_tlb_read(SupervisorRoLinear), nullptr);

	const std::array<uint8_t, 1> data = {0x01};
	ASSERT_TRUE(GuestMemory::Write(SupervisorRoLinear, data));
	EXPECT_EQ(get_tlb_read(SupervisorRoLinear), nullptr);
	EXPECT_EQ(get_tlb_write(SupervisorRoLinear), nullptr);
}

TEST_F(GuestMemoryPagingTest, AccessScopeGrantsAndRestoresPrivilege)
{
	cpu.cpl = 3;
	cpu.mpl = 3;
	{
		const GuestMemory::AccessScope scope(MappedLinear, PageBytes);
		EXPECT_EQ(cpu.mpl, Bitu{0});
		// Plain accessor, as the disassembler's byte fetcher uses.
		EXPECT_EQ(mem_readb(MappedLinear), phys_readb(MappedLinear));
	}
	EXPECT_EQ(cpu.mpl, Bitu{3});
	EXPECT_EQ(get_tlb_read(MappedLinear), nullptr);
}

TEST_F(GuestMemoryTest, PageNotPresentMessageNamesTheRange)
{
	const auto message = GuestMemory::PageNotPresentMessage(0x1234, 16);
	EXPECT_NE(message.find("0x1234"), std::string::npos);
	EXPECT_NE(message.find("16"), std::string::npos);
	EXPECT_NE(message.find("not present"), std::string::npos);
}

// -- Bytes under armed breakpoints --

using PatchedBytes = std::unordered_map<uint32_t, uint8_t>;

TEST(HideBreakpointPatches, PutsBackTheByteUnderATrap)
{
	std::array<uint8_t, 4> bytes = {0x90, 0xcc, 0x90, 0xcc};
	GuestMemory::HideBreakpointPatches(0x1000,
	                                   bytes,
	                                   PatchedBytes{
	                                           {0x1001, 0x55}
        });

	// The 0xCC at 0x1003 has no breakpoint behind it: a real INT3.
	EXPECT_EQ(bytes, (std::array<uint8_t, 4>{0x90, 0x55, 0x90, 0xcc}));
}

TEST(HideBreakpointPatches, KeepsAByteWrittenOverTheTrap)
{
	// A write through the API replaced the trap after the breakpoint was
	// armed. Handing back the saved byte would undo that write for
	// every reader.
	std::array<uint8_t, 2> bytes = {0x42, 0x90};
	GuestMemory::HideBreakpointPatches(0x1000,
	                                   bytes,
	                                   PatchedBytes{
	                                           {0x1000, 0x55}
        });

	EXPECT_EQ(bytes, (std::array<uint8_t, 2>{0x42, 0x90}));
}

TEST(HideBreakpointPatches, IgnoresAddressesOutsideTheRange)
{
	std::array<uint8_t, 2> bytes = {0xcc, 0xcc};
	const PatchedBytes originals = {
	        {    0x0fff, 0x11},
	        {    0x1002, 0x22},
	        {         0, 0x33},
	        {0xffffffff, 0x44},
	};
	GuestMemory::HideBreakpointPatches(0x1000, bytes, originals);

	EXPECT_EQ(bytes, (std::array<uint8_t, 2>{0xcc, 0xcc}));
}

TEST(HideBreakpointPatches, HandlesARangeAtTheTopOfTheAddressSpace)
{
	// addr + size is 2^32 here. An end computed in 32 bits would be 0
	// and put every address out of range, or none.
	std::array<uint8_t, 2> bytes = {0xcc, 0xcc};
	GuestMemory::HideBreakpointPatches(0xfffffffe,
	                                   bytes,
	                                   PatchedBytes{
	                                           {0xffffffff, 0x77},
                                                   {         1, 0x66}
        });

	EXPECT_EQ(bytes, (std::array<uint8_t, 2>{0xcc, 0x77}));
}

TEST(HideBreakpointPatches, EmptyInputsAreANoOp)
{
	std::array<uint8_t, 1> bytes = {0xcc};
	GuestMemory::HideBreakpointPatches(0, bytes, PatchedBytes{});
	EXPECT_EQ(bytes[0], 0xcc);

	GuestMemory::HideBreakpointPatches(0,
	                                   std::span<uint8_t>{
	},
	                                   PatchedBytes{{0, 0x01}});
}

TEST_F(GuestMemoryTest, ReadReturnsARealTrapByteAsIs)
{
	// No breakpoint is set, so a 0xCC in memory is the program's own.
	const std::array<uint8_t, 3> written = {0x90, 0xcc, 0x90};
	ASSERT_TRUE(GuestMemory::Write(MappedLinear, written));

	std::array<uint8_t, 3> read = {};
	ASSERT_TRUE(GuestMemory::Read(MappedLinear, read));
	EXPECT_EQ(read, written);
	EXPECT_EQ(GuestMemory::ReadByte(MappedLinear + 1), uint8_t{0xcc});
}

#if C_DEBUGGER && !C_HEAVY_DEBUGGER

// -- Armed execute breakpoints --
//
// This build arms an execute breakpoint by writing 0xCC over the first
// byte of the instruction. Every read made for the API has to show the
// instruction, not the trap, and all of them the same.

class ArmedBreakpointTest : public DOSBoxTestFixture {
protected:
	static constexpr uint16_t Segment = 0x2000;
	static constexpr uint32_t Offset  = 0x0100;
	static constexpr uint32_t Address = (Segment << 4) + Offset;
	static constexpr uint8_t Trap     = 0xcc;

	// mov ax, 0x1234 / nop
	static constexpr std::array<uint8_t, 4> Code = {0xb8, 0x34, 0x12, 0x90};

	void SetUp() override
	{
		DOSBoxTestFixture::SetUp();
		DEBUG_DeleteAllBreakpoints();
		for (uint32_t i = 0; i < Code.size(); ++i) {
			mem_writeb(Address + i, Code[i]);
		}
		// The fixture's guest is not paused, so this is armed at once.
		ASSERT_TRUE(DEBUG_AddExecuteBreakpoint(Segment, Offset).has_value());
		ASSERT_EQ(mem_readb(Address), Trap);
	}

	void TearDown() override
	{
		DEBUG_DeleteAllBreakpoints();
		DOSBoxTestFixture::TearDown();
	}
};

TEST_F(ArmedBreakpointTest, ReadsReturnTheInstructionNotTheTrap)
{
	std::array<uint8_t, 4> read = {};
	ASSERT_TRUE(GuestMemory::Read(Address, read));
	EXPECT_EQ(read, Code);

	EXPECT_EQ(GuestMemory::ReadByte(Address), Code[0]);
	EXPECT_EQ(GuestMemory::ReadWord(Address), uint16_t{0x34b8});
	EXPECT_EQ(GuestMemory::ReadDword(Address), uint32_t{0x901234b8});

	// A range that only ends, or only starts, on the patched byte.
	std::array<uint8_t, 2> before = {};
	ASSERT_TRUE(GuestMemory::Read(Address - 1, before));
	EXPECT_EQ(before[1], Code[0]);

	// The guest still has its trap.
	EXPECT_EQ(mem_readb(Address), Trap);
}

TEST_F(ArmedBreakpointTest, EveryReadRouteAgrees)
{
	using namespace Webserver;
	const uint32_t end = Address + Code.size();

	SearchMemoryCommand search(Address, end, Code[0], 1, 16);
	search.Execute();
	ASSERT_EQ(search.Matches().size(), 1u);
	EXPECT_EQ(search.Matches()[0], Address);

	SearchMemoryCommand search_trap(Address, end, Trap, 1, 16);
	search_trap.Execute();
	EXPECT_TRUE(search_trap.Matches().empty());

	ScanMemoryCommand scan(Address, end, ParseScanPattern("B8 34 12"), 16);
	scan.Execute();
	ASSERT_EQ(scan.Matches().size(), 1u);
	EXPECT_EQ(scan.Matches()[0], Address);

	SnapshotRangeReadCommand snapshot(Address, end);
	snapshot.Execute();
	ASSERT_EQ(snapshot.Bytes().size(), Code.size());
	EXPECT_EQ(snapshot.Bytes()[0], Code[0]);

	SnapshotSparseReadCommand sparse({Address}, 2);
	sparse.Execute();
	ASSERT_EQ(sparse.Values().size(), 1u);
	EXPECT_EQ(sparse.Values()[0], uint32_t{0x34b8});

	BatchOp read_op;
	read_op.type   = BatchOpType::MemRead;
	read_op.offset = Address;
	read_op.length = 1;
	BatchCommand batch({read_op}, true);
	batch.Execute();
	ASSERT_EQ(batch.Results().size(), 1u);
	ASSERT_EQ(batch.Results()[0].status, BatchOpStatus::Ok);
	EXPECT_EQ(batch.Results()[0].data,
	          std::string(1, static_cast<char>(Code[0])));
}

TEST_F(ArmedBreakpointTest, CompareAndSwapComparesAgainstTheInstruction)
{
	using namespace Webserver;

	// What a client read is what it has to send back as 'expected'.
	BatchOp cas;
	cas.type     = BatchOpType::MemCas;
	cas.offset   = Address;
	cas.expected = std::string(1, static_cast<char>(Trap));
	cas.data     = "\x01";
	BatchCommand stale({cas}, true);
	stale.Execute();
	ASSERT_EQ(stale.Results()[0].status, BatchOpStatus::Conflict);
	EXPECT_EQ(stale.Results()[0].conflict_data,
	          std::string(1, static_cast<char>(Code[0])));
	EXPECT_EQ(mem_readb(Address), Trap);

	cas.expected = std::string(1, static_cast<char>(Code[0]));
	BatchCommand fresh({cas}, true);
	fresh.Execute();
	EXPECT_EQ(fresh.Results()[0].status, BatchOpStatus::Ok);
	EXPECT_EQ(GuestMemory::ReadByte(Address), uint8_t{0x01});
}

TEST_F(ArmedBreakpointTest, AWriteOverTheTrapIsReadBackAndSurvivesDisarming)
{
	const std::array<uint8_t, 1> patch = {0x42};
	ASSERT_TRUE(GuestMemory::Write(Address, patch));

	// Not the byte the breakpoint saved: that one is history now.
	EXPECT_EQ(GuestMemory::ReadByte(Address), uint8_t{0x42});
	// And the breakpoint is still there to fire
	EXPECT_EQ(mem_readb(Address), Trap);
	EXPECT_TRUE(DEBUG_ListBreakpoints().front().active);

	const auto armed = DEBUG_DisarmBreakpoints();
	EXPECT_EQ(mem_readb(Address), 0x42);

	DEBUG_RearmBreakpoints(armed);
	EXPECT_EQ(mem_readb(Address), Trap);
	EXPECT_EQ(GuestMemory::ReadByte(Address), uint8_t{0x42});

	DEBUG_DeleteAllBreakpoints();
	EXPECT_EQ(mem_readb(Address), 0x42);
}

// Reads hide the trap, so a client that writes back what it read used to
// take the breakpoint out without knowing.
TEST_F(ArmedBreakpointTest, WritingBackWhatWasReadKeepsTheBreakpoint)
{
	std::array<uint8_t, Code.size()> read = {};
	ASSERT_TRUE(GuestMemory::Read(Address, read));
	ASSERT_TRUE(GuestMemory::Write(Address, read));

	EXPECT_EQ(mem_readb(Address), Trap);
	for (uint32_t i = 1; i < Code.size(); ++i) {
		EXPECT_EQ(mem_readb(Address + i), Code[i]) << i;
	}
	DEBUG_DeleteAllBreakpoints();
	EXPECT_EQ(mem_readb(Address), Code[0]);
}

// Traps at the first, a middle and the last byte of one write
TEST_F(ArmedBreakpointTest, AWriteSpanningSeveralTrapsWritesEverythingElse)
{
	ASSERT_TRUE(DEBUG_AddExecuteBreakpoint(Segment, Offset + 2).has_value());
	ASSERT_TRUE(DEBUG_AddExecuteBreakpoint(Segment, Offset + 3).has_value());

	const std::array<uint8_t, 4> data = {0x11, 0x22, 0x33, 0x44};
	ASSERT_TRUE(GuestMemory::Write(Address, data));

	EXPECT_EQ(mem_readb(Address), Trap);
	EXPECT_EQ(mem_readb(Address + 1), 0x22);
	EXPECT_EQ(mem_readb(Address + 2), Trap);
	EXPECT_EQ(mem_readb(Address + 3), Trap);

	std::array<uint8_t, 4> read = {};
	ASSERT_TRUE(GuestMemory::Read(Address, read));
	EXPECT_EQ(read, data);

	DEBUG_DeleteAllBreakpoints();
	for (uint32_t i = 0; i < data.size(); ++i) {
		EXPECT_EQ(mem_readb(Address + i), data[i]) << i;
	}
}

// The one value that could not be told from the trap used to be dropped
// at disarm
TEST_F(ArmedBreakpointTest, WritingATrapByteUnderTheTrapIsKept)
{
	const std::array<uint8_t, 1> int3 = {Trap};
	ASSERT_TRUE(GuestMemory::Write(Address, int3));
	DEBUG_DeleteAllBreakpoints();
	EXPECT_EQ(mem_readb(Address), Trap);
}

TEST_F(ArmedBreakpointTest, ATrapByteWithoutABreakpointIsLeftAlone)
{
	// A real INT3 next to the armed breakpoint.
	mem_writeb(Address + 1, Trap);

	std::array<uint8_t, 2> read = {};
	ASSERT_TRUE(GuestMemory::Read(Address, read));
	EXPECT_EQ(read[0], Code[0]);
	EXPECT_EQ(read[1], Trap);

	DEBUG_DeleteAllBreakpoints();
	ASSERT_TRUE(GuestMemory::Read(Address, read));
	EXPECT_EQ(read[0], Code[0]);
	EXPECT_EQ(read[1], Trap);
}

#endif // C_DEBUGGER && !C_HEAVY_DEBUGGER

// -- The first megabyte --

TEST_F(GuestMemoryTest, RealModeAreaIsMappedWithoutPaging)
{
	ASSERT_FALSE(PAGING_Enabled());
	EXPECT_TRUE(GuestMemory::RealModeAreaMapped());
}

TEST_F(GuestMemoryPagingTest, RealModeAreaNeedsEveryPageBelowOneMegabyte)
{
	EXPECT_TRUE(GuestMemory::RealModeAreaMapped());

	// The last page of the area and the first one past it.
	constexpr uint32_t LastPage  = 0xff000;
	constexpr uint32_t FirstPast = 0x100000;

	SetEntry(FirstPast, 0);
	PAGING_ClearTLB();
	EXPECT_TRUE(GuestMemory::RealModeAreaMapped());

	SetEntry(LastPage, 0);
	PAGING_ClearTLB();
	EXPECT_FALSE(GuestMemory::RealModeAreaMapped());

	SetEntry(LastPage, LastPage | Present | Writable | UserAccess);
	SetEntry(0, 0);
	PAGING_ClearTLB();
	EXPECT_FALSE(GuestMemory::RealModeAreaMapped());
}

// -- Untrapped port access --

constexpr io_port_t TestPort = 0x0e80;

class UntrappedPortTest : public DOSBoxTestFixture {
protected:
	void SetUp() override
	{
		DOSBoxTestFixture::SetUp();
		IO_RegisterReadHandler(
		        TestPort,
		        [this](io_port_t, io_width_t) -> io_val_t {
			        ++reads;
			        return 0x5a;
		        },
		        io_width_t::byte);
		IO_RegisterWriteHandler(
		        TestPort,
		        [this](io_port_t, const io_val_t val, io_width_t) {
			        last_written = val;
		        },
		        io_width_t::byte);

		saved_flags = reg_flags;
		saved_pmode = cpu.pmode;
	}

	void TearDown() override
	{
		reg_flags = saved_flags;
		cpu.pmode = saved_pmode;
		IO_FreeReadHandler(TestPort, io_width_t::byte);
		IO_FreeWriteHandler(TestPort, io_width_t::byte);
		DOSBoxTestFixture::TearDown();
	}

	int reads             = 0;
	io_val_t last_written = 0;
	uint32_t saved_flags  = 0;
	bool saved_pmode      = false;
};

TEST_F(UntrappedPortTest, ReachesThePortHandlers)
{
	EXPECT_EQ(IO_ReadByteUntrapped(TestPort), 0x5a);
	EXPECT_EQ(reads, 1);

	IO_WriteByteUntrapped(TestPort, 0xa5);
	EXPECT_EQ(last_written, 0xa5u);
}

TEST_F(UntrappedPortTest, IgnoresTheV86MonitorTrap)
{
	// V86 mode with no usable I/O permission bitmap: IO_ReadB/IO_WriteB
	// would treat every port as trapped, inject #GP and run the guest
	// nested. The untrapped variants must go straight to the handlers
	// and leave the guest's registers alone.
	cpu.pmode = true;
	reg_flags |= FLAG_VM;

	const auto eip_before = reg_eip;
	const auto cs_before  = SegValue(cs);
	const auto eax_before = reg_eax;
	const auto edx_before = reg_edx;

	EXPECT_EQ(IO_ReadByteUntrapped(TestPort), 0x5a);
	IO_WriteByteUntrapped(TestPort, 0x3c);

	EXPECT_EQ(reads, 1);
	EXPECT_EQ(last_written, 0x3cu);
	EXPECT_EQ(reg_eip, eip_before);
	EXPECT_EQ(SegValue(cs), cs_before);
	EXPECT_EQ(reg_eax, eax_before);
	EXPECT_EQ(reg_edx, edx_before);
}

} // namespace
