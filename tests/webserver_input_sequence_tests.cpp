// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "webserver/input.h"

#include <gtest/gtest.h>
#include <string>

#include "json/json.h"

using Webserver::InputSequenceCommand;
using Webserver::InputTypeCommand;
using Webserver::MaxEventFrame;
using Webserver::MaxEventTimeMs;
using Webserver::MaxInputEvents;
using Webserver::MaxTypedTextChars;
using Webserver::MaxTypingCps;
using Webserver::MinTypingCps;
using Webserver::RecordingStoreHandlers;

namespace RecordingStore = Webserver::RecordingStore;

namespace {

// -- InputSequenceCommand::Post: HTTP-level request handling --
//
// Every branch below responds directly (sets res.status, sends the
// body, returns) before InputSequenceCommand is constructed or the
// Bridge is touched - this is input.cpp's largest block of untrusted-
// input parsing (~270 lines), and none of it needs a booted emulator
// or a live Bridge pump to exercise. The one exception is the
// {"recording": "<name>"} form resolving a *known* name: RecordingStore
// itself is a plain web-thread-only map (no Bridge), so a 404 for an
// unknown name is covered here too; actually replaying either form
// still needs the Bridge and isn't attempted.

TEST(InputSequencePost, RejectsBothEventsAndRecording)
{
	httplib::Request req;
	req.body = R"({"events": [], "recording": "x"})";
	httplib::Response res;
	InputSequenceCommand::Post(req, res);

	EXPECT_EQ(res.status, 400);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_NE(j.at("error").get<std::string>().find("either"), std::string::npos);
}

TEST(InputSequencePost, RejectsNonStringRecording)
{
	httplib::Request req;
	req.body = R"({"recording": 123})";
	httplib::Response res;
	InputSequenceCommand::Post(req, res);

	EXPECT_EQ(res.status, 400);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_EQ(j.at("error").get<std::string>(), "'recording' must be a string");
}

TEST(InputSequencePost, RejectsInvalidRecordingName)
{
	httplib::Request req;
	req.body = R"({"recording": "not a valid name!"})";
	httplib::Response res;
	InputSequenceCommand::Post(req, res);

	EXPECT_EQ(res.status, 400);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_NE(j.at("error").get<std::string>().find("Invalid recording name"),
	          std::string::npos);
}

TEST(InputSequencePost, UnknownRecordingNameIs404)
{
	// RecordingStore::Get runs before any Command is constructed, so a
	// genuinely unknown (but validly-shaped) name is safe to exercise
	// directly - unlike a known name, which would go on to replay
	// through the Bridge.
	httplib::Request req;
	req.body = R"({"recording": "definitely-does-not-exist-12345"})";
	httplib::Response res;
	InputSequenceCommand::Post(req, res);

	EXPECT_EQ(res.status, 404);
}

TEST(InputSequencePost, RejectsMissingEventsField)
{
	httplib::Request req;
	req.body = "{}";
	httplib::Response res;
	InputSequenceCommand::Post(req, res);

	EXPECT_EQ(res.status, 400);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_NE(j.at("error").get<std::string>().find("events"), std::string::npos);
}

TEST(InputSequencePost, RejectsEventsNotAnArray)
{
	httplib::Request req;
	req.body = R"({"events": "nope"})";
	httplib::Response res;
	InputSequenceCommand::Post(req, res);

	EXPECT_EQ(res.status, 400);
}

TEST(InputSequencePost, RejectsTooManyEvents)
{
	std::string body = R"({"events": [)";
	for (size_t i = 0; i < MaxInputEvents + 1; ++i) {
		if (i) {
			body += ",";
		}
		body += R"({"type": "key", "key": "KBD_a"})";
	}
	body += "]}";

	httplib::Request req;
	req.body = body;
	httplib::Response res;
	InputSequenceCommand::Post(req, res);

	EXPECT_EQ(res.status, 400);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_NE(j.at("error").get<std::string>().find("Too many events"),
	          std::string::npos);
}

TEST(InputSequencePost, RejectsUnknownFieldForEventType)
{
	httplib::Request req;
	req.body = R"({"events": [{"type": "key", "key": "KBD_a", "x_rel": 1}]})";
	httplib::Response res;
	InputSequenceCommand::Post(req, res);

	EXPECT_EQ(res.status, 400);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_NE(j.at("error").get<std::string>().find("Unknown field"),
	          std::string::npos);
}

TEST(InputSequencePost, RejectsBothTAndDelayMs)
{
	httplib::Request req;
	req.body = R"({"events": [{"type": "key", "key": "KBD_a", "t": 1, "delay_ms": 1}]})";
	httplib::Response res;
	InputSequenceCommand::Post(req, res);

	EXPECT_EQ(res.status, 400);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_NE(j.at("error").get<std::string>().find("not both"),
	          std::string::npos);
}

TEST(InputSequencePost, RejectsOutOfRangeT)
{
	httplib::Request req;
	req.body = "{\"events\": [{\"type\": \"key\", \"key\": \"KBD_a\", \"t\": " +
	           std::to_string(MaxEventTimeMs + 1) + "}]}";
	httplib::Response res;
	InputSequenceCommand::Post(req, res);

	EXPECT_EQ(res.status, 400);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_NE(j.at("error").get<std::string>().find("'t'"), std::string::npos);
}

TEST(InputSequencePost, RejectsOutOfRangeDelayMs)
{
	httplib::Request req;
	req.body =
	        "{\"events\": [{\"type\": \"key\", \"key\": \"KBD_a\", "
	        "\"delay_ms\": " +
	        std::to_string(MaxEventTimeMs + 1) + "}]}";
	httplib::Response res;
	InputSequenceCommand::Post(req, res);

	EXPECT_EQ(res.status, 400);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_NE(j.at("error").get<std::string>().find("'delay_ms'"),
	          std::string::npos);
}

TEST(InputSequencePost, RejectsAccumulatedDelayMsPastTheLimit)
{
	// Two individually-valid delays that sum past MaxEventTimeMs - the
	// cumulative check, not the per-event one.
	const double half_plus = MaxEventTimeMs / 2 + 1;
	httplib::Request req;
	req.body =
	        "{\"events\": ["
	        "{\"type\": \"key\", \"key\": \"KBD_a\", \"delay_ms\": " +
	        std::to_string(half_plus) +
	        "},"
	        "{\"type\": \"key\", \"key\": \"KBD_b\", \"delay_ms\": " +
	        std::to_string(half_plus) + "}]}";
	httplib::Response res;
	InputSequenceCommand::Post(req, res);

	EXPECT_EQ(res.status, 400);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_NE(j.at("error").get<std::string>().find("Accumulated"),
	          std::string::npos);
}

TEST(InputSequencePost, RejectsOutOfRangeFrame)
{
	httplib::Request req;
	req.body = "{\"events\": [{\"type\": \"key\", \"key\": \"KBD_a\", \"frame\": " +
	           std::to_string(MaxEventFrame + 1) + "}]}";
	httplib::Response res;
	InputSequenceCommand::Post(req, res);

	EXPECT_EQ(res.status, 400);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_NE(j.at("error").get<std::string>().find("'frame'"),
	          std::string::npos);
}

TEST(InputSequencePost, RejectsUnknownKeyName)
{
	httplib::Request req;
	req.body = R"({"events": [{"type": "key", "key": "KBD_NOT_A_REAL_KEY"}]})";
	httplib::Response res;
	InputSequenceCommand::Post(req, res);

	EXPECT_EQ(res.status, 400);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_NE(j.at("error").get<std::string>().find("Unknown key"),
	          std::string::npos);
}

TEST(InputSequencePost, RejectsMouseMoveWithOnlyXAbs)
{
	httplib::Request req;
	req.body = R"({"events": [{"type": "mouse_move", "x_abs": 100}]})";
	httplib::Response res;
	InputSequenceCommand::Post(req, res);

	EXPECT_EQ(res.status, 400);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_NE(j.at("error").get<std::string>().find("together"),
	          std::string::npos);
}

TEST(InputSequencePost, RejectsMouseMoveWithOutOfRangeXAbs)
{
	httplib::Request req;
	req.body = R"({"events": [{"type": "mouse_move", "x_abs": -1, "y_abs": 0}]})";
	httplib::Response res;
	InputSequenceCommand::Post(req, res);

	EXPECT_EQ(res.status, 400);
}

TEST(InputSequencePost, RejectsUnknownButton)
{
	httplib::Request req;
	req.body = R"({"events": [{"type": "mouse_button", "button": "nope"}]})";
	httplib::Response res;
	InputSequenceCommand::Post(req, res);

	EXPECT_EQ(res.status, 400);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_NE(j.at("error").get<std::string>().find("Unknown button"),
	          std::string::npos);
}

TEST(InputSequencePost, RejectsUnknownEventType)
{
	httplib::Request req;
	req.body = R"({"events": [{"type": "not_a_real_type"}]})";
	httplib::Response res;
	InputSequenceCommand::Post(req, res);

	EXPECT_EQ(res.status, 400);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_NE(j.at("error").get<std::string>().find("Unknown event type"),
	          std::string::npos);
}

TEST(InputSequencePost, RejectsMalformedJson)
{
	httplib::Request req;
	req.body = "not json";
	httplib::Response res;
	EXPECT_THROW(InputSequenceCommand::Post(req, res), std::exception);
}

// -- InputTypeCommand::Post: HTTP-level request handling --

TEST(InputTypePost, RejectsMissingText)
{
	httplib::Request req;
	req.body = "{}";
	httplib::Response res;
	InputTypeCommand::Post(req, res);

	EXPECT_EQ(res.status, 400);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_NE(j.at("error").get<std::string>().find("'text'"), std::string::npos);
}

TEST(InputTypePost, RejectsTextOverTheLengthCap)
{
	httplib::Request req;
	req.body = R"({"text": ")" + std::string(MaxTypedTextChars + 1, 'a') + "\"}";
	httplib::Response res;
	InputTypeCommand::Post(req, res);

