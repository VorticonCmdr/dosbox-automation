// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "webserver/private/batch.h"

#include "base64/base64.h"

#include <optional>
#include <set>

#include <gtest/gtest.h>

#include "cpu/cpu.h"
#include "cpu/registers.h"
#include "dosbox_test_fixture.h"
#include "webserver/webserver.h"

using json = nlohmann::json;
using Webserver::BatchCommand;
using Webserver::BatchNeedsReadScope;
using Webserver::BatchOp;
using Webserver::BatchOpStatus;
using Webserver::BatchOpType;
using Webserver::BatchTimeoutMs;
using Webserver::MaxBatchOps;
using Webserver::MaxBatchReadBytes;
using Webserver::MaxBatchWriteBytes;
using Webserver::ParseBatchOps;
using Webserver::ParseOnError;

namespace {

// ---------------------------------------------------------------------
// BatchTimeoutMs - pure arithmetic, no emulator state needed
// ---------------------------------------------------------------------

TEST(BatchTimeoutMs, ScalesLinearlyWithOpCount)
{
	EXPECT_EQ(BatchTimeoutMs(0), 250u);
	EXPECT_EQ(BatchTimeoutMs(1), 254u);
	EXPECT_EQ(BatchTimeoutMs(10), 290u);
}

TEST(BatchTimeoutMs, CapsAtTwoThousandMs)
{
	// 250 + 4*64 = 506, well under the cap - confirms MaxBatchOps
	// itself never reaches the cap, only a hypothetically larger count
	// would.
	EXPECT_EQ(BatchTimeoutMs(MaxBatchOps), 250u + 4u * MaxBatchOps);
	EXPECT_EQ(BatchTimeoutMs(1000), 2000u);
	EXPECT_EQ(BatchTimeoutMs(1'000'000), 2000u);
}

// ---------------------------------------------------------------------
// ParseOnError
// ---------------------------------------------------------------------

TEST(ParseOnError, DefaultsToAbortWhenAbsent)
{
	EXPECT_TRUE(ParseOnError(json::object()));
}

TEST(ParseOnError, ParsesAbortAndContinue)
{
	EXPECT_TRUE(ParseOnError(json{
	        {"on_error", "abort"}
        }));
	EXPECT_FALSE(ParseOnError(json{
	        {"on_error", "continue"}
        }));
}

TEST(ParseOnError, RejectsAnUnknownValue)
{
	EXPECT_THROW(ParseOnError(json{
	                     {"on_error", "retry"}
        }),
	             std::invalid_argument);
}

// ---------------------------------------------------------------------
// ParseBatchOps - structural validation. Every case here deliberately
// avoids freeze_set: ValidateFreezeRange (called from within
// ParseBatchOps) needs MEM_TotalPages()*MemPageSize, which is 0 in this
// unit test binary (no emulator core is initialised here, matching
// every other MEM_TotalPages()-dependent route in this codebase - see
// 1.4's own note that such code has no ctest coverage and is verified
// against the real binary instead). freeze_set's *own* structural
// checks (width in {1,2,4}) still run before that call and are covered
// below; freeze_clear never calls it at all.
// ---------------------------------------------------------------------

TEST(ParseBatchOps, RejectsAMissingOpsField)
{
	EXPECT_THROW(ParseBatchOps(json::object()), std::invalid_argument);
}

TEST(ParseBatchOps, RejectsAnEmptyOpsArray)
{
	EXPECT_THROW(ParseBatchOps(json{
	                     {"ops", json::array()}
        }),
	             std::invalid_argument);
}

TEST(ParseBatchOps, RejectsMoreThanMaxBatchOps)
{
	json ops = json::array();
	for (size_t i = 0; i < MaxBatchOps + 1; i++) {
		ops.push_back({
		        {"op", "cpu_read"}
                });
	}
	EXPECT_THROW(ParseBatchOps(json{
	                     {"ops", ops}
        }),
	             std::invalid_argument);
}

TEST(ParseBatchOps, AcceptsExactlyMaxBatchOps)
{
	json ops = json::array();
	for (size_t i = 0; i < MaxBatchOps; i++) {
		ops.push_back({
		        {"op", "cpu_read"}
                });
	}
	const auto parsed = ParseBatchOps(json{
	        {"ops", ops}
        });
	EXPECT_EQ(parsed.size(), MaxBatchOps);
}

TEST(ParseBatchOps, RejectsAnUnknownOpType)
{
	EXPECT_THROW(ParseBatchOps(json{
	                     {"ops", json::array({{{"op", "debug_pause"}}})}
        }),
	             std::invalid_argument);
}

TEST(ParseBatchOps, RejectsAnOpWithNoOpField)
{
	EXPECT_THROW(ParseBatchOps(json{
	                     {"ops", json::array({json::object()})}
        }),
	             std::invalid_argument);
}

TEST(ParseBatchOps, ParsesCpuRead)
{
	const auto ops = ParseBatchOps(json{
	        {"ops", json::array({{{"op", "cpu_read"}}})}
        });
	ASSERT_EQ(ops.size(), 1u);
	EXPECT_EQ(ops[0].type, Webserver::BatchOpType::CpuRead);
}

TEST(ParseBatchOps, CpuWriteRejectsAnUnknownRegister)
{
	json body{
	        {"ops",
	         json::array({{{"op", "cpu_write"}, {"register", "xax"}, {"value", 1}}})}
        };
	EXPECT_THROW(ParseBatchOps(body), std::invalid_argument);
}

TEST(ParseBatchOps, CpuWriteRejectsAnOversizedSegmentValue)
{
	json body{
	        {"ops",
	         json::array({{{"op", "cpu_write"},
	                       {"register", "ds"},
	                       {"value", 0x10000}}})}
        };
	EXPECT_THROW(ParseBatchOps(body), std::invalid_argument);
}

TEST(ParseBatchOps, CpuWriteAcceptsAValidGeneralRegister)
{
	json body{
	        {"ops",
	         json::array({{{"op", "cpu_write"},
	                       {"register", "eax"},
	                       {"value", 1234}}})}
        };
	const auto ops = ParseBatchOps(body);
	ASSERT_EQ(ops.size(), 1u);
	EXPECT_EQ(ops[0].cpu_value, 1234u);
}

TEST(ParseBatchOps, MemReadRejectsAZeroLength)
{
	json body{
	        {"ops",
	         json::array({{{"op", "mem_read"}, {"offset", 0}, {"len", 0}}})}
        };
	EXPECT_THROW(ParseBatchOps(body), std::invalid_argument);
}

TEST(ParseBatchOps, MemReadAggregatesLengthAgainstTheReadCap)
{
	json body{
	        {"ops",
	         json::array({{{"op", "mem_read"}, {"offset", 0}, {"len", MaxBatchReadBytes}},
	                      {{"op", "mem_read"}, {"offset", 0}, {"len", 1}}})}
        };
	EXPECT_THROW(ParseBatchOps(body), std::invalid_argument);
}

TEST(ParseBatchOps, MemReadAcceptsExactlyTheReadCapInOneOp)
{
	json body{
	        {"ops",
	         json::array({{{"op", "mem_read"},
	                       {"offset", 0},
	                       {"len", MaxBatchReadBytes}}})}
        };
	const auto ops = ParseBatchOps(body);
	ASSERT_EQ(ops.size(), 1u);
	EXPECT_EQ(ops[0].length, MaxBatchReadBytes);
}

TEST(ParseBatchOps, MemWriteRejectsAnExpectedField)
{
	json body{
	        {"ops",
	         json::array({{{"op", "mem_write"},
	                       {"offset", 0},
	                       {"data", "AA=="},
	                       {"expected", "AA=="}}})}
        };
	EXPECT_THROW(ParseBatchOps(body), std::invalid_argument);
}

TEST(ParseBatchOps, MemCasRequiresAnExpectedField)
{
	json body{
	        {"ops",
	         json::array({{{"op", "mem_cas"}, {"offset", 0}, {"data", "AA=="}}})}
        };
	EXPECT_THROW(ParseBatchOps(body), std::invalid_argument);
}

TEST(ParseBatchOps, MemCasAcceptsDataAndExpected)
{
	json body{
	        {"ops",
	         json::array({{{"op", "mem_cas"},
	                       {"offset", 0},
	                       {"data", "d29ybGQ="},
	                       {"expected", "aGVsbG8="}}})}
        };
	const auto ops = ParseBatchOps(body);
	ASSERT_EQ(ops.size(), 1u);
	EXPECT_EQ(ops[0].type, Webserver::BatchOpType::MemCas);
	EXPECT_EQ(ops[0].data, "world");
	EXPECT_EQ(ops[0].expected, "hello");
}

TEST(ParseBatchOps, MemReadRejectsLenAbovePerOpMaxMemoryTransferBytes)
{
	// Distinct from MemReadAggregatesLengthAgainstTheReadCap: this
	// exceeds the per-op MaxMemoryTransferBytes (128 MiB) ceiling in a
	// single op, well above the much tighter aggregate MaxBatchReadBytes
	// (1 MiB) - the per-op guard must fire with its own message, not the
	// aggregate one.
	json body{
	        {"ops",
	         json::array({{{"op", "mem_read"},
	                       {"offset", 0},
	                       {"len", Webserver::MaxMemoryTransferBytes + 1}}})}
        };
	try {
		ParseBatchOps(body);
		FAIL() << "expected std::invalid_argument";
	} catch (const std::invalid_argument& e) {
		EXPECT_NE(std::string(e.what()).find("len must be 1.."),
		          std::string::npos);
	}
}

TEST(ParseBatchOps, MemAddrRejectsANumericSegmentOffsetOverflow)
{
	// segment=0xFFFF -> paragraph address 0xFFFF0; adding an offset
	// this close to UINT32_MAX overflows uint32_t if computed in 32-bit
	// arithmetic, wrapping to a small, in-range-looking address instead
	// of correctly failing - mirrors
	// FreezeRangeValidation.RejectsAddressNearUint32MaxWithout32BitWraparound
	// (webserver_freeze_tests.cpp), which treats this exact class of bug
	// as worth its own dedicated test.
	json body{
	        {"ops",
	         json::array({{{"op", "mem_read"},
	                       {"segment", 0xFFFF},
	                       {"offset", 0xFFFFFF00},
	                       {"len", 1}}})}
        };
	EXPECT_THROW(ParseBatchOps(body), std::invalid_argument);
}

TEST(ParseBatchOps, MemWriteAggregatesDataAgainstTheWriteCap)
{
	// Each op's own decoded size is well under MaxBatchWriteBytes; only
	// their sum exceeds it, so this must be the aggregate check
	// catching it, not either op's individual size.
	const auto half_b64 = base64::to_base64(
	        std::string(MaxBatchWriteBytes / 2 + 1, 'A'));
	json body{
	        {"ops",
	         json::array(
	                 {{{"op", "mem_write"}, {"offset", 0}, {"data", half_b64}},
	                  {{"op", "mem_write"}, {"offset", 0}, {"data", half_b64}}})}
        };
	EXPECT_THROW(ParseBatchOps(body), std::invalid_argument);
}

TEST(ParseBatchOps, MemAddrRejectsANonRegisterSegmentString)
{
	json body{
	        {"ops",
	         json::array({{{"op", "mem_read"},
	                       {"segment", "1234"},
	                       {"offset", 0},
	                       {"len", 1}}})}
        };
	EXPECT_THROW(ParseBatchOps(body), std::invalid_argument);
}

TEST(ParseBatchOps, MemAddrRejectsAnOversizedNumericSegment)
{
	json body{
	        {"ops",
	         json::array({{{"op", "mem_read"},
	                       {"segment", 0x10000},
	                       {"offset", 0},
	                       {"len", 1}}})}
        };
	EXPECT_THROW(ParseBatchOps(body), std::invalid_argument);
}

TEST(ParseBatchOps, MemAddrResolvesANumericSegmentIntoOffset)
{
	// 0x1234:0 -> 0x1234 * 16 = 0x12340
	json body{
	        {"ops",
	         json::array({{{"op", "mem_read"},
	                       {"segment", 0x1234},
	                       {"offset", 0},
	                       {"len", 1}}})}
        };
	const auto ops = ParseBatchOps(body);
	ASSERT_EQ(ops.size(), 1u);
	EXPECT_EQ(ops[0].segment, Webserver::Segment::None);
	EXPECT_EQ(ops[0].offset, 0x12340u);
}

TEST(ParseBatchOps, MemAddrAcceptsARegisterNameSegmentUnresolved)
{
	// A register segment resolves live at Execute() time - the parser
	// only records which register, leaving offset as given.
	json body{
	        {"ops",
	         json::array({{{"op", "mem_read"},
	                       {"segment", "ds"},
	                       {"offset", 100},
	                       {"len", 1}}})}
        };
	const auto ops = ParseBatchOps(body);
	ASSERT_EQ(ops.size(), 1u);
	EXPECT_EQ(ops[0].segment, Webserver::Segment::DS);
	EXPECT_EQ(ops[0].offset, 100u);
}

TEST(ParseBatchOps, PortReadRejectsAnOutOfRangePort)
{
	json body{
	        {"ops", json::array({{{"op", "port_read"}, {"port", 0x10000}}})}
        };
	EXPECT_THROW(ParseBatchOps(body), std::invalid_argument);
}

TEST(ParseBatchOps, PortWriteRejectsAnInvalidWidth)
{
	json body{
	        {"ops",
	         json::array({{{"op", "port_write"},
	                       {"port", 0x60},
	                       {"width", 4},
	                       {"value", 1}}})}
        };
	EXPECT_THROW(ParseBatchOps(body), std::invalid_argument);
}

TEST(ParseBatchOps, PortReadDefaultsWidthToOne)
{
	json body{
	        {"ops", json::array({{{"op", "port_read"}, {"port", 0x60}}})}
        };
	const auto ops = ParseBatchOps(body);
	ASSERT_EQ(ops.size(), 1u);
	EXPECT_EQ(ops[0].port_width, 1);
}

TEST(ParseBatchOps, FreezeSetRejectsAnInvalidWidthBeforeTheRangeCheck)
{
	// width validation runs before ValidateFreezeRange - reachable in
	// this unit test binary even with MEM_TotalPages()==0.
	json body{
	        {"ops",
	         json::array({{{"op", "freeze_set"},
	                       {"address", 0},
	                       {"value", 1},
	                       {"width", 3}}})}
        };
	EXPECT_THROW(ParseBatchOps(body), std::invalid_argument);
}

TEST(ParseBatchOps, FreezeClearParsesWithoutTouchingMemTotal)
{
	// freeze_clear never calls ValidateFreezeRange, so - unlike
	// freeze_set - this succeeds even with no live emulator memory.
	json body{
	        {"ops", json::array({{{"op", "freeze_clear"}, {"address", 12345}}})}
        };
	const auto ops = ParseBatchOps(body);
	ASSERT_EQ(ops.size(), 1u);
	EXPECT_EQ(ops[0].freeze_address, 12345u);
}

TEST(ParseBatchOps, ErrorMessageNamesTheFailingOpIndex)
{
	json body{
	        {"ops", json::array({{{"op", "cpu_read"}}, {{"op", "bogus"}}})}
        };
	try {
		ParseBatchOps(body);
		FAIL() << "expected std::invalid_argument";
	} catch (const std::invalid_argument& e) {
		EXPECT_NE(std::string(e.what()).find("ops[1"), std::string::npos);
	}
}

// ---------------------------------------------------------------------
// Numbers that nlohmann's get<T>() would quietly turn into another value
// ---------------------------------------------------------------------

void ExpectOpRejected(const char* op_text)
{
	const auto body = json::parse(std::string(R"({"ops": [)") + op_text + "]}");
	EXPECT_THROW(ParseBatchOps(body), std::invalid_argument) << op_text;
}

TEST(ParseBatchOpsStrictNumbers, MemOffsetMustBeAnInRangeInteger)
{
	// 2^32 + 0x400 used to write at 0x400 and report ok.
	ExpectOpRejected(R"({"op": "mem_write", "offset": 4294968320, "data": "AA=="})");
	ExpectOpRejected(R"({"op": "mem_write", "offset": -1, "data": "AA=="})");
	ExpectOpRejected(R"({"op": "mem_write", "offset": 16.5, "data": "AA=="})");
	ExpectOpRejected(R"({"op": "mem_write", "offset": true, "data": "AA=="})");
	ExpectOpRejected(R"({"op": "mem_write", "offset": "16", "data": "AA=="})");
	ExpectOpRejected(
	        R"({"op": "mem_write", "offset": 18446744073709551615, "data": "AA=="})");
	ExpectOpRejected(
	        R"({"op": "mem_write", "offset": 18446744073709551616, "data": "AA=="})");
	ExpectOpRejected(R"({"op": "mem_write", "offset": 1e300, "data": "AA=="})");
	ExpectOpRejected(
	        R"({"op": "mem_cas", "offset": 4294968320, "data": "AA==", "expected": "AA=="})");
}

TEST(ParseBatchOpsStrictNumbers, MemReadLenMustBeAnInRangeInteger)
{
	// 2^32 + 1 used to read one byte.
	ExpectOpRejected(R"({"op": "mem_read", "offset": 0, "len": 4294967297})");
	ExpectOpRejected(R"({"op": "mem_read", "offset": 0, "len": -1})");
	ExpectOpRejected(R"({"op": "mem_read", "offset": 0, "len": 0})");
	ExpectOpRejected(R"({"op": "mem_read", "offset": 0, "len": 1.5})");
	ExpectOpRejected(R"({"op": "mem_read", "offset": 0, "len": true})");
	ExpectOpRejected(R"({"op": "mem_read", "offset": 4294967296, "len": 1})");
}

TEST(ParseBatchOpsStrictNumbers, NumericSegmentMustBeAnInRangeInteger)
{
	ExpectOpRejected(
	        R"({"op": "mem_read", "segment": 65536, "offset": 0, "len": 1})");
	ExpectOpRejected(R"({"op": "mem_read", "segment": -1, "offset": 0, "len": 1})");
	ExpectOpRejected(R"({"op": "mem_read", "segment": 1.5, "offset": 0, "len": 1})");
	ExpectOpRejected(
	        R"({"op": "mem_read", "segment": true, "offset": 0, "len": 1})");
	ExpectOpRejected(
	        R"({"op": "mem_read", "segment": 18446744073709551615, "offset": 0, "len": 1})");
}

TEST(ParseBatchOpsStrictNumbers, PortMustBeAnInRangeInteger)
{
	// 65632 used to become port 0x60 and pass validation.
	ExpectOpRejected(R"({"op": "port_read", "port": 65632})");
	ExpectOpRejected(R"({"op": "port_read", "port": 4294967392})");
	ExpectOpRejected(R"({"op": "port_read", "port": -1})");
	ExpectOpRejected(R"({"op": "port_read", "port": 96.5})");
	ExpectOpRejected(R"({"op": "port_read", "port": true})");
	ExpectOpRejected(R"({"op": "port_write", "port": 65632, "value": 1})");
}

TEST(ParseBatchOpsStrictNumbers, WidthMustBeAnInteger)
{
	// 2.9 used to become 2, true used to become 1.
	ExpectOpRejected(R"({"op": "port_read", "port": 96, "width": 2.9})");
	ExpectOpRejected(R"({"op": "port_read", "port": 96, "width": true})");
	ExpectOpRejected(R"({"op": "port_read", "port": 96, "width": 4294967297})");
	ExpectOpRejected(
	        R"({"op": "freeze_set", "address": 16, "value": 1, "width": 2.9})");
	ExpectOpRejected(
	        R"({"op": "freeze_set", "address": 16, "value": 1, "width": 4294967297})");
}

TEST(ParseBatchOpsStrictNumbers, PortWriteValueMustFitTheWidth)
{
	ExpectOpRejected(R"({"op": "port_write", "port": 96, "value": 256})");
	ExpectOpRejected(
	        R"({"op": "port_write", "port": 96, "width": 2, "value": 65536})");
	ExpectOpRejected(R"({"op": "port_write", "port": 96, "value": -1})");
	ExpectOpRejected(R"({"op": "port_write", "port": 96, "value": 1.5})");
	ExpectOpRejected(R"({"op": "port_write", "port": 96, "value": 4294967297})");

	const auto ops = ParseBatchOps(json::parse(
	        R"({"ops": [{"op": "port_write", "port": 96, "width": 2, "value": 65535}]})"));
	ASSERT_EQ(ops.size(), 1u);
	EXPECT_EQ(ops[0].port, 96u);
	EXPECT_EQ(ops[0].port_width, 2);
	EXPECT_EQ(ops[0].port_value, 65535u);
}

TEST(ParseBatchOpsStrictNumbers, CpuWriteValueMustBeAnInRangeInteger)
{
	ExpectOpRejected(
	        R"({"op": "cpu_write", "register": "eax", "value": 4294967296})");
	ExpectOpRejected(R"({"op": "cpu_write", "register": "eax", "value": -1})");
	ExpectOpRejected(R"({"op": "cpu_write", "register": "eax", "value": 1.5})");
	ExpectOpRejected(R"({"op": "cpu_write", "register": "eax", "value": false})");
	// 2^32 + 0x10 used to pass the segment check as 0x10.
	ExpectOpRejected(
	        R"({"op": "cpu_write", "register": "ds", "value": 4294967312})");
	ExpectOpRejected(R"({"op": "cpu_write", "register": "ds", "value": 65536})");
	ExpectOpRejected(R"({"op": "cpu_write", "register": 5, "value": 1})");

	const auto ops = ParseBatchOps(json::parse(
	        R"({"ops": [{"op": "cpu_write", "register": "eax", "value": 4294967295}]})"));
	ASSERT_EQ(ops.size(), 1u);
	EXPECT_EQ(ops[0].cpu_value, 0xFFFFFFFFu);
}

TEST(ParseBatchOpsStrictNumbers, FreezeFieldsMustBeInRangeIntegers)
{
	// -1 used to become address 0xFFFFFFFF.
	ExpectOpRejected(R"({"op": "freeze_set", "address": -1, "value": 1})");
	ExpectOpRejected(R"({"op": "freeze_set", "address": 4294967312, "value": 1})");
	ExpectOpRejected(R"({"op": "freeze_set", "address": 16.5, "value": 1})");
	ExpectOpRejected(R"({"op": "freeze_set", "address": 16, "value": 256})");
	ExpectOpRejected(
	        R"({"op": "freeze_set", "address": 16, "value": 65536, "width": 2})");
	ExpectOpRejected(R"({"op": "freeze_set", "address": 16, "value": -1})");
	ExpectOpRejected(R"({"op": "freeze_clear", "address": -1})");
	ExpectOpRejected(R"({"op": "freeze_clear", "address": 4294967312})");
	ExpectOpRejected(R"({"op": "freeze_clear", "address": 16.5})");
	ExpectOpRejected(R"({"op": "freeze_clear", "address": true})");
}

TEST(ParseBatchOpsStrictNumbers, BadBase64IsABadRequest)
{
	ExpectOpRejected(R"({"op": "mem_write", "offset": 0, "data": "not base64!!"})");
	ExpectOpRejected(R"({"op": "mem_write", "offset": 0, "data": 5})");
	ExpectOpRejected(
	        R"({"op": "mem_cas", "offset": 0, "data": "AA==", "expected": "!!"})");
}

TEST(ParseBatchOpsStrictNumbers, ErrorNamesTheOpAndTheField)
{
	try {
		ParseBatchOps(json::parse(
		        R"({"ops": [{"op": "mem_write", "offset": 4294968320, "data": "AA=="}]})"));
		FAIL() << "expected std::invalid_argument";
	} catch (const std::invalid_argument& e) {
		const std::string what = e.what();
		EXPECT_NE(what.find("ops[0 (mem_write)]"), std::string::npos) << what;
		EXPECT_NE(what.find("offset must be 0..4294967295"), std::string::npos)
		        << what;
	}
}

// ---------------------------------------------------------------------
// BatchNeedsReadScope - which batches hand guest state back
// ---------------------------------------------------------------------

std::vector<BatchOp> OpsOfTypes(const std::vector<BatchOpType>& types)
{
	std::vector<BatchOp> ops;
	for (const auto type : types) {
		BatchOp op;
		op.type = type;
		ops.push_back(op);
	}
	return ops;
}

TEST(BatchNeedsReadScope, EveryOpThatReturnsGuestStateNeedsIt)
{
	using enum BatchOpType;
	EXPECT_TRUE(BatchNeedsReadScope(OpsOfTypes({MemRead})));
	EXPECT_TRUE(BatchNeedsReadScope(OpsOfTypes({CpuRead})));
	EXPECT_TRUE(BatchNeedsReadScope(OpsOfTypes({PortRead})));
}

TEST(BatchNeedsReadScope, MemCasCountsAsARead)
{
	// A failed compare answers with the bytes it found, and a
	// succeeding one confirms a guess: either way memory is disclosed
	// to a caller that may only write.
	EXPECT_TRUE(BatchNeedsReadScope(OpsOfTypes({BatchOpType::MemCas})));
}

TEST(BatchNeedsReadScope, AWriteThroughASegmentRegisterCountsAsARead)
{
	// Its answer holds the resolved address, which gives the register's
	// base away to a caller that may only write.
	auto ops = OpsOfTypes({BatchOpType::MemWrite});
	EXPECT_FALSE(BatchNeedsReadScope(ops));

	ops[0].segment = Webserver::Segment::DS;
	EXPECT_TRUE(BatchNeedsReadScope(ops));
}

TEST(BatchNeedsReadScope, PureWritesDoNot)
{
	using enum BatchOpType;
	EXPECT_FALSE(BatchNeedsReadScope({}));
	EXPECT_FALSE(BatchNeedsReadScope(OpsOfTypes({MemWrite})));
	EXPECT_FALSE(BatchNeedsReadScope(OpsOfTypes(
	        {MemWrite, CpuWrite, PortWrite, FreezeSet, FreezeClear})));
}

TEST(BatchNeedsReadScope, OneReadAnywhereInTheBatchIsEnough)
{
	using enum BatchOpType;
	EXPECT_TRUE(BatchNeedsReadScope(OpsOfTypes({MemWrite, MemWrite, PortRead})));
	EXPECT_TRUE(BatchNeedsReadScope(OpsOfTypes({MemCas, MemWrite})));
	EXPECT_TRUE(BatchNeedsReadScope(
	        OpsOfTypes({CpuWrite, FreezeSet, CpuRead, FreezeClear})));
}

TEST(BatchNeedsReadScope, FollowsWhatTheParserProduces)
{
	const auto reads = ParseBatchOps(json{
	        {"ops",
		 json::array({json{{"op", "port_write"}, {"port", 0x80}, {"value", 1}},
		              json{{"op", "cpu_read"}}})}
        });
	EXPECT_TRUE(BatchNeedsReadScope(reads));

	const auto writes = ParseBatchOps(json{
	        {"ops",
		 json::array({json{{"op", "port_write"}, {"port", 0x80}, {"value", 1}},
		              json{{"op", "cpu_write"},
		                   {"register", "eax"},
		                   {"value", 1}}})}
        });
	EXPECT_FALSE(BatchNeedsReadScope(writes));
}

// Post() checks the scope after parsing and before the Bridge, so the
// refusals can be seen without an emulator behind them.
class BatchScopeTest : public ::testing::Test {
protected:
	void SetUp() override
	{
		Webserver::SetGrantedTokenScopes(std::set<Webserver::TokenScope>{
		        Webserver::TokenScope::Write});
	}
	void TearDown() override
	{
		Webserver::SetGrantedTokenScopes(std::nullopt);
	}

