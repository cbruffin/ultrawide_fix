#include <windows.h>

#include <array>
#include <cmath>
#include <cstdio>

#include "imgui/imgui.h"
#include "nexus/Nexus.h"
#include "mumble/Mumble.h"
#include "rtapi/RTAPI.h"

#include "state.h"
#include "window.h"
#include "log.h"
#include "overlay.h"

namespace {

using ultrawide_fix::ClassifyState;
using ultrawide_fix::GameState;
using ultrawide_fix::MapRtapiState;
using ultrawide_fix::MapTypeName;
using ultrawide_fix::StateName;

HMODULE              gSelfModule = nullptr;
AddonAPI*            gApi        = nullptr;
AddonDefinition      gAddonDef{};
const Mumble::Data*  gMumble     = nullptr;
unsigned long long   gMumbleFetchAttempts = 0;
const RealTimeData*  gRtapi      = nullptr;
unsigned long long   gRtapiFetchAttempts = 0;
unsigned long long   gFrameCount          = 0;
ULONGLONG            gLoadTickMs          = 0;  // GetTickCount64() at OnAddonLoad

// Tick-rate sampling so we can tell whether MumbleLink is live or frozen.
unsigned             gPrevUITick    = 0;
ULONGLONG            gSampleStartMs = 0;
unsigned             gSampleStartUITick = 0;
double               gTicksPerSecond = 0.0;
ULONGLONG            gLastTickChangeMs = 0;

constexpr signed int  kAddonSignature = -2025041901;
constexpr const char* kLogChannel     = "UltrawideFix";
constexpr const char* kMumbleLinkId   = "DL_MUMBLE_LINK";
constexpr const char* kRtapiId        = DL_RTAPI;  // "RTAPI"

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
bool        gReinforcePending = false; // deferred ReinforceManagedStyle -- runs next frame
unsigned long long gManagedAtFrame = 0; // frame# when EnsureManaged last succeeded (0 = never)

// RTAPI reports several live, in-world GW2 views as GS_Cinematic -- the
// fullscreen world-map, scout dialogues, NPC conversations, in-world
// cinematics -- identical to a real story cutscene. Letterboxing any of these
// CRASHES the game: GW2's own integrity check self-aborts (int3 /
// STATUS_BREAKPOINT inside Gw2-64.exe) when it sees our resized+restyled
// window, typically on the next focus event. Confirmed via Crash.dmp analysis
// 2026-07-16 (map-open + two scout-dialogue reproductions).
//
// Reliable discriminator: how the Cutscene was ENTERED. Real story cutscenes
// always load a scene first, so they arrive via LoadingScreen -> Cutscene and
// are safe to letterbox. Every in-world "cinematic" (map, scout, NPC talk) is
// entered live via Gameplay -> Cutscene with no load. So: suppress the fix for
// ANY Cutscene reached directly from Gameplay. (The earlier compass-scale>=2.0
// map-open heuristic was too narrow -- scout dialogues run at scale ~1.0 and
// slipped through, hence the crashes.)
bool        gInWorldCutscene = false;  // suppress fix: Cutscene entered live from Gameplay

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

void EnsureRtapiPtr()
{
    if (gRtapi || !gApi) return;
    ++gRtapiFetchAttempts;
    gRtapi = static_cast<const RealTimeData*>(gApi->GetResource(kRtapiId));
    if (gRtapi)
    {
        char buf[96];
        std::snprintf(buf, sizeof(buf),
                      "RTAPI resolved at %p (after %llu attempts).",
                      static_cast<const void*>(gRtapi), gRtapiFetchAttempts);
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
        ImGui::Text("Compass:       %ux%u  scale=%.2f  center=(%.0f,%.0f)",
                    ctx.Compass.Width, ctx.Compass.Height,
                    ctx.Compass.Scale,
                    ctx.Compass.Center.X, ctx.Compass.Center.Y);

        // ServerAddress: 28 bytes holding sockaddr_in / sockaddr_in6.
        // Hypothesis: zero at real char-select (you're on the gateway, not
        // any map server), non-zero during loading screens (still on some
        // map server). If true, this is our discriminator.
        {
            const unsigned char* sa = ctx.ServerAddress;
            bool allZero = true;
            for (int i = 0; i < 28; ++i) { if (sa[i]) { allZero = false; break; } }
            if (allZero)
            {
                ImGui::Text("ServerAddr:    (all zero)");
            }
            else
            {
                // Best-effort interpret as sockaddr_in: family@bytes 0-1,
                // port@bytes 2-3 (big-endian), IPv4 @bytes 4-7.
                unsigned short family = sa[0] | (sa[1] << 8);
                unsigned short port   = (sa[2] << 8) | sa[3];
                ImGui::Text("ServerAddr:    fam=%u port=%u  ip=%u.%u.%u.%u  raw[0..11]=%02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x",
                            family, port,
                            sa[4], sa[5], sa[6], sa[7],
                            sa[0], sa[1], sa[2], sa[3],
                            sa[4], sa[5], sa[6], sa[7],
                            sa[8], sa[9], sa[10], sa[11]);
            }
        }

        // Description[2048]: rarely-used MumbleLink slot. GW2 may or may
        // not write here; show first ~80 ASCII-ish chars.
        {
            char descPreview[88] = {0};
            size_t len = 0;
            for (size_t i = 0; i < 80 && gMumble->Description[i] && len < 86; ++i)
            {
                wchar_t wc = gMumble->Description[i];
                descPreview[len++] = (wc >= 0x20 && wc < 0x80)
                                      ? static_cast<char>(wc) : '?';
            }
            ImGui::Text("Description:   %s", len ? descPreview : "(empty)");
        }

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

        // TEST: WM_SIZE suppression. Determines whether GW2's UI reset
        // is event-driven (responds to WM_SIZE) or poll-driven (reads
        // swap chain dimensions every frame). Procedure:
        //   1. Uncheck "Auto fix enabled" first.
        //   2. Resize minimap to a clearly non-default size.
        //   3. Check this box.
        //   4. Click "Apply 16:9 now", then "Restore to monitor-fill".
        //   5. UNCHECK this box (let GW2 see future WM_SIZE normally).
        //   6. Look at minimap.
        // If minimap survived -> event-driven (suppression viable).
        // If minimap reset    -> poll-driven (suppression dead end).
        bool suppress = ultrawide_fix::GetSuppressWmSize();
        if (ImGui::Checkbox("Suppress WM_SIZE (test)", &suppress))
        {
            ultrawide_fix::SetSuppressWmSize(suppress);
        }

        ImGui::Spacing();

        const ImVec2 btnSize(220, 0);
        if (ImGui::Button("Manage now", btnSize))
        {
            // Mirror the auto-manage path's bookkeeping: setting
            // gManagedAtFrame here is what gates the first 16:9 apply
            // through the 30-frame settle window (kFirstFixSettleFrames).
            // Without it, clicking the button at char-select and
            // immediately satisfying needsFix would re-trigger the
            // first-charselect-squish bug we documented as fixed.
            if (ultrawide_fix::EnsureManaged(gApi ? gApi->SwapChain : nullptr,
                                             gMumble ? gMumble->Context.ProcessID : 0))
            {
                gReinforcePending = true;
                gManagedAtFrame   = gFrameCount;
            }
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

#if 0   // Dead at this phase: monitor-size-sources + manual resize buttons
        // (48px-gap research, resolved 2026-04-27); mouse / WantCapture
        // probe (button-not-reacting debug, resolved); full window
        // diagnostics dump and height-clamp subclass patch counters
        // ("Try #2" exploration, done). Re-enable if you need any of it.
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
#endif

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

    // ===== DIAGNOSTIC (ReShade startup-freeze investigation) =====
    // The freeze is a deadlock at the border-strip (SetWindowLongPtr GWL_STYLE)
    // in EnsureManaged: stripping forces a swapchain reconfigure that must sync
    // with the CEF process, which owns the shared swapchain (swapchain_override
    // addon) and is busy compiling ~427 ReShade effects for the first ~10-15s.
    // Two diagnostics:
    //   (1) Cadence log: does the present thread hitch while ReShade compiles?
    //       If yes, "renderer settled" is a usable gate signal for the real fix
    //       (so non-ReShade launches don't eat a fixed delay). If present stays
    //       smooth throughout, we need a different signal.
    //   (2) 18s manage gate below: if deferring the strip past ReShade's init
    //       window eliminates the freeze, the race is confirmed as root cause.
    const ULONGLONG nowFrameMs  = GetTickCount64();
    const ULONGLONG msSinceLoad = gLoadTickMs ? (nowFrameMs - gLoadTickMs) : 0;
    {
        static ULONGLONG sPrevFrameMs  = 0;
        static ULONGLONG sWindowMaxDt  = 0;
        static unsigned  sWindowFrames = 0;
        if (sPrevFrameMs != 0)
        {
            const ULONGLONG dt = nowFrameMs - sPrevFrameMs;
            if (dt > sWindowMaxDt) sWindowMaxDt = dt;
        }
        sPrevFrameMs = nowFrameMs;
        if (++sWindowFrames >= 30 && msSinceLoad < 40000)
        {
            ultrawide_fix::Log("Cadence: t=%llums frame=%llu maxDt(last30)=%llums",
                               (unsigned long long)msSinceLoad, gFrameCount,
                               (unsigned long long)sWindowMaxDt);
            sWindowFrames = 0;
            sWindowMaxDt  = 0;
        }
    }
    // ===== END DIAGNOSTIC =====

    EnsureMumblePtr();
    EnsureRtapiPtr();
    SampleTickRate();

    // Take ownership of the GW2 window: strip the border, switch to WS_POPUP,
    // fill the monitor. Wait a brief moment after addon load so GW2's renderer
    // is past its very-first-frame init — empirically, manage-on-frame-zero
    // tends to wedge GW2.
    // MANAGE GATE: strip only once the renderer has SETTLED -- a short run of
    // consecutive frames at a healthy cadence -- rather than after a fixed
    // delay. The startup freeze is a deadlock when the border-strip's swapchain
    // reconfigure races ReShade's runtime init in the CEF process (which owns
    // the shared swapchain via the swapchain_override addon). That init shows
    // up as a ~1.8s present hitch in the first few seconds; once the present
    // cadence is steady, ReShade's runtime is up and the reconfigure is
    // serviceable (verified: an 18s-gated strip is clean). Without ReShade the
    // cadence is steady almost immediately, so this adds ~no startup delay.
    //
    // A wall-clock fallback still opens the gate if cadence never settles, so
    // we can never get stuck permanently unmanaged.
    constexpr unsigned long long kManageGateFrames = 60;     // hard floor
    constexpr ULONGLONG          kSteadyDtMs       = 100;    // <=100ms = healthy frame
    constexpr unsigned           kSteadyRunFrames  = 60;     // ~1s of steady frames
    constexpr ULONGLONG          kManageGateCapMs  = 25000;  // last-resort fallback
    static unsigned sSteadyRun = 0;
    {
        static ULONGLONG sPrevManageMs = 0;
        if (sPrevManageMs != 0)
        {
            const ULONGLONG dt = nowFrameMs - sPrevManageMs;
            if (dt <= kSteadyDtMs) ++sSteadyRun; else sSteadyRun = 0;
        }
        sPrevManageMs = nowFrameMs;
    }
    const bool cadenceSettled = sSteadyRun >= kSteadyRunFrames;
    const bool capReached     = msSinceLoad >= kManageGateCapMs;
    const bool gateOpen = gFrameCount >= kManageGateFrames &&
                          (cadenceSettled || capReached);
    {
        static bool sGateLogged = false;
        if (gateOpen && !sGateLogged)
        {
            ultrawide_fix::Log("Manage gate OPEN at t=%llums frame=%llu steadyRun=%u via=%s",
                               (unsigned long long)msSinceLoad, gFrameCount,
                               sSteadyRun, capReached ? "CAP" : "cadence-settled");
            sGateLogged = true;
        }
    }
    if (gFixEnabled && gApi && !ultrawide_fix::IsManaged() &&
        !ultrawide_fix::IsShuttingDown() &&
        gateOpen)
    {
        if (ultrawide_fix::EnsureManaged(gApi->SwapChain,
                                         gMumble ? gMumble->Context.ProcessID : 0))
        {
            gApi->Log(ELogLevel_INFO, kLogChannel,
                      "Window managed: border stripped, borderless full-screen.");
        }
    }

    // Rising-edge stamp of gManagedAtFrame. The style strip is now posted to
    // GW2's message pump and completes OUTSIDE the EnsureManaged call that
    // initiated it (that call returns false), so EnsureManaged's return value
    // no longer marks the frame management landed. Detect IsManaged()'s
    // false->true transition instead: this is the frame the swap chain
    // actually resized to monitor-fill, which is what the first-fix settle
    // window (kFirstFixSettleFrames) must count from. Without this,
    // gManagedAtFrame stays 0, firstFixWindow is always false, and the first
    // ApplyPillarboxFix fires before the swap chain settles -> char-select /
    // first-view squish (head off-screen behind correct black bars).
    {
        static bool sPrevManaged = false;
        const bool nowManaged = ultrawide_fix::IsManaged();
        if (nowManaged && !sPrevManaged)
        {
            gManagedAtFrame   = gFrameCount;
            // GW2 may re-assert WS_CAPTION right after the strip; reinforce
            // next frame.
            gReinforcePending = true;
        }
        sPrevManaged = nowManaged;
    }

    // ReinforceManagedStyle is queued by transitions / Apply / Restore but
    // runs in the FOLLOWING frame, never in the same frame as a resize.
    // Same-frame compounding hung GW2 on logout (downsize + z-order change
    // + style-strip-with-SWP_FRAMECHANGED in one go).
    if (gReinforcePending)
    {
        if (gFixEnabled && ultrawide_fix::IsManaged())
        {
            ultrawide_fix::ReinforceManagedStyle();
        }
        // Always clear the flag, even when the gate is closed. Otherwise
        // a pending reinforce queued before the user toggled gFixEnabled
        // off (or before we lost managed state) would sit forever and
        // fire stale on the next re-enable / re-manage.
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

        // RTAPI-preferred: when the RTAPI datalink is loaded and fresh
        // (GameBuild != 0), its EGameState is authoritative and live even
        // while MumbleLink's UITick is frozen — including a real LoadingScreen
        // state our camera heuristic cannot detect. Fall back to the MumbleLink
        // heuristic when RTAPI is absent or hot-unloaded.
        GameState now;
        const bool rtapiLive = (gRtapi && gRtapi->GameBuild != 0);
        if (rtapiLive)
            now = MapRtapiState(gRtapi->GameState);
        else
            now = ClassifyState(gMumble, msSinceTickChange, gLastState);

        static int sLastSource = -1;  // 0 = heuristic, 1 = RTAPI
        const int  src = rtapiLive ? 1 : 0;
        if (src != sLastSource)
        {
            ultrawide_fix::Log("Classification source: %s",
                               rtapiLive ? "RTAPI (authoritative)"
                                         : "MumbleLink heuristic (fallback)");
            sLastSource = src;
        }

        if (now != gLastState)
        {
            PushTransition(gLastState, now, gMumble->Context.MapID);

            // FULL diagnostic dump on every state transition. Multiple lines
            // for readability; grep on "Transition diag" to find blocks.
            const Mumble::Context& dctx = gMumble->Context;
            const float dx = gMumble->CameraPosition.X - gMumble->AvatarPosition.X;
            const float dy = gMumble->CameraPosition.Y - gMumble->AvatarPosition.Y;
            const float dz = gMumble->CameraPosition.Z - gMumble->AvatarPosition.Z;
            const float distSq = dx*dx + dy*dy + dz*dz;

            ultrawide_fix::Log(
                "Transition diag: %s -> %s  dist=%.2f  msSinceTick=%llu  uiTick=%u  uiVersion=%u",
                StateName(gLastState), StateName(now),
                std::sqrt(distSq),
                (unsigned long long)msSinceTickChange,
                gMumble->UITick, gMumble->UIVersion);

            ultrawide_fix::Log(
                "  positions: avatar=(%.2f,%.2f,%.2f)  avatarFront=(%.2f,%.2f,%.2f)  avatarTop=(%.2f,%.2f,%.2f)",
                gMumble->AvatarPosition.X, gMumble->AvatarPosition.Y, gMumble->AvatarPosition.Z,
                gMumble->AvatarFront.X,    gMumble->AvatarFront.Y,    gMumble->AvatarFront.Z,
                gMumble->AvatarTop.X,      gMumble->AvatarTop.Y,      gMumble->AvatarTop.Z);

            ultrawide_fix::Log(
                "  positions: camera=(%.2f,%.2f,%.2f)  cameraFront=(%.2f,%.2f,%.2f)  cameraTop=(%.2f,%.2f,%.2f)",
                gMumble->CameraPosition.X, gMumble->CameraPosition.Y, gMumble->CameraPosition.Z,
                gMumble->CameraFront.X,    gMumble->CameraFront.Y,    gMumble->CameraFront.Z,
                gMumble->CameraTop.X,      gMumble->CameraTop.Y,      gMumble->CameraTop.Z);

            ultrawide_fix::Log(
                "  context:   mapId=%u  mapType=%u  shardId=%u  instanceId=%u  buildId=%u  pid=%u  mount=%u",
                dctx.MapID,
                static_cast<unsigned>(dctx.MapType),
                dctx.ShardID, dctx.InstanceID, dctx.BuildID, dctx.ProcessID,
                static_cast<unsigned>(dctx.MountIndex));

            ultrawide_fix::Log(
                "  flags:     mapOpen=%u  compassTR=%u  compassRot=%u  gameFocused=%u  competitive=%u  textboxFocus=%u  inCombat=%u",
                dctx.IsMapOpen, dctx.IsCompassTopRight, dctx.IsCompassRotating,
                dctx.IsGameFocused, dctx.IsCompetitive, dctx.IsTextboxFocused, dctx.IsInCombat);

            ultrawide_fix::Log(
                "  compass:   %ux%u  scale=%.3f  rot=%.3f  player=(%.1f,%.1f)  center=(%.1f,%.1f)",
                dctx.Compass.Width, dctx.Compass.Height,
                dctx.Compass.Scale, dctx.Compass.Rotation,
                dctx.Compass.PlayerPosition.X, dctx.Compass.PlayerPosition.Y,
                dctx.Compass.Center.X, dctx.Compass.Center.Y);

            // ServerAddress: 28 bytes. First 8 are sockaddr_in (family,
            // port, IPv4); rest typically zeros for IPv4. Dump as hex.
            const unsigned char* sa = dctx.ServerAddress;
            ultrawide_fix::Log(
                "  serverAddr:%02x%02x %02x%02x %02x%02x%02x%02x  rest=%02x%02x%02x%02x%02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x",
                sa[0], sa[1], sa[2], sa[3], sa[4], sa[5], sa[6], sa[7],
                sa[8], sa[9], sa[10], sa[11], sa[12], sa[13], sa[14], sa[15],
                sa[16], sa[17], sa[18], sa[19], sa[20], sa[21], sa[22], sa[23],
                sa[24], sa[25], sa[26], sa[27]);

            // Identity (JSON) and Description: ASCII-extract the first
            // 100 chars of each so we can see what GW2 puts there.
            char identityBuf[120] = {0};
            for (size_t i = 0; i < 100 && gMumble->Identity[i]; ++i)
            {
                wchar_t wc = gMumble->Identity[i];
                identityBuf[i] = (wc >= 0x20 && wc < 0x80) ? static_cast<char>(wc) : '?';
            }
            ultrawide_fix::Log("  identity:  %s", identityBuf[0] ? identityBuf : "(empty)");

            char descBuf[120] = {0};
            for (size_t i = 0; i < 100 && gMumble->Description[i]; ++i)
            {
                wchar_t wc = gMumble->Description[i];
                descBuf[i] = (wc >= 0x20 && wc < 0x80) ? static_cast<char>(wc) : '?';
            }
            ultrawide_fix::Log("  desc:      %s", descBuf[0] ? descBuf : "(empty)");

            // Was this Cutscene entered live from Gameplay (world-map, scout
            // dialogue, NPC talk, in-world cinematic) rather than loaded as a
            // real story cutscene (which arrives via LoadingScreen)? If so the
            // 16:9 fix must NOT apply -- resizing the window in this state makes
            // GW2 self-abort. Computed here (while gLastState is still the
            // PREVIOUS state) and latched for the duration of the Cutscene.
            gInWorldCutscene = (now == GameState::Cutscene &&
                                gLastState == GameState::Gameplay);
            if (gInWorldCutscene)
                ultrawide_fix::Log("In-world cutscene detected (Gameplay->Cutscene, "
                                   "compass scale %.3f) -- suppressing 16:9 fix "
                                   "(GW2 self-aborts on resize in this state)",
                                   dctx.Compass.Scale);

            gLastState = now;
            // GW2 re-asserts WS_CAPTION on world-entry / world-exit. Strip
            // it once per transition (bounded calls, no tight loop).
            gReinforcePending = true;
        }

        // Continuous reconciliation: every frame, if the state needs the
        // fix and we're managed but the fix isn't active, apply it. Edge-
        // triggered logic missed cases where manage succeeded AFTER the
        // initial Unknown -> CharacterSelect transition fired.
        // LoadingScreen is excluded: those are transient transitions
        // (portal step / waypoint teleport / map change) where applying
        // 16:9 would trigger GW2's UI-element clamp on the back-buffer
        // resize -- specifically the minimap reset to default size that
        // users complained about. Distinguished from real CharacterSelect
        // by the camera-vs-avatar distance signal in ClassifyState.
        const bool needsFix = (now != GameState::Gameplay &&
                               now != GameState::Unknown &&
                               now != GameState::LoadingScreen &&
                               !gInWorldCutscene);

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
    gLoadTickMs = GetTickCount64();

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
    // disable the addon mid-session. Pass sync=true: Nexus may unmap
    // this DLL immediately after Unload returns, and an async-posted
    // SetWindowPos that fired post-unmap would call into freed code.
    ultrawide_fix::OverlayShutdown();
    ultrawide_fix::ExitManaged(/*sync=*/true);

    if (gApi)
    {
        gApi->DeregisterRender(OnRender);
        gApi->DeregisterKeybind(kDebugKeybindId);
        gApi->Log(ELogLevel_INFO, kLogChannel, "Unloaded.");
    }
    gApi    = nullptr;
    gMumble = nullptr;
    gRtapi  = nullptr;
}

} // namespace

extern "C" __declspec(dllexport) AddonDefinition* GetAddonDef()
{
    gAddonDef.Signature   = kAddonSignature;
    gAddonDef.APIVersion  = NEXUS_API_VERSION;
    gAddonDef.Name        = "Ultrawide Fix";
    gAddonDef.Version     = AddonVersion{ 1, 3, 1, 0 };
    gAddonDef.Author      = "chris";
    gAddonDef.Description = "Borderless ultrawide for GW2: full-monitor in gameplay, centered 16:9 with black pillars at char-select / character creation / cutscenes (so heads aren't cropped). Hides taskbar and handles alt-tab. Requires -windowed launch flag.";
    gAddonDef.Load        = OnAddonLoad;
    gAddonDef.Unload      = OnAddonUnload;
    gAddonDef.Flags       = EAddonFlags_None;
    // Auto-update via Nexus: GitHub Releases. Nexus polls the repo's
    // /releases for new tags; when a higher AddonVersion is available,
    // it prompts the user. The release asset must be the .dll filename.
    gAddonDef.Provider    = EUpdateProvider_GitHub;
    gAddonDef.UpdateLink  = "https://github.com/cbruffin/ultrawide_fix";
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
