// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#ifndef DOSBOX_WEBSERVER_INPUT_H
#define DOSBOX_WEBSERVER_INPUT_H

#include "bridge.h"
#include "hardware/input/mouse.h"
#include "libs/http/http.h"
#include "libs/json/json.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Webserver {

struct InputEvent {
	double t_ms    = 0;
	uint64_t frame = 0;
	enum class Type {
		Key,
		MouseMove,
		MouseButton,
		MouseWheel
	} type = Type::Key;

	// Key params
	int key      = 0;
	bool pressed = false;

	// Mouse move params
	float x_rel = 0, y_rel = 0;
	float x_abs = 0, y_abs = 0;
	// Whether x_abs/y_abs are guest pixel coordinates to warp the
	// INT 33h cursor to - a hand-authored mouse_move event's (0,0) is a
	// legal target, so presence has to be tracked separately from the
	// value. Set by the /input/sequence JSON parser, and by a recording
	// for the one event that anchors the cursor (MakeCursorAnchorEvent).
	// On every other recorded move it is false and x_abs/y_abs are host
	// window coordinates (see EventToJson), kept for inspection only.
	bool has_abs = false;

	// Pointer position inside the draw area, 0.0 to 1.0 per axis, for
	// a move made while the mouse was not captured (seamless): the
	// INT 33h driver took the cursor position from the host pointer,
	// so replay has to give it the position, not just the deltas.
	float x_norm  = 0;
	float y_norm  = 0;
	bool has_norm = false;

	// Mouse button params
	std::string button = {};

	// Mouse wheel params
	float wheel_delta = 0;
};

// The keys and mouse buttons a replay chain has pressed and not yet
// released. A chain that is cancelled or aborted loses its queued
// releases, so this is what tells it which ones to send itself - and
// only those: anything the chain did not press is not in here.
// Exposed for testing.
class HeldInputs {
public:
	// Call for every event the chain dispatches, in order.
	void Track(const InputEvent& ev);

	// A release event for everything still held, most recent press
	// first, keys before buttons. Leaves the set empty.
	std::vector<InputEvent> TakeReleaseEvents();

	bool Empty() const;
	void Clear();

	// Takes over everything `other` holds, leaving it empty.
	void Absorb(HeldInputs& other);

	// KBD_KEYS values and button names, in the order they were pressed.
	const std::vector<int>& Keys() const;
	const std::vector<std::string>& Buttons() const;

private:
	std::vector<int> keys            = {};
	std::vector<std::string> buttons = {};
};

// Serializes one event the same way RecordingHandlers::PostStop's
// include_events=true response does. A recorded MouseMove's host window
// position comes out as 'host_x_abs'/'host_y_abs' (host window pixels
// at record time, for inspection), never as 'x_abs'/'y_abs' (the
// request-body field, guest DOS screen pixels - see dispatch_input_event
// and MOUSEDOS_SetPosition): /input/sequence ignores the host_ fields,
// so a reposted dump cannot warp the cursor with numbers from the wrong
// coordinate space. A move recorded with the mouse not captured also
// has 'x_norm'/'y_norm'. The cursor anchor event is the exception: its
// position is in guest pixels and comes out as 'x_abs'/'y_abs'.
// Exposed for testing.
nlohmann::json EventToJson(const InputEvent& ev);

// What a recording stores for one pointer movement reported by the
// mouse move hook, and how a later movement in the same rendered frame
// is folded into it (summed deltas, latest position and mode).
// Exposed for testing.
InputEvent MakeRecordedMove(const MouseMoveHookEvent& move, double t_ms,
                            uint64_t frame);
void MergeRecordedMove(InputEvent& recorded, const MouseMoveHookEvent& move,
                       double t_ms);

// The event a recording puts ahead of its first mouse event: a warp of
// the INT 33h cursor to where it was at that moment. Relative movement
// only replays onto the same guest pixels if it starts from the same
// place. Exposed for testing.
InputEvent MakeCursorAnchorEvent(const MouseDosPosition& position, double t_ms,
                                 uint64_t frame);

