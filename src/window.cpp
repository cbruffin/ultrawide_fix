#include "window.h"
#include "log.h"
#include "overlay.h"

#include <dxgi.h>
#include <dwmapi.h>
#include <ShellScalingApi.h>
#include <shellapi.h>
#include <cstring>

#pragma comment(lib, "shcore.lib")

#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "shell32.lib")

// DWM corner preference values from dwmapi.h (Win11 SDK). Define manually
// in case the toolchain's dwmapi.h is too old.
#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#ifndef DWMWCP_DONOTROUND
#define DWMWCP_DONOTROUND 1
#endif

namespace ultrawide_fix {

namespace {

constexpr const char kGw2WindowClass[] = "ArenaNet_Dx_Window_Class";

HWND            sGw2Hwnd = nullptr;
char            sHwndSource[24] = "(none)";
bool            sFixActive = false;

// Taskbar handling. HWND_TOPMOST alone doesn't reliably hide the Win11
// taskbar (it has its own z-order rules), so we explicitly hide the
// Shell_TrayWnd while we're at monitor-fill.
HWND            sTaskbarHwnd    = nullptr;
bool            sTaskbarHidden  = false;

// "Managed" = we've stripped the GW2 window border and are now responsible
// for its placement. Persists until ExitManaged() (addon unload) restores
// the original style and placement.
bool            sManaged       = false;
WINDOWPLACEMENT sOrigPlacement{};
LONG_PTR        sOrigStyle     = 0;
LONG_PTR        sOrigExStyle   = 0;

// The rect we last asked the OS to put our managed window in. Used by
// ReinforceManagedStyle to re-apply with explicit size: that path used to
// pass SWP_NOSIZE | SWP_NOMOVE, which combined with SWP_FRAMECHANGED
// caused a frame-recompute inflation (window grew by +22 wide / +26 tall
// at 144 DPI). Driving FRAMECHANGED with an explicit size avoids that.
RECT            sLastTargetRect = {0,0,0,0};
bool            sLastTargetSet  = false;

BOOL  sLastSetWindowPosOk  = FALSE;
DWORD sLastSetWindowPosErr = 0;
char  sLastSkipReason[96]  = {0};

// TEST: when true, our subclass swallows WM_SIZE before GW2 sees it.
// Used to determine whether GW2's UI reset (minimap clamp on resize) is
// event-driven (responds to WM_SIZE) or poll-driven (reads swap chain
// dimensions per frame). Visual rendering will look stretched while the
// flag is on -- swap chain stays at the pre-resize size because GW2's
// own ResizeBuffers call is gated by its WM_SIZE handler. That's expected
// for the test.
bool  sSuppressWmSize = false;

// Set true once the WM_CLOSE handler has run ExitManaged on this session.
// Without this, OnRender's auto-manage path saw !sManaged and would
// re-strip + re-install the subclass DURING shutdown, racing GW2's quit
// sequence and risking a poisoned save. One-way latch: stays true until
// the addon DLL is unloaded with the process.
bool  sShuttingDown = false;

// Phase flag for the deferred-strip path. Pre-resize is now posted async
// (SWP_ASYNCWINDOWPOS) and we return early; on the NEXT OnRender frame
// EnsureManaged is re-entered with sPendingStrip set, jumps past the
// prelude/pre-resize, and runs the synchronous style strip from a window
// state where the prior async resize has already been pumped. Keeps the
// strip's WM_STYLECHANGED dispatch off the same call stack as the
// pre-resize -- which historically was the deadlock-prone combo.
bool     sPendingStrip = false;
RECT     sPendingMonitorRect = {0,0,0,0};   // captured in phase 1, used in phase 2
unsigned sPhase2RetryCount   = 0;           // budget guard so we don't spin forever
constexpr unsigned kPhase2MaxRetries = 30;  // ~0.5s at 60fps before we give up and reset

// OFF-PRESENT STRIP DISPATCH.
//
// OnRender runs INSIDE GW2's Present call, where ReShade holds its runtime
// mutex. Our style strip (SetWindowLongPtr(GWL_STYLE)) synchronously sends
// WM_STYLECHANGING to the WndProc; ReShade's hooked handler then re-locks the
// mutex it already holds -> reentrant deadlock (only while ReShade's init
// overlaps our strip, hence the intermittent ~75% startup hang). Fix: post a
// private message and run the strip from GW2's message pump (DispatchMessage),
// which executes BETWEEN frames -- outside Present, so ReShade's mutex is not
// held. Correct by construction, not by timing. See Gw2WndProcHook handler.
constexpr UINT kMsgDoStrip = WM_APP + 0x51;
bool     sStripPosted = false;  // guard: don't re-post while one is in flight

struct EnumCtx
{
    DWORD pid;
    HWND  result;
};

BOOL CALLBACK EnumProc(HWND hwnd, LPARAM lParam)
{
    auto* ctx = reinterpret_cast<EnumCtx*>(lParam);
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != ctx->pid) return TRUE;
    if (!IsWindowVisible(hwnd)) return TRUE;
    if (GetWindow(hwnd, GW_OWNER) != nullptr) return TRUE;  // skip child/owned

    // Skip zero-area windows.
    RECT r{};
    GetWindowRect(hwnd, &r);
    if ((r.right - r.left) < 100 || (r.bottom - r.top) < 100) return TRUE;

    ctx->result = hwnd;
    return FALSE;  // stop
}

void CopyZ(char* dst, size_t dstSize, const char* src)
{
    if (dstSize == 0) return;
    size_t i = 0;
    for (; i < dstSize - 1 && src && src[i]; ++i) dst[i] = src[i];
    dst[i] = 0;
}

void SetSkip(const char* msg)
{
    CopyZ(sLastSkipReason, sizeof(sLastSkipReason), msg);
}

} // namespace

// Defined further down at ultrawide_fix scope; the kMsgDoStrip handler in
// Gw2WndProcHook (below) calls it before its definition appears.
static bool FinishManageStripAndFill(HWND hwnd, const RECT& mr);

HWND GetGw2Window(void* swapChain, DWORD aPid)
{
    if (sGw2Hwnd && IsWindow(sGw2Hwnd)) return sGw2Hwnd;

    if (swapChain)
    {
        auto* sc = static_cast<IDXGISwapChain*>(swapChain);
        DXGI_SWAP_CHAIN_DESC desc{};
        if (SUCCEEDED(sc->GetDesc(&desc)) && desc.OutputWindow && IsWindow(desc.OutputWindow))
        {
            sGw2Hwnd = desc.OutputWindow;
            CopyZ(sHwndSource, sizeof(sHwndSource), "swapchain");
            return sGw2Hwnd;
        }
    }

    HWND h = FindWindowA(kGw2WindowClass, nullptr);
    if (h)
    {
        sGw2Hwnd = h;
        CopyZ(sHwndSource, sizeof(sHwndSource), "class");
        return h;
    }

    if (aPid != 0)
    {
        EnumCtx ctx{ aPid, nullptr };
        EnumWindows(EnumProc, reinterpret_cast<LPARAM>(&ctx));
        if (ctx.result)
        {
            sGw2Hwnd = ctx.result;
            CopyZ(sHwndSource, sizeof(sHwndSource), "pid-enum");
            return sGw2Hwnd;
        }
    }

    CopyZ(sHwndSource, sizeof(sHwndSource), "(none)");
    return nullptr;
}

bool IsExclusiveFullscreen(void* swapChain)
{
    if (!swapChain) return false;
    auto* sc = static_cast<IDXGISwapChain*>(swapChain);
    BOOL fs = FALSE;
    HRESULT hr = sc->GetFullscreenState(&fs, nullptr);
    if (FAILED(hr)) return false;
    return fs == TRUE;
}

