// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#ifndef DOSBOX_WEBSERVER_AUTH_H
#define DOSBOX_WEBSERVER_AUTH_H

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>

namespace Webserver {

// Compares every byte regardless of where mismatches occur, so the
// duration leaks nothing about the position of the first difference.
// The early length check is fine: the token length is public.
inline bool ConstantTimeEquals(const std::string& a, const std::string& b)
{
	if (a.size() != b.size()) {
		return false;
	}
	volatile uint8_t diff = 0;
	for (size_t i = 0; i < a.size(); ++i) {
		diff |= static_cast<uint8_t>(a[i]) ^ static_cast<uint8_t>(b[i]);
	}
	return diff == 0;
}

// A Host header split into its parts. hostname is lowercase and keeps
// the brackets of an IPv6 literal.
struct HostAuthority {
	std::string hostname    = {};
	std::optional<int> port = {};

	bool operator==(const HostAuthority&) const = default;
};

namespace AuthDetail {

constexpr bool IsDigit(const char c)
{
	return c >= '0' && c <= '9';
}

constexpr bool IsLowerHexDigit(const char c)
{
	return IsDigit(c) || (c >= 'a' && c <= 'f');
}

// ASCII only on purpose: std::tolower depends on the locale, and a
// hostname has no business holding anything else.
inline std::string ToLowerAscii(const std::string_view text)
{
	std::string lower(text);
	for (auto& c : lower) {
		if (c >= 'A' && c <= 'Z') {
			c = static_cast<char>(c - 'A' + 'a');
		}
	}
	return lower;
}

// 1-65535 in plain decimal. No sign, no leading zero, no whitespace.
inline std::optional<int> ParsePort(const std::string_view text)
{
	constexpr size_t MaxPortDigits = 5;
	constexpr int MaxPort          = 65535;

	if (text.empty() || text.size() > MaxPortDigits || text.front() == '0') {
		return std::nullopt;
	}
	int port = 0;
	for (const char c : text) {
		if (!IsDigit(c)) {
			return std::nullopt;
		}
		port = port * 10 + (c - '0');
	}
	if (port > MaxPort) {
		return std::nullopt;
	}
	return port;
}

} // namespace AuthDetail

// Strict dotted quad: four decimal octets, no leading zeros. Browsers
// rewrite the other spellings ("0x7f.1", "2130706433") to this form
// before sending, and no DNS name can look like it because a top-level
// domain is never all digits.
inline bool IsIpv4Literal(const std::string_view hostname)
{
	constexpr int NumOctets      = 4;
	constexpr int MaxOctet       = 255;
	constexpr size_t MaxOctetLen = 3;

	int num_octets = 0;
	size_t pos     = 0;
	while (true) {
		const auto dot = hostname.find('.', pos);
		const auto octet = hostname.substr(pos,
		                                   dot == std::string_view::npos
		                                           ? std::string_view::npos
		                                           : dot - pos);
		if (octet.empty() || octet.size() > MaxOctetLen ||
		    (octet.size() > 1 && octet.front() == '0')) {
			return false;
		}
		int value = 0;
		for (const char c : octet) {
			if (!AuthDetail::IsDigit(c)) {
				return false;
			}
			value = value * 10 + (c - '0');
		}
		if (value > MaxOctet) {
			return false;
		}
		++num_octets;
		if (dot == std::string_view::npos) {
			break;
		}
		pos = dot + 1;
	}
	return num_octets == NumOctets;
}

// "[" + hex groups and colons + "]", lowercase, optionally ending in an
// embedded IPv4 address. This checks the shape, not that the address
// is valid: what matters to the Host check is that a bracketed literal
// can never be a DNS name. Zone ids ("%eth0") are refused, a browser
// does not send them.
inline bool IsBracketedIpv6Literal(const std::string_view hostname)
{
	// "[::]" up to a full address with an embedded IPv4 tail
	constexpr size_t MinLen = 4;
	constexpr size_t MaxLen = 47;

	if (hostname.size() < MinLen || hostname.size() > MaxLen ||
	    hostname.front() != '[' || hostname.back() != ']') {
		return false;
	}
	const auto address = hostname.substr(1, hostname.size() - 2);
	int num_colons     = 0;
	for (const char c : address) {
		if (c == ':') {
			++num_colons;
		} else if (c != '.' && !AuthDetail::IsLowerHexDigit(c)) {
			return false;
		}
	}
	return num_colons >= 2;
}

// Splits a Host header value (RFC 9110, section 7.2: host [":" port])
// into hostname and port. Anything that is not exactly that shape is
// refused: userinfo, whitespace, a path, an unbracketed IPv6 address,
// an empty or non-numeric port, a leading or trailing dot. The trailing
// dot of a fully qualified name is valid DNS, but accepting it would
// give every allowed name a second spelling for no benefit.
inline std::optional<HostAuthority> ParseHostHeader(const std::string_view value)
{
	// RFC 1035, section 2.3.4 limits a name to 255 octets; the rest is
	// room for ":65535".
	constexpr size_t MaxHostHeaderLen = 261;

	if (value.empty() || value.size() > MaxHostHeaderLen) {
		return std::nullopt;
	}

	std::string_view name = {};
	std::string_view rest = {};

	if (value.front() == '[') {
		const auto bracket = value.find(']');
		if (bracket == std::string_view::npos) {
			return std::nullopt;
		}
		name = value.substr(0, bracket + 1);
		rest = value.substr(bracket + 1);
	} else {
		const auto colon = value.find(':');
		name             = value.substr(0, colon);
		if (colon != std::string_view::npos) {
			rest = value.substr(colon);
		}
	}

	if (name.empty()) {
		return std::nullopt;
	}

	HostAuthority authority;
	authority.hostname = AuthDetail::ToLowerAscii(name);

	if (authority.hostname.front() == '[') {
		if (!IsBracketedIpv6Literal(authority.hostname)) {
			return std::nullopt;
		}
	} else {
		if (authority.hostname.front() == '.' ||
		    authority.hostname.back() == '.') {
			return std::nullopt;
		}
		for (const char c : authority.hostname) {
			const bool is_name_char = AuthDetail::IsDigit(c) ||
			                          (c >= 'a' && c <= 'z') ||
			                          c == '-' || c == '.' || c == '_';
			if (!is_name_char) {
				return std::nullopt;
			}
		}
	}

	if (!rest.empty()) {
		if (rest.front() != ':') {
			return std::nullopt;
		}
		authority.port = AuthDetail::ParsePort(rest.substr(1));
		if (!authority.port) {
			return std::nullopt;
		}
	}
	return authority;
}

// Which Host headers a request may carry. The check exists to stop DNS
// rebinding: a hostile page whose name is re-pointed at this machine
// still sends its own name in Host.
struct HostPolicy {
	// Lowercase, IPv6 literals bracketed
	std::set<std::string> hostnames = {};

