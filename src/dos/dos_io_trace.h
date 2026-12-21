// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#ifndef DOSBOX_DOS_IO_TRACE_H
#define DOSBOX_DOS_IO_TRACE_H

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "dos/dos.h"

// A bounded journal of the file reads (INT 21h AH=3Fh) and seeks (AH=42h)
// the guest makes, with the CPU cycle budget around each call. It exists
// to study how the read handler's cycle accounting behaves for a program.
// docs/dos-io-trace.md describes the fields.
//
// Recording only looks: it writes nothing to the guest and changes neither
// registers nor the cycle budget.
//
// Emulation thread only.
namespace DosIoTrace {

enum class Kind { Read, Seek };

// Return address of the INT 21h call
struct Caller {
	uint16_t cs = 0;
	uint16_t ip = 0;
};

// The drive behind the file handle
struct Disk {
	uint8_t drive   = 0;
	DiskType type   = DiskType::HardDisk;
	DiskSpeed speed = DiskSpeed::Maximum;
};

struct Sample {
	// The recording that was running when the call began. A disk delay
	// runs the machine, and with it the REST commands, in the middle of
	// a call: the recording can be gone or replaced by the time the call
	// ends, and Record() then leaves the sample out.
	int64_t session_id = 0;

	Kind kind = Kind::Read;

	// AL of a seek, as the guest passed it
	uint8_t seek_origin = 0;

	uint16_t handle = 0;

	// Empty when the interrupt frame could not be read without
	// touching guest state
	std::optional<Caller> caller = {};

	// CX of a read, CX:DX of a seek
	uint32_t raw_request = 0;

	// What the handler works with: a read is cut down so that it ends
	// inside the buffer's segment
	uint32_t request = 0;

	// Bytes read or the new file position. The DOS error code when
	// the call failed.
	uint32_t result = 0;
	bool success    = false;

	// Empty when the handle is not a file on a drive
	std::optional<Disk> disk = {};

	// CPU_Cycles before the file operation, after it and its disk
	// delay, and after the handler's charge for the bytes read
	int cycles_before_io     = 0;
	int cycles_before_modify = 0;
	int cycles_after         = 0;

	// CPU_CycleLeft before the file operation
	int cycle_left = 0;

	// PIC_FullIndex() around the call
	double pic_before_ms = 0.0;
	double pic_after_ms  = 0.0;
};

enum class StartResult { Started, AlreadyActive, InvalidLimit };

struct Status {
	bool is_active  = false;
	int limit       = 0;
	int saved       = 0;
	int64_t dropped = 0;

	// Counts the recordings started in this process, so 0 means none
	// yet. Stays at the last value after Stop() and Clear().
	int64_t session_id = 0;
};

class Recorder {
public:
	static constexpr int MaxSamples   = 4096;
	static constexpr int DefaultLimit = MaxSamples;

	// Starts an empty journal of up to 'limit' samples. All storage is
	// allocated here, so Record() never allocates.
	StartResult Start(int limit);

	// Ends the recording and keeps what was saved for reading
	void Stop();

	// Ends the recording and releases the journal
	void Clear();

	bool IsActive() const
	{
		return is_active;
	}

	// For Sample::session_id
	int64_t SessionId() const
	{
		return session_id;
	}

	// Keeps the first 'limit' samples. Later ones are counted as
	// dropped: a journal with a hole at the end is easier to reason
	// about than one whose start was overwritten. A sample of another
	// session is ignored.
	void Record(const Sample& sample);

	Status GetStatus() const;

	// Up to 'max_count' saved samples from index 'first' on. Empty for
	// a 'first' past the end or negative arguments. Valid until the
	// next Start() or Clear().
	std::span<const Sample> Samples(int first, int max_count) const;

private:
	std::vector<Sample> samples = {};
	bool is_active              = false;
	int limit                   = 0;
	int64_t dropped             = 0;
	int64_t session_id          = 0;
};

// The journal DOS_21Handler feeds
extern Recorder recorder;

} // namespace DosIoTrace

#endif // DOSBOX_DOS_IO_TRACE_H
