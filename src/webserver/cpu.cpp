// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "private/cpu.h"
#include "bridge.h"
#include "guest_memory.h"
#include "private/json_int.h"
#include "webserver.h"

#include "base64/base64.h"
#include "http/http.h"
#include "json/json.h"

#include "cpu/cpu.h"
#include "cpu/registers.h"
#include "misc/support.h"

#include <array>
#include <iterator>
#include <optional>
#include <unordered_map>

using json = nlohmann::json;

namespace Webserver {

void Registers::load()
{
	this->eax   = reg_eax;
	this->ebx   = reg_ebx;
	this->ecx   = reg_ecx;
	this->edx   = reg_edx;
	this->esi   = reg_esi;
	this->edi   = reg_edi;
	this->esp   = reg_esp;
	this->ebp   = reg_ebp;
	this->eip   = reg_eip;
	this->flags = reg_flags;
	this->cs    = SegValue(SegNames::cs);
	this->ds    = SegValue(SegNames::ds);
	this->es    = SegValue(SegNames::es);
	this->ss    = SegValue(SegNames::ss);
	this->fs    = SegValue(SegNames::fs);
	this->gs    = SegValue(SegNames::gs);
}

void CpuStateCommand::Execute()
{
	regs.load();
	LOG_DEBUG("API: CpuStateCommand()");
}

void CpuStateCommand::Get(const httplib::Request&, httplib::Response& res)
{
	CpuStateCommand cmd;
	cmd.WaitForCompletion();

	json j;
	j["registers"] = cmd.regs;
	send_json(res, j);
}

RegisterRef RegisterKind(const std::string_view name)
{
	struct Entry {
		RegClass reg_class;
		int index;
	};

	static const std::unordered_map<std::string_view, Entry> lookup = {
	        {"eax", {RegClass::General, 0}},
	        {"ebx", {RegClass::General, 1}},
	        {"ecx", {RegClass::General, 2}},
	        {"edx", {RegClass::General, 3}},
	        {"esi", {RegClass::General, 4}},
	        {"edi", {RegClass::General, 5}},
	        {"esp", {RegClass::General, 6}},
	        {"ebp", {RegClass::General, 7}},
	        { "cs", {RegClass::Segment, 0}},
	        { "ds", {RegClass::Segment, 1}},
	        { "es", {RegClass::Segment, 2}},
	        { "ss", {RegClass::Segment, 3}},
	        { "fs", {RegClass::Segment, 4}},
	        { "gs", {RegClass::Segment, 5}},
	};

	auto it = lookup.find(name);
	if (it != lookup.end()) {
		return {it->second.reg_class, it->second.index};
	}
	return {RegClass::Unknown, -1};
}

RegisterWriteFailure DescribeRegisterWriteFailure(const RegisterWriteResult result)
{
	switch (result) {
	case RegisterWriteResult::Ok: break;
	case RegisterWriteResult::SelectorRejected:
		return {httplib::StatusCode::Conflict_409,
		        "selector_rejected",
		        "The guest is in protected mode and this selector cannot "
		        "be loaded into that segment register; the register is "
		        "unchanged"};
	case RegisterWriteResult::CodeSegmentRefused:
		return {httplib::StatusCode::Conflict_409,
		        "cs_write_unsupported",
		        "CS cannot be written while the guest is in protected "
		        "mode; the register is unchanged"};
	case RegisterWriteResult::DescriptorNotPresent:
		return {httplib::StatusCode::Conflict_409,
		        GuestMemory::PageNotPresentCode,
		        "The selector's descriptor is on a page the guest has not "
		        "mapped (page not present); the register is unchanged"};
	}
	return {httplib::StatusCode::InternalServerError_500, "unknown", "Unknown error"};
}

namespace {

// 80386 Programmer's Reference Manual, section 5.1: a segment descriptor
// is eight bytes, with the base in bytes 2-4 and 7.
constexpr uint32_t DescriptorBytes = 8;

constexpr uint32_t SelectorIndexMask  = 0xfff8;
constexpr uint32_t SelectorTableLdt   = 0x4;
constexpr uint32_t SelectorWithoutRpl = 0xfffc;

bool ProtectedMode()
{
	return cpu.pmode && !(reg_flags & FLAG_VM);
}

// Linear address of the descriptor a selector names. The GDT's own entry
// for the LDT is read to find the LDT; nullopt when that is not mapped.
std::optional<uint32_t> DescriptorAddress(const uint32_t selector)
{
	const auto offset = selector & SelectorIndexMask;
	if (!(selector & SelectorTableLdt)) {
		return static_cast<uint32_t>(cpu.gdt.GetBase()) + offset;
	}
	const auto ldt_entry = static_cast<uint32_t>(cpu.gdt.GetBase()) +
	                       (static_cast<uint32_t>(cpu.gdt.SLDT()) &
	                        SelectorIndexMask);
	std::array<uint8_t, DescriptorBytes> raw = {};
	if (!GuestMemory::Read(ldt_entry, raw)) {
		return std::nullopt;
	}
	const auto ldt_base = static_cast<uint32_t>(raw[2]) |
	                      (static_cast<uint32_t>(raw[3]) << 8) |
	                      (static_cast<uint32_t>(raw[4]) << 16) |
	                      (static_cast<uint32_t>(raw[7]) << 24);
	return ldt_base + offset;
}

// CPU_SetSegGeneral reads the descriptor with the paged accessors, which
// raise a page fault in the guest when its page is not present.
//
// For an LDT selector this goes by the LDT base in the GDT, while the CPU
// uses the base it cached at LLDT. A guest that has since rewritten that
// GDT entry without reloading LDTR is not covered.
bool DescriptorReadable(const uint32_t selector)
{
	// Decided without a table read: the null selector, and a GDT
	// selector past the table's limit.
	if ((selector & SelectorWithoutRpl) == 0) {
		return true;
	}
	if (!(selector & SelectorTableLdt) &&
	    (selector & SelectorIndexMask) >= cpu.gdt.GetLimit()) {
		return true;
	}
	const auto address = DescriptorAddress(selector);
	return address && GuestMemory::IsMapped(*address, DescriptorBytes);
}

RegisterWriteResult WriteSegmentRegister(const SegNames seg, const uint32_t value)
{
	if (ProtectedMode()) {
		if (seg == SegNames::cs) {
			return RegisterWriteResult::CodeSegmentRefused;
		}
		if (!DescriptorReadable(value)) {
			return RegisterWriteResult::DescriptorNotPresent;
		}
	}

	// A refused load leaves its #GP/#SS/#NP here for the CPU core to
	// raise. Nothing will raise this one, and the guest may be between
	// preparing an exception of its own and taking it.
	const auto saved_exception = cpu.exception;
	if (CPU_SetSegGeneral(seg, value)) {
		cpu.exception = saved_exception;
		return RegisterWriteResult::SelectorRejected;
	}
	return RegisterWriteResult::Ok;
}

} // namespace

RegisterWriteResult WriteRegisterValue(const RegisterRef ref, const uint32_t value)
{
	if (ref.reg_class == RegClass::General) {
		// Map index to the lvalue reference
		uint32_t* regs[] = {&reg_eax,
		                    &reg_ebx,
		                    &reg_ecx,
		                    &reg_edx,
		                    &reg_esi,
		                    &reg_edi,
		                    &reg_esp,
		                    &reg_ebp};
		// RegisterKind's table is the only source of ref.index; this
		// only fires if a future edit adds a General entry there
		// without growing regs[] to match - loud in a debug build
		// rather than a silent out-of-bounds access in release.
		assertm(ref.index >= 0 &&
		                static_cast<size_t>(ref.index) < std::size(regs),
		        "RegisterKind's General index out of sync with "
		        "WriteRegisterValue's regs[]");
		*regs[ref.index] = value;
		return RegisterWriteResult::Ok;
	}
	if (ref.reg_class == RegClass::Segment) {
		static constexpr SegNames seg_names[] = {
		        SegNames::cs,
		        SegNames::ds,
		        SegNames::es,
		        SegNames::ss,
		        SegNames::fs,
		        SegNames::gs,
		};
		assertm(ref.index >= 0 && static_cast<size_t>(ref.index) <
		                                  std::size(seg_names),
		        "RegisterKind's Segment index out of sync with "
		        "WriteRegisterValue's seg_names[]");
		return WriteSegmentRegister(seg_names[ref.index], value);
	}
	return RegisterWriteResult::Ok;
}

void WriteRegisterCommand::Execute()
{
	auto ref = RegisterKind(name);

	if (ref.reg_class == RegClass::Unknown) {
		error = "Unknown register: " + name;
		return;
	}

	result = WriteRegisterValue(ref, value);
}

void WriteRegisterCommand::Put(const httplib::Request& req, httplib::Response& res)
{
	auto j = json::parse(req.body);

	RequireJsonObject(j);

	const auto name  = RequireJsonString(j, "register");
	const auto value = RequireJsonInt<uint32_t>(j, "value");

	auto ref = RegisterKind(name);
	if (ref.reg_class == RegClass::Unknown) {
		res.status = 400;
		json err;
		err["error"]      = "Unknown register: " + name;
		err["error_code"] = "unknown_register";
		err["retryable"]  = false;
		send_json(res, err);
		return;
	}

	if (ref.reg_class == RegClass::Segment && value > 0xFFFF) {
		res.status = 400;
		json err;
		err["error"] = "Segment register value must be 0..0xFFFF";
		send_json(res, err);
		return;
	}

	WriteRegisterCommand cmd(name, value);
	cmd.WaitForCompletion();
	if (cmd.result != RegisterWriteResult::Ok) {
		const auto failure = DescribeRegisterWriteFailure(cmd.result);
		res.status         = failure.status;
		json err;
		err["error"]      = std::string(failure.message);
		err["error_code"] = std::string(failure.error_code);
		err["retryable"]  = false;
		send_json(res, err);
		return;
	}
	if (!cmd.error.empty()) {
		res.status = 500;
		json err;
		err["error"] = cmd.error;
		send_json(res, err);
		return;
	}

	json result;
	result["status"]   = "ok";
	result["register"] = name;
	result["value"]    = value;
	send_json(res, result);
}

} // namespace Webserver