	static void ExpectRefused(const char* body)
	{
		httplib::Request req;
		req.body = body;
		httplib::Response res;
		EXPECT_THROW(BatchCommand::Post(req, res), Webserver::InsufficientScope)
		        << body;
	}
};

TEST_F(BatchScopeTest, AWriteOnlyTokenCannotReadThroughABatch)
{
	ExpectRefused(R"({"ops": [{"op": "mem_read", "offset": 0, "len": 16}]})");
	ExpectRefused(R"({"ops": [{"op": "cpu_read"}]})");
	ExpectRefused(R"({"ops": [{"op": "port_read", "port": 96}]})");
	ExpectRefused(R"({"ops": [{"op": "mem_cas", "offset": 0, "data": "AA==", "expected": "AA=="}]})");
}

TEST_F(BatchScopeTest, AReadHiddenBehindWritesIsStillRefused)
{
	ExpectRefused(R"({"on_error": "continue", "ops": [
	        {"op": "port_write", "port": 128, "value": 1},
	        {"op": "cpu_write", "register": "eax", "value": 1},
	        {"op": "mem_read", "offset": 1024, "len": 1}]})");
}

TEST_F(BatchScopeTest, AMalformedBatchIsABadRequestNotAScopeAnswer)
{
	httplib::Request req;
	req.body = R"({"ops": [{"op": "mem_read", "offset": 0, "len": 0}]})";
	httplib::Response res;
	EXPECT_THROW(BatchCommand::Post(req, res), std::invalid_argument);
}

