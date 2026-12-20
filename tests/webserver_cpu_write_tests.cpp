// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "webserver/private/cpu.h"

#include <array>
#include <cstdint>
#include <string>

#include <gtest/gtest.h>

#include "cpu/cpu.h"
#include "cpu/paging.h"
#include "cpu/registers.h"
#include "dosbox_test_fixture.h"
#include "hardware/memory.h"
#include "json/json.h"

using Webserver::DescribeRegisterWriteFailure;
using Webserver::RegClass;
using Webserver::RegisterKind;
using Webserver::RegisterWriteResult;
using Webserver::WriteRegisterCommand;
using Webserver::WriteRegisterValue;

namespace {

TEST(CpuWrite, GeneralRegistersRecognized)
{
	EXPECT_EQ(RegisterKind("eax").reg_class, RegClass::General);
	EXPECT_EQ(RegisterKind("ebx").reg_class, RegClass::General);
	EXPECT_EQ(RegisterKind("ecx").reg_class, RegClass::General);
	EXPECT_EQ(RegisterKind("edx").reg_class, RegClass::General);
	EXPECT_EQ(RegisterKind("esi").reg_class, RegClass::General);
	EXPECT_EQ(RegisterKind("edi").reg_class, RegClass::General);
	EXPECT_EQ(RegisterKind("esp").reg_class, RegClass::General);
	EXPECT_EQ(RegisterKind("ebp").reg_class, RegClass::General);
}

TEST(CpuWrite, SegmentRegistersRecognized)
{
	EXPECT_EQ(RegisterKind("cs").reg_class, RegClass::Segment);
	EXPECT_EQ(RegisterKind("ds").reg_class, RegClass::Segment);
	EXPECT_EQ(RegisterKind("es").reg_class, RegClass::Segment);
	EXPECT_EQ(RegisterKind("ss").reg_class, RegClass::Segment);
	EXPECT_EQ(RegisterKind("fs").reg_class, RegClass::Segment);
	EXPECT_EQ(RegisterKind("gs").reg_class, RegClass::Segment);
}

TEST(CpuWrite, UnknownRejected)
{
	EXPECT_EQ(RegisterKind("banana").reg_class, RegClass::Unknown);
	EXPECT_EQ(RegisterKind("eip").reg_class, RegClass::Unknown);
	EXPECT_EQ(RegisterKind("flags").reg_class, RegClass::Unknown);
}

TEST(CpuWrite, IndicesAreDistinct)
{
	auto eax = RegisterKind("eax");
	auto ebx = RegisterKind("ebx");
	EXPECT_NE(eax.index, ebx.index);
	EXPECT_EQ(eax.reg_class, ebx.reg_class);
}

// -- WriteRegisterCommand::Put: HTTP-level request handling --
//
// The unknown-register and out-of-range-segment-value checks respond
// directly and return before constructing a Command or touching the
// Bridge, so they're safe to exercise here. The success path needs a
// live Bridge pump, which no webserver test currently sets up - same
// gap noted for the debugger route group (webserver_debug_tests.cpp).

TEST(WriteRegisterHandler, RejectsUnknownRegister)
{
	httplib::Request req;
	req.body = R"({"register": "banana", "value": 1})";
	httplib::Response res;
	WriteRegisterCommand::Put(req, res);

	EXPECT_EQ(res.status, 400);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_EQ(j.at("error").get<std::string>(), "Unknown register: banana");
}

TEST(WriteRegisterHandler, RejectsSegmentValueAbove0xFFFF)
{
	httplib::Request req;
	req.body = R"({"register": "cs", "value": 65536})";
	httplib::Response res;
	WriteRegisterCommand::Put(req, res);

	EXPECT_EQ(res.status, 400);
	const auto j = nlohmann::json::parse(res.body);
	EXPECT_EQ(j.at("error").get<std::string>(),
	          "Segment register value must be 0..0xFFFF");
}

TEST(WriteRegisterHandler, RejectsMissingRequiredFields)
{
	httplib::Request req;
	req.body = R"({"register": "eax"})";
	httplib::Response res;
	EXPECT_THROW(WriteRegisterCommand::Put(req, res), std::exception);
}

TEST(WriteRegisterHandler, RejectsMalformedJson)
{
	httplib::Request req;
	req.body = "not json";
	httplib::Response res;
	EXPECT_THROW(WriteRegisterCommand::Put(req, res), std::exception);
}

void ExpectRegisterWriteRejected(const char* body)
{
	httplib::Request req;
	req.body = body;
	httplib::Response res;
	EXPECT_THROW(WriteRegisterCommand::Put(req, res), std::invalid_argument)
	        << body;
}

TEST(WriteRegisterHandler, RejectsValuesThatWouldBeCutDownTo32Bits)
{
	// The register got the low 32 bits while the response echoed the
	// value as it was understood after the cut.
	ExpectRegisterWriteRejected(R"({"register": "eax", "value": 4294967296})");
	ExpectRegisterWriteRejected(
	        R"({"register": "eax", "value": 18446744073709551615})");
	ExpectRegisterWriteRejected(
	        R"({"register": "eax", "value": 18446744073709551616})");
	ExpectRegisterWriteRejected(R"({"register": "eax", "value": -1})");
	// 2^32 + 0x10 used to pass the segment range check as 0x10.
	ExpectRegisterWriteRejected(R"({"register": "ds", "value": 4294967312})");
}

TEST(WriteRegisterHandler, RejectsNonIntegerValues)
{
	ExpectRegisterWriteRejected(R"({"register": "eax", "value": 1.5})");
	ExpectRegisterWriteRejected(R"({"register": "eax", "value": 1e300})");
	ExpectRegisterWriteRejected(R"({"register": "eax", "value": true})");
	ExpectRegisterWriteRejected(R"({"register": "eax", "value": "1"})");
	ExpectRegisterWriteRejected(R"({"register": "eax", "value": null})");
	ExpectRegisterWriteRejected(R"({"register": 5, "value": 1})");
}

TEST(WriteRegisterHandler, RejectsNonObjectBodies)
{
	ExpectRegisterWriteRejected("[]");
	ExpectRegisterWriteRejected("5");
}

// -- Segment registers against CPU state --
//
// WriteRegisterValue() is what the Bridge command and the batch route
// both run on the emulation thread. Called directly, with a small GDT
// laid out in guest memory.

constexpr uint32_t GdtPhys      = 0x210000;
constexpr uint32_t GdtEntries   = 8;
constexpr uint32_t GdtLimit     = GdtEntries * 8;
constexpr uint32_t DataSegBase  = 0x00123000;
constexpr uint32_t StackSegBase = 0x00456000;

// Selectors into the test GDT, all with RPL 0.
constexpr uint32_t DataSelector        = 0x08;
constexpr uint32_t ExecuteOnlySelector = 0x10;
constexpr uint32_t NotPresentSelector  = 0x18;
constexpr uint32_t StackSelector       = 0x20;
constexpr uint32_t Ring3DataSelector   = 0x28;
constexpr uint32_t ReadOnlySelector    = 0x30;
constexpr uint32_t PastLimitSelector   = GdtLimit;

// Access bytes: present, DPL, and the 5-bit type (80386 Programmer's
// Reference Manual, section 5.1).
constexpr uint8_t AccessDataRw      = 0x92;
constexpr uint8_t AccessDataRo      = 0x90;
constexpr uint8_t AccessCodeExec    = 0x98;
constexpr uint8_t AccessDataRwGone  = 0x12;
constexpr uint8_t AccessDataRwRing3 = 0xf2;

class SegmentWriteTest : public DOSBoxTestFixture {
protected:
	void SetUp() override
	{
		DOSBoxTestFixture::SetUp();
		ASSERT_GE(MEM_TotalPages(), 0x400u)
		        << "test needs at least 4 MiB of emulated memory";

		saved_cpu   = cpu;
		saved_segs  = Segs;
		saved_flags = reg_flags;

		for (uint32_t i = 0; i < GdtLimit; ++i) {
			phys_writeb(GdtPhys + i, 0);
		}
		WriteDescriptor(DataSelector, DataSegBase, AccessDataRw);
		WriteDescriptor(ExecuteOnlySelector, 0, AccessCodeExec);
		WriteDescriptor(NotPresentSelector, 0, AccessDataRwGone);
		WriteDescriptor(StackSelector, StackSegBase, AccessDataRw);
		WriteDescriptor(Ring3DataSelector, 0, AccessDataRwRing3);
		WriteDescriptor(ReadOnlySelector, 0, AccessDataRo);

		cpu.gdt.SetBase(GdtPhys);
		cpu.gdt.SetLimit(GdtLimit);
		cpu.gdt.LLDT(0);
	}

