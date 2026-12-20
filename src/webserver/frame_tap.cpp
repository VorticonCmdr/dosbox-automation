// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "webserver/private/frame_tap.h"

#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace Webserver {

FrameSource ParseFrameSource(const std::string& value)
{
	if (value.empty() || value == "raw") {
		return FrameSource::Raw;
	}
	if (value == "rendered") {
		return FrameSource::Rendered;
	}
	throw std::invalid_argument("mode must be 'raw' or 'rendered'");
}

// The GL backend reads the backbuffer bottom-up; consumers of the tap
// (the image encoders) expect top-down rows, so normalize here where
// the flip flag is still known to be trustworthy.
static void flip_rows_in_place(RenderedImage& image)
{
	if (image.pitch <= 0 || image.params.height < 2) {
		return;
	}
	const auto pitch = static_cast<size_t>(image.pitch);
	std::vector<uint8_t> row(pitch);

	auto* top    = image.image_data;
	auto* bottom = image.image_data +
	               static_cast<size_t>(image.params.height - 1) * pitch;

	while (top < bottom) {
		std::memcpy(row.data(), top, pitch);
		std::memcpy(top, bottom, pitch);
		std::memcpy(bottom, row.data(), pitch);
		top += pitch;
		bottom -= pitch;
	}
	image.is_flipped_vertically = false;
}

RenderedFrameTap::~RenderedFrameTap()
{
	if (has_frame) {
		frame.free();
	}
}

std::optional<RenderedImage> RenderedFrameTap::RequestAndWait(
        const std::chrono::milliseconds timeout)
{
	const auto deadline = std::chrono::steady_clock::now() + timeout;

	std::unique_lock lock(state_mutex);

	if (is_shut_down) {
		return std::nullopt;
	}
	if (num_callers >= MaxFrameTapCallers) {
		throw TooManyFrameRequests(
		        "Too many concurrent rendered frame requests (max " +
		        std::to_string(MaxFrameTapCallers) + ")");
	}

	// Runs before the lock is released, on every way out
	struct CallerSlot {
		int& count;
		explicit CallerSlot(int& count) : count(count)
		{
			++count;
		}
		~CallerSlot()
		{
			--count;
		}
	};
	const CallerSlot slot(num_callers);

	// One request in flight at a time; a concurrent caller queues up
	// here and issues its own request afterwards. The queue shares the
	// caller's deadline: a mutex here would let a caller that was
	// promised two seconds sit behind three others for eight.
	turn_cv.wait_until(lock, deadline, [&] {
		return !is_request_in_flight || is_shut_down;
	});
	if (is_request_in_flight || is_shut_down) {
		return std::nullopt;
	}

	is_request_in_flight = true;
	has_frame            = false;
	requested            = true;

	delivered_cv.wait_until(lock, deadline, [&] {
		return has_frame || is_shut_down;
	});

	requested            = false;
	is_request_in_flight = false;
	turn_cv.notify_one();

	if (!has_frame) {
		return std::nullopt;
	}

	has_frame   = false;
	auto result = frame;
	frame       = {};
	return result;
}

void RenderedFrameTap::Shutdown()
{
	{
		const std::lock_guard lock(state_mutex);
		is_shut_down = true;
	}
	turn_cv.notify_all();
	delivered_cv.notify_all();
}

bool RenderedFrameTap::IsRequested() const
{
	return requested.load(std::memory_order_relaxed);
}

void RenderedFrameTap::Deliver(const RenderedImage& image)
{
	if (!requested.load(std::memory_order_relaxed)) {
		return;
	}

	std::lock_guard lock(state_mutex);
	if (!requested || has_frame) {
		return;
	}

	frame = image.deep_copy();
	if (frame.is_flipped_vertically) {
		flip_rows_in_place(frame);
	}
	has_frame = true;
	delivered_cv.notify_one();
}

RenderedFrameTap& GetRenderedFrameTap()
{
	static RenderedFrameTap tap;
	return tap;
}

bool RenderedFrameRequested()
{
	return GetRenderedFrameTap().IsRequested();
}

void DeliverRenderedFrame(const RenderedImage& image)
{
	GetRenderedFrameTap().Deliver(image);
}

} // namespace Webserver
