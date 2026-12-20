"""Pause, continue and step of the headless debugger against a live instance.

A small .COM program spins in a loop the tests can find again by its register
markers, then calls INT 21h once a flag byte is set, and spins in a second
loop. The tests pause it, plant breakpoints at known offsets and check that
the stop the API reports is the state the machine is really in:

- pause reports the registers a read right after it still sees
- continue from a breakpoint at the current instruction makes progress, by
  exactly one pass, also with an ignore count
- a breakpoint whose condition is false neither stops nor crashes the guest
- a step runs the DOS handler behind an INT 21h, and a burst carries on past it
- a step onto a breakpoint stops there and says so
- a second pause is the same stop, and a wait without an id means the
  current stop or the next one
- breakpoints: armed when added to a running guest, capped, gone after
  delete-all and after a run-to that another stop cut short
- an interrupt that is pending when the guest stops is serviced without
  the stop changing (second program, which keeps interrupts off)

Needs a binary built with the debugger (build-debugger/).
"""
import time

import pytest

# 0100  BE EF BE        mov si,0BEEFh
# 0103  31 C9           xor cx,cx
# 0105  41              inc cx              ; first loop
# 0106  80 3E 80 01 00  cmp byte [0180h],0
# 010B  74 F8           je 0105h
# 010D  B4 30           mov ah,30h          ; DOS get version
# 010F  CD 21           int 21h
# 0111  89 C3           mov bx,ax
# 0113  90              nop
# 0114  90              nop
# 0115  C6 06 80 01 00  mov byte [0180h],0
# 011A  42              inc dx              ; second loop
# 011B  80 3E 80 01 00  cmp byte [0180h],0
# 0120  74 F8           je 011Ah
# 0122  B8 00 4C        mov ax,4C00h
# 0125  CD 21           int 21h
# 0180  00              flag
PROGRAM = bytes.fromhex(
    "BEEFBE" "31C9" "41" "803E800100" "74F8"
    "B430" "CD21" "89C3" "90" "90" "C606800100"
    "42" "803E800100" "74F8" "B8004C" "CD21"
).ljust(0x81, b"\0")

LOOP1, LOOP1_CMP, LOOP1_JE = 0x105, 0x106, 0x10B
GET_VERSION, INT21, AFTER_INT21 = 0x10D, 0x10F, 0x111
LOOP2, LOOP2_JE = 0x11A, 0x120
FLAG = 0x180
MARKER = 0xBEEF


def reg16(stop, name):
    return stop["registers"][name] & 0xFFFF


def ip(stop):
    return stop["registers"]["eip"]


# Spins with interrupts off, so the timer interrupt stays pending for as long
# as the flag is clear.
# 0100  BE EF BE        mov si,0BEEFh
# 0103  FA              cli
# 0104  41              inc cx              ; loop
# 0105  80 3E 80 01 00  cmp byte [0180h],0
# 010A  74 F8           je 0104h
# 010C  FB              sti
# 010D  90              nop
# 010E  90              nop
# 010F  EB FE           jmp 010Fh
# 0180  00              flag
MASKED_PROGRAM = bytes.fromhex(
    "BEEFBE" "FA" "41" "803E800100" "74F8" "FB" "90" "90" "EBFE"
).ljust(0x81, b"\0")

MASKED_LOOP, MASKED_JE = 0x104, 0x10A
STI, AFTER_STI, SECOND_NOP, PARKED = 0x10C, 0x10D, 0x10E, 0x10F
INTERRUPT_FLAG = 0x200
BIOS_TICKS = 0x46C


def start_program(dosbox_e2e, tmp_path, name, image, first, last):
    """A paused instance with the program stopped between two offsets."""
    conf_dir = (tmp_path / "game").resolve()
    drive_dir = conf_dir / "c"
    drive_dir.mkdir(parents=True)
    (drive_dir / name).write_bytes(image)

    inst = dosbox_e2e(
        conf_dir=conf_dir,
        autoexec_lines=[f'mount c "{drive_dir}"', "c:", name],
    )
    client = inst.client
    if not client.dosbox_info().json().get("features", {}).get("debug_call"):
        pytest.skip("binary built without the debugger")

    stop = pause_inside(client, first, last)
    if stop is None:
        pytest.fail(f"{name} never showed up:\n{inst.capture_thread.get_output()[-2000:]}")
    return client, stop


