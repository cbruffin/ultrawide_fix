// gap_test.cpp -- standalone diagnostic for the 48px-bottom-gap issue
//
// Pins blame: when we ask Windows for a 5120x1440 WS_POPUP window on a
// 5120x1440 monitor whose taskbar reserves 48px, do we GET 5120x1440,
// or does Windows clamp us to 5120x1392?
//
// If the test window comes back 5120x1440 -> Windows is fine; the 48px
// gap in the addon is GW2's WndProc clamping its own window to the work
// area. WndProc subclass would defeat that.
//
// If the test window comes back 5120x1392 -> Windows itself is clamping
// WS_POPUP windows to the work area on this user's setup. Subclassing
// GW2 wouldn't help -- system-level clamp. Overlay popup is the only
// reasonable path.

#include <windows.h>
#include <stdio.h>
#include <string.h>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")

#ifndef DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
#define DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 ((DPI_AWARENESS_CONTEXT)-4)
#endif

// Drain any pending messages for a moment so SetWindowPos / CreateWindow
// have time to settle (some flag combos post async).
static void Pump(DWORD ms)
{
    DWORD start = GetTickCount();
    MSG msg;
    while (GetTickCount() - start < ms)
    {
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE))
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        Sleep(8);
    }
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int)
{
    // Per-monitor V2 -- otherwise on >100% DPI Windows hands us logical px.
    typedef BOOL (WINAPI *PFN_SPDAC)(DPI_AWARENESS_CONTEXT);
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (auto p = (PFN_SPDAC)GetProcAddress(user32, "SetProcessDpiAwarenessContext"))
    {
        p(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    }

    // Locate primary monitor.
    POINT origin = {0, 0};
    HMONITOR mon = MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW mi = {};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, (MONITORINFO*)&mi);

    int monW  = mi.rcMonitor.right  - mi.rcMonitor.left;
    int monH  = mi.rcMonitor.bottom - mi.rcMonitor.top;
    int workW = mi.rcWork.right     - mi.rcWork.left;
    int workH = mi.rcWork.bottom    - mi.rcWork.top;

    DEVMODEW dm = {};
    dm.dmSize = sizeof(dm);
    EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm);

    int sysCx = GetSystemMetrics(SM_CXSCREEN);
    int sysCy = GetSystemMetrics(SM_CYSCREEN);

    // Test target: full physical monitor (1440 high, not 1392).
    const int targetX = mi.rcMonitor.left;
    const int targetY = mi.rcMonitor.top;
    const int targetW = 5120;
    const int targetH = 1440;

    // Register a window class that paints solid magenta so we can spot it
    // visually too (in case the bottom 48px is desktop, magenta-vs-desktop
    // is unmistakable).
    WNDCLASSEXW wc = {};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = DefWindowProcW;
    wc.hInstance     = hInst;
    wc.lpszClassName = L"GapDiag";
    wc.hbrBackground = CreateSolidBrush(RGB(255, 0, 255));
    wc.hCursor       = LoadCursor(NULL, IDC_ARROW);
    RegisterClassExW(&wc);

    // === Test 1: CreateWindow at the target size directly. ===
    HWND hwnd = CreateWindowExW(
        0, L"GapDiag", L"GapDiag",
        WS_POPUP | WS_VISIBLE,
        targetX, targetY, targetW, targetH,
        NULL, NULL, hInst, NULL);

    Pump(500);

    RECT r1 = {};
    GetWindowRect(hwnd, &r1);
    int w1 = r1.right - r1.left;
    int h1 = r1.bottom - r1.top;

    // === Test 2: explicit SetWindowPos at the target size. ===
    SetWindowPos(hwnd, NULL,
                 targetX, targetY, targetW, targetH,
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    Pump(500);

    RECT r2 = {};
    GetWindowRect(hwnd, &r2);
    int w2 = r2.right - r2.left;
    int h2 = r2.bottom - r2.top;

    // === Test 3: explicit SetWindowPos with HWND_TOPMOST (matches addon path). ===
    SetWindowPos(hwnd, HWND_TOPMOST,
                 targetX, targetY, targetW, targetH,
                 SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_ASYNCWINDOWPOS);
    Pump(500);

    RECT r3 = {};
    GetWindowRect(hwnd, &r3);
    int w3 = r3.right - r3.left;
    int h3 = r3.bottom - r3.top;

    // === Verdict logic. ===
    auto sizeWord = [&](int w, int h) -> const char* {
        if (w == targetW && h == targetH)            return "FULL 5120x1440";
        if (w == targetW && h == workH)              return "CLAMPED to work area";
        if (w == targetW && h == monH)               return "monitor-rect (rcMonitor)";
        return "OTHER";
    };

    char verdict[512];
    if (h1 == targetH && h2 == targetH && h3 == targetH)
    {
        snprintf(verdict, sizeof(verdict),
            "VERDICT: Windows ACCEPTS 5120x1440. The clamp in the addon\n"
            "is GW2's WndProc -- subclass would fix it.\n");
    }
    else if (h1 < targetH && h2 < targetH && h3 < targetH)
    {
        snprintf(verdict, sizeof(verdict),
            "VERDICT: Windows ITSELF clamps WS_POPUP to %dpx tall on this\n"
            "system. Subclassing GW2's WndProc would NOT help -- the clamp\n"
            "is system-level. Overlay popup is the only realistic fix.\n",
            h1);
    }
    else
    {
        snprintf(verdict, sizeof(verdict),
            "VERDICT: Mixed results across the three tests. Report all three\n"
            "size lines to Claude verbatim -- they imply something subtle.\n");
    }

    char buf[4096];
    int n = snprintf(buf, sizeof(buf),
        "=== GAP DIAGNOSTIC ===\n\n"
        "Test 1: CreateWindow(WS_POPUP, %dx%d, no z-order, no flags)\n"
        "  -> %dx%d at (%ld,%ld)  [%s]\n\n"
        "Test 2: SetWindowPos(NULL z-order, FRAMECHANGED)\n"
        "  -> %dx%d at (%ld,%ld)  [%s]\n\n"
        "Test 3: SetWindowPos(HWND_TOPMOST, FRAMECHANGED|ASYNC) -- addon path\n"
        "  -> %dx%d at (%ld,%ld)  [%s]\n\n"
        "Monitor metrics:\n"
        "  device:                %ls\n"
        "  MONITORINFO.rcMonitor: %dx%d  (%ld,%ld -> %ld,%ld)\n"
        "  MONITORINFO.rcWork:    %dx%d  (%ld,%ld -> %ld,%ld)\n"
        "  DEVMODE.dmPels:        %ux%u\n"
        "  SM_CXSCREEN/CYSCREEN:  %dx%d\n\n"
        "%s",
        targetW, targetH,
        w1, h1, r1.left, r1.top, sizeWord(w1, h1),
        w2, h2, r2.left, r2.top, sizeWord(w2, h2),
        w3, h3, r3.left, r3.top, sizeWord(w3, h3),
        mi.szDevice,
        monW, monH, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right, mi.rcMonitor.bottom,
        workW, workH, mi.rcWork.left, mi.rcWork.top, mi.rcWork.right, mi.rcWork.bottom,
        dm.dmPelsWidth, dm.dmPelsHeight,
        sysCx, sysCy,
        verdict);

    // Write results next to the exe so the user can copy/paste.
    wchar_t exePath[MAX_PATH];
    GetModuleFileNameW(NULL, exePath, MAX_PATH);
    wchar_t* lastSlash = wcsrchr(exePath, L'\\');
    if (lastSlash)
    {
        size_t avail = MAX_PATH - (lastSlash + 1 - exePath);
        wcscpy_s(lastSlash + 1, avail, L"gap_test_results.txt");
        HANDLE f = CreateFileW(exePath, GENERIC_WRITE, 0, NULL,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (f != INVALID_HANDLE_VALUE)
        {
            DWORD written = 0;
            WriteFile(f, buf, (DWORD)n, &written, NULL);
            CloseHandle(f);
        }
    }

    MessageBoxA(hwnd, buf, "Gap Diagnostic", MB_OK | MB_ICONINFORMATION);
    DestroyWindow(hwnd);
    return 0;
}
