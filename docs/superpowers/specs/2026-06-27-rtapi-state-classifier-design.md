# RTAPI-preferred state classifier — design

**Date:** 2026-06-27
**Status:** Approved design, pre-implementation
**Author:** Chris (cbruffin) + Claude

## Problem

The addon pillarboxes the GW2 window to 16:9 during character-select, character-creation, and cutscenes (to stop head-cropping on 32:9), and runs full-monitor during gameplay. It must NOT pillarbox during **loading screens** (the window flashes 32:9 → 16:9 → 32:9 on every zone load — undesired).

Classification happens in `ClassifyState` (`src/state.cpp`) inside a frozen-UITick branch, using a camera-vs-avatar distance heuristic. It cannot reliably separate a loading screen from char-select/cutscene because **every MumbleLink Context field freezes monolithically on the source state at the transition instant** (proven from log data 2026-06-27: MapID, MapType, ShardID, InstanceID, ServerAddress all identical between a load and a char-select on the same map). The only signal that ever varies is camera geometry, and only for world-map waypoint teleports (the deterministic `dist≈35.38` overhead-camera pose). Asura gates, portals, instance entries, and NPC teleports land geometrically identical to char-select — so they get pillarboxed.

## Solution

Use **RTAPI** (RealTime API — a separate Raidcore Nexus addon) as the authoritative state source. RTAPI reads game memory directly and exposes:

```c
enum EGameState {
    GS_CharacterSelection, GS_CharacterCreation,
    GS_Cinematic, GS_LoadingScreen, GS_Gameplay
};
// RealTimeData.GameState (uint32_t), datalink "RTAPI"
```

**Verified in-game 2026-06-27:** RTAPI reported `GS_LoadingScreen` while MumbleLink was frozen 61s and our heuristic wrongly said CharacterSelect; RTAPI also flips state at ~187ms, *faster* than our 500ms tick gate. It is authoritative, live during the frozen window, and needs no settle-delay.

RTAPI is an **optional dependency**. Design: **RTAPI-preferred + existing-heuristic fallback.**

## Architecture

Per `OnRender` frame, pick the classification source:

```
const RealTimeData* rt = EnsureRtapiPtr();     // GetResource("RTAPI"), cached, refetch while null
GameState now;
if (rt && rt->GameBuild != 0)                  // RTAPI loaded & fresh
    now = MapRtapiState(rt->GameState);        // authoritative
else
    now = ClassifyState(gMumble, msSinceTickChange, gLastState);  // existing fallback
```

### New code

- **`vendor/rtapi/RTAPI.h`** — vendored official header (already added). Provides `RealTimeData`, `EGameState`, `DL_RTAPI`.
- **`EnsureRtapiPtr()`** in `main.cpp` — mirrors `EnsureMumblePtr()`: caches the `RealTimeData*` from `gApi->GetResource(DL_RTAPI)`, retries each frame while null (handles RTAPI loading after us). Logs once on first resolve.
- **`MapRtapiState(uint32_t gameState) -> GameState`** in `state.cpp` (declared in `state.h`, takes a plain `uint32_t` so `state.h` need not include `RTAPI.h`):
  | RTAPI | our GameState |
  |---|---|
  | GS_Gameplay | Gameplay |
  | GS_LoadingScreen | LoadingScreen |
  | GS_Cinematic | Cutscene |
  | GS_CharacterSelection | CharacterSelect |
  | GS_CharacterCreation | CharacterCreation |
  | (other — closed 5-value enum, not expected) | Unknown |

### Changed code

- **`OnRender`** (`main.cpp`): the source-selection above feeds the existing transition state machine (`PushTransition`, `needsFix`, Apply/Restore). Everything downstream is unchanged — only the *source* of `now` changes.

### Behavioral guarantees

- **RTAPI present:** loading screens correctly skipped; cutscenes + char-select + char-creation pillarboxed; transitions are instant (faster than tick gate), no settle-delay → respects the no-timer-bandaid constraint.
- **RTAPI absent / hot-unloaded (GameBuild→0):** graceful fallback to today's behavior. Strictly no worse than current.
- **Latency:** none added. RTAPI is the leading signal.

## Cleanup (part of this change)

1. **Revert all uncommitted working-tree changes to HEAD** before implementing. The committed v1.1.0 base already has the desired fallback (the `dist`-based heuristic with the 35.38 map-teleport win) and lacks the parked minimap scaffolding. This single revert satisfies both decisions:
   - drop the unvalidated `dy` (Y-lift) classifier change, and
   - strip the parked minimap T1/T2/T3 (WM_SIZE suppress/rewrite + ResizeBuffers vtable hook) scaffolding.
   - `vendor/rtapi/RTAPI.h` is untracked and survives the revert.
2. The throwaway RTAPI verification diagnostic added during investigation is dropped by the revert; the real feature replaces it. Keep a single concise log line on RTAPI resolve + on state-source (RTAPI vs fallback) for support.

## Out of scope

- The minimap-cache reset on re-login (separate deferred bug; tracked in memory `project_minimap_reset`). RTAPI fixes the *aspect-flash* harm, not the minimap-cache corruption.
- Perfecting the no-RTAPI fallback heuristic. RTAPI is the real fix; fallback stays as the committed baseline.

## Testing

- **RTAPI present:** trigger asura-gate/portal/instance load, world-map waypoint, cutscene, logout→char-select. Confirm: no pillarbox on any load; pillarbox on cutscene + char-select; instant transitions. Capture a `GS_Cinematic` line (not seen in the 2026-06-27 short run) to confirm cutscene mapping.
- **RTAPI absent:** disable RTAPI in Nexus; confirm addon falls back and behaves exactly as v1.1.0.
- **RTAPI hot-unload mid-session:** unload RTAPI while in gameplay; confirm no crash, graceful fallback.

## Docs / release

- README: add RTAPI as an optional-but-recommended companion addon ("install RealTime API for reliable loading-screen handling").
- This is v1.2 scope. Follow the future-version checklist in memory `project_release_v1`.