// Upper bound for an event's position on the replay timeline ('t',
// 'delay_ms' after accumulation, and 'cps'-derived timing). A sanity
// limit: no legitimate automation sequence needs a longer timeline, and
// a finite bound keeps the timing arithmetic well away from the edges
// of a double. It is not what keeps PIC_AddEvent's delay in range; a
// delay this long would overflow the PIC's cycle arithmetic at any
// cycles setting above about 24. SplitPicDelay takes care of that.
inline constexpr double MaxEventTimeMs = 24.0 * 60 * 60 * 1000; // 24 hours

// The PIC-timed engine waits for an event in hops of at most
// PicMaxEventDelayMs (hardware/pic.h), the longest delay PIC_AddEvent
// can take at every cycles setting. `now_ms` is the hop to schedule
// now, `later_ms` what is left to wait once it has passed (0 if the
// delay fits one hop). A negative or non-finite delay is taken as 0.
// Exposed for testing.
struct PicDelayHop {
	double now_ms   = 0;
	double later_ms = 0;
};
PicDelayHop SplitPicDelay(double delay_ms);

// Generous upper bound for a frame-relative event's target frame (a
// billion frames is months of continuous playback at any real frame
// rate). Guards against the same class of "hangs the replay state
// forever" input as MaxEventTimeMs, for the frame-based scheduler.
inline constexpr uint64_t MaxEventFrame = 1'000'000'000;

// A cps near zero makes ExpandTextToEvents' step_ms (1000/cps) huge:
// accumulated across up to MaxTypedTextChars characters, that runs past
// the timeline bound MaxEventTimeMs sets for 't' and 'delay_ms'.
// MinTypingCps is already an unrealistically slow "one keystroke every
// 10 seconds"; MaxTypedTextChars characters at that rate stays
// comfortably under MaxEventTimeMs.
inline constexpr double MinTypingCps = 0.1;
inline constexpr double MaxTypingCps = 1000.0;

// Max events in one /api/v1/input/sequence body, and max characters in
// one /api/v1/input/type body. Also the cap on a single recording's
// rec_buffer (see InputRecording::OnKeyEvent et al.): the same limit
// either way, since a recording that couldn't fit in one /input/sequence
// body couldn't be replayed by it either.
inline constexpr size_t MaxInputEvents    = 32000;
inline constexpr size_t MaxTypedTextChars = 4096;

// Named recording store limits. MaxRecordingNameLength matches
// Lua::ScriptValidator::ValidateParams' rule for script names -
// [A-Za-z0-9_-], <=64 chars - the same "safe as a filename or map key"
// bar. MaxStoredRecordings bounds worst-case memory: each recording can
// hold up to MaxInputEvents events, so the store's ceiling is deliberately
// modest (roughly the same order of magnitude as SnapshotRegistry's
// 32 MB total-bytes cap, in spirit if not in exact accounting).
inline constexpr size_t MaxRecordingNameLength = 64;
inline constexpr size_t MaxStoredRecordings    = 20;

// A key event that can't dispatch (keyboard buffer full) retries every
// backpressure_retry_ms (PIC engine) or every frame (frame engine)
// indefinitely - correct for a guest that's briefly slow to drain its
// buffer, but a guest that never will (hung, crashed, or never reading
// input) would otherwise wedge the chain forever and leave every later
// POST /input/sequence refused with 409. Once the *same* front event has
// been stuck this long, the chain self-aborts rather than waiting
// indefinitely. Counted in emulated time: a pause or a debugger stop
// while the event waits is not the guest failing to read. Deliberately not tied
// to "time since the last dispatch" in general: a legitimate sequence can have
// long, intentional gaps between events (e.g. a 10s wait for a menu to load),
// and those must never be mistaken for a stall.
inline constexpr double ReplayStallThresholdMs = 5000.0;

// How far past its due time (emulated ms) the PIC-timed chain's handler
// may be before the chain is taken for dead. The handler normally runs
// within the tick it was scheduled for. The chain already aborts on the
// spot when PIC_AddEvent reports a full queue, so this only catches an
// event that went missing some other way.
inline constexpr double PicLostEventGraceMs = 250.0;

// Position of `current_frame` on a frame-timed chain's own timeline, or
// nullopt before the chain's first dispatch opportunity. GFX_EndUpdate
// bumps the frame counter before it calls ReplayDispatchFrame, so the
// first call after arming already sees armed_at_frame + 1: that call is
// frame 0, not frame 1. Recording counts the same way (an event stamped
// frame n saw n frames end since the recording started), so an event
// recorded n frames after the first replays n frames after the first.
// Exposed for testing.
std::optional<uint64_t> ReplayRelativeFrame(uint64_t armed_at_frame,
                                            uint64_t current_frame);

