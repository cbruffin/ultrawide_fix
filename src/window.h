#pragma once

#include <windows.h>

namespace ultrawide_fix {

enum class WindowMode { Unknown, Windowed, FullscreenWindowed, ExclusiveFullscreen };

const char* WindowModeName(WindowMode m);

struct WindowDiagnostics
{
    HWND     hwnd            = nullptr;
    char     hwndSource[24]  = {0};   // "swapchain" / "class" / "pid-enum" / "(none)"
    char     classNameA[64]  = {0};
    DWORD    pid             = 0;
    RECT     windowRect      = {0,0,0,0};
    LONG_PTR style           = 0;
    LONG_PTR exStyle         = 0;
    BOOL     fullscreen      = FALSE;
    HRESULT  fullscreenHr    = 0;
    WindowMode mode          = WindowMode::Unknown;

    HMONITOR monitor         = nullptr;
    RECT     monitorRect     = {0,0,0,0};

    LONG     targetX = 0, targetY = 0, targetW = 0, targetH = 0;

    BOOL     lastSetWindowPosOk = FALSE;
    DWORD    lastSetWindowPosErr = 0;
    char     lastSkipReason[96] = {0};

    int      sysMetricsCxScreen = 0;
    int      sysMetricsCyScreen = 0;
    DWORD    devModeWidth       = 0;
    DWORD    devModeHeight      = 0;
    RECT     dwmExtendedFrame   = {0,0,0,0};
    HRESULT  dwmExtendedFrameHr = 0;
    UINT     dpiX               = 0;
    UINT     dpiY               = 0;

    // Subclass diagnostics (Try #2 of the height-clamp defeat).
    BOOL     subclassInstalled       = FALSE;
    int      subclassPatchCount      = 0;     // total times we lifted cy
    int      subclassSuppressedCount = 0;     // times debounce skipped a patch
    LONG     subclassLastPreCy       = 0;     // last cy seen pre-patch
    LONG     subclassLastPostCy      = 0;     // last cy after patch
    DWORD    subclassLastPatchAgeMs  = 0;     // ms since last patch (or 0)
};

// Resolves GW2 main window. First tries the swap chain's OutputWindow (most
// reliable — Nexus is rendering INTO this window by definition), then falls
// back to class name "ArenaNet_Dx_Window_Class", then to enumerating
// top-level windows owned by aPid (when nonzero).
HWND GetGw2Window(void* swapChain, DWORD aPid);

bool IsExclusiveFullscreen(void* swapChain);

// Take ownership of the GW2 window: strip border, switch to WS_POPUP, resize
// to fill its monitor. Idempotent. Only succeeds if WindowMode == Windowed.
// Once managed, the addon owns window placement until ExitManaged() is called.
bool EnsureManaged(void* swapChain, DWORD aPid);
// Restore original style + placement, remove subclass, mark unmanaged.
// `sync` controls the restore-resize: false (default) uses
// SWP_ASYNCWINDOWPOS (safe from off-window-thread call sites like Nexus
// reload); true does a synchronous resize, required from the WM_CLOSE
// path so the restore completes before GW2 saves placement on quit.
void ExitManaged(bool sync = false);
bool IsManaged();

// Re-apply our managed style + DWM tweaks if GW2 has re-added a border.
// GW2 re-asserts WS_CAPTION when entering the 3D scene; this defends against
// that. Cheap to call every frame.
void ReinforceManagedStyle();

// Resize the (already managed/borderless) window to centered 16:9 on its
// monitor. Requires IsManaged() to be true. Idempotent.
bool ApplyPillarboxFix(void* swapChain, DWORD aPid);

// Resize back to monitor-fill (still borderless / managed). Idempotent.
void RestoreWindow();

bool IsFixActive();

// Populates a snapshot of the current window state for the debug overlay.
// Always safe to call; never modifies window state.
void FillDiagnostics(void* swapChain, DWORD aPid, WindowDiagnostics& out);

// Drain a pending WM_ACTIVATEAPP transition recorded by our WndProc hook.
// Safe to call every OnRender frame -- no-op if nothing pending. Doing the
// taskbar / overlay show-hide work HERE (outside the WndProc) avoids the
// re-entrant focus deadlock the in-hook version was hitting on alt-tab.
void ProcessPendingActivation();

// Returns the rect we last asked the OS to put the managed window at.
// This is the SOURCE OF TRUTH for the window position when we need it
// before async resizes have actually applied -- e.g., the overlay code
// must know where the window WILL BE, not where GetWindowRect currently
// reports it. False if the addon has never set a target (not managed).
bool GetCurrentManagedTargetRect(RECT& out);

// Multiple sources for "what is the actual monitor size." Used to debug the
// 48px bottom-gap on Win11 where rcMonitor is shrunk by the taskbar slot.
struct MonitorSizes
{
    LONG rcMonitorW = 0, rcMonitorH = 0;
    LONG rcWorkW    = 0, rcWorkH    = 0;
    LONG devmodeW   = 0, devmodeH   = 0;
    LONG gdiVertRes = 0, gdiHorzRes = 0;       // per primary display context
    LONG gdiDeskVR  = 0, gdiDeskHR  = 0;       // unscaled desktop res
    LONG dxgiW      = 0, dxgiH      = 0;       // IDXGIOutput::GetDesc
    HRESULT dxgiHr  = 0;
};
void QueryMonitorSizes(void* swapChain, DWORD aPid, MonitorSizes& out);

// Safely (no SWP_FRAMECHANGED, no z-order change, async) try resizing the
// managed window to the given dimensions. Returns false if not managed or
// no HWND. Use from manual buttons for exploring what sizes Windows will
// actually accept.
bool TryResizeManagedWindow(void* swapChain, DWORD aPid,
                            LONG x, LONG y, LONG w, LONG h);

// TEST: toggle WM_SIZE suppression in the subclass. When true, WM_SIZE
// messages never reach GW2's WndProc. Used to determine whether GW2's UI
// reset (minimap clamp on resize) is event-driven or poll-driven.
void SetSuppressWmSize(bool v);
bool GetSuppressWmSize();

// True after the WM_CLOSE handler has restored original style/placement
// for shutdown. Used to gate auto-manage in the OnRender state machine
// so we don't re-manage the window during GW2's quit sequence.
bool IsShuttingDown();

} // namespace ultrawide_fix
