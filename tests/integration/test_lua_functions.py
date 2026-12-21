# This file is part of the dosbox-automation Project.
# License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
#

"""Integration tests for individual dosbox.* Lua API functions.

Each test loads a script that exercises one function, writes results
to dosbox.output, and verifies via the status endpoint.
"""

import time

import pytest


# Helper: load, start, wait for completion, return output.
def run_script(dosbox, source, name="func-test", seed=None, timeout=10):
    time.sleep(2.1)  # rate limiter
    r = dosbox.script_load(source, name=name, seed=seed)
    assert r.status_code == 200, f"Load failed: {r.json()}"
    r = dosbox.script_start()
    assert r.status_code == 200, f"Start failed: {r.json()}"
    data = dosbox.wait_script_done(timeout=timeout)
    assert data["state"] == "completed", (
        f"Script failed: state={data['state']}, error={data.get('error', '')}"
    )
    return data.get("output", {})


def test_frame_returns_number(dosbox):
    out = run_script(dosbox, "dosbox.output.frame = dosbox.frame()\n")
    assert isinstance(out["frame"], int)
    assert out["frame"] >= 0


def test_wait_frames_advances(dosbox):
    out = run_script(dosbox, (
        "local before = dosbox.frame()\n"
        "dosbox.wait_frames(5)\n"
        "local after = dosbox.frame()\n"
        "dosbox.output.delta = after - before\n"
    ))
    assert out["delta"] >= 5


def test_log_does_not_error(dosbox):
    out = run_script(dosbox, (
        "dosbox.log('test message')\n"
        "dosbox.output.ok = 'yes'\n"
    ))
    assert out["ok"] == "yes"


def test_emulated_time_advances_with_the_guest(dosbox):
    out = run_script(dosbox, (
        "local before = dosbox.emulated_time_ms()\n"
        "dosbox.wait_frames(10)\n"
        "dosbox.output.before = before\n"
        "dosbox.output.after = dosbox.emulated_time_ms()\n"
    ))
    assert out["before"] >= 0
    # Ten frames are well over 100 ms of emulated time at any refresh
    # rate the machine types offer.
    assert out["after"] - out["before"] > 100


def test_screen_text_returns_string(dosbox):
    out = run_script(dosbox, (
        "local t = dosbox.screen_text()\n"
        "dosbox.output.len = #t\n"
        "dosbox.output.ttype = type(t)\n"
    ))
    assert out["ttype"] == "string"
    assert out["len"] > 0


def test_screen_text_contains_typed_content(dosbox):
    # Type a unique marker at the DOS prompt and verify screen_text
    # returns it. Uses wait_for_text for deterministic timing.
    out = run_script(dosbox, (
        "dosbox.wait_frames(10)\n"
        "dosbox.type('echo MARKER7Q3X')\n"
        "dosbox.key('KBD_enter', true)\n"
        "dosbox.key('KBD_enter', false)\n"
        "dosbox.wait_for_text('MARKER7Q3X', 5000)\n"
        "local t = dosbox.screen_text()\n"
        "dosbox.output.has_marker = string.find(t, 'MARKER7Q3X') and 'yes' or 'no'\n"
    ), timeout=15)
    assert out["has_marker"] == "yes"


def test_type_all_digits_echo(dosbox):
    # End-to-end guard for the digit mapping. Every digit must reach the shell;
    # the old arithmetic from KBD_0 turned e.g. '7' into 'u'.
    out = run_script(dosbox, (
        "dosbox.wait_frames(10)\n"
        "dosbox.type('echo 0123456789')\n"
        "dosbox.key('KBD_enter', true)\n"
        "dosbox.key('KBD_enter', false)\n"
        "dosbox.wait_for_text('0123456789', 5000)\n"
        "local t = dosbox.screen_text()\n"
        "dosbox.output.found = string.find(t, '0123456789') and 'yes' or 'no'\n"
    ), timeout=15)
    assert out["found"] == "yes"


