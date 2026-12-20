// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "webserver/private/dos.h"

#include <algorithm>

#include <gtest/gtest.h>

#include "cpu/cpu.h"
#include "cpu/paging.h"
#include "dos/dos.h"
#include "dos/dos_memory.h"
#include "dosbox_test_fixture.h"
#include "hardware/memory.h"

using Webserver::AllocationInfo;
using Webserver::AllocationRegistry;
using Webserver::AllocFailure;
using Webserver::AllocMemoryCommand;
using Webserver::AllocStrategy;
using Webserver::ApiMcbOwner;
using Webserver::AreaName;
using Webserver::FreeMemoryCommand;
using Webserver::McbBlock;
using Webserver::McbMatchesAllocation;
using Webserver::MemoryAllocationsCommand;
using Webserver::MemoryArea;

namespace {

class AllocRegistryTest : public ::testing::Test {
protected:
	AllocationRegistry reg;
};

TEST_F(AllocRegistryTest, RemoveFailsForAnAddressNeverAdded)
{
	// The exact bug this registry closes: FreeMemoryCommand must not
	// reach DOS_FreeMemory/MEM_ReleasePages for an address the API
	// never minted, whether that address is simply wrong, or chosen to
	// index MEM_ReleasePages' handle vector out of bounds.
	EXPECT_FALSE(reg.Remove(0x1234));
	EXPECT_FALSE(reg.Remove(0xFFFFFFFF));
}

TEST_F(AllocRegistryTest, AddThenRemoveSucceedsExactlyOnce)
{
	reg.Add(0x1000, 256, MemoryArea::Conv);
	EXPECT_TRUE(reg.Remove(0x1000));
	// Second free of the same address: must not silently succeed
	// (a double free reaching MEM_ReleasePages would corrupt the
	// allocator's free list).
	EXPECT_FALSE(reg.Remove(0x1000));
}

TEST_F(AllocRegistryTest, TracksMultipleIndependentAddresses)
{
	reg.Add(0x1000, 16, MemoryArea::Conv);
	reg.Add(0x2000, 16, MemoryArea::Conv);
	reg.Add(0x3000, 16, MemoryArea::Conv);
	EXPECT_TRUE(reg.Remove(0x2000));
	EXPECT_TRUE(reg.Remove(0x1000));
	EXPECT_TRUE(reg.Remove(0x3000));
}

TEST_F(AllocRegistryTest, AddingTheSameAddressTwiceStaysRemovableOnce)
{
	// AllocMemoryCommand::Execute() only calls Add() after a successful
	// allocation, so a repeat Add() for the same address would mean two
	// distinct allocations happened to return the same address (the
	// allocator's problem, not the registry's) - either way, Remove()
	// must still only ever free once.
	reg.Add(0x1000, 16, MemoryArea::Conv);
	reg.Add(0x1000, 16, MemoryArea::Conv);
	EXPECT_TRUE(reg.Remove(0x1000));
	EXPECT_FALSE(reg.Remove(0x1000));
}

TEST_F(AllocRegistryTest, NotFullBelowCapacity)
{
	EXPECT_FALSE(reg.IsFull());
	reg.Add(0x1000, 16, MemoryArea::Conv);
	EXPECT_FALSE(reg.IsFull());
}

TEST_F(AllocRegistryTest, FullAtCapacityRefusesFurtherAllocation)
{
	for (size_t i = 0; i < AllocationRegistry::MaxEntries; ++i) {
		ASSERT_FALSE(reg.IsFull());
		reg.Add(static_cast<uint32_t>(0x10000 + i * 4), 16, MemoryArea::Conv);
	}
	EXPECT_TRUE(reg.IsFull());
}

TEST_F(AllocRegistryTest, RemovingBelowCapacityAgain)
{
	for (size_t i = 0; i < AllocationRegistry::MaxEntries; ++i) {
		reg.Add(static_cast<uint32_t>(0x10000 + i * 4), 16, MemoryArea::Conv);
	}
	ASSERT_TRUE(reg.IsFull());
	EXPECT_TRUE(reg.Remove(0x10000));
	EXPECT_FALSE(reg.IsFull());
}

TEST_F(AllocRegistryTest, ListReportsTheSizeAndAreaEachEntryWasAddedWith)
{
	reg.Add(0x1000, 4096, MemoryArea::Conv);
	reg.Add(0x2000, 64, MemoryArea::Xms);

	const auto list = reg.List();
	ASSERT_EQ(list.size(), 2u);

	auto conv = std::find_if(list.begin(), list.end(), [](const auto& e) {
		return e.first == 0x1000;
	});
	ASSERT_NE(conv, list.end());
	EXPECT_EQ(conv->second.size, 4096u);
	EXPECT_EQ(conv->second.area, MemoryArea::Conv);

	auto xms = std::find_if(list.begin(), list.end(), [](const auto& e) {
		return e.first == 0x2000;
	});
	ASSERT_NE(xms, list.end());
	EXPECT_EQ(xms->second.size, 64u);
	EXPECT_EQ(xms->second.area, MemoryArea::Xms);
}

TEST_F(AllocRegistryTest, ListIsSortedByAddressAscendingRegardlessOfInsertOrder)
{
	reg.Add(0x3000, 16, MemoryArea::Conv);
	reg.Add(0x1000, 16, MemoryArea::Conv);
	reg.Add(0x2000, 16, MemoryArea::Conv);

	const auto list = reg.List();
	ASSERT_EQ(list.size(), 3u);
	EXPECT_TRUE(std::is_sorted(list.begin(),
	                           list.end(),
	                           [](const auto& a, const auto& b) {
		                           return a.first < b.first;
	                           }));
}

TEST_F(AllocRegistryTest, ReAddingAnAddressReplacesItsSizeAndArea)
{
	// Only reachable if an address were ever handed back out after
	// being freed and re-allocated with different parameters - List()
	// must reflect the live allocation, not a stale first Add().
	reg.Add(0x1000, 16, MemoryArea::Conv);
	reg.Add(0x1000, 32, MemoryArea::Uma);

	const auto list = reg.List();
	ASSERT_EQ(list.size(), 1u);
	EXPECT_EQ(list[0].second.size, 32u);
	EXPECT_EQ(list[0].second.area, MemoryArea::Uma);
}

TEST_F(AllocRegistryTest, FindLeavesTheEntryInPlace)
{
	EXPECT_FALSE(reg.Find(0x1000).has_value());

	reg.Add(0x1000, 256, MemoryArea::Uma);

	const auto found = reg.Find(0x1000);
	ASSERT_TRUE(found.has_value());
	EXPECT_EQ(found->size, 256u);
	EXPECT_EQ(found->area, MemoryArea::Uma);
	EXPECT_FALSE(reg.Find(0x1001).has_value());

	EXPECT_TRUE(reg.Find(0x1000).has_value());
	EXPECT_TRUE(reg.Remove(0x1000).has_value());
	EXPECT_FALSE(reg.Find(0x1000).has_value());
}

TEST_F(AllocRegistryTest, RemoveReturnsTheRemovedEntry)
{
	// FreeMemoryCommand::Execute checks it against the block's MCB
	// before freeing a Conv/Uma block.
	reg.Add(0x1000, 256, MemoryArea::Conv);
	const auto removed = reg.Remove(0x1000);
	ASSERT_TRUE(removed);
	EXPECT_EQ(removed->size, 256u);
	EXPECT_EQ(removed->area, MemoryArea::Conv);
}

TEST_F(AllocRegistryTest, RemoveIfDropsOnlyWhatThePredicateNames)
{
	reg.Add(0x1000, 16, MemoryArea::Conv);
	reg.Add(0x2000, 32, MemoryArea::Uma);
	reg.Add(0x110000, 4096, MemoryArea::Xms);

	const auto removed = reg.RemoveIf(
	        [](const uint32_t, const AllocationInfo& info) {
		        return info.area != MemoryArea::Xms;
	        });
	EXPECT_EQ(removed, 2u);

	const auto list = reg.List();
	ASSERT_EQ(list.size(), 1u);
	EXPECT_EQ(list[0].first, 0x110000u);

	EXPECT_EQ(reg.RemoveIf([](const uint32_t, const AllocationInfo&) {
		return false;
	}),
	          0u);
	EXPECT_EQ(reg.List().size(), 1u);
}

TEST_F(AllocRegistryTest, PruningStaleEntriesMakesRoomUnderTheCap)
{
	// Entries for blocks the guest has since released used to stay and
	// count toward MaxEntries until the registry refused everything.
	for (size_t i = 0; i < AllocationRegistry::MaxEntries; ++i) {
		reg.Add(static_cast<uint32_t>(0x10000 + i * 16), 16, MemoryArea::Conv);
	}
	ASSERT_TRUE(reg.IsFull());

	reg.RemoveIf([](const uint32_t addr, const AllocationInfo&) {
		return addr >= 0x10100;
	});
	EXPECT_FALSE(reg.IsFull());
	EXPECT_EQ(reg.List().size(), 16u);
}

// -- McbMatchesAllocation --
//
// What stands between memory/free and DOS_FreeMemory, which itself only
// looks at the type byte.

McbBlock ApiBlock(const uint16_t size_paras)
{
	McbBlock mcb;
	mcb.segment     = 0x0FFF;
	mcb.type        = 0x4D;
	mcb.psp_segment = ApiMcbOwner;
	mcb.size_paras  = size_paras;
	return mcb;
}

TEST(McbMatchesAllocationTest, AcceptsTheBlockAsAllocated)
{
	const AllocationInfo info{256, MemoryArea::Conv};
	EXPECT_TRUE(McbMatchesAllocation(ApiBlock(16), info));

	auto last = ApiBlock(16);
	last.type = 0x5A;
	EXPECT_TRUE(McbMatchesAllocation(last, info));
}

TEST(McbMatchesAllocationTest, RejectsABlockOwnedByAProgram)
{
	// The case the old PSP comparison could not tell apart: a program
	// relaunched at the same PSP segment allocates a block of the same
	// size at the same place. API blocks are never owned by a program,
	// so any program's PSP is a mismatch.
	const AllocationInfo info{256, MemoryArea::Conv};
	for (const uint16_t psp :
	     {uint16_t{0x0850}, uint16_t{0x1234}, uint16_t{0xFFFF}}) {
		auto mcb        = ApiBlock(16);
		mcb.psp_segment = psp;
		EXPECT_FALSE(McbMatchesAllocation(mcb, info)) << psp;
	}
}

TEST(McbMatchesAllocationTest, RejectsAFreedBlock)
{
	auto mcb        = ApiBlock(16);
	mcb.psp_segment = 0x0000;
	EXPECT_FALSE(McbMatchesAllocation(mcb, AllocationInfo{256, MemoryArea::Conv}));
}

TEST(McbMatchesAllocationTest, RejectsAChangedSize)
{
	const AllocationInfo info{256, MemoryArea::Conv};
	EXPECT_FALSE(McbMatchesAllocation(ApiBlock(15), info));
	EXPECT_FALSE(McbMatchesAllocation(ApiBlock(17), info));
	EXPECT_FALSE(McbMatchesAllocation(ApiBlock(0), info));
	EXPECT_FALSE(McbMatchesAllocation(ApiBlock(0xFFFF), info));
}

TEST(McbMatchesAllocationTest, RejectsABadTypeByte)
{
	// Program data where the header used to be.
	const AllocationInfo info{256, MemoryArea::Conv};
	for (const uint8_t type :
	     {uint8_t{0x00}, uint8_t{0x4C}, uint8_t{0x5B}, uint8_t{0xFF}}) {
		auto mcb = ApiBlock(16);
		mcb.type = type;
		EXPECT_FALSE(McbMatchesAllocation(mcb, info))
		        << static_cast<int>(type);
	}
}

TEST(McbMatchesAllocationTest, ApiOwnerIsTheDosSystemOwner)
{
	// DOS_FreeProcessMemory frees blocks whose owner equals the exiting
	// program's PSP segment. 0x0008 is never one.
	EXPECT_EQ(ApiMcbOwner, 0x0008);
}

// -- AllocMemoryCommand::Post / FreeMemoryCommand::Post: request parsing --
//
// Rejections happen before a Command is built, so no Bridge is needed.

void ExpectAllocRejected(const char* body)
{
	httplib::Request req;
	req.body = body;
	httplib::Response res;
	EXPECT_THROW(AllocMemoryCommand::Post(req, res), std::invalid_argument)
	        << body;
}

void ExpectFreeRejected(const char* body)
{
	httplib::Request req;
	req.body = body;
	httplib::Response res;
	EXPECT_THROW(FreeMemoryCommand::Post(req, res), std::invalid_argument)
	        << body;
}

TEST(AllocMemoryHandler, RejectsSizesThatWouldBeConverted)
{
	// 1.9 used to allocate one byte.
	ExpectAllocRejected(R"({"size": 1.9})");
	ExpectAllocRejected(R"({"size": 0})");
	ExpectAllocRejected(R"({"size": -1})");
	ExpectAllocRejected(R"({"size": 65536})");
	// 2^32 + 16 used to pass the range check as 16.
	ExpectAllocRejected(R"({"size": 4294967312})");
	ExpectAllocRejected(R"({"size": 18446744073709551615})");
	ExpectAllocRejected(R"({"size": 1e300})");
	ExpectAllocRejected(R"({"size": true})");
	ExpectAllocRejected(R"({"size": "16"})");
	ExpectAllocRejected(R"({"size": null})");
	ExpectAllocRejected("{}");
	ExpectAllocRejected("[]");
}

TEST(AllocMemoryHandler, RejectsBadAreaAndStrategy)
{
	ExpectAllocRejected(R"({"size": 16, "area": "HMA"})");
	ExpectAllocRejected(R"({"size": 16, "area": 5})");
	ExpectAllocRejected(R"({"size": 16, "strategy": "WORST_FIT"})");
	ExpectAllocRejected(R"({"size": 16, "strategy": true})");
	ExpectAllocRejected(R"({"size": 16, "area": "XMS", "strategy": "FIRST_FIT"})");
}

TEST(FreeMemoryHandler, RejectsAddressesThatWouldBeConverted)
{
	ExpectFreeRejected(R"({"addr": -1})");
	// 2^32 + 0x1000 used to free 0x1000.
	ExpectFreeRejected(R"({"addr": 4294971392})");
	ExpectFreeRejected(R"({"addr": 18446744073709551615})");
	ExpectFreeRejected(R"({"addr": 4096.5})");
	ExpectFreeRejected(R"({"addr": true})");
	ExpectFreeRejected(R"({"addr": "4096"})");
	ExpectFreeRejected("{}");
	ExpectFreeRejected("[]");
}

TEST(AreaNameTest, MapsEveryMemoryAreaToItsRequestBodyName)
{
	EXPECT_EQ(AreaName(MemoryArea::Conv), "CONV");
	EXPECT_EQ(AreaName(MemoryArea::Uma), "UMA");
	EXPECT_EQ(AreaName(MemoryArea::Xms), "XMS");
}

// -- The commands against a booted DOS --
//
// Execute() is what the Bridge runs on the emulation thread. Called
// directly here, with DOS set up by the fixture.

class AllocCommandTest : public DOSBoxTestFixture {
protected:
	void SetUp() override
	{
		DOSBoxTestFixture::SetUp();
		ClearRegistry();
	}
	void TearDown() override
	{
		ClearRegistry();
		DOSBoxTestFixture::TearDown();
	}

