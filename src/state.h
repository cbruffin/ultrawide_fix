#pragma once

#include <windows.h>
#include "mumble/Mumble.h"

namespace ultrawide_fix {

enum class GameState
{
    Unknown,
    Gameplay,
    CharacterSelect,
    CharacterCreation,
    Cutscene,
    LoadingScreen,   // transient: between maps OR same-map waypoint teleport
};

// Threshold for "MumbleLink UITick has stopped advancing" — beyond this, we
// treat the tick as frozen (i.e. game is not actively running its world frame).
constexpr ULONGLONG kTickFrozenThresholdMs = 500;

// Threshold (squared, in continent-units) for the Camera-Avatar distance
// that distinguishes a loading screen from a real char-select. Empirical
// calibration across multiple sessions:
//
//   - Gameplay (live UITick, doesn't reach this code): ~5
//   - Logout char-select (frozen, last in-world data):  10-17    (variable)
//   - Cutscene / dialog cinematic (frozen):             4-17     (variable)
//   - Instance entry (frozen):                          16-23    (variable)
//   - Open-world waypoint / portal load:                ~35      (deterministic Y-lift)
//   - Long cross-map portal:                            ~350
//
// Threshold = 18 is calibrated against the user's prioritized
// requirements:
//   1. CATCH teleport loads (>=35)            → threshold ≤ 34   ✓
//   2. APPLY 16:9 at logout char-select (≤17) → threshold > 17   ✓
//   3. APPLY 16:9 at cutscenes (≤17)          → threshold > 17   ✓
//   4. (nice-to-have) catch instance entries  → threshold ≤ 16   ✗
//
// Priority 4 is accepted as "may sometimes reset" since instance
// entry distance overlaps with cutscene/logout distance, and the
// user prefers preserving 16:9 at logout/cutscenes over preserving
// minimap on instance entry. Squared form skips a per-frame sqrt.
constexpr float kLoadingCamDistanceSqThreshold = 18.0f * 18.0f;

const char* StateName(GameState s);
const char* MapTypeName(Mumble::EMapType t);

// Caller passes the ms since UITick last changed (0 if never observed)
// and the previously-classified state. The previous state is used to
// suppress flicker between LoadingScreen and CharacterSelect during
// frozen-UITick states with variable camera motion (e.g. cutscenes
// where the camera occasionally moves far from the avatar): once we've
// entered a "settled-frozen" state (CharacterSelect, Cutscene, or
// CharacterCreation), we stay there until UITick resumes.
GameState ClassifyState(const Mumble::Data* mumble,
                        ULONGLONG msSinceTickChange,
                        GameState prevState);

// Maps RTAPI's EGameState (RealTimeData.GameState, a uint32_t read from the
// "RTAPI" datalink) to our GameState. Takes a plain unsigned so this header
// need not include RTAPI.h. Returns GameState::Unknown for unrecognized
// values (the RTAPI enum is a closed 5-value set, so that is not expected).
GameState MapRtapiState(unsigned gameState);

bool IsCutsceneMapId(unsigned mapId);

} // namespace ultrawide_fix
