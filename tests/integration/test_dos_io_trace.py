# This file is part of the dosbox-automation Project.
# License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
#

"""The DOS read and seek journal (/api/v1/dos/io_trace) against a live instance.

A small .COM program makes a fixed series of INT 21h reads (AH=3Fh) and seeks
(AH=42h) on a file of known size and writes what each call returned (AX, DX,
flags) to RESULT.BIN. The shell's own commands call the DOS functions
directly, without INT 21h, so only a guest program shows up in the journal.

The tests check that

- the journal lists exactly the program's calls, in order, with the request,
  the result or DOS error, the seek origin, the drive and the return address
  of each INT 21h
- the cycle numbers follow the rule of modify_cycles() in src/dos/dos.cpp
- the program gets the same results with and without a recording
- the same holds with a slow disk speed, where a read spends emulated time
  in its disk delay
- a full journal keeps the first records and counts the rest as dropped
- reading in pages, stopping and the request checks behave as documented
"""
import time

import pytest

IO_TRACE = "/api/v1/dos/io_trace"

DATA_SIZE = 3000
DATA = bytes((i * 7 + 3) & 0xFF for i in range(DATA_SIZE))

# Fixed addresses inside the program's segment
NAME_DATA, NAME_RESULT, NAME_NUL = 0x300, 0x310, 0x320
DATA_HANDLE, NUL_HANDLE = 0x340, 0x342
RESULTS = 0x400
# Low nibble 8, so that a read of 0xFFFF bytes is cut down by DOS_GetAmount()
BUFFER = 0x808

INVALID_HANDLE = 0x55
DOS_ERROR_INVALID_FUNCTION = 1
DOS_ERROR_INVALID_HANDLE = 6

CARRY = 0x0001

# With this few cycles per millisecond a 1024 byte read always costs more
# than is left (4 * 1024 + 5 > 3000), so the clamp of modify_cycles() is hit.
CPU_CYCLES = 3000


def le16(value):
    return bytes((value & 0xFF, value >> 8))


# One INT 21h call of the program and what the journal has to say about it.
# 'handle' is "data", "nul" or a number. For a seek, cx:dx is the offset.
CALLS = [
    dict(kind="read", handle="data", cx=16, dx=BUFFER, result=16),
    dict(kind="seek", origin=0, handle="data", cx=0, dx=0x100, result=0x100),
    dict(kind="read", handle="data", cx=1024, dx=BUFFER, result=1024),
    dict(kind="seek", origin=2, handle="data", cx=0xFFFF, dx=0xFFF8,
         result=DATA_SIZE - 8),
    dict(kind="read", handle="data", cx=64, dx=BUFFER, result=8),
    dict(kind="seek", origin=1, handle="data", cx=0, dx=0, result=DATA_SIZE),
    dict(kind="read", handle="data", cx=16, dx=BUFFER, result=0),
    dict(kind="read", handle="data", cx=0xFFFF, dx=BUFFER, request=0xFFF8, result=0),
    dict(kind="seek", origin=7, handle="data", cx=0, dx=0,
         dos_error=DOS_ERROR_INVALID_FUNCTION),
    dict(kind="read", handle=INVALID_HANDLE, cx=16, dx=BUFFER,
         dos_error=DOS_ERROR_INVALID_HANDLE),
    dict(kind="read", handle="nul", cx=16, dx=BUFFER, result=0),
]


