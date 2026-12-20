// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "webserver/private/json_int.h"

#include <cstdint>
#include <limits>
#include <string>

#include <gtest/gtest.h>

using json = nlohmann::json;
using Webserver::DecodeBase64Field;
using Webserver::JsonIntInRange;
using Webserver::MaxValueForWidth;
using Webserver::OptionalJsonInt;
using Webserver::RequireJsonInt;
using Webserver::RequireJsonObject;
using Webserver::RequireJsonString;
using Webserver::RequireJsonValueOfWidth;

namespace {

json Body(const char* text)
{
	return json::parse(text);
}

TEST(RequireJsonInt, ReturnsAnIntegerAsSent)
{
	EXPECT_EQ(RequireJsonInt<uint32_t>(Body(R"({"x": 0})"), "x"), 0u);
	EXPECT_EQ(RequireJsonInt<uint32_t>(Body(R"({"x": 4294967295})"), "x"),
	          std::numeric_limits<uint32_t>::max());
	EXPECT_EQ(RequireJsonInt<int>(Body(R"({"x": -7})"), "x"), -7);
	EXPECT_EQ(RequireJsonInt<int64_t>(Body(R"({"x": 9223372036854775807})"), "x"),
	          std::numeric_limits<int64_t>::max());
}

TEST(RequireJsonInt, AcceptsAValueBuiltFromASignedCppInteger)
{
	// nlohmann tags these as signed, parsed text as unsigned. Both are
	// the same number.
	const json j{
	        {"x", 4096}
        };
	EXPECT_EQ(RequireJsonInt<uint32_t>(j, "x"), 4096u);
}

TEST(RequireJsonInt, RejectsNegativeForAnUnsignedTarget)
{
	// get<uint32_t>() would give 0xFFFFFFFF.
	EXPECT_THROW(RequireJsonInt<uint32_t>(Body(R"({"x": -1})"), "x"),
	             std::invalid_argument);
	EXPECT_THROW(RequireJsonInt<uint16_t>(Body(R"({"x": -65536})"), "x"),
	             std::invalid_argument);
}

TEST(RequireJsonInt, RejectsValuesThatWouldWrapTheTarget)
{
	// 2^32 + 0x400 read as uint32_t is 0x400.
	EXPECT_THROW(RequireJsonInt<uint32_t>(Body(R"({"x": 4294968320})"), "x"),
	             std::invalid_argument);
	EXPECT_THROW(RequireJsonInt<uint32_t>(Body(R"({"x": 4294967296})"), "x"),
	             std::invalid_argument);
	// 65632 read as a 16-bit port is 0x60.
	EXPECT_THROW(RequireJsonInt<uint16_t>(Body(R"({"x": 65632})"), "x"),
	             std::invalid_argument);
	EXPECT_THROW(RequireJsonInt<int>(Body(R"({"x": 2147483648})"), "x"),
	             std::invalid_argument);
}

TEST(RequireJsonInt, RejectsValuesAboveInt64MaxEvenWhenTheRangeAllowsNegatives)
{
	// 2^64 - 1 is stored unsigned and get<int64_t>() turns it into -1,
	// which a range of -10..10 would let through.
	EXPECT_THROW(RequireJsonInt<int>(
	                     Body(R"({"x": 18446744073709551615})"), "x", -10, 10),
	             std::invalid_argument);
	EXPECT_THROW(RequireJsonInt<int64_t>(Body(R"({"x": 9223372036854775808})"), "x"),
	             std::invalid_argument);
	EXPECT_THROW(RequireJsonInt<uint32_t>(Body(R"({"x": 18446744073709551615})"),
	                                      "x"),
	             std::invalid_argument);
}

TEST(RequireJsonInt, RejectsFloats)
{
	EXPECT_THROW(RequireJsonInt<int>(Body(R"({"x": 2.9})"), "x"),
	             std::invalid_argument);
	EXPECT_THROW(RequireJsonInt<int>(Body(R"({"x": 1.0})"), "x"),
	             std::invalid_argument);
	EXPECT_THROW(RequireJsonInt<int>(Body(R"({"x": 1e3})"), "x"),
	             std::invalid_argument);
	EXPECT_THROW(RequireJsonInt<int>(Body(R"({"x": -0.0})"), "x"),
	             std::invalid_argument);
	// 2^64 does not fit any integer type and parses as a float. Cast to
	// an integer it would be undefined behaviour.
	EXPECT_THROW(RequireJsonInt<uint32_t>(Body(R"({"x": 18446744073709551616})"),
	                                      "x"),
	             std::invalid_argument);
	EXPECT_THROW(RequireJsonInt<uint32_t>(Body(R"({"x": 1e300})"), "x"),
	             std::invalid_argument);
	EXPECT_THROW(RequireJsonInt<uint32_t>(Body(R"({"x": -1e300})"), "x"),
	             std::invalid_argument);
}

TEST(RequireJsonInt, ExponentsTooLargeForADoubleFailAtParse)
{
	EXPECT_THROW(Body(R"({"x": 1e999})"), json::exception);
}

TEST(RequireJsonInt, RejectsNonNumbers)
{
	EXPECT_THROW(RequireJsonInt<int>(Body(R"({"x": true})"), "x"),
	             std::invalid_argument);
	EXPECT_THROW(RequireJsonInt<int>(Body(R"({"x": false})"), "x"),
	             std::invalid_argument);
	EXPECT_THROW(RequireJsonInt<int>(Body(R"({"x": "5"})"), "x"),
	             std::invalid_argument);
	EXPECT_THROW(RequireJsonInt<int>(Body(R"({"x": null})"), "x"),
	             std::invalid_argument);
	EXPECT_THROW(RequireJsonInt<int>(Body(R"({"x": [5]})"), "x"),
	             std::invalid_argument);
	EXPECT_THROW(RequireJsonInt<int>(Body(R"({"x": {"y": 5}})"), "x"),
	             std::invalid_argument);
}

TEST(RequireJsonInt, RejectsAMissingKeyAndNonObjectBodies)
{
	EXPECT_THROW(RequireJsonInt<int>(Body(R"({"y": 1})"), "x"),
	             std::invalid_argument);
	EXPECT_THROW(RequireJsonInt<int>(Body("[1, 2]"), "x"), std::invalid_argument);
	EXPECT_THROW(RequireJsonInt<int>(Body("5"), "x"), std::invalid_argument);
	EXPECT_THROW(RequireJsonInt<int>(Body("null"), "x"), std::invalid_argument);
}

TEST(RequireJsonInt, EnforcesTheGivenRangeInclusive)
{
	EXPECT_EQ(RequireJsonInt<int>(Body(R"({"x": 1})"), "x", 1, 4), 1);
	EXPECT_EQ(RequireJsonInt<int>(Body(R"({"x": 4})"), "x", 1, 4), 4);
	EXPECT_THROW(RequireJsonInt<int>(Body(R"({"x": 0})"), "x", 1, 4),
	             std::invalid_argument);
	EXPECT_THROW(RequireJsonInt<int>(Body(R"({"x": 5})"), "x", 1, 4),
	             std::invalid_argument);
}

TEST(RequireJsonInt, ErrorNamesTheFieldAndTheRange)
{
	try {
		RequireJsonInt<int>(Body(R"({"len": 9})"), "len", 1, 4);
		FAIL() << "expected std::invalid_argument";
	} catch (const std::invalid_argument& e) {
		EXPECT_STREQ(e.what(), "len must be 1..4");
	}
	try {
		RequireJsonInt<int>(Body(R"({"len": 1.5})"), "len", 1, 4);
		FAIL() << "expected std::invalid_argument";
	} catch (const std::invalid_argument& e) {
		EXPECT_STREQ(e.what(), "len must be an integer");
	}
}

TEST(OptionalJsonInt, FallsBackOnlyWhenTheKeyIsAbsent)
{
	EXPECT_EQ(OptionalJsonInt<int>(Body("{}"), "width", 1), 1);
	EXPECT_EQ(OptionalJsonInt<int>(Body(R"({"width": 2})"), "width", 1), 2);
	// Present but wrong is an error, not a reason to use the default.
	EXPECT_THROW(OptionalJsonInt<int>(Body(R"({"width": 2.9})"), "width", 1),
	             std::invalid_argument);
	EXPECT_THROW(OptionalJsonInt<int>(Body(R"({"width": null})"), "width", 1),
	             std::invalid_argument);
	EXPECT_THROW(OptionalJsonInt<int>(Body(R"({"width": true})"), "width", 1),
	             std::invalid_argument);
}

TEST(JsonIntInRange, ChecksABareValue)
{
	EXPECT_EQ(JsonIntInRange(json(0xFFFF), "segment", 0, 0xFFFF), 0xFFFF);
	EXPECT_THROW(JsonIntInRange(json(0x10000), "segment", 0, 0xFFFF),
	             std::invalid_argument);
	EXPECT_THROW(JsonIntInRange(json(1.5), "segment", 0, 0xFFFF),
	             std::invalid_argument);
}

TEST(RequireJsonValueOfWidth, AcceptsWhatFitsTheWidth)
{
	EXPECT_EQ(MaxValueForWidth(1), 0xFF);
	EXPECT_EQ(MaxValueForWidth(2), 0xFFFF);
	EXPECT_EQ(MaxValueForWidth(4), 0xFFFFFFFFll);

	EXPECT_EQ(RequireJsonValueOfWidth(Body(R"({"value": 255})"), "value", 1),
	          255u);
	EXPECT_EQ(RequireJsonValueOfWidth(Body(R"({"value": 65535})"), "value", 2),
	          65535u);
	EXPECT_EQ(RequireJsonValueOfWidth(Body(R"({"value": 4294967295})"), "value", 4),
	          0xFFFFFFFFu);
}

TEST(RequireJsonValueOfWidth, RejectsWhatWouldBeCutDown)
{
	EXPECT_THROW(RequireJsonValueOfWidth(Body(R"({"value": 256})"), "value", 1),
	             std::invalid_argument);
	EXPECT_THROW(RequireJsonValueOfWidth(Body(R"({"value": 4660})"), "value", 1),
	             std::invalid_argument);
	EXPECT_THROW(RequireJsonValueOfWidth(Body(R"({"value": 65536})"), "value", 2),
	             std::invalid_argument);
	EXPECT_THROW(RequireJsonValueOfWidth(Body(R"({"value": 4294967296})"), "value", 4),
	             std::invalid_argument);
	EXPECT_THROW(RequireJsonValueOfWidth(Body(R"({"value": -1})"), "value", 4),
	             std::invalid_argument);
}

TEST(RequireJsonString, TakesStringsOnly)
{
	EXPECT_EQ(RequireJsonString(Body(R"({"op": "changed"})"), "op"), "changed");
	EXPECT_THROW(RequireJsonString(Body(R"({"op": 5})"), "op"),
	             std::invalid_argument);
	EXPECT_THROW(RequireJsonString(Body(R"({"op": null})"), "op"),
	             std::invalid_argument);
	EXPECT_THROW(RequireJsonString(Body("{}"), "op"), std::invalid_argument);
	EXPECT_THROW(RequireJsonString(Body("[]"), "op"), std::invalid_argument);
}

TEST(RequireJsonObject, RejectsEverythingElse)
{
	EXPECT_NO_THROW(RequireJsonObject(Body("{}")));
	EXPECT_THROW(RequireJsonObject(Body("[]")), std::invalid_argument);
	EXPECT_THROW(RequireJsonObject(Body("5")), std::invalid_argument);
	EXPECT_THROW(RequireJsonObject(Body("\"x\"")), std::invalid_argument);
	EXPECT_THROW(RequireJsonObject(Body("null")), std::invalid_argument);
}

TEST(DecodeBase64Field, DecodesValidInput)
{
	EXPECT_EQ(DecodeBase64Field("aGVsbG8=", "data"), "hello");
	EXPECT_EQ(DecodeBase64Field("", "data"), "");
}

TEST(DecodeBase64Field, ReportsBadInputAsInvalidArgument)
{
	// The library's own std::runtime_error would surface as a 500.
	EXPECT_THROW(DecodeBase64Field("not valid base64!!", "data"),
	             std::invalid_argument);
	EXPECT_THROW(DecodeBase64Field("A", "If-Match"), std::invalid_argument);
}

} // namespace
