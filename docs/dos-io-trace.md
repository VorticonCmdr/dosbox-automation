# DOS read and seek journal

A diagnostic for one question: what does the DOS file read handler do to the
CPU cycle budget of a given program? While a recording runs, every file read
(INT 21h AH=3Fh) and seek (AH=42h) the guest makes is written to a journal in
memory, together with the cycle counters before and after. The journal is read
back over the REST API.

Recording only looks. It writes nothing to the guest, changes no register and
leaves the cycle budget as it is. With no recording active the two handlers
pay one extra test of a flag.

## Routes

All three need the `read` scope. Like a memory snapshot, a recording is state
kept beside the guest, not a change to it.

| Route | What it does |
|-------|--------------|
| `POST /api/v1/dos/io_trace` | Start a recording. Optional body `{"limit": n}` with n from 1 to 4096 (default 4096). 409 `io_trace_active` if one is running. |
| `GET /api/v1/dos/io_trace` | Status and records. `?since=<sequence>` picks the first record, `?count=<n>` the page size (1 to 256, default 256). |
| `DELETE /api/v1/dos/io_trace` | Stop and throw the journal away. Says whether a recording was active and how many records went. Safe to repeat. |

A typical session:

```
POST   /api/v1/dos/io_trace          {"limit": 500}
       ... let the program run ...
GET    /api/v1/dos/io_trace          first 256 records, next_since: 256
GET    /api/v1/dos/io_trace?since=256
DELETE /api/v1/dos/io_trace
```

There is no separate stop: read what you need while the recording runs, then
delete it. The `dos_io_trace` entry under `capabilities` in
`GET /api/v1/dosbox/info` carries the limits.

## Limits

- At most 4096 records. The journal keeps the first `limit` calls and counts
  every later one in `dropped`. A journal with `dropped` above 0 is missing
  its tail, so size the limit for the stretch you want to see, or start the
  recording closer to it.
- One GET returns at most 256 records (roughly 100 KiB). Follow `next_since`
  until it equals `saved`.
- The journal lives in memory only. Nothing is written to disk.
- One recording at a time.
- A call that is in progress when the recording starts is not recorded, and
  neither is one whose recording was deleted before it ended. This only
  matters with a slow disk speed, where a call spends emulated time in its
  disk delay.

`session_id` counts the recordings started since the engine process came up.
A client reading in pages can compare it between calls to notice that someone
else restarted the recording in between.

## What is recorded

Only calls that go through INT 21h. The built-in shell and its commands (DIR,
COPY, TYPE, loading a program) call the DOS functions directly and never show
up. Writes (AH=40h) are not recorded.

| Field | Meaning |
|-------|---------|
| `sequence` | Position in the journal, from 0, without gaps. Calls are written when they end. |
| `kind` | `read` or `seek`. |
| `seek_origin` | AL of a seek as passed: 0 start, 1 current position, 2 end of file. Other values are recorded too; the call fails. `null` for a read. |
| `caller` | `{cs, ip}`: where the INT 21h returns to, taken from the interrupt frame. `null` if the frame could not be read (see below). |
| `handle` | BX, the file handle of the calling process. |
| `raw_request` | Read: CX, the bytes asked for. Seek: CX:DX, the offset. |
| `request` | What the handler worked with. For a read of more than 0xFFF1 bytes the amount is cut down so that it ends inside the buffer's segment; otherwise the same as `raw_request`. |
| `success` | Whether the call succeeded (carry clear). |
| `result` | Read: bytes read. Seek: new file position. `null` if the call failed. |
| `dos_error` | The DOS error code returned in AX if the call failed, else `null`. |
| `drive` | Drive letter behind the handle. `null` for a device (CON, NUL) or a handle that is not open. |
| `disk_type` | `floppy`, `hard_disk` or `cdrom`. `null` without a drive. |
| `disk_speed` | The configured speed for that disk type: `maximum`, `fast`, `medium` or `slow`. `null` without a drive. |
| `cycles_before_io` | `CPU_Cycles` on entry, before the file is touched. |
| `cycles_before_modify` | `CPU_Cycles` after the file operation and its disk delay, before the handler's own charge. |
| `cycles_after` | `CPU_Cycles` when the handler is done. |
| `cycle_left` | `CPU_CycleLeft` on entry. |
| `pic_before_ms`, `pic_after_ms` | `PIC_FullIndex()` on entry and when the handler is done. |