@pytest.fixture
def spinner(dosbox_e2e, tmp_path):
    """A paused instance with the program stopped inside its first loop."""
    return start_program(dosbox_e2e, tmp_path, "SPIN.COM", PROGRAM, LOOP1, LOOP1_JE)


@pytest.fixture
def masked(dosbox_e2e, tmp_path):
    """A paused instance spinning with interrupts off."""
    return start_program(dosbox_e2e, tmp_path, "MASKED.COM", MASKED_PROGRAM,
                         MASKED_LOOP, MASKED_JE)


def pause(client):
    r = client._post("/api/v1/debug/pause")
    assert r.status_code == 200, r.text
    body = r.json()
    assert body["debugging"] is True
    return body["stop"]


def pause_inside(client, first, last, timeout=20):
    """Pause until the stop lies in the program between two offsets."""
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        stop = pause(client)
        if reg16(stop, "esi") == MARKER and first <= ip(stop) <= last:
            return stop
        # Not started yet, or caught inside an interrupt handler
        resume(client)
        time.sleep(0.1)
    return None


def resume(client):
    r = client._post("/api/v1/debug/continue")
    assert r.status_code == 200, r.text
    body = r.json()
    assert body["status"] == "ok", body
    return body["resumed_from_stop_id"]


def wait_stop(client, since_stop_id):
    r = client._get("/api/v1/debug/wait",
                    params={"since_stop_id": since_stop_id, "timeout_ms": 8000})
    assert r.status_code == 200, r.text
    body = r.json()
    assert body["satisfied"], body
    return body


def continue_to_stop(client):
    return wait_stop(client, resume(client))


def step(client, count=1):
    r = client._post("/api/v1/debug/step", json={"count": count})
    assert r.status_code == 200, r.text
    body = r.json()
    assert body["status"] == "ok", body
    assert body["stop"]["stop_id"] > body["resumed_from_stop_id"]
    return body["stop"]


def step_to(client, offset, limit=16):
    for _ in range(limit):
        stop = step(client)
        if ip(stop) == offset and reg16(stop, "esi") == MARKER:
            return stop
    pytest.fail(f"never reached {offset:#x} in {limit} steps")


def add_breakpoint(client, body):
    r = client._post("/api/v1/debug/breakpoints", json=body)
    assert r.status_code == 200, r.text
    return r.json()["id"]


def add_execute_breakpoint(client, cs, offset, **extra):
    return add_breakpoint(client, {"type": "execute", "segment": cs, "offset": offset, **extra})


def breakpoint_by_id(client, bp_id):
    listing = client._get("/api/v1/debug/breakpoints").json()["breakpoints"]
    return next(bp for bp in listing if bp["id"] == bp_id)


def set_flag(client, cs):
    r = client.memory_write(cs * 16 + FLAG, b"\x01")
    assert r.status_code == 200, r.text


def live_registers(client):
    return client.cpu_state().json()["registers"]


def test_pause_reports_the_state_the_guest_stopped_in(spinner):
    client, stop = spinner
    assert stop["reason"] == "paused"
    # The guest must not run on after pause has answered: what a client
    # reads now is what the stop said, and it stays that way.
    for _ in range(5):
        assert live_registers(client) == stop["registers"]
        time.sleep(0.05)
    status = client._get("/api/v1/debug/status").json()
    assert status["debugging"] is True
    assert status["stop"]["stop_id"] == stop["stop_id"]


def test_continue_leaves_a_breakpoint_at_the_current_instruction(spinner):
    client, stop = spinner
    cs = reg16(stop, "cs")
    here = stop if ip(stop) == LOOP1 else step_to(client, LOOP1)
    passes = reg16(here, "ecx")

    bp_id = add_execute_breakpoint(client, cs, LOOP1)
    # Each continue runs the instruction under the breakpoint for real and
    # comes back to it one pass of the loop later.
    for n in (1, 2, 3):
        hit = continue_to_stop(client)
        assert hit["reason"] == "breakpoint", hit
        assert hit["breakpoint"]["id"] == bp_id
        assert ip(hit) == LOOP1
        assert reg16(hit, "ecx") == (passes + n) & 0xFFFF

    # A pause on top of the breakpoint stop is a no-op and changes nothing
    # about the next continue
    assert pause(client)["stop_id"] == hit["stop_id"]
    hit = continue_to_stop(client)
    assert ip(hit) == LOOP1 and reg16(hit, "ecx") == (passes + 4) & 0xFFFF