// Bound for a mouse_move's x_rel/y_rel and a mouse_wheel's delta. The
// INT 33h mickey counters are 16 bit, nothing useful lies beyond.
// Rejects NaN and infinities too. Exposed for testing.
inline constexpr double MaxMouseDelta = 32767.0;
bool IsValidMouseDelta(double delta);

// The keys /input/sequence takes and a recording dump names: "KBD_a",
// "KBD_enter" and so on, mapped to their KBD_KEYS value and back.
// KBD_NONE has no name here. It is not a key, and KEYBOARD_AddKey ends
// the emulator when handed it, so nothing that takes a key name may let
// it through and nothing that prints one may print it.
// Exposed for testing.
std::optional<int> KeyFromName(std::string_view name);
std::optional<std::string> KeyName(int key);

// True for the KBD_KEYS values KEYBOARD_AddKey has a scancode for, which
// is all of them but KBD_NONE. Exposed for testing.
bool IsInjectableKey(int key);

// Bounds for an event's position on the replay timeline and a
// frame-relative event's target frame, see MaxEventTimeMs and
// MaxEventFrame. Rejects NaN too. Exposed for testing.
bool IsValidEventTimeMs(double t_ms);
bool IsValidEventFrame(int64_t frame);

// Typing rate bounds for InputTypeCommand::Post's 'cps'. A rate near
// zero derives event timing far past IsValidEventTimeMs' bound just as
// surely as an out-of-range 't' or 'delay_ms' does. Exposed for testing.
bool IsValidTypingCps(double cps);

// Upper bound for a mouse coordinate: POST /api/v1/input/mouse's 'x'/'y',
// and a mouse_move event's 'x_abs'/'y_abs' when explicitly given. Matches
// uint16_t's range, which MOUSEDOS_SetPosition further clamps to the
// driver's live min/max - this only rejects what get<uint16_t>() would
// otherwise silently wrap (negative, or above this) before that clamp
// ever sees it.
inline constexpr int64_t MaxMouseCoordinate = 65535;

// Exposed for testing.
bool IsValidMouseCoordinate(int64_t value);

// A mouse_move event's 'x_norm'/'y_norm': finite and within 0.0 to 1.0.
// Exposed for testing.
bool IsValidNormalizedPosition(double value);

// A frame-timed sequence needs a frame on every event. One that has it
// on only some would get frame 0 for the rest, and those would fire
// right behind their predecessor whatever their 't' says. True if
// `with_frame` of `total` events is all of them or none.
// Exposed for testing.
bool IsConsistentFrameTiming(size_t with_frame, size_t total);

// The same bound, applied to a JSON number's raw double value before
// it's ever narrowed to an integer type: rejects non-finite (NaN/Inf)
// and genuinely fractional (100.5) values in addition to
// IsValidMouseCoordinate's own range, and does so without risking
// undefined behaviour from casting an out-of-range-but-finite double
// straight to int64_t. This is the check that actually runs on every
// POST /api/v1/input/mouse and mouse_move x_abs/y_abs request (see
// parse_mouse_coordinate in input.cpp) - IsValidMouseCoordinate alone
// is exposed for testing its own bound in isolation. Exposed for
// testing.
bool IsValidMouseCoordinateDouble(double raw);

class InputSequenceCommand : public Command {
public:
	InputSequenceCommand(std::vector<InputEvent> events, bool has_frame_data);
	void Execute() override;
	static void Post(const httplib::Request& req, httplib::Response& res);

	// The chain's timer event could not be queued (PIC event queue
	// full). Nothing was scheduled; `error` is set as well.
	bool schedule_failed = false;

private:
	void ExecuteFrameBased();
	void ExecutePicBased();

	std::vector<InputEvent> events = {};
	bool has_frame_data            = false;
};

// Expand text into timed key press/release events on the US layout,
// paced at `cps` characters per second. Shifted characters wrap the
// base key in a shift down/up pair. Exposed for testing.
std::vector<InputEvent> ExpandTextToEvents(std::string_view text, double cps);