	EXPECT_EQ(res.status, 400);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_NE(j.at("error").get<std::string>().find("Text too long"),
	          std::string::npos);
}

TEST(InputTypePost, RejectsOutOfRangeCps)
{
	httplib::Request req;
	req.body = "{\"text\": \"hi\", \"cps\": " +
	           std::to_string(MaxTypingCps + 1) + "}";
	httplib::Response res;
	InputTypeCommand::Post(req, res);

	EXPECT_EQ(res.status, 400);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_NE(j.at("error").get<std::string>().find("'cps'"), std::string::npos);
}

TEST(InputTypePost, RejectsCpsBelowMinimum)
{
	httplib::Request req;
	req.body = "{\"text\": \"hi\", \"cps\": " +
	           std::to_string(MinTypingCps / 2) + "}";
	httplib::Response res;
	InputTypeCommand::Post(req, res);

	EXPECT_EQ(res.status, 400);
}

TEST(InputTypePost, RejectsMalformedJson)
{
	httplib::Request req;
	req.body = "not json";
	httplib::Response res;
	EXPECT_THROW(InputTypeCommand::Post(req, res), std::exception);
}

// -- RecordingStoreHandlers::GetList / Delete: never Command-backed at
// all, RecordingStore is a plain web-thread-only map. RecordingStore is
// a process-wide static, shared with every other test in this binary
// (RecordingStoreTest in webserver_input_validation_tests.cpp already
// notes this) - each test here uses a name unlikely to collide and
// deletes it afterward.