// ---------------------------------------------------------------------
// cpu_write of a segment register the CPU refuses
// ---------------------------------------------------------------------

class BatchCpuWriteTest : public DOSBoxTestFixture {
protected:
	void SetUp() override
	{
		DOSBoxTestFixture::SetUp();
		saved_cpu   = cpu;
		saved_segs  = Segs;
		saved_flags = reg_flags;

		// Protected mode with an empty GDT: no selector resolves.
		cpu.pmode = true;
		cpu.cpl   = 0;
		reg_flags &= ~FLAG_VM;
		cpu.gdt.SetBase(0);
		cpu.gdt.SetLimit(0);
		cpu.gdt.LLDT(0);
	}
	void TearDown() override
	{
		cpu       = saved_cpu;
		Segs      = saved_segs;
		reg_flags = saved_flags;
		DOSBoxTestFixture::TearDown();
	}

	static std::vector<BatchOp> Parse(const char* ops_json)
	{
		return ParseBatchOps(json{
		        {"ops", json::parse(ops_json)}
                });
	}

	CPUBlock saved_cpu   = {};
	Segments saved_segs  = {};
	uint32_t saved_flags = 0;
};

TEST_F(BatchCpuWriteTest, RejectedSelectorIsReportedAndAbortsTheBatch)
{
	const auto ds_before  = SegValue(ds);
	const auto eax_before = reg_eax;

	BatchCommand cmd(Parse(R"([
	        {"op": "cpu_write", "register": "ds", "value": 8},
	        {"op": "cpu_write", "register": "eax", "value": 4660}])"),
	                 true);
	cmd.Execute();

	ASSERT_EQ(cmd.Results().size(), 2u);
	EXPECT_EQ(cmd.Results()[0].status, BatchOpStatus::RegisterRejected);
	EXPECT_FALSE(cmd.Results()[0].message.empty());
	EXPECT_EQ(cmd.Results()[1].status, BatchOpStatus::Skipped);
	EXPECT_TRUE(cmd.Aborted());

	EXPECT_EQ(SegValue(ds), ds_before);
	EXPECT_EQ(reg_eax, eax_before);
}

TEST_F(BatchCpuWriteTest, CsInProtectedModeIsRejectedAndTheRestGoesOnWhenAsked)
{
	const auto cs_before = SegValue(cs);

	BatchCommand cmd(Parse(R"([
	        {"op": "cpu_write", "register": "cs", "value": 8},
	        {"op": "cpu_write", "register": "eax", "value": 4660}])"),
	                 false);
	cmd.Execute();

	ASSERT_EQ(cmd.Results().size(), 2u);
	EXPECT_EQ(cmd.Results()[0].status, BatchOpStatus::RegisterRejected);
	EXPECT_EQ(cmd.Results()[1].status, BatchOpStatus::Ok);
	EXPECT_FALSE(cmd.Aborted());

	EXPECT_EQ(SegValue(cs), cs_before);
	EXPECT_EQ(reg_eax, 4660u);
}

} // namespace