def test_screen_text_columns_match_bios(dosbox):
    # Verify that screen_text uses the live BIOS column count, not a
    # hardcoded default. Read BIOSMEM_NB_COLS (seg 0x40, off 0x4a) and
    # compare to the line length in screen_text output.
    out = run_script(dosbox, (
        "dosbox.wait_frames(10)\n"
        "local cols = dosbox.mem_read_word(0x40, 0x4a)\n"
        "local t = dosbox.screen_text()\n"
        "local first_line = string.match(t, '([^\\n]*)')\n"
        "dosbox.output.bios_cols = cols\n"
        "dosbox.output.line_len = #first_line\n"
    ))
    assert out["bios_cols"] == out["line_len"]


def test_screen_match_finds_text(dosbox):
    # Default DOSBox shell is on Z: drive with no config loaded.
    out = run_script(dosbox, (
        "dosbox.wait_frames(30)\n"
        "local found = dosbox.screen_match('Z:')\n"
        "dosbox.output.found = found and 'yes' or 'no'\n"
    ))
    assert out["found"] == "yes"


def test_screen_match_ignorecase(dosbox):
    out = run_script(dosbox, (
        "dosbox.wait_frames(30)\n"
        "local found = dosbox.screen_match('z:', {ignorecase=true})\n"
        "dosbox.output.found = found and 'yes' or 'no'\n"
    ))
    assert out["found"] == "yes"


def test_wait_for_text_immediate(dosbox):
    # Z: should already be on screen from the shell prompt.
    out = run_script(dosbox, (
        "dosbox.wait_frames(30)\n"
        "local found = dosbox.wait_for_text('Z:', 60)\n"
        "dosbox.output.found = found and 'yes' or 'no'\n"
    ))
    assert out["found"] == "yes"


def test_wait_for_text_timeout(dosbox):
    out = run_script(dosbox, (
        "local found = dosbox.wait_for_text('NONEXISTENT_XYZ', 30)\n"
        "dosbox.output.found = found and 'yes' or 'no'\n"
    ))
    assert out["found"] == "no"


def test_key_does_not_error(dosbox):
    out = run_script(dosbox, (
        "dosbox.key('KBD_a', true)\n"
        "dosbox.key('KBD_a', false)\n"
        "dosbox.output.ok = 'yes'\n"
    ))
    assert out["ok"] == "yes"


def test_type_does_not_error(dosbox):
    out = run_script(dosbox, (
        "dosbox.type('hello')\n"
        "dosbox.output.ok = 'yes'\n"
    ))
    assert out["ok"] == "yes"


def test_osd_does_not_error(dosbox):
    out = run_script(dosbox, (
        "dosbox.osd('test overlay')\n"
        "dosbox.output.ok = 'yes'\n"
    ))
    assert out["ok"] == "yes"


def test_osd_clear_does_not_error(dosbox):
    out = run_script(dosbox, (
        "dosbox.osd('temp')\n"
        "dosbox.osd_clear()\n"
        "dosbox.output.ok = 'yes'\n"
    ))
    assert out["ok"] == "yes"


def test_stuck_script_does_not_poison_fixture(dosbox):
    # A script that never finishes must be stopped when the client gives up, or
    # the shared module fixture is poisoned: the next load returns 400 "a
    # script is already running" and every later test in the file cascades.
    time.sleep(2.1)  # rate limiter
    r = dosbox.script_load(
        "dosbox.wait_for_text('NEVERSHOWS_ZZZ', 100000)\n", name="hang-test")
    assert r.status_code == 200
    assert dosbox.script_start().status_code == 200
    with pytest.raises(TimeoutError):
        dosbox.wait_script_done(timeout=3)
    # wait_script_done stopped the stuck script, so a fresh load works at once.
    out = run_script(dosbox, "dosbox.output.ok = 'recovered'\n")
    assert out["ok"] == "recovered"


