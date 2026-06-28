#include "state.h"
#include "rtapi/RTAPI.h"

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
        case GameState::LoadingScreen:     return "LoadingScreen";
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

GameState ClassifyState(const Mumble::Data* m,
                        ULONGLONG msSinceTickChange,
                        GameState prevState)
{
    if (!m) return GameState::Unknown;

    const Mumble::Context& ctx = m->Context;

    // Fresh-launch character select: MumbleLink has never been written.
    // GW2 leaves it zeroed until a character has been loaded into the world.
    if (m->UITick == 0)
        return GameState::CharacterSelect;

    // Post-login frozen-UITick branch: this state covers BOTH real
    // char-select (after logout) AND loading screens. We distinguish via
    // the camera-vs-avatar distance:
    //
    //   - During a loading screen, GW2 has prepositioned the camera at
    //     the destination while AvatarPosition is still frozen at the
    //     source. The two vectors are far apart (hundreds of continent
    //     units in our portal/teleport tests).
    //   - At real char-select (logout), MumbleLink stays frozen on the
    //     last in-world snapshot, where the camera was hugging the avatar.
    //     Distance stays ~5 units.
    //   - At cinematic cutscenes, distance is variable -- close-up shots
    //     are small (~17), but a panoramic shot mid-cutscene could spike
    //     past the threshold. To avoid flicker when that happens, the
    //     "settled-frozen" states below are STICKY: once we're in
    //     CharacterSelect / Cutscene / CharacterCreation, we don't
    //     re-evaluate the distance, we stay put until UITick resumes.
    //     The distance check only fires when transitioning INTO a
    //     frozen state from Gameplay / Unknown / LoadingScreen.
    if (msSinceTickChange > kTickFrozenThresholdMs)
    {
        if (prevState == GameState::CharacterSelect   ||
            prevState == GameState::Cutscene          ||
            prevState == GameState::CharacterCreation)
        {
            return prevState;
        }

        const float dx = m->CameraPosition.X - m->AvatarPosition.X;
        const float dy = m->CameraPosition.Y - m->AvatarPosition.Y;
        const float dz = m->CameraPosition.Z - m->AvatarPosition.Z;
        const float distSq = dx*dx + dy*dy + dz*dz;
        if (distSq > kLoadingCamDistanceSqThreshold)
            return GameState::LoadingScreen;
        return GameState::CharacterSelect;
    }

    // From here on, UITick is live → GW2 is actively running a world frame.

    if (ctx.MapType == Mumble::EMapType::CharacterCreation)
        return GameState::CharacterCreation;

    if (IsCutsceneMapId(ctx.MapID))
        return GameState::Cutscene;

    return GameState::Gameplay;
}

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

} // namespace ultrawide_fix
