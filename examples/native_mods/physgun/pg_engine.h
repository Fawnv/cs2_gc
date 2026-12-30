#pragma once

#include "native_mod_api.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace pg
{

struct Vec3
{
    float x{};
    float y{};
    float z{};
};

struct Angles
{
    float pitch{};
    float yaw{};
    float roll{};
};

struct PlayerView
{
    Vec3 feet{};
    Vec3 eye{};
    Angles angles{};
    void *pawn{};
    int controllerIndex{};
    int pawnIndex{};
};

struct Capabilities
{
    bool version_ok{};
    bool entity_lookup{};
    bool transform{};
    bool player_view{};
    bool freeze{};
    std::string reason;
};

// Minimal server.dll engine for the physgun: entity lookup, local-player view,
// transform writes and physics freeze, all gated on the pinned CS2 build
// (PatchVersion 1.42.0.2 / SourceRevision 11349698). Nothing is called unless the signatures match;
// on any other build the mod logs its reason and stays inert.
class Engine
{
public:
    bool Init(const CsforgeNativeHostV1 *host);
    bool RefreshProfile();
    bool Ready() const;
    const Capabilities &Caps() const { return m_caps; }
    std::string_view BuildLabel() const { return m_buildLabel; }

    void *Lookup(int index) const;
    // Start at index 0 and pass the returned index back to continue the walk.
    void *NextEntity(int &index) const;
    bool ValidEntity(void *entity) const;
    bool ReadEntityHandle(void *entity, uint32_t &handle) const;
    bool IsCurrentEntity(void *entity, uint32_t handle) const;
    bool ReadOrigin(void *entity, Vec3 &pos) const;

    bool ReadTransform(void *entity, Vec3 &pos, Angles &ang) const;
    bool WritePosition(void *entity, const Vec3 &pos) const;
    bool WriteAngles(void *entity, const Angles &ang) const;

    bool FindLocalPlayer(PlayerView &out) const;
    // Cheap re-read from a pawn found earlier; false when the pawn went away.
    bool RefreshPlayerView(PlayerView &view) const;
    uint16_t ActiveWeaponDefinition(const PlayerView &view) const;
    bool IsLivingPlayerPawn(void *entity) const;
    bool ReadPlayerBounds(void *entity, Vec3 &feet, float &height) const;
    bool MovePlayerPawn(void *entity, const Vec3 &pos) const;

    bool IsPhysicsProp(void *entity) const;
    bool HasPhysicsBody(void *entity) const;
    bool IsFrozen(void *entity) const;
    bool SetFrozen(void *entity, bool frozen) const;

    void Log(std::string_view text) const;

private:
    using SetPositionFn = void(__fastcall *)(void *, const Vec3 *);
    using SetAnglesFn = void(__fastcall *)(void *, const Angles *);
    using LookupFn = void *(__fastcall *)(void *, uint32_t);
    using MotionInputFn = void(__fastcall *)(void *);

    bool ReadBytes(uintptr_t address, void *out, size_t size) const;
    template<typename T>
    bool Read(uintptr_t address, T &out) const
    {
        return ReadBytes(address, &out, sizeof(T));
    }
    void *EntitySystem() const;
    void *SceneNode(void *entity) const;
    uintptr_t EntityIdentity(void *entity) const;
    const char *DesignerName(void *entity) const;
    Vec3 PlayerViewOffset(void *pawn) const;
    bool ReadMotionType(void *entity, uint8_t &type) const;

    const CsforgeNativeHostV1 *m_host{};
    uintptr_t m_serverBase{};
    uintptr_t m_serverSize{};
    uintptr_t m_lookupAddr{};
    uintptr_t m_setPosAddr{};
    uintptr_t m_setAngAddr{};
    uintptr_t m_enableMotionAddr{};
    uintptr_t m_disableMotionAddr{};
    uintptr_t m_getPhysicsBodyAddr{};
    uintptr_t m_entitySystemGlobal{};
    std::string m_gameDir;
    std::string m_buildLabel{ "unknown" };
    Capabilities m_caps;
    bool m_profileMismatch{};
    bool m_waitLogged{};
    bool m_readyLogged{};
};

} // namespace pg
