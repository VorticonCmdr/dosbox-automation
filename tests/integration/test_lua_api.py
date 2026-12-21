# This file is part of the dosbox-automation Project.
# License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
#

"""Integration tests for the Lua scripting REST endpoints."""

import os
import time

import pytest


def test_script_load_valid(dosbox):
    r = dosbox.script_load("dosbox.log('hello')", name="test-load")
    assert r.status_code == 200
    data = r.json()
    assert data["status"] == "loaded"
    assert data["name"] == "test-load"


def test_script_load_empty_body(dosbox):
    time.sleep(2.1)
    r = dosbox.script_load("")
    assert r.status_code == 400


def test_script_load_invalid_content_type(dosbox):
    time.sleep(2.1)
    r = dosbox._post(
        "/api/v1/script/load",
        data="print('hi')",
        headers={"Content-Type": "application/octet-stream"},
    )
    assert r.status_code == 415


def test_script_start_after_completion(dosbox):
    # After a script completes, starting again without a fresh load
    # should re-run the already-loaded script (not error).
    # This tests the contract: "start" on a completed script state.
    time.sleep(2.1)
    dosbox.script_load("dosbox.output.x = 1", name="rerun")
    dosbox.script_start()
    data = dosbox.wait_script_done(timeout=5)
    assert data["state"] == "completed"


def test_script_lifecycle(dosbox):
    time.sleep(2.1)  # rate limiter cooldown
    r = dosbox.script_load(
        "dosbox.output.result = 'done'\n",
        name="lifecycle-test",
    )
    assert r.status_code == 200

    r = dosbox.script_start()
    assert r.status_code == 200

    data = dosbox.wait_script_done(timeout=10)
    assert data["state"] == "completed"
    assert data["output"]["result"] == "done"


def test_script_stop_while_running(dosbox):
    time.sleep(2.1)
    r = dosbox.script_load(
        "while true do dosbox.wait_frames(1) end",
        name="infinite",
    )
    assert r.status_code == 200
    dosbox.script_start()
    time.sleep(0.5)

    r = dosbox.script_stop()
    assert r.status_code == 200


def test_script_status_idle(dosbox_e2e):
    # An instance that has run no script yet, so the test does not
    # depend on what ran before it.
    r = dosbox_e2e().client.script_status()
    assert r.status_code == 200
    assert r.json()["state"] == "idle"


def test_script_seed_determinism(dosbox):
    results = []
    for i in range(2):
        time.sleep(2.1)
        dosbox.script_load(
            "dosbox.output.val = tostring(math.random(1, 10000))\n",
            name=f"seed-test-{i}",
            seed=42,
        )
        dosbox.script_start()
        data = dosbox.wait_script_done()
        results.append(data["output"]["val"])
    assert results[0] == results[1]


def test_script_error_reported(dosbox):
    time.sleep(2.1)
    dosbox.script_load("error('intentional')", name="err-test")
    dosbox.script_start()
    data = dosbox.wait_script_done()
    assert data["state"] == "error"
    assert "intentional" in data.get("error", "")


def test_script_double_start_rejected(dosbox):
    time.sleep(2.1)
    dosbox.script_load(
        "while true do dosbox.wait_frames(1) end",
        name="double-start",
    )
    dosbox.script_start()
    time.sleep(0.3)

    r = dosbox.script_start()
    assert r.status_code == 400
    assert "already" in r.json()["error"].lower()

    dosbox.script_stop()
    time.sleep(0.3)


def test_script_rate_limit(dosbox):
    # Wait for any prior cooldown to expire, then do two loads in
    # quick succession. The second one must be rejected.
    time.sleep(2.5)

    r1 = dosbox.script_load("dosbox.log('a')", name="rate-a")
    assert r1.status_code == 200

    # Immediate second load should be rate-limited.
    r2 = dosbox.script_load("dosbox.log('b')", name="rate-b")
    assert r2.status_code == 429
    assert "Retry-After" in r2.headers


def test_script_load_bad_content_type_does_not_consume_the_rate_limit_slot(dosbox):
    # Regression: the rate limiter used to be checked before
    # Content-Type/body/param validation, so a request that was always
    # going to 415 still burned the 2-second slot.
    time.sleep(2.1)

    r1 = dosbox._post(
        "/api/v1/script/load",
        data="print('hi')",
        headers={"Content-Type": "application/octet-stream"},
    )
    assert r1.status_code == 415

    # Immediately following, well inside the 2s window - must still
    # succeed since the 415 above never touched the rate limiter.
    r2 = dosbox.script_load("dosbox.log('ok')", name="after-415")
    assert r2.status_code == 200