def assemble():
    """The program image and the return address of each call in CALLS."""
    code = bytearray()
    return_ips = []

    def emit(*parts):
        for part in parts:
            code.extend(part if isinstance(part, bytes) else bytes(part))

    def int21():
        emit([0xCD, 0x21])
        return 0x100 + len(code)

    def open_file(name, handle_slot):
        emit([0xB8], le16(0x3D00))           # mov ax,3D00h
        emit([0xBA], le16(name))             # mov dx,name
        int21()
        emit([0xA3], le16(handle_slot))      # mov [slot],ax

    emit([0xFC])                             # cld
    emit([0xBF], le16(RESULTS))              # mov di,RESULTS
    open_file(NAME_DATA, DATA_HANDLE)
    open_file(NAME_NUL, NUL_HANDLE)

    for call in CALLS:
        if call["handle"] == "data":
            emit([0x8B, 0x1E], le16(DATA_HANDLE))    # mov bx,[DATA_HANDLE]
        elif call["handle"] == "nul":
            emit([0x8B, 0x1E], le16(NUL_HANDLE))     # mov bx,[NUL_HANDLE]
        else:
            emit([0xBB], le16(call["handle"]))       # mov bx,imm
        emit([0xB9], le16(call["cx"]))               # mov cx,imm
        emit([0xBA], le16(call["dx"]))               # mov dx,imm
        ax = 0x3F00 if call["kind"] == "read" else 0x4200 | call["origin"]
        emit([0xB8], le16(ax))                       # mov ax,imm
        return_ips.append(int21())
        emit([0x9C])                                 # pushf
        emit([0xAB])                                 # stosw        ; AX
        emit([0x89, 0xD0])                           # mov ax,dx
        emit([0xAB])                                 # stosw        ; DX
        emit([0x58])                                 # pop ax
        emit([0xAB])                                 # stosw        ; flags

    emit([0xB8], le16(0x3C00))               # mov ax,3C00h  ; create
    emit([0xB9], le16(0))                    # mov cx,0
    emit([0xBA], le16(NAME_RESULT))          # mov dx,NAME_RESULT
    int21()
    emit([0x89, 0xC3])                       # mov bx,ax
    emit([0xB8], le16(0x4000))               # mov ax,4000h  ; write
    emit([0xB9], le16(RESULT_BYTES))         # mov cx,RESULT_BYTES
    emit([0xBA], le16(RESULTS))              # mov dx,RESULTS
    int21()
    emit([0xB8], le16(0x3E00))               # mov ax,3E00h  ; close
    int21()
    emit([0xB8], le16(0x4C00))               # mov ax,4C00h  ; exit
    int21()

    image = bytearray(code.ljust(NAME_DATA - 0x100, b"\0"))
    assert len(image) == NAME_DATA - 0x100, "code runs into the data area"
    image += b"DATA.BIN\0".ljust(NAME_RESULT - NAME_DATA, b"\0")
    image += b"RESULT.BIN\0".ljust(NAME_NUL - NAME_RESULT, b"\0")
    image += b"NUL\0"
    return bytes(image), return_ips


# AX, DX and the flags of every call
RESULT_BYTES = 6 * len(CALLS)
PROGRAM, RETURN_IPS = assemble()


def start_guest(dosbox_e2e, tmp_path, **settings):
    """An instance at the prompt of a drive holding the program and its file."""
    conf_dir = (tmp_path / "game").resolve()
    drive_dir = conf_dir / "c"
    drive_dir.mkdir(parents=True)
    (drive_dir / "IOT.COM").write_bytes(PROGRAM)
    (drive_dir / "DATA.BIN").write_bytes(DATA)

    inst = dosbox_e2e(
        conf_dir=conf_dir,
        autoexec_lines=[f'mount c "{drive_dir}"', "c:"],
        settings={"cpu_cycles": str(CPU_CYCLES), **settings},
    )
    inst.client.wait_shell()
    return inst.client, drive_dir


@pytest.fixture
def guest(dosbox_e2e, tmp_path):
    return start_guest(dosbox_e2e, tmp_path)


def run_program(client, drive_dir, timeout=20):
    """Run IOT.COM from the prompt and return what it wrote to RESULT.BIN."""
    result_path = drive_dir / "RESULT.BIN"
    result_path.unlink(missing_ok=True)

    assert client.type_string("iot\n", delay_ms=40).status_code == 200

    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if result_path.exists() and result_path.stat().st_size == RESULT_BYTES:
            client.wait_shell()
            return result_path.read_bytes()
        time.sleep(0.1)
    pytest.fail(f"IOT.COM did not write its results; screen:\n{client.screen_text().text}")


def call_results(raw):
    """RESULT.BIN as one (ax, dx, flags) tuple per call."""
    words = [int.from_bytes(raw[i:i + 2], "little") for i in range(0, len(raw), 2)]
    return [tuple(words[i:i + 3]) for i in range(0, len(words), 3)]


def start(client, **body):
    r = client._post(IO_TRACE, json=body) if body else client._post(IO_TRACE)
    assert r.status_code == 200, r.text
    return r.json()


def read_journal(client, **params):
    r = client._get(IO_TRACE, params=params)
    assert r.status_code == 200, r.text
    return r.json()


def stop(client):
    r = client._delete(IO_TRACE)
    assert r.status_code == 200, r.text
    return r.json()


def assert_error(response, status, code=None):
    assert response.status_code == status, response.text
    body = response.json()
    assert isinstance(body["error"], str) and body["error"]
    assert body["retryable"] is False
    if code is not None:
        assert body["error_code"] == code
    else:
        assert body["error_code"]


