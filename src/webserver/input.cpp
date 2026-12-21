// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "input.h"
#include "bridge.h"
#include "private/json_int.h"
#include "webserver.h"

#include "gui/osd/osd.h"
#include "gui/private/common.h"
#include "gui/titlebar.h"
#include "hardware/input/keyboard.h" // KBD_KEYS, KEYBOARD_AddKey, keyboard_input_hook
#include "hardware/input/mouse.h" // MOUSE_Event*, mouse_*_hook
#include "hardware/pic.h"
#include "lua/text_input.h"
#include "utils/string_utils.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <limits>

#include "libs/json/json.h"

#include <mutex>
#include <optional>
#include <queue>
#include <stdexcept>
#include <string_view>
#include <unordered_map>

using json = nlohmann::json;

namespace Webserver {

bool IsValidEventTimeMs(const double t_ms)
{
	return t_ms >= 0 && t_ms <= MaxEventTimeMs;
}

PicDelayHop SplitPicDelay(const double delay_ms)
{
	if (!(delay_ms > 0.0) || !std::isfinite(delay_ms)) {
		return {};
	}
	PicDelayHop hop = {};
	hop.now_ms      = std::min(delay_ms, PicMaxEventDelayMs);
	hop.later_ms    = delay_ms - hop.now_ms;
	return hop;
}

bool IsValidNormalizedPosition(const double value)
{
	return std::isfinite(value) && value >= 0.0 && value <= 1.0;
}

bool IsConsistentFrameTiming(const size_t with_frame, const size_t total)
{
	return with_frame == 0 || with_frame == total;
}

bool IsValidEventFrame(const int64_t frame)
{
	return frame >= 0 && static_cast<uint64_t>(frame) <= MaxEventFrame;
}

bool IsValidTypingCps(const double cps)
{
	return cps >= MinTypingCps && cps <= MaxTypingCps;
}

bool IsValidMouseCoordinate(const int64_t value)
{
	return value >= 0 && value <= MaxMouseCoordinate;
}

bool IsValidMouseCoordinateDouble(const double raw)
{
	if (!std::isfinite(raw) || raw != std::floor(raw)) {
		return false;
	}
	// Bounded against a generic, always-narrowing-safe limit before
	// ever casting to int64_t - a huge-but-finite value (say 1e300)
	// would be undefined behaviour to cast directly, and this bound is
	// nowhere near tight enough on its own (IsValidMouseCoordinate's
	// 0..MaxMouseCoordinate is what actually matters) so the real
	// bounds check is still delegated below.
	if (raw < 0.0 ||
	    raw > static_cast<double>(std::numeric_limits<int32_t>::max())) {
		return false;
	}
	return IsValidMouseCoordinate(static_cast<int64_t>(raw));
}

// nlohmann's get<uint16_t>() silently wraps a negative or an
// over-65535 JSON number rather than rejecting it - confirmed directly,
// not assumed - so the value is range- and integrality-checked
// explicitly first via IsValidMouseCoordinateDouble. Accepts an
// integral JSON float (e.g. 100.0, which a recorded event's dumped
// host_x_abs/host_y_abs - or an agent's own width/2-style arithmetic -
// is just as likely to produce as a bare integer literal); a genuinely
// fractional value (100.5) is rejected, same as an out-of-range one.
// On failure, writes the 400 response itself and returns false.
static bool parse_mouse_coordinate(const json& value, const std::string& field_name,
                                   httplib::Response& res, uint16_t& out)
{
	if (!value.is_number() ||
	    !IsValidMouseCoordinateDouble(value.get<double>())) {
		res.status = 400;
		json err;
		err["error"] = "'" + field_name + "' must be an integer 0.." +
		               std::to_string(MaxMouseCoordinate);
		send_json(res, err);
		return false;
	}
	out = static_cast<uint16_t>(value.get<double>());
	return true;
}

// A relative mouse or wheel delta. nlohmann's get<float>() narrows
// whatever the body holds, and a double outside float's range is
// undefined behaviour to convert, so the value is checked as a double
// first. On failure writes the 400 response itself and returns false.
static bool parse_mouse_delta(const json& event, const std::string& field_name,
                              httplib::Response& res, float& out)
{
	if (!event.contains(field_name)) {
		out = 0.0f;
		return true;
	}
	const auto& value = event[field_name];
	if (!value.is_number() || !IsValidMouseDelta(value.get<double>())) {
		res.status = 400;
		json err;
		err["error"] = "'" + field_name + "' must be a number between -" +
		               std::to_string(static_cast<int>(MaxMouseDelta)) +
		               " and " +
		               std::to_string(static_cast<int>(MaxMouseDelta));
		send_json(res, err);
		return false;
	}
	out = static_cast<float>(value.get<double>());
	return true;
}

// Every key the keyboard can send. KBD_NONE is not one of them: it has
// no scancode, and KEYBOARD_AddKey ends the emulator when asked for it
// (E_Exit in KEYBOARD_GetScanCode1).
// An event's 'frame': a JSON integer in range or a 400. get<int64_t>()
// would cut 2.7 down to 2, and converting 1e30 is undefined behaviour.
// On failure writes the 400 response itself and returns false.
static bool parse_event_frame(const json& value, httplib::Response& res, uint64_t& out)
{
	try {
		out = static_cast<uint64_t>(JsonIntInRange(
		        value, "'frame'", 0, static_cast<int64_t>(MaxEventFrame)));
		return true;
	} catch (const std::invalid_argument& e) {
		res.status = 400;
		json err;
		err["error"] = e.what();
		send_json(res, err);
		return false;
	}
}

static const std::unordered_map<std::string, KBD_KEYS> key_name_map = {
        {           "KBD_1",            KBD_1},
        {           "KBD_2",            KBD_2},
        {           "KBD_3",            KBD_3},
        {           "KBD_4",            KBD_4},
        {           "KBD_5",            KBD_5},
        {           "KBD_6",            KBD_6},
        {           "KBD_7",            KBD_7},
        {           "KBD_8",            KBD_8},
        {           "KBD_9",            KBD_9},
        {           "KBD_0",            KBD_0},
        {           "KBD_q",            KBD_q},
        {           "KBD_w",            KBD_w},
        {           "KBD_e",            KBD_e},
        {           "KBD_r",            KBD_r},
        {           "KBD_t",            KBD_t},
        {           "KBD_y",            KBD_y},
        {           "KBD_u",            KBD_u},
        {           "KBD_i",            KBD_i},
        {           "KBD_o",            KBD_o},
        {           "KBD_p",            KBD_p},
        {           "KBD_a",            KBD_a},
        {           "KBD_s",            KBD_s},
        {           "KBD_d",            KBD_d},
        {           "KBD_f",            KBD_f},
        {           "KBD_g",            KBD_g},
        {           "KBD_h",            KBD_h},
        {           "KBD_j",            KBD_j},
        {           "KBD_k",            KBD_k},
        {           "KBD_l",            KBD_l},
        {           "KBD_z",            KBD_z},
        {           "KBD_x",            KBD_x},
        {           "KBD_c",            KBD_c},
        {           "KBD_v",            KBD_v},
        {           "KBD_b",            KBD_b},
        {           "KBD_n",            KBD_n},
        {           "KBD_m",            KBD_m},
        {          "KBD_f1",           KBD_f1},
        {          "KBD_f2",           KBD_f2},
        {          "KBD_f3",           KBD_f3},
        {          "KBD_f4",           KBD_f4},
        {          "KBD_f5",           KBD_f5},
        {          "KBD_f6",           KBD_f6},
        {          "KBD_f7",           KBD_f7},
        {          "KBD_f8",           KBD_f8},
        {          "KBD_f9",           KBD_f9},
        {         "KBD_f10",          KBD_f10},
        {         "KBD_f11",          KBD_f11},
        {         "KBD_f12",          KBD_f12},
        {         "KBD_esc",          KBD_esc},
        {         "KBD_tab",          KBD_tab},
        {   "KBD_backspace",    KBD_backspace},
        {       "KBD_enter",        KBD_enter},
        {       "KBD_space",        KBD_space},
        {     "KBD_leftalt",      KBD_leftalt},
        {    "KBD_rightalt",     KBD_rightalt},
        {    "KBD_leftctrl",     KBD_leftctrl},
        {   "KBD_rightctrl",    KBD_rightctrl},
        {     "KBD_leftgui",      KBD_leftgui},
        {    "KBD_rightgui",     KBD_rightgui},
        {   "KBD_leftshift",    KBD_leftshift},
        {  "KBD_rightshift",   KBD_rightshift},
        {    "KBD_capslock",     KBD_capslock},
        {  "KBD_scrolllock",   KBD_scrolllock},
        {     "KBD_numlock",      KBD_numlock},
        {       "KBD_grave",        KBD_grave},
        {       "KBD_minus",        KBD_minus},
        {      "KBD_equals",       KBD_equals},
        {   "KBD_backslash",    KBD_backslash},
        { "KBD_leftbracket",  KBD_leftbracket},
        {"KBD_rightbracket", KBD_rightbracket},
        {   "KBD_semicolon",    KBD_semicolon},
        {       "KBD_quote",        KBD_quote},
        {      "KBD_oem102",       KBD_oem102},
        {      "KBD_period",       KBD_period},
        {       "KBD_comma",        KBD_comma},
        {       "KBD_slash",        KBD_slash},
        {       "KBD_abnt1",        KBD_abnt1},
        { "KBD_printscreen",  KBD_printscreen},
        {       "KBD_pause",        KBD_pause},
        {      "KBD_insert",       KBD_insert},
        {        "KBD_home",         KBD_home},
        {      "KBD_pageup",       KBD_pageup},
        {      "KBD_delete",       KBD_delete},
        {         "KBD_end",          KBD_end},
        {    "KBD_pagedown",     KBD_pagedown},
        {        "KBD_left",         KBD_left},
        {          "KBD_up",           KBD_up},
        {        "KBD_down",         KBD_down},
        {       "KBD_right",        KBD_right},
        {         "KBD_kp1",          KBD_kp1},
        {         "KBD_kp2",          KBD_kp2},
        {         "KBD_kp3",          KBD_kp3},
        {         "KBD_kp4",          KBD_kp4},
        {         "KBD_kp5",          KBD_kp5},
        {         "KBD_kp6",          KBD_kp6},
        {         "KBD_kp7",          KBD_kp7},
        {         "KBD_kp8",          KBD_kp8},
        {         "KBD_kp9",          KBD_kp9},
        {         "KBD_kp0",          KBD_kp0},
        {    "KBD_kpdivide",     KBD_kpdivide},
        {  "KBD_kpmultiply",   KBD_kpmultiply},
        {     "KBD_kpminus",      KBD_kpminus},
        {      "KBD_kpplus",       KBD_kpplus},
        {     "KBD_kpenter",      KBD_kpenter},
        {    "KBD_kpperiod",     KBD_kpperiod},
};

static const std::unordered_map<std::string, MouseButtonId> button_name_map = {
        {  "left",   MouseButtonId::Left},
        { "right",  MouseButtonId::Right},
        {"middle", MouseButtonId::Middle},
};

static std::mutex pending_mutex;
static std::queue<InputEvent> pending_events;
static bool in_replay_dispatch = false;

void HeldInputs::Track(const InputEvent& ev)
{
	const auto update = [&ev](auto& held, const auto& id) {
		const auto it = std::find(held.begin(), held.end(), id);
		if (ev.pressed && it == held.end()) {
			held.push_back(id);
		} else if (!ev.pressed && it != held.end()) {
			held.erase(it);
		}
	};

	if (ev.type == InputEvent::Type::Key) {
		update(keys, ev.key);
	} else if (ev.type == InputEvent::Type::MouseButton) {
		update(buttons, ev.button);
	}
}

std::vector<InputEvent> HeldInputs::TakeReleaseEvents()
{
	std::vector<InputEvent> releases;
	releases.reserve(keys.size() + buttons.size());

	for (auto it = keys.rbegin(); it != keys.rend(); ++it) {
		InputEvent ev;
		ev.type    = InputEvent::Type::Key;
		ev.key     = *it;
		ev.pressed = false;
		releases.push_back(std::move(ev));
	}
	for (auto it = buttons.rbegin(); it != buttons.rend(); ++it) {
		InputEvent ev;
		ev.type    = InputEvent::Type::MouseButton;
		ev.button  = *it;
		ev.pressed = false;
		releases.push_back(std::move(ev));
	}

	Clear();
	return releases;
}

bool HeldInputs::Empty() const
{
	return keys.empty() && buttons.empty();
}

void HeldInputs::Clear()
{
	keys.clear();
	buttons.clear();
}

void HeldInputs::Absorb(HeldInputs& other)
{
	const auto append_new = [](auto& held, const auto& more) {
		for (const auto& id : more) {
			if (std::find(held.begin(), held.end(), id) == held.end()) {
				held.push_back(id);
			}
		}
	};
	append_new(keys, other.keys);
	append_new(buttons, other.buttons);
	other.Clear();
}

const std::vector<int>& HeldInputs::Keys() const
{
	return keys;
}

const std::vector<std::string>& HeldInputs::Buttons() const
{
	return buttons;
}

std::optional<uint64_t> ReplayRelativeFrame(const uint64_t armed_at_frame,
                                            const uint64_t current_frame)
{
	if (current_frame <= armed_at_frame) {
		return std::nullopt;
	}
	return current_frame - armed_at_frame - 1;
}

bool IsValidMouseDelta(const double delta)
{
	return std::isfinite(delta) && std::abs(delta) <= MaxMouseDelta;
}

bool IsInjectableKey(const int key)
{
	return key > static_cast<int>(KBD_NONE) && key < static_cast<int>(KBD_LAST);
}

std::optional<int> KeyFromName(const std::string_view name)
{
	const auto it = key_name_map.find(std::string(name));
	if (it == key_name_map.end()) {
		return std::nullopt;
	}
	return static_cast<int>(it->second);
}

static void inject_input_event(const InputEvent& ev)
{
	in_replay_dispatch = true;

	switch (ev.type) {
	case InputEvent::Type::Key:
		// Every way in checks the key already. Checked here as well
		// because a miss is not a lost keystroke but the end of the
		// emulator.
		if (IsInjectableKey(ev.key)) {
			KEYBOARD_AddKey(static_cast<KBD_KEYS>(ev.key), ev.pressed);
		}
		break;
	case InputEvent::Type::MouseMove:
		if (ev.has_abs) {
			// Guest pixel coordinates, warped directly through the
			// DOS driver's own state - MOUSE_InjectMoved has no
			// absolute-position path that lands on an exact guest
			// pixel (see MOUSEDOS_SetPosition's comment). Any
			// x_rel/ y_rel on the same event is intentionally
			// dropped: a hand-authored event asking for both is
			// ambiguous, and the closed-loop absolute jump is what
			// the caller most likely wants.
			MOUSEDOS_SetPosition(static_cast<uint16_t>(ev.x_abs),
			                     static_cast<uint16_t>(ev.y_abs));
		} else if (ev.has_norm) {
			// Recorded with the mouse not captured: the INT 33h
			// driver placed its cursor from the pointer position
			// then, and has to again. The deltas still go along
			// for the mickey counters.
			MOUSE_InjectMovedAbsolute(ev.x_rel, ev.y_rel, ev.x_norm, ev.y_norm);
		} else {
			MOUSE_InjectMoved(ev.x_rel, ev.y_rel);
		}
		break;
	case InputEvent::Type::MouseButton: {
		auto it = button_name_map.find(ev.button);
		if (it != button_name_map.end()) {
			MOUSE_InjectButton(it->second, ev.pressed);
		}
		break;
	}
	case InputEvent::Type::MouseWheel:
		MOUSE_InjectWheel(ev.wheel_delta);
		break;
	}

	in_replay_dispatch = false;
}

// What sequences that ran to their end left pressed, on purpose: a lone
// press is how a client holds a key across requests. Kept so that status
// can show it and DELETE /input/replay can let go of it. Shared by both
// engines, so it has its own mutex; always the innermost lock, like
// last_engine_mutex.
static std::mutex left_held_mutex;
static HeldInputs left_held;

// A release, whoever sent it, ends a hold a finished sequence left.
static void forget_left_held(const InputEvent& release)
{
	std::lock_guard<std::mutex> lock(left_held_mutex);
	left_held.Track(release);
}

static void dispatch_input_event(const InputEvent& ev, HeldInputs& held)
{
	if (ev.type == InputEvent::Type::Key && !IsInjectableKey(ev.key)) {
		LOG_WARNING("REPLAY: dropped an event for key %d, which is no key",
		            ev.key);
		return;
	}
	inject_input_event(ev);
	held.Track(ev);
	if (!ev.pressed) {
		forget_left_held(ev);
	}
}

// Hands what a chain that ran to its end still holds over to left_held.
// Caller holds the chain's mutex.
static void keep_held_after_completion(HeldInputs& held)
{
	std::lock_guard<std::mutex> lock(left_held_mutex);
	left_held.Absorb(held);
}

// Lets go of what a chain that is being cut short still holds down. Its
// queued releases are gone, and a key left down keeps auto-repeating in
// the guest. The key-up bypasses the buffer-space check on purpose: with
// a full buffer the break code is lost, but KEYBOARD_AddKey still stops
// the typematic repeat. Returns what it released. Emulation thread only.
static std::vector<InputEvent> release_held(HeldInputs& held)
{
	auto releases = held.TakeReleaseEvents();
	for (const auto& ev : releases) {
		inject_input_event(ev);
		forget_left_held(ev);
	}
	return releases;
}

static size_t pending_total       = 0;
static size_t pending_dispatched  = 0;
static double replay_start_pic_ms = 0;
static std::chrono::steady_clock::time_point replay_start_wall;

// Wall elapsed/drift as of the last dispatched event - kept after the
// chain empties or self-aborts so a status check right after still
// reports the finished run's numbers instead of zero. While the chain
// is active, InputReplay::GetStatus() computes elapsed live instead
// (more accurate between dispatches); drift only has meaning at a
// dispatch, so it's always read from here.
static double pending_elapsed_ms = 0;
static double pending_drift_ms   = 0;

// Emulated time (PIC_FullIndex) at which the front event first hit
// keyboard backpressure, reset the moment it (or a different front
// event) doesn't. See ReplayStallThresholdMs.
static std::optional<double> pending_backpressure_since_ms;

// Emulated time the scheduled pic_input_handler call is due, which is
// what check_pic_chain_alive() goes by.
static double pending_next_due_ms = 0;

// What is left to wait for the front event once the scheduled hop has
// passed, see SplitPicDelay.
static double pending_wait_left_ms = 0;

// Guarded by pending_mutex.
static HeldInputs pending_held;

static std::mutex frame_replay_mutex;
static std::queue<InputEvent> frame_pending_events;
static bool frame_replay_active        = false;
static uint64_t frame_replay_armed_at  = 0;
static size_t frame_pending_total      = 0;
static size_t frame_pending_dispatched = 0;
static std::chrono::steady_clock::time_point frame_replay_start_wall;
static double frame_replay_first_t_ms = 0;

static double frame_elapsed_ms = 0;
static double frame_drift_ms   = 0;
static std::optional<double> frame_backpressure_since_ms;

// Guarded by frame_replay_mutex.
static HeldInputs frame_held;

// A release that did not come from a chain: the real keyboard or mouse,
// or a Lua script. The guest has seen the key go up, so no set may go on
// listing it as held, a running chain's included. Otherwise status keeps
// showing it and a cancel sends a second release.
//
// Emulation thread, from the input hooks. Those return early while a
// chain dispatches (in_replay_dispatch), so none of the three mutexes is
// held on the way in. One at a time, as everywhere but GetStatus.
static void forget_held_everywhere(const InputEvent& release)
{
	{
		std::lock_guard<std::mutex> lock(pending_mutex);
		pending_held.Track(release);
	}
	{
		std::lock_guard<std::mutex> lock(frame_replay_mutex);
		frame_held.Track(release);
	}
	forget_left_held(release);
}

// Which engine most recently had *any* state-changing event - armed a
// chain, dispatched, finished, stalled-out, or was cancelled - read
// only once neither chain is active, to attribute a finished/aborted
// run's stats to the right one instead of reporting all-zero, and to
// prefer whichever engine's status is actually fresh over one that
// happened to start first but already finished. Its own small mutex:
// touched from both engines' code paths (each already under a
// different lock) and from GetStatus(), so it can't safely piggyback
// on pending_mutex or frame_replay_mutex without entangling their lock
// ordering. Callers must already hold pending_mutex or
// frame_replay_mutex before calling this - never the reverse - so
// last_engine_mutex is always the innermost lock.
static std::mutex last_engine_mutex;
static std::string last_engine = "none";

static void mark_last_engine(const char* engine)
{
	std::lock_guard<std::mutex> lock(last_engine_mutex);
	last_engine = engine;
}

static constexpr double backpressure_retry_ms = 1.0;

static void pic_input_handler(uint32_t);

// False if the PIC event queue is full: the handler will not run, and
// the caller has to end the chain.
[[nodiscard]] static bool schedule_pic_handler(const double delay_ms)
{
	const auto hop = SplitPicDelay(delay_ms);
	if (!PIC_AddEvent(pic_input_handler, hop.now_ms)) {
		return false;
	}
	pending_wait_left_ms = hop.later_ms;
	pending_next_due_ms  = PIC_FullIndex() + hop.now_ms;
	return true;
}

static constexpr auto PicQueueFullReason = "the PIC event queue is full";

// Caller holds pending_mutex. Emulation thread only.
static void abort_pic_chain(const char* reason)
{
	const auto dropped = pending_events.size();
	std::queue<InputEvent>().swap(pending_events);
	pending_backpressure_since_ms.reset();
	pending_wait_left_ms = 0;
	pending_elapsed_ms = std::chrono::duration<double, std::milli>(
	                             std::chrono::steady_clock::now() - replay_start_wall)
	                             .count();
	release_held(pending_held);
	mark_last_engine("pic");
	TITLEBAR_NotifyApiReplayStatus(false);
	LOG_WARNING(
	        "REPLAY (PIC): chain aborted, %s - %zu event(s) never "
	        "dispatched (%zu/%zu total)",
	        reason,
	        dropped,
	        pending_dispatched,
	        pending_total);
}

// A chain whose handler is overdue in emulated time lost its PIC event:
// nothing would ever call the handler again, and every later POST
// /input/sequence would get 409. A full queue is reported by
// PIC_AddEvent and handled where it happens, so this is the backstop for
// anything else that removes the event. Emulated time does not advance
// while paused or in the debugger, so neither trips this.
static void check_pic_chain_alive()
{
	std::lock_guard<std::mutex> lock(pending_mutex);
	if (pending_events.empty()) {
		return;
	}
	if (PIC_FullIndex() - pending_next_due_ms < PicLostEventGraceMs) {
		return;
	}
	PIC_RemoveEvents(pic_input_handler);
	abort_pic_chain("its timer event was lost");
}

static void pic_input_handler(uint32_t)
{
	std::lock_guard<std::mutex> lock(pending_mutex);
	if (pending_events.empty()) {
		return;
	}

	// The front event is further away than one hop reaches
	if (pending_wait_left_ms > 0.0) {
		if (!schedule_pic_handler(pending_wait_left_ms)) {
			abort_pic_chain(PicQueueFullReason);
		}
		return;
	}

	const auto& ev = pending_events.front();

	// Key events need buffer space. A press/release pair uses two
	// slots. If there's no room, retry after a short delay instead
	// of dispatching into the overflow latch.
	if (ev.type == InputEvent::Type::Key && KEYBOARD_GetBufferFreeSlots() < 2) {
		// Emulated time, so a pause or a debugger stop while the
		// event waits does not count towards the stall.
		const auto now_ms = PIC_FullIndex();
		if (!pending_backpressure_since_ms) {
			pending_backpressure_since_ms = now_ms;
		} else if (now_ms - *pending_backpressure_since_ms >=
		           ReplayStallThresholdMs) {
			abort_pic_chain("stuck waiting for keyboard buffer space");
			return;
		}
		if (!schedule_pic_handler(backpressure_retry_ms)) {
			abort_pic_chain(PicQueueFullReason);
		}
		return;
	}
	pending_backpressure_since_ms.reset();

	auto dispatched_ev = ev;
	pending_events.pop();
	++pending_dispatched;

	const double pic_ms     = PIC_FullIndex() - replay_start_pic_ms;
	const double wall_ms    = std::chrono::duration<double, std::milli>(
	                                  std::chrono::steady_clock::now() -
	                                  replay_start_wall)
	                                  .count();
	const double pic_drift  = pic_ms - dispatched_ev.t_ms;
	const double wall_drift = wall_ms - dispatched_ev.t_ms;

	pending_elapsed_ms = wall_ms;
	pending_drift_ms   = wall_drift;

	if (pending_dispatched % 100 == 0 || pending_dispatched == pending_total) {
		LOG_MSG("REPLAY [%zu/%zu] t=%.1fms pic=%+.2fms wall=%+.2fms (pic-wall=%+.2fms)",
		        pending_dispatched,
		        pending_total,
		        dispatched_ev.t_ms,
		        pic_drift,
		        wall_drift,
		        pic_ms - wall_ms);
	}

	dispatch_input_event(dispatched_ev, pending_held);

	if (!pending_events.empty()) {
		const auto& next = pending_events.front();
		const auto delay = std::max(next.t_ms - dispatched_ev.t_ms, 0.0);
		if (!schedule_pic_handler(delay)) {
			abort_pic_chain(PicQueueFullReason);
		}
	} else {
		// Whatever is still down was left down by the sequence itself
		// (a lone press is how a client holds a key), so it is the
		// client's to release from here on.
		keep_held_after_completion(pending_held);
		mark_last_engine("pic");
		TITLEBAR_NotifyApiReplayStatus(false);
		LOG_MSG("REPLAY chain complete: %zu/%zu events dispatched, pic=%+.2fms wall=%+.2fms",
		        pending_dispatched,
		        pending_total,
		        pic_drift,
		        wall_drift);
	}
}

InputSequenceCommand::InputSequenceCommand(std::vector<InputEvent> events,
                                           bool has_frame_data)
        : events(std::move(events)),
          has_frame_data(has_frame_data)
{}

void InputSequenceCommand::Execute()
{
	if (has_frame_data) {
		ExecuteFrameBased();
	} else {
		ExecutePicBased();
	}
}

void InputSequenceCommand::ExecutePicBased()
{
	std::lock_guard<std::mutex> lock(pending_mutex);

	if (!pending_events.empty()) {
		error = "Replay already in progress";
		return;
	}

	// Nothing to queue (an empty 'events', or text with no character
	// the layout has a key for): the totals, timing and held keys of
	// the chain that ran last are still what status has to report.
	if (events.empty()) {
		return;
	}

	for (auto& ev : events) {
		pending_events.push(ev);
	}
	pending_total      = pending_events.size();
	pending_dispatched = 0;
	// Otherwise a status query landing after arming but before the
	// first dispatch would report a leftover drift figure from
	// whatever chain last dispatched, misattributed to this new one.
	pending_drift_ms = 0;
	pending_backpressure_since_ms.reset();
	pending_wait_left_ms = 0;
	pending_held.Clear();
	LOG_DEBUG("REPLAY (PIC) starting chain: %zu timed events", pending_total);
	if (!pending_events.empty()) {
		replay_start_pic_ms = PIC_FullIndex();
		replay_start_wall   = std::chrono::steady_clock::now();
		if (!schedule_pic_handler(pending_events.front().t_ms)) {
			// Nothing was dispatched and nothing is held; the
			// client gets told instead of a chain that never runs
			std::queue<InputEvent>().swap(pending_events);
			pending_total   = 0;
			schedule_failed = true;
			error           = std::string("Replay not started, ") +
			                  PicQueueFullReason;
			return;
		}
		TITLEBAR_NotifyApiReplayStatus(true);
		mark_last_engine("pic");
	}
}

void InputSequenceCommand::ExecuteFrameBased()
{
	std::lock_guard<std::mutex> lock(frame_replay_mutex);

	if (frame_replay_active) {
		error = "Replay already in progress";
		return;
	}

	// As in ExecutePicBased: a stored recording can be empty.
	if (events.empty()) {
		return;
	}

	/* Normalize frames and timestamps so the earliest event is at frame 0,
	   t=0. The recording stores values relative to recording start, but
	   there's dead time between "start recording" and the first actual
	   input. Stripping that offset makes replay independent of when the API
	   call lands relative to the game boot sequence.

	   The baseline is the event with the smallest frame (its own t_ms
	   travels with it, not computed independently - frame and t_ms are
	   two clocks on the same event, and mixing a baseline frame from one
	   event with a baseline t_ms from another would desync them). This
	   must not skip an event just because its frame/t_ms is already 0:
	   a hand-authored sequence's genuine first event is often exactly
	   frame 0, t 0, and treating that as "not real dead time yet" would
	   pick a later event as the baseline instead, collapsing the whole
	   schedule once every event's value dropped below it. */
	uint64_t frame_base = events.empty() ? 0 : events.front().frame;
	double t_base       = events.empty() ? 0 : events.front().t_ms;
	for (const auto& ev : events) {
		if (ev.frame < frame_base) {
			frame_base = ev.frame;
			t_base     = ev.t_ms;
		}
	}

	for (auto& ev : events) {
		ev.frame = (ev.frame >= frame_base) ? ev.frame - frame_base : 0;
		ev.t_ms  = (ev.t_ms >= t_base) ? ev.t_ms - t_base : 0;
		frame_pending_events.push(ev);
	}
	frame_pending_total      = frame_pending_events.size();
	frame_pending_dispatched = 0;
	frame_drift_ms           = 0;
	frame_backpressure_since_ms.reset();
	frame_held.Clear();

	if (!frame_pending_events.empty()) {
		frame_replay_armed_at   = GFX_GetRenderedFrameCount();
		frame_replay_start_wall = std::chrono::steady_clock::now();
		frame_replay_first_t_ms = 0;
		frame_replay_active     = true;
		TITLEBAR_NotifyApiReplayStatus(true);
		OSD::OsdManager::Instance().SetIcon(OSD::IconId::ReplayActive, true);
		LOG_MSG("REPLAY (frame) starting: %zu events, normalized from frame %llu (%.1fms offset removed)",
		        frame_pending_total,
		        static_cast<unsigned long long>(frame_base),
		        t_base);
		mark_last_engine("frame");
	}
}

// A chain that could not start: 409 while another one is running, 503
// if the emulator had no room to schedule it (worth a retry, the PIC
// event queue drains by itself).
static void send_replay_start_error(httplib::Response& res, const std::string& error,
                                    const bool schedule_failed)
{
	json err;
	err["error"] = error;
	if (schedule_failed) {
		res.status        = 503;
		err["error_code"] = "event_queue_full";
		err["retryable"]  = true;
	} else {
		res.status = 409;
	}
	send_json(res, err);
}

void InputSequenceCommand::Post(const httplib::Request& req, httplib::Response& res)
{
	auto body = json::parse(req.body);

	if (body.contains("events") && body.contains("recording")) {
		res.status = 400;
		json err;
		err["error"] = "Provide either 'events' or 'recording', not both";
		send_json(res, err);
		return;
	}

	if (body.contains("recording")) {
		if (!body["recording"].is_string()) {
			res.status = 400;
			json err;
			err["error"] = "'recording' must be a string";
			send_json(res, err);
			return;
		}
		const auto name = body["recording"].get<std::string>();
		// Reject before ever touching RecordingStore: an unbounded
		// name would otherwise be hashed as a full map key lookup and,
		// on the guaranteed miss, echoed whole into the 404 body below
		// - up to MaxRequestBodyBytes of attacker-controlled data
		// round-tripped through a single request for no reason. Same
		// rule RecordingHandlers::PostStop already applies to its own
		// 'name' query param.
		if (!RecordingStore::IsValidName(name)) {
			res.status = 400;
			json err;
			err["error"] = "Invalid recording name (max " +
			               std::to_string(MaxRecordingNameLength) +
			               " chars, [A-Za-z0-9_-])";
			send_json(res, err);
			return;
		}
		auto stored_events = RecordingStore::Get(name);
		if (!stored_events) {
			res.status = 404;
			json err;
			err["error"] = "No recording named '" + name + "'";
			send_json(res, err);
			return;
		}

		// Every recorded event carries a frame (InputRecording::
		// OnKeyEvent et al. always set one), so a stored recording
		// always replays through the frame-timed engine.
		const auto events_scheduled = stored_events->size();
		InputSequenceCommand cmd(std::move(*stored_events),
		                         /*has_frame_data=*/true);
		cmd.WaitForCompletion(5000);

		if (!cmd.error.empty()) {
			send_replay_start_error(res, cmd.error, cmd.schedule_failed);
			return;
		}

		json result;
		result["status"]           = "ok";
		result["events_scheduled"] = events_scheduled;
		send_json(res, result);
		return;
	}

	if (!body.contains("events") || !body["events"].is_array()) {
		res.status = 400;
		json err;
		err["error"] = "Missing or invalid 'events' array (or provide 'recording' instead)";
		send_json(res, err);
		return;
	}

	if (body["events"].size() > MaxInputEvents) {
		res.status = 400;
		json err;
		err["error"] = "Too many events (max " +
		               std::to_string(MaxInputEvents) + ")";
		send_json(res, err);
		return;
	}

	// Every event field must be recognized. Silently ignoring a
	// misnamed field (say 'x' instead of 'x_rel') injects zero-motion
	// events and leaves the caller diagnosing ghosts; the first field
	// test drive lost an hour to exactly that.
	static const std::vector<std::string> mouse_move_fields = {"x_rel",
	                                                           "y_rel",
	                                                           "x_abs",
	                                                           "y_abs",
	                                                           "x_norm",
	                                                           "y_norm",
	                                                           "host_x_abs",
	                                                           "host_y_abs"};
	static const std::unordered_map<std::string, std::vector<std::string>> allowed_fields = {
	        {         "key",    {"key", "pressed"}},
	        {  "mouse_move",     mouse_move_fields},
	        {"mouse_button", {"button", "pressed"}},
	        { "mouse_wheel",             {"delta"}},
	};
	static const std::vector<std::string> common_fields = {"type",
	                                                       "t",
	                                                       "delay_ms",
	                                                       "frame"};

	auto is_allowed = [](const std::vector<std::string>& fields,
	                     const std::string& name) {
		return std::find(fields.begin(), fields.end(), name) != fields.end();
	};

	std::vector<InputEvent> events;

	// Running timeline position for 'delay_ms' (relative) timing
	double cumulative_t_ms = 0.0;

	size_t events_with_frame = 0;

	for (const auto& jev : body["events"]) {
		InputEvent ev = {};

		const auto type_str = jev.value("type", "key");

		const auto af = allowed_fields.find(type_str);
		if (af != allowed_fields.end()) {
			for (const auto& [field_name, field_value] : jev.items()) {
				if (is_allowed(common_fields, field_name) ||
				    is_allowed(af->second, field_name)) {
					continue;
				}
				res.status = 400;
				json err;
				auto allowed = common_fields;
				allowed.insert(allowed.end(),
				               af->second.begin(),
				               af->second.end());
				err["error"] = "Unknown field '" + field_name +
				               "' for " + type_str +
				               " event. Allowed fields: " +
				               join(allowed, ", ", "", "");
				send_json(res, err);
				return;
			}
		}

		// Two timing forms: 't' places the event at an absolute
		// position on the sequence timeline (recording format);
		// 'delay_ms' waits relative to the previous event, which is
		// the natural form for hand-written sequences. Mixing them in
		// one event is ambiguous.
		if (jev.contains("t") && jev.contains("delay_ms")) {
			res.status = 400;
			json err;
			err["error"] =
			        "Use either 't' (absolute ms) or "
			        "'delay_ms' (relative ms), not both";
			send_json(res, err);
			return;
		}
		// get<double>() takes true for 1.0
		for (const auto* name : {"t", "delay_ms"}) {
			if (jev.contains(name) && !jev[name].is_number()) {
				res.status = 400;
				json err;
				err["error"] = std::string("'") + name +
				               "' must be a number";
				send_json(res, err);
				return;
			}
		}
		if (jev.contains("t")) {
			ev.t_ms = jev["t"].get<double>();
			if (!IsValidEventTimeMs(ev.t_ms)) {
				res.status = 400;
				json err;
				err["error"] = "'t' must be between 0 and " +
				               std::to_string(MaxEventTimeMs) + " ms";
				send_json(res, err);
				return;
			}
			cumulative_t_ms = ev.t_ms;
		} else if (jev.contains("delay_ms")) {
			const auto delay_ms = jev["delay_ms"].get<double>();
			if (!IsValidEventTimeMs(delay_ms)) {
				res.status = 400;
				json err;
				err["error"] = "'delay_ms' must be between 0 and " +
				               std::to_string(MaxEventTimeMs) + " ms";
				send_json(res, err);
				return;
			}
			cumulative_t_ms += delay_ms;
			// Bounds the accumulated position, not just this one
			// delay: many individually-valid delays can still sum
			// past the limit.
			if (!IsValidEventTimeMs(cumulative_t_ms)) {
				res.status = 400;
				json err;
				err["error"] = "Accumulated event timeline exceeds " +
				               std::to_string(MaxEventTimeMs) + " ms";
				send_json(res, err);
				return;
			}
			ev.t_ms = cumulative_t_ms;
		} else {
			// No timing given: fire at the current timeline position
			ev.t_ms = cumulative_t_ms;
		}
		if (jev.contains("frame")) {
			if (!parse_event_frame(jev["frame"], res, ev.frame)) {
				return;
			}
			++events_with_frame;
		}

		if (type_str == "key") {
			ev.type = InputEvent::Type::Key;
			// A key event has to name a key. Without this check it
			// would be queued with key 0, which is KBD_NONE, and
			// that is no key at all: see key_name_map.
			if (!jev.contains("key") || !jev["key"].is_string()) {
				res.status = 400;
				json err;
				err["error"] = "Missing or invalid 'key' for key event";
				send_json(res, err);
				return;
			}
			const auto key_name = jev["key"].get<std::string>();
			const auto key      = KeyFromName(key_name);
			if (!key) {
				res.status = 400;
				json err;
				// The name is the caller's own, but it can be
				// megabytes long
				constexpr size_t MaxEchoedNameLength = 64;
				err["error"] = "Unknown key: " +
				               key_name.substr(0, MaxEchoedNameLength);
				send_json(res, err);
				return;
			}
			ev.key     = *key;
			ev.pressed = jev.value("pressed", true);
		} else if (type_str == "mouse_move") {
			ev.type = InputEvent::Type::MouseMove;
			if (!parse_mouse_delta(jev, "x_rel", res, ev.x_rel) ||
			    !parse_mouse_delta(jev, "y_rel", res, ev.y_rel)) {
				return;
			}

			const bool has_x_abs = jev.contains("x_abs");
			const bool has_y_abs = jev.contains("y_abs");
			if (has_x_abs != has_y_abs) {
				res.status = 400;
				json err;
				err["error"] =
				        "'x_abs' and 'y_abs' must be given "
				        "together, or not at all";
				send_json(res, err);
				return;
			}
			ev.has_abs = has_x_abs && has_y_abs;
			if (ev.has_abs) {
				uint16_t x_abs = 0;
				uint16_t y_abs = 0;
				if (!parse_mouse_coordinate(
				            jev["x_abs"], "x_abs", res, x_abs) ||
				    !parse_mouse_coordinate(
				            jev["y_abs"], "y_abs", res, y_abs)) {
					return;
				}
				ev.x_abs = static_cast<float>(x_abs);
				ev.y_abs = static_cast<float>(y_abs);
			}

			// The position a recording made with the mouse not
			// captured carries, see EventToJson.
			const bool has_x_norm = jev.contains("x_norm");
			const bool has_y_norm = jev.contains("y_norm");
			if (has_x_norm != has_y_norm) {
				res.status = 400;
				json err;
				err["error"] =
				        "'x_norm' and 'y_norm' must be given "
				        "together, or not at all";
				send_json(res, err);
				return;
			}
			if (has_x_norm && ev.has_abs) {
				res.status = 400;
				json err;
				err["error"] =
				        "Use either 'x_abs'/'y_abs' (guest pixels) or "
				        "'x_norm'/'y_norm' (0.0 to 1.0), not both";
				send_json(res, err);
				return;
			}
			if (has_x_norm) {
				for (const auto* name : {"x_norm", "y_norm"}) {
					const auto& value = jev[name];
					if (!value.is_number() ||
					    !IsValidNormalizedPosition(
					            value.get<double>())) {
						res.status = 400;
						json err;
						err["error"] = std::string("'") +
						               name +
						               "' must be a number "
						               "between 0.0 and 1.0";
						send_json(res, err);
						return;
					}
				}
				ev.x_norm = static_cast<float>(
				        jev["x_norm"].get<double>());
				ev.y_norm = static_cast<float>(
				        jev["y_norm"].get<double>());
				ev.has_norm = true;
			}

			// 'host_x_abs'/'host_y_abs' come with a recording dump
			// and are for inspection only: accepted so a dump can
			// be posted back as it is, and not used. They are host
			// window pixels, not a position the guest knows.
			for (const auto* name : {"host_x_abs", "host_y_abs"}) {
				if (jev.contains(name) && !jev[name].is_number()) {
					res.status = 400;
					json err;
					err["error"] = std::string("'") + name +
					               "' must be a number";
					send_json(res, err);
					return;
				}
			}
		} else if (type_str == "mouse_button") {
			ev.type    = InputEvent::Type::MouseButton;
			ev.button  = jev.value("button", "left");
			ev.pressed = jev.value("pressed", true);
			if (button_name_map.find(ev.button) == button_name_map.end()) {
				res.status = 400;
				json err;
				err["error"] = "Unknown button: " + ev.button;
				send_json(res, err);
				return;
			}
		} else if (type_str == "mouse_wheel") {
			ev.type = InputEvent::Type::MouseWheel;
			if (!parse_mouse_delta(jev, "delta", res, ev.wheel_delta)) {
				return;
			}
		} else {
			res.status = 400;
			json err;
			err["error"] = "Unknown event type: " + type_str;
			send_json(res, err);
			return;
		}

		events.push_back(std::move(ev));
	}

	if (!IsConsistentFrameTiming(events_with_frame, events.size())) {
		res.status = 400;
		json err;
		err["error"] = "Only " + std::to_string(events_with_frame) +
		               " of " + std::to_string(events.size()) +
		               " events have 'frame'. A frame-timed sequence "
		               "needs it on every event; leave it out of all "
		               "of them to time the sequence by 't'/'delay_ms'";
		send_json(res, err);
		return;
	}
	const bool has_frame_data = events_with_frame > 0;

	InputSequenceCommand cmd(std::move(events), has_frame_data);
	cmd.WaitForCompletion(5000);

	if (!cmd.error.empty()) {
		send_replay_start_error(res, cmd.error, cmd.schedule_failed);
		return;
	}

	json result;
	result["status"]           = "ok";
	result["events_scheduled"] = body["events"].size();
	send_json(res, result);
}

// --- Input Recording ---

static std::mutex rec_mutex;
static bool rec_active = false;
static bool rec_paused = false;
static std::vector<InputEvent> rec_buffer;
static double rec_start_pic_ms;
static uint64_t rec_start_frame = 0;

// Set once rec_buffer hits MaxInputEvents and a new event gets dropped
// rather than appended. Cleared on the next StartOnEmulationThread().
static bool rec_truncated = false;

// The recording has no mouse event yet, so the next one gets the cursor
// anchor put ahead of it (see MakeCursorAnchorEvent). Done then and not
// at the start of the recording: an event at frame 0 would keep the
// frame-timed engine from stripping the dead time before the first
// real input, and the guest may still move the cursor itself (a driver
// reset on program start) until the user first touches the mouse.
static bool rec_cursor_anchor_pending = false;

// Caller must already hold rec_mutex. True if rec_buffer has room for
// one more event; if not, latches rec_truncated and returns false.
// Coalescing into an existing entry (OnMouseMove) never needs this -
// only appending a brand new one does.
static bool RecordingHasRoom()
{
	if (rec_buffer.size() >= MaxInputEvents) {
		rec_truncated = true;
		return false;
	}
	return true;
}

static const std::unordered_map<int, std::string> button_id_to_name = {
        {0,   "left"},
        {1,  "right"},
        {2, "middle"},
};

static const std::unordered_map<int, std::string> key_id_to_name = [] {
	std::unordered_map<int, std::string> m;
	for (const auto& [name, key] : key_name_map) {
		m[static_cast<int>(key)] = name;
	}
	return m;
}();

std::optional<std::string> KeyName(const int key)
{
	const auto it = key_id_to_name.find(key);
	if (it == key_id_to_name.end()) {
		return std::nullopt;
	}
	return it->second;
}

static double rec_elapsed_ms_precise()
{
	return PIC_FullIndex() - rec_start_pic_ms;
}

static double rec_elapsed_ms_approx()
{
	return PIC_AtomicIndex() - rec_start_pic_ms;
}

bool InputRecording::StartOnEmulationThread()
{
	std::lock_guard<std::mutex> lock(rec_mutex);
	if (rec_active) {
		return false;
	}
	rec_buffer.clear();
	rec_active       = true;
	rec_paused       = false;
	rec_truncated    = false;
	rec_cursor_anchor_pending = true;
	rec_start_pic_ms = PIC_FullIndex();
	rec_start_frame  = GFX_GetRenderedFrameCount();
	TITLEBAR_NotifyApiRecordingStatus(true);
	OSD::OsdManager::Instance().SetIcon(OSD::IconId::RecordingActive, true);
	return true;
}

void StartRecordingCommand::Execute()
{
	started = InputRecording::StartOnEmulationThread();
}

void PauseRecordingCommand::Execute()
{
	// Re-check on the emulation thread rather than trusting a
	// pre-check made on the httplib worker: recording could stop
	// between that check and this Command actually running.
	was_recording = InputRecording::IsRecording();
	if (!was_recording) {
		return;
	}
	InputRecording::Pause();
	is_paused = InputRecording::IsPaused();
}

void StopRecordingCommand::Execute()
{
	was_recording = InputRecording::Stop(events, truncated);
}

void InputRecording::Pause()
{
	std::lock_guard<std::mutex> lock(rec_mutex);
	if (!rec_active) {
		return;
	}
	rec_paused = !rec_paused;
	if (!rec_paused) {
		// Nothing was recorded while paused, and the cursor did not
		// stay where the last recorded move left it. The moves that
		// follow only replay onto the same pixels from a fresh anchor.
		rec_cursor_anchor_pending = true;
	}
}

bool InputRecording::Stop(std::vector<InputEvent>& out_events, bool& out_truncated)
{
	std::lock_guard<std::mutex> lock(rec_mutex);
	if (!rec_active) {
		return false;
	}
	rec_active    = false;
	rec_paused    = false;
	out_events    = std::move(rec_buffer);
	out_truncated = rec_truncated;
	rec_buffer.clear();
	rec_truncated = false;
	TITLEBAR_NotifyApiRecordingStatus(false);
	OSD::OsdManager::Instance().SetIcon(OSD::IconId::RecordingActive, false);
	return true;
}

bool InputRecording::IsRecording()
{
	std::lock_guard<std::mutex> lock(rec_mutex);
	return rec_active;
}

bool InputRecording::IsPaused()
{
	std::lock_guard<std::mutex> lock(rec_mutex);
	return rec_paused;
}

size_t InputRecording::EventCount()
{
	std::lock_guard<std::mutex> lock(rec_mutex);
	return rec_buffer.size();
}

bool InputRecording::IsTruncated()
{
	std::lock_guard<std::mutex> lock(rec_mutex);
	return rec_truncated;
}

double InputRecording::DurationMs()
{
	std::lock_guard<std::mutex> lock(rec_mutex);
	if (!rec_active) {
		return 0;
	}
	return rec_elapsed_ms_approx();
}

void InputRecording::OnKeyEvent(int key, bool pressed)
{
	// What cannot be replayed is not recorded, so a dump never holds
	// an event that /input/sequence would refuse.
	if (!IsInjectableKey(key)) {
		return;
	}
	std::lock_guard<std::mutex> lock(rec_mutex);
	if (!rec_active || rec_paused || !RecordingHasRoom()) {
		return;
	}
	InputEvent ev;
	ev.t_ms    = rec_elapsed_ms_precise();
	ev.frame   = GFX_GetRenderedFrameCount() - rec_start_frame;
	ev.type    = InputEvent::Type::Key;
	ev.key     = key;
	ev.pressed = pressed;
	rec_buffer.push_back(std::move(ev));
}

InputEvent MakeRecordedMove(const MouseMoveHookEvent& move, const double t_ms,
                            const uint64_t frame)
{
	InputEvent ev;
	ev.t_ms     = t_ms;
	ev.frame    = frame;
	ev.type     = InputEvent::Type::MouseMove;
	ev.x_rel    = move.x_rel;
	ev.y_rel    = move.y_rel;
	ev.x_abs    = move.x_abs;
	ev.y_abs    = move.y_abs;
	ev.has_norm = move.is_absolute;
	if (ev.has_norm) {
		ev.x_norm = move.x_norm;
		ev.y_norm = move.y_norm;
	}
	return ev;
}

void MergeRecordedMove(InputEvent& recorded, const MouseMoveHookEvent& move,
                       const double t_ms)
{
	recorded.x_rel += move.x_rel;
	recorded.y_rel += move.y_rel;
	recorded.x_abs = move.x_abs;
	recorded.y_abs = move.y_abs;
	recorded.t_ms  = t_ms;

	// The latest sample decides. If the mouse got captured within the
	// frame, the position of the earlier samples no longer says where
	// the cursor ends up.
	recorded.has_norm = move.is_absolute;
	recorded.x_norm   = move.is_absolute ? move.x_norm : 0.0f;
	recorded.y_norm   = move.is_absolute ? move.y_norm : 0.0f;
}

InputEvent MakeCursorAnchorEvent(const MouseDosPosition& position,
                                 const double t_ms, const uint64_t frame)
{
	InputEvent ev;
	ev.t_ms    = t_ms;
	ev.frame   = frame;
	ev.type    = InputEvent::Type::MouseMove;
	ev.x_abs   = static_cast<float>(position.x);
	ev.y_abs   = static_cast<float>(position.y);
	ev.has_abs = true;
	return ev;
}

// Caller holds rec_mutex and is about to record a mouse event at
// t_ms/frame. Emulation thread only: reads the driver's state from guest
// memory. Without an INT 33h driver to ask there is nothing to anchor.
static void maybe_record_cursor_anchor(const double t_ms, const uint64_t frame)
{
	if (!rec_cursor_anchor_pending) {
		return;
	}
	rec_cursor_anchor_pending = false;

	const auto position = MOUSEDOS_GetPosition();
	if (!position || !RecordingHasRoom()) {
		return;
	}
	rec_buffer.push_back(MakeCursorAnchorEvent(*position, t_ms, frame));
}

void InputRecording::OnMouseMove(const MouseMoveHookEvent& move)
{
	std::lock_guard<std::mutex> lock(rec_mutex);
	if (!rec_active || rec_paused) {
		return;
	}
	const auto frame = GFX_GetRenderedFrameCount() - rec_start_frame;
	const auto t_ms  = rec_elapsed_ms_precise();

	// Host mice sample at 125-1000 Hz against a much slower render
	// clock, so several samples routinely land in the same rendered
	// frame. Coalescing them into one event per frame - summed deltas,
	// latest absolute position - cuts volume roughly an order of
	// magnitude and loses nothing the frame-timed replay engine can
	// act on, since it only ever dispatches on frame boundaries anyway.
	// Never subject to RecordingHasRoom(): merging into an existing
	// entry doesn't grow rec_buffer. The cursor anchor is a warp, not
	// a movement, and takes no part in this.
	if (!rec_buffer.empty()) {
		auto& last = rec_buffer.back();
		// Not across a pending anchor: the move before it was made
		// before the pause.
		if (last.type == InputEvent::Type::MouseMove && last.frame == frame &&
		    !last.has_abs && !rec_cursor_anchor_pending) {
			MergeRecordedMove(last, move, t_ms);
			return;
		}
	}

	maybe_record_cursor_anchor(t_ms, frame);

	if (!RecordingHasRoom()) {
		return;
	}
	rec_buffer.push_back(MakeRecordedMove(move, t_ms, frame));
}

void InputRecording::OnMouseButton(const std::string& button, bool pressed)
{
	std::lock_guard<std::mutex> lock(rec_mutex);
	if (!rec_active || rec_paused) {
		return;
	}
	InputEvent ev;
	ev.t_ms    = rec_elapsed_ms_precise();
	ev.frame   = GFX_GetRenderedFrameCount() - rec_start_frame;
	ev.type    = InputEvent::Type::MouseButton;
	ev.button  = button;
	ev.pressed = pressed;

	// A click lands where the cursor is, moved or not
	maybe_record_cursor_anchor(ev.t_ms, ev.frame);

	if (!RecordingHasRoom()) {
		return;
	}
	rec_buffer.push_back(std::move(ev));
}

void InputRecording::OnMouseWheel(float delta)
{
	std::lock_guard<std::mutex> lock(rec_mutex);
	if (!rec_active || rec_paused || !RecordingHasRoom()) {
		return;
	}
	InputEvent ev;
	ev.t_ms        = rec_elapsed_ms_precise();
	ev.frame       = GFX_GetRenderedFrameCount() - rec_start_frame;
	ev.type        = InputEvent::Type::MouseWheel;
	ev.wheel_delta = delta;
	rec_buffer.push_back(std::move(ev));
}

static void hook_keyboard(int key, bool pressed)
{
	if (in_replay_dispatch) {
		return;
	}
	if (!pressed) {
		// The user, or a script, let go of a key a sequence holds
		InputEvent release;
		release.type = InputEvent::Type::Key;
		release.key  = key;
		forget_held_everywhere(release);
	}
	InputRecording::OnKeyEvent(key, pressed);
}

static void hook_mouse_move(const MouseMoveHookEvent& move)
{
	if (in_replay_dispatch) {
		return;
	}
	InputRecording::OnMouseMove(move);
}

static void hook_mouse_button(int button_id, bool pressed)
{
	if (in_replay_dispatch) {
		return;
	}
	auto it = button_id_to_name.find(button_id);
	if (it != button_id_to_name.end()) {
		if (!pressed) {
			InputEvent release;
			release.type   = InputEvent::Type::MouseButton;
			release.button = it->second;
			forget_held_everywhere(release);
		}
		InputRecording::OnMouseButton(it->second, pressed);
	}
}

static void hook_mouse_wheel(float delta)
{
	if (in_replay_dispatch) {
		return;
	}
	InputRecording::OnMouseWheel(delta);
}

void InputRecording::InstallHooks()
{
	keyboard_input_hook = hook_keyboard;
	mouse_move_hook     = hook_mouse_move;
	mouse_button_hook   = hook_mouse_button;
	mouse_wheel_hook    = hook_mouse_wheel;
}

json EventToJson(const InputEvent& ev)
{
	json j;
	j["t"]     = ev.t_ms;
	j["frame"] = ev.frame;

	switch (ev.type) {
	case InputEvent::Type::Key: {
		j["type"] = "key";
		// No name stands in for a key that has none: any name put
		// here has to be one /input/sequence takes back. Recording
		// drops such keys (OnKeyEvent), so this is null only for an
		// event built by hand.
		const auto name = KeyName(ev.key);
		j["key"]        = name ? json(*name) : json(nullptr);
		j["pressed"] = ev.pressed;
		break;
	}
	case InputEvent::Type::MouseMove:
		j["type"]  = "mouse_move";
		j["x_rel"] = ev.x_rel;
		j["y_rel"] = ev.y_rel;
		if (ev.has_abs) {
			// The cursor anchor: guest DOS screen pixels, the
			// same thing the request field of that name means
			j["x_abs"] = ev.x_abs;
			j["y_abs"] = ev.y_abs;
			break;
		}
		// Host window pixel coordinates at record time, for
		// inspection only - a different coordinate space from
		// mouse_move's own 'x_abs'/'y_abs' request field (guest DOS
		// screen pixels, see dispatch_input_event), and deliberately
		// named apart from it: /input/sequence ignores these, so a
		// dump posted back cannot warp the cursor with a value from
		// the wrong coordinate space.
		j["host_x_abs"] = ev.x_abs;
		j["host_y_abs"] = ev.y_abs;
		if (ev.has_norm) {
			j["x_norm"] = ev.x_norm;
			j["y_norm"] = ev.y_norm;
		}
		break;
	case InputEvent::Type::MouseButton:
		j["type"]    = "mouse_button";
		j["button"]  = ev.button;
		j["pressed"] = ev.pressed;
		break;
	case InputEvent::Type::MouseWheel:
		j["type"]  = "mouse_wheel";
		j["delta"] = ev.wheel_delta;
		break;
	}
	return j;
}

void RecordingHandlers::PostStart(const httplib::Request&, httplib::Response& res)
{
	// Decided on the emulation thread: two requests that both passed a
	// check made here would both start, and the second would wipe what
	// the first had recorded so far.
	StartRecordingCommand cmd;
	cmd.WaitForCompletion(1000);
	if (!cmd.started) {
		res.status = 409;
		json err;
		err["error"] = "Already recording";
		send_json(res, err);
		return;
	}
	json j;
	j["status"] = "recording";
	send_json(res, j);
}

void RecordingHandlers::PostPause(const httplib::Request&, httplib::Response& res)
{
	PauseRecordingCommand cmd;
	cmd.WaitForCompletion(1000);
	if (!cmd.was_recording) {
		res.status = 409;
		json err;
		err["error"] = "Not recording";
		send_json(res, err);
		return;
	}
	json j;
	j["status"] = cmd.is_paused ? "paused" : "recording";
	send_json(res, j);
}

void RecordingHandlers::PostStop(const httplib::Request& req, httplib::Response& res)
{
	// Validated before the recording is actually stopped: an invalid
	// name or a full store should refuse the request up front and
	// leave the recording running, not stop it and then discover the
	// name can't be honored with no way to un-stop.
	//
	// PostStop is the only writer of the store, so holding this from the
	// room check to the save keeps a second named stop from taking the
	// last slot in between. A delete in between only frees room.
	static std::mutex named_stop_mutex;
	std::unique_lock<std::mutex> named_stop_lock(named_stop_mutex,
	                                             std::defer_lock);

	std::string name;
	if (req.has_param("name")) {
		name = req.get_param_value("name");
		if (!RecordingStore::IsValidName(name)) {
			res.status = 400;
			json err;
			err["error"] = "Invalid recording name (max " +
			               std::to_string(MaxRecordingNameLength) +
			               " chars, [A-Za-z0-9_-])";
			send_json(res, err);
			return;
		}
		named_stop_lock.lock();
		if (!RecordingStore::HasRoom(name)) {
			res.status = 503;
			json err;
			err["error"] = "Named recording store is full (max " +
			               std::to_string(MaxStoredRecordings) +
			               "); delete one first";
			err["error_code"] = "registry_full";
			err["retryable"]  = false;
			send_json(res, err);
			return;
		}
	}
	const bool include_events = !(req.has_param("include_events") &&
	                              req.get_param_value("include_events") == "false");

	StopRecordingCommand cmd;
	cmd.WaitForCompletion(1000);
	if (!cmd.was_recording) {
		res.status = 409;
		json err;
		err["error"] = "Not recording";
		send_json(res, err);
		return;
	}

	const auto event_count = cmd.events.size();

	json events_json;
	double duration = 0;
	if (include_events) {
		events_json = json::array();
	}
	for (const auto& ev : cmd.events) {
		if (include_events) {
			events_json.push_back(EventToJson(ev));
		}
		if (ev.t_ms > duration) {
			duration = ev.t_ms;
		}
	}

	const bool saved = !name.empty() &&
	                   RecordingStore::Save(name,
	                                        std::move(cmd.events),
	                                        cmd.truncated,
	                                        duration);

	json j;
	j["event_count"] = event_count;
	j["truncated"]   = cmd.truncated;
	j["duration_ms"] = duration;
	if (saved) {
		j["name"] = name;
	}
	if (include_events) {
		j["events"] = std::move(events_json);
	}
	send_json(res, j);
}

void RecordingHandlers::GetStatus(const httplib::Request&, httplib::Response& res)
{
	json j;
	j["recording"]   = InputRecording::IsRecording();
	j["paused"]      = InputRecording::IsPaused();
	j["event_count"] = InputRecording::EventCount();
	j["duration_ms"] = InputRecording::DurationMs();
	j["truncated"]   = InputRecording::IsTruncated();
	send_json(res, j);
}

bool RecordingStore::IsValidName(const std::string& name)
{
	if (name.empty() || name.size() > MaxRecordingNameLength) {
		return false;
	}
	for (const auto c : name) {
		const bool valid = std::isalnum(static_cast<unsigned char>(c)) ||
		                   c == '-' || c == '_';
		if (!valid) {
			return false;
		}
	}
	return true;
}

static std::mutex recordings_mutex;

namespace {
struct StoredRecording {
	std::vector<InputEvent> events = {};
	bool truncated                 = false;
	double duration_ms             = 0;
};
} // namespace

static std::unordered_map<std::string, StoredRecording> stored_recordings;

bool RecordingStore::HasRoom(const std::string& name)
{
	std::lock_guard<std::mutex> lock(recordings_mutex);
	return stored_recordings.contains(name) ||
	       stored_recordings.size() < MaxStoredRecordings;
}

bool RecordingStore::Save(const std::string& name, std::vector<InputEvent> events,
                          bool truncated, double duration_ms)
{
	std::lock_guard<std::mutex> lock(recordings_mutex);
	if (!stored_recordings.contains(name) &&
	    stored_recordings.size() >= MaxStoredRecordings) {
		return false;
	}
	StoredRecording stored;
	stored.events           = std::move(events);
	stored.truncated        = truncated;
	stored.duration_ms      = duration_ms;
	stored_recordings[name] = std::move(stored);
	return true;
}

std::vector<std::pair<std::string, RecordingStore::Entry>> RecordingStore::List()
{
	std::lock_guard<std::mutex> lock(recordings_mutex);
	std::vector<std::pair<std::string, Entry>> result;
	result.reserve(stored_recordings.size());
	for (const auto& [name, stored] : stored_recordings) {
		Entry entry;
		entry.event_count = stored.events.size();
		entry.duration_ms = stored.duration_ms;
		entry.truncated   = stored.truncated;
		result.emplace_back(name, entry);
	}
	return result;
}

std::optional<std::vector<InputEvent>> RecordingStore::Get(const std::string& name)
{
	std::lock_guard<std::mutex> lock(recordings_mutex);
	const auto it = stored_recordings.find(name);
	if (it == stored_recordings.end()) {
		return std::nullopt;
	}
	return it->second.events;
}

bool RecordingStore::Delete(const std::string& name)
{
	std::lock_guard<std::mutex> lock(recordings_mutex);
	return stored_recordings.erase(name) > 0;
}

void RecordingStoreHandlers::GetList(const httplib::Request&, httplib::Response& res)
{
	json list = json::array();
	for (const auto& [name, entry] : RecordingStore::List()) {
		json j;
		j["name"]        = name;
		j["event_count"] = entry.event_count;
		j["duration_ms"] = entry.duration_ms;
		j["truncated"]   = entry.truncated;
		list.push_back(j);
	}
	json result;
	result["recordings"] = list;
	send_json(res, result);
}

void RecordingStoreHandlers::Delete(const httplib::Request& req,
                                    httplib::Response& res)
{
	const auto& name = req.path_params.at("name");
	if (!RecordingStore::Delete(name)) {
		res.status = 404;
		json err;
		err["error"] = "No recording named '" + name + "'";
		send_json(res, err);
		return;
	}
	json j;
	j["status"] = "deleted";
	j["name"]   = name;
	send_json(res, j);
}


// Adds the names of what `held` holds, skipping the ones already there.
static void append_held_names(const HeldInputs& held, std::vector<std::string>& keys,
                              std::vector<std::string>& buttons)
{
	const auto append_new = [](std::vector<std::string>& names,
	                           const std::string& name) {
		if (std::find(names.begin(), names.end(), name) == names.end()) {
			names.push_back(name);
		}
	};
	for (const auto key : held.Keys()) {
		// Only dispatched keys are tracked, and those have names
		if (const auto name = KeyName(key)) {
			append_new(keys, *name);
		}
	}
	for (const auto& button : held.Buttons()) {
		append_new(buttons, button);
	}
}

static json held_to_json(const std::vector<std::string>& keys,
                         const std::vector<std::string>& buttons)
{
	json j;
	j["keys"]    = keys;
	j["buttons"] = buttons;
	return j;
}

void ReplayHandlers::GetStatus(const httplib::Request&, httplib::Response& res)
{
	const auto status = InputReplay::GetStatus();

	json j;
	j["active"]        = status.active;
	j["engine"]        = status.engine;
	j["total"]         = status.total;
	j["dispatched"]    = status.dispatched;
	j["remaining"]     = status.total - status.dispatched;
	j["elapsed_ms"]    = status.elapsed_ms;
	j["drift_ms"]      = status.drift_ms;
	j["current_frame"] = status.current_frame;
	j["held"] = held_to_json(status.held_keys, status.held_buttons);
	send_json(res, j);
}

void ReplayCancelCommand::Execute()
{
	{
		std::lock_guard<std::mutex> lock(pending_mutex);
		if (!pending_events.empty()) {
			cancelled_pic = true;
			std::queue<InputEvent>().swap(pending_events);
			// Freeze elapsed_ms at the actual wall-clock duration
			// up to this cancellation, not the time of the last
			// dispatch - which would understate it by however long
			// the chain had already been idly waiting for its next
			// scheduled event.
			pending_elapsed_ms = std::chrono::duration<double, std::milli>(
			                             std::chrono::steady_clock::now() -
			                             replay_start_wall)
			                             .count();
			append_held_names(pending_held, released_keys, released_buttons);
			release_held(pending_held);
			mark_last_engine("pic");
		}
		pending_backpressure_since_ms.reset();
		pending_wait_left_ms = 0;
	}
	// Cancels any still-scheduled pic_input_handler invocation (the
	// delayed dispatch of the next event, or a pending backpressure
	// retry). Safe to call unconditionally even if nothing was
	// scheduled. Must run here, on the emulation thread - PIC_RemoveEvents
	// walks the raw PIC event list with no locking of its own.
	PIC_RemoveEvents(pic_input_handler);

	{
		std::lock_guard<std::mutex> lock(frame_replay_mutex);
		if (frame_replay_active) {
			cancelled_frame     = true;
			frame_replay_active = false;
			std::queue<InputEvent>().swap(frame_pending_events);
			frame_elapsed_ms = std::chrono::duration<double, std::milli>(
			                           std::chrono::steady_clock::now() -
			                           frame_replay_start_wall)
			                           .count();
			append_held_names(frame_held, released_keys, released_buttons);
			release_held(frame_held);
			mark_last_engine("frame");
		}
		frame_backpressure_since_ms.reset();
	}

	// What finished sequences left down goes too, chain or no chain:
	// this is the one call a client has to get back to nothing held.
	std::vector<InputEvent> left_releases;
	{
		std::lock_guard<std::mutex> lock(left_held_mutex);
		append_held_names(left_held, released_keys, released_buttons);
		left_releases = left_held.TakeReleaseEvents();
	}
	for (const auto& ev : left_releases) {
		inject_input_event(ev);
	}
	if (!left_releases.empty()) {
		LOG_MSG("REPLAY: released %zu input(s) left held by finished "
		        "sequences",
		        left_releases.size());
	}

	if (cancelled_pic || cancelled_frame) {
		TITLEBAR_NotifyApiReplayStatus(false);
		OSD::OsdManager::Instance().SetIcon(OSD::IconId::ReplayActive, false);
		LOG_MSG("REPLAY: cancelled by API (%s%s%s)",
		        cancelled_pic ? "pic" : "",
		        (cancelled_pic && cancelled_frame) ? "+" : "",
		        cancelled_frame ? "frame" : "");
	}
}

void ReplayCancelCommand::Delete(const httplib::Request&, httplib::Response& res)
{
	ReplayCancelCommand cmd;
	cmd.WaitForCompletion(1000);

	if (!cmd.error.empty()) {
		res.status = 500;
		json err;
		err["error"] = cmd.error;
		send_json(res, err);
		return;
	}

	json j;
	j["cancelled"] = cmd.cancelled_pic || cmd.cancelled_frame;
	j["released"]  = held_to_json(cmd.released_keys, cmd.released_buttons);
	send_json(res, j);
}

bool InputReplay::IsActive()
{
	{
		std::lock_guard<std::mutex> lock(pending_mutex);
		if (!pending_events.empty()) {
			return true;
		}
	}
	std::lock_guard<std::mutex> lock(frame_replay_mutex);
	return frame_replay_active;
}

ReplayStatus InputReplay::GetStatus()
{
	// Both locks held together for the whole snapshot below, not
	// released between the two engines' reads: every mutator in this
	// file only ever locks one of these two at a time (never both), so
	// holding both here blocks every mutator out for the duration and
	// makes the combined snapshot atomic. Without this, a chain could
	// arm or finish in the gap between two separately-scoped locks,
	// producing a combined result (e.g. active:false with a stale
	// engine attribution) that was never true at any single instant.
	std::lock_guard<std::mutex> pic_lock(pending_mutex);
	std::lock_guard<std::mutex> frame_lock(frame_replay_mutex);

	const bool pic_active       = !pending_events.empty();
	const size_t pic_total      = pending_total;
	const size_t pic_dispatched = pending_dispatched;
	const double pic_drift_ms   = pending_drift_ms;
	const double pic_elapsed_ms =
	        pic_active ? std::chrono::duration<double, std::milli>(
	                             std::chrono::steady_clock::now() - replay_start_wall)
	                             .count()
	                   : pending_elapsed_ms;

	const bool fr_active       = frame_replay_active;
	const size_t fr_total      = frame_pending_total;
	const size_t fr_dispatched = frame_pending_dispatched;
	const double fr_drift_ms   = frame_drift_ms;
	const double fr_elapsed_ms = fr_active
	                                   ? std::chrono::duration<double, std::milli>(
	                                             std::chrono::steady_clock::now() -
	                                             frame_replay_start_wall)
	                                             .count()
	                                   : frame_elapsed_ms;

	ReplayStatus status;

	if (pic_active && fr_active) {
		// Two independent POST /input/sequence calls (one with frame
		// data, one without) can each arm their own chain - each
		// engine only checks its own state, not the other's. Merge
		// rather than pick one arbitrarily, so an agent that manages
		// to hit this edge case at least sees both chains' progress
		// instead of one going silently unreported.
		status.active     = true;
		status.engine     = "mixed";
		status.total      = pic_total + fr_total;
		status.dispatched = pic_dispatched + fr_dispatched;
		status.elapsed_ms = std::max(pic_elapsed_ms, fr_elapsed_ms);
		// Whichever chain is further off schedule, not arbitrarily the
		// PIC one - a caller checking drift wants the worse-behaving
		// chain, same reasoning as elapsed_ms's max() above.
		status.drift_ms = std::abs(pic_drift_ms) >= std::abs(fr_drift_ms)
		                        ? pic_drift_ms
		                        : fr_drift_ms;
	} else if (pic_active) {
		status.active     = true;
		status.engine     = "pic";
		status.total      = pic_total;
		status.dispatched = pic_dispatched;
		status.elapsed_ms = pic_elapsed_ms;
		status.drift_ms   = pic_drift_ms;
	} else if (fr_active) {
		status.active     = true;
		status.engine     = "frame";
		status.total      = fr_total;
		status.dispatched = fr_dispatched;
		status.elapsed_ms = fr_elapsed_ms;
		status.drift_ms   = fr_drift_ms;
	} else {
		// Neither chain is active: attribute to whichever one last
		// ran, so a status check right after completion (or a stall
		// abort) still reports the finished run's numbers instead of
		// an all-zero result that looks like nothing ever happened.
		std::lock_guard<std::mutex> lock(last_engine_mutex);
		status.engine = last_engine;
		if (last_engine == "frame") {
			status.total      = fr_total;
			status.dispatched = fr_dispatched;
			status.elapsed_ms = fr_elapsed_ms;
			status.drift_ms   = fr_drift_ms;
		} else if (last_engine == "pic") {
			status.total      = pic_total;
			status.dispatched = pic_dispatched;
			status.elapsed_ms = pic_elapsed_ms;
			status.drift_ms   = pic_drift_ms;
		}
	}

	append_held_names(pending_held, status.held_keys, status.held_buttons);
	append_held_names(frame_held, status.held_keys, status.held_buttons);
	{
		std::lock_guard<std::mutex> lock(left_held_mutex);
		append_held_names(left_held, status.held_keys, status.held_buttons);
	}

	status.current_frame = GFX_GetRenderedFrameCount();
	return status;
}

void ReplayDispatchFrame(uint64_t current_frame)
{
	check_pic_chain_alive();

	if (!frame_replay_active) {
		return;
	}

	std::lock_guard<std::mutex> lock(frame_replay_mutex);

	const auto maybe_relative_frame = ReplayRelativeFrame(frame_replay_armed_at,
	                                                      current_frame);
	if (!maybe_relative_frame) {
		return;
	}
	const auto relative_frame   = *maybe_relative_frame;
	int dispatched_this_frame   = 0;
	double last_dispatched_t_ms = 0;
	bool stuck_on_backpressure  = false;

	while (!frame_pending_events.empty() &&
	       frame_pending_events.front().frame <= relative_frame &&
	       dispatched_this_frame < 500) {
		const auto& ev = frame_pending_events.front();

		// Hold key events until the keyboard buffer has room
		if (ev.type == InputEvent::Type::Key &&
		    KEYBOARD_GetBufferFreeSlots() < 2) {
			stuck_on_backpressure = true;
			break;
		}

		auto dispatched_ev = ev;
		frame_pending_events.pop();
		++frame_pending_dispatched;
		++dispatched_this_frame;
		last_dispatched_t_ms = dispatched_ev.t_ms;

		dispatch_input_event(dispatched_ev, frame_held);

		// OSD feedback for visible replay events
		if (dispatched_ev.type == InputEvent::Type::Key &&
		    dispatched_ev.pressed) {
			auto it = key_id_to_name.find(dispatched_ev.key);
			if (it != key_id_to_name.end()) {
				OSD_ShowCommand("replay: " + it->second,
				                current_frame);
			}
		} else if (dispatched_ev.type == InputEvent::Type::MouseButton) {
			std::string label = dispatched_ev.pressed
			                          ? "replay: click "
			                          : "replay: release ";
			OSD_ShowCommand(label + dispatched_ev.button, current_frame);
		}
	}

	if (dispatched_this_frame > 0) {
		const double wall_ms = std::chrono::duration<double, std::milli>(
		                               std::chrono::steady_clock::now() -
		                               frame_replay_start_wall)
		                               .count();
		const double expected_ms = last_dispatched_t_ms -
		                           frame_replay_first_t_ms;
		const double wall_drift  = wall_ms - expected_ms;

		frame_elapsed_ms = wall_ms;
		frame_drift_ms   = wall_drift;

		if (frame_pending_dispatched % 100 == 0 ||
		    dispatched_this_frame >= 10) {
			LOG_MSG("REPLAY frame %llu: %d events (%zu/%zu), "
			        "wall=%.1fms expected=%.1fms drift=%+.1fms",
			        static_cast<unsigned long long>(relative_frame),
			        dispatched_this_frame,
			        frame_pending_dispatched,
			        frame_pending_total,
			        wall_ms,
			        expected_ms,
			        wall_drift);
		}
	}

	// dispatched_this_frame > 0 means the front event blocking now (if
	// any) had genuine progress dispatch ahead of it, so it isn't the
	// same stall a previous call may have started timing - start its
	// clock fresh rather than inheriting an unrelated event's elapsed
	// stuck time. Without this, a chain throttled to ~1 event per frame
	// by keyboard backpressure - genuine, continuous progress - would
	// look stuck on every single call (some events dispatch, then the
	// next due one blocks) and self-abort after ReplayStallThresholdMs
	// despite never actually being wedged.
	if (dispatched_this_frame > 0) {
		frame_backpressure_since_ms.reset();
	}

	if (stuck_on_backpressure) {
		// Emulated time, same as the PIC engine: no frames are
		// rendered while paused or stopped in the debugger, but the
		// wall clock would still have run across that gap.
		const auto now_ms = PIC_FullIndex();
		if (!frame_backpressure_since_ms) {
			frame_backpressure_since_ms = now_ms;
		} else if (now_ms - *frame_backpressure_since_ms >=
		           ReplayStallThresholdMs) {
			const auto dropped = frame_pending_events.size();
			std::queue<InputEvent>().swap(frame_pending_events);
			frame_replay_active = false;
			frame_backpressure_since_ms.reset();
			frame_elapsed_ms = std::chrono::duration<double, std::milli>(
			                           std::chrono::steady_clock::now() -
			                           frame_replay_start_wall)
			                           .count();
			release_held(frame_held);
			mark_last_engine("frame");
			TITLEBAR_NotifyApiReplayStatus(false);
			OSD::OsdManager::Instance().SetIcon(OSD::IconId::ReplayActive,
			                                    false);
			LOG_WARNING(
			        "REPLAY (frame): chain aborted, stuck %.0fms "
			        "waiting for keyboard buffer space - %zu event(s) "
			        "never dispatched (%zu/%zu total)",
			        ReplayStallThresholdMs,
			        dropped,
			        frame_pending_dispatched,
			        frame_pending_total);
			return;
		}
	}

	if (dispatched_this_frame >= 500) {
		LOG_WARNING("WEBSERVER: Replay frame %llu hit 500-event cap",
		            static_cast<unsigned long long>(relative_frame));
	}

	if (frame_pending_events.empty()) {
		frame_replay_active = false;
		// Same hand-over as the PIC engine: keys the sequence left
		// down on purpose stay down.
		keep_held_after_completion(frame_held);
		TITLEBAR_NotifyApiReplayStatus(false);
		OSD::OsdManager::Instance().SetIcon(OSD::IconId::ReplayActive, false);
		const double wall_ms = std::chrono::duration<double, std::milli>(
		                               std::chrono::steady_clock::now() -
		                               frame_replay_start_wall)
		                               .count();
		const double expected_ms = last_dispatched_t_ms -
		                           frame_replay_first_t_ms;
		const double wall_drift  = wall_ms - expected_ms;
		frame_elapsed_ms         = wall_ms;
		frame_drift_ms           = wall_drift;
		mark_last_engine("frame");
		LOG_MSG("REPLAY (frame) complete: %zu/%zu events, %llu frames, "
		        "wall=%.1fms expected=%.1fms drift=%+.1fms",
		        frame_pending_dispatched,
		        frame_pending_total,
		        static_cast<unsigned long long>(relative_frame),
		        wall_ms,
		        expected_ms,
		        wall_drift);
	}
}

// --- Mouse position (INT 33h driver only, see mouse.h) ---

void MouseGetPositionCommand::Execute()
{
	const auto position = MOUSEDOS_GetPosition();
	driver_started      = position.has_value();
	if (position) {
		x = position->x;
		y = position->y;
	}

	const auto buttons = MOUSEDOS_GetButtons();
	if (buttons) {
		button_left   = buttons->left;
		button_right  = buttons->right;
		button_middle = buttons->middle;
	}
}

void MouseGetPositionCommand::Get(const httplib::Request&, httplib::Response& res)
{
	MouseGetPositionCommand cmd;
	cmd.WaitForCompletion();

	json buttons;
	buttons["left"]   = cmd.button_left;
	buttons["right"]  = cmd.button_right;
	buttons["middle"] = cmd.button_middle;

	json result;
	result["driver_started"] = cmd.driver_started;
	result["x"]              = cmd.x;
	result["y"]              = cmd.y;
	result["buttons"]        = buttons;
	send_json(res, result);
}

void MouseSetPositionCommand::Execute()
{
	if (!MOUSEDOS_SetPosition(x, y)) {
		error = "DOS mouse driver not started, or guest is running "
		        "Windows in 386 Enhanced mode";
		return;
	}

	// Report back what was actually applied: limit_coordinates() inside
	// MOUSEDOS_SetPosition may have clamped the request to the driver's
	// current min/max range, and get_pos_x()/get_pos_y() (via
	// MOUSEDOS_GetPosition) floor it further to the driver's position
	// granularity regardless of clamping.
	const auto position = MOUSEDOS_GetPosition();
	if (position) {
		applied_x = position->x;
		applied_y = position->y;
	}
}

void MouseSetPositionCommand::Post(const httplib::Request& req, httplib::Response& res)
{
	auto body = json::parse(req.body);

	if (!body.contains("x") || !body.contains("y")) {
		res.status = 400;
		json err;
		err["error"] = "Missing 'x' or 'y'";
		send_json(res, err);
		return;
	}

	uint16_t x = 0;
	uint16_t y = 0;
	if (!parse_mouse_coordinate(body["x"], "x", res, x) ||
	    !parse_mouse_coordinate(body["y"], "y", res, y)) {
		return;
	}

	MouseSetPositionCommand cmd(x, y);
	cmd.WaitForCompletion();

	if (!cmd.error.empty()) {
		res.status = 409;
		json err;
		err["error"] = cmd.error;
		send_json(res, err);
		return;
	}

	json result;
	result["status"] = "ok";
	result["x"]      = cmd.applied_x;
	result["y"]      = cmd.applied_y;
	send_json(res, result);
}

// --- Input Type (text injection over REST) ---

std::vector<InputEvent> ExpandTextToEvents(const std::string_view text,
                                           const double cps)
{
	const double rate_cps = (cps > 0.0) ? cps : 30.0;
	const double step_ms  = 1000.0 / rate_cps;

	std::vector<InputEvent> events;
	double t_ms = 0;

	for (const auto stroke : Lua::TextToStrokes(text)) {
		auto push = [&](KBD_KEYS key, bool pressed) {
			InputEvent ev = {};
			ev.t_ms       = t_ms;
			ev.type       = InputEvent::Type::Key;
			ev.key        = static_cast<int>(key);
			ev.pressed    = pressed;
			events.push_back(ev);
		};

		if (stroke.shift) {
			push(KBD_leftshift, true);
		}
		push(stroke.key, true);
		push(stroke.key, false);
		if (stroke.shift) {
			push(KBD_leftshift, false);
		}
		t_ms += step_ms;
	}
	return events;
}

void InputTypeCommand::Execute()
{
	InputSequenceCommand seq(std::move(events), /*has_frame_data=*/false);
	seq.Execute();
	error           = seq.error;
	schedule_failed = seq.schedule_failed;
}

void InputTypeCommand::Post(const httplib::Request& req, httplib::Response& res)
{
	auto body = json::parse(req.body);

	if (!body.contains("text") || !body["text"].is_string()) {
		res.status = 400;
		json err;
		err["error"] = "Missing or invalid 'text' string";
		send_json(res, err);
		return;
	}

	const auto text = body["text"].get<std::string>();

	if (text.size() > MaxTypedTextChars) {
		res.status = 400;
		json err;
		err["error"] = "Text too long (max " +
		               std::to_string(MaxTypedTextChars) + " chars)";
		send_json(res, err);
		return;
	}

	const double cps = body.value("cps", 30.0);

	if (!IsValidTypingCps(cps)) {
		res.status = 400;
		json err;
		err["error"] = "'cps' must be between " +
		               std::to_string(MinTypingCps) + " and " +
		               std::to_string(MaxTypingCps);
		send_json(res, err);
		return;
	}

	// Characters with no key on the US layout are dropped by the
	// expansion, so 'chars' alone overstates what gets typed.
	const auto typed = Lua::TextToStrokes(text).size();

	InputTypeCommand cmd(ExpandTextToEvents(text, cps));
	cmd.WaitForCompletion(5000);

	if (!cmd.error.empty()) {
		send_replay_start_error(res, cmd.error, cmd.schedule_failed);
		return;
	}

	json result;
	result["status"]  = "ok";
	result["chars"]   = text.size();
	result["typed"]   = typed;
	result["skipped"] = text.size() - typed;
	send_json(res, result);
}

} // namespace Webserver
