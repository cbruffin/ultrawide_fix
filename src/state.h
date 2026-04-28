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
};

// Threshold for "MumbleLink UITick has stopped advancing" — beyond this, we
// treat the tick as frozen (i.e. game is not actively running its world frame).
constexpr ULONGLONG kTickFrozenThresholdMs = 500;

const char* StateName(GameState s);
const char* MapTypeName(Mumble::EMapType t);

// Caller passes the ms since UITick last changed (0 if never observed).
GameState ClassifyState(const Mumble::Data* mumble, ULONGLONG msSinceTickChange);

bool IsCutsceneMapId(unsigned mapId);

} // namespace ultrawide_fix