	// Set for a wildcard bind, where the addresses a client can reach
	// us by cannot be listed. An IP literal is safe to accept there:
	// rebinding needs a DNS name to re-point, and a Host that is a
	// literal address has none.
	bool accept_ip_literals = false;
};

inline HostPolicy BuildHostPolicy(const std::string& bind_address)
{
	HostPolicy policy;

	const auto addr = AuthDetail::ToLowerAscii(bind_address);
	if (addr.empty()) {
		return policy;
	}

	// A Host header only ever carries an IPv6 address in brackets
	const bool is_bare_ipv6 = addr.front() != '[' &&
	                          addr.find(':') != std::string::npos;
	policy.hostnames.emplace(is_bare_ipv6 ? "[" + addr + "]" : addr);

	const bool is_wildcard = addr == "0.0.0.0" || addr == "::";
	if (is_wildcard) {
		policy.accept_ip_literals = true;
	}
	if (addr == "127.0.0.1" || addr == "::1" || is_wildcard) {
		policy.hostnames.emplace("localhost");
	}
	if (addr == "::1") {
		policy.hostnames.emplace("[::1]");
	}
	// Binding to "localhost" itself resolves to either loopback family
	// depending on the platform/getaddrinfo order; accept a Host header
	// naming either one.
	if (addr == "localhost") {
		policy.hostnames.emplace("127.0.0.1");
		policy.hostnames.emplace("[::1]");
	}
	return policy;
}

// The parsed Host of a request that passes the policy, nullopt for one
// that must be refused. A missing header is nullopt; so is one sent
// more than once, which the caller reports as an empty value. The port
// is not compared: it says nothing about rebinding, and behind a port
// forward it legitimately differs from the one we listen on.
inline std::optional<HostAuthority> AcceptedHost(const std::optional<std::string>& host_header,
                                                 const HostPolicy& policy)
{
	if (!host_header) {
		return std::nullopt;
	}
	auto authority = ParseHostHeader(*host_header);
	if (!authority) {
		return std::nullopt;
	}
	if (policy.hostnames.count(authority->hostname) > 0) {
		return authority;
	}
	if (policy.accept_ip_literals &&
	    (IsIpv4Literal(authority->hostname) ||
	     IsBracketedIpv6Literal(authority->hostname))) {
		return authority;
	}
	return std::nullopt;
}

// The Origin header values a page served from this request's own Host
// can send: "http://<host>:<port>". Browsers drop the port from a
// serialized origin when it is the scheme default (RFC 6454, section
// 6.1), and from the Host header too, so port 80 gives the bare form.
//
// A Host without a port is what a browser sends for port 80, but also
// what a script that sets the header by hand tends to send. It does
// not say which port the client connected to, so the port we listen
// on counts as well: that origin is this server either way.
inline std::set<std::string> SameOriginsFor(const HostAuthority& host,
                                            const int listen_port)
{
	constexpr int DefaultHttpPort = 80;

	const auto origin_on = [&](const int port) {
		auto origin = "http://" + host.hostname;
		if (port != DefaultHttpPort) {
			origin += ":" + std::to_string(port);
		}
		return origin;
	};

	if (host.port) {
		return {origin_on(*host.port)};
	}
	return {origin_on(DefaultHttpPort), origin_on(listen_port)};
}

enum class OriginVerdict { Allowed, ForbiddenOrigin, ForbiddenFetchSite };

// Decides whether a request may have been sent by a foreign web page.
// A browser lets any site fire a "simple" cross-origin request (GET,
// or POST with a text/plain body) at a loopback port without a
// preflight, and the Host header on it is genuine, so the Host
// allowlist and the OPTIONS refusal don't stop it. What gives such a
// request away is the Origin header, which browsers attach to every
// cross-origin non-GET request, and Sec-Fetch-Site, which they attach
// to all requests.
//
// A header that is absent is nullopt. Clients that are not browsers
// (curl, the MCP bridge) send neither and pass.
//
// Origin is compared byte for byte against SameOriginsFor the
// request's accepted Host: same-origin means the page was loaded from
// the very authority this request is addressed to. A fixed list would
// refuse our own pages behind a port forward or on a wildcard bind,
// and would let a page on one accepted name call another. Browsers
// always send the canonical lowercase form, so anything else ("null",
// https, userinfo, a trailing dot, another port, stray whitespace) is
// foreign or forged and fails.
//
// Sec-Fetch-Site must be same-origin or none (typed URL, bookmark).
// same-site is refused too: another port on localhost is same-site but
// still a different origin. The public documentation pages are exempt
// from this one check so a link from another site can still open
// them; they are static, read-only and hold no secret.
inline OriginVerdict CheckRequestOrigin(const std::optional<std::string>& origin,
                                        const std::optional<std::string>& fetch_site,
                                        const std::set<std::string>& same_origins,
                                        const bool is_public_doc_path)
{
	if (origin && same_origins.count(*origin) == 0) {
		return OriginVerdict::ForbiddenOrigin;
	}
	if (fetch_site && !is_public_doc_path && *fetch_site != "same-origin" &&
	    *fetch_site != "none") {
		return OriginVerdict::ForbiddenFetchSite;
	}
	return OriginVerdict::Allowed;
}

// Request data headed for the log. A Host header or path can be several
// kilobytes of anything, including newlines that would forge extra log
// lines and escape sequences that a terminal would act on. Keeps
// printable ASCII, turns every other byte into '?', and cuts the text
// off after max_len characters.
constexpr size_t MaxLoggedRequestTextLen = 64;

inline std::string SanitizeForLog(const std::string_view text,
                                  const size_t max_len = MaxLoggedRequestTextLen)
{
	constexpr std::string_view Ellipsis = "...";

	const auto kept = text.substr(0, max_len);
	std::string clean(kept);
	for (auto& c : clean) {
		if (c < ' ' || c > '~') {
			c = '?';
		}
	}
	if (kept.size() < text.size()) {
		clean += Ellipsis;
	}
	return clean;
}

// Caps how often one kind of message reaches the log. Anyone who can
// reach the port can make the server reject requests as fast as it
// accepts connections, and each rejection used to log a line.
class LogThrottle {
public:
	using Clock = std::chrono::steady_clock;

	LogThrottle(const int max_per_window, const Clock::duration window)
	        : max_per_window(max_per_window),
	          window(window)
	{}

	// nullopt when the caller should stay quiet. Otherwise the number
	// of messages dropped since the last one that was let through, for
	// the caller to mention.
	std::optional<int64_t> Admit(const Clock::time_point now = Clock::now())
	{
		const std::lock_guard lock(mutex);

		if (!has_window || now - window_start >= window) {
			has_window    = true;
			window_start  = now;
			num_in_window = 0;
		}
		if (num_in_window >= max_per_window) {
			++num_suppressed;
			return std::nullopt;
		}
		++num_in_window;
		const auto dropped = num_suppressed;
		num_suppressed     = 0;
		return dropped;
	}

private:
	const int max_per_window     = 0;
	const Clock::duration window = {};

	std::mutex mutex               = {};
	bool has_window                = false;
	Clock::time_point window_start = {};
	int num_in_window              = 0;
	int64_t num_suppressed         = 0;
};

} // namespace Webserver

#endif // DOSBOX_WEBSERVER_AUTH_H
