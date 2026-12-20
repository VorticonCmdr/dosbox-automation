// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#ifndef DOSBOX_WEBSERVER_AUTH_H
#define DOSBOX_WEBSERVER_AUTH_H

#include <cstdint>
#include <optional>
#include <set>
#include <string>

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

enum class OriginVerdict { Allowed, ForbiddenOrigin, ForbiddenFetchSite };

// The exact Origin header values a page served by this instance can
// send: "http://<host>:<port>" per hostname the Host check accepts.
// Browsers drop the port from a serialized origin when it is the
// scheme default (RFC 6454, section 6.1), so port 80 gets the bare
// form instead. An IPv6 literal only ever appears bracketed in an
// origin; the unbracketed bind address form is skipped.
inline std::set<std::string> AllowedOrigins(const std::set<std::string>& hostnames,
                                            const int port)
{
	constexpr int DefaultHttpPort = 80;

	std::set<std::string> origins;
	for (const auto& hostname : hostnames) {
		if (hostname.empty()) {
			continue;
		}
		if (hostname.front() != '[' &&
		    hostname.find(':') != std::string::npos) {
			continue;
		}
		if (port == DefaultHttpPort) {
			origins.emplace("http://" + hostname);
		} else {
			origins.emplace("http://" + hostname + ":" +
			                std::to_string(port));
		}
	}
	return origins;
}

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
// Origin is compared byte for byte against the serialized origins from
// AllowedOrigins. Browsers always send the canonical lowercase form,
// so anything else ("null", https, userinfo, a trailing dot, another
// port, stray whitespace) is foreign or forged and fails.
//
// Sec-Fetch-Site must be same-origin or none (typed URL, bookmark).
// same-site is refused too: another port on localhost is same-site but
// still a different origin. The public documentation pages are exempt
// from this one check so a link from another site can still open
// them; they are static, read-only and hold no secret.
inline OriginVerdict CheckRequestOrigin(const std::optional<std::string>& origin,
                                        const std::optional<std::string>& fetch_site,
                                        const std::set<std::string>& allowed_origins,
                                        const bool is_public_doc_path)
{
	if (origin && allowed_origins.count(*origin) == 0) {
		return OriginVerdict::ForbiddenOrigin;
	}
	if (fetch_site && !is_public_doc_path && *fetch_site != "same-origin" &&
	    *fetch_site != "none") {
		return OriginVerdict::ForbiddenFetchSite;
	}
	return OriginVerdict::Allowed;
}

} // namespace Webserver

#endif // DOSBOX_WEBSERVER_AUTH_H
