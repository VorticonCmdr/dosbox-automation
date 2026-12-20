// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "webserver/control.h"
#include "webserver/private/auth.h"
#include "webserver/webserver.h"

#include <chrono>
#include <optional>
#include <set>
#include <string>

#include <gtest/gtest.h>

#include "json/json.h"

using Webserver::AcceptedHost;
using Webserver::BuildHostPolicy;
using Webserver::CheckRequestOrigin;
using Webserver::ConstantTimeEquals;
using Webserver::ControlHandlers;
using Webserver::EngineName;
using Webserver::HostAuthority;
using Webserver::HostPolicy;
using Webserver::IsBracketedIpv6Literal;
using Webserver::IsIpv4Literal;
using Webserver::IsLoopbackBindAddress;
using Webserver::IsPublicApiPath;
using Webserver::IsPublicDocPath;
using Webserver::LogThrottle;
using Webserver::MaxLoggedRequestTextLen;
using Webserver::McpProtocol;
using Webserver::OriginVerdict;
using Webserver::ParseHostHeader;
using Webserver::SameOriginsFor;
using Webserver::SanitizeForLog;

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

// -- Host header check --

bool accepts(const HostPolicy& policy, const std::optional<std::string>& host)
{
	return AcceptedHost(host, policy).has_value();
}

TEST(WebserverHost, ParsesHostnameAndPort)
{
	EXPECT_EQ(ParseHostHeader("localhost:8386"),
	          (HostAuthority{"localhost", 8386}));
	EXPECT_EQ(ParseHostHeader("localhost"),
	          (HostAuthority{"localhost", std::nullopt}));
	EXPECT_EQ(ParseHostHeader("127.0.0.1:1"), (HostAuthority{"127.0.0.1", 1}));
	EXPECT_EQ(ParseHostHeader("[::1]:65535"), (HostAuthority{"[::1]", 65535}));
	EXPECT_EQ(ParseHostHeader("[fd00::5]"),
	          (HostAuthority{"[fd00::5]", std::nullopt}));
	EXPECT_EQ(ParseHostHeader("my-box_2.lan:80"),
	          (HostAuthority{"my-box_2.lan", 80}));
}

TEST(WebserverHost, HostnameIsLowercased)
{
	EXPECT_EQ(ParseHostHeader("LocalHost:8386"),
	          (HostAuthority{"localhost", 8386}));
	EXPECT_EQ(ParseHostHeader("[FD00::A]:8386"),
	          (HostAuthority{"[fd00::a]", 8386}));
}

TEST(WebserverHost, MalformedHostRejected)
{
	for (const auto* host : {"",
	                         ":8386",
	                         "localhost:",
	                         "localhost:0",
	                         "localhost:65536",
	                         "localhost:08386",
	                         "localhost:+8386",
	                         "localhost:-1",
	                         "localhost:8386x",
	                         "localhost:83 86",
	                         "localhost:999999999999999999999",
	                         "localhost:8386:8386",
	                         "localhost.",
	                         "localhost.:8386",
	                         ".localhost",
	                         "127.0.0.1.:8386",
	                         " localhost",
	                         "localhost ",
	                         "local host",
	                         "localhost\t",
	                         "localhost,evil.example",
	                         "localhost/",
	                         "localhost/index.html",
	                         "localhost?x",
	                         "localhost#x",
	                         "localhost\\evil.example",
	                         "http://localhost",
	                         "user@localhost",
	                         "user:pw@localhost:8386",
	                         "localhost:8386@evil.example",
	                         "localhost@evil.example:8386",
	                         "::1",
	                         "::1:8386",
	                         "fd00::5",
	                         "[::1",
	                         "::1]",
	                         "[]",
	                         "[]:8386",
	                         "[:]",
	                         "[::1]8386",
	                         "[::1]]:8386",
	                         "[[::1]]",
	                         "[::1]:",
	                         "[::1%25lo0]:8386",
	                         "[::1%lo0]",
	                         "[localhost]",
	                         "[127.0.0.1]",
	                         "[::g]",
	                         "[::1]evil.example",
	                         "[::1].evil.example:8386",
	                         "l\xc3\xb6"
	                         "calhost",
	                         "*"}) {
		EXPECT_FALSE(ParseHostHeader(host).has_value()) << host;
	}

	const std::string embedded_null("localhost\0:8386", 15);
	EXPECT_FALSE(ParseHostHeader(embedded_null).has_value());
	const std::string null_then_name("localhost\0.evil.example", 23);
	EXPECT_FALSE(ParseHostHeader(null_then_name).has_value());

	EXPECT_FALSE(ParseHostHeader(std::string(300, 'a')).has_value());
}

