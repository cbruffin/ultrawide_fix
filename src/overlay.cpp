#include "overlay.h"
#include "log.h"

namespace ultrawide_fix {
namespace {

constexpr const wchar_t kOverlayClass[] = L"ultrawide_fix_overlay";

HMODULE   sSelfModule       = nullptr;
ATOM      sClassAtom        = 0;
HWND      sOverlayLeft      = nullptr;
HWND      sOverlayRight     = nullptr;

LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_NCHITTEST:
        // Make the window 100% click-through. Belt-and-braces with the
        // WS_EX_TRANSPARENT extended style.
        return HTTRANSPARENT;
    case WM_ERASEBKGND:
    {
        // Paint solid black over the entire client area on every erase.
        // hbrBackground in WNDCLASS would also do this, but doing it
        // explicitly avoids any race with layered-window composition.
        HDC dc = reinterpret_cast<HDC>(wp);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        FillRect(dc, &rc, reinterpret_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        return 1;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

bool EnsureClassRegistered()
{
    if (sClassAtom != 0) return true;
    if (!sSelfModule) return false;

    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.style         = 0;
    wc.lpfnWndProc   = OverlayWndProc;
    wc.hInstance     = sSelfModule;
    wc.lpszClassName = kOverlayClass;
    wc.hbrBackground = reinterpret_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    wc.hCursor       = LoadCursor(nullptr, IDC_ARROW);

    sClassAtom = RegisterClassExW(&wc);
    if (sClassAtom == 0)
    {
        Log("Overlay: RegisterClassExW failed err=%lu", GetLastError());
        return false;
    }
    Log("Overlay: class registered atom=%u", sClassAtom);
    return true;
}

HWND CreateStrip(int x, int y, int w, int h, const char* label)
{
    if (!EnsureClassRegistered()) return nullptr;

    const DWORD exStyle =
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST |
        WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
    const DWORD style = WS_POPUP;

    HWND hwnd = CreateWindowExW(
        exStyle,
        kOverlayClass, L"",
        style,
        x, y, w, h,
        nullptr, nullptr, sSelfModule, nullptr);
    DWORD err = GetLastError();

    if (!hwnd)
    {
        Log("Overlay (%s): CreateWindowExW failed err=%lu", label, err);
        return nullptr;
    }

    // Layered-window opacity: fully opaque (alpha=255). Without this,
    // a layered window is invisible.
    SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);

    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    Log("Overlay (%s): created hwnd=%p at (%d,%d %dx%d)",
        label, hwnd, x, y, w, h);
    return hwnd;
}

void PlaceStrip(HWND& hwnd, int x, int y, int w, int h, const char* label)
{
    if (w <= 0 || h <= 0)
    {
        Log("Overlay (%s): zero-width strip (%dx%d) -- hiding/skipping",
            label, w, h);
        if (hwnd && IsWindow(hwnd))
        {
            ShowWindow(hwnd, SW_HIDE);
        }
        return;
    }

    if (!hwnd || !IsWindow(hwnd))
    {
        hwnd = CreateStrip(x, y, w, h, label);
        return;
    }

    // Already exists. Move/resize and ensure visible.
    Log("Overlay (%s): reposition to (%d,%d %dx%d)", label, x, y, w, h);
    SetWindowPos(hwnd, HWND_TOPMOST, x, y, w, h,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_ASYNCWINDOWPOS);
}

} // namespace

void OverlayInit(HMODULE selfModule)
{
    if (sSelfModule) return;
    sSelfModule = selfModule;
    Log("Overlay: init module=%p", static_cast<void*>(selfModule));
}

void OverlayShowFor(HWND gw2hwnd, const RECT& wnd)
{
    if (!sSelfModule) return;
    if (!gw2hwnd || !IsWindow(gw2hwnd)) { OverlayHide(); return; }

    HMONITOR mon = MonitorFromWindow(gw2hwnd, MONITOR_DEFAULTTONEAREST);
    if (!mon) return;

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) return;

    const RECT& m = mi.rcMonitor;
    Log("Overlay: ShowFor wnd=%ld,%ld,%ld,%ld mon=%ld,%ld,%ld,%ld",
        wnd.left, wnd.top, wnd.right, wnd.bottom,
        m.left, m.top, m.right, m.bottom);

    // Left strip: from monitor.left to window.left
    const int leftW = wnd.left - m.left;
    PlaceStrip(sOverlayLeft,
               m.left, m.top, leftW, m.bottom - m.top,
               "left");

    // Right strip: from window.right to monitor.right
    const int rightW = m.right - wnd.right;
    PlaceStrip(sOverlayRight,
               wnd.right, m.top, rightW, m.bottom - m.top,
               "right");
}

void OverlayHide()
{
    if (sOverlayLeft  && IsWindow(sOverlayLeft))  ShowWindow(sOverlayLeft,  SW_HIDE);
    if (sOverlayRight && IsWindow(sOverlayRight)) ShowWindow(sOverlayRight, SW_HIDE);
}

void OverlayShutdown()
{
    if (sOverlayLeft  && IsWindow(sOverlayLeft))  DestroyWindow(sOverlayLeft);
    if (sOverlayRight && IsWindow(sOverlayRight)) DestroyWindow(sOverlayRight);
    sOverlayLeft  = nullptr;
    sOverlayRight = nullptr;

    if (sClassAtom != 0 && sSelfModule)
    {
        UnregisterClassW(kOverlayClass, sSelfModule);
        sClassAtom = 0;
    }
    sSelfModule = nullptr;
    Log("Overlay: shutdown complete");
}

} // namespace ultrawide_fix
