#include "pg_engine.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

namespace pg
{
namespace
{

// Pinned CS2 build for the Physgun adapter.
constexpr uint32_t ExpectedRevision = 11349698;
constexpr const char *ExpectedPatch = "1.42.0.2";

constexpr uintptr_t RvaLookup = 0xc0d580;
constexpr uintptr_t RvaSetPosition = 0x3e7e40;
constexpr uintptr_t RvaSetAngles = 0x3e7c30;
constexpr uintptr_t RvaEntitySystemGlobal = 0x2175e98;
// CPhysicsProp's EnableMotion and DisableMotion map input callbacks.
constexpr uintptr_t RvaEnableMotion = 0xe6ed50;
constexpr uintptr_t RvaEnableMotionTeleport = 0xe6ed83;
constexpr uintptr_t RvaDisableMotion = 0xe8cda0;
constexpr uintptr_t RvaSetMotion = 0x3e3c10;
constexpr uintptr_t RvaGetPhysicsBody = 0x3edcf0;

constexpr uint8_t SignatureLookup[] = {
    0x4c, 0x8d, 0x49, 0x10, 0x81, 0xfa, 0xfe, 0x7f,
    0x00, 0x00, 0x77, 0x47, 0x8b, 0xca, 0xc1, 0xf9,
    0x09, 0x83, 0xf9, 0x3f, 0x77, 0x3d, 0x48, 0x63,
    0xc1, 0x4d, 0x8b, 0x04, 0xc1, 0x4d, 0x85, 0xc0,
};
constexpr uint8_t SignatureSetPosition[] = {
    0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83,
    0xec, 0x60, 0x48, 0x8b, 0x01, 0x48, 0x8b, 0xfa,
    0x48, 0x8b, 0xd9, 0xff, 0x90, 0xc0, 0x02, 0x00,
    0x00, 0x84, 0xc0, 0x0f, 0x85, 0xac, 0x00, 0x00,
    0x00, 0x48, 0x8b, 0x8b, 0x70, 0x02, 0x00, 0x00,
    0x48, 0x8b, 0xd7, 0xe8, 0x90, 0xb4, 0x83, 0x00,
};
constexpr uint8_t SignatureSetAngles[] = {
    0x40, 0x53, 0x48, 0x83, 0xec, 0x60, 0x48, 0x8b,
    0xd9, 0x48, 0x8b, 0x89, 0x70, 0x02, 0x00, 0x00,
    0xe8, 0x7b, 0xb2, 0x83, 0x00, 0x48, 0x8b, 0x43,
    0x10, 0x8b, 0x50, 0x30, 0xd1, 0xea, 0xf6, 0xc2,
    0x01, 0x0f, 0x84, 0x95, 0x00, 0x00, 0x00, 0x48,
    0x8b, 0x03, 0x48, 0x8b, 0xcb, 0x0f, 0xb6, 0x93,
};
constexpr uint8_t SignatureEnableMotion[] = {
    0x40, 0x53, 0x48, 0x83, 0xec, 0x40, 0x33, 0xd2,
    0x48, 0x8b, 0xd9, 0xe8, 0x90, 0xef, 0x57, 0xff,
    0x48, 0x85, 0xc0, 0x74, 0x53,
};
constexpr uint8_t SignatureDisableMotion[] = { 0x33, 0xd2, 0xe9, 0x69, 0x6e, 0x55, 0xff };
constexpr uint8_t SignatureEnableMotionTeleport[] = {
    0x48, 0x8b, 0x03, 0x4c, 0x8d, 0x44, 0x24, 0x20, 0x45, 0x33, 0xc9,
    0x48, 0x8d, 0x54, 0x24, 0x30, 0x48, 0x8b, 0xcb, 0xff, 0x90, 0x28, 0x05, 0, 0,
};
constexpr uint8_t SignatureGetPhysicsBody[] = {
    0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec,
    0x20, 0x48, 0x8b, 0xf9, 0x84, 0xd2, 0x74, 0x44,
};
constexpr uint8_t SignatureSetMotion[] = {
    0x40, 0x55, 0x41, 0x57, 0x48, 0x83, 0xec, 0x28,
    0x48, 0x8b, 0x41, 0x30, 0x48, 0x8b, 0xe9, 0x44,
    0x0f, 0xb6, 0xfa, 0x48, 0x8b, 0x48, 0x08, 0x48,
    0x8b, 0x01, 0xff, 0x50, 0x68,
};

// Schema offsets for the checked 1.42.0.2 server.dll.
constexpr uintptr_t OffEntityIdentity = 0x10;
constexpr uintptr_t OffIdentityHandle = 0x10;
constexpr uintptr_t OffIdentityDesignerName = 0x20;
constexpr uintptr_t OffGameSceneNode = 0x270;
constexpr uintptr_t OffHealth = 720;
constexpr uintptr_t OffSceneAbsOrigin = 0xc8;
constexpr uintptr_t OffSceneAbsAngles = 0xd4;
constexpr uintptr_t OffMoveType = 0x2f3;
constexpr uintptr_t OffActualMoveType = 0x2f5;
constexpr uintptr_t OffCollisionProperty = 0x5e8;
constexpr uintptr_t OffCollisionEnablePhysics = OffCollisionProperty + 0x5f;
constexpr uintptr_t OffControllerPawn = 1248;
constexpr uintptr_t OffPawnController = 3224;
constexpr uintptr_t OffPawnBot = 5376;
constexpr uintptr_t OffPawnViewAngles = 3016;
constexpr uintptr_t OffPawnEyeAngles = 5556;
constexpr uintptr_t OffModelViewOffset = 2072;
constexpr uintptr_t OffPawnWeaponServices = 0xb10;
constexpr uintptr_t OffActiveWeapon = 0x60;
constexpr uintptr_t OffWeaponDefinition = 0xa58 + 0x50 + 0x38;
// Chunk table accessed by the pinned lookup function (see SignatureLookup).
constexpr uintptr_t OffEntityChunks = 0x10;
constexpr int EntityChunkSize = 512;
constexpr uint32_t EntityIndexMask = 0x7fff;
constexpr int MaxEntityIndex = 0x7ffe;
constexpr uint8_t MoveTypeVPhysics = 6;
// Layout used by the checked native motion setter and its component update.
constexpr uintptr_t OffPhysicsComponent = 0x30;
constexpr uintptr_t OffPhysicsInterface = 0x08;
constexpr size_t PhysicsStateSlot = 0x68 / sizeof(void *);
constexpr size_t TeleportSlot = 0x528 / sizeof(void *);
constexpr uintptr_t OffPhysicsMotionType = 0x120 + 0x282;
constexpr uint8_t MotionDynamic = 1;
constexpr uint8_t MotionDisabled = 3;

bool ReadUtf8File(const std::string &path, std::string &out)
{
    FILE *file = nullptr;
    if (fopen_s(&file, path.c_str(), "rb") != 0 || !file)
    {
        return false;
    }
    fseek(file, 0, SEEK_END);
    const long length = ftell(file);
    fseek(file, 0, SEEK_SET);
    if (length < 0 || length > 1024 * 1024)
    {
        fclose(file);
        return false;
    }
    out.resize(static_cast<size_t>(length));
    const size_t read = length ? fread(out.data(), 1, static_cast<size_t>(length), file) : 0;
    fclose(file);
    out.resize(read);
    return true;
}

} // namespace

void Engine::Log(std::string_view text) const
{
    if (m_host && m_host->log)
    {
        const std::string copy{ text };
        m_host->log(m_host->context, 2, copy.c_str());
    }
}

// The game can invalidate an entity during a frame. Guard both its field
// reads and the engine calls that use it (no C++ unwinding inside SEH).
bool SafeCallLookup(void *(__fastcall *fn)(void *, uint32_t), void *system, uint32_t index,
    void **out)
{
    __try
    {
        *out = fn(system, index);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool SafeCallSetPosition(void (__fastcall *fn)(void *, const Vec3 *), void *entity, const Vec3 *pos)
{
    __try
    {
        fn(entity, pos);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool SafeCallSetAngles(void (__fastcall *fn)(void *, const Angles *), void *entity, const Angles *ang)
{
    __try
    {
        fn(entity, ang);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool SafeClassEquals(const char *name, const char *expected)
{
    __try
    {
        return std::strcmp(name, expected) == 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool Engine::ReadBytes(uintptr_t address, void *out, size_t size) const
{
    __try
    {
        std::memcpy(out, reinterpret_cast<const void *>(address), size);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool SafeCallMotionInput(void (__fastcall *fn)(void *), void *entity)
{
    __try
    {
        fn(entity);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool SafeTeleport(void *entity, const Vec3 &position, const Angles *angles)
{
    using TeleportFn = void(__fastcall *)(void *, const Vec3 *, const Angles *, const Vec3 *);
    __try
    {
        const auto vtable = *static_cast<TeleportFn **>(entity);
        const Vec3 velocity{};
        vtable[TeleportSlot](entity, &position, angles, &velocity);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

void *Engine::EntitySystem() const
{
    void *system = nullptr;
    return Read(m_entitySystemGlobal, system) ? system : nullptr;
}

bool Engine::Init(const CsforgeNativeHostV1 *host)
{
    m_host = host;
    m_caps = {};
    m_profileMismatch = false;
    m_waitLogged = false;
    m_readyLogged = false;
    if (!host || !host->get_game_path)
    {
        m_caps.reason = "native host paths are unavailable";
        Log("Physgun disabled: " + m_caps.reason);
        return false;
    }
    char path[1024]{};
    const size_t needed = host->get_game_path(host->context, path, sizeof(path));
    if (needed == 0 || needed > sizeof(path))
    {
        m_caps.reason = "game path is too long or empty";
        Log("Physgun disabled: " + m_caps.reason);
        return false;
    }
    m_gameDir = path;

    // steam.inf gate: refuse to run on any build the signatures were not checked on.
    std::string manifest;
    if (!ReadUtf8File(m_gameDir + "\\steam.inf", manifest))
    {
        m_caps.reason = "steam.inf is not readable from the game directory";
        Log("Physgun disabled: " + m_caps.reason);
        return false;
    }
    bool patch = false;
    bool revision = false;
    std::string patchValue;
    size_t start = 0;
    while (start <= manifest.size())
    {
        size_t end = manifest.find_first_of("\r\n", start);
        if (end == std::string::npos)
        {
            end = manifest.size();
        }
        const std::string_view line{ manifest.data() + start, end - start };
        if (line.starts_with("PatchVersion="))
        {
            patchValue.assign(line.substr(13));
            patch = patchValue == ExpectedPatch;
        }
        else if (line.starts_with("SourceRevision="))
        {
            uint32_t parsed{};
            const std::string_view value = line.substr(15);
            auto [ptr, ec] = std::from_chars(value.data(), value.data() + value.size(), parsed);
            revision = ec == std::errc{} && ptr == value.data() + value.size() && parsed == ExpectedRevision;
        }
        if (end == manifest.size())
        {
            break;
        }
        start = end + 1;
    }
    m_buildLabel = patchValue.empty() ? "unknown" : patchValue;
    if (!patch || !revision)
    {
        m_caps.reason = "unsupported CS2 build (expected PatchVersion 1.42.0.2 / SourceRevision 11349698)";
        Log("Physgun disabled: " + m_caps.reason);
        return false;
    }
    m_caps.version_ok = true;
    RefreshProfile();
    return true;
}

bool Engine::RefreshProfile()
{
    if (!m_caps.version_ok || m_caps.entity_lookup || m_profileMismatch)
    {
        return m_caps.entity_lookup;
    }
    HMODULE module = GetModuleHandleW(L"server.dll");
    if (!module)
    {
        if (!m_waitLogged)
        {
            m_waitLogged = true;
            Log("Physgun: waiting for server.dll to load");
        }
        return false;
    }

    auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(module);
    auto *nt = dos->e_magic == IMAGE_DOS_SIGNATURE
        ? reinterpret_cast<const IMAGE_NT_HEADERS64 *>(reinterpret_cast<const uint8_t *>(module) + dos->e_lfanew)
        : nullptr;
    if (!nt || nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
    {
        m_caps.reason = "server.dll is not a valid PE64 module";
        m_profileMismatch = true;
        Log("Physgun disabled: " + m_caps.reason);
        return false;
    }
    m_serverBase = reinterpret_cast<uintptr_t>(module);
    m_serverSize = nt->OptionalHeader.SizeOfImage;

    struct Check
    {
        const char *name;
        uintptr_t rva;
        const uint8_t *bytes;
        size_t length;
        uintptr_t *address;
    };
    const Check checks[] = {
        { "entity lookup", RvaLookup, SignatureLookup, sizeof(SignatureLookup), &m_lookupAddr },
        { "set position", RvaSetPosition, SignatureSetPosition, sizeof(SignatureSetPosition), &m_setPosAddr },
        { "set angles", RvaSetAngles, SignatureSetAngles, sizeof(SignatureSetAngles), &m_setAngAddr },
        { "enable prop motion", RvaEnableMotion, SignatureEnableMotion, sizeof(SignatureEnableMotion), &m_enableMotionAddr },
        { "prop teleport call", RvaEnableMotionTeleport, SignatureEnableMotionTeleport, sizeof(SignatureEnableMotionTeleport), nullptr },
        { "disable prop motion", RvaDisableMotion, SignatureDisableMotion, sizeof(SignatureDisableMotion), &m_disableMotionAddr },
        { "get physics body", RvaGetPhysicsBody, SignatureGetPhysicsBody, sizeof(SignatureGetPhysicsBody), &m_getPhysicsBodyAddr },
        { "physics component motion", RvaSetMotion, SignatureSetMotion, sizeof(SignatureSetMotion), nullptr },
    };
    bool ok = true;
    for (const Check &check : checks)
    {
        if (check.rva + check.length > m_serverSize
            || std::memcmp(reinterpret_cast<const void *>(m_serverBase + check.rva),
                check.bytes, check.length) != 0)
        {
            m_caps.reason = std::string{ "server.dll signature mismatch: " } + check.name;
            ok = false;
        }
        else if (check.address)
        {
            *check.address = m_serverBase + check.rva;
        }
    }
    if (!ok)
    {
        m_profileMismatch = true;
        Log("Physgun disabled: " + m_caps.reason);
        return false;
    }
    m_entitySystemGlobal = m_serverBase + RvaEntitySystemGlobal;
    m_caps.entity_lookup = true;
    m_caps.transform = true;
    m_caps.player_view = true;
    m_caps.freeze = true;
    if (!m_readyLogged)
    {
        m_readyLogged = true;
        Log("Physgun ready for CS2 " + m_buildLabel + " (press P to enable)");
    }
    return true;
}

bool Engine::Ready() const
{
    return m_caps.version_ok && m_caps.entity_lookup && m_caps.transform && m_caps.player_view && m_caps.freeze;
}

void *Engine::Lookup(int index) const
{
    if (!m_caps.entity_lookup || index <= 0 || index > MaxEntityIndex)
    {
        return nullptr;
    }
    void *system = EntitySystem();
    if (!system)
    {
        return nullptr;
    }
    auto lookup = reinterpret_cast<LookupFn>(m_lookupAddr);
    void *entity = nullptr;
    return SafeCallLookup(lookup, system, static_cast<uint32_t>(index), &entity) ? entity : nullptr;
}

void *Engine::NextEntity(int &index) const
{
    void *system = m_caps.entity_lookup ? EntitySystem() : nullptr;
    if (!system)
    {
        return nullptr;
    }
    const auto table = reinterpret_cast<uintptr_t>(system) + OffEntityChunks;
    const auto lookup = reinterpret_cast<LookupFn>(m_lookupAddr);
    for (++index; index <= MaxEntityIndex; ++index)
    {
        if (index == 1 || index % EntityChunkSize == 0)
        {
            const auto chunkIndex = static_cast<uintptr_t>(index / EntityChunkSize);
            void *chunk = nullptr;
            if (!Read(table + chunkIndex * sizeof(chunk), chunk))
            {
                return nullptr;
            }
            if (!chunk)
            {
                index = (index / EntityChunkSize + 1) * EntityChunkSize - 1;
                continue;
            }
        }
        void *entity = nullptr;
        if (!SafeCallLookup(lookup, system, static_cast<uint32_t>(index), &entity))
        {
            return nullptr;
        }
        if (entity)
        {
            return entity;
        }
    }
    return nullptr;
}

void *Engine::SceneNode(void *entity) const
{
    if (!m_caps.entity_lookup || !entity
        || (reinterpret_cast<uintptr_t>(entity) & 0x7) != 0)
    {
        return nullptr;
    }
    void *scene = nullptr;
    void *vtable = nullptr;
    const auto base = reinterpret_cast<uintptr_t>(entity);
    return Read(base, vtable) && vtable && Read(base + OffGameSceneNode, scene)
        && (reinterpret_cast<uintptr_t>(scene) & 0x7) == 0
        ? scene : nullptr;
}

bool Engine::ValidEntity(void *entity) const
{
    return SceneNode(entity) != nullptr;
}

uintptr_t Engine::EntityIdentity(void *entity) const
{
    const auto base = reinterpret_cast<uintptr_t>(entity);
    uintptr_t identity{};
    void *owner = nullptr;
    return Read(base + OffEntityIdentity, identity) && identity && Read(identity, owner) && owner == entity
        ? identity : 0;
}

const char *Engine::DesignerName(void *entity) const
{
    const auto identity = EntityIdentity(entity);
    const char *name = nullptr;
    return identity && Read(identity + OffIdentityDesignerName, name) ? name : nullptr;
}

bool Engine::ReadEntityHandle(void *entity, uint32_t &handle) const
{
    const auto identity = ValidEntity(entity) ? EntityIdentity(entity) : 0;
    return identity && Read(identity + OffIdentityHandle, handle) && (handle & EntityIndexMask) != EntityIndexMask;
}

bool Engine::IsCurrentEntity(void *entity, uint32_t handle) const
{
    const int index = static_cast<int>(handle & EntityIndexMask);
    uint32_t current{};
    return entity && Lookup(index) == entity && ReadEntityHandle(entity, current) && current == handle;
}

bool Engine::ReadOrigin(void *entity, Vec3 &pos) const
{
    const auto scene = reinterpret_cast<uintptr_t>(SceneNode(entity));
    return scene && Read(scene + OffSceneAbsOrigin, pos);
}

bool Engine::ReadTransform(void *entity, Vec3 &pos, Angles &ang) const
{
    const auto sceneBase = reinterpret_cast<uintptr_t>(SceneNode(entity));
    return sceneBase && Read(sceneBase + OffSceneAbsOrigin, pos)
        && Read(sceneBase + OffSceneAbsAngles, ang);
}

bool Engine::WritePosition(void *entity, const Vec3 &pos) const
{
    if (!m_caps.transform || !ValidEntity(entity))
    {
        return false;
    }
    auto setPosition = reinterpret_cast<SetPositionFn>(m_setPosAddr);
    return SafeCallSetPosition(setPosition, entity, &pos);
}

bool Engine::WriteAngles(void *entity, const Angles &ang) const
{
    if (!m_caps.transform || !ValidEntity(entity))
    {
        return false;
    }
    auto setAngles = reinterpret_cast<SetAnglesFn>(m_setAngAddr);
    return SafeCallSetAngles(setAngles, entity, &ang);
}

bool Engine::IsLivingPlayerPawn(void *entity) const
{
    if (!m_caps.player_view || !ValidEntity(entity))
    {
        return false;
    }
    const char *name = DesignerName(entity);
    int health{};
    return name && SafeClassEquals(name, "player")
        && Read(reinterpret_cast<uintptr_t>(entity) + OffHealth, health) && health > 0;
}

Vec3 Engine::PlayerViewOffset(void *pawn) const
{
    Vec3 offset{};
    if (!Read(reinterpret_cast<uintptr_t>(pawn) + OffModelViewOffset, offset)
        || !std::isfinite(offset.z) || offset.z < 1.0f || offset.z > 80.0f
        || !std::isfinite(offset.x) || !std::isfinite(offset.y))
    {
        return { 0.0f, 0.0f, 64.0f };
    }
    return offset;
}

bool Engine::ReadPlayerBounds(void *entity, Vec3 &feet, float &height) const
{
    if (!IsLivingPlayerPawn(entity) || !ReadOrigin(entity, feet))
    {
        return false;
    }
    height = PlayerViewOffset(entity).z + 8.0f;
    return true;
}

bool Engine::MovePlayerPawn(void *entity, const Vec3 &pos) const
{
    return m_caps.transform && IsLivingPlayerPawn(entity)
        && std::isfinite(pos.x) && std::isfinite(pos.y) && std::isfinite(pos.z)
        && SafeTeleport(entity, pos, nullptr);
}

bool Engine::RefreshPlayerView(PlayerView &view) const
{
    if (!view.pawn || Lookup(view.pawnIndex) != view.pawn || !IsLivingPlayerPawn(view.pawn))
    {
        return false;
    }
    const auto pawnBase = reinterpret_cast<uintptr_t>(view.pawn);
    Vec3 feet{};
    Angles angles{};
    if (!ReadTransform(view.pawn, feet, angles))
    {
        return false;
    }
    const auto applyViewAngles = [&](uintptr_t offset)
    {
        Angles candidate{};
        if (!Read(pawnBase + offset, candidate))
        {
            return false;
        }
        const bool finite = std::isfinite(candidate.pitch)
            && std::isfinite(candidate.yaw) && std::isfinite(candidate.roll);
        const bool nonZero = std::fabs(candidate.pitch) > 0.0001f
            || std::fabs(candidate.yaw) > 0.0001f;
        if (!finite || !nonZero)
        {
            return false;
        }
        angles = candidate;
        return true;
    };
    if (!applyViewAngles(OffPawnViewAngles))
    {
        applyViewAngles(OffPawnEyeAngles);
    }
    const Vec3 viewOffset = PlayerViewOffset(view.pawn);
    view.feet = feet;
    view.angles = angles;
    view.eye = { feet.x + viewOffset.x, feet.y + viewOffset.y, feet.z + viewOffset.z };
    return true;
}

bool Engine::FindLocalPlayer(PlayerView &out) const
{
    if (!m_caps.player_view)
    {
        return false;
    }
    int index = 0;
    while (void *controller = NextEntity(index))
    {
        const char *name = DesignerName(controller);
        if (!name || !SafeClassEquals(name, "cs_player_controller"))
        {
            continue;
        }
        const auto base = reinterpret_cast<uintptr_t>(controller);
        uint32_t pawnHandle{};
        if (!Read(base + OffControllerPawn, pawnHandle) || pawnHandle == 0
            || (pawnHandle & 0xffff) == 0xffff)
        {
            continue;
        }
        const uint32_t pawnIndex = pawnHandle & 0x7fffu;
        if (pawnIndex == 0)
        {
            continue;
        }
        void *pawn = Lookup(static_cast<int>(pawnIndex));
        if (!IsLivingPlayerPawn(pawn))
        {
            continue;
        }
        const auto pawnBase = reinterpret_cast<uintptr_t>(pawn);
        uint32_t controllerHandle{};
        if (!Read(pawnBase + OffPawnController, controllerHandle)
            || (controllerHandle & 0x7fffu) != static_cast<uint32_t>(index))
        {
            continue;
        }
        void *bot = nullptr;
        if (!Read(pawnBase + OffPawnBot, bot) || bot != nullptr)
        {
            continue;
        }
        PlayerView view;
        view.pawn = pawn;
        view.controllerIndex = index;
        view.pawnIndex = static_cast<int>(pawnIndex);
        if (!RefreshPlayerView(view))
        {
            continue;
        }
        out = view;
        return true;
    }
    return false;
}

uint16_t Engine::ActiveWeaponDefinition(const PlayerView &view) const
{
    if (!view.pawn || Lookup(view.pawnIndex) != view.pawn)
    {
        return 0;
    }
    uintptr_t services{};
    uint32_t handle{};
    if (!Read(reinterpret_cast<uintptr_t>(view.pawn) + OffPawnWeaponServices, services) || !services
        || !Read(services + OffActiveWeapon, handle))
    {
        return 0;
    }
    void *weapon = Lookup(static_cast<int>(handle & EntityIndexMask));
    uint32_t current{};
    uint16_t def{};
    return ReadEntityHandle(weapon, current) && current == handle
        && Read(reinterpret_cast<uintptr_t>(weapon) + OffWeaponDefinition, def) ? def : 0;
}

bool Engine::IsPhysicsProp(void *entity) const
{
    if (!m_caps.freeze || !ValidEntity(entity))
    {
        return false;
    }
    const auto base = reinterpret_cast<uintptr_t>(entity);
    uint8_t enablePhysics{};
    uint8_t moveType{};
    uint8_t actualMoveType{};
    const bool usesPhysics = (Read(base + OffCollisionEnablePhysics, enablePhysics) && enablePhysics == 1)
        || (Read(base + OffMoveType, moveType) && moveType == MoveTypeVPhysics
            && Read(base + OffActualMoveType, actualMoveType) && actualMoveType == MoveTypeVPhysics);
    if (!usesPhysics)
    {
        return false;
    }
    // Physics collision is also enabled on some map mechanisms (e.g. func_button).
    const char *name = DesignerName(entity);
    return name
        && (SafeClassEquals(name, "prop_physics") || SafeClassEquals(name, "prop_physics_multiplayer")
            || SafeClassEquals(name, "prop_physics_override"));
}

bool Engine::IsFrozen(void *entity) const
{
    uint8_t type{};
    return ReadMotionType(entity, type) && type == MotionDisabled;
}

bool Engine::HasPhysicsBody(void *entity) const
{
    if (!m_caps.freeze || !m_getPhysicsBodyAddr || !ValidEntity(entity))
    {
        return false;
    }
    using GetPhysicsBodyFn = void *(__fastcall *)(void *, bool);
    __try
    {
        // Same lookup and argument used by the engine's EnableMotion input.
        return reinterpret_cast<GetPhysicsBodyFn>(m_getPhysicsBodyAddr)(entity, false) != nullptr;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool Engine::ReadMotionType(void *entity, uint8_t &type) const
{
    if (!m_caps.freeze || !ValidEntity(entity))
    {
        return false;
    }
    uintptr_t component{};
    uintptr_t physicsInterface{};
    uintptr_t vtable{};
    uintptr_t method{};
    if (!Read(reinterpret_cast<uintptr_t>(entity) + OffPhysicsComponent, component) || !component
        || !Read(component + OffPhysicsInterface, physicsInterface) || !physicsInterface
        || !Read(physicsInterface, vtable) || !vtable
        || !Read(vtable + PhysicsStateSlot * sizeof(void *), method) || !method)
    {
        return false;
    }
    using GetPhysicsStateFn = uintptr_t(__fastcall *)(void *);
    __try
    {
        const auto state = reinterpret_cast<GetPhysicsStateFn>(method)(reinterpret_cast<void *>(physicsInterface));
        return state && Read(state + OffPhysicsMotionType, type);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool Engine::SetFrozen(void *entity, bool frozen) const
{
    uint8_t type{};
    if (!HasPhysicsBody(entity) || !ReadMotionType(entity, type))
    {
        return false;
    }
    const uint8_t desired = frozen ? MotionDisabled : MotionDynamic;
    if (type == desired)
    {
        return true;
    }
    Vec3 releasePosition{};
    Angles releaseAngles{};
    if (!frozen && !ReadTransform(entity, releasePosition, releaseAngles))
    {
        return false;
    }
    const auto input = reinterpret_cast<MotionInputFn>(frozen ? m_disableMotionAddr : m_enableMotionAddr);
    if (!input || !SafeCallMotionInput(input, entity) || !ReadMotionType(entity, type) || type != desired)
    {
        return false;
    }
    // The disabled body can still have its old transform. Move the now-dynamic
    // body to the pose that was visible immediately before release.
    return frozen || SafeTeleport(entity, releasePosition, &releaseAngles);
}

} // namespace pg