const char* WindowModeName(WindowMode m)
{
    switch (m)
    {
        case WindowMode::Windowed:            return "Windowed";
        case WindowMode::FullscreenWindowed:  return "FullscreenWindowed";
        case WindowMode::ExclusiveFullscreen: return "ExclusiveFullscreen";
        default:                              return "Unknown";
    }
}

WindowMode DetectWindowMode(HWND hwnd, void* swapChain)
{
    if (!hwnd) return WindowMode::Unknown;
    if (IsExclusiveFullscreen(swapChain)) return WindowMode::ExclusiveFullscreen;

    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    if (style & WS_CAPTION) return WindowMode::Windowed;

    // No caption -> popup/borderless. Decide between FullscreenWindowed and a
    // plain borderless window by comparing extents to the monitor's.
    RECT wnd{};
    if (!GetWindowRect(hwnd, &wnd)) return WindowMode::Unknown;

    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!mon || !GetMonitorInfoW(mon, &mi)) return WindowMode::Unknown;

    if (wnd.left   == mi.rcMonitor.left  && wnd.top    == mi.rcMonitor.top &&
        wnd.right  == mi.rcMonitor.right && wnd.bottom == mi.rcMonitor.bottom)
    {
        return WindowMode::FullscreenWindowed;
    }
    return WindowMode::Windowed;
}

bool IsFixActive() { return sFixActive; }
bool IsManaged()   { return sManaged; }

bool GetCurrentManagedTargetRect(RECT& out)
{
    if (!sLastTargetSet) return false;
    out = sLastTargetRect;
    return true;
}

// ProcessPendingActivation lives BELOW the second anonymous namespace --
// see further down in the file. (HideTaskbar / ShowTaskbar / the activation
// flags are all declared in that namespace, so the body needs to come
// after the namespace closes.)
// ReinforceManagedStyle is defined below the anon namespace so it can see
// ScopedDpi and ApplyDwmTweaks.

namespace {

// Force per-monitor DPI awareness on this thread for the duration of any
// Win32 call that talks in pixels. Otherwise on >100% display scaling our
// monitor rect comes back in logical pixels but SetWindowPos may interpret
// them as physical, leading to a window that's slightly too small.
struct ScopedDpi
{
    DPI_AWARENESS_CONTEXT prev;
    ScopedDpi()  : prev(SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {}
    ~ScopedDpi() { SetThreadDpiAwarenessContext(prev); }
};

bool MonitorRectFor(HWND hwnd, RECT& out)
{
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    if (!mon) return false;
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) return false;
    out = mi.rcMonitor;
    return true;
}

HWND GetTaskbar()
{
    if (sTaskbarHwnd && IsWindow(sTaskbarHwnd)) return sTaskbarHwnd;
    sTaskbarHwnd = FindWindowA("Shell_TrayWnd", nullptr);
    return sTaskbarHwnd;
}

// Defensive: clear any AppBar auto-hide state that v0.8.2 may have left
// behind. v0.8.2 set Shell_TrayWnd to ABS_AUTOHIDE in an attempt to
// release work-area reservation; that approach is abandoned (the shell
// re-shows the taskbar when in auto-hide mode, defeating SW_HIDE), but
// users who ran v0.8.2 may still have their taskbar stuck auto-hiding.
// Forcing back to ABS_ALWAYSONTOP on every manage entry is harmless if
// they were already in that state.
void ResetAppBarToAlwaysOnTop()
{
    HWND tb = GetTaskbar();
    if (!tb) return;
    APPBARDATA abd{};
    abd.cbSize = sizeof(abd);
    abd.hWnd   = tb;
    abd.lParam = ABS_ALWAYSONTOP;
    SHAppBarMessage(ABM_SETSTATE, &abd);
}

void HideTaskbar()
{
    ResetAppBarToAlwaysOnTop();
    HWND tb = GetTaskbar();
    if (tb && !sTaskbarHidden)
    {
        ShowWindow(tb, SW_HIDE);
        sTaskbarHidden = true;
    }
}

void ShowTaskbar()
{
    HWND tb = GetTaskbar();
    if (tb && sTaskbarHidden)
    {
        ShowWindow(tb, SW_SHOW);
        sTaskbarHidden = false;
    }
}

void ApplyDwmTweaks(HWND hwnd)
{
    DWORD pref = DWMWCP_DONOTROUND;
    DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE,
                          &pref, sizeof(pref));
    DWMNCRENDERINGPOLICY policy = DWMNCRP_DISABLED;
    DwmSetWindowAttribute(hwnd, DWMWA_NCRENDERING_POLICY,
                          &policy, sizeof(policy));
    BOOL allowNCPaint = FALSE;
    DwmSetWindowAttribute(hwnd, DWMWA_ALLOW_NCPAINT,
                          &allowNCPaint, sizeof(allowNCPaint));
}

// zOrder: HWND_TOPMOST to put above the taskbar (for monitor-fill state),
// HWND_NOTOPMOST to drop out of always-on-top, or nullptr to leave alone.
void Resize(HWND hwnd, LONG x, LONG y, LONG w, LONG h, HWND zOrder, UINT extraFlags = 0)
{
    UINT flags = SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS | extraFlags;
    if (zOrder == nullptr) flags |= SWP_NOZORDER;
    SetWindowPos(hwnd, zOrder, x, y, w, h, flags);
}

// ===== WndProc subclass to defeat GW2's height clamp =====
//
// Try #3. Switched from comctl32's SetWindowSubclass to raw
// SetWindowLongPtr(GWLP_WNDPROC) because the user reported subclass
// failed to install in v0.8.4 -- most likely GW2's process loads
// comctl32 v5 (legacy), in which SetWindowSubclass is unavailable.
// Raw GWLP_WNDPROC has no version dependency.
//
// Composition: we save the previous WndProc on install and CallWindowProc
// it from inside our proc. As long as nothing subclasses BETWEEN our
// install and uninstall, we'll cleanly restore on remove. Nexus subclasses
// at addon load time (much earlier than ours), so we end up outermost.
//
// Behavior remains the same as try #2:
//   - WM_WINDOWPOSCHANGING is post-patched (after CallWindowProc) to lift
//     cy back up to true monitor height when GW2 has clamped it.
//   - Debounced to kSubclassDebounceMs to cap any loop scenario where
//     GW2's WM_SIZE handler tries to push the size back down.

bool     sSubclassInstalled       = false;
WNDPROC  sPrevWndProc              = nullptr;
HWND     sSubclassedHwnd           = nullptr;
int      sSubclassPatchCount       = 0;
int      sSubclassSuppressedCount  = 0;
LONG     sSubclassLastPreCy        = 0;
LONG     sSubclassLastPostCy       = 0;
DWORD    sSubclassLastPatchTick    = 0;

// Diagnostic: how many messages have flowed through our hook total.
// If this stays 0 after install, the hook isn't being invoked.
unsigned sHookCallCount            = 0;

// Activation deferral: WM_ACTIVATEAPP arrives in our hook and we record
// the latest state here. OnRender drains via ProcessPendingActivation()
// to avoid deadlocks from running heavy Win32 ops inside the WndProc
// during a focus transition.
volatile bool sActivationPending = false;
volatile bool sActivationActive  = true;

constexpr DWORD kSubclassDebounceMs = 250;