	static void ClearRegistry()
	{
		AllocationRegistry::Instance().RemoveIf(
		        [](const uint32_t, const AllocationInfo&) {
			        return true;
		        });
	}

	static uint32_t Allocate(const uint16_t bytes,
	                         const MemoryArea area = MemoryArea::Conv)
	{
		AllocMemoryCommand cmd(bytes, area, AllocStrategy::BestFit);
		cmd.Execute();
		EXPECT_EQ(cmd.Failure(), AllocFailure::None);
		EXPECT_NE(cmd.Addr(), 0u);
		return cmd.Addr();
	}

	static DOS_MCB McbOf(const uint32_t addr)
	{
		return DOS_MCB(static_cast<uint16_t>(addr / 16 - 1));
	}
};

TEST_F(AllocCommandTest, BlockIsOwnedByTheSystemNotTheRunningProgram)
{
	const auto addr = Allocate(256);
	const auto mcb  = McbOf(addr);

	EXPECT_EQ(mcb.GetPSPSeg(), ApiMcbOwner);
	EXPECT_NE(mcb.GetPSPSeg(), dos.psp());
	EXPECT_EQ(mcb.GetSize(), 16);

	const auto list = AllocationRegistry::Instance().List();
	ASSERT_EQ(list.size(), 1u);
	EXPECT_EQ(list[0].first, addr);
	EXPECT_EQ(list[0].second.size, 256u);
}

TEST_F(AllocCommandTest, FreeReleasesTheBlockExactlyOnce)
{
	const auto addr = Allocate(256);

	FreeMemoryCommand first(addr);
	first.Execute();
	EXPECT_TRUE(first.Succeeded());
	EXPECT_EQ(McbOf(addr).GetPSPSeg(), MCB_FREE);

	FreeMemoryCommand second(addr);
	second.Execute();
	EXPECT_FALSE(second.Succeeded());
	EXPECT_FALSE(second.OwnerChanged());
}

TEST_F(AllocCommandTest, BlockOutlivesTheProgramThatWasRunning)
{
	// What DOS does when a program exits. With the block owned by that
	// program it was freed here behind the registry's back, and the
	// address could later belong to someone else while still listed.
	const auto addr = Allocate(256);

	DOS_FreeProcessMemory(dos.psp());

	EXPECT_EQ(McbOf(addr).GetPSPSeg(), ApiMcbOwner);
	EXPECT_EQ(AllocationRegistry::Instance().List().size(), 1u);

	FreeMemoryCommand cmd(addr);
	cmd.Execute();
	EXPECT_TRUE(cmd.Succeeded());
}

TEST_F(AllocCommandTest, FreeRefusesABlockAProgramNowOwns)
{
	// The guest released the block and a program allocated the same
	// paragraphs again: same segment, same size, valid type byte.
	const auto addr    = Allocate(256);
	const auto segment = static_cast<uint16_t>(addr / 16);

	ASSERT_TRUE(DOS_FreeMemory(segment));
	uint16_t blocks      = 16;
	uint16_t new_segment = 0;
	DOS_SetMemAllocStrategy(0);
	ASSERT_TRUE(DOS_AllocateMemory(&new_segment, &blocks));
	ASSERT_EQ(new_segment, segment);
	ASSERT_EQ(McbOf(addr).GetPSPSeg(), dos.psp());

	FreeMemoryCommand cmd(addr);
	cmd.Execute();
	EXPECT_FALSE(cmd.Succeeded());
	EXPECT_TRUE(cmd.OwnerChanged());
	EXPECT_EQ(McbOf(addr).GetPSPSeg(), dos.psp());
	EXPECT_TRUE(AllocationRegistry::Instance().List().empty());
}

TEST_F(AllocCommandTest, FreeRefusesABlockWhoseSizeChanged)
{
	const auto addr = Allocate(256);
	McbOf(addr).SetSize(8);

	FreeMemoryCommand cmd(addr);
	cmd.Execute();
	EXPECT_FALSE(cmd.Succeeded());
	EXPECT_TRUE(cmd.OwnerChanged());
	EXPECT_EQ(McbOf(addr).GetPSPSeg(), ApiMcbOwner);
}

TEST_F(AllocCommandTest, FreeRefusesABlockWhoseHeaderWasOverwritten)
{
	const auto addr = Allocate(256);
	McbOf(addr).SetType(0x00);

	FreeMemoryCommand cmd(addr);
	cmd.Execute();
	EXPECT_FALSE(cmd.Succeeded());
	EXPECT_TRUE(cmd.OwnerChanged());
}

TEST_F(AllocCommandTest, ListingDropsBlocksTheGuestFreed)
{
	const auto kept = Allocate(256);
	const auto gone = Allocate(256);
	ASSERT_TRUE(DOS_FreeMemory(static_cast<uint16_t>(gone / 16)));

	MemoryAllocationsCommand cmd;
	cmd.Execute();

	ASSERT_EQ(cmd.allocations.size(), 1u);
	EXPECT_EQ(cmd.allocations[0].first, kept);
	EXPECT_EQ(AllocationRegistry::Instance().List().size(), 1u);
}

TEST_F(AllocCommandTest, AllocatingDropsStaleEntriesBeforeCheckingTheCap)
{
	const auto gone = Allocate(256);
	ASSERT_TRUE(DOS_FreeMemory(static_cast<uint16_t>(gone / 16)));

	// Filler entries without a block behind them are stale as well.
	for (size_t i = 1; i < AllocationRegistry::MaxEntries; ++i) {
		AllocationRegistry::Instance().Add(static_cast<uint32_t>(
		                                           0x20000 + i * 32),
		                                   16,
		                                   MemoryArea::Conv);
	}
	ASSERT_TRUE(AllocationRegistry::Instance().IsFull());

	AllocMemoryCommand cmd(256, MemoryArea::Conv, AllocStrategy::BestFit);
	cmd.Execute();
	EXPECT_EQ(cmd.Failure(), AllocFailure::None);
	EXPECT_EQ(AllocationRegistry::Instance().List().size(), 1u);
}

TEST_F(AllocCommandTest, RefusesAChainThatWrapsInsteadOfHanging)
{
	// An 'M' block of 0xFFFF paragraphs points back at itself. The DOS
	// allocator would walk it forever with the Bridge mutex held.
	DOS_MCB first(dos.firstMCB);
	const auto saved_size = first.GetSize();
	const auto saved_type = first.GetType();
	first.SetType(0x4D);
	first.SetSize(0xFFFF);

	AllocMemoryCommand cmd(256, MemoryArea::Conv, AllocStrategy::BestFit);
	cmd.Execute();

	first.SetSize(saved_size);
	first.SetType(saved_type);

	EXPECT_EQ(cmd.Failure(), AllocFailure::McbChainCorrupt);
	EXPECT_EQ(cmd.Addr(), 0u);
	EXPECT_TRUE(AllocationRegistry::Instance().List().empty());
}

TEST_F(AllocCommandTest, RefusesAChainWithABadTypeByte)
{
	// Under mcb_fault_strategy=deny the allocator's triage would end the
	// emulator.
	DOS_MCB first(dos.firstMCB);
	const auto saved_type = first.GetType();
	first.SetType(0x21);

	AllocMemoryCommand cmd(256, MemoryArea::Conv, AllocStrategy::FirstFit);
	cmd.Execute();

	first.SetType(saved_type);

	EXPECT_EQ(cmd.Failure(), AllocFailure::McbChainCorrupt);
	EXPECT_EQ(cmd.Addr(), 0u);
}

TEST_F(AllocCommandTest, FailedAllocationLeavesTheGuestsDosErrorCodeAlone)
{
	constexpr uint16_t Sentinel = 0x0042;
	dos.errorcode               = Sentinel;

	// Conventional memory is 640 KiB at most.
	auto failure = AllocFailure::None;
	for (int i = 0; i < 16 && failure == AllocFailure::None; ++i) {
		AllocMemoryCommand cmd(65535, MemoryArea::Conv, AllocStrategy::FirstFit);
		cmd.Execute();
		failure = cmd.Failure();
	}

	EXPECT_EQ(failure, AllocFailure::InsufficientMemory);
	EXPECT_EQ(dos.errorcode, Sentinel);
}

TEST_F(AllocCommandTest, UmaWithoutAnUpperMemoryChainFailsInsteadOfUsingConventional)
{
	const auto saved = dos_infoblock.GetStartOfUMBChain();
	dos_infoblock.SetStartOfUMBChain(0xffff);

	AllocMemoryCommand cmd(256, MemoryArea::Uma, AllocStrategy::BestFit);
	cmd.Execute();

	dos_infoblock.SetStartOfUMBChain(saved);

	EXPECT_EQ(cmd.Failure(), AllocFailure::UmbUnavailable);
	EXPECT_EQ(cmd.Addr(), 0u);
	EXPECT_TRUE(AllocationRegistry::Instance().List().empty());
}

TEST_F(AllocCommandTest, UmaAllocatesAboveConventionalMemoryWhenThereIsAChain)
{
	if (dos_infoblock.GetStartOfUMBChain() != UmbStartSegment) {
		GTEST_SKIP() << "test machine has no upper memory blocks";
	}
	const auto addr = Allocate(256, MemoryArea::Uma);
	EXPECT_GE(addr, 0xA0000u);
	EXPECT_EQ(McbOf(addr).GetPSPSeg(), ApiMcbOwner);
}

TEST_F(AllocCommandTest, ConventionalFreeBytesDoNotIncludeLinkedUmbs)
{
	if (dos_infoblock.GetStartOfUMBChain() != UmbStartSegment) {
		GTEST_SKIP() << "test machine has no upper memory blocks";
	}

	MemoryAllocationsCommand unlinked;
	unlinked.Execute();
	ASSERT_GT(unlinked.umb_free_bytes, 0u);

	ASSERT_TRUE(DOS_LinkUMBsToMemChain(1));
	MemoryAllocationsCommand linked;
	linked.Execute();
	DOS_LinkUMBsToMemChain(0);

	// The upper memory block used to be counted under both.
	EXPECT_EQ(linked.conventional_free_bytes, unlinked.conventional_free_bytes);
	EXPECT_EQ(linked.conventional_largest_block_bytes,
	          unlinked.conventional_largest_block_bytes);
	EXPECT_EQ(linked.umb_free_bytes, unlinked.umb_free_bytes);
}

// -- With guest paging on --
//
// The DOS allocator and the MCB helpers use the plain accessors. Run from
// a Bridge command over a page that is not present, or not accessible at
// the guest's current privilege, they would raise a page fault in a guest
// that made no such access. No guest code runs here, so a fault shows up
// as a crash or a hang rather than a failed expectation.

class AllocPagingTest : public AllocCommandTest {
protected:
	static constexpr uint32_t DirectoryPhys = 0x200000;
	static constexpr uint32_t TablePhys     = 0x201000;
	static constexpr uint32_t Present       = 0x1;
	static constexpr uint32_t Writable      = 0x2;
	static constexpr uint32_t UserAccess    = 0x4;
	static constexpr uint32_t LowPages      = 0x100;

