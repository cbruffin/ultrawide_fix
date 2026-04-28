#include <windows.h>

#include <array>
#include <cstdio>

#include "imgui/imgui.h"
#include "nexus/Nexus.h"
#include "mumble/Mumble.h"

#include "state.h"
#include "window.h"
#include "log.h"
#include "overlay.h"

namespace {

using ultrawide_fix::ClassifyState;
using ultrawide_fix::GameState;
using ultrawide_fix::MapTypeName;
using ultrawide_fix::StateName;

HMODULE              gSelfModule = nullptr;
AddonAPI*            gApi        = nullptr;
AddonDefinition      gAddonDef{};
const Mumble::Data*  gMumble     = nullptr;
unsigned long long   gMumbleFetchAttempts = 0;
unsigned long long   gFrameCount          = 0;

// Tick-rate sampling so we can tell whether MumbleLink is live or frozen.
unsigned             gPrevUITick    = 0;
ULONGLONG            gSampleStartMs = 0;
unsigned             gSampleStartUITick = 0;
double               gTicksPerSecond = 0.0;
ULONGLONG            gLastTickChangeMs = 0;

constexpr signed int  kAddonSignature = -2025041901;
constexpr const char* kLogChannel     = "UltrawideFix";
constexpr const char* kMumbleLinkId   = "DL_MUMBLE_LINK";

struct Transition
{
    GameState from;
    GameState to;
    unsigned  mapId;
    ULONGLONG tickMs;
};

constexpr size_t kTransitionRingSize = 16;
std::array<Transition, kTransitionRingSize> gTransitions{};
size_t      gTransitionCount = 0;       // total recorded
size_t      gTransitionHead  = 0;       // next slot to write
GameState   gLastState       = GameState::Unknown;
bool        gShowDebugWindow = false;
bool        gFixEnabled      = true;  // master toggle for the window-resize fix
bool        gHasSeenLiveTick = false; // gate: only auto-apply once MumbleLink has actually been live
bool        gReinforcePending = false; // deferred ReinforceManagedStyle -- runs next frame
unsigned long long gManagedAtFrame = 0; // frame# when EnsureManaged last succeeded (0 = never)

void PushTransition(GameState from, GameState to, unsigned mapId)
{
    gTransitions[gTransitionHead] = Transition{ from, to, mapId, GetTickCount64() };
    gTransitionHead = (gTransitionHead + 1) % kTransitionRingSize;
    ++gTransitionCount;

    if (gApi)
    {
        char buf[160];
        std::snprintf(buf, sizeof(buf),
                      "State transition: %s -> %s (mapId=%u)",
                      StateName(from), StateName(to), mapId);
        gApi->Log(ELogLevel_INFO, kLogChannel, buf);
    }
}

void EnsureMumblePtr()
{
    if (gMumble || !gApi) return;
    ++gMumbleFetchAttempts;
    gMumble = static_cast<const Mumble::Data*>(gApi->GetResource(kMumbleLinkId));
    if (gMumble)
    {
        char buf[80];
        std::snprintf(buf, sizeof(buf),
                      "MumbleLink resolved at %p (after %llu attempts).",
                      static_cast<const void*>(gMumble),
                      gMumbleFetchAttempts);
        gApi->Log(ELogLevel_INFO, kLogChannel, buf);
    }
}

void DrawDebugWindow()
{
    if (!gShowDebugWindow) return;

    if (ImGui::Begin("Ultrawide Fix [Debug]", &gShowDebugWindow))
    {
        ImGui::Text("Frames rendered: %llu", gFrameCount);
        ImGui::Text("Mumble ptr:      %p   (fetch attempts: %llu)",
                    static_cast<const void*>(gMumble), gMumbleFetchAttempts);
        if (ImGui::Button("Force re-fetch"))
        {
            gMumble = nullptr;
        }
        ImGui::Separator();

        if (!gMumble)
        {
            ImGui::TextUnformatted("MumbleLink not yet resolved by Nexus.");
            ImGui::TextUnformatted("Will retry every frame.");
            ImGui::End();
            return;
        }

        const Mumble::Context& ctx = gMumble->Context;

        const ULONGLONG nowMs = GetTickCount64();
        const ULONGLONG msSinceTickChange =
            (gLastTickChangeMs > 0) ? (nowMs - gLastTickChangeMs) : 0ULL;

        ImGui::Text("UIVersion:     %u", gMumble->UIVersion);
        ImGui::Text("UITick:        %u  (%.1f/s, last change %llums ago)",
                    gMumble->UITick, gTicksPerSecond, msSinceTickChange);

        // First few wide chars of Identity (JSON blob from GW2). Empty at char select?
        char identityPreview[80] = {0};
        for (size_t i = 0; i < 64 && gMumble->Identity[i]; ++i)
        {
            wchar_t wc = gMumble->Identity[i];
            identityPreview[i] = (wc < 0x80) ? static_cast<char>(wc) : '?';
        }
        ImGui::Text("Identity[64]:  %s", identityPreview);

        ImGui::Text("AvatarPos:     (%.2f, %.2f, %.2f)",
                    gMumble->AvatarPosition.X,
                    gMumble->AvatarPosition.Y,
                    gMumble->AvatarPosition.Z);
        ImGui::Text("CameraPos:     (%.2f, %.2f, %.2f)",
                    gMumble->CameraPosition.X,
                    gMumble->CameraPosition.Y,
                    gMumble->CameraPosition.Z);

        ImGui::Text("MapID:         %u", ctx.MapID);
        ImGui::Text("MapType:       %s (%u)",
                    MapTypeName(ctx.MapType),
                    static_cast<unsigned>(ctx.MapType));
        ImGui::Text("ShardID:       %u", ctx.ShardID);
        ImGui::Text("InstanceID:    %u", ctx.InstanceID);
        ImGui::Text("BuildID:       %u", ctx.BuildID);
        ImGui::Text("ProcessID:     %u", ctx.ProcessID);
        ImGui::Separator();

        ImGui::Text("State:         %s", StateName(gLastState));
        ImGui::Text("GameFocused:   %s", ctx.IsGameFocused ? "yes" : "no");
        ImGui::Text("InCombat:      %s", ctx.IsInCombat    ? "yes" : "no");
        ImGui::Text("TextboxFocus:  %s", ctx.IsTextboxFocused ? "yes" : "no");
        ImGui::Text("MapOpen:       %s", ctx.IsMapOpen ? "yes" : "no");
        ImGui::Separator();

        ImGui::Text("Managed:       %s",
                    ultrawide_fix::IsManaged() ? "YES (border stripped)" : "no");
        ImGui::Text("Fix active:    %s",
                    ultrawide_fix::IsFixActive() ? "YES (16:9 centered)" : "no");
        ImGui::Checkbox("Auto fix enabled", &gFixEnabled);
        ImGui::Spacing();

        const ImVec2 btnSize(220, 0);
        if (ImGui::Button("Manage now", btnSize))
        {
            ultrawide_fix::EnsureManaged(gApi ? gApi->SwapChain : nullptr,
                                         gMumble ? gMumble->Context.ProcessID : 0);
        }
        if (ImGui::Button("Re-strip border", btnSize))
        {
            ultrawide_fix::ReinforceManagedStyle();
        }
        if (ImGui::Button("Apply 16:9 now", btnSize))
        {
            ultrawide_fix::ApplyPillarboxFix(gApi ? gApi->SwapChain : nullptr,
                                                 gMumble ? gMumble->Context.ProcessID : 0);
        }
        if (ImGui::Button("Restore to monitor-fill", btnSize))
        {
            ultrawide_fix::RestoreWindow();
        }
        if (ImGui::Button("Exit managed (original)", btnSize))
        {
            ultrawide_fix::OverlayHide();
            ultrawide_fix::ExitManaged();
        }
        ImGui::Spacing();

        ImGui::TextUnformatted("--- Monitor size sources (compare to find true display height) ---");
        ultrawide_fix::MonitorSizes sizes{};
        ultrawide_fix::QueryMonitorSizes(gApi ? gApi->SwapChain : nullptr,
                                         gMumble ? gMumble->Context.ProcessID : 0,
                                         sizes);
        ImGui::Text("rcMonitor:    %ld x %ld   (Win32 MONITORINFO -- what we currently use)",
                    sizes.rcMonitorW, sizes.rcMonitorH);
        ImGui::Text("rcWork:       %ld x %ld   (work area, taskbar excluded)",
                    sizes.rcWorkW, sizes.rcWorkH);
        ImGui::Text("DEVMODE:      %ld x %ld   (raw display mode)",
                    sizes.devmodeW, sizes.devmodeH);
        ImGui::Text("GDI VertRes:  %ld x %ld   (GetDeviceCaps HORZ/VERT)",
                    sizes.gdiHorzRes, sizes.gdiVertRes);
        ImGui::Text("GDI Desktop:  %ld x %ld   (DESKTOPHORZ/VERT, unscaled)",
                    sizes.gdiDeskHR, sizes.gdiDeskVR);
        ImGui::Text("DXGI output:  %ld x %ld   (HRESULT 0x%08lX)",
                    sizes.dxgiW, sizes.dxgiH,
                    static_cast<unsigned long>(sizes.dxgiHr));

        ImGui::Spacing();
        ImGui::TextUnformatted("Click to test sizing the window to each source. NO frame-recompute, NO style change -- safe to try.");

        // Anchor at (0, 0) on the GW2 monitor for now; we just want to know
        // which size dimensions Windows actually accepts cleanly.
        const LONG monX = 0, monY = 0;

        if (sizes.rcMonitorH > 0 && ImGui::Button("Try rcMonitor size", btnSize))
        {
            ultrawide_fix::TryResizeManagedWindow(
                gApi ? gApi->SwapChain : nullptr,
                gMumble ? gMumble->Context.ProcessID : 0,
                monX, monY, sizes.rcMonitorW, sizes.rcMonitorH);
            gReinforcePending = true;
        }
        if (sizes.devmodeH > 0 && ImGui::Button("Try DEVMODE size", btnSize))
        {
            ultrawide_fix::TryResizeManagedWindow(
                gApi ? gApi->SwapChain : nullptr,
                gMumble ? gMumble->Context.ProcessID : 0,
                monX, monY, sizes.devmodeW, sizes.devmodeH);
            gReinforcePending = true;
        }
        if (sizes.gdiDeskVR > 0 && ImGui::Button("Try GDI desktop size", btnSize))
        {
            ultrawide_fix::TryResizeManagedWindow(
                gApi ? gApi->SwapChain : nullptr,
                gMumble ? gMumble->Context.ProcessID : 0,
                monX, monY, sizes.gdiDeskHR, sizes.gdiDeskVR);
            gReinforcePending = true;
        }
        if (sizes.dxgiH > 0 && ImGui::Button("Try DXGI output size", btnSize))
        {
            ultrawide_fix::TryResizeManagedWindow(
                gApi ? gApi->SwapChain : nullptr,
                gMumble ? gMumble->Context.ProcessID : 0,
                monX, monY, sizes.dxgiW, sizes.dxgiH);
            gReinforcePending = true;
        }
        if (sizes.rcMonitorH > 0 && ImGui::Button("Try rcMonitor + 48px", btnSize))
        {
            ultrawide_fix::TryResizeManagedWindow(
                gApi ? gApi->SwapChain : nullptr,
                gMumble ? gMumble->Context.ProcessID : 0,
                monX, monY, sizes.rcMonitorW, sizes.rcMonitorH + 48);
            gReinforcePending = true;
        }
        ImGui::Spacing();

        // Input sanity check -- if buttons aren't reacting, we want to see
        // whether ImGui is even getting mouse events.
        const ImGuiIO& io = ImGui::GetIO();
        ImGui::Text("Mouse:         (%.0f, %.0f)  down=%d  hover=%d",
                    io.MousePos.x, io.MousePos.y,
                    ImGui::IsMouseDown(0) ? 1 : 0,
                    ImGui::IsItemHovered() ? 1 : 0);
        ImGui::Text("WantCaptureMouse: %d  WantCaptureKeyboard: %d",
                    io.WantCaptureMouse, io.WantCaptureKeyboard);
        ImGui::Separator();

        ultrawide_fix::WindowDiagnostics diag{};
        ultrawide_fix::FillDiagnostics(gApi ? gApi->SwapChain : nullptr,
                                       gMumble ? gMumble->Context.ProcessID : 0,
                                       diag);
        ImGui::TextUnformatted("--- Window diagnostics ---");
        ImGui::Text("HWND:          %p   (via %s)",
                    static_cast<void*>(diag.hwnd),
                    diag.hwndSource[0] ? diag.hwndSource : "(none)");
        ImGui::Text("ClassName:     %s", diag.classNameA[0] ? diag.classNameA : "(none)");
        ImGui::Text("PID owning:    %lu  (mumble pid: %u)",
                    diag.pid,
                    gMumble ? gMumble->Context.ProcessID : 0u);
        ImGui::Text("Window rect:   L=%ld T=%ld R=%ld B=%ld  (%ldx%ld)",
                    diag.windowRect.left, diag.windowRect.top,
                    diag.windowRect.right, diag.windowRect.bottom,
                    diag.windowRect.right - diag.windowRect.left,
                    diag.windowRect.bottom - diag.windowRect.top);
        ImGui::Text("Style:         0x%08llX   ExStyle: 0x%08llX",
                    static_cast<unsigned long long>(diag.style),
                    static_cast<unsigned long long>(diag.exStyle));
        ImGui::Text("Fullscreen:    %s  (HRESULT 0x%08lX)",
                    diag.fullscreen ? "TRUE" : "false",
                    static_cast<unsigned long>(diag.fullscreenHr));
        ImGui::Text("Window mode:   %s", ultrawide_fix::WindowModeName(diag.mode));
        ImGui::Text("Monitor rect:  L=%ld T=%ld R=%ld B=%ld",
                    diag.monitorRect.left, diag.monitorRect.top,
                    diag.monitorRect.right, diag.monitorRect.bottom);
        ImGui::Text("Target rect:   x=%ld y=%ld  w=%ld h=%ld",
                    diag.targetX, diag.targetY, diag.targetW, diag.targetH);
        ImGui::Text("Last SetWindowPos: ok=%s  err=%lu",
                    diag.lastSetWindowPosOk ? "TRUE" : "false",
                    diag.lastSetWindowPosErr);
        if (diag.lastSkipReason[0])
            ImGui::Text("Last skip:     %s", diag.lastSkipReason);
        ImGui::Text("SM_C*SCREEN:   %dx%d   (primary monitor, sys metrics)",
                    diag.sysMetricsCxScreen, diag.sysMetricsCyScreen);
        ImGui::Text("DEVMODE Pels:  %lux%lu   (raw display mode)",
                    diag.devModeWidth, diag.devModeHeight);
        ImGui::Text("Monitor DPI:   %ux%u   (100%% = 96)", diag.dpiX, diag.dpiY);
        ImGui::Text("DWM frame:     L=%ld T=%ld R=%ld B=%ld   (HRESULT 0x%08lX)",
                    diag.dwmExtendedFrame.left, diag.dwmExtendedFrame.top,
                    diag.dwmExtendedFrame.right, diag.dwmExtendedFrame.bottom,
                    static_cast<unsigned long>(diag.dwmExtendedFrameHr));

        ImGui::TextUnformatted("--- Height-clamp subclass (Try #2) ---");
        ImGui::Text("Subclass:      %s",
                    diag.subclassInstalled ? "INSTALLED" : "off");
        ImGui::Text("Patches:       %d   (suppressed by debounce: %d)",
                    diag.subclassPatchCount, diag.subclassSuppressedCount);
        ImGui::Text("Last patch:    %ld -> %ld   (%lu ms ago)",
                    diag.subclassLastPreCy, diag.subclassLastPostCy,
                    diag.subclassLastPatchAgeMs);
        ImGui::Separator();

        ImGui::Text("Transitions (last %zu of %zu total):",
                    (gTransitionCount < kTransitionRingSize ? gTransitionCount
                                                            : kTransitionRingSize),
                    gTransitionCount);

        if (gTransitionCount == 0)
        {
            ImGui::TextDisabled("  (none yet)");
        }
        else
        {
            const ULONGLONG now = GetTickCount64();
            const size_t shown = (gTransitionCount < kTransitionRingSize)
                                     ? gTransitionCount
                                     : kTransitionRingSize;

            // Walk newest-first.
            for (size_t i = 0; i < shown; ++i)
            {
                size_t idx = (gTransitionHead + kTransitionRingSize - 1 - i)
                             % kTransitionRingSize;
                const Transition& t = gTransitions[idx];
                const double secsAgo = (now - t.tickMs) / 1000.0;
                ImGui::Text("  -%6.1fs  %s -> %s  (mapId=%u)",
                            secsAgo,
                            StateName(t.from),
                            StateName(t.to),
                            t.mapId);
            }
        }
    }
    ImGui::End();
}

void SampleTickRate()
{
    if (!gMumble) return;
    const ULONGLONG nowMs = GetTickCount64();
    const unsigned  tick  = gMumble->UITick;

    if (gSampleStartMs == 0)
    {
        gSampleStartMs     = nowMs;
        gSampleStartUITick = tick;
        gPrevUITick        = tick;
        gLastTickChangeMs  = nowMs;
        return;
    }

    if (tick != gPrevUITick)
    {
        gLastTickChangeMs = nowMs;
        gPrevUITick       = tick;
        if (tick > 0) gHasSeenLiveTick = true;
    }

    const ULONGLONG elapsed = nowMs - gSampleStartMs;
    if (elapsed >= 500)
    {
        const long long deltaTicks = static_cast<long long>(tick) -
                                     static_cast<long long>(gSampleStartUITick);
        gTicksPerSecond = (deltaTicks * 1000.0) / static_cast<double>(elapsed);
        gSampleStartMs     = nowMs;
        gSampleStartUITick = tick;
    }
}

void OnRender()
{
    ++gFrameCount;
    EnsureMumblePtr();
    SampleTickRate();

    // Take ownership of the GW2 window: strip the border, switch to WS_POPUP,
    // fill the monitor. Wait a brief moment after addon load so GW2's renderer
    // is past its very-first-frame init — empirically, manage-on-frame-zero
    // tends to wedge GW2.
    constexpr unsigned long long kManageGateFrames = 60;
    if (gFixEnabled && gApi && !ultrawide_fix::IsManaged() &&
        gFrameCount >= kManageGateFrames)
    {
        if (ultrawide_fix::EnsureManaged(gApi->SwapChain,
                                         gMumble ? gMumble->Context.ProcessID : 0))
        {
            gApi->Log(ELogLevel_INFO, kLogChannel,
                      "Window managed: border stripped, borderless full-screen.");
            // Belt and suspenders: GW2 may re-assert WS_CAPTION immediately
            // in response to our style strip. Queue a reinforce for next frame.
            gReinforcePending = true;
            gManagedAtFrame = gFrameCount;
        }
    }

    // ReinforceManagedStyle is queued by transitions / Apply / Restore but
    // runs in the FOLLOWING frame, never in the same frame as a resize.
    // Same-frame compounding hung GW2 on logout (downsize + z-order change
    // + style-strip-with-SWP_FRAMECHANGED in one go).
    if (gReinforcePending && gFixEnabled && ultrawide_fix::IsManaged())
    {
        ultrawide_fix::ReinforceManagedStyle();
        gReinforcePending = false;
    }

    // Drain any WM_ACTIVATEAPP that arrived in our WndProc hook. Doing
    // the taskbar / overlay show-hide here (not inside the hook) avoids
    // the re-entrant deadlock that hung GW2 on alt-tab.
    ultrawide_fix::ProcessPendingActivation();

    // NOTE: the throttled safety-net poll from v0.7.10 was reverted -- it
    // intermittently hung the game during login. Late border re-assertion
    // after transitions is currently unsolved; user needs to hit "Re-strip
    // border" manually if the title bar returns. Next attempt: subclass
    // GW2's WndProc to intercept WM_STYLECHANGED instead of polling.

    if (gMumble)
    {
        const ULONGLONG nowMs = GetTickCount64();
        const ULONGLONG msSinceTickChange =
            (gLastTickChangeMs > 0) ? (nowMs - gLastTickChangeMs) : 0ULL;

        GameState now = ClassifyState(gMumble, msSinceTickChange);

        if (now != gLastState)
        {
            PushTransition(gLastState, now, gMumble->Context.MapID);
            gLastState = now;
            // GW2 re-asserts WS_CAPTION on world-entry / world-exit. Strip
            // it once per transition (bounded calls, no tight loop).
            gReinforcePending = true;
        }

        // Continuous reconciliation: every frame, if the state needs the
        // fix and we're managed but the fix isn't active, apply it. Edge-
        // triggered logic missed cases where manage succeeded AFTER the
        // initial Unknown -> CharacterSelect transition fired.
        const bool needsFix = (now != GameState::Gameplay && now != GameState::Unknown);

        // Settle delay: on first launch, EnsureManaged transitions the
        // window from GW2's startup size -> 5120x1440 monitor-fill. If we
        // immediately apply the 16:9 fix on top of that, GW2's swap chain
        // ResizeBuffers can coalesce or skip -- the renderer keeps using
        // the 5120x1440 viewport but presents into a 2560x1440 window,
        // squeezing 32:9 content into a 16:9 box. Wait ~30 frames at
        // 60fps (~half a second) so the swap chain settles at monitor-fill
        // before the first 16:9 transition. After a world entry exercises
        // the swap chain end-to-end, subsequent transitions are clean.
        constexpr unsigned long long kFirstFixSettleFrames = 30;
        const bool firstFixWindow = gManagedAtFrame > 0 &&
            (gFrameCount - gManagedAtFrame) < kFirstFixSettleFrames;

        if (gFixEnabled && ultrawide_fix::IsManaged())
        {
            if (needsFix && !ultrawide_fix::IsFixActive() && !firstFixWindow)
            {
                if (ultrawide_fix::ApplyPillarboxFix(gApi ? gApi->SwapChain : nullptr,
                                                     gMumble->Context.ProcessID))
                {
                    gApi->Log(ELogLevel_INFO, kLogChannel, "Pillarbox fix applied.");
                    gReinforcePending = true;
                    // Cover the now-visible desktop strips on the sides
                    // with black popups (Phase 6). Use the addon's TARGET
                    // rect, not GetWindowRect -- the resize is async, so
                    // the live rect is still the previous state at this
                    // exact moment.
                    HWND hwnd = ultrawide_fix::GetGw2Window(
                        gApi ? gApi->SwapChain : nullptr,
                        gMumble->Context.ProcessID);
                    RECT target{};
                    if (hwnd && ultrawide_fix::GetCurrentManagedTargetRect(target))
                    {
                        ultrawide_fix::OverlayShowFor(hwnd, target);
                    }
                }
            }
            else if (!needsFix && ultrawide_fix::IsFixActive())
            {
                ultrawide_fix::RestoreWindow();
                gApi->Log(ELogLevel_INFO, kLogChannel, "Window restored.");
                gReinforcePending = true;
                // Monitor-fill state -- no desktop visible on the sides,
                // hide the black pillars.
                ultrawide_fix::OverlayHide();
            }
        }
    }

    DrawDebugWindow();
}

constexpr const char kDebugKeybindId[] = "ULTRAWIDE_FIX_TOGGLE_DEBUG";

void OnDebugKeybind(const char* /*aIdentifier*/)
{
    gShowDebugWindow = !gShowDebugWindow;
    if (gApi)
    {
        gApi->Log(ELogLevel_INFO, kLogChannel,
                  gShowDebugWindow ? "Debug window: shown"
                                   : "Debug window: hidden");
    }
}

void OnAddonLoad(AddonAPI* aApi)
{
    gApi = aApi;

    // Log next to the DLL itself (typically <GW2>/addons/), so the path
    // works on any user's machine. Falls back to a no-op logger if the
    // file can't be opened (read-only install, permissions, etc.).
    {
        char logPath[MAX_PATH] = {};
        DWORD n = GetModuleFileNameA(gSelfModule, logPath, MAX_PATH);
        if (n > 0 && n < MAX_PATH)
        {
            char* lastSlash = strrchr(logPath, '\\');
            if (lastSlash)
            {
                const size_t avail = sizeof(logPath) - (lastSlash + 1 - logPath);
                strncpy_s(lastSlash + 1, avail, "gw2-ultrawide-fix.log", _TRUNCATE);
                ultrawide_fix::LogInit(logPath);
            }
        }
    }
    ultrawide_fix::Log("OnAddonLoad: api=%p", static_cast<void*>(gApi));

    ultrawide_fix::OverlayInit(gSelfModule);

    ImGui::SetCurrentContext(static_cast<ImGuiContext*>(gApi->ImguiContext));
    ImGui::SetAllocatorFunctions(
        reinterpret_cast<void*(*)(size_t, void*)>(gApi->ImguiMalloc),
        reinterpret_cast<void(*)(void*, void*)>(gApi->ImguiFree));

    EnsureMumblePtr();

    gApi->RegisterRender(ERenderType_Render, OnRender);
    gApi->RegisterKeybindWithString(kDebugKeybindId, OnDebugKeybind,
                                    "ALT+CTRL+SHIFT+U");
    gApi->Log(ELogLevel_INFO, kLogChannel, "Loaded.");
}

void OnAddonUnload()
{
    // Restore the original window state BEFORE we lose the API pointer,
    // so the user gets their bordered Windowed-mode window back if they
    // disable the addon mid-session.
    ultrawide_fix::OverlayShutdown();
    ultrawide_fix::ExitManaged();

    if (gApi)
    {
        gApi->DeregisterRender(OnRender);
        gApi->DeregisterKeybind(kDebugKeybindId);
        gApi->Log(ELogLevel_INFO, kLogChannel, "Unloaded.");
    }
    gApi    = nullptr;
    gMumble = nullptr;
}

} // namespace

extern "C" __declspec(dllexport) AddonDefinition* GetAddonDef()
{
    gAddonDef.Signature   = kAddonSignature;
    gAddonDef.APIVersion  = NEXUS_API_VERSION;
    gAddonDef.Name        = "Ultrawide Fix";
    gAddonDef.Version     = AddonVersion{ 1, 0, 0, 0 };
    gAddonDef.Author      = "chris";
    gAddonDef.Description = "Borderless ultrawide for GW2: full-monitor in gameplay, centered 16:9 with black pillars at char-select / character creation / cutscenes (so heads aren't cropped). Hides taskbar and handles alt-tab. Requires -windowed launch flag.";
    gAddonDef.Load        = OnAddonLoad;
    gAddonDef.Unload      = OnAddonUnload;
    gAddonDef.Flags       = EAddonFlags_None;
    gAddonDef.Provider    = EUpdateProvider_None;
    gAddonDef.UpdateLink  = nullptr;
    return &gAddonDef;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reasonForCall, LPVOID /*reserved*/)
{
    if (reasonForCall == DLL_PROCESS_ATTACH)
    {
        gSelfModule = hModule;
        DisableThreadLibraryCalls(hModule);
    }
    return TRUE;
}
