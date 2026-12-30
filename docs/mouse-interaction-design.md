# Mouse interaction design

`MapView` owns navigation and viewport transformations. The ActiveX control
adapts host input, capture, cursors and painting; it keeps the existing cached
pan and rectangle overlay paths. A window-independent interaction controller
owns the selected and effective mode and recognizes gestures.

A press enters `Pressed`; movement beyond the host-supplied drag metrics enters
`Dragging`. Release produces a click or completes the selected drag; capture
loss, focus loss and mode changes cancel the gesture. Control-click takes
priority for zoom-out clicks. Shift-drag in Pan and a ZoomIn drag use the
existing rectangle overlay. Space temporarily selects Pan without changing the
host-selected mode. Mode changes while Space is down update the selected mode
but leave Pan effective until Space is released.

Wheel zoom cancels an active gesture before changing the viewport, so later
drag messages cannot continue a gesture created against the previous view.
Cancellation releases capture and clears the pan or rectangle state before the
wheel zoom is applied.

The host forwards mouse messages to the controller and applies its decisions
through `MapView`. It owns capture and resets gesture state before releasing it.
A ZoomIn click centers the view on the clicked map point; a ZoomOut click keeps
that map point anchored under the pointer.
Keyboard handling must cover both windowed and windowless in-place activation,
including the active object's accelerator path and focus loss. Cursor selection
is centralized and cached separately from rendering. The control requests focus
on mouse press, accepts Space through both window messages and
`IOleInPlaceActiveObject::TranslateAccelerator`, and clears the override on
focus loss. Cached monochrome cursors provide open and closed hands and
zoom-in and zoom-out magnifiers, with system-cursor fallbacks.

The default `IMapWinGISControl6` automation interface derives from the previous
contract and adds `MouseMode` without altering published interfaces or their
DISPIDs. Its getter reports the selected mode; invalid and reserved modes are
rejected. Only Pan, ZoomIn and ZoomOut are exposed as usable.

Controller tests cover threshold, gesture cancellation, overrides and mode
changes independently of Windows. ActiveX tests cover interface discovery,
direct accelerator routing, cancellation and existing zoom and pan behavior;
the normal Debug x64 build and non-interactive test suite provide regression
coverage.

The registered-control test gets the GDAL dispatch window from the hosted
control instead of selecting a process-wide window by class name. It exercises
the retry-timer path and registered-host pan and zoom. The C# WinForms host
sends Space and mouse input through its UI message loop. It checks visible
cursor changes and compares captured map pixels after pan and zoom. This check
requires an interactive Windows desktop where the host can become the
foreground window. When the host cannot gain focus, the input check is recorded
as an explicit skip, with `Passed` false and `Skipped` true, rather than failing
the hosting run.