TEST(WebserverHost, Ipv4LiteralIsStrictDottedQuad)
{
	for (const auto* host :
	     {"127.0.0.1", "0.0.0.0", "192.168.1.5", "255.255.255.255"}) {
		EXPECT_TRUE(IsIpv4Literal(host)) << host;
	}
	// A name that only looks numeric must not pass for an address
	for (const auto* host : {"",
	                         "127.0.0",
	                         "127.0.0.1.2",
	                         "127.0.0.256",
	                         "127.0.0.01",
	                         "127.0.0.",
	                         ".127.0.0.1",
	                         "127..0.1",
	                         "0x7f.0.0.1",
	                         "2130706433",
	                         "127.0.0.1a",
	                         "127.0.0.1.evil.example",
	                         "1.2.3.example",
	                         "1.2.3.4444",
	                         "-1.2.3.4",
	                         "1.2.3.+4"}) {
		EXPECT_FALSE(IsIpv4Literal(host)) << host;
	}
}

TEST(WebserverHost, Ipv6LiteralNeedsBracketsAndColons)
{
	for (const auto* host :
	     {"[::]", "[::1]", "[fd00::5]", "[::ffff:192.168.1.5]", "[2001:db8:0:0:0:0:0:1]"}) {
		EXPECT_TRUE(IsBracketedIpv6Literal(host)) << host;
	}
	for (const auto* host : {"",
	                         "::1",
	                         "[]",
	                         "[:]",
	                         "[1]",
	                         "[::1",
	                         "::1]",
	                         "[::1%lo0]",
	                         "[evil.example]",
	                         "[e:vil.example]",
	                         "[::1]:8386",
	                         "[FD00::5]"}) {
		EXPECT_FALSE(IsBracketedIpv6Literal(host)) << host;
	}
}

TEST(WebserverHost, LoopbackV4BindAcceptsItselfAndLocalhost)
{
	const auto policy = BuildHostPolicy("127.0.0.1");
	EXPECT_FALSE(policy.accept_ip_literals);

	EXPECT_TRUE(accepts(policy, "127.0.0.1:8386"));
	EXPECT_TRUE(accepts(policy, "127.0.0.1"));
	EXPECT_TRUE(accepts(policy, "localhost:8386"));
	EXPECT_TRUE(accepts(policy, "LOCALHOST:8386"));
	// The port takes no part in the rebinding defence, and a port
	// forward changes it
	EXPECT_TRUE(accepts(policy, "localhost:9000"));

	EXPECT_FALSE(accepts(policy, "[::1]:8386"));
	EXPECT_FALSE(accepts(policy, "192.168.1.5:8386"));
	EXPECT_FALSE(accepts(policy, "127.0.0.2:8386"));
	EXPECT_FALSE(accepts(policy, "0.0.0.0:8386"));
}

TEST(WebserverHost, LoopbackV6BindAcceptsBracketedForm)
{
	const auto policy = BuildHostPolicy("::1");
	EXPECT_EQ(policy.hostnames, (std::set<std::string>{"[::1]", "localhost"}));

	EXPECT_TRUE(accepts(policy, "[::1]:8386"));
	EXPECT_TRUE(accepts(policy, "[::1]"));
	EXPECT_TRUE(accepts(policy, "localhost:8386"));
	EXPECT_FALSE(accepts(policy, "::1"));
	EXPECT_FALSE(accepts(policy, "::1:8386"));
	EXPECT_FALSE(accepts(policy, "[::2]:8386"));
	EXPECT_FALSE(accepts(policy, "127.0.0.1:8386"));
}