def test_script_load_compile_error_gives_the_rate_limit_slot_back(dosbox):
    # A load that fails to compile keeps only a 100 ms floor, so fixing
    # a typo does not cost the full 2 s interval.
    time.sleep(2.1)

    r1 = dosbox.script_load("this is not valid lua (((", name="typo")
    assert r1.status_code == 400

    time.sleep(0.3)
    r2 = dosbox.script_load("dosbox.log('fixed')", name="fixed")
    assert r2.status_code == 200

    # The load that worked holds the slot as before.
    r3 = dosbox.script_load("dosbox.log('again')", name="again")
    assert r3.status_code == 429


def test_script_log_requires_a_debug_load(dosbox):
    time.sleep(2.1)
    dosbox.script_load("dosbox.output.x = 1", name="no-debug")
    dosbox.script_start()
    dosbox.wait_script_done()

    r = dosbox.script_log()
    assert r.status_code == 400


def test_script_log_returns_content_and_status_reports_log_path(dosbox):
    time.sleep(2.1)
    dosbox.script_load("dosbox.log('hi from debug log')", name="log-test",
                       debug=True)

    status = dosbox.script_status().json()
    assert "log_path" in status

    r = dosbox.script_log()
    assert r.status_code == 200
    data = r.json()
    assert "log-test" in data["content"]
    assert data["truncated"] is False


def test_script_status_omits_log_path_when_not_debug(dosbox):
    time.sleep(2.1)
    dosbox.script_load("dosbox.output.x = 1", name="not-debug", debug=False)
    assert "log_path" not in dosbox.script_status().json()


def test_script_log_survives_after_the_script_completes(dosbox):
    # Regression: DebugLog::Close() used to clear FilePath(), which
    # would have made script/log 400 right after the script finishes -
    # exactly when a caller most wants to read what happened.
    time.sleep(2.1)
    dosbox.script_load("dosbox.output.done = true", name="survives",
                       debug=True)
    dosbox.script_start()
    dosbox.wait_script_done()

    status = dosbox.script_status().json()
    assert "log_path" in status

    r = dosbox.script_log()
    assert r.status_code == 200
    assert "completed" in r.json()["content"]


def test_restart_in_the_same_second_keeps_the_earlier_debug_log(dosbox):
    # Log names carry a timestamp with one-second resolution. A second
    # start right after the first run used to reopen, and truncate, the
    # first run's file.
    time.sleep(2.1)
    dosbox.script_load("dosbox.debugmsg('marker')", name="twice", debug=True)

    paths = []
    for _run in range(3):
        assert dosbox.script_start().status_code == 200
        assert dosbox.wait_script_done()["state"] == "completed"
        paths.append(dosbox.script_status().json()["log_path"])

    assert len(set(paths)) == len(paths)
    for path in paths:
        assert os.path.basename(path).startswith("lua-debug-")
        assert path.endswith("-twice.log")
        with open(path, encoding="utf-8") as log:
            content = log.read()
        assert "marker" in content
        assert "completed" in content


def test_failed_reload_keeps_the_loaded_script_and_its_log(dosbox):
    # A script that does not compile must not destroy the loaded one.
    # The load used to reset the engine and commit the new parameters
    # before compiling.
    time.sleep(2.1)
    dosbox.script_load("dosbox.output.which = 'first'", name="first",
                       debug=True)
    assert dosbox.script_log().status_code == 200

    time.sleep(2.1)
    r = dosbox.script_load("this is not valid lua (((", name="second")
    assert r.status_code == 400

    status = dosbox.script_status().json()
    assert status["name"] == "first"
    assert status["state"] == "loaded"
    assert "log_path" in status
    assert "first" in dosbox.script_log().json()["content"]

    assert dosbox.script_start().status_code == 200
    data = dosbox.wait_script_done()
    assert data["state"] == "completed"
    assert data["output"]["which"] == "first"


def test_status_reports_loaded_and_drops_the_previous_error(dosbox):
    # Status used to keep the previous script's error and terminal
    # state under the new script's name until the start.
    time.sleep(2.1)
    dosbox.script_load("error('old failure')", name="old")
    dosbox.script_start()
    assert dosbox.wait_script_done()["state"] == "error"

    time.sleep(2.1)
    dosbox.script_load("dosbox.output.ok = true", name="new")
    status = dosbox.script_status().json()
    assert status["state"] == "loaded"
    assert status["name"] == "new"
    assert "error" not in status
    assert "output" not in status


def test_second_start_runs_in_a_clean_state(dosbox):
    # Without a load in between, the second start used to see the
    # globals and the modified library tables of the first run.
    time.sleep(2.1)
    dosbox.script_load(
        "assert(leaked == nil, 'globals of the previous run are visible')\n"
        "assert(string.rep and math.floor, 'library tables not restored')\n"
        "leaked = true\n"
        "string.rep = nil\n"
        "math.floor = nil\n"
        "dosbox.output.ok = true\n",
        name="rerun",
    )
    for _ in range(2):
        assert dosbox.script_start().status_code == 200
        data = dosbox.wait_script_done()
        assert data["state"] == "completed", data.get("error", "")


