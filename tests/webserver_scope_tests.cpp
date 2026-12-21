// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "webserver/bridge.h"
#include "webserver/private/memory.h"
#include "webserver/wait.h"
#include "webserver/webserver.h"

#include <chrono>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

using Webserver::InsufficientScope;
using Webserver::ParseTokenScopes;
using Webserver::RegisteredApiRoutes;
using Webserver::RequiredScopeFor;
using Webserver::RequiredScopeForWait;
using Webserver::RequireScope;
using Webserver::ScopeAllowed;
using Webserver::SetGrantedTokenScopes;
using Webserver::TokenScope;
using Webserver::TokenScopeName;
using Webserver::WaitCondition;
using Webserver::WaitHandlers;
using Webserver::WriteMemoryCommand;
using Webserver::WriteMemoryNeedsReadScope;

namespace {

// Guards against the same drift 4.1 fixed for openapi.json: every route
// the server actually registers must classify to a scope, or a scoped
// token would either wrongly deny it (if RequiredScopeFor is fixed to
// fail closed, as it is) or - had it been implemented the other way -
// silently bypass the check for a route someone forgot to add to the
// table.
TEST(WebserverScope, EveryRegisteredRouteHasARequiredScope)
{
	for (const auto& [method, path] : RegisteredApiRoutes()) {
		EXPECT_TRUE(RequiredScopeFor(method, path).has_value())
		        << method << " " << path << " has no scope classification";
	}
}

TEST(WebserverScope, UnrecognizedRouteHasNoScope)
{
	EXPECT_FALSE(RequiredScopeFor("GET", "/api/v1/nonexistent").has_value());
	EXPECT_FALSE(RequiredScopeFor("PATCH", "/api/v1/status").has_value());
}

// httplib answers HEAD from a registered GET handler with no separate
// registration - a HEAD request must classify the same as the matching
// GET, or turning scoping on breaks a HEAD request that worked before
// (a real regression this caught during live verification: an
// unscoped instance answered 200 to HEAD /api/v1/cpu/state, a scoped
// one with 'read' granted answered 403, because only "GET"/"POST"/
// "PUT"/"DELETE" were ever compared).
TEST(WebserverScope, HeadClassifiesTheSameAsTheMatchingGet)
{
	EXPECT_EQ(RequiredScopeFor("HEAD", "/api/v1/cpu/state"),
	          RequiredScopeFor("GET", "/api/v1/cpu/state"));
	EXPECT_EQ(RequiredScopeFor("HEAD", "/api/v1/dosbox/info"), TokenScope::Read);
	// HEAD must not leak into a route only registered for a write verb.
	EXPECT_FALSE(RequiredScopeFor("HEAD", "/api/v1/cpu/register").has_value());
}

TEST(WebserverScope, DosboxInfoIsClassifiedDespiteNotBeingInTheRouteTable)
{
	const auto scope = RequiredScopeFor("GET", "/api/v1/dosbox/info");
	ASSERT_TRUE(scope.has_value());
	EXPECT_EQ(*scope, TokenScope::Read);
}

TEST(WebserverScope, SpotChecksMatchTheDocumentedVocabulary)
{
	EXPECT_EQ(RequiredScopeFor("GET", "/api/v1/cpu/state"), TokenScope::Read);
	EXPECT_EQ(RequiredScopeFor("PUT", "/api/v1/cpu/register"), TokenScope::Write);
	EXPECT_EQ(RequiredScopeFor("POST", "/api/v1/input/sequence"),
	          TokenScope::Input);
	EXPECT_EQ(RequiredScopeFor("POST", "/api/v1/script/load"), TokenScope::Script);
	EXPECT_EQ(RequiredScopeFor("GET", "/api/v1/video/frame"), TokenScope::Media);
	EXPECT_EQ(RequiredScopeFor("POST", "/api/v1/debug/pause"), TokenScope::Debug);
	EXPECT_EQ(RequiredScopeFor("POST", "/api/v1/dosbox/shutdown"),
	          TokenScope::Control);
}

// The pre-routing handler matches scopes against the request's concrete
// path, not the httplib ":name" pattern - these are the routes with path
// parameters, so this is the part most likely to be silently wrong.
TEST(WebserverScope, MatchesParameterizedRoutesByConcretePath)
{
	EXPECT_EQ(RequiredScopeFor("GET", "/api/v1/memory/1000/16"),
	          TokenScope::Read);
	EXPECT_EQ(RequiredScopeFor("GET", "/api/v1/memory/0040/1000/16"),
	          TokenScope::Read);
	EXPECT_EQ(RequiredScopeFor("PUT", "/api/v1/memory/1000"), TokenScope::Write);
	EXPECT_EQ(RequiredScopeFor("PUT", "/api/v1/memory/0040/1000"),
	          TokenScope::Write);
	EXPECT_EQ(RequiredScopeFor("GET", "/api/v1/debug/disassemble/0040/1000/16"),
	          TokenScope::Debug);
	EXPECT_EQ(RequiredScopeFor("DELETE", "/api/v1/input/recordings/mine"),
	          TokenScope::Input);

	// A segment count mismatch must not accidentally match a shorter or
	// longer pattern.
	EXPECT_FALSE(RequiredScopeFor("GET", "/api/v1/memory/1000").has_value());
	// "/api/v1/memory/1000/16/extra" is not actually a mismatch: it has
	// the same segment count as "/api/v1/memory/:segment/:offset/:len"
	// and legitimately matches that pattern instead - a real, expected
	// ambiguity between the two memory-read routes, not a matcher bug.
	// One segment further than either pattern is the real mismatch case.
	EXPECT_FALSE(
	        RequiredScopeFor("GET", "/api/v1/memory/1000/16/extra/more").has_value());
	// An empty path parameter segment (a trailing/doubled slash) must not
	// match either - :name requires a non-empty segment.
	EXPECT_FALSE(RequiredScopeFor("PUT", "/api/v1/memory/").has_value());
}

TEST(WebserverScope, TokenScopeNameCoversEveryEnumerator)
{
	for (const auto scope : {TokenScope::Read,
	                         TokenScope::Write,
	                         TokenScope::Input,
	                         TokenScope::Script,
	                         TokenScope::Media,
	                         TokenScope::Debug,
	                         TokenScope::Control}) {
		EXPECT_FALSE(TokenScopeName(scope).empty());
	}
}

TEST(WebserverParseTokenScopes, EmptyStringMeansUnrestricted)
{
	EXPECT_EQ(ParseTokenScopes(""), std::nullopt);
}

TEST(WebserverParseTokenScopes, ParsesEachKnownScopeName)
{
	for (const auto scope : {TokenScope::Read,
	                         TokenScope::Write,
	                         TokenScope::Input,
	                         TokenScope::Script,
	                         TokenScope::Media,
	                         TokenScope::Debug,
	                         TokenScope::Control}) {
		const auto granted = ParseTokenScopes(TokenScopeName(scope));
		ASSERT_TRUE(granted.has_value());
		EXPECT_EQ(*granted, std::set<TokenScope>{scope});
	}
}

TEST(WebserverParseTokenScopes, ParsesCommaSeparatedListWithWhitespace)
{
	const auto granted = ParseTokenScopes("read, input,  media");
	ASSERT_TRUE(granted.has_value());
	EXPECT_EQ(*granted,
	          (std::set<TokenScope>{TokenScope::Read,
	                                TokenScope::Input,
	                                TokenScope::Media}));
}

TEST(WebserverParseTokenScopes, DuplicateEntriesCollapse)
{
	const auto granted = ParseTokenScopes("read,read,read");
	ASSERT_TRUE(granted.has_value());
	EXPECT_EQ(*granted, std::set<TokenScope>{TokenScope::Read});
}

// A typo can only narrow what a configured token can do, never widen it:
// an unrecognized entry is dropped, not treated as "grant everything" or
// as a parse failure that falls back to unrestricted.
TEST(WebserverParseTokenScopes, UnknownEntryIsDroppedNotFatal)
{
	const auto granted = ParseTokenScopes("read,bogus,write");
	ASSERT_TRUE(granted.has_value());
	EXPECT_EQ(*granted,
	          (std::set<TokenScope>{TokenScope::Read, TokenScope::Write}));
}

// Every entry unrecognized still returns a present-but-empty set, not
// nullopt - the operator explicitly configured scoping, so the token
// grants nothing rather than silently falling back to unrestricted.
TEST(WebserverParseTokenScopes, AllUnknownEntriesYieldsEmptyGrantedSet)
{
	const auto granted = ParseTokenScopes("bogus,also-bogus");
	ASSERT_TRUE(granted.has_value());
	EXPECT_TRUE(granted->empty());
}

// The granted set is process-wide; put "unrestricted" back whatever the
// test does.
class ScopedGrant {
public:
	explicit ScopedGrant(std::set<TokenScope> scopes)
	{
		SetGrantedTokenScopes(std::move(scopes));
	}
	~ScopedGrant()
	{
		SetGrantedTokenScopes(std::nullopt);
	}
	ScopedGrant(const ScopedGrant&)            = delete;
	ScopedGrant& operator=(const ScopedGrant&) = delete;
};

const std::vector<TokenScope> all_scopes = {
        TokenScope::Read,
        TokenScope::Write,
        TokenScope::Input,
        TokenScope::Script,
        TokenScope::Media,
        TokenScope::Debug,
        TokenScope::Control,
};

TEST(WebserverRequireScope, UnrestrictedTokenPassesEveryScope)
{
	SetGrantedTokenScopes(std::nullopt);
	for (const auto scope : all_scopes) {
		EXPECT_NO_THROW(RequireScope(scope)) << TokenScopeName(scope);
	}
}

TEST(WebserverRequireScope, ThrowsForEveryScopeNotGranted)
{
	const ScopedGrant grant({TokenScope::Read, TokenScope::Input});

	EXPECT_NO_THROW(RequireScope(TokenScope::Read));
	EXPECT_NO_THROW(RequireScope(TokenScope::Input));
	for (const auto scope : {TokenScope::Write,
	                         TokenScope::Script,
	                         TokenScope::Media,
	                         TokenScope::Debug,
	                         TokenScope::Control}) {
		EXPECT_THROW(RequireScope(scope), InsufficientScope)
		        << TokenScopeName(scope);
	}
}

TEST(WebserverRequireScope, EmptyGrantRefusesEverything)
{
	const ScopedGrant grant({});
	for (const auto scope : all_scopes) {
		EXPECT_THROW(RequireScope(scope), InsufficientScope)
		        << TokenScopeName(scope);
	}
}

TEST(WebserverRequireScope, ExceptionCarriesTheScopeAndTheRouteCheckMessage)
{
	const ScopedGrant grant({TokenScope::Read});
	try {
		RequireScope(TokenScope::Debug);
		FAIL() << "expected InsufficientScope";
	} catch (const InsufficientScope& e) {
		EXPECT_EQ(e.scope, TokenScope::Debug);
		EXPECT_STREQ(e.what(), "Token is missing the 'debug' scope");
	}
}

// Each wait condition is held to the scope of the route that hands out
// the same data directly.
TEST(WebserverWaitScope, ConditionsMapToTheScopeOfWhatTheyObserve)
{
	EXPECT_EQ(RequiredScopeForWait(WaitCondition::Text),
	          RequiredScopeFor("GET", "/api/v1/video/text"));
	EXPECT_EQ(RequiredScopeForWait(WaitCondition::ScreenChange),
	          RequiredScopeFor("GET", "/api/v1/video/frame/info"));
	EXPECT_EQ(RequiredScopeForWait(WaitCondition::ReplayDone),
	          RequiredScopeFor("GET", "/api/v1/input/replay/status"));
	EXPECT_EQ(RequiredScopeForWait(WaitCondition::Stopped),
	          RequiredScopeFor("GET", "/api/v1/debug/status"));
	EXPECT_EQ(RequiredScopeForWait(WaitCondition::ScriptDone),
	          RequiredScopeFor("GET", "/api/v1/script/status"));
	EXPECT_EQ(RequiredScopeForWait(WaitCondition::Memory),
	          RequiredScopeFor("GET", "/api/v1/memory/0/1"));
	EXPECT_EQ(RequiredScopeForWait(WaitCondition::Frames),
	          RequiredScopeFor("GET", "/api/v1/status"));
	EXPECT_EQ(RequiredScopeForWait(WaitCondition::Program),
	          RequiredScopeFor("GET", "/api/v1/program/state"));
}

void PostWait(const std::string& body)
{
	httplib::Request req;
	req.method = "POST";
	req.path   = "/api/v1/wait";
	req.body   = body;
	httplib::Response res;
	WaitHandlers::Post(req, res);
}

// The leak this closes: a token meant to read status only could poll
// "is this text on screen" one guess at a time, and watch the debugger
// and scripts. The refusal has to come before the request is parked.
TEST(WebserverWaitScope, ReadOnlyTokenCannotProbeScreenScriptsOrDebugger)
{
	const ScopedGrant grant({TokenScope::Read});

	for (const auto* body :
	     {R"({"for":"text","pattern":"password","timeout_ms":3000})",
	      R"({"for":"screen_change","baseline_hash":"0000000000000000","timeout_ms":3000})",
	      R"({"for":"screen_change","baseline_hash":"0000000000000000","source":"frame","timeout_ms":3000})",
	      R"({"for":"script_done","timeout_ms":3000})",
	      R"({"for":"stopped","timeout_ms":3000})",
	      R"({"for":"replay_done","timeout_ms":3000})"}) {
		const auto start = std::chrono::steady_clock::now();
		EXPECT_THROW(PostWait(body), InsufficientScope) << body;
		EXPECT_LT(std::chrono::steady_clock::now() - start,
		          std::chrono::seconds(2))
		        << body;
	}
}

// A malformed body is still a 400, not a 403: the scope is only known
// once "for" has parsed.
TEST(WebserverWaitScope, MalformedRequestIsRejectedBeforeTheScopeCheck)
{
	const ScopedGrant grant({});
	EXPECT_THROW(PostWait(R"({"for":"bogus"})"), std::invalid_argument);
	EXPECT_THROW(PostWait(R"({"for":"text"})"), std::invalid_argument);
}

// -- PUT /api/v1/memory under a write-only token --

TEST(WebserverMemoryWriteScope, CompareOrRegisterBaseNeedsRead)
{
	using Webserver::Segment;

	EXPECT_FALSE(WriteMemoryNeedsReadScope(Segment::None, false));
	EXPECT_TRUE(WriteMemoryNeedsReadScope(Segment::None, true));
	for (const auto base :
	     {Segment::CS, Segment::SS, Segment::DS, Segment::ES, Segment::FS, Segment::GS}) {
		EXPECT_TRUE(WriteMemoryNeedsReadScope(base, false));
		EXPECT_TRUE(WriteMemoryNeedsReadScope(base, true));
	}
}

void PutMemory(const std::optional<std::string>& segment,
               const std::optional<std::string>& if_match)
{
	httplib::Request req;
	req.method                = "PUT";
	req.path_params["offset"] = "0x500";
	if (segment) {
		req.path_params["segment"] = *segment;
	}
	req.set_header("Content-Type", "application/octet-stream");
	if (if_match) {
		req.set_header("If-Match", *if_match);
	}
	req.body = "A";
	httplib::Response res;
	WriteMemoryCommand::Put(req, res);
}

// The leak this closes: the 412 body of a failed compare holds the bytes
// at the address, so a token that may only write could read memory one
// guess at a time. The refusal has to come before anything is queued.
TEST(WebserverMemoryWriteScope, WriteOnlyTokenCannotCompare)
{
	const ScopedGrant grant({TokenScope::Write});

	EXPECT_THROW(PutMemory(std::nullopt, "QQ=="), InsufficientScope);
	EXPECT_THROW(PutMemory(std::nullopt, "\"QQ==\""), InsufficientScope);
	EXPECT_THROW(PutMemory("0x40", "QQ=="), InsufficientScope);
	// Empty and undecodable values are refused the same way, not
	// passed on as an unconditional write or answered with a 400 that
	// tells the two apart.
	EXPECT_THROW(PutMemory(std::nullopt, ""), InsufficientScope);
	EXPECT_THROW(PutMemory(std::nullopt, "!!!"), InsufficientScope);
}

TEST(WebserverMemoryWriteScope, WriteOnlyTokenCannotUseARegisterAsBase)
{
	const ScopedGrant grant({TokenScope::Write});

	for (const auto* name : {"CS", "ds", "Es", "SS", "fs", "GS"}) {
		EXPECT_THROW(PutMemory(name, std::nullopt), InsufficientScope)
		        << name;
	}
}

// A request that gets past the scope check goes on to the Bridge. Closed,
// it refuses the command at once: no emulation thread runs here, and an
// open one would hold the test for the full timeout.
class ClosedBridge {
public:
	ClosedBridge()
	{
		Webserver::Bridge::Instance().Close();
	}
	~ClosedBridge()
	{
		Webserver::Bridge::Instance().Open();
	}
	ClosedBridge(const ClosedBridge&)            = delete;
	ClosedBridge& operator=(const ClosedBridge&) = delete;
};

// What a write-only token may still do gets past the scope check and
// fails later, with anything but InsufficientScope.
TEST(WebserverMemoryWriteScope, WriteOnlyTokenCanWriteToAPlainAddress)
{
	const ScopedGrant grant({TokenScope::Write});
	const ClosedBridge closed_bridge;

	for (const auto& segment :
	     {std::optional<std::string>(), std::optional<std::string>("0x40")}) {
		try {
			PutMemory(segment, std::nullopt);
			FAIL() << "expected the closed Bridge to refuse the command";
		} catch (const InsufficientScope&) {
			FAIL() << "a plain write must not need the read scope";
		} catch (const Webserver::BridgeNotPumping&) {
		}
	}
}

TEST(WebserverMemoryWriteScope, ReadAndWriteTokenPassesTheScopeCheck)
{
	const ScopedGrant grant({TokenScope::Read, TokenScope::Write});
	const ClosedBridge closed_bridge;

	try {
		PutMemory("DS", "QQ==");
		FAIL() << "expected the closed Bridge to refuse the command";
	} catch (const InsufficientScope&) {
		FAIL() << "read+write covers a compare on a register base";
	} catch (const Webserver::BridgeNotPumping&) {
	}
}

} // namespace