TEST(WebserverHost, LocalhostBindAcceptsBothLoopbackFamilies)
{
	const auto policy = BuildHostPolicy("localhost");
	EXPECT_TRUE(accepts(policy, "localhost:8386"));
	EXPECT_TRUE(accepts(policy, "127.0.0.1:8386"));
	EXPECT_TRUE(accepts(policy, "[::1]:8386"));
	EXPECT_FALSE(accepts(policy, "192.168.1.5:8386"));
}

// A non-loopback IPv6 bind used to be stored without brackets, which
// no Host header can ever match.
TEST(WebserverHost, Ipv6BindAddressIsBracketed)
{
	const auto policy = BuildHostPolicy("FD00::5");
	EXPECT_EQ(policy.hostnames, (std::set<std::string>{"[fd00::5]"}));
	EXPECT_FALSE(policy.accept_ip_literals);

	EXPECT_TRUE(accepts(policy, "[fd00::5]:8386"));
	EXPECT_TRUE(accepts(policy, "[FD00::5]:8386"));
	EXPECT_FALSE(accepts(policy, "fd00::5"));
	EXPECT_FALSE(accepts(policy, "[fd00::6]:8386"));
	EXPECT_FALSE(accepts(policy, "localhost:8386"));

	EXPECT_EQ(BuildHostPolicy("[fd00::5]").hostnames,
	          (std::set<std::string>{"[fd00::5]"}));
}

TEST(WebserverHost, SpecificBindAcceptsOnlyThatAddress)
{
	const auto policy = BuildHostPolicy("192.168.1.5");
	EXPECT_TRUE(accepts(policy, "192.168.1.5:8386"));
	EXPECT_FALSE(accepts(policy, "192.168.1.6:8386"));
	EXPECT_FALSE(accepts(policy, "localhost:8386"));
	EXPECT_FALSE(accepts(policy, "127.0.0.1:8386"));
}

TEST(WebserverHost, BindToANameIsMatchedCaseInsensitively)
{
	const auto policy = BuildHostPolicy("MyBox.lan");
	EXPECT_TRUE(accepts(policy, "mybox.lan:8386"));
	EXPECT_TRUE(accepts(policy, "MYBOX.LAN:8386"));
	EXPECT_FALSE(accepts(policy, "mybox.lan.:8386"));
	EXPECT_FALSE(accepts(policy, "mybox.lan.evil.example:8386"));
}

// The addresses a wildcard bind is reachable by cannot be listed, so
// any IP literal passes.
TEST(WebserverHost, WildcardBindAcceptsIpLiterals)
{
	for (const auto* bind_address : {"0.0.0.0", "::"}) {
		const auto policy = BuildHostPolicy(bind_address);
		EXPECT_TRUE(policy.accept_ip_literals) << bind_address;

		for (const auto* host : {"192.168.1.5:8386",
		                         "10.0.0.7",
		                         "127.0.0.1:8386",
		                         "[::1]:8386",
		                         "[fd00::5]:8386",
		                         "[FE80::1]:8386",
		                         "localhost:8386",
		                         "Localhost"}) {
			EXPECT_TRUE(accepts(policy, host))
			        << bind_address << " " << host;
		}
	}
}

