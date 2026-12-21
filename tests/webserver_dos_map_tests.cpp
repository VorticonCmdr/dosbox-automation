// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "webserver/private/dos.h"

#include <array>
#include <cstdint>
#include <span>
#include <string_view>

#include <gtest/gtest.h>

using Webserver::DecodeMcbHeader;
using Webserver::MaxMcbWalkBlocks;
using Webserver::McbBlock;
using Webserver::McbChainTruncated;
using Webserver::McbChainWellFormed;
using Webserver::SanitizeDosHandleName;
using Webserver::SumFreeBlocks;
using Webserver::WalkMcbChain;

namespace {

TEST(DosMap, WalksToEndingBlock)
{
	std::vector<McbBlock> synthetic = {
	        {0x0100, 0x4D, 0x0008, 0x000B, "COMMAND", false},
	        {0x010C, 0x5A, 0x0000, 0x0010, "", false},
	};
	size_t idx = 0;
	auto reader = [&](uint16_t) -> McbBlock {
		return synthetic[idx++];
	};
	auto chain = WalkMcbChain(0x0100, reader, 100);
	ASSERT_EQ(chain.size(), 2u);
	EXPECT_EQ(chain[0].psp_segment, 0x0008u);
	EXPECT_EQ(chain[0].filename, "COMMAND");
	EXPECT_FALSE(chain[0].is_last);
	EXPECT_TRUE(chain[1].is_last);
}

TEST(DosMap, StopsAtMaxBlocksOnCorruptChain)
{
	auto reader = [&](uint16_t) -> McbBlock {
		return {0x0100, 0x4D, 0x0008, 0x0001, "", false};
	};
	auto chain = WalkMcbChain(0x0100, reader, 10);
	EXPECT_EQ(chain.size(), 10u);
}

TEST(DosMap, StopsOnInvalidType)
{
	std::vector<McbBlock> synthetic = {
	        {0x0100, 0x4D, 0x0008, 0x000B, "", false},
	        {0x010C, 0x00, 0x0000, 0x0010, "", false},
	};
	size_t idx = 0;
	auto reader = [&](uint16_t) -> McbBlock {
		return synthetic[idx++];
	};
	auto chain = WalkMcbChain(0x0100, reader, 100);
	EXPECT_EQ(chain.size(), 1u);
}

TEST(DosMap, SingleEndingBlock)
{
	auto reader = [&](uint16_t) -> McbBlock {
		return {0x0100, 0x5A, 0x0000, 0x0010, "FREE", false};
	};
	auto chain = WalkMcbChain(0x0100, reader, 100);
	ASSERT_EQ(chain.size(), 1u);
	EXPECT_TRUE(chain[0].is_last);
	EXPECT_EQ(chain[0].filename, "FREE");
}

// dos/internals documents memoryMap[].type as the letter, and used to
// send the byte as a number.
TEST(McbTypeLetterTest, OnlyTheTwoChainTypesHaveALetter)
{
	EXPECT_EQ(Webserver::McbTypeLetter(0x4D), "M");
	EXPECT_EQ(Webserver::McbTypeLetter(0x5A), "Z");
	for (const int other :
	     {0x00, 0x01, 0x0A, 0x22, 0x4C, 0x5B, 0x6D, 0x7A, 0x80, 0xFF}) {
		EXPECT_EQ(Webserver::McbTypeLetter(static_cast<uint8_t>(other)), "?")
		        << other;
	}
}

TEST(McbChainTruncatedTest, FalseForAProperlyTerminatedChain)
{
	std::vector<McbBlock> chain = {
	        {0x0100, 0x4D, 0x0008, 0x000B, "COMMAND", false},
	        {0x010C, 0x5A, 0x0000, 0x0010,        "",  true},
	};
	EXPECT_FALSE(McbChainTruncated(chain));
}

TEST(McbChainTruncatedTest, TrueWhenTheWalkHitTheMaxBlocksCap)
{
	auto reader = [&](uint16_t) -> McbBlock {
		return {0x0100, 0x4D, 0x0008, 0x0001, "", false};
	};
	auto chain = WalkMcbChain(0x0100, reader, 10);
	EXPECT_TRUE(McbChainTruncated(chain));
}

TEST(McbChainTruncatedTest, TrueWhenAnInvalidTypeByteAbortedTheWalk)
{
	std::vector<McbBlock> synthetic = {
	        {0x0100, 0x4D, 0x0008, 0x000B, "", false},
	        {0x010C, 0x00, 0x0000, 0x0010, "", false},
	};
	size_t idx  = 0;
	auto reader = [&](uint16_t) -> McbBlock { return synthetic[idx++]; };
	auto chain  = WalkMcbChain(0x0100, reader, 100);
	EXPECT_TRUE(McbChainTruncated(chain));
}

TEST(McbChainTruncatedTest, TrueForAnEmptyChain)
{
	EXPECT_TRUE(McbChainTruncated({}));
}

TEST(SanitizeDosHandleNameTest, FullEightCharName)
{
	std::array<char, 8> raw = {'T', 'E', 'S', 'T', 'P', 'R', 'O', 'G'};
	EXPECT_EQ(SanitizeDosHandleName(raw), "TESTPROG");
}

TEST(SanitizeDosHandleNameTest, StopsAtEmbeddedNul)
{
	std::array<char, 8> raw = {'A', 'B', 'C', '\0', 'D', 'E', 'F', 'G'};
	EXPECT_EQ(SanitizeDosHandleName(raw), "ABC");
}

TEST(SanitizeDosHandleNameTest, StopsAtNonPrintableByte)
{
	std::array<char, 8> raw = {
	        'A', 'B', static_cast<char>(0x01), 'C', 'D', 'E', 'F', 'G'};
	EXPECT_EQ(SanitizeDosHandleName(raw), "AB");
}

TEST(SanitizeDosHandleNameTest, EmptyForAllZeroBytes)
{
	std::array<char, 8> raw = {};
	EXPECT_EQ(SanitizeDosHandleName(raw), "");
}

TEST(SanitizeDosHandleNameTest, HighBitBytesAreNonPrintable)
{
	std::array<char, 8> raw = {
	        static_cast<char>(0xFF), 'A', 'B', 'C', 'D', 'E', 'F', 'G'};
	EXPECT_EQ(SanitizeDosHandleName(raw), "");
}

// -- Chains a guest can build to trap an unbounded walker --

TEST(DosMap, StopsWhenABlockRunsPastTheLastSegment)
{
	// An 'M' block of 0xFFFF paragraphs: segment + size + 1 wraps to
	// the very same segment, so DOS's own walk never ends.
	int reads   = 0;
	auto reader = [&](uint16_t) -> McbBlock {
		++reads;
		return {0, 0x4D, 0x0008, 0xFFFF, "", false};
	};
	const auto chain = WalkMcbChain(0x0100, reader, 1000);
	EXPECT_EQ(reads, 1);
	ASSERT_EQ(chain.size(), 1u);
	EXPECT_TRUE(McbChainTruncated(chain));
}

TEST(DosMap, StopsWhenAWrapWouldLandOnAnEarlierBlock)
{
	// 0xF000 + 0x1FFF + 1 wraps to 0x1000, back at the first block: a
	// two-block loop with valid type bytes all the way.
	auto reader = [](const uint16_t seg) -> McbBlock {
		if (seg == 0x1000) {
			return {0, 0x4D, 0x0008, 0xDFFF, "", false};
		}
		return {0, 0x4D, 0x0008, 0x1FFF, "", false};
	};
	const auto chain = WalkMcbChain(0x1000, reader, 1000);
	ASSERT_EQ(chain.size(), 2u);
	EXPECT_EQ(chain[1].segment, 0xF000);
	EXPECT_TRUE(McbChainTruncated(chain));
}

TEST(DosMap, ABlockEndingExactlyAtTheLastSegmentIsFollowed)
{
	auto reader = [](const uint16_t seg) -> McbBlock {
		if (seg == 0xFFFF) {
			return {0, 0x5A, 0x0000, 0x0000, "", false};
		}
		return {0, 0x4D, 0x0008, static_cast<uint16_t>(0xFFFF - seg - 1), "", false};
	};
	const auto chain = WalkMcbChain(0x1000, reader, 1000);
	ASSERT_EQ(chain.size(), 2u);
	EXPECT_EQ(chain[1].segment, 0xFFFF);
	EXPECT_FALSE(McbChainTruncated(chain));
}

TEST(McbChainWellFormedTest, TrueForAChainThatReachesItsEnd)
{
	auto reader = [](const uint16_t seg) -> McbBlock {
		if (seg == 0x0100) {
			return {0, 0x4D, 0x0008, 0x000B, "", false};
		}
		return {0, 0x5A, 0x0000, 0x0010, "", false};
	};
	EXPECT_TRUE(McbChainWellFormed(0x0100, reader));
}

TEST(McbChainWellFormedTest, FalseForABadTypeByte)
{
	// Under mcb_fault_strategy=deny the DOS allocator's triage can end
	// the emulator on one of these.
	auto reader = [](const uint16_t seg) -> McbBlock {
		if (seg == 0x0100) {
			return {0, 0x4D, 0x0008, 0x000B, "", false};
		}
		return {0, 0xFF, 0x0000, 0x0010, "", false};
	};
	EXPECT_FALSE(McbChainWellFormed(0x0100, reader));

	auto garbage = [](uint16_t) -> McbBlock {
		return {0, 0x00, 0x0000, 0x0000, "", false};
	};
	EXPECT_FALSE(McbChainWellFormed(0x0100, garbage));
}

TEST(McbChainWellFormedTest, FalseForAChainThatWraps)
{
	auto reader = [](uint16_t) -> McbBlock {
		return {0, 0x4D, 0x0000, 0xFFFF, "", false};
	};
	EXPECT_FALSE(McbChainWellFormed(0x0100, reader));
}

TEST(McbChainWellFormedTest, FalseForAChainLongerThanTheBound)
{
	// Zero-size 'M' blocks: each step moves one paragraph, valid all
	// the way, and far more of them than any real chain has.
	int reads   = 0;
	auto reader = [&](uint16_t) -> McbBlock {
		++reads;
		return {0, 0x4D, 0x0000, 0x0000, "", false};
	};
	EXPECT_FALSE(McbChainWellFormed(0x0100, reader));
	EXPECT_EQ(reads, MaxMcbWalkBlocks);
}

// -- SumFreeBlocks --

TEST(SumFreeBlocksTest, AddsFreeBlocksAndTracksTheLargest)
{
	const std::vector<McbBlock> chain = {
	        {0x0100, 0x4D, 0x0008, 0x0010, "", false},
	        {0x0111, 0x4D, 0x0000, 0x0020, "", false},
	        {0x0132, 0x4D, 0x0850, 0x0100, "", false},
	        {0x0233, 0x5A, 0x0000, 0x0040, "",  true},
	};
	const auto totals = SumFreeBlocks(chain);
	EXPECT_EQ(totals.free_bytes, (0x20u + 0x40u) * 16);
	EXPECT_EQ(totals.largest_block_bytes, 0x40u * 16);
}

TEST(SumFreeBlocksTest, StopsAtTheEndSegment)
{
	// The conventional chain with UMBs linked in: its last block is an
	// 'M', followed by the system block covering video memory at 0x9FFF
	// and the free upper memory block. Counting that one as conventional
	// memory reported it twice, here and under umbFreeBytes.
	const std::vector<McbBlock> chain = {
	        {0x0100, 0x4D, 0x0850, 0x1000,   "", false},
	        {0x1101, 0x4D, 0x0000, 0x8EFD,   "", false},
	        {0x9FFF, 0x4D, 0x0008, 0x3000, "SC", false},
	        {0xD000, 0x5A, 0x0000, 0x1FFF,   "",  true},
	};
	const auto conventional = SumFreeBlocks(chain, 0x9FFF);
	EXPECT_EQ(conventional.free_bytes, 0x8EFDu * 16);
	EXPECT_EQ(conventional.largest_block_bytes, 0x8EFDu * 16);

	const auto everything = SumFreeBlocks(chain);
	EXPECT_EQ(everything.free_bytes, (0x8EFDu + 0x1FFFu) * 16);
}

TEST(SumFreeBlocksTest, EmptyChainIsZero)
{
	const auto totals = SumFreeBlocks({});
	EXPECT_EQ(totals.free_bytes, 0u);
	EXPECT_EQ(totals.largest_block_bytes, 0u);
}

// -- DecodeMcbHeader --

std::array<uint8_t, 16> McbHeader(const uint8_t type, const uint16_t owner,
                                  const uint16_t size_paras,
                                  const std::string_view name)
{
	std::array<uint8_t, 16> raw = {};
	raw[0]                      = type;
	raw[1]                      = static_cast<uint8_t>(owner & 0xff);
	raw[2]                      = static_cast<uint8_t>(owner >> 8);
	raw[3]                      = static_cast<uint8_t>(size_paras & 0xff);
	raw[4]                      = static_cast<uint8_t>(size_paras >> 8);
	for (size_t i = 0; i < name.size() && i < 8; ++i) {
		raw[8 + i] = static_cast<uint8_t>(name[i]);
	}
	return raw;
}

TEST(DecodeMcbHeaderTest, ReadsTheLittleEndianFields)
{
	const auto block = DecodeMcbHeader(0x1234,
	                                   McbHeader(0x4D, 0xABCD, 0x8001, "COMMAND"));

	EXPECT_EQ(block.segment, 0x1234);
	EXPECT_EQ(block.type, 0x4D);
	EXPECT_EQ(block.psp_segment, 0xABCD);
	EXPECT_EQ(block.size_paras, 0x8001);
	EXPECT_EQ(block.filename, "COMMAND");
	EXPECT_FALSE(block.is_last);
}

TEST(DecodeMcbHeaderTest, NameIsCutAtEightCharactersWithoutATerminator)
{
	// All eight name bytes in use: nothing after them may be read as
	// part of the name.
	const auto block = DecodeMcbHeader(0, McbHeader(0x5A, 0, 0, "ABCDEFGH"));
	EXPECT_EQ(block.filename, "ABCDEFGH");
}

TEST(DecodeMcbHeaderTest, NameStopsAtTheFirstNul)
{
	auto raw = McbHeader(0x4D, 0, 0, "AB");
	raw[11]  = 'X';
	EXPECT_EQ(DecodeMcbHeader(0, raw).filename, "AB");
}

TEST(DecodeMcbHeaderTest, ShortInputIsNotABlock)
{
	const auto raw = McbHeader(0x4D, 0x0008, 0x0010, "X");

	const auto block = DecodeMcbHeader(0x0100, std::span(raw).first(15));
	EXPECT_EQ(block.segment, 0x0100);
	EXPECT_EQ(block.type, 0);
	EXPECT_EQ(block.size_paras, 0);
	EXPECT_TRUE(block.filename.empty());

	EXPECT_EQ(DecodeMcbHeader(0, {}).type, 0);
}

TEST(DecodeMcbHeaderTest, AnUnreadableHeaderEndsTheWalkAsTruncated)
{
	// What ReadMcbFromGuest hands back for a header it could not read.
	auto reader = [](const uint16_t segment) {
		return DecodeMcbHeader(segment, {});
	};
	const auto chain = WalkMcbChain(0x0100, reader, MaxMcbWalkBlocks);
	EXPECT_TRUE(chain.empty());
	EXPECT_TRUE(McbChainTruncated(chain));
	EXPECT_FALSE(McbChainWellFormed(0x0100, reader));
}

} // namespace