def assert_cycle_rule(record):
    """modify_cycles(): 4 cycles per byte if that leaves more than 5, else 5."""
    before = record["cycles_before_modify"]
    after = record["cycles_after"]
    if record["kind"] == "seek":
        assert after == before, record
        return
    # The handler charges for AX, which holds the error code after a failure
    charged_for = record["result"] if record["success"] else record["dos_error"]
    if 4 * charged_for + 5 < before:
        assert after == before - 4 * charged_for, record
    else:
        assert after == 5, record


def test_journal_lists_the_programs_calls(guest):
    client, drive_dir = guest

    started = start(client)
    assert started["status"] == "ok"
    assert started["active"] is True
    assert started["limit"] == 4096
    assert started["saved"] == 0 and started["dropped"] == 0
    assert started["session_id"] >= 1

    results = call_results(run_program(client, drive_dir))

    journal = read_journal(client)
    assert journal["active"] is True
    assert journal["session_id"] == started["session_id"]
    assert journal["saved"] == len(CALLS)
    assert journal["dropped"] == 0
    assert journal["since"] == 0
    assert journal["next_since"] == len(CALLS)

    records = journal["records"]
    assert [r["sequence"] for r in records] == list(range(len(CALLS)))

    data_handles = {r["handle"] for r, c in zip(records, CALLS) if c["handle"] == "data"}
    assert len(data_handles) == 1

    for record, call, return_ip, (ax, dx, flags) in zip(records, CALLS, RETURN_IPS, results):
        assert record["kind"] == call["kind"], record
        if call["kind"] == "seek":
            assert record["seek_origin"] == call["origin"], record
            raw_request = (call["cx"] << 16) | call["dx"]
        else:
            assert record["seek_origin"] is None, record
            raw_request = call["cx"]
        assert record["raw_request"] == raw_request, record
        assert record["request"] == call.get("request", raw_request), record

        if isinstance(call["handle"], int):
            assert record["handle"] == call["handle"], record

        if "dos_error" in call:
            assert record["success"] is False, record
            assert record["result"] is None, record
            assert record["dos_error"] == call["dos_error"], record
            assert flags & CARRY, record
            assert ax == call["dos_error"], record
        else:
            assert record["success"] is True, record
            assert record["dos_error"] is None, record
            assert record["result"] == call["result"], record
            assert not flags & CARRY, record
            # The journal agrees with what the program itself was told
            if call["kind"] == "seek":
                assert (dx << 16) | ax == call["result"], record
            else:
                assert ax == call["result"], record

        if call["handle"] == "data":
            assert record["drive"] == "C", record
            assert record["disk_type"] == "hard_disk", record
            assert record["disk_speed"] == "maximum", record
        else:
            # A device and a handle that is not open have no drive
            assert record["drive"] is None, record
            assert record["disk_type"] is None, record
            assert record["disk_speed"] is None, record

        assert record["caller"] is not None, record
        assert record["caller"]["ip"] == return_ip, record

        assert_cycle_rule(record)
        assert record["cycles_before_io"] <= CPU_CYCLES, record
        assert record["cycle_left"] >= 0, record
        assert record["pic_after_ms"] >= record["pic_before_ms"] > 0, record

    # A .COM program has one code segment
    assert len({r["caller"]["cs"] for r in records}) == 1

    # No slice holds enough cycles for this one, so it is always clamped.
    # Which of the small reads are clamped depends on how much of a slice
    # happens to be left when they are made; assert_cycle_rule() covers
    # whichever branch each took.
    big_read = records[2]
    assert big_read["result"] == 1024 and big_read["cycles_after"] == 5


def test_slow_disk_delay_shows_in_the_journal_and_keeps_the_rule(dosbox_e2e, tmp_path):
    """With a disk delay the machine runs on in the middle of a read."""
    client, drive_dir = start_guest(dosbox_e2e, tmp_path, hard_disk_speed="slow")

    untraced = run_program(client, drive_dir)
    start(client)
    traced = run_program(client, drive_dir)
    assert traced == untraced

    journal = read_journal(client)
    assert journal["saved"] == len(CALLS) and journal["dropped"] == 0

    for record, call, return_ip in zip(journal["records"], CALLS, RETURN_IPS):
        assert record["kind"] == call["kind"], record
        assert record["caller"]["ip"] == return_ip, record
        assert_cycle_rule(record)
        if call["handle"] == "data":
            assert record["disk_speed"] == "slow", record

    # 1024 bytes take emulated time at this speed
    big_read = journal["records"][2]
    assert big_read["result"] == 1024
    assert big_read["pic_after_ms"] > big_read["pic_before_ms"]


