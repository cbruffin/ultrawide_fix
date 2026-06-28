# RTAPI-preferred state classifier — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Use RTAPI's authoritative `GameState` to classify game state (so loading screens are never pillarboxed), falling back to the existing MumbleLink heuristic when RTAPI isn't loaded.

**Architecture:** Each `OnRender` frame, if the RTAPI datalink is present and fresh (`GameBuild != 0`), map its `EGameState` directly to our `GameState` and skip the camera-distance heuristic; otherwise call the existing `ClassifyState`. RTAPI is an optional dependency consumed via `gApi->GetResource("RTAPI")`, mirroring how MumbleLink is consumed today. Everything downstream of the classification (transition state machine, pillarbox Apply/Restore) is unchanged.

**Tech Stack:** C++17, Win32, Nexus AddonAPI, MSBuild (VS Build Tools v18). No automated test framework exists — this is an in-process GW2 DLL. The verification cycle is **compile (MSBuild) + deploy + in-game observation via `gw2-ultrawide-fix.log`**.

## Global Constraints

- **No automated tests.** Each task's "test" gate = MSBuild Release succeeds with no new errors. Task 3 adds in-game runtime verification via the log.
- **MSBuild path:** `C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\MSBuild\Current\Bin\MSBuild.exe`. Build: `… "D:\custom mods\ultrawide_fix\gw2-ultrawide-fix.sln" /p:Configuration=Release /p:Platform=x64`.
- **Deploy after every successful build:** copy `build\Release\gw2-ultrawide-fix.dll` → `D:\SteamLibrary\steamapps\common\Guild Wars 2\addons\gw2-ultrawide-fix.dll`. The DLL is locked while GW2 runs — GW2 must be closed (or the addon disabled in Nexus) to deploy.
- **No auto-commit.** The user's git rule: never commit unless explicitly asked. Commit steps below are written for completeness but must NOT be executed without the user's go-ahead.
- **No timer/settle-delay UX.** RTAPI is the leading signal; do not add any debounce/delay around the RTAPI path.
- **RTAPI datalink id:** the string `"RTAPI"` (the macro `DL_RTAPI` in `vendor/rtapi/RTAPI.h` expands to `"RTAPI"`). RTAPI's `GameState` field is a `uint32_t` holding an `EGameState` value.

---

### Task 1: Establish clean base

Revert all uncommitted working-tree changes to HEAD. The committed v1.1.0 base already has the desired fallback (the `dist`-based `ClassifyState`) and lacks the parked minimap scaffolding — so a single revert satisfies both prior decisions (drop the `dy` change; strip the minimap T1/T2/T3 scaffolding). The vendored `vendor/rtapi/RTAPI.h` and the `docs/superpowers/**` spec/plan are untracked and survive the revert.

**Files:**
- Restore: `src/main.cpp`, `src/state.cpp`, `src/state.h`, `src/window.cpp`, `src/window.h` (to HEAD)

- [ ] **Step 1: Revert tracked source to HEAD**

```bash
cd "D:/custom mods/ultrawide_fix"
git restore src/main.cpp src/state.cpp src/state.h src/window.cpp src/window.h
```

- [ ] **Step 2: Confirm the revert and that untracked assets survived**

```bash
git status --short
ls vendor/rtapi/RTAPI.h
ls docs/superpowers/specs docs/superpowers/plans
```
Expected: `src/` files no longer listed as modified; `vendor/rtapi/RTAPI.h` exists; spec + plan exist (untracked).

- [ ] **Step 3: Build the clean base**

Run (PowerShell):
```
& "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\MSBuild\Current\Bin\MSBuild.exe" "D:\custom mods\ultrawide_fix\gw2-ultrawide-fix.sln" /p:Configuration=Release /p:Platform=x64 /v:minimal /nologo
```
Expected: ends with `gw2-ultrawide-fix.vcxproj -> …\build\Release\gw2-ultrawide-fix.dll`, no errors.

---

### Task 2: RTAPI-preferred classification

Add the RTAPI pointer plumbing, the enum→state mapper, and the source-selection in `OnRender`.

**Files:**
- Modify: `src/main.cpp` (include, globals, `EnsureRtapiPtr`, `OnRender` call site + top-of-frame fetch, `OnAddonUnload`)
- Modify: `src/state.h` (declare `MapRtapiState`)
- Modify: `src/state.cpp` (include RTAPI header, define `MapRtapiState`)

