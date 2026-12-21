// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "hardware/input/mouse.h"

#include "hardware/input/private/mouse_interfaces.h"

#include <cmath>
#include <limits>

#include <gtest/gtest.h>

// MOUSEDOS_GetPosition/GetButtons/SetPosition all guard on
// MOUSEDOS_IsDriverStarted(), which is false until MOUSEDOS_StartDriver()
// carves out a state segment in guest memory (DOS_CreateFakeTsrArea) - not
// something a bare unit-test binary ever boots. Nothing else in this test
// binary calls MOUSEDOS_StartDriver(), so the driver-not-started branch is
// the only one of these three functions' behaviour this binary can
// exercise; the driver-started success path (real state-segment reads and
// writes) is covered by live verification against a running binary
// instead, matching this module's existing all-integration-tested
// precedent for anything that depends on real emulator state.

TEST(MouseDosPosition, DriverStartsNotStarted)
{
	ASSERT_FALSE(MOUSEDOS_IsDriverStarted());
}

TEST(MouseDosPosition, GetPositionIsNulloptWhenDriverNotStarted)
{
	EXPECT_FALSE(MOUSEDOS_GetPosition().has_value());
}

TEST(MouseDosPosition, GetButtonsIsNulloptWhenDriverNotStarted)
{
	EXPECT_FALSE(MOUSEDOS_GetButtons().has_value());
}

TEST(MouseDosPosition, SetPositionFailsWhenDriverNotStarted)
{
	EXPECT_FALSE(MOUSEDOS_SetPosition(100, 50));
}

// -- Which way the driver applies a pending movement --

TEST(MouseDosMoveMode, FollowsTheCaptureStateWhenNothingIsForced)
{
	EXPECT_EQ(MOUSEDOS_SelectMoveMode(true, false, false),
	          MouseDosMoveMode::Relative);
	EXPECT_EQ(MOUSEDOS_SelectMoveMode(false, false, false),
	          MouseDosMoveMode::Absolute);
}

TEST(MouseDosMoveMode, AnInjectedRelativeMoveIsAppliedRelativeWhenSeamless)
{
	EXPECT_EQ(MOUSEDOS_SelectMoveMode(false, true, false),
	          MouseDosMoveMode::Relative);
}

TEST(MouseDosMoveMode, AnInjectedPositionIsAppliedAbsoluteWhenCaptured)
{
	// The replaying instance is usually headless or captured; a move
	// recorded seamless still has to place the cursor by position.
	EXPECT_EQ(MOUSEDOS_SelectMoveMode(true, false, true),
	          MouseDosMoveMode::Absolute);
}

TEST(MouseDosMoveMode, ThePositionWinsWhenBothWereInjected)
{
	EXPECT_EQ(MOUSEDOS_SelectMoveMode(true, true, true),
	          MouseDosMoveMode::Absolute);
	EXPECT_EQ(MOUSEDOS_SelectMoveMode(false, true, true),
	          MouseDosMoveMode::Absolute);
}

// The position wins the mode, but a relative move injected behind it is
// not dropped: it is kept apart and applied on top of the position.
TEST(MouseDosMoveMode, ARelativeMoveBehindAPendingPositionIsKeptApart)
{
	EXPECT_EQ(MOUSEDOS_SelectInjectedRelativeTarget(true),
	          MouseDosRelativeTarget::AfterPendingPosition);
	EXPECT_EQ(MOUSEDOS_SelectInjectedRelativeTarget(false),
	          MouseDosRelativeTarget::PendingMovement);
}

// -- Pointer position in draw area units and back --

TEST(MousePositionScaling, EdgesMapToZeroAndOne)
{
	EXPECT_EQ(MOUSE_NormalizePosition(0.0f, 640), 0.0f);
	EXPECT_EQ(MOUSE_NormalizePosition(639.0f, 640), 1.0f);
	EXPECT_EQ(MOUSE_DenormalizePosition(0.0f, 640), 0.0f);
	EXPECT_EQ(MOUSE_DenormalizePosition(1.0f, 640), 639.0f);
}

TEST(MousePositionScaling, APositionSurvivesAChangeOfResolution)
{
	// Recorded in a 1280 wide draw area, replayed in a 640 wide one:
	// the same spot on the screen, half the units.
	const auto norm = MOUSE_NormalizePosition(959.25f, 1280);
	EXPECT_NEAR(norm, 0.75f, 1e-6f);
	EXPECT_NEAR(MOUSE_DenormalizePosition(norm, 640), 0.75f * 639.0f, 1e-3f);
	EXPECT_NEAR(MOUSE_DenormalizePosition(norm, 1280), 959.25f, 1e-3f);
}

TEST(MousePositionScaling, OutOfRangeInputIsClamped)
{
	EXPECT_EQ(MOUSE_NormalizePosition(-50.0f, 640), 0.0f);
	EXPECT_EQ(MOUSE_NormalizePosition(5000.0f, 640), 1.0f);
	EXPECT_EQ(MOUSE_DenormalizePosition(-0.5f, 640), 0.0f);
	EXPECT_EQ(MOUSE_DenormalizePosition(7.0f, 640), 639.0f);
}

TEST(MousePositionScaling, NonFiniteInputAndDegenerateResolutionGiveZero)
{
	const auto nan = std::numeric_limits<float>::quiet_NaN();
	const auto inf = std::numeric_limits<float>::infinity();

	EXPECT_EQ(MOUSE_NormalizePosition(nan, 640), 0.0f);
	EXPECT_EQ(MOUSE_NormalizePosition(inf, 640), 0.0f);
	EXPECT_EQ(MOUSE_DenormalizePosition(nan, 640), 0.0f);
	EXPECT_EQ(MOUSE_DenormalizePosition(-inf, 640), 0.0f);

	// A resolution below 2 would divide by zero
	EXPECT_EQ(MOUSE_NormalizePosition(10.0f, 1), 0.0f);
	EXPECT_EQ(MOUSE_NormalizePosition(10.0f, 0), 0.0f);
	EXPECT_EQ(MOUSE_DenormalizePosition(0.5f, 0), 0.0f);
}

// -- MOUSE_InjectMovedAbsolute input checks --

namespace {

int hook_calls = 0;

void CountingMoveHook(const MouseMoveHookEvent&)
{
	++hook_calls;
}

} // namespace

TEST(MouseInjectMovedAbsolute, ANonFinitePositionIsDroppedBeforeAnythingSeesIt)
{
	const auto saved_hook = mouse_move_hook;
	mouse_move_hook       = CountingMoveHook;
	hook_calls            = 0;

	const auto nan = std::numeric_limits<float>::quiet_NaN();
	const auto inf = std::numeric_limits<float>::infinity();

	MOUSE_InjectMovedAbsolute(1.0f, 1.0f, nan, 0.5f);
	MOUSE_InjectMovedAbsolute(1.0f, 1.0f, 0.5f, inf);

	mouse_move_hook = saved_hook;
	EXPECT_EQ(hook_calls, 0);
}
