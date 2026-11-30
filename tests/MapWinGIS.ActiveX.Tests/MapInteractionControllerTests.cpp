// SPDX-License-Identifier: MPL-2.0

/**
 * @file MapInteractionControllerTests.cpp
 * @brief Tests mouse gesture recognition without a window or COM host.
 */
#include <limits>

#include <gtest/gtest.h>

#include "MapInteractionController.h"

using mwg::activex::GestureKind;
using mwg::activex::GestureState;
using mwg::activex::MapInteractionController;
using mwg::activex::MouseMode;

TEST(MapInteractionController, DefaultsAndIdleInput)
{
    MapInteractionController controller;
    EXPECT_EQ(controller.ActiveMode(), MouseMode::Pan);
    EXPECT_EQ(controller.EffectiveMode(), MouseMode::Pan);
    EXPECT_EQ(controller.State(), GestureState::Idle);
    EXPECT_EQ(controller.Kind(), GestureKind::None);
    EXPECT_FALSE(controller.SpaceDown());
    controller.MouseMove(5, 5);
    EXPECT_EQ(controller.MouseUp(5, 5), GestureKind::None);
    EXPECT_EQ(controller.State(), GestureState::Idle);
    controller.MouseDown(0, 0, false, false);
    EXPECT_EQ(controller.MouseUp(1, 0), GestureKind::Pan);
}

TEST(MapInteractionController, PanAndShiftRectangleRequireDrag)
{
    MapInteractionController controller;
    controller.SetDragThreshold(3, 4);
    controller.MouseDown(10, 10, false, false);
    EXPECT_EQ(controller.State(), GestureState::Pressed);
    EXPECT_EQ(controller.Kind(), GestureKind::Pan);
    EXPECT_EQ(controller.MouseUp(13, 14), GestureKind::None);
    EXPECT_EQ(controller.Kind(), GestureKind::None);

    controller.MouseDown(10, 10, false, true);
    EXPECT_EQ(controller.Kind(), GestureKind::Rectangle);
    EXPECT_EQ(controller.MouseUp(10, 10), GestureKind::None);
    controller.MouseDown(10, 10, false, true);
    controller.MouseMove(10, 15);
    EXPECT_EQ(controller.State(), GestureState::Dragging);
    EXPECT_EQ(controller.Kind(), GestureKind::Rectangle);
    EXPECT_EQ(controller.MouseUp(10, 10), GestureKind::Rectangle);

    controller.MouseDown(0, 0, false, false);
    EXPECT_EQ(controller.MouseUp(-4, 0), GestureKind::Pan);
    EXPECT_EQ(controller.State(), GestureState::Idle);
}

TEST(MapInteractionController, ZoomClicksAndDrags)
{
    MapInteractionController controller;
    controller.SetDragThreshold(2, 2);
    ASSERT_TRUE(controller.SetActiveMode(MouseMode::ZoomIn));
    controller.MouseDown(0, 0, false, true);
    EXPECT_EQ(controller.Kind(), GestureKind::ZoomIn);
    EXPECT_EQ(controller.MouseUp(2, 2), GestureKind::ZoomIn);
    controller.MouseDown(0, 0, false, false);
    controller.MouseMove(3, 0);
    EXPECT_EQ(controller.State(), GestureState::Dragging);
    EXPECT_EQ(controller.Kind(), GestureKind::Rectangle);
    EXPECT_EQ(controller.MouseUp(3, 0), GestureKind::Rectangle);
    controller.MouseDown(0, 0, false, false);
    EXPECT_EQ(controller.MouseUp(0, -3), GestureKind::Rectangle);

    ASSERT_TRUE(controller.SetActiveMode(MouseMode::ZoomOut));
    controller.MouseDown(0, 0, false, true);
    EXPECT_EQ(controller.Kind(), GestureKind::ZoomOut);
    EXPECT_EQ(controller.MouseUp(0, 0), GestureKind::ZoomOut);
    controller.MouseDown(0, 0, false, false);
    controller.MouseMove(3, 0);
    EXPECT_EQ(controller.State(), GestureState::Dragging);
    EXPECT_EQ(controller.Kind(), GestureKind::ZoomOut);
    EXPECT_EQ(controller.MouseUp(0, 0), GestureKind::None);
}