class InputTypeCommand : public Command {
public:
	InputTypeCommand(std::vector<InputEvent> events)
	        : events(std::move(events))
	{}
	void Execute() override;
	static void Post(const httplib::Request& req, httplib::Response& res);

	// See InputSequenceCommand::schedule_failed.
	bool schedule_failed = false;

private:
	std::vector<InputEvent> events = {};
};

class StartRecordingCommand : public Command {
public:
	void Execute() override;

	// False if a recording was already running; it is left untouched.
	bool started = false;
};

// InputRecording::Pause/Stop must run on the emulation thread: Stop
// touches OsdManager (no mutex, read by Render on the emulation thread),
// so calling it directly from the httplib worker thread is a data race.
class PauseRecordingCommand : public Command {
public:
	void Execute() override;

	bool was_recording = false;
	bool is_paused     = false;
};

class StopRecordingCommand : public Command {
public:
	void Execute() override;

	bool was_recording             = false;
	std::vector<InputEvent> events = {};
	// Whether MaxInputEvents was hit and further events were dropped
	// during this recording (see RecordingHandlers::PostStop).
	bool truncated = false;
};

namespace InputRecording {
// False, and nothing changes, if a recording is already running.
bool StartOnEmulationThread();
void Pause();
bool Stop(std::vector<InputEvent>& out_events, bool& out_truncated);
bool IsRecording();
bool IsPaused();
size_t EventCount();
double DurationMs();
bool IsTruncated();

// The On* functions run on the emulation thread, from the input hooks.
void OnKeyEvent(int key, bool pressed);
void OnMouseMove(const MouseMoveHookEvent& move);
void OnMouseButton(const std::string& button, bool pressed);
void OnMouseWheel(float delta);

void InstallHooks();
} // namespace InputRecording

struct RecordingHandlers {
	static void PostStart(const httplib::Request&, httplib::Response& res);
	static void PostPause(const httplib::Request&, httplib::Response& res);
	static void PostStop(const httplib::Request& req, httplib::Response& res);
	static void GetStatus(const httplib::Request&, httplib::Response& res);
};

// Process-lifetime, in-memory named recording store - zero filesystem
// surface. Populated only from RecordingHandlers::PostStop (after a
// StopRecordingCommand has already completed) and read from
// InputSequenceCommand::Post (resolving a {"recording":"<name>"} body
// into an already-validated event vector before the Command is even
// constructed). Every function here is web-thread-only: the emulation
// thread never touches this store.
namespace RecordingStore {
// <=MaxRecordingNameLength chars, [A-Za-z0-9_-] - same rule as
// Lua::ScriptValidator::ValidateParams uses for script names.
bool IsValidName(const std::string& name);

// False only if `name` doesn't already exist and the store is at
// MaxStoredRecordings capacity - callers should check this before
// stopping a recording they intend to name, so a full store fails the
// request up front rather than after the recording has already ended.
bool HasRoom(const std::string& name);

// Saves (or overwrites) a named recording. False, and nothing is stored,
// if `name` is new and the store is at MaxStoredRecordings.
bool Save(const std::string& name, std::vector<InputEvent> events,
          bool truncated, double duration_ms);

struct Entry {
	size_t event_count = 0;
	double duration_ms = 0;
	bool truncated     = false;
};

// Metadata for every stored recording, name paired with its Entry.
std::vector<std::pair<std::string, Entry>> List();

// A copy of the stored events for `name`, or nullopt if no recording
// by that name exists. A copy, not a move: a named recording is meant
// to be replayed repeatedly, so resolving it must never consume or
// invalidate the stored original.
std::optional<std::vector<InputEvent>> Get(const std::string& name);

// True if a recording named `name` existed and was removed.
bool Delete(const std::string& name);
} // namespace RecordingStore

struct RecordingStoreHandlers {
	static void GetList(const httplib::Request&, httplib::Response& res);
	static void Delete(const httplib::Request& req, httplib::Response& res);
};

void ReplayDispatchFrame(uint64_t current_frame);