TEST(RecordingStoreHandlersTest, DeleteOfUnknownNameIs404)
{
	httplib::Request req;
	req.path_params["name"] = "definitely-does-not-exist-67890";
	httplib::Response res;
	RecordingStoreHandlers::Delete(req, res);

	EXPECT_EQ(res.status, 404);
}

TEST(RecordingStoreHandlersTest, DeleteOfKnownNameSucceedsAndRemovesIt)
{
	const std::string name = "webserver-input-sequence-tests-delete-me";
	RecordingStore::Save(name, {}, false, 0.0);

	httplib::Request req;
	req.path_params["name"] = name;
	httplib::Response res;
	RecordingStoreHandlers::Delete(req, res);

	EXPECT_NE(res.status, 404);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_EQ(j.at("status").get<std::string>(), "deleted");
	EXPECT_EQ(j.at("name").get<std::string>(), name);
	EXPECT_FALSE(RecordingStore::Get(name).has_value());
}

TEST(RecordingStoreHandlersTest, GetListIncludesASeededEntry)
{
	const std::string name = "webserver-input-sequence-tests-list-me";
	RecordingStore::Save(name, {}, true, 42.0);

	httplib::Request req;
	httplib::Response res;
	RecordingStoreHandlers::GetList(req, res);

	const auto j = nlohmann::json::parse(res.body);
	bool found   = false;
	for (const auto& entry : j.at("recordings")) {
		if (entry.at("name").get<std::string>() == name) {
			found = true;
			EXPECT_EQ(entry.at("event_count").get<int>(), 0);
			EXPECT_EQ(entry.at("duration_ms").get<double>(), 42.0);
			EXPECT_TRUE(entry.at("truncated").get<bool>());
		}
	}
	EXPECT_TRUE(found);

	RecordingStore::Delete(name);
}

} // namespace