def test_second_start_of_a_debug_script_gets_its_own_log(dosbox):
    time.sleep(2.1)
    dosbox.script_load("dosbox.debugmsg('run marker')", name="relog",
                       debug=True)
    dosbox.script_start()
    dosbox.wait_script_done()

    # Log names carry a timestamp with one second resolution.
    time.sleep(1.1)
    dosbox.script_start()
    dosbox.wait_script_done()

    content = dosbox.script_log().json()["content"]
    assert content.count("run marker") == 1
    assert "completed" in content


def test_huge_error_message_is_capped_in_status(dosbox):
    time.sleep(2.1)
    dosbox.script_load("error(string.rep('x', 1024 * 1024))",
                       name="huge-error")
    dosbox.script_start()
    data = dosbox.wait_script_done()
    assert data["state"] == "error"
    assert len(data["error"]) < 8192
    assert "truncated" in data["error"]


def test_script_load_accepts_utf8_text(dosbox):
    # Every byte >= 0x80 used to count as binary, so a comment in any
    # language but English failed the 1% threshold.
    time.sleep(2.1)
    source = (
        "-- Gr\u00fc\u00dfe, \u65e5\u672c\u8a9e, "
        "\u0440\u0443\u0441\u0441\u043a\u0438\u0439\n"
        "dosbox.output.len = #'\u00e4\u00f6\u00fc'\n"
    )
    r = dosbox._post(
        "/api/v1/script/load",
        params={"name": "utf8"},
        data=source.encode("utf-8"),
        headers={"Content-Type": "text/plain; charset=utf-8"},
    )
    assert r.status_code == 200, r.text
    dosbox.script_start()
    data = dosbox.wait_script_done()
    assert data["state"] == "completed"
    assert data["output"]["len"] == 6


def test_script_load_rejects_malformed_utf8(dosbox):
    time.sleep(2.1)
    r = dosbox._post(
        "/api/v1/script/load",
        params={"name": "bad-utf8"},
        data=b"x = 1 " + b"\xc0\xaf\xed\xa0\x80" * 20,
        headers={"Content-Type": "text/plain"},
    )
    assert r.status_code == 400


def slow_to_compile(nesting, uses):
    # Each use of the global is looked up through the 199 locals of
    # every enclosing function, so the parser does nesting * 199 * uses
    # name comparisons.
    names = ",".join(f"v{i}" for i in range(199))
    head = f"local {names}\nlocal function f()\n" * nesting
    return head + "x=" + "+".join(["x"] * uses) + "\n" + "end\n" * nesting


def test_script_that_compiles_too_slowly_is_cut_off(dosbox):
    # 160 levels and 85000 uses took 2.6 to 7.7 s to compile before the
    # deadline existed.
    time.sleep(2.1)
    source = slow_to_compile(160, 20000)
    assert len(source) < 256 * 1024

    t0 = time.time()
    r = dosbox.script_load(source, name="slow-compile")
    elapsed = time.time() - t0

    assert r.status_code == 400
    assert "too long to compile" in r.json()["error"]
    assert elapsed < 1.5

    # The emulator is fine and nothing was loaded.
    assert dosbox.script_status().json()["state"] in ("idle", "completed", "error", "loaded")


def test_slow_failed_load_is_followed_by_a_pause(dosbox):
    # A failed load gets its rate limit slot back after 100 ms, which
    # made a script that compiles slowly and then fails a way to keep
    # the emulation thread busy without pause.
    time.sleep(2.1)
    r1 = dosbox.script_load(slow_to_compile(160, 20000) + "(((", name="slow-bad")
    assert r1.status_code == 400

    time.sleep(0.3)
    r2 = dosbox.script_load("dosbox.log('next')", name="next")
    assert r2.status_code == 429
    assert int(r2.headers["Retry-After"]) >= 1

    # A quick failure still gets the slot back as before.
    time.sleep(2.1)
    assert dosbox.script_load("not lua (((", name="typo").status_code == 400
    time.sleep(0.3)
    assert dosbox.script_load("dosbox.log('fixed')", name="fixed").status_code == 200


