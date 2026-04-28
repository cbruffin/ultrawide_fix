#include "state.h"

namespace ultrawide_fix {

// TODO: make configurable in Phase 4. Populate during Phase 2 acceptance
// testing by capturing the MapID shown in the debug overlay when the user
// enters a story instance whose cutscenes need pillarboxing.
static constexpr unsigned kCutsceneMapIds[] = {
    0  // sentinel; mapId 0 is character select and short-circuits before this is consulted.
};

bool IsCutsceneMapId(unsigned mapId)
{
    if (mapId == 0) return false;
    for (unsigned id : kCutsceneMapIds)
    {
        if (id == mapId) return true;
    }
    return false;
}

const char* StateName(GameState s)
{
    switch (s)
    {
        case GameState::Unknown:           return "Unknown";
        case GameState::Gameplay:          return "Gameplay";
        case GameState::CharacterSelect:   return "CharacterSelect";
        case GameState::CharacterCreation: return "CharacterCreation";
        case GameState::Cutscene:          return "Cutscene";
    }
    return "?";
}

const char* MapTypeName(Mumble::EMapType t)
{
    using T = Mumble::EMapType;
    switch (t)
    {
        case T::AutoRedirect:             return "AutoRedirect";
        case T::CharacterCreation:        return "CharacterCreation";
        case T::PvP:                      return "PvP";
        case T::GvG:                      return "GvG";
        case T::Instance:                 return "Instance";
        case T::Public:                   return "Public";
        case T::Tournament:               return "Tournament";
        case T::Tutorial:                 return "Tutorial";
        case T::UserTournament:           return "UserTournament";
        case T::WvW_EternalBattlegrounds: return "WvW_EternalBattlegrounds";
        case T::WvW_BlueBorderlands:      return "WvW_BlueBorderlands";
        case T::WvW_GreenBorderlands:     return "WvW_GreenBorderlands";
        case T::WvW_RedBorderlands:       return "WvW_RedBorderlands";
        case T::WVW_FortunesVale:         return "WvW_FortunesVale";
        case T::WvW_ObsidianSanctum:      return "WvW_ObsidianSanctum";
        case T::WvW_EdgeOfTheMists:       return "WvW_EdgeOfTheMists";
        case T::Public_Mini:              return "Public_Mini";
        case T::BigBattle:                return "BigBattle";
        case T::WvW_Lounge:               return "WvW_Lounge";
    }
    return "?";
}

GameState ClassifyState(const Mumble::Data* m, ULONGLONG msSinceTickChange)
{
    if (!m) return GameState::Unknown;

    const Mumble::Context& ctx = m->Context;

    // Fresh-launch character select: MumbleLink has never been written.
    // GW2 leaves it zeroed until a character has been loaded into the world.
    if (m->UITick == 0)
        return GameState::CharacterSelect;

    // Post-login character select: MumbleLink data is left STALE at the last
    // in-world snapshot. The only reliable signal is that UITick stops
    // advancing (GW2 only ticks the UI/positional layer while a character is
    // actually in the world). If UITick hasn't changed in kTickFrozenThresholdMs,
    // we're at character select / loading screen / similar.
    if (msSinceTickChange > kTickFrozenThresholdMs)
        return GameState::CharacterSelect;

    // From here on, UITick is live → GW2 is actively running a world frame.

    if (ctx.MapType == Mumble::EMapType::CharacterCreation)
        return GameState::CharacterCreation;

    if (IsCutsceneMapId(ctx.MapID))
        return GameState::Cutscene;

    return GameState::Gameplay;
}

} // namespace ultrawide_fix