	void SetUp() override
	{
		AllocCommandTest::SetUp();
		ASSERT_GE(MEM_TotalPages(), 0x400u)
		        << "test needs at least 4 MiB of emulated memory";
		saved_cpl = cpu.cpl;
		saved_mpl = cpu.mpl;
	}

	void TearDown() override
	{
		PAGING_Enable(false);
		cpu.cpl = saved_cpl;
		cpu.mpl = saved_mpl;
		AllocCommandTest::TearDown();
	}

	// Identity map of the first 4 MiB, the first megabyte with
	// `low_flags`.
	static void EnablePaging(const uint32_t low_flags)
	{
		for (uint32_t i = 0; i < 1024; ++i) {
			const auto flags = (i < LowPages)
			                         ? low_flags
			                         : (Present | Writable | UserAccess);
			phys_writed(DirectoryPhys + i * 4, 0);
			phys_writed(TablePhys + i * 4, (i << 12) | flags);
		}
		phys_writed(DirectoryPhys,
		            TablePhys | Present | Writable | UserAccess);
		PAGING_SetDirBase(DirectoryPhys);
		PAGING_Enable(true);
	}

	static void SetLowPage(const uint32_t page, const uint32_t flags)
	{
		phys_writed(TablePhys + page * 4, (page << 12) | flags);
		PAGING_ClearTLB();
	}