// Source of truth for the target height: DEVMODE's physical pels. The
// standalone gap_test confirms this is 1440 on the user's setup, and it's
// independent of any AppBar reservation that might shrink rcMonitor inside
// the addon process.
LONG GetTrueMonitorHeight(HWND hwnd)
{
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    if (!mon) return 0;
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, reinterpret_cast<MONITORINFO*>(&mi))) return 0;
    LONG h = mi.rcMonitor.bottom - mi.rcMonitor.top;
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)
        && static_cast<LONG>(dm.dmPelsHeight) > h)
    {
        h = static_cast<LONG>(dm.dmPelsHeight);
    }
    return h;
}

LRESULT CALLBACK Gw2WndProcHook(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    ++sHookCallCount;

    // OFF-PRESENT STRIP. Posted by EnsureManaged instead of stripping inline
    // on the OnRender (in-Present) call stack. We're now in the message pump,
    // between frames -- ReShade does not hold its Present mutex here, so the
    // synchronous WM_STYLECHANGING that FinishManageStripAndFill triggers
    // cannot reenter-deadlock it. Runs before the style-gate below because at
    // strip time the window is still unmanaged (would otherwise chain out).
    if (msg == kMsgDoStrip)
    {
        // Honor cancellation: ExitManaged clears sStripPosted if the addon was
        // disabled/closed between post and dispatch.
        if (!sStripPosted)
        {
            Log("kMsgDoStrip: canceled before dispatch, ignoring");
            return 0;
        }
        sStripPosted = false;
        if (!sManaged && !sShuttingDown && IsWindow(hwnd))
        {
            Log("kMsgDoStrip: running deferred strip from message pump (off-Present)");
            FinishManageStripAndFill(hwnd, sPendingMonitorRect);
        }
        else
        {
            Log("kMsgDoStrip: skipped (sManaged=%d sShuttingDown=%d)",
                sManaged ? 1 : 0, sShuttingDown ? 1 : 0);
        }
        return 0;
    }

    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    bool managedStyle = (style & WS_POPUP) && !(style & WS_CAPTION);

    // VERBOSE: per-message hook tracing (uncomment for debug runs)
    // if (sHookCallCount <= 3)
    // {
    //     Log("Hook fire #%u: msg=0x%04x managed=%d",
    //         sHookCallCount, msg, managedStyle ? 1 : 0);
    // }

    // ALT-TAB FOCUS HANDLING.
    //
    // When GW2 loses/gains foreground we want to toggle the taskbar and
    // our black pillars. BUT we must NOT call ShowWindow / SetWindowPos
    // / SHAppBarMessage from inside this WndProc handler -- those Win32
    // operations re-enter the focus and z-order machinery during
    // alt-tab, which then needs to dispatch sync messages back into our
    // WndProc, which is still blocked here. Classic re-entrant deadlock.
    //
    // So just record the latest activation state and let OnRender pick
    // it up via ProcessPendingActivation() -- OnRender runs outside the
    // WndProc dispatch and can safely do this work.
    if (msg == WM_ACTIVATEAPP && sManaged)
    {
        const bool active = (wp != 0);
        Log("WM_ACTIVATEAPP active=%d (deferred to OnRender)",
            active ? 1 : 0);
        sActivationActive  = active;
        sActivationPending = true;
        // Fall through to chain so GW2 processes the message normally.
    }

    // TEST: WM_SIZE suppression. When the test flag is on, swallow the
    // message before it reaches GW2's WndProc -- the goal is to determine
    // whether GW2's UI reset (minimap clamp on resize) is event-driven
    // by WM_SIZE or driven by something else (per-frame poll, etc).
    // Rendering may look stretched while suppressing; that's expected.
    if (msg == WM_SIZE && sSuppressWmSize)
    {
        Log("WM_SIZE suppressed (test mode) wParam=%llu lParam=0x%llx",
            (unsigned long long)wp, (unsigned long long)lp);
        return 0;
    }

    // QUIT-TIME PLACEMENT POISON-PILL GUARD.
    //
    // Anti-fixup (below) reverts every WPC GW2 proposes, but GW2's INTERNAL
    // placement state still tracks what GW2 *proposed*, not what we
    // overwrote. On clean exit, GW2 saves that internal (inflated) rect to
    // Local.dat -- and the next launch starts from the inflated rect, where
    // ANY SetWindowPos hangs the renderer. We can't influence GW2's
    // internal tracking, but we CAN restore the original style + placement
    // BEFORE GW2's quit-time save runs, so what GW2 saves is the original
    // windowed rect.
    //
    // Capture sPrevWndProc before ExitManaged() clears it, then chain to
    // the original WndProc directly so GW2 still gets WM_CLOSE.
    if (msg == WM_CLOSE && sManaged)
    {
        Log("WM_CLOSE: restoring original style + placement before chain (avoid poisoned save)");
        // LOAD-BEARING ORDER: capture sPrevWndProc into a local BEFORE
        // calling ExitManaged. ExitManaged invokes RemoveGw2Subclass which
        // nulls sPrevWndProc -- if we read it after, we'd chain through
        // DefWindowProcW and GW2 would never see WM_CLOSE, leaving an
        // orphaned process. Don't reorder these two lines.
        WNDPROC origProc = sPrevWndProc;
        ExitManaged(/*sync=*/true);
        // Latch shutdown so OnRender's auto-manage path doesn't race GW2's
        // quit sequence by re-stripping + re-installing the subclass on
        // subsequent frames. One-way: stays set for the rest of this
        // process's life.
        sShuttingDown = true;
        Log("WM_CLOSE: sShuttingDown latched");
        return CallWindowProcW(origProc ? origProc : DefWindowProcW,
                               hwnd, msg, wp, lp);
    }

    // STYLE RE-ASSERTION GUARD.
    //
    // While sManaged is true, the user's intent is "the window is borderless
    // and we own its placement." GW2 routinely re-asserts WS_CAPTION /
    // WS_OVERLAPPEDWINDOW behind our back (especially on world entry/exit).
    // When that happens, a subsequent SWP_FRAMECHANGED message would
    // recompute the frame against the re-asserted overlapped style at 144
    // DPI -- and that's exactly what produced the +22w/+26h inflation we
    // saw in the diagnostic logs (the 19-48px bottom gap).
    //
    // Catch it at the door: if the style currently has caption/thickframe
    // and we're processing a frame-affecting message, re-strip RIGHT NOW
    // so the chain processes against WS_POPUP, not WS_OVERLAPPEDWINDOW.
    if (sManaged && !managedStyle &&
        (msg == WM_WINDOWPOSCHANGING ||
         msg == WM_NCCALCSIZE        ||
         msg == WM_STYLECHANGED      ||
         msg == WM_STYLECHANGING))
    {
        LONG_PTR newStyle = (style & ~WS_OVERLAPPEDWINDOW) | WS_POPUP;
        SetWindowLongPtrW(hwnd, GWL_STYLE, newStyle);
        // VERBOSE: per-restrip log (fires 30+ times per transition; uncomment for debug)
        // Log("Pre-chain re-strip on msg=0x%04x: 0x%llx -> 0x%llx",
        //     msg, (unsigned long long)style, (unsigned long long)newStyle);
        style         = newStyle;
        managedStyle  = true;
    }

    if (!managedStyle || !sPrevWndProc)
    {
        // VERBOSE: log frame-relevant messages while style is temporarily
        // unmanaged (uncomment for debug)
        // if (sManaged && (msg == WM_WINDOWPOSCHANGING ||
        //                  msg == WM_WINDOWPOSCHANGED  ||
        //                  msg == WM_NCCALCSIZE        ||
        //                  msg == WM_SIZE              ||
        //                  msg == WM_STYLECHANGED      ||
        //                  msg == WM_STYLECHANGING))
        // {
        //     Log("Hook (unmanaged-style, sManaged=1): msg=0x%04x style=0x%llx",
        //         msg, (unsigned long long)style);
        // }
        return CallWindowProcW(sPrevWndProc ? sPrevWndProc : DefWindowProcW,
                               hwnd, msg, wp, lp);
    }

    auto callChain = [&]() {
        return CallWindowProcW(sPrevWndProc, hwnd, msg, wp, lp);
    };

    if (msg == WM_GETMINMAXINFO)
    {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
        // VERBOSE: per-MMI tracing (uncomment for debug)
        // Log("MMI pre: maxPos=(%ld,%ld) maxSize=(%ld,%ld) maxTrack=(%ld,%ld) minTrack=(%ld,%ld)",
        //     mmi->ptMaxPosition.x, mmi->ptMaxPosition.y,
        //     mmi->ptMaxSize.x,     mmi->ptMaxSize.y,
        //     mmi->ptMaxTrackSize.x, mmi->ptMaxTrackSize.y,
        //     mmi->ptMinTrackSize.x, mmi->ptMinTrackSize.y);

        LONG monH = GetTrueMonitorHeight(hwnd);
        if (monH > 0)
        {
            HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
            MONITORINFOEXW mi{};
            mi.cbSize = sizeof(mi);
            LONG monW = 0;
            if (mon && GetMonitorInfoW(mon, reinterpret_cast<MONITORINFO*>(&mi)))
            {
                monW = mi.rcMonitor.right - mi.rcMonitor.left;
                DEVMODEW dm{};
                dm.dmSize = sizeof(dm);
                if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)
                    && static_cast<LONG>(dm.dmPelsWidth) > monW)
                {
                    monW = static_cast<LONG>(dm.dmPelsWidth);
                }
            }
            if (mmi->ptMaxSize.y      < monH) mmi->ptMaxSize.y      = monH;
            if (mmi->ptMaxTrackSize.y < monH) mmi->ptMaxTrackSize.y = monH;
            if (monW > 0)
            {
                if (mmi->ptMaxSize.x      < monW) mmi->ptMaxSize.x      = monW;
                if (mmi->ptMaxTrackSize.x < monW) mmi->ptMaxTrackSize.x = monW;
            }
        }
        LRESULT r = callChain();
        // VERBOSE: per-MMI tracing (uncomment for debug)
        // Log("MMI post: maxPos=(%ld,%ld) maxSize=(%ld,%ld) maxTrack=(%ld,%ld) minTrack=(%ld,%ld)",
        //     mmi->ptMaxPosition.x, mmi->ptMaxPosition.y,
        //     mmi->ptMaxSize.x,     mmi->ptMaxSize.y,
        //     mmi->ptMaxTrackSize.x, mmi->ptMaxTrackSize.y,
        //     mmi->ptMinTrackSize.x, mmi->ptMinTrackSize.y);
        return r;
    }

    if (msg == WM_WINDOWPOSCHANGING)
    {
        auto* pos = reinterpret_cast<WINDOWPOS*>(lp);
        // VERBOSE: per-WPC tracing (uncomment for debug)
        // Log("WPC pre: x=%ld y=%ld cx=%ld cy=%ld flags=0x%x hwndAfter=%p",
        //     pos->x, pos->y, pos->cx, pos->cy, pos->flags, pos->hwndInsertAfter);
        const LONG preCx = pos->cx, preCy = pos->cy;
        const LONG preX = pos->x,  preY  = pos->y;

        // ANTI-FIXUP: GW2's WndProc takes our SetWindowPos rect, treats it
        // as a CLIENT rect, runs AdjustWindowRectExForDpi against the
        // original WS_OVERLAPPEDWINDOW style, and re-issues SetWindowPos
        // with the resulting INFLATED window rect. At 144 DPI that's
        // (-12, -45, +12, +12) of NC area added on each side -- producing
        // the off-screen top + bottom 19px gap the user reported.
        //
        // If this WPC is an EXPLICIT resize (not NOSIZE/NOMOVE) and the
        // requested rect differs from our intended sLastTargetRect, it's
        // GW2's fix-up. Revert to our intended rect before the chain runs.
        const bool explicitResize =
            !(pos->flags & SWP_NOSIZE) && !(pos->flags & SWP_NOMOVE) &&
            pos->cx > 0 && pos->cy > 0;
        if (explicitResize && sLastTargetSet)
        {
            const LONG tx = sLastTargetRect.left;
            const LONG ty = sLastTargetRect.top;
            const LONG tw = sLastTargetRect.right  - sLastTargetRect.left;
            const LONG th = sLastTargetRect.bottom - sLastTargetRect.top;
            if (pos->x != tx || pos->y != ty ||
                pos->cx != tw || pos->cy != th)
            {
                Log("Anti-fixup: WPC %ld,%ld %ldx%ld -> %ld,%ld %ldx%ld",
                    pos->x, pos->y, pos->cx, pos->cy, tx, ty, tw, th);
                pos->x  = tx;
                pos->y  = ty;
                pos->cx = tw;
                pos->cy = th;
            }
        }

        LRESULT result = callChain();

        // VERBOSE: per-WPC tracing (uncomment for debug)
        // Log("WPC post-chain: x=%ld y=%ld cx=%ld cy=%ld flags=0x%x",
        //     pos->x, pos->y, pos->cx, pos->cy, pos->flags);

        if (!(pos->flags & SWP_NOSIZE))
        {
            LONG monH = GetTrueMonitorHeight(hwnd);
            const DWORD now = GetTickCount();
            const bool needsPatch =
                monH > 0 && pos->cy < monH && pos->cy >= (monH * 3 / 4);

            if (needsPatch)
            {
                if ((now - sSubclassLastPatchTick) >= kSubclassDebounceMs)
                {
                    sSubclassLastPreCy     = pos->cy;
                    pos->cy                = monH;
                    sSubclassLastPostCy    = monH;
                    sSubclassLastPatchTick = now;
                    ++sSubclassPatchCount;
                    Log("WPC patched cy: %ld -> %ld", preCy, monH);
                }
                else
                {
                    ++sSubclassSuppressedCount;
                    Log("WPC patch suppressed (debounce, %ums since last)",
                        now - sSubclassLastPatchTick);
                }
            }
        }
        return result;
    }

    if (msg == WM_WINDOWPOSCHANGED)
    {
        // VERBOSE: per-WPC'D tracing (uncomment for debug)
        // auto* pos = reinterpret_cast<WINDOWPOS*>(lp);
        // Log("WPC'D: x=%ld y=%ld cx=%ld cy=%ld flags=0x%x",
        //     pos->x, pos->y, pos->cx, pos->cy, pos->flags);
        return callChain();
    }

    if (msg == WM_NCCALCSIZE)
    {
        // VERBOSE: per-NCCS tracing (uncomment for debug)
        // if (wp != 0)
        // {
        //     auto* p = reinterpret_cast<NCCALCSIZE_PARAMS*>(lp);
        //     Log("NCCS pre: rgrc[0]=(%ld,%ld,%ld,%ld) rgrc[1]=(%ld,%ld,%ld,%ld) rgrc[2]=(%ld,%ld,%ld,%ld)",
        //         p->rgrc[0].left, p->rgrc[0].top, p->rgrc[0].right, p->rgrc[0].bottom,
        //         p->rgrc[1].left, p->rgrc[1].top, p->rgrc[1].right, p->rgrc[1].bottom,
        //         p->rgrc[2].left, p->rgrc[2].top, p->rgrc[2].right, p->rgrc[2].bottom);
        //     LRESULT r = callChain();
        //     Log("NCCS post: rgrc[0]=(%ld,%ld,%ld,%ld) rgrc[1]=(%ld,%ld,%ld,%ld) rgrc[2]=(%ld,%ld,%ld,%ld)",
        //         p->rgrc[0].left, p->rgrc[0].top, p->rgrc[0].right, p->rgrc[0].bottom,
        //         p->rgrc[1].left, p->rgrc[1].top, p->rgrc[1].right, p->rgrc[1].bottom,
        //         p->rgrc[2].left, p->rgrc[2].top, p->rgrc[2].right, p->rgrc[2].bottom);
        //     return r;
        // }
        // else
        // {
        //     RECT* r = reinterpret_cast<RECT*>(lp);
        //     Log("NCCS pre (simple): rect=(%ld,%ld,%ld,%ld)",
        //         r->left, r->top, r->right, r->bottom);
        //     LRESULT result = callChain();
        //     Log("NCCS post (simple): rect=(%ld,%ld,%ld,%ld)",
        //         r->left, r->top, r->right, r->bottom);
        //     return result;
        // }
        return callChain();
    }

    if (msg == WM_SIZE)
    {
        // VERBOSE: per-SIZE tracing (uncomment for debug)
        // Log("SIZE: wParam=%llu w=%d h=%d",
        //     (unsigned long long)wp, LOWORD(lp), HIWORD(lp));
        return callChain();
    }

    return callChain();
}