def test_ignore_count_is_spent_one_pass_at_a_time(spinner):
    client, stop = spinner
    cs = reg16(stop, "cs")
    here = stop if ip(stop) == LOOP1 else step_to(client, LOOP1)
    passes = reg16(here, "ecx")

    bp_id = add_execute_breakpoint(client, cs, LOOP1, ignore_count=3)
    hit = continue_to_stop(client)
    assert hit["reason"] == "breakpoint" and ip(hit) == LOOP1
    # One pass for the instruction the guest was resumed on, three ignored
    assert reg16(hit, "ecx") == (passes + 4) & 0xFFFF
    bp = breakpoint_by_id(client, bp_id)
    assert bp["ignore_count"] == 0 and bp["hit_count"] == 4


def test_false_condition_at_the_current_instruction_keeps_running(spinner):
    client, stop = spinner
    cs = reg16(stop, "cs")
    if ip(stop) != LOOP1:
        step_to(client, LOOP1)

    # si holds the marker for as long as the program runs
    bp_id = add_execute_breakpoint(
        client, cs, LOOP1, condition={"register": "si", "op": "eq", "value": 0})
    since = resume(client)
    time.sleep(0.5)

    status = client._get("/api/v1/debug/status").json()
    assert status["debugging"] is False
    assert status["stop"]["stop_id"] == since
    assert breakpoint_by_id(client, bp_id)["hit_count"] > 0

    # Still alive and still going round the loop
    first = pause_inside(client, LOOP1, LOOP1_JE)
    assert first is not None and first["reason"] == "paused"
    resume(client)
    time.sleep(0.2)
    second = pause_inside(client, LOOP1, LOOP1_JE)
    assert second is not None
    assert reg16(second, "ecx") != reg16(first, "ecx")


def test_step_runs_the_dos_handler_behind_int21(spinner):
    client, stop = spinner
    cs = reg16(stop, "cs")
    add_execute_breakpoint(client, cs, INT21)
    set_flag(client, cs)

    at_int = continue_to_stop(client)
    assert at_int["reason"] == "breakpoint" and ip(at_int) == INT21
    assert reg16(at_int, "eax") >> 8 == 0x30

    # Into the DOS entry stub, through the callback and back out
    back = step_to(client, AFTER_INT21)
    assert back["reason"] == "step"
    version = reg16(back, "eax")
    # AH=30h answers the DOS version in AL.AH: the handler really ran
    assert version & 0xFF >= 2 and version != reg16(at_int, "eax")
    assert live_registers(client) == back["registers"]

    two_on = step(client, count=2)
    assert ip(two_on) == AFTER_INT21 + 3
    assert reg16(two_on, "ebx") == version


def test_step_burst_carries_on_past_a_callback(spinner):
    client, stop = spinner
    cs = reg16(stop, "cs")
    add_execute_breakpoint(client, cs, GET_VERSION, once=True)
    set_flag(client, cs)
    at_call = continue_to_stop(client)
    assert at_call["reason"] == "breakpoint" and ip(at_call) == GET_VERSION

    # mov ah / int / stub / mov bx,ax / nop / nop / mov [flag] and then
    # round the second loop: 24 instructions end somewhere inside it
    stop = step(client, count=24)
    assert stop["reason"] == "step"
    assert reg16(stop, "cs") == cs and LOOP2 <= ip(stop) <= LOOP2_JE
    assert reg16(stop, "ebx") == reg16(stop, "eax") and reg16(stop, "ebx") & 0xFF >= 2


def test_step_onto_a_breakpoint_stops_there_as_a_breakpoint(spinner):
    client, stop = spinner
    cs = reg16(stop, "cs")
    bp_id = add_execute_breakpoint(client, cs, LOOP1)
    hit = continue_to_stop(client)
    assert hit["reason"] == "breakpoint" and ip(hit) == LOOP1
    passes = reg16(hit, "ecx")

    # A step off the breakpoint executes the instruction under it
    stop = step(client)
    assert stop["reason"] == "step" and ip(stop) == LOOP1_CMP
    assert reg16(stop, "ecx") == (passes + 1) & 0xFFFF

    # cmp, je, and the third instruction is the breakpoint again
    stop = step(client, count=3)
    assert stop["reason"] == "breakpoint", stop
    assert stop["breakpoint"]["id"] == bp_id
    assert ip(stop) == LOOP1 and reg16(stop, "ecx") == (passes + 1) & 0xFFFF
    assert breakpoint_by_id(client, bp_id)["hit_count"] == 2