// DNS rebinding: evil.example is re-pointed at this machine and the
// browser sends that name. No DNS name other than localhost may pass,
// however much it resembles an address.
TEST(WebserverHost, WildcardBindStillRejectsDnsNames)
{
	for (const auto* bind_address : {"0.0.0.0", "::"}) {
		const auto policy = BuildHostPolicy(bind_address);

		for (const auto* host : {"evil.example",
		                         "evil.example:8386",
		                         "192.168.1.5.evil.example:8386",
		                         "192.168.1.5.nip.io:8386",
		                         "192.168.1.example:8386",
		                         "192.168.1:8386",
		                         "192.168.1.5.:8386",
		                         "192.168.1.256:8386",
		                         "0x7f.0.0.1:8386",
		                         "2130706433:8386",
		                         "localhost.evil.example:8386",
		                         "localhost.:8386",
		                         "evil-localhost:8386",
		                         "192.168.1.5@evil.example",
		                         "evil.example@192.168.1.5:8386",
		                         "[evil.example]:8386",
		                         "[::1].evil.example",
		                         "fd00::5",
		                         ""}) {
			EXPECT_FALSE(accepts(policy, host))
			        << bind_address << " " << host;
		}
	}
}

TEST(WebserverHost, MissingOrDuplicateHostRejected)
{
	for (const auto* bind_address : {"127.0.0.1", "::1", "0.0.0.0", "::"}) {
		const auto policy = BuildHostPolicy(bind_address);
		EXPECT_FALSE(accepts(policy, std::nullopt)) << bind_address;
		// What the handler passes for a header sent twice
		EXPECT_FALSE(accepts(policy, std::string())) << bind_address;
	}
}

TEST(WebserverHost, EmptyBindAddressAcceptsNothing)
{
	const auto policy = BuildHostPolicy("");
	EXPECT_TRUE(policy.hostnames.empty());
	EXPECT_FALSE(accepts(policy, ""));
	EXPECT_FALSE(accepts(policy, "localhost"));
	EXPECT_FALSE(accepts(policy, "127.0.0.1:8386"));
}

// -- Cross-origin request check (Origin / Sec-Fetch-Site) --

constexpr int TestPort = 8386;

using Origins = std::set<std::string>;

// The request's own Host, as accepted for the default 127.0.0.1 bind
const Origins test_origins = SameOriginsFor({"127.0.0.1", TestPort}, TestPort);

OriginVerdict check_api(const std::optional<std::string>& origin,
                        const std::optional<std::string>& fetch_site = std::nullopt)
{
	return CheckRequestOrigin(origin, fetch_site, test_origins, false);
}

TEST(WebserverOrigin, SameOriginCarriesTheHostsPort)
{
	EXPECT_EQ(test_origins, Origins{"http://127.0.0.1:8386"});
	EXPECT_EQ(SameOriginsFor({"localhost", TestPort}, TestPort),
	          Origins{"http://localhost:8386"});
	EXPECT_EQ(SameOriginsFor({"[::1]", TestPort}, TestPort),
	          Origins{"http://[::1]:8386"});
	// Behind a port forward the browser's port is the one that counts
	EXPECT_EQ(SameOriginsFor({"localhost", 9000}, TestPort),
	          Origins{"http://localhost:9000"});
}

// Browsers leave the port out of both Host and Origin on port 80.
TEST(WebserverOrigin, SameOriginOmitsDefaultPort)
{
	EXPECT_EQ(SameOriginsFor({"localhost", 80}, TestPort),
	          Origins{"http://localhost"});
	EXPECT_EQ(SameOriginsFor({"localhost", 80}, 80), Origins{"http://localhost"});
	EXPECT_EQ(SameOriginsFor({"[::1]", std::nullopt}, 80),
	          Origins{"http://[::1]"});
}

// A Host without a port does not say which port the client used.
TEST(WebserverOrigin, PortlessHostAlsoMatchesTheListenPort)
{
	const auto origins = SameOriginsFor({"127.0.0.1", std::nullopt}, TestPort);
	EXPECT_EQ(origins, (Origins{"http://127.0.0.1", "http://127.0.0.1:8386"}));

	EXPECT_EQ(CheckRequestOrigin("http://127.0.0.1:8386", std::nullopt, origins, false),
	          OriginVerdict::Allowed);
	for (const auto* origin : {"http://127.0.0.1:1",
	                           "http://127.0.0.1:80",
	                           "http://localhost:8386",
	                           "http://127.0.0.1:8386@evil.example",
	                           "http://evil.example"}) {
		EXPECT_EQ(CheckRequestOrigin(origin, std::nullopt, origins, false),
		          OriginVerdict::ForbiddenOrigin)
		        << origin;
	}
}