TEST(MapInteractionController, ControlOverridesModeShiftAndSpaceForClicksOnly)
{
    MapInteractionController controller;
    controller.SetDragThreshold(2, 2);
    for (const auto mode : {MouseMode::Pan, MouseMode::ZoomIn, MouseMode::ZoomOut})
    {
        ASSERT_TRUE(controller.SetActiveMode(mode));
        controller.MouseDown(0, 0, true, true);
        EXPECT_EQ(controller.Kind(), GestureKind::ZoomOut);
        EXPECT_EQ(controller.MouseUp(0, 0), GestureKind::ZoomOut);
        controller.MouseDown(0, 0, true, true);
        EXPECT_EQ(controller.MouseUp(3, 0), GestureKind::None);
    }
    ASSERT_TRUE(controller.SetSpaceDown(true));
    controller.MouseDown(0, 0, true, true);
    EXPECT_EQ(controller.MouseUp(0, 0), GestureKind::ZoomOut);
}

TEST(MapInteractionController, MouseModeValuesAndCursorFollowTheSelectedGesture)
{
    EXPECT_EQ(static_cast<int>(MouseMode::Pan), 0);
    EXPECT_EQ(static_cast<int>(MouseMode::ZoomIn), 1);
    EXPECT_EQ(static_cast<int>(MouseMode::ZoomOut), 2);

    MapInteractionController controller;
    ASSERT_TRUE(controller.SetActiveMode(MouseMode::ZoomIn));
    EXPECT_EQ(controller.CursorMode(false), MouseMode::ZoomIn);
    EXPECT_EQ(controller.CursorMode(true), MouseMode::ZoomOut);

    controller.MouseDown(0, 0, true, false);
    EXPECT_EQ(controller.CursorMode(false), MouseMode::ZoomOut);
    EXPECT_EQ(controller.MouseUp(0, 0), GestureKind::ZoomOut);

    controller.MouseDown(0, 0, false, false);
    EXPECT_EQ(controller.CursorMode(true), MouseMode::ZoomIn);
    controller.MouseMove(1, 0);
    EXPECT_EQ(controller.Kind(), GestureKind::Rectangle);
    EXPECT_EQ(controller.CursorMode(true), MouseMode::ZoomIn);
    controller.Cancel();

    ASSERT_TRUE(controller.SetActiveMode(MouseMode::Pan));
    controller.MouseDown(0, 0, false, false);
    controller.MouseMove(1, 0);
    EXPECT_EQ(controller.CursorMode(true), MouseMode::Pan);
    controller.Cancel();
    EXPECT_EQ(controller.CursorMode(true), MouseMode::ZoomOut);
}

TEST(MapInteractionController, SpaceTransitionsCancelButRepeatsDoNot)
{
    MapInteractionController controller;
    ASSERT_TRUE(controller.SetActiveMode(MouseMode::ZoomIn));
    controller.MouseDown(0, 0, false, false);
    ASSERT_TRUE(controller.SetSpaceDown(true));
    EXPECT_EQ(controller.State(), GestureState::Idle);
    EXPECT_EQ(controller.Kind(), GestureKind::None);
    EXPECT_EQ(controller.ActiveMode(), MouseMode::ZoomIn);
    EXPECT_EQ(controller.EffectiveMode(), MouseMode::Pan);
    EXPECT_TRUE(controller.SpaceDown());
    controller.MouseDown(0, 0, false, false);
    EXPECT_FALSE(controller.SetSpaceDown(true));
    EXPECT_EQ(controller.State(), GestureState::Pressed);
    EXPECT_EQ(controller.Kind(), GestureKind::Pan);
    ASSERT_TRUE(controller.SetSpaceDown(false));
    EXPECT_EQ(controller.State(), GestureState::Idle);
    EXPECT_EQ(controller.EffectiveMode(), MouseMode::ZoomIn);
    EXPECT_FALSE(controller.SetSpaceDown(false));
}