def test_continue_from_an_interrupt_breakpoint_runs_the_interrupt(spinner):
    client, stop = spinner
    cs = reg16(stop, "cs")
    add_breakpoint(client, {"type": "interrupt", "int": 0x21, "ah": 0x30})
    set_flag(client, cs)

    hit = continue_to_stop(client)
    assert hit["reason"] == "breakpoint" and hit["breakpoint"]["type"] == "interrupt"
    assert ip(hit) == INT21 and reg16(hit, "cs") == cs

    # The int executes this time instead of matching again
    since = resume(client)
    time.sleep(0.3)
    status = client._get("/api/v1/debug/status").json()
    assert status["debugging"] is False and status["stop"]["stop_id"] == since
    stop = pause_inside(client, LOOP2, LOOP2_JE)
    assert stop is not None, "the program never got past its INT 21h"
    assert reg16(stop, "cs") == cs and reg16(stop, "ebx") & 0xFF >= 2


def run_to(client, cs, offset):
    r = client._post("/api/v1/debug/run_to", json={"segment": cs, "offset": offset})
    assert r.status_code == 200, r.text
    body = r.json()
    assert body["status"] == "ok", body
    return body["resumed_from_stop_id"]


def breakpoints(client):
    return client._get("/api/v1/debug/breakpoints").json()["breakpoints"]


def test_pausing_twice_is_one_stop(spinner):
    client, stop = spinner
    for _ in range(3):
        again = pause(client)
        assert again["stop_id"] == stop["stop_id"]
        assert again["reason"] == "paused"
        assert again["registers"] == stop["registers"]


def test_wait_without_an_id_means_the_current_or_the_next_stop(spinner):
    client, stop = spinner
    # Paused: the stop the guest is in
    r = client._get("/api/v1/debug/wait", params={"timeout_ms": 500})
    body = r.json()
    assert body["satisfied"] and body["stop_id"] == stop["stop_id"]

    # Running: the old stop is history and does not end the wait
    resume(client)
    r = client._get("/api/v1/debug/wait", params={"timeout_ms": 500})
    body = r.json()
    assert not body["satisfied"], body
    assert body["debugging"] is False

    paused = pause(client)
    r = client._get("/api/v1/debug/wait", params={"timeout_ms": 500})
    body = r.json()
    assert body["satisfied"] and body["stop_id"] == paused["stop_id"]


def test_addresses_that_wrap_are_refused(spinner):
    client, stop = spinner
    cs = reg16(stop, "cs")
    # cs * 16 + offset runs past 4 GiB and would wrap into low memory
    wrapping = {"segment": cs, "offset": 0xFFFF0010}

    r = client._post("/api/v1/debug/breakpoints", json={"type": "execute", **wrapping})
    assert r.status_code == 400, r.text
    r = client._post("/api/v1/debug/run_to", json=wrapping)
    assert r.status_code == 400, r.text
    r = client._post("/api/v1/debug/watches", json={"name": "wrap", **wrapping})
    assert r.status_code == 400, r.text

    assert breakpoints(client) == []
    status = client._get("/api/v1/debug/status").json()
    assert status["debugging"] is True and status["stop"]["stop_id"] == stop["stop_id"]


def test_breakpoint_added_while_running_takes_effect(spinner):
    client, stop = spinner
    cs = reg16(stop, "cs")
    since = resume(client)

    bp_id = add_execute_breakpoint(client, cs, LOOP1)
    hit = wait_stop(client, since)
    assert hit["reason"] == "breakpoint" and hit["breakpoint"]["id"] == bp_id
    assert ip(hit) == LOOP1


def test_delete_all_while_armed_leaves_the_code_intact(spinner):
    client, stop = spinner
    cs = reg16(stop, "cs")
    # Two on one address share the patched byte. Never reached: the flag
    # stays clear.
    add_execute_breakpoint(client, cs, LOOP2)
    add_execute_breakpoint(client, cs, LOOP2)
    add_execute_breakpoint(client, cs, LOOP2_JE)
    resume(client)
    assert all(bp["active"] for bp in breakpoints(client))

    r = client._delete("/api/v1/debug/breakpoints")
    assert r.status_code == 200, r.text
    assert breakpoints(client) == []
    code = client.memory_read(cs * 16 + LOOP2, 7).content
    assert code == PROGRAM[LOOP2 - 0x100:LOOP2 - 0x100 + 7]

    # Still alive and going round the first loop
    assert pause_inside(client, LOOP1, LOOP1_JE) is not None


