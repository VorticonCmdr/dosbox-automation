// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "webserver/input.h"

#include "cpu/cpu.h"
#include "hardware/input/keyboard.h"
#include "hardware/pic.h"

#include <cstdint>
#include <gtest/gtest.h>
#include <limits>
#include <string>
#include <unordered_map>
#include <vector>

using Webserver::IsValidEventFrame;
using Webserver::IsValidEventTimeMs;
using Webserver::IsValidTypingCps;

namespace {

TEST(EventTimeValidation, AcceptsZero)
{
	EXPECT_TRUE(IsValidEventTimeMs(0.0));
}

TEST(EventTimeValidation, AcceptsOrdinaryDelay)
{
	EXPECT_TRUE(IsValidEventTimeMs(1500.0));
}

TEST(EventTimeValidation, RejectsNegative)
{
	EXPECT_FALSE(IsValidEventTimeMs(-1.0));
}

TEST(EventTimeValidation, AcceptsUpperBoundary)
{
	EXPECT_TRUE(IsValidEventTimeMs(24.0 * 60 * 60 * 1000));
}

TEST(EventTimeValidation, RejectsJustPastUpperBoundary)
{
	EXPECT_FALSE(IsValidEventTimeMs(24.0 * 60 * 60 * 1000 + 1.0));
}

TEST(EventTimeValidation, RejectsExtremeValueThatWouldOverflowPicMakeCycles)
{
	// This exact value (or anything near it) reaching PIC_AddEvent used
	// to assert-fail (debug) or invoke undefined behaviour (release) in
	// PIC_MakeCycles from a single malformed request.
	EXPECT_FALSE(IsValidEventTimeMs(1e308));
}

TEST(EventTimeValidation, RejectsNaN)
{
	EXPECT_FALSE(IsValidEventTimeMs(std::numeric_limits<double>::quiet_NaN()));
}

TEST(EventFrameValidation, AcceptsZero)
{
	EXPECT_TRUE(IsValidEventFrame(0));
}

TEST(EventFrameValidation, AcceptsOrdinaryFrame)
{
	EXPECT_TRUE(IsValidEventFrame(120000));
}

TEST(EventFrameValidation, RejectsNegative)
{
	EXPECT_FALSE(IsValidEventFrame(-1));
}

TEST(EventFrameValidation, RejectsValueThatWouldWrapToHugeUnsignedOnNaiveConversion)
{
	// jev["frame"].get<uint64_t>() on a negative JSON literal silently
	// reinterprets it as its unsigned bit pattern; the caller must
	// reject the sign on the signed value before that ever happens.
	EXPECT_FALSE(IsValidEventFrame(-1));
	EXPECT_FALSE(IsValidEventFrame(std::numeric_limits<int64_t>::min()));
}

TEST(EventFrameValidation, RejectsJustPastUpperBoundary)
{
	EXPECT_FALSE(IsValidEventFrame(1'000'000'001));
}

TEST(EventFrameValidation, AcceptsUpperBoundary)
{
	EXPECT_TRUE(IsValidEventFrame(1'000'000'000));
}

TEST(TypingCpsValidation, AcceptsDefaultRate)
{
	EXPECT_TRUE(IsValidTypingCps(30.0));
}

TEST(TypingCpsValidation, RejectsZero)
{
	// Not just "invalid": ExpandTextToEvents' 1000/cps step would be
	// infinite for cps=0.
	EXPECT_FALSE(IsValidTypingCps(0.0));
}

TEST(TypingCpsValidation, RejectsNegative)
{
	EXPECT_FALSE(IsValidTypingCps(-30.0));
}

TEST(TypingCpsValidation, RejectsNearZeroValueThatWouldDeriveAnExtremeEventTime)
{
	// The vulnerability this bound closes: step_ms = 1000/cps grows
	// without limit as cps approaches zero, so a tiny-but-positive cps
	// reaches the same PIC_AddEvent overflow an out-of-range 't' does.
	EXPECT_FALSE(IsValidTypingCps(1e-300));
}

TEST(TypingCpsValidation, RejectsExtremeHighValue)
{
	EXPECT_FALSE(IsValidTypingCps(1e308));
}

TEST(TypingCpsValidation, AcceptsBoundaries)
{
	EXPECT_TRUE(IsValidTypingCps(0.1));
	EXPECT_TRUE(IsValidTypingCps(1000.0));
}

// -- MouseCoordinateValidation --

using Webserver::IsValidMouseCoordinate;

TEST(MouseCoordinateValidation, AcceptsZero)
{
	EXPECT_TRUE(IsValidMouseCoordinate(0));
}

TEST(MouseCoordinateValidation, AcceptsOrdinaryValue)
{
	EXPECT_TRUE(IsValidMouseCoordinate(320));
}

TEST(MouseCoordinateValidation, RejectsNegative)
{
	EXPECT_FALSE(IsValidMouseCoordinate(-1));
}

TEST(MouseCoordinateValidation, AcceptsUpperBoundary)
{
	EXPECT_TRUE(IsValidMouseCoordinate(65535));
}

TEST(MouseCoordinateValidation, RejectsJustPastUpperBoundary)
{
	EXPECT_FALSE(IsValidMouseCoordinate(65536));
}

TEST(MouseCoordinateValidation,
     RejectsValueThatWouldWrapToInRangeOnNaiveUint16Conversion)
{
	// get<uint16_t>() on this value silently wraps to 4464 (70000 %
	// 65536) rather than rejecting it - confirmed directly against
	// nlohmann, not assumed.
	EXPECT_FALSE(IsValidMouseCoordinate(70000));
}

// -- MouseCoordinateValidationDouble --
//
// The double-based check parse_mouse_coordinate actually calls on every
// POST /api/v1/input/mouse and mouse_move x_abs/y_abs request - see
// input.h's IsValidMouseCoordinateDouble doc comment.

using Webserver::IsValidMouseCoordinateDouble;

TEST(MouseCoordinateValidationDouble, AcceptsZero)
{
	EXPECT_TRUE(IsValidMouseCoordinateDouble(0.0));
}

TEST(MouseCoordinateValidationDouble, AcceptsIntegralFloat)
{
	// 100.0 (a JSON float that happens to be integral) must be treated
	// the same as the bare integer literal 100 - e.g. a recorded
	// event's dumped host_x_abs/host_y_abs, or an agent's own
	// width/2-style arithmetic, is at least as likely to produce this
	// as a bare integer.
	EXPECT_TRUE(IsValidMouseCoordinateDouble(320.0));
}

TEST(MouseCoordinateValidationDouble, RejectsFractional)
{
	EXPECT_FALSE(IsValidMouseCoordinateDouble(100.5));
}

TEST(MouseCoordinateValidationDouble, RejectsNegative)
{
	EXPECT_FALSE(IsValidMouseCoordinateDouble(-1.0));
}

TEST(MouseCoordinateValidationDouble, RejectsJustPastUpperBoundary)
{
	EXPECT_FALSE(IsValidMouseCoordinateDouble(65536.0));
}

TEST(MouseCoordinateValidationDouble, AcceptsUpperBoundary)
{
	EXPECT_TRUE(IsValidMouseCoordinateDouble(65535.0));
}

TEST(MouseCoordinateValidationDouble, RejectsNaN)
{
	EXPECT_FALSE(IsValidMouseCoordinateDouble(
	        std::numeric_limits<double>::quiet_NaN()));
}

TEST(MouseCoordinateValidationDouble, RejectsPositiveInfinity)
{
	EXPECT_FALSE(IsValidMouseCoordinateDouble(
	        std::numeric_limits<double>::infinity()));
}

TEST(MouseCoordinateValidationDouble, RejectsNegativeInfinity)
{
	EXPECT_FALSE(IsValidMouseCoordinateDouble(
	        -std::numeric_limits<double>::infinity()));
}

TEST(MouseCoordinateValidationDouble,
     RejectsExtremeValueThatWouldOverflowInt64OnNaiveConversion)
{
	// Casting this straight to int64_t (skipping the pre-bound check)
	// would be undefined behaviour.
	EXPECT_FALSE(IsValidMouseCoordinateDouble(1e300));
}

// -- EventToJson --

using Webserver::EventToJson;
using Webserver::InputEvent;

TEST(EventToJsonTest, MouseMoveSerializesHostAbsFieldsNotRequestAbsFields)
{
	// A recorded MouseMove's absolute position must come out as
	// host_x_abs/host_y_abs, in a genuinely different coordinate space
	// (host window pixels) from the request-body 'x_abs'/'y_abs' field
	// (guest DOS screen pixels) - /input/sequence ignores the host_
	// fields, so a dump posted back verbatim cannot have its host
	// position taken for a guest one.
	InputEvent ev;
	ev.type    = InputEvent::Type::MouseMove;
	ev.x_rel   = 5.0f;
	ev.y_rel   = -2.0f;
	ev.x_abs   = 320.0f;
	ev.y_abs   = 180.0f;
	ev.has_abs = false; // only the cursor anchor event sets it

	const auto j = EventToJson(ev);

	EXPECT_EQ(j.at("type"), "mouse_move");
	EXPECT_EQ(j.at("x_rel"), 5.0f);
	EXPECT_EQ(j.at("y_rel"), -2.0f);
	EXPECT_EQ(j.at("host_x_abs"), 320.0f);
	EXPECT_EQ(j.at("host_y_abs"), 180.0f);
	EXPECT_FALSE(j.contains("x_abs"));
	EXPECT_FALSE(j.contains("y_abs"));
}

TEST(EventToJsonTest, KeyEventSerializesTypeKeyAndPressed)
{
	InputEvent ev;
	ev.type    = InputEvent::Type::Key;
	ev.key     = static_cast<int>(KBD_enter);
	ev.pressed = true;

	const auto j = EventToJson(ev);

	EXPECT_EQ(j.at("type"), "key");
	EXPECT_EQ(j.at("key"), "KBD_enter");
	EXPECT_EQ(j.at("pressed"), true);
}

// -- Key names --
//
// KBD_NONE is in the enum and has no scancode: KEYBOARD_AddKey ends the
// emulator when it gets it. Nothing that takes a key name may map to it
// and nothing that prints one may print it.

using Webserver::IsInjectableKey;
using Webserver::KeyFromName;
using Webserver::KeyName;

TEST(KeyNamesTest, KbdNoneIsNotAKey)
{
	EXPECT_FALSE(KeyFromName("KBD_NONE").has_value());
	EXPECT_FALSE(KeyName(static_cast<int>(KBD_NONE)).has_value());
	EXPECT_FALSE(IsInjectableKey(static_cast<int>(KBD_NONE)));
}

TEST(KeyNamesTest, OutOfRangeValuesAreNotKeys)
{
	for (const int key : {-1,
	                      static_cast<int>(KBD_LAST),
	                      static_cast<int>(KBD_LAST) + 1,
	                      1000,
	                      std::numeric_limits<int>::min(),
	                      std::numeric_limits<int>::max()}) {
		EXPECT_FALSE(IsInjectableKey(key)) << key;
		EXPECT_FALSE(KeyName(key).has_value()) << key;
	}
	for (const auto* name :
	     {"", "KBD_", "KBD_LAST", "kbd_a", "KBD_A", "a", "KBD_a "}) {
		EXPECT_FALSE(KeyFromName(name).has_value()) << name;
	}
}

// The table and the enum agree, and every key in it has a scancode. A
// key added to the enum without one would abort this test the way it
// would abort the emulator.
TEST(KeyNamesTest, EveryKeyHasANameThatMapsBackAndAScancode)
{
	for (int key = static_cast<int>(KBD_NONE) + 1;
	     key < static_cast<int>(KBD_LAST);
	     ++key) {
		ASSERT_TRUE(IsInjectableKey(key)) << key;
		const auto name = KeyName(key);
		ASSERT_TRUE(name.has_value()) << key;
		EXPECT_TRUE(name->starts_with("KBD_")) << *name;
		EXPECT_EQ(KeyFromName(*name), key) << *name;

		const auto make_code =
		        KEYBOARD_GetScanCode1(static_cast<KBD_KEYS>(key), true);
		EXPECT_FALSE(make_code.empty()) << *name;
		// Pause has no break code; asking for it must still not abort
		KEYBOARD_GetScanCode1(static_cast<KBD_KEYS>(key), false);
	}
}

// A dump is a valid /input/sequence body. A name for a key that has
// none could only be one the route refuses (or worse, takes).
TEST(EventToJsonTest, AKeyWithoutANameIsNotGivenOne)
{
	for (const int key :
	     {static_cast<int>(KBD_NONE), static_cast<int>(KBD_LAST), -5}) {
		InputEvent ev;
		ev.type = InputEvent::Type::Key;
		ev.key  = key;

		const auto j = EventToJson(ev);
		EXPECT_TRUE(j.at("key").is_null()) << j.dump();
		EXPECT_EQ(j.dump().find("KBD_NONE"), std::string::npos);
	}
}

TEST(ExpandTextToEventsTest, NoByteExpandsToAKeyThatCannotBeInjected)
{
	std::string every_byte = {};
	for (int c = 0; c < 256; ++c) {
		every_byte += static_cast<char>(c);
	}
	const auto events = Webserver::ExpandTextToEvents(every_byte, 30.0);
	EXPECT_FALSE(events.empty());
	for (const auto& ev : events) {
		EXPECT_TRUE(IsInjectableKey(ev.key)) << ev.key;
	}
}

// -- RecordingStore --

namespace RecordingStore = Webserver::RecordingStore;

TEST(RecordingStoreNameValidation, AcceptsAlphanumericHyphenUnderscore)
{
	EXPECT_TRUE(RecordingStore::IsValidName("install-run_1"));
}

TEST(RecordingStoreNameValidation, RejectsEmpty)
{
	EXPECT_FALSE(RecordingStore::IsValidName(""));
}

TEST(RecordingStoreNameValidation, RejectsSpace)
{
	EXPECT_FALSE(RecordingStore::IsValidName("bad name"));
}

TEST(RecordingStoreNameValidation, RejectsPathSeparator)
{
	// Never used as a filesystem path today, but the store's whole
	// purpose is to be a safe key/identifier - same discipline as
	// Lua::ScriptValidator's script names, which this rule mirrors.
	EXPECT_FALSE(RecordingStore::IsValidName("../etc/passwd"));
}

TEST(RecordingStoreNameValidation, AcceptsUpperBoundaryLength)
{
	EXPECT_TRUE(RecordingStore::IsValidName(std::string(64, 'a')));
}

TEST(RecordingStoreNameValidation, RejectsJustPastUpperBoundaryLength)
{
	EXPECT_FALSE(RecordingStore::IsValidName(std::string(65, 'a')));
}

InputEvent MakeKeyEvent(const double t_ms, const uint64_t frame)
{
	InputEvent ev;
	ev.t_ms    = t_ms;
	ev.frame   = frame;
	ev.type    = InputEvent::Type::Key;
	ev.key     = 1;
	ev.pressed = true;
	return ev;
}

class RecordingStoreTest : public testing::Test {
protected:
	// gtest_discover_tests registers each TEST_F as its own ctest entry,
	// each a fresh process invocation, so RecordingStore's process-lifetime
	// map starts empty for every test here regardless - this TearDown is
	// defensive hygiene, not load-bearing for isolation.
	void TearDown() override
	{
		for (const auto& [name, entry] : RecordingStore::List()) {
			(void)entry;
			RecordingStore::Delete(name);
		}
	}
};

TEST_F(RecordingStoreTest, GetReturnsNulloptForUnknownName)
{
	EXPECT_FALSE(RecordingStore::Get("does-not-exist").has_value());
}

TEST_F(RecordingStoreTest, SaveThenGetRoundTrips)
{
	std::vector<InputEvent> events = {MakeKeyEvent(0, 0), MakeKeyEvent(10, 1)};
	RecordingStore::Save("round-trip",
	                     events,
	                     /*truncated=*/false,
	                     /*duration_ms=*/10);

	const auto got = RecordingStore::Get("round-trip");
	ASSERT_TRUE(got.has_value());
	ASSERT_EQ(got->size(), 2u);
	EXPECT_EQ((*got)[0].t_ms, 0);
	EXPECT_EQ((*got)[1].frame, 1u);
}

TEST_F(RecordingStoreTest, GetReturnsACopyNotTheStoredOriginal)
{
	RecordingStore::Save("copy-test", {MakeKeyEvent(0, 0)}, false, 0);

	auto first = RecordingStore::Get("copy-test");
	ASSERT_TRUE(first.has_value());
	first->push_back(MakeKeyEvent(999, 999));

	const auto second = RecordingStore::Get("copy-test");
	ASSERT_TRUE(second.has_value());
	EXPECT_EQ(second->size(), 1u)
	        << "mutating a previously-returned copy must not affect the "
	           "stored original - a named recording has to stay replayable "
	           "more than once";
}

TEST_F(RecordingStoreTest, SaveOverwritesAnExistingName)
{
	RecordingStore::Save("dup", {MakeKeyEvent(0, 0)}, false, 0);
	RecordingStore::Save("dup", {MakeKeyEvent(0, 0), MakeKeyEvent(1, 1)}, true, 5);

	const auto got = RecordingStore::Get("dup");
	ASSERT_TRUE(got.has_value());
	EXPECT_EQ(got->size(), 2u);
}

TEST_F(RecordingStoreTest, DeleteRemovesAndReportsTrue)
{
	RecordingStore::Save("to-delete", {}, false, 0);
	EXPECT_TRUE(RecordingStore::Delete("to-delete"));
	EXPECT_FALSE(RecordingStore::Get("to-delete").has_value());
}

TEST_F(RecordingStoreTest, DeleteOfUnknownNameReportsFalse)
{
	EXPECT_FALSE(RecordingStore::Delete("never-existed"));
}

TEST_F(RecordingStoreTest, ListReportsMetadataForEveryStoredRecording)
{
	RecordingStore::Save("a", {MakeKeyEvent(0, 0), MakeKeyEvent(1, 1)}, false, 42);
	RecordingStore::Save("b", {MakeKeyEvent(0, 0)}, true, 7);

	const auto list = RecordingStore::List();
	ASSERT_EQ(list.size(), 2u);

	const std::unordered_map<std::string, RecordingStore::Entry> by_name(
	        list.begin(), list.end());

	ASSERT_TRUE(by_name.contains("a"));
	EXPECT_EQ(by_name.at("a").event_count, 2u);
	EXPECT_EQ(by_name.at("a").duration_ms, 42);
	EXPECT_FALSE(by_name.at("a").truncated);

	ASSERT_TRUE(by_name.contains("b"));
	EXPECT_EQ(by_name.at("b").event_count, 1u);
	EXPECT_TRUE(by_name.at("b").truncated);
}

TEST_F(RecordingStoreTest, HasRoomTrueWhenUnderCapacity)
{
	RecordingStore::Save("only-one", {}, false, 0);
	EXPECT_TRUE(RecordingStore::HasRoom("another"));
}

TEST_F(RecordingStoreTest, HasRoomTrueForAnExistingNameEvenAtCapacity)
{
	for (size_t i = 0; i < Webserver::MaxStoredRecordings; ++i) {
		RecordingStore::Save("slot" + std::to_string(i), {}, false, 0);
	}
	EXPECT_TRUE(RecordingStore::HasRoom("slot0"));
}

TEST_F(RecordingStoreTest, HasRoomFalseForANewNameAtCapacity)
{
	for (size_t i = 0; i < Webserver::MaxStoredRecordings; ++i) {
		RecordingStore::Save("slot" + std::to_string(i), {}, false, 0);
	}
	EXPECT_FALSE(RecordingStore::HasRoom("brand-new-name"));
}

} // namespace

namespace {

using Webserver::HeldInputs;
using Webserver::IsValidMouseDelta;
using Webserver::MaxMouseDelta;
using Webserver::MaxStoredRecordings;
using Webserver::ReplayRelativeFrame;

TEST(MouseDeltaValidation, AcceptsZeroAndOrdinaryValues)
{
	EXPECT_TRUE(IsValidMouseDelta(0.0));
	EXPECT_TRUE(IsValidMouseDelta(12.5));
	EXPECT_TRUE(IsValidMouseDelta(-300.0));
}

TEST(MouseDeltaValidation, AcceptsBothBoundaries)
{
	EXPECT_TRUE(IsValidMouseDelta(MaxMouseDelta));
	EXPECT_TRUE(IsValidMouseDelta(-MaxMouseDelta));
}

TEST(MouseDeltaValidation, RejectsJustPastEitherBoundary)
{
	EXPECT_FALSE(IsValidMouseDelta(MaxMouseDelta + 1));
	EXPECT_FALSE(IsValidMouseDelta(-MaxMouseDelta - 1));
}

TEST(MouseDeltaValidation, RejectsValuesFloatCannotHold)
{
	EXPECT_FALSE(IsValidMouseDelta(1e39));
	EXPECT_FALSE(IsValidMouseDelta(-1e300));
	EXPECT_FALSE(IsValidMouseDelta(std::numeric_limits<double>::max()));
}

TEST(MouseDeltaValidation, RejectsNonFinite)
{
	EXPECT_FALSE(IsValidMouseDelta(std::numeric_limits<double>::quiet_NaN()));
	EXPECT_FALSE(IsValidMouseDelta(std::numeric_limits<double>::infinity()));
	EXPECT_FALSE(IsValidMouseDelta(-std::numeric_limits<double>::infinity()));
}

// -- ReplayRelativeFrame: the frame engine's timeline --

TEST(ReplayRelativeFrameTest, NothingIsDueBeforeTheFirstFrameEnds)
{
	EXPECT_FALSE(ReplayRelativeFrame(100, 100).has_value());
	EXPECT_FALSE(ReplayRelativeFrame(100, 99).has_value());
	EXPECT_FALSE(ReplayRelativeFrame(100, 0).has_value());
}

TEST(ReplayRelativeFrameTest, FirstDispatchOpportunityIsFrameZero)
{
	// GFX_EndUpdate increments the counter before dispatching, so the
	// first call after arming at 100 sees 101. Treating that as frame 1
	// fired the events of frames 0 and 1 together.
	EXPECT_EQ(ReplayRelativeFrame(100, 101), 0u);
}

TEST(ReplayRelativeFrameTest, EachLaterFrameAdvancesByOne)
{
	EXPECT_EQ(ReplayRelativeFrame(100, 102), 1u);
	EXPECT_EQ(ReplayRelativeFrame(100, 103), 2u);
	EXPECT_EQ(ReplayRelativeFrame(0, 1), 0u);
	EXPECT_EQ(ReplayRelativeFrame(0, 1'000'000'001), 1'000'000'000u);
}

// -- HeldInputs: what a cancelled chain has to let go of --

InputEvent MakeKey(const int key, const bool pressed)
{
	InputEvent ev;
	ev.type    = InputEvent::Type::Key;
	ev.key     = key;
	ev.pressed = pressed;
	return ev;
}

InputEvent MakeButton(const std::string& button, const bool pressed)
{
	InputEvent ev;
	ev.type    = InputEvent::Type::MouseButton;
	ev.button  = button;
	ev.pressed = pressed;
	return ev;
}

TEST(HeldInputsTest, EmptyUntilSomethingIsPressed)
{
	HeldInputs held;
	EXPECT_TRUE(held.Empty());
	EXPECT_TRUE(held.TakeReleaseEvents().empty());
}

TEST(HeldInputsTest, APressedKeyGetsAReleaseEvent)
{
	HeldInputs held;
	held.Track(MakeKey(KBD_a, true));
	EXPECT_FALSE(held.Empty());

	const auto releases = held.TakeReleaseEvents();
	ASSERT_EQ(releases.size(), 1u);
	EXPECT_EQ(releases[0].type, InputEvent::Type::Key);
	EXPECT_EQ(releases[0].key, static_cast<int>(KBD_a));
	EXPECT_FALSE(releases[0].pressed);
}

TEST(HeldInputsTest, AKeyTheChainReleasedItselfIsNotReleasedAgain)
{
	HeldInputs held;
	held.Track(MakeKey(KBD_a, true));
	held.Track(MakeKey(KBD_a, false));
	EXPECT_TRUE(held.Empty());
	EXPECT_TRUE(held.TakeReleaseEvents().empty());
}

TEST(HeldInputsTest, AReleaseOfAKeyTheChainNeverPressedIsIgnored)
{
	// The client (or the user) may be holding that key from before the
	// chain started. Tracking it would not hurt, releasing it would.
	HeldInputs held;
	held.Track(MakeKey(KBD_leftshift, false));
	EXPECT_TRUE(held.Empty());
}

TEST(HeldInputsTest, ARepeatedPressIsReleasedOnce)
{
	HeldInputs held;
	held.Track(MakeKey(KBD_a, true));
	held.Track(MakeKey(KBD_a, true));
	EXPECT_EQ(held.TakeReleaseEvents().size(), 1u);
}

TEST(HeldInputsTest, ReleasesInReverseOrderOfPressing)
{
	// Shift went down first, so it comes up last: releasing it first
	// would turn the still-held letter into its unshifted self.
	HeldInputs held;
	held.Track(MakeKey(KBD_leftshift, true));
	held.Track(MakeKey(KBD_a, true));
	held.Track(MakeKey(KBD_b, true));
	held.Track(MakeKey(KBD_a, false));

	const auto releases = held.TakeReleaseEvents();
	ASSERT_EQ(releases.size(), 2u);
	EXPECT_EQ(releases[0].key, static_cast<int>(KBD_b));
	EXPECT_EQ(releases[1].key, static_cast<int>(KBD_leftshift));
}

TEST(HeldInputsTest, TracksMouseButtonsByName)
{
	HeldInputs held;
	held.Track(MakeButton("left", true));
	held.Track(MakeButton("right", true));
	held.Track(MakeButton("left", false));

	const auto releases = held.TakeReleaseEvents();
	ASSERT_EQ(releases.size(), 1u);
	EXPECT_EQ(releases[0].type, InputEvent::Type::MouseButton);
	EXPECT_EQ(releases[0].button, "right");
	EXPECT_FALSE(releases[0].pressed);
}

TEST(HeldInputsTest, MovesAndWheelEventsAreNotTracked)
{
	HeldInputs held;
	InputEvent move;
	move.type    = InputEvent::Type::MouseMove;
	move.pressed = true;
	held.Track(move);

	InputEvent wheel;
	wheel.type    = InputEvent::Type::MouseWheel;
	wheel.pressed = true;
	held.Track(wheel);

	EXPECT_TRUE(held.Empty());
}

TEST(HeldInputsTest, TakingTheReleasesEmptiesTheSet)
{
	HeldInputs held;
	held.Track(MakeKey(KBD_a, true));
	held.Track(MakeButton("left", true));
	EXPECT_EQ(held.TakeReleaseEvents().size(), 2u);
	EXPECT_TRUE(held.Empty());
	EXPECT_TRUE(held.TakeReleaseEvents().empty());
}

TEST(HeldInputsTest, ClearForgetsWithoutReleasing)
{
	HeldInputs held;
	held.Track(MakeKey(KBD_a, true));
	held.Clear();
	EXPECT_TRUE(held.TakeReleaseEvents().empty());
}

// -- RecordingStore::Save enforces the cap itself --

TEST_F(RecordingStoreTest, SaveRefusesANewNameAtCapacity)
{
	for (size_t i = 0; i < MaxStoredRecordings; ++i) {
		EXPECT_TRUE(RecordingStore::Save("slot" + std::to_string(i), {}, false, 0));
	}
	// HasRoom() answered for some earlier moment; Save() is what must
	// hold the line.
	EXPECT_FALSE(RecordingStore::Save("one-too-many", {}, false, 0));
	EXPECT_FALSE(RecordingStore::Get("one-too-many").has_value());
	EXPECT_EQ(RecordingStore::List().size(), MaxStoredRecordings);
}

TEST_F(RecordingStoreTest, SaveStillOverwritesAnExistingNameAtCapacity)
{
	for (size_t i = 0; i < MaxStoredRecordings; ++i) {
		RecordingStore::Save("slot" + std::to_string(i), {}, false, 0);
	}
	EXPECT_TRUE(RecordingStore::Save("slot3", {MakeKeyEvent(0, 0)}, false, 1));
	EXPECT_EQ(RecordingStore::Get("slot3")->size(), 1u);
}

} // namespace

namespace {

// -- PIC delay hops --

using Webserver::MaxEventTimeMs;
using Webserver::SplitPicDelay;

constexpr double Int32Max = std::numeric_limits<int32_t>::max();

TEST(PicDelayHopTest, TheTimelineBoundAloneDoesNotFitThePicArithmetic)
{
	// Why the hops exist: PIC_MakeCycles multiplies the delay by the
	// cycles per millisecond and needs the product in an int32_t. The
	// longest allowed timeline overflows that even at the default 3000
	// cycles, let alone at the maximum.
	EXPECT_GT(MaxEventTimeMs * 3000.0, Int32Max);
	EXPECT_GT(MaxEventTimeMs * CpuCyclesMax, Int32Max);
}

TEST(PicDelayHopTest, AHopFitsThePicArithmeticAtTheHighestCyclesSetting)
{
	// One more millisecond than the hop: PIC_AddEvent adds the
	// position within the current tick to the delay.
	EXPECT_LE((PicMaxEventDelayMs + 1.0) * CpuCyclesMax, Int32Max);
}

TEST(PicDelayHopTest, AShortDelayIsOneHop)
{
	const auto hop = SplitPicDelay(250.0);
	EXPECT_EQ(hop.now_ms, 250.0);
	EXPECT_EQ(hop.later_ms, 0.0);
}

TEST(PicDelayHopTest, TheBoundaryIsStillOneHop)
{
	const auto hop = SplitPicDelay(PicMaxEventDelayMs);
	EXPECT_EQ(hop.now_ms, PicMaxEventDelayMs);
	EXPECT_EQ(hop.later_ms, 0.0);
}

TEST(PicDelayHopTest, ALongDelayIsCutAtTheBound)
{
	const auto hop = SplitPicDelay(60000.0);
	EXPECT_EQ(hop.now_ms, PicMaxEventDelayMs);
	EXPECT_EQ(hop.later_ms, 60000.0 - PicMaxEventDelayMs);
}

TEST(PicDelayHopTest, HopsOfTheLongestTimelineStayInBoundsAndAddUp)
{
	double left_ms   = MaxEventTimeMs;
	double waited_ms = 0.0;
	int num_hops     = 0;

	while (left_ms > 0.0) {
		const auto hop = SplitPicDelay(left_ms);
		ASSERT_GT(hop.now_ms, 0.0);
		ASSERT_LE(hop.now_ms, PicMaxEventDelayMs);
		ASSERT_LE((hop.now_ms + 1.0) * CpuCyclesMax, Int32Max);
		waited_ms += hop.now_ms;
		left_ms = hop.later_ms;
		++num_hops;
	}
	EXPECT_EQ(waited_ms, MaxEventTimeMs);
	EXPECT_EQ(num_hops, static_cast<int>(MaxEventTimeMs / PicMaxEventDelayMs));
}

TEST(PicDelayHopTest, ZeroNegativeAndNonFiniteDelaysBecomeAnImmediateHop)
{
	const double bad_delays[] = {0.0,
	                             -5.0,
	                             std::numeric_limits<double>::quiet_NaN(),
	                             std::numeric_limits<double>::infinity(),
	                             -std::numeric_limits<double>::infinity()};
	for (const auto delay_ms : bad_delays) {
		const auto hop = SplitPicDelay(delay_ms);
		EXPECT_EQ(hop.now_ms, 0.0);
		EXPECT_EQ(hop.later_ms, 0.0);
	}
}

// -- Frame timing consistency --

using Webserver::IsConsistentFrameTiming;

TEST(FrameTimingConsistencyTest, AllOrNoneIsConsistent)
{
	EXPECT_TRUE(IsConsistentFrameTiming(0, 0));
	EXPECT_TRUE(IsConsistentFrameTiming(0, 5));
	EXPECT_TRUE(IsConsistentFrameTiming(5, 5));
}

TEST(FrameTimingConsistencyTest, SomeButNotAllIsNot)
{
	EXPECT_FALSE(IsConsistentFrameTiming(1, 5));
	EXPECT_FALSE(IsConsistentFrameTiming(4, 5));
}

// -- Normalised pointer position --

using Webserver::IsValidNormalizedPosition;

TEST(NormalizedPositionValidation, AcceptsTheUnitRange)
{
	EXPECT_TRUE(IsValidNormalizedPosition(0.0));
	EXPECT_TRUE(IsValidNormalizedPosition(0.5));
	EXPECT_TRUE(IsValidNormalizedPosition(1.0));
}

TEST(NormalizedPositionValidation, RejectsOutsideAndNonFinite)
{
	EXPECT_FALSE(IsValidNormalizedPosition(-0.001));
	EXPECT_FALSE(IsValidNormalizedPosition(1.001));
	EXPECT_FALSE(IsValidNormalizedPosition(1e300));
	EXPECT_FALSE(IsValidNormalizedPosition(
	        std::numeric_limits<double>::quiet_NaN()));
	EXPECT_FALSE(IsValidNormalizedPosition(
	        std::numeric_limits<double>::infinity()));
}

// -- What a recording stores for mouse movement --

using Webserver::MakeCursorAnchorEvent;
using Webserver::MakeRecordedMove;
using Webserver::MergeRecordedMove;

MouseMoveHookEvent MakeHookMove(const float x_rel, const float y_rel,
                                const bool is_absolute, const float x_norm = 0.0f,
                                const float y_norm = 0.0f)
{
	MouseMoveHookEvent move = {};
	move.x_rel              = x_rel;
	move.y_rel              = y_rel;
	move.x_abs              = 111.0f;
	move.y_abs              = 222.0f;
	move.is_absolute        = is_absolute;
	move.x_norm             = x_norm;
	move.y_norm             = y_norm;
	return move;
}

TEST(RecordedMoveTest, ACapturedMoveIsRelativeOnly)
{
	// The position a captured mouse reports is where the hidden host
	// pointer happens to be, so it must not end up in the recording as
	// something to replay.
	const auto ev = MakeRecordedMove(MakeHookMove(3.0f, -4.0f, false, 0.7f, 0.2f),
	                                 12.5,
	                                 7);
	EXPECT_EQ(ev.type, InputEvent::Type::MouseMove);
	EXPECT_EQ(ev.t_ms, 12.5);
	EXPECT_EQ(ev.frame, 7u);
	EXPECT_EQ(ev.x_rel, 3.0f);
	EXPECT_EQ(ev.y_rel, -4.0f);
	EXPECT_FALSE(ev.has_norm);
	EXPECT_EQ(ev.x_norm, 0.0f);
	EXPECT_EQ(ev.y_norm, 0.0f);
	EXPECT_FALSE(ev.has_abs);
}

TEST(RecordedMoveTest, ASeamlessMoveKeepsItsPosition)
{
	const auto ev = MakeRecordedMove(MakeHookMove(3.0f, -4.0f, true, 0.25f, 0.75f),
	                                 0.0,
	                                 0);
	EXPECT_TRUE(ev.has_norm);
	EXPECT_EQ(ev.x_norm, 0.25f);
	EXPECT_EQ(ev.y_norm, 0.75f);
	EXPECT_EQ(ev.x_rel, 3.0f);
	// The host window position stays what it was: inspection only.
	EXPECT_EQ(ev.x_abs, 111.0f);
	EXPECT_FALSE(ev.has_abs);
}

TEST(RecordedMoveTest, MergingSumsTheDeltasAndTakesTheLatestPosition)
{
	auto ev = MakeRecordedMove(MakeHookMove(3.0f, -4.0f, true, 0.25f, 0.75f),
	                           1.0,
	                           2);
	MergeRecordedMove(ev, MakeHookMove(1.0f, 1.0f, true, 0.5f, 0.5f), 1.5);

	EXPECT_EQ(ev.x_rel, 4.0f);
	EXPECT_EQ(ev.y_rel, -3.0f);
	EXPECT_EQ(ev.t_ms, 1.5);
	EXPECT_EQ(ev.frame, 2u);
	EXPECT_TRUE(ev.has_norm);
	EXPECT_EQ(ev.x_norm, 0.5f);
	EXPECT_EQ(ev.y_norm, 0.5f);
}

TEST(RecordedMoveTest, MergingACapturedSampleDropsThePosition)
{
	auto ev = MakeRecordedMove(MakeHookMove(3.0f, 0.0f, true, 0.25f, 0.75f),
	                           1.0,
	                           2);
	MergeRecordedMove(ev, MakeHookMove(1.0f, 0.0f, false, 0.9f, 0.9f), 1.5);

	EXPECT_FALSE(ev.has_norm);
	EXPECT_EQ(ev.x_norm, 0.0f);
	EXPECT_EQ(ev.x_rel, 4.0f);
}

TEST(RecordedMoveTest, TheCursorAnchorIsAGuestPixelWarp)
{
	MouseDosPosition position = {};
	position.x                = 320;
	position.y                = 96;

	const auto ev = MakeCursorAnchorEvent(position, 40.0, 3);
	EXPECT_EQ(ev.type, InputEvent::Type::MouseMove);
	EXPECT_EQ(ev.t_ms, 40.0);
	EXPECT_EQ(ev.frame, 3u);
	EXPECT_TRUE(ev.has_abs);
	EXPECT_EQ(ev.x_abs, 320.0f);
	EXPECT_EQ(ev.y_abs, 96.0f);
	EXPECT_EQ(ev.x_rel, 0.0f);
	EXPECT_FALSE(ev.has_norm);
}

TEST(EventToJsonTest, ASeamlessMoveGainsTheNormalisedPosition)
{
	const auto j = EventToJson(MakeRecordedMove(
	        MakeHookMove(3.0f, -4.0f, true, 0.25f, 0.75f), 0.0, 0));

	EXPECT_EQ(j.at("x_norm"), 0.25f);
	EXPECT_EQ(j.at("y_norm"), 0.75f);
	EXPECT_EQ(j.at("host_x_abs"), 111.0f);
	EXPECT_FALSE(j.contains("x_abs"));
}

TEST(EventToJsonTest, ACapturedMoveHasTheSameShapeAsBefore)
{
	// A recording made before positions were stored has exactly these
	// fields, and one made with a captured mouse still does.
	const auto j = EventToJson(
	        MakeRecordedMove(MakeHookMove(3.0f, -4.0f, false), 0.0, 0));

	EXPECT_EQ(j.size(), 7u);
	for (const auto* field :
	     {"t", "frame", "type", "x_rel", "y_rel", "host_x_abs", "host_y_abs"}) {
		EXPECT_TRUE(j.contains(field)) << field;
	}
}

TEST(EventToJsonTest, TheCursorAnchorComesOutInTheRequestFields)
{
	MouseDosPosition position = {};
	position.x                = 320;
	position.y                = 96;

	const auto j = EventToJson(MakeCursorAnchorEvent(position, 0.0, 0));

	EXPECT_EQ(j.at("type"), "mouse_move");
	EXPECT_EQ(j.at("x_abs"), 320.0f);
	EXPECT_EQ(j.at("y_abs"), 96.0f);
	// Guest pixels, so not under the host_ names, and no position to
	// replay as a pointer move either.
	EXPECT_FALSE(j.contains("host_x_abs"));
	EXPECT_FALSE(j.contains("x_norm"));
}

// -- HeldInputs: what a finished chain hands over --

TEST(HeldInputsTest, ExposesWhatIsHeldInPressOrder)
{
	HeldInputs held;
	held.Track(MakeKey(30, true));
	held.Track(MakeButton("left", true));
	held.Track(MakeKey(42, true));
	held.Track(MakeKey(30, false));

	EXPECT_EQ(held.Keys(), std::vector<int>{42});
	EXPECT_EQ(held.Buttons(), std::vector<std::string>{"left"});
}

TEST(HeldInputsTest, AbsorbTakesOverAndEmptiesTheSource)
{
	HeldInputs kept;
	kept.Track(MakeKey(30, true));

	HeldInputs chain;
	chain.Track(MakeKey(42, true));
	chain.Track(MakeButton("right", true));

	kept.Absorb(chain);

	EXPECT_TRUE(chain.Empty());
	EXPECT_EQ(kept.Keys(), (std::vector<int>{30, 42}));
	EXPECT_EQ(kept.Buttons(), std::vector<std::string>{"right"});
}

TEST(HeldInputsTest, AbsorbDoesNotHoldTheSameInputTwice)
{
	HeldInputs kept;
	kept.Track(MakeKey(30, true));

	HeldInputs chain;
	chain.Track(MakeKey(30, true));

	kept.Absorb(chain);

	// One release is all the guest needs, and all it should get.
	EXPECT_EQ(kept.TakeReleaseEvents().size(), 1u);
}

TEST(HeldInputsTest, AReleaseEndsAHoldThatWasAbsorbed)
{
	HeldInputs chain;
	chain.Track(MakeKey(30, true));

	HeldInputs kept;
	kept.Absorb(chain);
	kept.Track(MakeKey(30, false));

	EXPECT_TRUE(kept.Empty());
}

} // namespace
