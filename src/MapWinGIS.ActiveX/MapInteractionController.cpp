// SPDX-License-Identifier: MPL-2.0

/**
 * @file MapInteractionController.cpp
 * @brief Implements host-independent map mouse gesture recognition.
 */
#include "MapInteractionController.h"

#include <algorithm>

namespace
{
    unsigned int Distance(int a, int b) noexcept
    {
        const auto ua = static_cast<unsigned int>(a);
        const auto ub = static_cast<unsigned int>(b);
        return a >= b ? ua - ub : ub - ua;
    }
}

namespace mwg::activex
{
    bool MapInteractionController::SetActiveMode(MouseMode mode) noexcept
    {
        if (mode != MouseMode::Pan && mode != MouseMode::ZoomIn && mode != MouseMode::ZoomOut)
        {
            return false;
        }
        if (_activeMode != mode)
        {
            Cancel();
            _activeMode = mode;
        }
        return true;
    }

    MouseMode MapInteractionController::ActiveMode() const noexcept { return _activeMode; }
    MouseMode MapInteractionController::EffectiveMode() const noexcept
    {
        return _spaceDown ? MouseMode::Pan : _activeMode;
    }
    MouseMode MapInteractionController::CursorMode(const bool controlDown) const noexcept
    {
        if (_state == GestureState::Idle)
        {
            return controlDown ? MouseMode::ZoomOut : EffectiveMode();
        }

        switch (_kind)
        {
            case GestureKind::ZoomIn: return MouseMode::ZoomIn;
            case GestureKind::ZoomOut: return MouseMode::ZoomOut;
            default: return EffectiveMode();
        }
    }
    GestureState MapInteractionController::State() const noexcept { return _state; }
    GestureKind MapInteractionController::Kind() const noexcept { return _kind; }

    bool MapInteractionController::SetSpaceDown(bool down) noexcept
    {
        if (_spaceDown == down)
        {
            return false;
        }
        Cancel();
        _spaceDown = down;
        return true;
    }

    bool MapInteractionController::SpaceDown() const noexcept { return _spaceDown; }

    void MapInteractionController::SetDragThreshold(int x, int y) noexcept
    {
        _thresholdX = (std::max)(0, x);
        _thresholdY = (std::max)(0, y);
    }

    void MapInteractionController::MouseDown(int x, int y, bool control, bool shift) noexcept
    {
        if (_state != GestureState::Idle)
        {
            return;
        }
        _startX = x;
        _startY = y;
        _state = GestureState::Pressed;
        if (control)
        {
            _kind = GestureKind::ZoomOut;
        }
        else if (EffectiveMode() == MouseMode::Pan)
        {
            _kind = shift ? GestureKind::Rectangle : GestureKind::Pan;
        }
        else
        {
            _kind = EffectiveMode() == MouseMode::ZoomIn ? GestureKind::ZoomIn : GestureKind::ZoomOut;
        }
    }

    void MapInteractionController::MouseMove(int x, int y) noexcept
    {
        if (_state == GestureState::Pressed &&
            (Distance(x, _startX) > static_cast<unsigned int>(_thresholdX) ||
             Distance(y, _startY) > static_cast<unsigned int>(_thresholdY)))
        {
            _state = GestureState::Dragging;
            if (_kind == GestureKind::ZoomIn)
            {
                _kind = GestureKind::Rectangle;
            }
        }
    }

    GestureKind MapInteractionController::MouseUp(int x, int y) noexcept
    {
        MouseMove(x, y);
        GestureKind result = GestureKind::None;
        if (_state == GestureState::Pressed &&
            (_kind == GestureKind::ZoomIn || _kind == GestureKind::ZoomOut))
        {
            result = _kind;
        }
        else if (_state == GestureState::Dragging &&
                 (_kind == GestureKind::Pan || _kind == GestureKind::Rectangle))
        {
            result = _kind;
        }
        Cancel();
        return result;
    }

    void MapInteractionController::Cancel() noexcept
    {
        _state = GestureState::Idle;
        _kind = GestureKind::None;
    }
}