// Snapshot for GET /api/v1/input/replay/status. `engine` is "pic",
// "frame", "mixed" (both chains happen to be active at once - two
// separate POST /input/sequence calls, one with frame data and one
// without, can each start their own chain independently; rare, but not
// prevented), or "none" (no replay has run yet this session). A
// finished or self-aborted chain keeps reporting its final
// total/dispatched/elapsed_ms/drift_ms rather than zeroing them out -
// checking status right after a replay ends (or a stall aborts it) is
// the normal sequence.
//
// held_keys/held_buttons name what sequences have pressed and not
// released: by a chain still running, or left down on purpose by one
// that finished (a lone press is how a client holds a key). A release
// from any source takes the entry out again.
struct ReplayStatus {
	bool active            = false;
	std::string engine     = "none";
	size_t total           = 0;
	size_t dispatched      = 0;
	double elapsed_ms      = 0;
	double drift_ms        = 0;
	uint64_t current_frame = 0;

	std::vector<std::string> held_keys    = {};
	std::vector<std::string> held_buttons = {};
};

namespace InputReplay {
// True while either the PIC-timed or frame-timed replay chain still has
// events left to dispatch. Safe to call from any thread - locks the
// same mutexes the dispatch paths already use.
bool IsActive();

// Safe to call from any thread, same as IsActive() - reads emulation
// state through the same mutexes the dispatch paths use, the same
// precedent GET /api/v1/status already sets for GFX_GetRenderedFrameCount:
// a Bridge Command here would block or time out in exactly the stalled
// case this is meant to report.
ReplayStatus GetStatus();
} // namespace InputReplay

// DELETE /api/v1/input/replay: drain both chains, release the keys and
// mouse buttons they still hold down and the ones finished sequences
// left down, cancel any pending PIC
// event for the PIC-timed one (PIC_RemoveEvents must run on the
// emulation thread - pic_input_handler already takes pending_mutex
// there, so this is not a new lock-ordering risk), and clear the
// titlebar/OSD replay flags regardless of which chain (if either) was
// actually active.
class ReplayCancelCommand : public Command {
public:
	void Execute() override;
	static void Delete(const httplib::Request& req, httplib::Response& res);

	bool cancelled_pic   = false;
	bool cancelled_frame = false;

	// Names of what was let go, see ReplayStatus.
	std::vector<std::string> released_keys    = {};
	std::vector<std::string> released_buttons = {};
};

struct ReplayHandlers {
	static void GetStatus(const httplib::Request&, httplib::Response& res);
};

// GET /api/v1/input/mouse: the built-in INT 33h driver's own idea of
// where the cursor is and which buttons are down, read directly from
// its state segment - a Bridge Command since that's live guest memory.
// driver_started is false (x/y/buttons all defaulted) for a guest that
// never installed the driver, one talking to the PS/2 or serial mouse
// directly instead (Windows 3.x, some protected-mode games), or one
// currently running Windows 3.x in 386 Enhanced mode (see
// MOUSEDOS_GetPosition/is_position_accessible - touching the driver's
// state from this route is unsafe there regardless of whether it was
// started) - reported honestly rather than faked, since none of those
// guests have a readable position here.
class MouseGetPositionCommand : public Command {
public:
	void Execute() override;
	static void Get(const httplib::Request&, httplib::Response& res);

	bool driver_started = false;
	uint16_t x          = 0;
	uint16_t y          = 0;
	bool button_left    = false;
	bool button_right   = false;
	bool button_middle  = false;
};

// POST /api/v1/input/mouse {x, y}: warps the INT 33h driver's cursor to
// an exact guest pixel position (clamped to the driver's current
// min/max range, then floored to its position granularity - a multiple
// of a few pixels in most video modes, independent of any clamping -
// see get_pos_x/get_pos_y) and reports a mouse-moved event so a
// registered guest callback fires with the new position. error is set
// (surfaced as 409) if the driver was never started, or the guest is
// currently running Windows 3.x in 386 Enhanced mode - see
// MouseGetPositionCommand's driver_started.
class MouseSetPositionCommand : public Command {
public:
	MouseSetPositionCommand(const uint16_t x, const uint16_t y) : x(x), y(y)
	{}
	void Execute() override;
	static void Post(const httplib::Request& req, httplib::Response& res);

	uint16_t x         = 0;
	uint16_t y         = 0;
	uint16_t applied_x = 0;
	uint16_t applied_y = 0;
};

} // namespace Webserver

#endif // DOSBOX_WEBSERVER_INPUT_H