bool InstallGw2Subclass(HWND hwnd)
{
    if (sSubclassInstalled)
    {
        Log("InstallGw2Subclass: already installed (hwnd=%p)", hwnd);
        return true;
    }
    SetLastError(0);
    LONG_PTR prev = SetWindowLongPtrW(hwnd, GWLP_WNDPROC,
                                      reinterpret_cast<LONG_PTR>(Gw2WndProcHook));
    DWORD err = GetLastError();
    if (prev == 0 && err != 0)
    {
        Log("InstallGw2Subclass FAILED: hwnd=%p err=%lu", hwnd, err);
        return false;
    }
    sPrevWndProc             = reinterpret_cast<WNDPROC>(prev);
    sSubclassedHwnd          = hwnd;
    sSubclassInstalled       = true;
    sSubclassPatchCount      = 0;
    sSubclassSuppressedCount = 0;
    sSubclassLastPreCy       = 0;
    sSubclassLastPostCy      = 0;
    sSubclassLastPatchTick   = 0;
    Log("InstallGw2Subclass OK: hwnd=%p prevProc=%p", hwnd, prev);
    return true;
}

void RemoveGw2Subclass(HWND hwnd)
{
    if (!sSubclassInstalled) return;
    if (sPrevWndProc && sSubclassedHwnd == hwnd)
    {
        SetWindowLongPtrW(hwnd, GWLP_WNDPROC,
                          reinterpret_cast<LONG_PTR>(sPrevWndProc));
        Log("RemoveGw2Subclass OK: hwnd=%p restored proc=%p",
            hwnd, sPrevWndProc);
    }
    sPrevWndProc       = nullptr;
    sSubclassedHwnd    = nullptr;
    sSubclassInstalled = false;
}

} // namespace