TEST(MapInteractionController, ModeChangesCancelOnlyWhenValidAndDifferent)
{
    MapInteractionController controller;
    ASSERT_TRUE(controller.SetSpaceDown(true));
    controller.MouseDown(0, 0, false, false);
    EXPECT_TRUE(controller.SetActiveMode(MouseMode::Pan));
    EXPECT_FALSE(controller.SetActiveMode(MouseMode::Select));
    EXPECT_FALSE(controller.SetActiveMode(MouseMode::Draw));
    EXPECT_FALSE(controller.SetActiveMode(static_cast<MouseMode>(-1)));
    EXPECT_FALSE(controller.SetActiveMode(static_cast<MouseMode>(99)));
    EXPECT_EQ(controller.State(), GestureState::Pressed);
    EXPECT_EQ(controller.ActiveMode(), MouseMode::Pan);
    ASSERT_TRUE(controller.SetActiveMode(MouseMode::ZoomOut));
    EXPECT_EQ(controller.State(), GestureState::Idle);
    EXPECT_EQ(controller.Kind(), GestureKind::None);
    EXPECT_EQ(controller.ActiveMode(), MouseMode::ZoomOut);
    EXPECT_EQ(controller.EffectiveMode(), MouseMode::Pan);
    EXPECT_TRUE(controller.SpaceDown());
    ASSERT_TRUE(controller.SetSpaceDown(false));
    EXPECT_EQ(controller.EffectiveMode(), MouseMode::ZoomOut);
}

TEST(MapInteractionController, CancelAndRepeatedMouseDown)
{
    MapInteractionController controller;
    controller.SetDragThreshold(2, 2);
    controller.MouseDown(0, 0, false, false);
    controller.MouseDown(100, 100, true, true);
    EXPECT_EQ(controller.Kind(), GestureKind::Pan);
    controller.MouseMove(3, 0);
    EXPECT_EQ(controller.State(), GestureState::Dragging);
    controller.Cancel();
    EXPECT_EQ(controller.State(), GestureState::Idle);
    EXPECT_EQ(controller.Kind(), GestureKind::None);
    EXPECT_EQ(controller.MouseUp(100, 100), GestureKind::None);
    controller.Cancel();
    controller.MouseDown(0, 0, false, false);
    EXPECT_EQ(controller.MouseUp(3, 0), GestureKind::Pan);
}

TEST(MapInteractionController, ThresholdBoundariesAndExtremeCoordinates)
{
    MapInteractionController controller;
    controller.SetDragThreshold(3, 4);
    controller.MouseDown(0, 0, false, false);
    controller.MouseMove(-3, -4);
    EXPECT_EQ(controller.State(), GestureState::Pressed);
    controller.MouseMove(-4, -4);
    EXPECT_EQ(controller.State(), GestureState::Dragging);
    controller.Cancel();
    controller.MouseDown(0, 0, false, false);
    controller.MouseMove(3, 5);
    EXPECT_EQ(controller.State(), GestureState::Dragging);
    controller.Cancel();

    constexpr int min = (std::numeric_limits<int>::min)();
    constexpr int max = (std::numeric_limits<int>::max)();
    controller.SetDragThreshold(max, max);
    controller.MouseDown(min, max, false, false);
    controller.MouseMove(max, max);
    EXPECT_EQ(controller.State(), GestureState::Dragging);
    controller.Cancel();
    controller.MouseDown(max, max, false, false);
    EXPECT_EQ(controller.MouseUp(max, min), GestureKind::Pan);

    controller.SetDragThreshold(-1, -2);
    controller.MouseDown(0, 0, false, false);
    EXPECT_EQ(controller.MouseUp(1, 0), GestureKind::Pan);
}