namespace {

// -- Event field validation that used to let bad values through --

int PostSequenceStatus(const std::string& body)
{
	httplib::Request req;
	req.body = body;
	httplib::Response res;
	InputSequenceCommand::Post(req, res);
	return res.status;
}

TEST(InputSequencePost, RejectsKeyEventWithoutAKey)
{
	// Used to be queued with key 0, which is KBD_NONE
	EXPECT_EQ(PostSequenceStatus(R"({"events": [{"type": "key"}]})"), 400);
	EXPECT_EQ(PostSequenceStatus(R"({"events": [{"pressed": true}]})"), 400);
}

TEST(InputSequencePost, RejectsANonStringKey)
{
	EXPECT_EQ(PostSequenceStatus(R"({"events": [{"type": "key", "key": 30}]})"),
	          400);
	EXPECT_EQ(PostSequenceStatus(R"({"events": [{"type": "key", "key": null}]})"),
	          400);
	EXPECT_EQ(PostSequenceStatus(R"({"events": [{"type": "key", "key": ["KBD_a"]}]})"),
	          400);
}

TEST(InputSequencePost, RejectsRelativeMoveOutsideFloatRange)
{
	// 1e300 is a valid double and far outside float: narrowing it is
	// undefined behaviour, and 1e39 is just past FLT_MAX.
	EXPECT_EQ(PostSequenceStatus(
	                  R"({"events": [{"type": "mouse_move", "x_rel": 1e300}]})"),
	          400);
	EXPECT_EQ(PostSequenceStatus(
	                  R"({"events": [{"type": "mouse_move", "y_rel": -1e39}]})"),
	          400);
}

TEST(InputSequencePost, RejectsRelativeMoveJustPastTheBound)
{
	EXPECT_EQ(PostSequenceStatus(
	                  R"({"events": [{"type": "mouse_move", "x_rel": 32768}]})"),
	          400);
	EXPECT_EQ(PostSequenceStatus(
	                  R"({"events": [{"type": "mouse_move", "y_rel": -32768}]})"),
	          400);
}

TEST(InputSequencePost, RejectsNonNumericRelativeMove)
{
	EXPECT_EQ(PostSequenceStatus(
	                  R"({"events": [{"type": "mouse_move", "x_rel": "5"}]})"),
	          400);
	EXPECT_EQ(PostSequenceStatus(
	                  R"({"events": [{"type": "mouse_move", "y_rel": true}]})"),
	          400);
	EXPECT_EQ(PostSequenceStatus(
	                  R"({"events": [{"type": "mouse_move", "x_rel": null}]})"),
	          400);
}

TEST(InputSequencePost, RejectsOutOfRangeOrNonNumericWheelDelta)
{
	EXPECT_EQ(PostSequenceStatus(
	                  R"({"events": [{"type": "mouse_wheel", "delta": 1e300}]})"),
	          400);
	EXPECT_EQ(PostSequenceStatus(
	                  R"({"events": [{"type": "mouse_wheel", "delta": "1"}]})"),
	          400);
}

} // namespace