## Reading the numbers

`CPU_Cycles` is what remains of the slice the CPU core is currently running,
not of the whole millisecond. The scheduler hands out a millisecond's cycles
in slices that end at the next timer event; `CPU_CycleLeft` is the part of
the millisecond not handed out yet. So `cycles_before_io` is often a small
number even at a high cycle setting.

A read is charged in two steps.

Between `cycles_before_io` and `cycles_before_modify` sit the file operation
and the disk delay (`DOS_PerformDiskIoDelayByHandle`). With `disk_speed` at
`maximum` there is no delay. A read from a mounted host directory also talks
to the interrupt controller's mask port, which costs a few cycles of I/O
delay. With a slower disk speed the delay runs the machine for a while, and
both the cycle counters and `pic_after_ms` move by much more.

Between `cycles_before_modify` and `cycles_after` sits `modify_cycles()` in
`src/dos/dos.cpp`, called with AX: 4 cycles per byte read.

- If `4 * bytes + 5` is less than `cycles_before_modify`, that amount is
  taken off: `cycles_after = cycles_before_modify - 4 * bytes`.
- Otherwise the slice is cut to 5 cycles: `cycles_after = 5`. The rest of
  the charge is dropped, it is not carried into the next slice.

So a large read never costs more than what was left of the slice, and how
much that is depends on where in the slice the call happened to land. That is
the effect this journal is there to show. A failed read is charged the same
way with the error code in place of the byte count, because AX holds the
error code by then.

A seek has no `modify_cycles()` step. Its `cycles_before_modify` and
`cycles_after` are sampled at the same point and are always equal; a
successful seek only gets the disk delay.

The PIC values are emulated time in milliseconds since the machine started,
not host time.

## The caller address

The INT 21h entry point is a callback followed by IRET, so the return IP and
CS are the two words on top of the stack when the handler runs. The recorder
reads them only when it can do so without side effects:

- the CPU is in real or virtual 8086 mode (a protected mode caller has no
  real mode stack segment, and maybe no 16-bit frame), and
- the page holding each byte is already in the emulator's TLB for direct
  reads.

It never goes through the paging layer for this, which could raise a page
fault in the guest or run a device's memory handler for an access the guest
did not make, and would trip memory read breakpoints. The INT instruction has
just pushed these bytes, so in practice the address is there. When it is not,
`caller` is `null` and the rest of the record is still good.

A program that reaches DOS through a far call to the INT 21h vector, or
through a TSR that chains to the old handler with a jump, also leaves a
return address on top of the stack, but it is that of the far call or of
whoever the TSR was called by.

## Shutdown, restart and booted guests

- Engine shutdown drops the journal. Read it before shutting down.
- A machine reset (through the keyboard controller, the restart hotkey or
  `CONFIG -r`) replaces the engine process. The new process starts
  with no recording and `session_id` 0, and a different `instance_id` in
  `GET /api/v1/dosbox/info`.
- When the guest boots its own operating system (the BOOT command), the
  recording stops: the booted system brings its own INT 21h, which does not
  pass through this code. The records made up to then stay readable until
  they are deleted. A new recording cannot be started after that; POST
  answers 409 `guest_os_booted`.

## Code

- `src/dos/dos_io_trace.{h,cpp}`: the recorder. Emulation thread only, no
  allocation while recording.
- `src/dos/dos.cpp`: the sampling in `DOS_21Handler` (`begin_io_trace_sample`,
  `finish_io_trace_sample`).
- `src/webserver/dos_io_trace.cpp`: the routes.
- Tests: `tests/dos_io_trace_tests.cpp`,
  `tests/webserver_dos_io_trace_tests.cpp`,
  `tests/integration/test_dos_io_trace.py`.