def test_mem_read_byte_returns_integer(dosbox):
    # Read from BIOS data area (segment 0x0040, offset 0x0010) which
    # contains the equipment word. Should be a non-negative integer.
    out = run_script(dosbox, (
        "local val = dosbox.mem_read_byte(0x0040, 0x0010)\n"
        "dosbox.output.val = val\n"
        "dosbox.output.vtype = type(val)\n"
    ))
    assert out["vtype"] == "number"
    assert isinstance(out["val"], int)
    assert 0 <= out["val"] <= 255


def test_mem_read_returns_correct_length(dosbox):
    out = run_script(dosbox, (
        "local data = dosbox.mem_read(0x0040, 0x0000, 16)\n"
        "dosbox.output.len = #data\n"
    ))
    assert out["len"] == 16


def test_mount_lock(dosbox_e2e):
    # The lock is one-way, so not on the shared instance
    out = run_script(dosbox_e2e().client, (
        "dosbox.mount_lock()\n"
        "dosbox.output.locked = 'yes'\n"
    ))
    assert out["locked"] == "yes"


def test_capture_start_stop_does_not_error(dosbox):
    out = run_script(dosbox, (
        "dosbox.capture_start()\n"
        "dosbox.wait_frames(5)\n"
        "dosbox.capture_stop()\n"
        "dosbox.output.ok = 'yes'\n"
    ))
    assert out["ok"] == "yes"


def test_output_table_multiple_values(dosbox):
    out = run_script(dosbox, (
        "dosbox.output.str_val = 'hello'\n"
        "dosbox.output.int_val = 42\n"
        "dosbox.output.bool_val = true\n"
    ))
    assert out["str_val"] == "hello"
    assert out["int_val"] == 42
    assert out["bool_val"] is True


def test_is_text_mode_at_dos_prompt(dosbox):
    out = run_script(dosbox, (
        'dosbox.output["text_mode"] = dosbox.is_text_mode() and "yes" or "no"'
    ))
    assert out["text_mode"] == "yes"


# Helper: run a call that must raise and return the error text.
def error_of(dosbox, call):
    out = run_script(dosbox, (
        f"local ok, err = pcall(function() {call} end)\n"
        "dosbox.output.ok = ok\n"
        "dosbox.output.err = tostring(err)\n"
    ))
    assert out["ok"] is False, f"{call} did not raise"
    return out["err"]


def test_type_returns_skipped_character_count(dosbox):
    # 0x01 and the NUL have no key on the US layout. The text used to
    # end at the NUL without a word.
    out = run_script(dosbox, (
        "dosbox.output.skipped = dosbox.type('rem a\\1b\\0c\\n')\n"
        "dosbox.output.none = dosbox.type('rem ok\\n')\n"
    ))
    assert out["skipped"] == 2
    assert out["none"] == 0


def test_type_rejects_text_over_the_rest_limit(dosbox):
    err = error_of(dosbox, "dosbox.type(string.rep('a', 4097))")
    assert "too long" in err


def test_waiting_inside_a_script_coroutine_is_an_error(dosbox):
    # Only the inner coroutine would yield; the host never sees the wait.
    for call in ("dosbox.wait_frames(5)",
                 "dosbox.wait_for_text('NEVERAPPEARS', 5)",
                 "dosbox.type('x')"):
        err = error_of(dosbox, f"coroutine.wrap(function() {call} end)()")
        assert "inside a coroutine" in err, call


def test_refused_wait_does_not_cut_the_next_wait_short(dosbox):
    out = run_script(dosbox, (
        "pcall(coroutine.wrap(function()\n"
        "  dosbox.wait_for_text('NEVERAPPEARS', 1)\n"
        "end))\n"
        "local before = dosbox.frame()\n"
        "dosbox.wait_frames(20)\n"
        "dosbox.output.delta = dosbox.frame() - before\n"
    ))
    assert out["delta"] >= 20