	Bitu saved_cpl = 0;
	Bitu saved_mpl = 0;
};

TEST_F(AllocPagingTest, WorksWithLowMemoryMapped)
{
	EnablePaging(Present | Writable | UserAccess);

	const auto addr = Allocate(256);

	MemoryAllocationsCommand list;
	list.Execute();
	EXPECT_FALSE(list.page_not_present);
	ASSERT_EQ(list.allocations.size(), 1u);
	EXPECT_GT(list.conventional_free_bytes, 0u);

	FreeMemoryCommand free_cmd(addr);
	free_cmd.Execute();
	EXPECT_TRUE(free_cmd.Succeeded());
}

TEST_F(AllocPagingTest, WorksFromRing3OverSupervisorOnlyLowMemory)
{
	// Present, but a ring 3 access to it faults.
	EnablePaging(Present | Writable);
	cpu.cpl = 3;
	cpu.mpl = 3;

	const auto addr = Allocate(256);
	Allocate(64, MemoryArea::Xms);

	MemoryAllocationsCommand list;
	list.Execute();
	EXPECT_FALSE(list.page_not_present);
	EXPECT_EQ(list.allocations.size(), 2u);

	FreeMemoryCommand free_cmd(addr);
	free_cmd.Execute();
	EXPECT_TRUE(free_cmd.Succeeded());

	EXPECT_EQ(cpu.cpl, Bitu{3});
	EXPECT_EQ(cpu.mpl, Bitu{3});
}

TEST_F(AllocPagingTest, DosAreasAreRefusedWhileLowMemoryIsNotMapped)
{
	EnablePaging(Present | Writable | UserAccess);
	// Any one page is enough, here the one with the first MCB.
	SetLowPage(dos.firstMCB >> 8, 0);

	constexpr uint32_t Cr2Sentinel = 0xcafe0000;
	paging.cr2                     = Cr2Sentinel;

	for (const auto area : {MemoryArea::Conv, MemoryArea::Uma}) {
		AllocMemoryCommand cmd(256, area, AllocStrategy::BestFit);
		cmd.Execute();
		EXPECT_EQ(cmd.Failure(), AllocFailure::LowMemoryUnmapped);
		EXPECT_EQ(cmd.Addr(), 0u);
	}
	EXPECT_TRUE(AllocationRegistry::Instance().List().empty());

	MemoryAllocationsCommand list;
	list.Execute();
	EXPECT_TRUE(list.page_not_present);

	EXPECT_EQ(paging.cr2, Cr2Sentinel);
}

TEST_F(AllocPagingTest, XmsStillAllocatesWhileLowMemoryIsNotMapped)
{
	EnablePaging(Present | Writable | UserAccess);
	SetLowPage(0, 0);

	const auto addr = Allocate(4096, MemoryArea::Xms);

	FreeMemoryCommand free_cmd(addr);
	free_cmd.Execute();
	EXPECT_TRUE(free_cmd.Succeeded());
	EXPECT_FALSE(free_cmd.PageNotPresent());
}

TEST_F(AllocPagingTest, UnmappedLowMemoryDoesNotCostALiveAllocation)
{
	EnablePaging(Present | Writable | UserAccess);
	const auto addr      = Allocate(256);
	const auto mcb_page  = (addr - 16) >> 12;
	const auto all_flags = Present | Writable | UserAccess;

	SetLowPage(mcb_page, 0);

	// Its header cannot be read right now. Taken for overwritten, the
	// entry would be dropped here and the block could never be freed.
	MemoryAllocationsCommand list;
	list.Execute();
	EXPECT_TRUE(list.page_not_present);

	AllocMemoryCommand xms(4096, MemoryArea::Xms, AllocStrategy::BestFit);
	xms.Execute();
	EXPECT_EQ(xms.Failure(), AllocFailure::None);

	FreeMemoryCommand refused(addr);
	refused.Execute();
	EXPECT_FALSE(refused.Succeeded());
	EXPECT_TRUE(refused.PageNotPresent());
	EXPECT_FALSE(refused.OwnerChanged());
	EXPECT_TRUE(AllocationRegistry::Instance().Find(addr).has_value());

	SetLowPage(mcb_page, all_flags);

	FreeMemoryCommand freed(addr);
	freed.Execute();
	EXPECT_TRUE(freed.Succeeded());
	EXPECT_FALSE(freed.PageNotPresent());
}

TEST_F(AllocPagingTest, FreeOfAnUnknownAddressIsNotAPagingMatter)
{
	EnablePaging(Present | Writable | UserAccess);
	SetLowPage(0, 0);

	// Not allocated through the API: says so, whatever the mapping.
	FreeMemoryCommand cmd(0x1000);
	cmd.Execute();
	EXPECT_FALSE(cmd.Succeeded());
	EXPECT_FALSE(cmd.PageNotPresent());
}

} // namespace