def test_run_to_target_is_gone_after_another_stop(spinner):
    client, stop = spinner
    cs = reg16(stop, "cs")
    # Not reached while the flag is clear
    since = run_to(client, cs, LOOP2)
    assert any(bp["offset"] == LOOP2 for bp in breakpoints(client))

    paused = pause(client)
    assert paused["stop_id"] > since and paused["reason"] == "paused"
    assert breakpoints(client) == []

    # Nothing left at the address to clash with, or to stop at later
    bp_id = add_execute_breakpoint(
        client, cs, LOOP2, condition={"register": "si", "op": "eq", "value": 0})
    set_flag(client, cs)
    since = resume(client)
    time.sleep(0.5)
    status = client._get("/api/v1/debug/status").json()
    assert status["debugging"] is False and status["stop"]["stop_id"] == since
    assert breakpoint_by_id(client, bp_id)["hit_count"] > 0


def test_breakpoints_and_watches_are_capped(spinner):
    client, stop = spinner
    cs = reg16(stop, "cs")
    limit = 256
    for n in range(limit):
        add_breakpoint(client, {"type": "interrupt", "int": 0x60, "ah": n & 0xFF})
    r = client._post("/api/v1/debug/breakpoints", json={"type": "interrupt", "int": 0x61})
    assert r.status_code == 409, r.text
    assert r.json()["error_code"] == "breakpoint_limit"
    listing = breakpoints(client)
    assert len(listing) == limit
    assert [bp["index"] for bp in listing] == list(range(limit))

    r = client._delete("/api/v1/debug/breakpoints")
    assert r.status_code == 200 and breakpoints(client) == []

    watch = {"name": "flag", "segment": cs, "offset": FLAG}
    r = client._post("/api/v1/debug/watches", json=watch)
    assert r.status_code == 200, r.text
    r = client._post("/api/v1/debug/watches", json={**watch, "name": "again"})
    assert r.status_code == 409, r.text
    assert r.json()["error_code"] == "watch_exists"


def bios_ticks(client):
    r = client.memory_read(BIOS_TICKS, 4)
    assert r.status_code == 200, r.text
    return int.from_bytes(r.content, "little")


def test_pending_interrupt_is_serviced_inside_the_same_stop(masked):
    client, stop = masked
    cs = reg16(stop, "cs")
    # A few timer periods with interrupts off: IRQ 0 is pending for sure
    resume(client)
    time.sleep(0.3)
    stop = pause(client)
    assert reg16(stop, "esi") == MARKER and MASKED_LOOP <= ip(stop) <= MASKED_JE
    assert stop["registers"]["flags"] & INTERRUPT_FLAG == 0

    bp_id = add_execute_breakpoint(client, cs, PARKED)
    listed = breakpoints(client)
    ticks = bios_ticks(client)

    # With interrupts off nothing is serviced, however long the stop lasts
    time.sleep(0.5)
    assert bios_ticks(client) == ticks

    set_flag(client, cs)
    step_to(client, STI)
    at_nop = step(client)
    assert at_nop["reason"] == "step" and ip(at_nop) == AFTER_STI
    assert at_nop["registers"]["flags"] & INTERRUPT_FLAG

    # The guest's timer handler runs now, on the quiet
    deadline = time.monotonic() + 3
    while bios_ticks(client) == ticks and time.monotonic() < deadline:
        time.sleep(0.05)
    assert bios_ticks(client) > ticks, "the pending timer interrupt was never serviced"

    # Still the stop the step reported: no new stop, no breakpoint that
    # nobody set, and the guest is back where it was
    for _ in range(10):
        status = client._get("/api/v1/debug/status").json()
        assert status["debugging"] is True
        assert status["stop"]["stop_id"] == at_nop["stop_id"]
        assert status["stop"]["reason"] == "step"
        assert status["stop"].get("breakpoint") is None
        time.sleep(0.1)
    assert breakpoints(client) == listed
    live = live_registers(client)
    for name in ("cs", "eip", "esp", "esi", "ecx"):
        assert live[name] == at_nop["registers"][name], name
    code = client.memory_read(cs * 16 + 0x100, 0x11).content
    assert code == MASKED_PROGRAM[:0x11]

    # And a step right after is an ordinary step
    after = step(client)
    assert after["reason"] == "step" and ip(after) == SECOND_NOP
    assert reg16(after, "cs") == cs

    # The breakpoint is still good
    hit = continue_to_stop(client)
    assert hit["reason"] == "breakpoint" and hit["breakpoint"]["id"] == bp_id
    assert ip(hit) == PARKED