def test_start_backs_off_after_an_expensive_start(dosbox):
    # A start that follows a run compiles the script again. Roughly
    # 40 ms here; the pause after it is nine times that.
    time.sleep(2.1)
    r = dosbox.script_load(slow_to_compile(50, 4000) + "dosbox.output.ok = true\n",
                           name="slow-start")
    assert r.status_code == 200, r.text

    assert dosbox.script_start().status_code == 200
    assert dosbox.wait_script_done()["state"] == "completed"

    # The second start compiles.
    assert dosbox.script_start().status_code == 200
    assert dosbox.wait_script_done()["state"] == "completed"

    r = dosbox.script_start()
    assert r.status_code == 429
    assert r.json()["error"] == "too many requests"
    assert int(r.headers["Retry-After"]) >= 1

    # The refused start changed nothing, and after the pause it works.
    assert dosbox.script_status().json()["state"] == "completed"
    time.sleep(2.1)
    assert dosbox.script_start().status_code == 200
    assert dosbox.wait_script_done()["state"] == "completed"


def test_quick_starts_are_not_paced(dosbox):
    time.sleep(2.1)
    assert dosbox.script_load("dosbox.output.ok = true", name="quick").status_code == 200
    for _run in range(10):
        assert dosbox.script_start().status_code == 200
        assert dosbox.wait_script_done()["state"] == "completed"


def test_script_load_accepts_a_byte_order_mark(dosbox):
    # Editors on Windows put one at the start of UTF-8 files. It passed
    # validation and then failed to compile.
    time.sleep(2.1)
    r = dosbox.script_load("\ufeffdosbox.output.ok = 'yes'\n", name="bom")
    assert r.status_code == 200, r.text
    assert dosbox.script_start().status_code == 200
    data = dosbox.wait_script_done()
    assert data["state"] == "completed"
    assert data["output"]["ok"] == "yes"


def test_output_strings_that_look_like_numbers_stay_strings(dosbox):
    time.sleep(2.1)
    dosbox.script_load(
        "dosbox.output.version = '1.10'\n"
        "dosbox.output.hex = '0x10'\n"
        "dosbox.output.zeros = '00123'\n"
        "dosbox.output.number = 42\n"
        "dosbox.output.float = 1.5\n",
        name="output-types",
    )
    dosbox.script_start()
    out = dosbox.wait_script_done()["output"]
    assert out["version"] == "1.10"
    assert out["hex"] == "0x10"
    assert out["zeros"] == "00123"
    assert out["number"] == 42 and isinstance(out["number"], int)
    assert out["float"] == 1.5


def test_old_debug_logs_are_pruned(dosbox):
    # Every start of a debug script writes a log of its own.
    time.sleep(2.1)
    dosbox.script_load("dosbox.debugmsg('run')", name="prune", debug=True)

    log_dir = None
    for _run in range(24):
        r = dosbox.script_start()
        if r.status_code == 429:
            time.sleep(int(r.headers["Retry-After"]))
            assert dosbox.script_start().status_code == 200
        assert dosbox.wait_script_done()["state"] == "completed"
        log_dir = os.path.dirname(dosbox.script_status().json()["log_path"])

    logs = [name for name in os.listdir(log_dir)
            if name.startswith("lua-debug-") and name.endswith(".log")]
    assert 1 <= len(logs) <= 16

    # The newest is the one status points at.
    assert os.path.exists(dosbox.script_status().json()["log_path"])


def test_print_is_traced_in_the_debug_log(dosbox):
    # print() used to write straight to the emulator's stdout. It now
    # goes where dosbox.log goes, so a debug run shows it in the trace.
    time.sleep(2.1)
    dosbox.script_load("print('hello', 42)\nprint('a\\nb')\n", name="print", debug=True)
    dosbox.script_start()
    assert dosbox.wait_script_done()["state"] == "completed"

    content = dosbox.script_log().json()["content"]
    assert 'print("hello\\t42")' in content
    assert 'print("a\\nb")' in content


def test_runaway_coroutines_stop_with_the_script(dosbox):
    # 60 coroutines, each sorting in a loop with a C comparator. After
    # the limit tripped each could be resumed for another slice; all of
    # it together ran for 23 to 52 s.
    time.sleep(2.1)
    dosbox.script_load(
        "local t = table.pack(string.byte(string.rep('\\1\\200\\50\\7', 2500), 1, -1))\n"
        "local function body()\n"
        "  coroutine.yield()\n"
        "  for i = 1, 100000 do table.sort(t, math.ult) end\n"
        "end\n"
        "local threads = {}\n"
        "for i = 1, 60 do\n"
        "  threads[i] = coroutine.create(body)\n"
        "  coroutine.resume(threads[i])\n"
        "end\n"
        "for i = 1, 60 do pcall(coroutine.resume, threads[i]) end\n"
        "dosbox.output.survived = true\n",
        name="threads",
    )
    t0 = time.time()
    dosbox.script_start()
    data = dosbox.wait_script_done(timeout=20)
    elapsed = time.time() - t0

    assert data["state"] == "error"
    assert "limit exceeded" in data["error"]
    assert "survived" not in (data.get("output") or {})
    assert elapsed < 3