**Interfaces:**
- Produces: `GameState MapRtapiState(unsigned gameState)` — maps RTAPI `EGameState` (raw `uint32_t`) to `GameState`; returns `GameState::Unknown` for unrecognized values.
- Produces: `void EnsureRtapiPtr()` — caches `gRtapi` from `gApi->GetResource("RTAPI")`, retries each frame while null.
- Consumes: existing `GameState ClassifyState(const Mumble::Data*, ULONGLONG, GameState)` (fallback), existing `EnsureMumblePtr()` pattern.

- [ ] **Step 1: Declare `MapRtapiState` in `state.h`**

Add directly after the `ClassifyState(...)` declaration (after the line ending `GameState prevState);`):

```cpp
// Maps RTAPI's EGameState (RealTimeData.GameState, a uint32_t read from the
// "RTAPI" datalink) to our GameState. Takes a plain unsigned so this header
// need not include RTAPI.h. Returns GameState::Unknown for unrecognized
// values (the RTAPI enum is a closed 5-value set, so that is not expected).
GameState MapRtapiState(unsigned gameState);
```

- [ ] **Step 2: Define `MapRtapiState` in `state.cpp`**

At the top of `src/state.cpp`, add the RTAPI include after the existing includes:

```cpp
#include "rtapi/RTAPI.h"
```

Then add the function (place it next to `ClassifyState`):

```cpp
GameState MapRtapiState(unsigned gameState)
{
    switch (gameState)
    {
        case GS_Gameplay:           return GameState::Gameplay;
        case GS_LoadingScreen:      return GameState::LoadingScreen;
        case GS_Cinematic:          return GameState::Cutscene;
        case GS_CharacterSelection: return GameState::CharacterSelect;
        case GS_CharacterCreation:  return GameState::CharacterCreation;
        default:                    return GameState::Unknown;
    }
}
```

- [ ] **Step 3: Add the RTAPI include to `main.cpp`**

After `#include "mumble/Mumble.h"`:

```cpp
#include "rtapi/RTAPI.h"
```

- [ ] **Step 4: Add RTAPI globals to `main.cpp`**

After the line `unsigned long long   gMumbleFetchAttempts = 0;`:

```cpp
const RealTimeData*  gRtapi      = nullptr;
unsigned long long   gRtapiFetchAttempts = 0;
```

After the line `constexpr const char* kMumbleLinkId   = "DL_MUMBLE_LINK";`:

```cpp
constexpr const char* kRtapiId        = DL_RTAPI;  // "RTAPI"
```

- [ ] **Step 5: Add `EnsureRtapiPtr()` in `main.cpp`**

Immediately after the closing brace of `EnsureMumblePtr()`:

```cpp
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
```

- [ ] **Step 6: Fetch RTAPI at the top of `OnRender`**

Find `EnsureMumblePtr();` near the top of `OnRender()` and add the RTAPI fetch right after it:

```cpp
    EnsureMumblePtr();
    EnsureRtapiPtr();
```

- [ ] **Step 7: Use RTAPI as the classification source in `OnRender`**

Replace the single line:

```cpp
        GameState now = ClassifyState(gMumble, msSinceTickChange, gLastState);
```

with:

```cpp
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
```

- [ ] **Step 8: Null `gRtapi` on unload**

In `OnAddonUnload()`, find `gMumble = nullptr;` near the end and add after it:

```cpp
    gMumble = nullptr;
    gRtapi  = nullptr;
```

- [ ] **Step 9: Build**