TEST(WebserverOrigin, SameOriginAllowedForEachHostForm)
{
	for (const auto* host : {"127.0.0.1:8386",
	                         "localhost:8386",
	                         "[::1]:8386",
	                         "192.168.1.5:8386",
	                         "localhost:9000",
	                         "localhost"}) {
		const auto authority = ParseHostHeader(host);
		ASSERT_TRUE(authority.has_value()) << host;
		const auto origin = std::string("http://") + host;
		EXPECT_EQ(CheckRequestOrigin(origin,
		                             "same-origin",
		                             SameOriginsFor(*authority, TestPort),
		                             false),
		          OriginVerdict::Allowed)
		        << host;
	}
}

// Another accepted name is still another origin: a page on
// localhost:8386 calling 127.0.0.1:8386 is cross-origin.
TEST(WebserverOrigin, OriginMustMatchTheRequestsOwnHost)
{
	const auto own = SameOriginsFor({"localhost", TestPort}, TestPort);
	for (const auto* origin : {"http://127.0.0.1:8386",
	                           "http://[::1]:8386",
	                           "http://localhost:9000",
	                           "http://localhost"}) {
		EXPECT_EQ(CheckRequestOrigin(origin, std::nullopt, own, false),
		          OriginVerdict::ForbiddenOrigin)
		        << origin;
	}
}

// A Host in capitals is accepted, but the origin it yields is the
// lowercase one a browser sends.
TEST(WebserverOrigin, MixedCaseHostYieldsLowercaseOrigin)
{
	const auto authority = AcceptedHost("LocalHost:8386",
	                                    BuildHostPolicy("127.0.0.1"));
	ASSERT_TRUE(authority.has_value());
	const auto own = SameOriginsFor(*authority, TestPort);
	EXPECT_EQ(CheckRequestOrigin("http://localhost:8386", std::nullopt, own, false),
	          OriginVerdict::Allowed);
	EXPECT_EQ(CheckRequestOrigin("http://LocalHost:8386", std::nullopt, own, false),
	          OriginVerdict::ForbiddenOrigin);
}