def test_mem_functions_reject_out_of_range_address_parts(dosbox):
    # 0x10040:0 used to wrap to 0040:0.
    for call in ("dosbox.mem_read_byte(0x10040, 0)",
                 "dosbox.mem_read_word(0, 0x10000)",
                 "dosbox.mem_read(-1, 0, 1)"):
        assert "out of range" in error_of(dosbox, call), call


def test_mouse_move_rejects_nan_and_huge_deltas(dosbox):
    for call in ("dosbox.mouse_move(0/0, 0)",
                 "dosbox.mouse_move(math.huge, 0)",
                 "dosbox.mouse_move(0, 1e30)"):
        assert "mouse_move" in error_of(dosbox, call), call


def test_screen_text_has_one_line_per_bios_row(dosbox):
    out = run_script(dosbox, (
        "local cols = dosbox.mem_read_word(0x40, 0x4a)\n"
        "local rows = dosbox.mem_read_byte(0x40, 0x84) + 1\n"
        "local text = dosbox.screen_text()\n"
        "local _, lines = text:gsub('\\n', '')\n"
        "dosbox.output.rows = rows\n"
        "dosbox.output.lines = lines\n"
        "dosbox.output.expected = (cols + 1) * rows\n"
        "dosbox.output.len = #text\n"
    ))
    assert out["lines"] == out["rows"]
    assert out["len"] == out["expected"]
    assert out["len"] <= 133 * 60


def test_quadratic_pattern_is_rejected_before_it_runs(dosbox):
    err = error_of(dosbox, "string.find(string.rep('a', 65536), '.-b')")
    assert "too complex" in err



def test_key_none_is_an_unknown_key_and_the_emulator_survives(dosbox):
    # KBD_NONE is a value of the key enum but no key. Pressing it ended
    # the emulator in the keyboard code.
    assert "unknown key name" in error_of(dosbox, "dosbox.key('KBD_NONE', true)")
    assert dosbox.script_status().status_code == 200


def test_key_held_by_a_script_is_released_when_it_ends(dosbox):
    # Held past the end of the script, the key repeats at the prompt
    # for as long as the emulator runs.
    run_script(dosbox, (
        "dosbox.key('KBD_z', true)\n"
        "dosbox.wait_frames(5)\n"
    ))
    # Longer than the typematic delay, so a held key has started to
    # repeat by now.
    time.sleep(1.5)
    first = dosbox.screen_text().json()["text"].count("z")
    time.sleep(1.0)
    second = dosbox.screen_text().json()["text"].count("z")
    assert second == first

    # Leave a clean prompt for the next test.
    run_script(dosbox, "dosbox.key('KBD_esc', true) dosbox.key('KBD_esc', false)\n")


def test_trim_idioms_work_on_a_whole_screen(dosbox):
    # These were refused above a few hundred bytes of subject.
    out = run_script(dosbox, (
        "local text = dosbox.screen_text()\n"
        "local trimmed = string.match(text, '^%s*(.-)%s*$')\n"
        "local stripped = string.gsub(text, '%s+$', '')\n"
        "local lines = 0\n"
        "for line in string.gmatch(text, '[^\\n]+') do lines = lines + 1 end\n"
        "dosbox.output.len = #text\n"
        "dosbox.output.same = trimmed == string.gsub(stripped, '^%s+', '')\n"
        "dosbox.output.lines = lines\n"
    ))
    assert out["len"] >= 2000
    assert out["same"] is True
    assert out["lines"] >= 25


def test_big_library_calls_are_refused_or_charged(dosbox):
    # One C call used to run for as long as it liked.
    assert "too many elements" in error_of(dosbox, (
        "local t = table.pack(string.byte(string.rep('x', 40000), 1, -1)) "
        "table.move(t, 1, 40000, 40001) "
        "table.sort(t)"))
    assert "too many elements" in error_of(
        dosbox, "table.move({}, 1, math.maxinteger, 1)")
    assert "result too long" in error_of(
        dosbox, "string.rep('', math.maxinteger)")
    assert "result too long" in error_of(
        dosbox, "string.rep('x', 16 * 1024 * 1024)")
