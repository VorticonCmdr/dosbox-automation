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
- The token file (`api_token` in the config directory, see
  `webserver_token_file`) is readable by its owner only from the moment it
  exists: mode 0600 on POSIX, the directory's ACL on Windows. It is written
  under a unique temporary name that must not exist yet, never through a
  symlink, and renamed into place. On exit the file is only removed if it
  still holds this instance's token. A temporary file left behind by an
  instance that died between the write and the rename holds a whole token,
  so the next start removes such leftovers: regular files of that name
  pattern, owned by the same user, last written at least a minute ago.
- A token can be limited with `webserver_token_scopes` (`read`, `write`,
  `input`, `script`, `media`, `debug`, `control`; unset means no
  restriction). A route needs one scope, and a request without it gets 403
  `insufficient_scope`. Three routes need a second scope that depends on
  the request, because the answer gives away the same data another route
  guards. `POST /api/v1/wait` (read) also needs the scope of what it waits
  on: `media` for `text` and `screen_change`, `input` for `replay_done`,
  `debug` for `stopped`, `script` for `script_done`. So a read-only token
  cannot use a wait to probe the screen for text. `frames`, `memory` and
  `program` waits need nothing beyond `read`. `POST /api/v1/batch` (write)
  also needs `read` when it contains an op that returns data (`mem_read`,
  `mem_cas`, `cpu_read`, `port_read`), or a `mem_write` whose segment is a
  register name: its result carries the resolved address and with it the
  register's base. `PUT /api/v1/memory/...` (write) also needs `read` when
  it sends `If-Match` (a compare tells what is in memory, and the 412
  carries the bytes) or addresses through a segment register name. A
  running Lua script is held to the same grant.
- The documentation pages (landing page, API explorer, `openapi.json`, the
  Swagger UI assets) are served without a token, but only when the file
  comes from the bundled resource directory. That directory is looked up
  among the installed resources, never in the working directory, so a game
  folder the emulator is started from cannot supply pages for this origin.
  If a bundled file is missing, the same path falls through to the config
  directory and needs the token like everything else there. A resource
  directory that is, or contains, the config directory is not served at
  all, since it would expose the token file.
- Log lines about rejected requests carry request data (method, path,
  `Host`) only as printable ASCII, cut to a fixed length, so a request
  cannot forge log lines or send terminal escape sequences. They are
  limited to five per second in total, with a count of what was dropped.
- The webserver binds to localhost only by default; any `webserver_bind_address`
  other than `127.0.0.1`, `::1`, or `localhost` needs `webserver_allow_remote=true`
  (stricter than upstream, which only special-cases `0.0.0.0`/`::`).
  Request bodies are capped.
- A connection can't hold a worker for as long as it likes. On top of the
  5 s timeout on each single read and write, a request has 30 s of socket
  wait in total to arrive and a response 60 s to be taken; after that the
  connection is closed. At shutdown no further request is read, responses
  already on their way out get 500 ms, and whatever is still connected
  then is cut, so a stalled client can't keep the emulator from exiting.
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
  Over the API (`drive/mount`, `drive/swap`, `mount/directories`) a path
  outside the allowed roots gets one answer, `outside_whitelist`, before
  anything else about it is checked, so the API does not tell whether a
  path outside the roots exists or what it is. A path counts as inside
  only if it is under a root as written and again with its symlinks
  resolved.
  A one-way mount lock can freeze the mount configuration until
  restart. Whitelists are read from the primary config only, so a bundled
  game config cannot widen them.
- Lua scripts run sandboxed: no filesystem or process access, bytecode
  rejected. The standard library is an allowlist: a function that isn't
  on it doesn't exist for the script, whatever a later Lua version adds
  (no `load`, `require`, `getmetatable`, `setmetatable`, raw accessors,
  `collectgarbage` or `string.dump`; `os`, `io`, `debug` and `package`
  aren't opened). Runaway scripts are stopped by an instruction limit, a
  wall-clock limit and a memory cap. Library functions are charged
  against the instruction limit by the work they do, and the ones whose
  cost can't be bounded that way are refused above a size: pattern
  matching is measured against the actual subject and capped at 2^24
  steps per call, and `string.rep`, `string.format`, `table.sort`,
  `table.move`, single strings (2 MiB) and the string arguments of one
  call (8 MiB) have caps of their own. A limit error can't be caught
  with `pcall`. A script that takes more than 250 ms to compile is
  refused, and loads and starts that kept the emulation thread busy are
  followed by a pause several times as long (up to 2 s), so neither can
  be repeated in a loop to stall the emulator. The string hash is seeded
  randomly per load unless the load passes a seed, so a script can't
  prepare colliding keys. Keys a script holds down and overlays it shows
  without a duration are taken back when it ends. Debug logs are pruned
  to 16 files and 64 MB.

If a security fix changes any of this, this file and the manual page above
are updated together with the fix.