namespace {

std::string PostSequenceError(const std::string& body)
{
	httplib::Request req;
	req.body = body;
	httplib::Response res;
	InputSequenceCommand::Post(req, res);
	if (res.status != 400) {
		return "status " + std::to_string(res.status);
	}
	return nlohmann::json::parse(res.body).at("error").get<std::string>();
}

// -- Frame timing on only some events --

TEST(InputSequencePost, RejectsFrameOnOnlySomeEvents)
{
	// The event without a frame used to get frame 0 and fire right
	// after the press, whatever its 't' said.
	const auto error = PostSequenceError(R"({"events": [
	        {"type": "key", "key": "KBD_a", "pressed": true, "frame": 10},
	        {"type": "key", "key": "KBD_a", "pressed": false, "t": 500}]})");

	EXPECT_NE(error.find("1 of 2"), std::string::npos) << error;
	EXPECT_NE(error.find("'frame'"), std::string::npos) << error;
}

TEST(InputSequencePost, RejectsFrameMissingFromOneEventOfMany)
{
	std::string body = R"({"events": [)";
	for (int i = 0; i < 9; ++i) {
		body += R"({"type": "key", "key": "KBD_a", "frame": )" +
		        std::to_string(i) + "},";
	}
	body += R"({"type": "key", "key": "KBD_a", "pressed": false}]})";

	const auto error = PostSequenceError(body);
	EXPECT_NE(error.find("9 of 10"), std::string::npos) << error;
}

// -- The position fields of a recorded mouse move --

TEST(InputSequencePost, RejectsXNormWithoutYNorm)
{
	const auto error = PostSequenceError(
	        R"({"events": [{"type": "mouse_move", "x_norm": 0.5}]})");
	EXPECT_NE(error.find("together"), std::string::npos) << error;
}

TEST(InputSequencePost, RejectsNormalisedPositionOutsideTheUnitRange)
{
	EXPECT_EQ(PostSequenceStatus(
	                  R"({"events": [{"type": "mouse_move", "x_norm": 1.5, "y_norm": 0.5}]})"),
	          400);
	EXPECT_EQ(PostSequenceStatus(
	                  R"({"events": [{"type": "mouse_move", "x_norm": 0.5, "y_norm": -0.1}]})"),
	          400);
	EXPECT_EQ(PostSequenceStatus(
	                  R"({"events": [{"type": "mouse_move", "x_norm": 1e300, "y_norm": 0}]})"),
	          400);
}

TEST(InputSequencePost, RejectsNonNumericNormalisedPosition)
{
	EXPECT_EQ(PostSequenceStatus(
	                  R"({"events": [{"type": "mouse_move", "x_norm": "0.5", "y_norm": 0.5}]})"),
	          400);
	EXPECT_EQ(PostSequenceStatus(
	                  R"({"events": [{"type": "mouse_move", "x_norm": 0.5, "y_norm": null}]})"),
	          400);
	EXPECT_EQ(PostSequenceStatus(
	                  R"({"events": [{"type": "mouse_move", "x_norm": true, "y_norm": 0.5}]})"),
	          400);
}

TEST(InputSequencePost, RejectsGuestPixelsAndNormalisedPositionTogether)
{
	const auto error = PostSequenceError(R"({"events": [{"type": "mouse_move",
	        "x_abs": 10, "y_abs": 10, "x_norm": 0.5, "y_norm": 0.5}]})");
	EXPECT_NE(error.find("not both"), std::string::npos) << error;
}

