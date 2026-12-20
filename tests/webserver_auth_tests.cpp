// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "webserver/control.h"
#include "webserver/private/auth.h"
#include "webserver/webserver.h"

#include <optional>
#include <set>
#include <string>

#include <gtest/gtest.h>

#include "json/json.h"

using Webserver::AllowedOrigins;
using Webserver::CheckRequestOrigin;
using Webserver::ConstantTimeEquals;
using Webserver::ControlHandlers;
using Webserver::EngineName;
using Webserver::IsLoopbackBindAddress;
using Webserver::IsPublicApiPath;
using Webserver::IsPublicDocPath;
using Webserver::McpProtocol;
using Webserver::OriginVerdict;

namespace {

const std::string token =
        "8f3a1c5e9b2d4f6a8c0e2a4c6e8f0a1b"
        "3d5f7a9c1e3b5d7f9a1c3e5b7d9f1a3c";

TEST(WebserverAuth, EqualTokensMatch)
{
	EXPECT_TRUE(ConstantTimeEquals(token, token));
	EXPECT_TRUE(ConstantTimeEquals(std::string(token), std::string(token)));
}

TEST(WebserverAuth, EmptyStringsMatch)
{
	EXPECT_TRUE(ConstantTimeEquals("", ""));
}

// A request without an Authorization header yields an empty candidate
// token; it must never compare equal to the real one.
TEST(WebserverAuth, EmptyCandidateRejected)
{
	EXPECT_FALSE(ConstantTimeEquals("", token));
	EXPECT_FALSE(ConstantTimeEquals(token, ""));
}

TEST(WebserverAuth, DifferentLengthsRejected)
{
	EXPECT_FALSE(ConstantTimeEquals(token, token + "0"));
	EXPECT_FALSE(ConstantTimeEquals(token, token.substr(0, 63)));
}

TEST(WebserverAuth, FirstByteDifferenceRejected)
{
	auto candidate = token;
	candidate[0]   = '0';
	ASSERT_NE(candidate, token);
	EXPECT_FALSE(ConstantTimeEquals(candidate, token));
}

TEST(WebserverAuth, MiddleByteDifferenceRejected)
{
	auto candidate = token;
	candidate[31]  = '0';
	ASSERT_NE(candidate, token);
	EXPECT_FALSE(ConstantTimeEquals(candidate, token));
}

TEST(WebserverAuth, LastByteDifferenceRejected)
{
	auto candidate = token;
	candidate[63]  = '0';
	ASSERT_NE(candidate, token);
	EXPECT_FALSE(ConstantTimeEquals(candidate, token));
}

// All bytes different must reject just like one byte different. The
// constant-time property itself is structural (no early exit in the
// loop); a wall-clock assertion would be flaky, so it is not tested.
TEST(WebserverAuth, CompletelyDifferentRejected)
{
	const std::string candidate(token.size(), 'z');
	EXPECT_FALSE(ConstantTimeEquals(candidate, token));
}

// Embedded null bytes must participate in the comparison, not
// terminate it.
TEST(WebserverAuth, EmbeddedNullBytesCompared)
{
	std::string a = "ab";
	std::string b = "ab";
	a += '\0';
	b += '\0';
	a += "cd";
	b += "ce";
	EXPECT_FALSE(ConstantTimeEquals(a, b));

	auto c = a;
	EXPECT_TRUE(ConstantTimeEquals(a, c));
}

// -- Cross-origin request check (Origin / Sec-Fetch-Site) --

constexpr int TestPort = 8386;

// What setup_security collects for the default 127.0.0.1 bind, plus
// the IPv6 forms a "::1" bind adds.
const std::set<std::string> test_hostnames = {"127.0.0.1", "localhost", "::1", "[::1]"};

const std::set<std::string> test_origins = AllowedOrigins(test_hostnames, TestPort);

OriginVerdict check_api(const std::optional<std::string>& origin,
                        const std::optional<std::string>& fetch_site = std::nullopt)
{
	return CheckRequestOrigin(origin, fetch_site, test_origins, false);
}

TEST(WebserverOrigin, AllowedOriginsCarryThePort)
{
	const std::set<std::string> expected = {"http://127.0.0.1:8386",
	                                        "http://localhost:8386",
	                                        "http://[::1]:8386"};
	EXPECT_EQ(test_origins, expected);
}

// Browsers leave the port out of the Origin header on port 80.
TEST(WebserverOrigin, AllowedOriginsOmitDefaultPort)
{
	const std::set<std::string> expected = {"http://127.0.0.1",
	                                        "http://localhost"};
	EXPECT_EQ(AllowedOrigins({"127.0.0.1", "localhost"}, 80), expected);
}

TEST(WebserverOrigin, AllowedOriginsSkipEmptyAndUnbracketedIpv6)
{
	EXPECT_TRUE(AllowedOrigins({"", "::1", "::"}, TestPort).empty());
}

TEST(WebserverOrigin, NoHeadersAllowed)
{
	EXPECT_EQ(check_api(std::nullopt), OriginVerdict::Allowed);
}

TEST(WebserverOrigin, SameOriginAllowedForEachHostForm)
{
	for (const auto* origin :
	     {"http://127.0.0.1:8386", "http://localhost:8386", "http://[::1]:8386"}) {
		EXPECT_EQ(check_api(origin), OriginVerdict::Allowed) << origin;
		EXPECT_EQ(check_api(origin, "same-origin"), OriginVerdict::Allowed)
		        << origin;
	}
}

TEST(WebserverOrigin, ForeignOriginRejected)
{
	for (const auto* origin : {"http://evil.example",
	                           "http://evil.example:8386",
	                           "https://evil.example",
	                           "http://192.168.1.10:8386",
	                           "http://[::2]:8386"}) {
		EXPECT_EQ(check_api(origin), OriginVerdict::ForbiddenOrigin)
		        << origin;
	}
}

// Sandboxed iframes, data: URLs and cross-origin redirects send "null".
TEST(WebserverOrigin, NullOriginRejected)
{
	EXPECT_EQ(check_api("null"), OriginVerdict::ForbiddenOrigin);
}

TEST(WebserverOrigin, HttpsSchemeRejected)
{
	EXPECT_EQ(check_api("https://127.0.0.1:8386"), OriginVerdict::ForbiddenOrigin);
	EXPECT_EQ(check_api("https://localhost:8386"), OriginVerdict::ForbiddenOrigin);
}

TEST(WebserverOrigin, PortMismatchRejected)
{
	for (const auto* origin : {"http://127.0.0.1",
	                           "http://127.0.0.1:80",
	                           "http://127.0.0.1:8387",
	                           "http://127.0.0.1:3000",
	                           "http://localhost:18386",
	                           "http://127.0.0.1:08386",
	                           "http://127.0.0.1:8386:8386",
	                           "http://[::1]",
	                           "http://[::1]:8387"}) {
		EXPECT_EQ(check_api(origin), OriginVerdict::ForbiddenOrigin)
		        << origin;
	}
}

// On port 80 the explicit ":80" form is not what a browser sends, and
// the server port must not leak in from another instance's set.
TEST(WebserverOrigin, DefaultPortComparedExactly)
{
	const auto origins = AllowedOrigins({"127.0.0.1"}, 80);
	EXPECT_EQ(CheckRequestOrigin("http://127.0.0.1", std::nullopt, origins, false),
	          OriginVerdict::Allowed);
	EXPECT_EQ(CheckRequestOrigin("http://127.0.0.1:8386", std::nullopt, origins, false),
	          OriginVerdict::ForbiddenOrigin);
}

TEST(WebserverOrigin, MalformedOriginRejected)
{
	for (const auto* origin : {"",
	                           "http://",
	                           "http:",
	                           "127.0.0.1:8386",
	                           "//127.0.0.1:8386",
	                           "http:/127.0.0.1:8386",
	                           "http://127.0.0.1:8386/",
	                           "http://127.0.0.1:8386/index.html",
	                           "http://127.0.0.1:8386?x",
	                           "http://127.0.0.1:8386#x",
	                           "http://127.0.0.1:",
	                           "http://:8386",
	                           "http://::1:8386",
	                           "http://[::1:8386",
	                           "ftp://127.0.0.1:8386",
	                           "file://",
	                           "*"}) {
		EXPECT_EQ(check_api(origin), OriginVerdict::ForbiddenOrigin)
		        << origin;
	}
}

TEST(WebserverOrigin, LookalikeOriginsRejected)
{
	for (const auto* origin : {"http://127.0.0.1:8386@evil.example",
	                           "http://127.0.0.1:8386@evil.example:8386",
	                           "http://evil.example@127.0.0.1:8386",
	                           "http://user:pw@127.0.0.1:8386",
	                           "http://127.0.0.1.:8386",
	                           "http://localhost.:8386",
	                           "http://127.0.0.1.evil.example:8386",
	                           "http://localhost.evil.example:8386",
	                           "http://evil-localhost:8386",
	                           "http://LOCALHOST:8386",
	                           "http://Localhost:8386",
	                           "HTTP://localhost:8386",
	                           "http://[::1%25lo0]:8386",
	                           "http://0x7f.0.0.1:8386",
	                           "http://2130706433:8386",
	                           " http://127.0.0.1:8386",
	                           "http://127.0.0.1:8386 ",
	                           "http://127.0.0.1 :8386",
	                           "http://127.0.0.1:8386\t",
	                           "http://127.0.0.1:8386\r\nX: y",
	                           "http://127.0.0.1:8386, http://evil.example",
	                           "http://127.0.0.1:8386 http://evil.example",
	                           "http://evil.example http://127.0.0.1:8386"}) {
		EXPECT_EQ(check_api(origin), OriginVerdict::ForbiddenOrigin)
		        << origin;
	}

	const std::string embedded_null("http://127.0.0.1:8386\0", 22);
	EXPECT_EQ(check_api(embedded_null), OriginVerdict::ForbiddenOrigin);
}

TEST(WebserverOrigin, FetchSiteSameOriginAndNoneAllowed)
{
	EXPECT_EQ(check_api(std::nullopt, "same-origin"), OriginVerdict::Allowed);
	EXPECT_EQ(check_api(std::nullopt, "none"), OriginVerdict::Allowed);
}

// same-site covers another port on localhost, which is still a
// different origin. Unknown values fail closed.
TEST(WebserverOrigin, OtherFetchSiteValuesRejected)
{
	for (const auto* fetch_site : {"cross-site",
	                               "same-site",
	                               "",
	                               "Same-Origin",
	                               "NONE",
	                               "same-origin ",
	                               "same-origin, none",
	                               "bogus"}) {
		EXPECT_EQ(check_api(std::nullopt, fetch_site),
		          OriginVerdict::ForbiddenFetchSite)
		        << fetch_site;
	}
}

// A forged Sec-Fetch-Site cannot rescue a foreign Origin.
TEST(WebserverOrigin, ForeignOriginRejectedWhateverFetchSiteSays)
{
	EXPECT_EQ(check_api("http://evil.example", "same-origin"),
	          OriginVerdict::ForbiddenOrigin);
	EXPECT_EQ(check_api("http://evil.example", "none"),
	          OriginVerdict::ForbiddenOrigin);
	EXPECT_EQ(check_api("http://127.0.0.1:8386", "cross-site"),
	          OriginVerdict::ForbiddenFetchSite);
}

// A link on another site may open the documentation pages, but the
// exemption covers Sec-Fetch-Site only, never a foreign Origin.
TEST(WebserverOrigin, PublicDocPathsNavigableFromOtherSites)
{
	for (const auto* fetch_site :
	     {"cross-site", "same-site", "none", "same-origin"}) {
		EXPECT_EQ(CheckRequestOrigin(std::nullopt, fetch_site, test_origins, true),
		          OriginVerdict::Allowed)
		        << fetch_site;
	}
	EXPECT_EQ(CheckRequestOrigin("http://evil.example", "cross-site", test_origins, true),
	          OriginVerdict::ForbiddenOrigin);
	EXPECT_EQ(CheckRequestOrigin("null", std::nullopt, test_origins, true),
	          OriginVerdict::ForbiddenOrigin);
}

// No allowed origin at all must not turn into "allow everything".
TEST(WebserverOrigin, EmptyAllowlistRejectsEveryOrigin)
{
	const std::set<std::string> none;
	EXPECT_EQ(CheckRequestOrigin("http://127.0.0.1:8386", std::nullopt, none, false),
	          OriginVerdict::ForbiddenOrigin);
	EXPECT_EQ(CheckRequestOrigin("", std::nullopt, none, false),
	          OriginVerdict::ForbiddenOrigin);
	EXPECT_EQ(CheckRequestOrigin(std::nullopt, std::nullopt, none, false),
	          OriginVerdict::Allowed);
}

// -- Documentation path allowlist (token bypass) --

TEST(WebserverDocPath, AllowsDocAssetsForGet)
{
	for (const auto* p : {"/",
	                      "/index.html",
	                      "/style-index.css",
	                      "/api.html",
	                      "/openapi.json",
	                      "/swagger-ui.css",
	                      "/swagger-ui-bundle.js",
	                      "/debugger.html",
	                      "/control.html"}) {
		EXPECT_TRUE(IsPublicDocPath("GET", p)) << p;
		EXPECT_TRUE(IsPublicDocPath("HEAD", p)) << p;
	}
}

TEST(WebserverDocPath, RejectsNonReadMethods)
{
	EXPECT_FALSE(IsPublicDocPath("POST", "/openapi.json"));
	EXPECT_FALSE(IsPublicDocPath("PUT", "/index.html"));
	EXPECT_FALSE(IsPublicDocPath("DELETE", "/"));
	EXPECT_FALSE(IsPublicDocPath("OPTIONS", "/api.html"));
}

TEST(WebserverDocPath, NeverExposesTokenFile)
{
	EXPECT_FALSE(IsPublicDocPath("GET", "/api_token"));
	EXPECT_FALSE(IsPublicDocPath("GET", "/.dosbox/api_token"));
}

TEST(WebserverDocPath, RejectsApiEndpoints)
{
	EXPECT_FALSE(IsPublicDocPath("GET", "/api/v1/status"));
	EXPECT_FALSE(IsPublicDocPath("GET", "/api/v1/cpu/state"));
}

TEST(WebserverDocPath, RejectsTraversalAndTrickyVariants)
{
	// httplib hands us the already-decoded path; an exact-match allowlist
	// fails closed on anything that is not byte-for-byte a known asset.
	EXPECT_FALSE(IsPublicDocPath("GET", "/openapi.json/../api_token"));
	EXPECT_FALSE(IsPublicDocPath("GET", "/../api_token"));
	EXPECT_FALSE(IsPublicDocPath("GET", "/./index.html"));
	EXPECT_FALSE(IsPublicDocPath("GET", "//index.html"));
	EXPECT_FALSE(IsPublicDocPath("GET", "/index.html "));
	EXPECT_FALSE(IsPublicDocPath("GET", "/INDEX.HTML"));
	EXPECT_FALSE(IsPublicDocPath("GET", "/openapi.json?x=1"));
	EXPECT_FALSE(IsPublicDocPath("GET", ""));
}

// -- Pre-auth API path allowlist (4.2: GET /api/v1/hello) --

TEST(WebserverApiPath, AllowsHelloForGetAndHead)
{
	EXPECT_TRUE(IsPublicApiPath("GET", "/api/v1/hello"));
	EXPECT_TRUE(IsPublicApiPath("HEAD", "/api/v1/hello"));
}

TEST(WebserverApiPath, RejectsNonReadMethods)
{
	EXPECT_FALSE(IsPublicApiPath("POST", "/api/v1/hello"));
	EXPECT_FALSE(IsPublicApiPath("PUT", "/api/v1/hello"));
	EXPECT_FALSE(IsPublicApiPath("DELETE", "/api/v1/hello"));
}

TEST(WebserverApiPath, RejectsEveryOtherApiEndpoint)
{
	EXPECT_FALSE(IsPublicApiPath("GET", "/api/v1/status"));
	EXPECT_FALSE(IsPublicApiPath("GET", "/api/v1/dosbox/info"));
	EXPECT_FALSE(IsPublicApiPath("GET", "/api/v1/cpu/state"));
}

TEST(WebserverApiPath, RejectsTraversalAndTrickyVariants)
{
	EXPECT_FALSE(IsPublicApiPath("GET", "/api/v1/hello/../dosbox/info"));
	EXPECT_FALSE(IsPublicApiPath("GET", "/api/v1/hello/"));
	EXPECT_FALSE(IsPublicApiPath("GET", "/api/v1/hello?x=1"));
	EXPECT_FALSE(IsPublicApiPath("GET", "/API/V1/HELLO"));
	EXPECT_FALSE(IsPublicApiPath("GET", ""));
}

TEST(WebserverApiPath, NeverOverlapsWithDocPathAllowlist)
{
	// The two predicates are deliberately separate (see IsPublicApiPath's
	// header comment) - confirm neither allowlist secretly covers the
	// other's one path.
	EXPECT_FALSE(IsPublicDocPath("GET", "/api/v1/hello"));
	for (const auto* p : {"/",
	                      "/index.html",
	                      "/style-index.css",
	                      "/api.html",
	                      "/openapi.json",
	                      "/swagger-ui.css",
	                      "/swagger-ui-bundle.js",
	                      "/debugger.html",
	                      "/control.html"}) {
		EXPECT_FALSE(IsPublicApiPath("GET", p)) << p;
	}
}

// -- GET /api/v1/hello response shape --
//
// Not a Command/Bridge test: ControlHandlers::GetHello never touches
// emulator state or crosses the Bridge (that's the whole point of it
// being pre-auth), so it's safe and meaningful to call directly.

TEST(WebserverHello, ReportsExactlyNameVersionAndProtocol)
{
	httplib::Request req;
	httplib::Response res;
	ControlHandlers::GetHello(req, res);

	const auto j = nlohmann::json::parse(res.body);
	EXPECT_EQ(j.at("name").get<std::string>(), EngineName);
	EXPECT_EQ(j.at("mcp_protocol").get<std::string>(), McpProtocol);
	EXPECT_TRUE(j.at("version").is_string());
	EXPECT_FALSE(j.at("version").get<std::string>().empty());

	// Exactly these three fields - no pid, uptime, or anything else that
	// would need per-instance state or a Bridge crossing.
	EXPECT_EQ(j.size(), 3u);
}

// -- Loopback bind-address allowlist (webserver_allow_remote /
// webserver_require_auth gating) --

TEST(WebserverBindAddress, AllowsRecognizedLoopbackForms)
{
	EXPECT_TRUE(IsLoopbackBindAddress("127.0.0.1"));
	EXPECT_TRUE(IsLoopbackBindAddress("::1"));
	EXPECT_TRUE(IsLoopbackBindAddress("localhost"));
}

TEST(WebserverBindAddress, RejectsWildcardAddresses)
{
	EXPECT_FALSE(IsLoopbackBindAddress("0.0.0.0"));
	EXPECT_FALSE(IsLoopbackBindAddress("::"));
}

TEST(WebserverBindAddress, RejectsNonLoopbackAddresses)
{
	// A LAN address or an off-box hostname must never be treated as
	// loopback just because it isn't one of the two wildcard forms.
	EXPECT_FALSE(IsLoopbackBindAddress("192.168.1.50"));
	EXPECT_FALSE(IsLoopbackBindAddress("10.0.0.5"));
	EXPECT_FALSE(IsLoopbackBindAddress("example.com"));
	EXPECT_FALSE(IsLoopbackBindAddress(""));
}

TEST(WebserverBindAddress, RejectsTrickyVariants)
{
	// Exact match only, same discipline as IsPublicDocPath/IsPublicApiPath.
	EXPECT_FALSE(IsLoopbackBindAddress("LOCALHOST"));
	EXPECT_FALSE(IsLoopbackBindAddress("127.0.0.1 "));
	EXPECT_FALSE(IsLoopbackBindAddress(" 127.0.0.1"));
	EXPECT_FALSE(IsLoopbackBindAddress("127.0.0.2"));
	EXPECT_FALSE(IsLoopbackBindAddress("[::1]"));
}

} // namespace
