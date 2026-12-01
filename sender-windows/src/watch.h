#pragma once
#include <functional>

/// Calls onChange (on the watcher's own thread) once the display layout has
/// settled after a change: monitors added, removed, rearranged, resized, or
/// Win+P switching between Extend, Duplicate and single-screen. Windows
/// sends WM_DISPLAYCHANGE several times for one switch, so this waits for
/// a second of quiet.
void startDisplayWatcher(std::function<void()> onChange);