Run (PowerShell):
```
& "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\MSBuild\Current\Bin\MSBuild.exe" "D:\custom mods\ultrawide_fix\gw2-ultrawide-fix.sln" /p:Configuration=Release /p:Platform=x64 /v:minimal /nologo
```
Expected: builds to `…\build\Release\gw2-ultrawide-fix.dll`, no errors. (If `GS_*` symbols are undefined, Step 2's `#include "rtapi/RTAPI.h"` in `state.cpp` is missing.)

- [ ] **Step 10: Commit (USER-GATED — do not run without the user's go-ahead)**

```bash
git add src/main.cpp src/state.cpp src/state.h vendor/rtapi/RTAPI.h
git commit -m "feat: RTAPI-preferred state classification with heuristic fallback"
```

---

### Task 3: In-game verification + README

Deploy and confirm behavior in-game, then document RTAPI as an optional companion addon.

**Files:**
- Modify: `README.md` (RTAPI optional-dependency note)
- No source changes unless verification reveals a defect.

- [ ] **Step 1: Deploy (GW2 must be closed)**

Run (PowerShell):
```
Copy-Item "D:\custom mods\ultrawide_fix\build\Release\gw2-ultrawide-fix.dll" "D:\SteamLibrary\steamapps\common\Guild Wars 2\addons\gw2-ultrawide-fix.dll" -Force
```
Expected: no error. If "used by another process", close GW2 (or disable the addon in Nexus) and retry.

- [ ] **Step 2: In-game verification matrix (RTAPI installed + enabled)**

Launch GW2 (Nexus must list both `ultrawide-fix` and `RealTime API`). Perform and visually confirm:
- Non-map load (asura gate / portal / instance / NPC teleport) → **no pillarbox** (stays full 32:9).
- World-map waypoint teleport → **no pillarbox**.
- Cutscene → **pillarbox to 16:9** (head not cropped).
- Logout → character select → **pillarbox**; click character → load is **not** pillarboxed; in-world → full 32:9.
- Normal gameplay → full 32:9, no flicker.

Then close GW2 and inspect the log:
```bash
cp "/d/SteamLibrary/steamapps/common/Guild Wars 2/addons/gw2-ultrawide-fix.log" "$TEMP/uwf_verify.log"
grep -E "Classification source|RTAPI resolved" "$TEMP/uwf_verify.log" | tail -5
```
Expected: a `Classification source: RTAPI (authoritative)` line; transitions tracked the in-game reality (no pillarbox on any LoadingScreen).

- [ ] **Step 3: Fallback verification (RTAPI disabled)**

In Nexus, disable the RealTime API addon (or move `rtapi.dll` out of `addons/`), relaunch GW2, confirm the addon still works (behaves exactly as v1.1.0). Close GW2 and check:
```bash
cp "/d/SteamLibrary/steamapps/common/Guild Wars 2/addons/gw2-ultrawide-fix.log" "$TEMP/uwf_fb.log"
grep "Classification source" "$TEMP/uwf_fb.log" | tail -2
```
Expected: a `Classification source: MumbleLink heuristic (fallback)` line; no crash.

- [ ] **Step 4: Hot-unload safety (optional)**

With GW2 running in gameplay, disable RealTime API in Nexus mid-session. Confirm no crash and the addon continues (it should log a switch to the heuristic fallback). Re-enable; confirm it switches back to RTAPI.

- [ ] **Step 5: Update README**

In `README.md`, under "Requirements" (or a new "Recommended" subsection), add:

```markdown
- **Recommended:** [RealTime API (RTAPI)](https://raidcore.gg/gw2/addons) — an
  optional Nexus addon. When installed, the fix uses RTAPI's authoritative game
  state to reliably skip pillarboxing during loading screens (asura gates,
  portals, instance entries, teleports). Without it, the fix falls back to a
  camera-based heuristic that only catches world-map waypoint teleports.
```

- [ ] **Step 6: Commit (USER-GATED — do not run without the user's go-ahead)**

```bash
git add README.md
git commit -m "docs: recommend RTAPI for reliable loading-screen handling"
```

---

## Self-Review

**Spec coverage:**
- RTAPI-preferred source + fallback → Task 2 Steps 6-7. ✓
- `EnsureRtapiPtr` (cache + per-frame refetch) → Task 2 Step 5-6. ✓
- `MapRtapiState` mapping table → Task 2 Steps 1-2. ✓
- Graceful hot-unload (GameBuild→0) → Task 2 Step 7 (`rtapiLive` check) + Task 3 Step 4. ✓
- Revert/cleanup (drop dy, strip minimap scaffolding) → Task 1. ✓
- Throwaway diagnostic dropped by revert → Task 1 (the RTAPI verification block lived in the working tree, removed by `git restore`). ✓
- README optional-dependency note → Task 3 Step 5. ✓
- No latency added → no debounce anywhere; source selection is per-frame. ✓
- Testing matrix (RTAPI present/absent/hot-unload, incl. capture GS_Cinematic) → Task 3 Steps 2-4 (cutscene already captured 2026-06-27). ✓

**Placeholder scan:** none — all code shown, all commands exact.

**Type consistency:** `MapRtapiState(unsigned)` declared (state.h) and defined (state.cpp) identically; called with `gRtapi->GameState` (uint32_t → unsigned) in main.cpp. `gRtapi` typed `const RealTimeData*` everywhere. `kRtapiId` = `DL_RTAPI` = `"RTAPI"`. Consistent.
