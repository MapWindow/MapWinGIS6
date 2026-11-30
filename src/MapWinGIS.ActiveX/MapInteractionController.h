// SPDX-License-Identifier: MPL-2.0

/**
 * @file MapInteractionController.h
 * @brief Recognizes map mouse gestures independently of the host window.
 */
#pragma once

namespace mwg::activex
{
    // V6 uses Pan=0, ZoomIn=1 and ZoomOut=2, instead of v5 tkCursorMode's
    // ZoomIn=0, ZoomOut=1 and Pan=2; this is not a legacy enum mapping.
    enum class MouseMode : int
    {
        Pan = 0,
        ZoomIn = 1,
        ZoomOut = 2,
        Select = 3,
        Draw = 4
    };
    enum class GestureState : int
    {
        Idle,
        Pressed,
        Dragging
    };
    enum class GestureKind : int
    {
        None,
        Pan,
        Rectangle,
        ZoomIn,
        ZoomOut
    };

    /// Host-independent gesture state. Not thread-safe.
    class MapInteractionController final
    {
    public:
        /// Rejects reserved or invalid modes; changing modes cancels the gesture.
        bool SetActiveMode(MouseMode mode) noexcept;
        [[nodiscard]] MouseMode ActiveMode() const noexcept;
        [[nodiscard]] MouseMode EffectiveMode() const noexcept;
        [[nodiscard]] MouseMode CursorMode(bool controlDown) const noexcept;
        [[nodiscard]] GestureState State() const noexcept;
        [[nodiscard]] GestureKind Kind() const noexcept;
        /// Returns true and cancels the gesture only when the key state changes.
        bool SetSpaceDown(bool down) noexcept;
        [[nodiscard]] bool SpaceDown() const noexcept;
        /// Sets the per-axis distance that movement must exceed; negatives become zero.
        void SetDragThreshold(int x, int y) noexcept;
        void MouseDown(int x, int y, bool control, bool shift) noexcept;
        void MouseMove(int x, int y) noexcept;
        /// Returns the completed operation, or None, and resets the gesture.
        GestureKind MouseUp(int x, int y) noexcept;
        void Cancel() noexcept;

    private:
        MouseMode _activeMode = MouseMode::Pan;
        GestureState _state = GestureState::Idle;
        GestureKind _kind = GestureKind::None;
        bool _spaceDown = false;
        int _thresholdX = 0;
        int _thresholdY = 0;
        int _startX = 0;
        int _startY = 0;
    };
}