	void TearDown() override
	{
		PAGING_Enable(false);
		cpu       = saved_cpu;
		Segs      = saved_segs;
		reg_flags = saved_flags;
		DOSBoxTestFixture::TearDown();
	}

	static void WriteDescriptor(const uint32_t selector,
	                            const uint32_t base, const uint8_t access)
	{
		const uint32_t at = GdtPhys + (selector & 0xfff8);
		phys_writew(at, 0xffff);
		phys_writew(at + 2, static_cast<uint16_t>(base & 0xffff));
		phys_writeb(at + 4, static_cast<uint8_t>((base >> 16) & 0xff));
		phys_writeb(at + 5, access);
		phys_writeb(at + 6, 0);
		phys_writeb(at + 7, static_cast<uint8_t>(base >> 24));
	}

	static void EnterProtectedMode()
	{
		cpu.pmode = true;
		cpu.cpl   = 0;
		reg_flags &= ~FLAG_VM;
	}

	// Identity map of the first 4 MiB, minus the page the GDT is on.
	static void EnablePagingWithoutTheGdtPage()
	{
		constexpr uint32_t DirectoryPhys = 0x200000;
		constexpr uint32_t TablePhys     = 0x201000;
		constexpr uint32_t PresentRwUser = 0x7;
		for (uint32_t i = 0; i < 1024; ++i) {
			phys_writed(DirectoryPhys + i * 4, 0);
			phys_writed(TablePhys + i * 4, (i << 12) | PresentRwUser);
		}
		phys_writed(DirectoryPhys, TablePhys | PresentRwUser);
		phys_writed(TablePhys + (GdtPhys >> 12) * 4, 0);
		PAGING_SetDirBase(DirectoryPhys);
		PAGING_Enable(true);
	}

