#pragma once

#include <windows.h>

namespace ultrawide_fix {

// Phase 6: black popup windows that cover the desktop strips visible to
// the left and right of the managed 16:9-centered GW2 window. Without
// these, the user sees their desktop in those strips during char-select
// / cutscene mode -- defeats the borderless-fullscreen feel.
//
// Lifecycle:
//   OverlayInit(addonModule) once at OnAddonLoad
//   OverlayShowFor(gw2hwnd) when entering / staying in 16:9 fix state
//   OverlayHide() when leaving fix state (gameplay = monitor-fill, no strips)
//   OverlayShutdown() at OnAddonUnload (or ExitManaged if user clicks
//     "Exit managed" in the debug overlay)
//
// All calls are idempotent and safe to invoke even if Init hasn't run.

void OverlayInit(HMODULE selfModule);

// Compute strip rects from `windowRect` (the addon's TARGET window rect,
// not GetWindowRect -- our resizes are async, so the live rect is racing
// with this call) and the monitor that gw2hwnd is on. Show or hide
// left/right strips as needed. If a side has zero width (window already
// touches the monitor edge), that side is hidden.
void OverlayShowFor(HWND gw2hwnd, const RECT& windowRect);

void OverlayHide();
void OverlayShutdown();

} // namespace ultrawide_fix