void ProcessPendingActivation()
{
    if (!sActivationPending) return;
    sActivationPending = false;
    const bool active = sActivationActive;
    Log("ProcessPendingActivation: active=%d sManaged=%d sFixActive=%d",
        active ? 1 : 0, sManaged ? 1 : 0, sFixActive ? 1 : 0);

    if (!sManaged) return;

    if (active)
    {
        HideTaskbar();
        if (sFixActive && sLastTargetSet)
        {
            HWND hwnd = sGw2Hwnd;
            if (hwnd && IsWindow(hwnd))
            {
                OverlayShowFor(hwnd, sLastTargetRect);
            }
        }
    }
    else
    {
        ShowTaskbar();
        OverlayHide();
    }
}

void ReinforceManagedStyle()
{
    if (!sManaged) return;
    HWND hwnd = sGw2Hwnd;
    if (!hwnd || !IsWindow(hwnd)) return;

    ScopedDpi dpi;
    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    if ((style & (WS_CAPTION | WS_THICKFRAME)) == 0)
    {
        // Style is already stripped. No work to do; importantly, do NOT
        // call SetWindowPos with FRAMECHANGED here -- doing so with
        // NOSIZE | NOMOVE inflates the window via cached frame metrics.
        Log("Reinforce: style already stripped (0x%llx), nop",
            (unsigned long long)style);
        return;
    }

    // GW2 re-added the border (typically when entering 3D scene). Re-strip.
    LONG_PTR newStyle = (style & ~WS_OVERLAPPEDWINDOW) | WS_POPUP;
    SetWindowLongPtrW(hwnd, GWL_STYLE, newStyle);
    ApplyDwmTweaks(hwnd);

    // Re-apply our last managed rect with EXPLICIT size. SWP_FRAMECHANGED
    // is required here so the new (no-NC) style is picked up, but driving
    // it with a real cx/cy (no NOSIZE/NOMOVE) avoids the frame-cache
    // inflation we observed at 144 DPI.
    if (sLastTargetSet)
    {
        const LONG w = sLastTargetRect.right  - sLastTargetRect.left;
        const LONG h = sLastTargetRect.bottom - sLastTargetRect.top;
        Log("Reinforce: re-stripping (style 0x%llx -> 0x%llx) and re-applying %ld,%ld %ldx%ld",
            (unsigned long long)style, (unsigned long long)newStyle,
            sLastTargetRect.left, sLastTargetRect.top, w, h);
        SetWindowPos(hwnd, nullptr,
                     sLastTargetRect.left, sLastTargetRect.top, w, h,
                     SWP_FRAMECHANGED | SWP_NOZORDER | SWP_NOACTIVATE |
                     SWP_ASYNCWINDOWPOS);
    }
    else
    {
        Log("Reinforce: re-stripping (style 0x%llx -> 0x%llx) but no target rect saved",
            (unsigned long long)style, (unsigned long long)newStyle);
        SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                     SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER |
                     SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
    }
}

// Phase 2 of the deferred-strip path. Runs the synchronous style-strip,
// DWM tweaks, subclass install, manage-fill resize, and taskbar hide.
// Called either inline (when no pre-resize was needed) or on the OnRender
// frame AFTER an async pre-resize was posted.
static bool FinishManageStripAndFill(HWND hwnd, const RECT& mr)
{
    LONG_PTR newStyle = (sOrigStyle & ~(WS_OVERLAPPEDWINDOW)) | WS_POPUP;
    Log("EnsureManaged: step=SetWindowLongPtr(style) begin newStyle=0x%llx",
        (unsigned long long)newStyle);
    SetWindowLongPtrW(hwnd, GWL_STYLE, newStyle);
    Log("EnsureManaged: step=SetWindowLongPtr(style) done");

    Log("EnsureManaged: step=ApplyDwmTweaks begin");
    ApplyDwmTweaks(hwnd);
    Log("EnsureManaged: step=ApplyDwmTweaks done");

    Log("EnsureManaged: stripped style 0x%llx -> 0x%llx, mr=%ld,%ld,%ld,%ld",
        (unsigned long long)sOrigStyle, (unsigned long long)newStyle,
        mr.left, mr.top, mr.right, mr.bottom);

    // Install the height-clamp-defeat subclass BEFORE the first resize so
    // the WM_WINDOWPOSCHANGING that resize generates flows through our
    // post-patcher.
    InstallGw2Subclass(hwnd);

    Log("EnsureManaged: SetWindowPos manage-fill x=%ld y=%ld w=%ld h=%ld",
        mr.left, mr.top, mr.right - mr.left, mr.bottom - mr.top);
    sLastTargetRect = mr;
    sLastTargetSet  = true;
    Resize(hwnd,
           mr.left, mr.top, mr.right - mr.left, mr.bottom - mr.top,
           nullptr,
           SWP_FRAMECHANGED);
    {
        RECT after{};
        GetWindowRect(hwnd, &after);
        Log("EnsureManaged: post-resize GetWindowRect = %ld,%ld,%ld,%ld (%ldx%ld)",
            after.left, after.top, after.right, after.bottom,
            after.right - after.left, after.bottom - after.top);
    }

    HideTaskbar();

    sManaged = true;
    sLastSkipReason[0] = 0;
    return true;
}