def test_guest_sees_the_same_results_with_and_without_a_recording(guest):
    client, drive_dir = guest

    untraced = run_program(client, drive_dir)
    assert read_journal(client)["saved"] == 0

    start(client)
    traced = run_program(client, drive_dir)
    assert read_journal(client)["saved"] == len(CALLS)

    stopped = stop(client)
    assert stopped["was_active"] is True
    assert stopped["discarded"] == len(CALLS)

    after = run_program(client, drive_dir)

    assert traced == untraced
    assert after == untraced

    idle = read_journal(client)
    assert idle["active"] is False
    assert idle["saved"] == 0 and idle["limit"] == 0
    assert idle["records"] == []


def test_full_journal_keeps_the_first_records_and_counts_drops(guest):
    client, drive_dir = guest

    assert start(client, limit=3)["limit"] == 3
    run_program(client, drive_dir)

    journal = read_journal(client)
    assert journal["active"] is True
    assert journal["limit"] == 3
    assert journal["saved"] == 3
    assert journal["dropped"] == len(CALLS) - 3
    assert [r["sequence"] for r in journal["records"]] == [0, 1, 2]
    assert [r["kind"] for r in journal["records"]] == [c["kind"] for c in CALLS[:3]]
    assert [r["caller"]["ip"] for r in journal["records"]] == RETURN_IPS[:3]

    page = read_journal(client, since=1, count=1)
    assert page["since"] == 1 and page["next_since"] == 2
    assert page["records"] == journal["records"][1:2]

    tail = read_journal(client, since=3)
    assert tail["records"] == [] and tail["next_since"] == 3

    # Another run only adds to the drop count
    run_program(client, drive_dir)
    again = read_journal(client)
    assert again["saved"] == 3
    assert again["dropped"] == 2 * len(CALLS) - 3
    assert again["records"] == journal["records"]

    assert stop(client) == {
        "status": "ok", "was_active": True, "discarded": 3,
        "session_id": journal["session_id"],
    }
    assert stop(client)["was_active"] is False


def test_restart_begins_an_empty_journal_with_a_new_session(guest):
    client, drive_dir = guest

    first = start(client)
    run_program(client, drive_dir)

    assert_error(client._post(IO_TRACE), 409, "io_trace_active")
    # The refused start left the running one alone
    assert read_journal(client)["saved"] == len(CALLS)

    stop(client)
    second = start(client, limit=4096)
    assert second["session_id"] == first["session_id"] + 1
    assert second["saved"] == 0
    stop(client)


@pytest.mark.parametrize("body", [
    '{"limit": 0}',
    '{"limit": -1}',
    '{"limit": 4097}',
    '{"limit": 18446744073709551617}',
    '{"limit": "5"}',
    '{"limit": 1.5}',
    '{"limit": true}',
    '{"limit": null}',
    '{"limt": 5}',
    '{"limit": 5, "path": "/tmp/journal.csv"}',
    '[5]',
    '5',
    '{"limit": ',
])
def test_start_refuses_a_bad_body(dosbox, body):
    r = dosbox._post(IO_TRACE, data=body, headers={"Content-Type": "application/json"})
    assert_error(r, 400)
    assert read_journal(dosbox)["active"] is False


@pytest.mark.parametrize("params", [
    {"since": "-1"},
    {"since": "4097"},
    {"since": "abc"},
    {"since": "1.5"},
    {"since": ""},
    {"count": "0"},
    {"count": "257"},
    {"count": "-5"},
    {"count": "99999999999999999999"},
])
def test_read_refuses_bad_paging(dosbox, params):
    assert_error(dosbox._get(IO_TRACE, params=params), 400)


def test_idle_state_and_capability(dosbox):
    stop(dosbox)
    idle = read_journal(dosbox)
    assert idle["active"] is False
    assert idle["saved"] == 0 and idle["dropped"] == 0
    assert idle["records"] == [] and idle["next_since"] == 0

    info = dosbox.dosbox_info().json()
    assert info["features"]["dos_io_trace"] is True
    limits = info["capabilities"]["dos_io_trace"]["limits"]
    assert limits == {"max_records": 4096, "default_records": 4096, "max_page_records": 256}

    # An empty object means the default limit, like no body at all
    assert start(dosbox, **{})["limit"] == 4096
    stop(dosbox)
    r = dosbox._post(IO_TRACE, data="{}", headers={"Content-Type": "application/json"})
    assert r.status_code == 200 and r.json()["limit"] == 4096
    assert stop(dosbox)["was_active"] is True
