# Security policy

This repo is [VorticonCmdr](https://github.com/VorticonCmdr)'s fork of
[dosbox-automation/dosbox-automation](https://github.com/dosbox-automation/dosbox-automation)
(upstream). This policy covers this fork's own code (including the debugger
REST/Lua area and both web UIs, which upstream doesn't have). For upstream
dosbox-automation itself, report to upstream's own repo, not here.

## Supported versions

The [`main` branch](https://github.com/VorticonCmdr/dosbox-automation/tree/main)
of this fork is supported with security updates. There is no tagged release
yet.

## Reporting a vulnerability

Raise a
[bug report](https://github.com/VorticonCmdr/dosbox-automation/issues/new?template=bug_report.yml&title=Security%20issue:%20)
on this repo. We believe in open technical discourse about security; findings,
analysis, and patches are welcome in public.

## Security model in short

Most of the mechanism below is inherited from upstream unchanged; upstream's
own [security documentation](https://www.dosbox-automation.org/0.84-da3/automation/security/)
describes it in more detail (that page does not cover this fork's own
additions: the auth opt-out and cross-origin check below, and a stricter
`webserver_allow_remote` check than upstream's - it now rejects any
non-loopback bind address, not just the two wildcard forms).

The REST API gives full control over the emulated machine, which makes the
webserver an attack surface by design. The short version:

- Every API request needs a bearer token by default (64-char random hex,
  fresh per start, never fully logged, constant-time comparison). No default
  credential. Authentication can be turned off entirely
  (`webserver_require_auth = false`) for local development - this is this
  fork's own addition, not something upstream has. The server refuses to
  start with it off unless bound to a loopback address
  (`127.0.0.1`/`::1`/`localhost`) with `webserver_allow_remote = false`, and
  the token file is not served over HTTP while auth is off.
- The webserver binds to localhost only by default; any `webserver_bind_address`
  other than `127.0.0.1`, `::1`, or `localhost` needs `webserver_allow_remote=true`
  (stricter than upstream, which only special-cases `0.0.0.0`/`::`).
  Request bodies are capped.
- The `Host` header is checked against DNS rebinding. It must be sent
  exactly once, be a plain `host[:port]`, and name the bind address or, on a
  loopback bind, `localhost` (a `localhost` bind also takes `127.0.0.1` and
  `[::1]`). The comparison ignores case and the port. On a wildcard bind
  (`0.0.0.0`, `::`) the reachable addresses can't be listed, so any IP
  literal is accepted there, but no DNS name other than `localhost`:
  rebinding needs a name to re-point. Anything else gets 403
  (`forbidden_host`).
- Requests from other websites are refused (this fork's own addition).
  A browser sends a GET or a plain-text POST to a loopback port without a
  preflight, so the missing CORS headers and the refused OPTIONS preflight
  only keep a foreign page from reading responses and from sending JSON
  content types or custom headers. The server therefore answers 403,
  whether or not auth is on, to any request whose `Origin` header is not
  exactly `http://` plus the `Host` that same request was accepted with
  (`forbidden_origin`). There is no fixed list of origins: a page on one
  accepted name can't call another, `null`, `https` and other ports fail,
  and a `Host` without a port matches the listening port or no port. On
  API routes a `Sec-Fetch-Site` header must be `same-origin` or `none`
  (`forbidden_fetch_site`); `same-site` is refused too, since another port
  on localhost is a different origin. Clients that send neither header
  (curl, scripts, the MCP bridge) are unaffected. The static documentation
  pages are exempt from the `Sec-Fetch-Site` check, so they can still be
  opened from a link on another site, but they refuse to be framed. This
  depends on the browser sending those headers, which all current ones do.
- The bundled web UIs insert API data (host paths, file names, disassembly)
  as text, never as HTML.
- Every MOUNT, BOOT, and drive-swap path is validated before a drive is
  constructed: paths must resolve, symlink components are rejected, system
  directories are blocked, and disk images must pass structural validation.
  With the webserver enabled, directory and image mounts are whitelist-restricted,
  including guest `MOUNT` and `BOOT` commands. Image mounts and swaps accept
  the config anchor as well as explicitly allowed image roots. Image backends
  receive the canonical path that passed validation.
  A one-way mount lock can freeze the mount configuration until
  restart. Whitelists are read from the primary config only, so a bundled
  game config cannot widen them.
- Lua scripts run sandboxed: no filesystem or process access, bytecode
  rejected, dangerous globals removed, instruction and pattern-complexity
  limits against runaway scripts.

If a security fix changes any of this, this file and the manual page above
are updated together with the fix.