bool EnsureManaged(void* swapChain, DWORD aPid)
{
    if (sManaged) return true;

    // Don't initiate (or continue) management once shutdown has been
    // latched -- avoids racing GW2's quit sequence with a re-strip.
    // Also clears any pending phase-2 work so the addon's static state
    // is consistent for the rest of the process lifetime.
    if (sShuttingDown)
    {
        if (sPendingStrip)
        {
            Log("EnsureManaged: shutdown latched; dropping pending strip");
            sPendingStrip     = false;
            sPhase2RetryCount = 0;
        }
        sStripPosted = false;  // cancel any off-Present strip still queued
        SetSkip("manage: shutdown latched");
        return false;
    }

    ScopedDpi dpi;

    // PHASE 2: deferred-strip continuation. A previous EnsureManaged call
    // posted an async pre-resize and bailed; by now (the next OnRender
    // frame) the window thread has pumped that message. Run the
    // synchronous strip from a known-good wide rect. Skips the prelude
    // (already done) so we don't trash sOrigPlacement / sOrigStyle.
    if (sPendingStrip)
    {
        HWND h = sGw2Hwnd;
        if (!h || !IsWindow(h))
        {
            sPendingStrip     = false;
            sPhase2RetryCount = 0;
            SetSkip("manage: phase-2 HWND lost");
            Log("EnsureManaged: phase-2 skip (HWND missing/invalid)");
            return false;
        }
        // Verify the async pre-resize has actually been processed by the
        // window thread before we strip. If something else (e.g. "Manage
        // now" button) re-entered EnsureManaged in the same frame as
        // phase 1, the queued WM_WINDOWPOSCHANGED hasn't pumped yet and
        // the window is still narrow -- stripping now would hit the same
        // sync-WM_STYLECHANGED-while-narrow deadlock that we're trying
        // to avoid. Stay in phase 2 (don't clear the flag) and retry --
        // up to a budget so we don't spin forever if something goes
        // pathologically wrong.
        RECT phase2cur{};
        if (GetWindowRect(h, &phase2cur))
        {
            const LONG phase2curW = phase2cur.right - phase2cur.left;
            const LONG phase2monW =
                sPendingMonitorRect.right - sPendingMonitorRect.left;
            if (phase2curW < (phase2monW * 4 / 5))
            {
                if (++sPhase2RetryCount > kPhase2MaxRetries)
                {
                    Log("EnsureManaged: phase 2 retry budget exhausted (%u retries) -- aborting deferred manage, will re-enter phase 1",
                        sPhase2RetryCount);
                    sPendingStrip      = false;
                    sPhase2RetryCount  = 0;
                    SetSkip("manage: phase-2 retry exhausted (resize never landed)");
                    return false;
                }
                Log("EnsureManaged: phase 2 retry %u/%u -- async pre-resize not yet landed (curW=%ld monW=%ld)",
                    sPhase2RetryCount, kPhase2MaxRetries,
                    phase2curW, phase2monW);
                return false;
            }
        }
        sPendingStrip     = false;
        sPhase2RetryCount = 0;
        Log("EnsureManaged: phase 2 (post-async pre-resize) hwnd=%p", h);
        return FinishManageStripAndFill(h, sPendingMonitorRect);
    }

    HWND hwnd = GetGw2Window(swapChain, aPid);
    Log("EnsureManaged: hwnd=%p pid=%lu", hwnd, aPid);
    if (!hwnd) { SetSkip("manage: no HWND"); Log("EnsureManaged: skip (no HWND)"); return false; }

    Log("EnsureManaged: step=DetectWindowMode begin");
    WindowMode mode = DetectWindowMode(hwnd, swapChain);
    Log("EnsureManaged: step=DetectWindowMode done mode=%d", static_cast<int>(mode));
    if (mode != WindowMode::Windowed)
    {
        SetSkip("manage: requires Windowed mode (-windowed launch flag)");
        Log("EnsureManaged: skip (mode!=Windowed)");
        return false;
    }

    RECT cur{};
    Log("EnsureManaged: step=GetWindowRect begin");
    if (!GetWindowRect(hwnd, &cur)) { SetSkip("manage: GetWindowRect failed"); Log("EnsureManaged: skip (GetWindowRect failed)"); return false; }
    Log("EnsureManaged: step=GetWindowRect done cur=%ld,%ld,%ld,%ld",
        cur.left, cur.top, cur.right, cur.bottom);
    if ((cur.right - cur.left) < 800 || (cur.bottom - cur.top) < 600)
    {
        SetSkip("manage: window too small (pre-init?)");
        Log("EnsureManaged: skip (too small %ldx%ld)",
            cur.right - cur.left, cur.bottom - cur.top);
        return false;
    }

    sOrigPlacement = WINDOWPLACEMENT{};
    sOrigPlacement.length = sizeof(WINDOWPLACEMENT);
    Log("EnsureManaged: step=GetWindowPlacement begin");
    if (!GetWindowPlacement(hwnd, &sOrigPlacement))
    {
        SetSkip("manage: GetWindowPlacement failed");
        Log("EnsureManaged: skip (GetWindowPlacement failed)");
        return false;
    }
    Log("EnsureManaged: step=GetWindowPlacement done");
    sOrigStyle   = GetWindowLongPtrW(hwnd, GWL_STYLE);
    sOrigExStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    Log("EnsureManaged: step=ReadStyle done style=0x%llx exStyle=0x%llx",
        (unsigned long long)sOrigStyle, (unsigned long long)sOrigExStyle);

    // Query monitor BEFORE the style strip. We need the monitor rect for
    // the pre-resize guard, and there's no reason to wait until after the
    // strip -- monitor lookup doesn't depend on style.
    RECT mr{};
    Log("EnsureManaged: step=MonitorRectFor begin");
    if (!MonitorRectFor(hwnd, mr))
    {
        SetSkip("manage: MonitorFromWindow failed");
        Log("EnsureManaged: skip (MonitorFromWindow failed)");
        return false;
    }
    Log("EnsureManaged: step=MonitorRectFor done mr=%ld,%ld,%ld,%ld",
        mr.left, mr.top, mr.right, mr.bottom);

    // PRE-RESIZE GUARD (narrow-start case).
    //
    // GW2 saves its last window placement on exit. If a previous session
    // ended at char-select, the saved placement is the narrow 16:9 rect
    // (~2582x1496). When we strip styles below, SetWindowLongPtrW
    // synchronously dispatches WM_STYLECHANGED to GW2's WndProc; from a
    // narrow starting state, GW2's handler has been observed to hang
    // (probably swap-chain rebuild). Pre-grow to the monitor rect first,
    // with SWP_NOSENDCHANGING so GW2's WndProc never sees the WPC.
    //
    // We only fire this for narrow starts. If the saved placement is
    // monitor-wide-or-larger (the post-anti-fixup poison case), the
    // pre-resize itself hangs from that state -- attempting it here makes
    // things worse, not better. The poison case is prevented at the source
    // by the WM_CLOSE handler in our subclass, which restores original
    // placement before GW2's quit-time save runs.
    //
    // CRITICAL: this must run BEFORE SetWindowLongPtr, not after.
    {
        const LONG curW = cur.right - cur.left;
        const LONG monW = mr.right - mr.left;
        const LONG monH = mr.bottom - mr.top;
        // Threshold is monW*4/5 (80%) rather than 3/4 so the guard also
        // fires for 21:9 panels: on a 3440x1440 monitor the saved 16:9
        // state is ~2582 wide, which clears 3/4 (=2580) but trips 4/5
        // (=2752). Catches every ultrawide, no-op for 16:9 monitors.
        if (curW < (monW * 4 / 5))
        {
            Log("EnsureManaged: pre-resize from narrow start (curW=%ld monW=%ld) -- POST async, defer strip to next frame",
                curW, monW);
            // Post the resize to the window's input queue (ASYNCWINDOWPOS)
            // and skip the WM_WINDOWPOSCHANGING dispatch (NOSENDCHANGING).
            // The synchronous SetWindowLongPtr(style strip) that would
            // otherwise come next has been observed to deadlock against
            // GW2's renderer when on the same call stack as a sync
            // pre-resize -- the strip's WM_STYLECHANGED dispatch lands
            // while GW2's WndProc is mid-WM_SIZE handler. Decouple by
            // returning here; on the NEXT OnRender frame the window
            // thread has pumped the resize and the strip runs cleanly.
            SetWindowPos(hwnd, nullptr, mr.left, mr.top, monW, monH,
                         SWP_NOACTIVATE | SWP_NOZORDER |
                         SWP_NOSENDCHANGING | SWP_ASYNCWINDOWPOS);
            sPendingMonitorRect = mr;
            sPendingStrip       = true;
            sPhase2RetryCount   = 0;
            Log("EnsureManaged: pre-resize posted; sPendingStrip=true, returning false to defer");
            return false;
        }
    }

    // No pre-resize was needed (already wide). The strip itself must NOT run
    // here: this call stack is inside GW2's Present (OnRender), where ReShade
    // holds its runtime mutex and the strip's synchronous WM_STYLECHANGING
    // reenter-deadlocks it (~75% startup hang with ReShade). Install our
    // subclass first (swapping GWLP_WNDPROC sends no messages), then post the
    // strip to the window's own message pump so FinishManageStripAndFill runs
    // between frames, off the Present stack. Idempotent: re-entered every
    // OnRender frame until the posted message lands and sets sManaged.
    sPendingMonitorRect = mr;
    InstallGw2Subclass(hwnd);
    if (!sStripPosted)
    {
        if (PostMessageW(hwnd, kMsgDoStrip, 0, 0))
        {
            sStripPosted = true;
            Log("EnsureManaged: strip posted to pump (off-Present); deferring");
        }
        else
        {
            Log("EnsureManaged: PostMessage(kMsgDoStrip) FAILED err=%lu -- "
                "falling back to inline strip", GetLastError());
            return FinishManageStripAndFill(hwnd, mr);
        }
    }
    return false;  // not managed yet; strip runs in the pump
}