TEST(InputSequencePost, RejectsNonNumericHostPosition)
{
	// Ignored when well-formed, but still not a place for arbitrary
	// JSON to ride along.
	const auto error = PostSequenceError(R"({"events": [{"type": "mouse_move",
	        "host_x_abs": {"a": [1, 2, 3]}, "host_y_abs": 5}]})");
	EXPECT_NE(error.find("host_x_abs"), std::string::npos) << error;
}

TEST(InputSequencePost, PositionFieldsBelongToMouseMovesOnly)
{
	EXPECT_EQ(PostSequenceStatus(
	                  R"({"events": [{"type": "key", "key": "KBD_a", "x_norm": 0.5, "y_norm": 0.5}]})"),
	          400);
	EXPECT_EQ(PostSequenceStatus(
	                  R"({"events": [{"type": "mouse_button", "host_x_abs": 1}]})"),
	          400);
}

// KBD_NONE has no scancode. Dispatched, it ended the emulator with
// E_Exit("Missing key in codeset 1"); the name used to be in the table.
TEST(InputSequencePost, RejectsTheKeyThatIsNoKey)
{
	for (const auto* name : {"KBD_NONE",
	                         "KBD_LAST",
	                         "kbd_none",
	                         "KBD_none",
	                         "KBD_NONE ",
	                         " KBD_NONE",
	                         "",
	                         "KBD_",
	                         "0"}) {
		for (const auto* pressed : {"true", "false"}) {
			const auto body = std::string(R"({"events": [{"type": "key", "key": ")") +
			                  name + R"(", "pressed": )" + pressed +
			                  "}]}";
			EXPECT_EQ(PostSequenceStatus(body), 400) << body;
		}
	}
	const auto error = PostSequenceError(
	        R"({"events": [{"type": "key", "key": "KBD_NONE"}]})");
	EXPECT_NE(error.find("Unknown key"), std::string::npos) << error;

	// Behind valid events as well: nothing of the sequence is queued
	EXPECT_EQ(PostSequenceStatus(R"({"events": [
	        {"type": "key", "key": "KBD_a"},
	        {"type": "key", "key": "KBD_NONE"}]})"),
	          400);
}

TEST(InputSequencePost, AnUnknownKeyNameIsNotEchoedInFull)
{
	const auto body  = R"({"events": [{"type": "key", "key": ")" +
	                   std::string(100000, 'A') + R"("}]})";
	const auto error = PostSequenceError(body);
	EXPECT_NE(error.find("Unknown key"), std::string::npos);
	EXPECT_LT(error.size(), 200u);
}

// get<int64_t>() cut 2.7 down to 2, took true for 1 and has undefined
// behaviour for a float out of range.
TEST(InputSequencePost, RejectsAFrameThatIsNotAPlainInteger)
{
	for (const auto* frame : {"2.7",
	                          "2.0",
	                          "1e30",
	                          "-1e30",
	                          "1e2",
	                          "true",
	                          "\"3\"",
	                          "null",
	                          "[3]",
	                          "{}",
	                          "-1",
	                          "18446744073709551615",
	                          "1000000001"}) {
		const auto body = std::string(R"({"events": [{"type": "key", "key": "KBD_a", "frame": )") +
		                  frame + "}]}";
		EXPECT_EQ(PostSequenceStatus(body), 400) << body;
		EXPECT_NE(PostSequenceError(body).find("'frame'"), std::string::npos)
		        << body;
	}
}

TEST(InputSequencePost, RejectsATimeThatIsNotANumber)
{
	for (const auto* field : {"t", "delay_ms"}) {
		for (const auto* value :
		     {"true", "false", "\"5\"", "null", "[5]", "{}"}) {
			const auto body = std::string(R"({"events": [{"type": "key", "key": "KBD_a", ")") +
			                  field + "\": " + value + "}]}";
			EXPECT_EQ(PostSequenceStatus(body), 400) << body;
			EXPECT_NE(PostSequenceError(body).find(field),
			          std::string::npos)
			        << body;
		}
	}
}

} // namespace
