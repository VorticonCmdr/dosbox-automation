// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#ifndef DOSBOX_WEBSERVER_CPU_H
#define DOSBOX_WEBSERVER_CPU_H

#include "webserver/bridge.h"

#include <string>
#include <string_view>

#include "http/http.h"
#include "json/json.h"

namespace Webserver {

enum class RegClass { General, Segment, Unknown };

struct RegisterRef {
	RegClass reg_class = RegClass::Unknown;
	int index          = -1;
};

RegisterRef RegisterKind(std::string_view name);

enum class RegisterWriteResult {
	Ok,
	// Protected mode: the selector failed the checks a MOV to that
	// segment register makes (outside its descriptor table, wrong type or
	// privilege, segment not present). The guest would get #GP, #SS or
	// #NP for it.
	SelectorRejected,
	// Protected mode: CS cannot be loaded like a data segment. It takes
	// a far transfer, which also changes CPL and the code size.
	CodeSegmentRefused,
	// Protected mode with paging: the selector's descriptor is on a page
	// the guest has not mapped, so it cannot be checked.
	DescriptorNotPresent,
};

struct RegisterWriteFailure {
	httplib::StatusCode status  = httplib::StatusCode::Conflict_409;
	std::string_view error_code = {};
	std::string_view message    = {};
};

// How a result other than Ok is reported to API callers.
RegisterWriteFailure DescribeRegisterWriteFailure(RegisterWriteResult result);

// Writes value through an already-resolved RegisterRef (RegisterKind's
// result). ref.reg_class must not be RegClass::Unknown, which the caller
// has rejected already. Shared with BatchCommand (batch.cpp) so both
// write through the same index mapping.
//
// A segment register in protected mode is loaded the way the guest's own
// MOV would load it, checks included. On any result other than Ok the
// register and the CPU's pending-exception bookkeeping are unchanged.
// In real and virtual 8086 mode every segment register, CS included,
// takes any value.
//
// Emulation thread only.
RegisterWriteResult WriteRegisterValue(RegisterRef ref, uint32_t value);

struct Registers {
	uint32_t eax   = 0;
	uint32_t ebx   = 0;
	uint32_t ecx   = 0;
	uint32_t edx   = 0;
	uint32_t esi   = 0;
	uint32_t edi   = 0;
	uint32_t esp   = 0;
	uint32_t ebp   = 0;
	uint32_t eip   = 0;
	uint32_t flags = 0;
	uint16_t cs    = 0;
	uint16_t ds    = 0;
	uint16_t es    = 0;
	uint16_t ss    = 0;
	uint16_t fs    = 0;
	uint16_t gs    = 0;

	void load();
};
// This could be done with reflection, but msvc (as of version 19.50.35723)
// just keeps running into random internal errors and crashes...
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Registers, eax, ebx, ecx, edx, esi, edi, esp,
                                   ebp, eip, flags, cs, ds, es, ss, fs, gs)

class CpuStateCommand : public Command {
public:
	void Execute() override;
	static void Get(const httplib::Request&, httplib::Response&);

private:
	Registers regs = {};
};

class WriteRegisterCommand : public Command {
public:
	WriteRegisterCommand(std::string name, uint32_t value)
	        : name(std::move(name)),
	          value(value)
	{}

	void Execute() override;
	static void Put(const httplib::Request& req, httplib::Response& res);

private:
	std::string name           = {};
	uint32_t value             = 0;
	RegisterWriteResult result = RegisterWriteResult::Ok;
};

} // namespace Webserver

#endif // DOSBOX_WEBSERVER_CPU_H