TEST(WebserverOrigin, NoHeadersAllowed)
{
	EXPECT_EQ(check_api(std::nullopt), OriginVerdict::Allowed);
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

// On port 80 the explicit ":80" form is not what a browser sends.
TEST(WebserverOrigin, DefaultPortComparedExactly)
{
	const auto own = SameOriginsFor({"127.0.0.1", 80}, 80);
	EXPECT_EQ(CheckRequestOrigin("http://127.0.0.1", std::nullopt, own, false),
	          OriginVerdict::Allowed);
	EXPECT_EQ(CheckRequestOrigin("http://127.0.0.1:80", std::nullopt, own, false),
	          OriginVerdict::ForbiddenOrigin);
	EXPECT_EQ(CheckRequestOrigin("http://127.0.0.1:8386", std::nullopt, own, false),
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

// No origin of our own must not turn into "allow everything".
TEST(WebserverOrigin, EmptySameOriginsRejectEveryOrigin)
{
	const Origins none;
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

TEST(WebserverLogSanitize, PlainTextPassesThrough)
{
	EXPECT_EQ(SanitizeForLog("localhost:8386"), "localhost:8386");
	EXPECT_EQ(SanitizeForLog(""), "");
	EXPECT_EQ(SanitizeForLog(" ~"), " ~");
}

// A Host header with a newline would otherwise put a second, forged
// line in the log.
TEST(WebserverLogSanitize, LineBreaksCannotForgeALogLine)
{
	const auto clean = SanitizeForLog("evil\r\nWEBSERVER: Token written to /tmp/x");
	EXPECT_EQ(clean.find('\r'), std::string::npos);
	EXPECT_EQ(clean.find('\n'), std::string::npos);
	EXPECT_EQ(clean, "evil??WEBSERVER: Token written to /tmp/x");
}

// ESC starts the sequences that recolor, retitle or clear a terminal
TEST(WebserverLogSanitize, TerminalEscapeSequencesAreDefused)
{
	EXPECT_EQ(SanitizeForLog("\x1b[2J\x1b]0;owned\x07"), "?[2J?]0;owned?");
	EXPECT_EQ(SanitizeForLog("a\tb\x7f"
	                         "c\b"),
	          "a?b?c?");
}

TEST(WebserverLogSanitize, NulAndHighBytesAreReplaced)
{
	EXPECT_EQ(SanitizeForLog(std::string("a\0b", 3)), "a?b");
	// UTF-8 for U+202E, the right-to-left override
	EXPECT_EQ(SanitizeForLog("\xe2\x80\xae"
	                         "txt"),
	          "???txt");
	EXPECT_EQ(SanitizeForLog("\xff\x80"), "??");
}

TEST(WebserverLogSanitize, LongTextIsCutOff)
{
	const std::string huge(8192, 'A');
	const auto clean = SanitizeForLog(huge);
	EXPECT_EQ(clean, std::string(MaxLoggedRequestTextLen, 'A') + "...");

	const std::string exact(MaxLoggedRequestTextLen, 'B');
	EXPECT_EQ(SanitizeForLog(exact), exact);

	EXPECT_EQ(SanitizeForLog("abcdef", 3), "abc...");
	EXPECT_EQ(SanitizeForLog("abc", 0), "...");
}

TEST(WebserverLogSanitize, FormatSpecifiersStayLiteral)
{
	EXPECT_EQ(SanitizeForLog("%s%n%x"), "%s%n%x");
}

using namespace std::chrono_literals;

TEST(WebserverLogThrottle, LetsTheBudgetThroughThenGoesQuiet)
{
	LogThrottle throttle(3, 1s);
	const auto start = LogThrottle::Clock::time_point() + 1h;

	for (int i = 0; i < 3; ++i) {
		const auto dropped = throttle.Admit(start + i * 1ms);
		ASSERT_TRUE(dropped.has_value());
		EXPECT_EQ(*dropped, 0);
	}
	EXPECT_FALSE(throttle.Admit(start + 10ms).has_value());
	EXPECT_FALSE(throttle.Admit(start + 999ms).has_value());
}

TEST(WebserverLogThrottle, NextWindowReportsWhatWasDropped)
{
	LogThrottle throttle(2, 1s);
	const auto start = LogThrottle::Clock::time_point() + 1h;

	EXPECT_TRUE(throttle.Admit(start).has_value());
	EXPECT_TRUE(throttle.Admit(start).has_value());
	for (int i = 0; i < 1000; ++i) {
		EXPECT_FALSE(throttle.Admit(start + 500ms).has_value());
	}

	const auto dropped = throttle.Admit(start + 1s);
	ASSERT_TRUE(dropped.has_value());
	EXPECT_EQ(*dropped, 1000);

	// Reported once, not again
	const auto next = throttle.Admit(start + 1s);
	ASSERT_TRUE(next.has_value());
	EXPECT_EQ(*next, 0);
}

// A flood that never pauses still gets no more than the budget in any
// window.
TEST(WebserverLogThrottle, SustainedFloodStaysWithinTheBudget)
{
	LogThrottle throttle(5, 1s);
	const auto start = LogThrottle::Clock::time_point() + 1h;

	int num_admitted = 0;
	for (int ms = 0; ms < 10000; ++ms) {
		if (throttle.Admit(start + ms * 1ms)) {
			++num_admitted;
		}
	}
	EXPECT_EQ(num_admitted, 50);
}

TEST(WebserverLogThrottle, ZeroBudgetAdmitsNothing)
{
	LogThrottle throttle(0, 1s);
	EXPECT_FALSE(throttle.Admit().has_value());
	EXPECT_FALSE(throttle.Admit().has_value());
}

} // namespace