void ExitManaged(bool sync)
{
    // Always clear any pending phase-2 strip on exit. We could be partway
    // through deferred manage (phase 1 ran, phase 2 hasn't yet) when the
    // user disables the addon or WM_CLOSE arrives -- in which case
    // sManaged is still false but sPendingStrip is true.
    if (sPendingStrip)
    {
        Log("ExitManaged: clearing pending strip (deferred manage was in flight)");
        sPendingStrip     = false;
        sPhase2RetryCount = 0;
    }
    // Cancel any strip posted to the pump but not yet dispatched. The queued
    // kMsgDoStrip may still arrive; clearing the intent flag makes its handler
    // a no-op so we don't strip after an exit/disable.
    if (sStripPosted)
    {
        Log("ExitManaged: canceling posted strip (kMsgDoStrip in flight)");
        sStripPosted = false;
    }

    if (!sManaged) return;
    ScopedDpi dpi;
    // Always restore taskbar visibility on exit, even if RestoreWindow
    // wasn't the last thing called.
    ShowTaskbar();
    HWND hwnd = sGw2Hwnd;
    if (hwnd && IsWindow(hwnd))
    {
        // Remove the subclass FIRST, before any size-changing operation,
        // so the restore-resize is processed by GW2's normal WndProc
        // without our height patcher in the way.
        RemoveGw2Subclass(hwnd);

        SetWindowLongPtrW(hwnd, GWL_STYLE,   sOrigStyle);
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, sOrigExStyle);
        // Default path uses SWP_ASYNCWINDOWPOS -- safe when called from
        // off-window-thread contexts (Nexus reload) where sync would risk
        // a message-pump deadlock. WM_CLOSE path passes sync=true: we're
        // already on the window thread there, AND the resize MUST land
        // before we chain to GW2's WndProc (which goes on to save
        // placement). An async post would not be processed in time.
        const RECT& r = sOrigPlacement.rcNormalPosition;
        UINT flags = SWP_FRAMECHANGED | SWP_NOZORDER | SWP_NOACTIVATE;
        if (!sync) flags |= SWP_ASYNCWINDOWPOS;
        SetWindowPos(hwnd, nullptr, r.left, r.top,
                     r.right - r.left, r.bottom - r.top, flags);
    }
    sManaged       = false;
    sFixActive     = false;
    sLastTargetSet = false;
}

bool ApplyPillarboxFix(void* swapChain, DWORD aPid)
{
    if (sFixActive) return true;
    sLastSkipReason[0] = 0;
    ScopedDpi dpi;

    if (!sManaged)
    {
        SetSkip("not managed; needs Windowed mode (-windowed launch flag)");
        return false;
    }

    HWND hwnd = GetGw2Window(swapChain, aPid);
    if (!hwnd) { SetSkip("no HWND"); return false; }

    RECT mr{};
    if (!MonitorRectFor(hwnd, mr)) { SetSkip("MonitorFromWindow failed"); return false; }

    const LONG monW = mr.right  - mr.left;
    const LONG monH = mr.bottom - mr.top;

    LONG h = monH;
    LONG w = (h * 16) / 9;
    if (w > monW) { w = monW; h = (w * 9) / 16; }
    const LONG x = mr.left + (monW - w) / 2;
    const LONG y = mr.top  + (monH - h) / 2;

    SetLastError(0);
    Log("ApplyPillarboxFix: SetWindowPos x=%ld y=%ld w=%ld h=%ld", x, y, w, h);
    sLastTargetRect = RECT{ x, y, x + w, y + h };
    sLastTargetSet  = true;
    // Drop out of always-on-top during 16:9 -- the desktop strips on the
    // sides will eventually be covered by Phase 6 black overlays, so no
    // need to keep our window topmost over them.
    Resize(hwnd, x, y, w, h, HWND_NOTOPMOST);
    sLastSetWindowPosOk  = TRUE;
    sLastSetWindowPosErr = GetLastError();
    {
        RECT after{};
        GetWindowRect(hwnd, &after);
        Log("ApplyPillarboxFix: post-resize GetWindowRect = %ld,%ld,%ld,%ld (%ldx%ld)",
            after.left, after.top, after.right, after.bottom,
            after.right - after.left, after.bottom - after.top);
    }

    sFixActive = true;
    return true;
}

