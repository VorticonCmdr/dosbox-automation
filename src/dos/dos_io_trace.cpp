// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "dos/dos_io_trace.h"

#include <algorithm>

#include "utils/checks.h"

CHECK_NARROWING();

namespace DosIoTrace {

Recorder recorder = {};

StartResult Recorder::Start(const int new_limit)
{
	if (is_active) {
		return StartResult::AlreadyActive;
	}
	if (new_limit < 1 || new_limit > MaxSamples) {
		return StartResult::InvalidLimit;
	}
	samples.clear();
	samples.reserve(static_cast<size_t>(new_limit));
	limit     = new_limit;
	dropped   = 0;
	is_active = true;
	++session_id;
	return StartResult::Started;
}

void Recorder::Stop()
{
	is_active = false;
}

void Recorder::Clear()
{
	is_active = false;
	limit     = 0;
	dropped   = 0;
	// clear() alone would keep the allocation
	samples = {};
}

void Recorder::Record(const Sample& sample)
{
	if (!is_active || sample.session_id != session_id) {
		return;
	}
	if (samples.size() >= static_cast<size_t>(limit)) {
		++dropped;
		return;
	}
	samples.push_back(sample);
}

Status Recorder::GetStatus() const
{
	Status status     = {};
	status.is_active  = is_active;
	status.limit      = limit;
	status.saved      = static_cast<int>(samples.size());
	status.dropped    = dropped;
	status.session_id = session_id;
	return status;
}

std::span<const Sample> Recorder::Samples(const int first, const int max_count) const
{
	const auto saved = static_cast<int>(samples.size());
	if (first < 0 || first >= saved || max_count <= 0) {
		return {};
	}
	const auto count = std::min(max_count, saved - first);
	return std::span<const Sample>(samples).subspan(static_cast<size_t>(first),
	                                                static_cast<size_t>(count));
}

} // namespace DosIoTrace
