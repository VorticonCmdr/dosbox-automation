// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#ifndef DOSBOX_WEBSERVER_FRAME_TAP_H
#define DOSBOX_WEBSERVER_FRAME_TAP_H

#include "misc/rendered_image.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>

namespace Webserver {

enum class FrameSource : uint8_t { Raw, Rendered };

// Parses the frame endpoint's "mode" parameter. Empty selects Raw.
// Throws std::invalid_argument on anything else.
FrameSource ParseFrameSource(const std::string& value);

// Callers inside RequestAndWait at once, the one being served included.
// Each can hold an httplib worker for its full timeout while nothing is
// presented, so the number has to stay well below the worker count.
constexpr int MaxFrameTapCallers = 4;

// Thrown by RequestAndWait when MaxFrameTapCallers are already inside
class TooManyFrameRequests : public std::runtime_error {
public:
	using std::runtime_error::runtime_error;
};

// One-shot handoff of a rendered (post-shader) frame from the present
// path to a waiting webserver request. The present thread's cost while
// nothing is requested is a single relaxed atomic load.
class RenderedFrameTap {
public:
	RenderedFrameTap() = default;
	~RenderedFrameTap();

	RenderedFrameTap(const RenderedFrameTap&)            = delete;
	RenderedFrameTap& operator=(const RenderedFrameTap&) = delete;

	// Webserver thread. Blocks until a frame is delivered or the
	// timeout elapses. The returned image is owned by the caller,
	// stored top-down, and must be free()d. Concurrent callers are
	// serialized; each gets its own frame. The timeout runs from the
	// call, so time spent queued behind other callers counts. Throws
	// TooManyFrameRequests instead of queuing a caller past
	// MaxFrameTapCallers. Returns nullopt at once after Shutdown().
	std::optional<RenderedImage> RequestAndWait(std::chrono::milliseconds timeout);

	// Any thread. Wakes every caller of RequestAndWait and makes later
	// calls return immediately. There is no way back: it is for the
	// webserver's teardown, after which nothing presents frames.
	void Shutdown();

	// Present thread. Cheap check whether a request is pending.
	bool IsRequested() const;

	// Present thread. Deep-copies the image for the waiter; the
	// caller keeps ownership of its own buffer. No-op when nothing
	// is requested.
	void Deliver(const RenderedImage& image);

private:
	std::mutex state_mutex               = {};
	std::condition_variable turn_cv      = {};
	std::condition_variable delivered_cv = {};
	std::atomic<bool> requested          = false;
	int num_callers                      = 0;
	bool is_request_in_flight            = false;
	bool is_shut_down                    = false;
	bool has_frame                       = false;
	RenderedImage frame                  = {};
};

RenderedFrameTap& GetRenderedFrameTap();

// Thin wrappers for the GUI layer, which forward-declares these
// instead of including webserver headers
bool RenderedFrameRequested();
void DeliverRenderedFrame(const RenderedImage& image);

} // namespace Webserver

#endif // DOSBOX_WEBSERVER_FRAME_TAP_H