	static RegisterWriteResult Write(const char* name, const uint32_t value)
	{
		return WriteRegisterValue(RegisterKind(name), value);
	}

	// A write that must change nothing: not the register, and not the
	// exception the guest may be about to take.
	static void ExpectRefused(const char* name, const SegNames seg,
	                          const uint32_t value,
	                          const RegisterWriteResult expected)
	{
		constexpr Bitu PendingWhich = 0x0d;
		constexpr Bitu PendingError = 0xbeef;
		cpu.exception.which         = PendingWhich;
		cpu.exception.error         = PendingError;

		const auto value_before = SegValue(seg);
		const auto base_before  = SegPhys(seg);

		EXPECT_EQ(Write(name, value), expected) << name << " <- " << value;

		EXPECT_EQ(SegValue(seg), value_before) << name;
		EXPECT_EQ(SegPhys(seg), base_before) << name;
		EXPECT_EQ(cpu.exception.which, PendingWhich) << name;
		EXPECT_EQ(cpu.exception.error, PendingError) << name;
	}

	CPUBlock saved_cpu   = {};
	Segments saved_segs  = {};
	uint32_t saved_flags = 0;
};

TEST_F(SegmentWriteTest, RealModeTakesAnyValueInEverySegmentRegister)
{
	ASSERT_FALSE(cpu.pmode);
	for (const auto* name : {"cs", "ds", "es", "ss", "fs", "gs"}) {
		EXPECT_EQ(Write(name, 0x1234), RegisterWriteResult::Ok) << name;
	}
	EXPECT_EQ(SegValue(cs), 0x1234);
	EXPECT_EQ(SegPhys(cs), 0x12340u);
	EXPECT_EQ(SegValue(ss), 0x1234);
	EXPECT_EQ(SegPhys(gs), 0x12340u);
}

TEST_F(SegmentWriteTest, Virtual8086ModeTakesAnyValueIncludingCs)
{
	cpu.pmode = true;
	reg_flags |= FLAG_VM;

	// Would be past the GDT limit if it were looked up as a selector.
	EXPECT_EQ(Write("cs", 0xf000), RegisterWriteResult::Ok);
	EXPECT_EQ(Write("ds", 0xffff), RegisterWriteResult::Ok);
	EXPECT_EQ(SegPhys(cs), 0xf0000u);
	EXPECT_EQ(SegPhys(ds), 0xffff0u);
}

TEST_F(SegmentWriteTest, ProtectedModeLoadsAValidDataSelector)
{
	EnterProtectedMode();

	EXPECT_EQ(Write("ds", DataSelector), RegisterWriteResult::Ok);
	EXPECT_EQ(SegValue(ds), DataSelector);
	EXPECT_EQ(SegPhys(ds), DataSegBase);

	EXPECT_EQ(Write("ss", StackSelector), RegisterWriteResult::Ok);
	EXPECT_EQ(SegValue(ss), StackSelector);
	EXPECT_EQ(SegPhys(ss), StackSegBase);
}

TEST_F(SegmentWriteTest, ProtectedModeTakesTheNullSelectorInDataRegistersOnly)
{
	EnterProtectedMode();

	EXPECT_EQ(Write("es", 0), RegisterWriteResult::Ok);
	EXPECT_EQ(SegValue(es), 0);

	ExpectRefused("ss", ss, 0, RegisterWriteResult::SelectorRejected);
	ExpectRefused("ss", ss, 3, RegisterWriteResult::SelectorRejected);
}

TEST_F(SegmentWriteTest, ProtectedModeRefusesSelectorsTheGuestCouldNotLoad)
{
	EnterProtectedMode();
	const auto rejected = RegisterWriteResult::SelectorRejected;

	ExpectRefused("ds", ds, PastLimitSelector, rejected);
	ExpectRefused("ds", ds, 0xfff8, rejected);
	ExpectRefused("es", es, ExecuteOnlySelector, rejected);
	ExpectRefused("fs", fs, NotPresentSelector, rejected);
	// No LDT is loaded, so nothing with the table bit set resolves.
	ExpectRefused("gs", gs, DataSelector | 0x4, rejected);

	// SS is stricter than the data registers: writable, and at CPL.
	ExpectRefused("ss", ss, ReadOnlySelector, rejected);
	ExpectRefused("ss", ss, ExecuteOnlySelector, rejected);
	ExpectRefused("ss", ss, NotPresentSelector, rejected);
	ExpectRefused("ss", ss, Ring3DataSelector | 0x3, rejected);
	ExpectRefused("ss", ss, PastLimitSelector, rejected);
}

TEST_F(SegmentWriteTest, ProtectedModeAppliesThePrivilegeCheckOfTheCurrentRing)
{
	EnterProtectedMode();
	cpu.cpl = 3;

	// Ring 3 code cannot load a ring 0 data segment.
	ExpectRefused("ds", ds, DataSelector, RegisterWriteResult::SelectorRejected);
	EXPECT_EQ(Write("ds", Ring3DataSelector | 0x3), RegisterWriteResult::Ok);
}

TEST_F(SegmentWriteTest, ProtectedModeRefusesCsWhateverTheSelector)
{
	EnterProtectedMode();
	const auto big_before = cpu.code.big;
	const auto refused    = RegisterWriteResult::CodeSegmentRefused;

	ExpectRefused("cs", cs, DataSelector, refused);
	ExpectRefused("cs", cs, ExecuteOnlySelector, refused);
	ExpectRefused("cs", cs, 0, refused);
	ExpectRefused("cs", cs, 0xffff, refused);

	EXPECT_EQ(cpu.code.big, big_before);
	EXPECT_EQ(cpu.cpl, Bitu{0});
}

TEST_F(SegmentWriteTest, DescriptorOnAnUnmappedPageFailsWithoutFaulting)
{
	EnterProtectedMode();
	EnablePagingWithoutTheGdtPage();

	constexpr uint32_t Cr2Sentinel = 0xcafe0000;
	paging.cr2                     = Cr2Sentinel;

	const auto not_present = RegisterWriteResult::DescriptorNotPresent;
	ExpectRefused("ds", ds, DataSelector, not_present);
	ExpectRefused("ss", ss, StackSelector, not_present);
	// The LDT's own GDT entry is on that page too.
	ExpectRefused("es", es, DataSelector | 0x4, not_present);

	EXPECT_EQ(paging.cr2, Cr2Sentinel);

	// Decided without reading the table, so still answered.
	EXPECT_EQ(Write("es", 0), RegisterWriteResult::Ok);
	ExpectRefused("ds", ds, PastLimitSelector, RegisterWriteResult::SelectorRejected);
}

TEST_F(SegmentWriteTest, GeneralRegistersAreWrittenInEveryMode)
{
	EnterProtectedMode();
	EXPECT_EQ(Write("eax", 0xdeadbeef), RegisterWriteResult::Ok);
	EXPECT_EQ(Write("esp", 0xffffffff), RegisterWriteResult::Ok);
	EXPECT_EQ(reg_eax, 0xdeadbeefu);
	EXPECT_EQ(reg_esp, 0xffffffffu);
}

TEST(RegisterWriteFailure, EveryFailureIsAClientErrorWithItsOwnCode)
{
	const auto rejected = DescribeRegisterWriteFailure(
	        RegisterWriteResult::SelectorRejected);
	const auto cs_refused = DescribeRegisterWriteFailure(
	        RegisterWriteResult::CodeSegmentRefused);
	const auto not_present = DescribeRegisterWriteFailure(
	        RegisterWriteResult::DescriptorNotPresent);

	EXPECT_EQ(rejected.status, 409);
	EXPECT_EQ(rejected.error_code, "selector_rejected");
	EXPECT_EQ(cs_refused.status, 409);
	EXPECT_EQ(cs_refused.error_code, "cs_write_unsupported");
	EXPECT_EQ(not_present.status, 409);
	EXPECT_EQ(not_present.error_code, "page_not_present");

	for (const auto& failure : {rejected, cs_refused, not_present}) {
		EXPECT_FALSE(failure.message.empty());
	}
}

} // namespace