void RestoreWindow()
{
    if (!sFixActive) return;
    ScopedDpi dpi;

    HWND hwnd = sGw2Hwnd;
    if (!hwnd || !IsWindow(hwnd)) { sFixActive = false; return; }

    // While managed, "restore" means back to monitor-fill (still borderless).
    // Set HWND_TOPMOST so the window sits above any windows below it.
    RECT mr{};
    if (MonitorRectFor(hwnd, mr))
    {
        Log("RestoreWindow: SetWindowPos monitor-fill x=%ld y=%ld w=%ld h=%ld",
            mr.left, mr.top, mr.right - mr.left, mr.bottom - mr.top);
        sLastTargetRect = mr;
        sLastTargetSet  = true;
        Resize(hwnd, mr.left, mr.top,
               mr.right - mr.left, mr.bottom - mr.top,
               HWND_TOPMOST);
        RECT after{};
        GetWindowRect(hwnd, &after);
        Log("RestoreWindow: post-resize GetWindowRect = %ld,%ld,%ld,%ld (%ldx%ld)",
            after.left, after.top, after.right, after.bottom,
            after.right - after.left, after.bottom - after.top);
    }

    sFixActive = false;
}

void FillDiagnostics(void* swapChain, DWORD aPid, WindowDiagnostics& out)
{
    out = WindowDiagnostics{};
    ScopedDpi dpi;

    HWND hwnd = GetGw2Window(swapChain, aPid);
    out.hwnd = hwnd;
    CopyZ(out.hwndSource, sizeof(out.hwndSource), sHwndSource);
    if (!hwnd) return;

    GetClassNameA(hwnd, out.classNameA, sizeof(out.classNameA));
    GetWindowThreadProcessId(hwnd, &out.pid);
    GetWindowRect(hwnd, &out.windowRect);
    out.style   = GetWindowLongPtrW(hwnd, GWL_STYLE);
    out.exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);

    if (swapChain)
    {
        auto* sc = static_cast<IDXGISwapChain*>(swapChain);
        out.fullscreenHr = sc->GetFullscreenState(&out.fullscreen, nullptr);
    }

    out.mode = DetectWindowMode(hwnd, swapChain);

    out.monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (out.monitor && GetMonitorInfoW(out.monitor, &mi))
    {
        out.monitorRect = mi.rcMonitor;
        const LONG monW = mi.rcMonitor.right  - mi.rcMonitor.left;
        const LONG monH = mi.rcMonitor.bottom - mi.rcMonitor.top;
        LONG h = monH;
        LONG w = (h * 16) / 9;
        if (w > monW) { w = monW; h = (w * 9) / 16; }
        out.targetX = mi.rcMonitor.left + (monW - w) / 2;
        out.targetY = mi.rcMonitor.top  + (monH - h) / 2;
        out.targetW = w;
        out.targetH = h;
    }

    out.lastSetWindowPosOk  = sLastSetWindowPosOk;
    out.lastSetWindowPosErr = sLastSetWindowPosErr;
    CopyZ(out.lastSkipReason, sizeof(out.lastSkipReason), sLastSkipReason);

    out.sysMetricsCxScreen = GetSystemMetrics(SM_CXSCREEN);
    out.sysMetricsCyScreen = GetSystemMetrics(SM_CYSCREEN);

    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm))
    {
        out.devModeWidth  = dm.dmPelsWidth;
        out.devModeHeight = dm.dmPelsHeight;
    }

    out.dwmExtendedFrameHr = DwmGetWindowAttribute(
        hwnd, DWMWA_EXTENDED_FRAME_BOUNDS,
        &out.dwmExtendedFrame, sizeof(out.dwmExtendedFrame));

    if (out.monitor)
    {
        GetDpiForMonitor(out.monitor, MDT_EFFECTIVE_DPI, &out.dpiX, &out.dpiY);
    }

    out.subclassInstalled       = sSubclassInstalled ? TRUE : FALSE;
    out.subclassPatchCount      = sSubclassPatchCount;
    out.subclassSuppressedCount = sSubclassSuppressedCount;
    out.subclassLastPreCy       = sSubclassLastPreCy;
    out.subclassLastPostCy      = sSubclassLastPostCy;
    out.subclassLastPatchAgeMs  = sSubclassLastPatchTick
        ? (GetTickCount() - sSubclassLastPatchTick) : 0;
}

void QueryMonitorSizes(void* swapChain, DWORD aPid, MonitorSizes& out)
{
    out = MonitorSizes{};
    ScopedDpi dpi;

    HWND hwnd = GetGw2Window(swapChain, aPid);
    if (!hwnd) return;

    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    if (mon)
    {
        MONITORINFOEXW miex{};
        miex.cbSize = sizeof(MONITORINFOEXW);
        if (GetMonitorInfoW(mon, reinterpret_cast<MONITORINFO*>(&miex)))
        {
            out.rcMonitorW = miex.rcMonitor.right  - miex.rcMonitor.left;
            out.rcMonitorH = miex.rcMonitor.bottom - miex.rcMonitor.top;
            out.rcWorkW    = miex.rcWork.right     - miex.rcWork.left;
            out.rcWorkH    = miex.rcWork.bottom    - miex.rcWork.top;

            DEVMODEW dm{};
            dm.dmSize = sizeof(dm);
            if (EnumDisplaySettingsW(miex.szDevice, ENUM_CURRENT_SETTINGS, &dm))
            {
                out.devmodeW = static_cast<LONG>(dm.dmPelsWidth);
                out.devmodeH = static_cast<LONG>(dm.dmPelsHeight);
            }
        }
    }

    HDC dc = GetDC(nullptr);
    if (dc)
    {
        out.gdiHorzRes = GetDeviceCaps(dc, HORZRES);
        out.gdiVertRes = GetDeviceCaps(dc, VERTRES);
        out.gdiDeskHR  = GetDeviceCaps(dc, DESKTOPHORZRES);
        out.gdiDeskVR  = GetDeviceCaps(dc, DESKTOPVERTRES);
        ReleaseDC(nullptr, dc);
    }

    if (swapChain)
    {
        auto* sc = static_cast<IDXGISwapChain*>(swapChain);
        IDXGIOutput* output = nullptr;
        out.dxgiHr = sc->GetContainingOutput(&output);
        if (output)
        {
            DXGI_OUTPUT_DESC desc{};
            if (SUCCEEDED(output->GetDesc(&desc)))
            {
                out.dxgiW = desc.DesktopCoordinates.right  - desc.DesktopCoordinates.left;
                out.dxgiH = desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top;
            }
            output->Release();
        }
    }
}

bool TryResizeManagedWindow(void* swapChain, DWORD aPid,
                            LONG x, LONG y, LONG w, LONG h)
{
    if (!sManaged) return false;
    ScopedDpi dpi;

    HWND hwnd = GetGw2Window(swapChain, aPid);
    if (!hwnd) return false;

    // Safe-ish flags: no SWP_FRAMECHANGED, no z-order change, async-posted.
    // Avoids the swap-chain-rebuild path that crashed v0.7.12.
    SetLastError(0);
    sLastSetWindowPosOk = SetWindowPos(hwnd, nullptr, x, y, w, h,
                                       SWP_NOZORDER | SWP_NOACTIVATE |
                                       SWP_ASYNCWINDOWPOS);
    sLastSetWindowPosErr = GetLastError();
    return sLastSetWindowPosOk == TRUE;
}

void SetSuppressWmSize(bool v)
{
    sSuppressWmSize = v;
    Log("SetSuppressWmSize: %s", v ? "ON" : "off");
}

bool GetSuppressWmSize() { return sSuppressWmSize; }

bool IsShuttingDown() { return sShuttingDown; }

} // namespace ultrawide_fix
