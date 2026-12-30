// CSForge native mod: GMod-style physgun for local CS2.
//
// Why native and not a Panorama/CSForge-only mod: Panorama JS cannot see the
// local player's eye/angles, cannot trace what is under the crosshair and
// cannot move an existing entity every tick. Its only entity tool is the
// fire-and-forget ent_create console command, which returns no handle. The
// native layer (this DLL) owns the server.dll entity lookup, transform and
// physics freeze; the companion Panorama mod (examples/mods/physgun) is a
// thin HUD status label over the bridge methods below.
//
// Controls (polled here on the game thread, GetAsyncKeyState):
//   Equip the Physgun to enable it; P toggles it in legacy mode.
//   LMB hold     grab the prop, bot or player under the crosshair
//   RMB tap      while holding: freeze the prop in place and let go
//                while idle: freeze/unfreeze the prop under the crosshair
//   Wheel / PgUp/PgDn  while holding: push/pull the prop (hold distance)
//   R + mouse    while holding a prop: rotate it around the grab point
//
// Local/offline only: every write goes through the local server.dll of the
// pinned build (see pg_engine.cpp); on any other build the mod stays inert.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "native_mod_api.h"
#include "pg_engine.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

namespace
{

HMODULE g_module{};
pg::Engine g_engine;
bool g_enabled{};
uint16_t g_itemDefinition{};
bool g_held{};
bool g_heldPlayer{};
void *g_heldEntity{};
int g_heldIndex{};
uint32_t g_heldHandle{};
int g_heldTicks{};
int g_lastTargetIndex{};
pg::Vec3 g_grabOffset{};
pg::Angles g_heldAngles{};
float g_holdDistance{ 160.0f };
pg::PlayerView g_player{};
bool g_havePlayer{};
int g_playerRescanCooldown{};
bool g_prevLmb{};
bool g_prevRmb{};
bool g_prevToggleKey{};
uint64_t g_tickCounter{};
uint64_t g_grabTick{};
bool g_graceLogged{};
bool g_hookTried{};
bool g_hookLoggedFailure{};
HHOOK g_mouseHook{};

std::atomic<int> g_wheelDelta{};

constexpr float MinHoldDistance = 48.0f;
constexpr float MaxHoldDistance = 600.0f;
constexpr float MaxGrabDistance = 600.0f;
constexpr float DegreesToRadians = 3.14159265358979323846f / 180.0f;

// SDL3 is already loaded by CS2. Use its event filter to capture relative
// motion before the game receives it, and forward the remaining events.
union SdlEvent;
struct SdlWindow;
using SdlEventFilter = bool (*)(void *, SdlEvent *);
using SdlGetEventFilter = bool (*)(SdlEventFilter *, void **);
using SdlSetEventFilter = void (*)(SdlEventFilter, void *);
using SdlGetMouseFocus = SdlWindow *(*)();
using SdlGetWindowId = uint32_t (*)(SdlWindow *);
using SdlGetRelativeMode = bool (*)(SdlWindow *);

struct SdlMouseMotion
{
    uint32_t type;
    uint32_t reserved;
    uint64_t timestamp;
    uint32_t windowId;
    uint32_t mouseId;
    uint32_t buttons;
    float x;
    float y;
    float dx;
    float dy;
};
static_assert(offsetof(SdlMouseMotion, dx) == 36 && offsetof(SdlMouseMotion, dy) == 40);

SdlGetEventFilter g_getEventFilter{};
SdlSetEventFilter g_setEventFilter{};
SdlGetMouseFocus g_getMouseFocus{};
SdlGetWindowId g_getWindowId{};
SdlGetRelativeMode g_getRelativeMode{};
SdlEventFilter g_previousEventFilter{};
void *g_previousEventData{};
std::atomic<uint32_t> g_rotationWindow{};
std::atomic<float> g_mouseDx{};
std::atomic<float> g_mouseDy{};
pg::Angles g_rotationView{};
bool g_rotationUnavailableLogged{};

bool CaptureMouseMotion(void *, SdlEvent *event)
{
    constexpr uint32_t MouseMotion = 0x400;
    const uint32_t window = g_rotationWindow.load(std::memory_order_relaxed);
    uint32_t type{};
    std::memcpy(&type, event, sizeof(type));
    if (window && type == MouseMotion)
    {
        SdlMouseMotion motion{};
        std::memcpy(&motion, event, sizeof(motion));
        if (motion.windowId == window)
        {
            if (std::isfinite(motion.dx) && std::isfinite(motion.dy))
            {
                g_mouseDx.fetch_add(motion.dx, std::memory_order_relaxed);
                g_mouseDy.fetch_add(motion.dy, std::memory_order_relaxed);
            }
            return false;
        }
    }
    return !g_previousEventFilter || g_previousEventFilter(g_previousEventData, event);
}

uint32_t RotationWindow()
{
    if (!g_getRelativeMode)
    {
        HMODULE sdl = GetModuleHandleW(L"SDL3.dll");
        if (sdl)
        {
            g_getEventFilter = reinterpret_cast<SdlGetEventFilter>(GetProcAddress(sdl, "SDL_GetEventFilter"));
            g_setEventFilter = reinterpret_cast<SdlSetEventFilter>(GetProcAddress(sdl, "SDL_SetEventFilter"));
            g_getMouseFocus = reinterpret_cast<SdlGetMouseFocus>(GetProcAddress(sdl, "SDL_GetMouseFocus"));
            g_getWindowId = reinterpret_cast<SdlGetWindowId>(GetProcAddress(sdl, "SDL_GetWindowID"));
            g_getRelativeMode = reinterpret_cast<SdlGetRelativeMode>(GetProcAddress(sdl, "SDL_GetWindowRelativeMouseMode"));
        }
    }
    if (!g_getEventFilter || !g_setEventFilter || !g_getMouseFocus || !g_getWindowId || !g_getRelativeMode)
    {
        if (!g_rotationUnavailableLogged)
        {
            g_rotationUnavailableLogged = true;
            g_engine.Log("Physgun: SDL3 mouse rotation unavailable");
        }
        return 0;
    }
    SdlWindow *window = g_getMouseFocus();
    return window && g_getRelativeMode(window) ? g_getWindowId(window) : 0;
}

void StartRotation(uint32_t window, const pg::Angles &view)
{
    g_previousEventFilter = nullptr;
    g_previousEventData = nullptr;
    g_getEventFilter(&g_previousEventFilter, &g_previousEventData);
    g_mouseDx.store(0.0f, std::memory_order_relaxed);
    g_mouseDy.store(0.0f, std::memory_order_relaxed);
    g_rotationView = view;
    g_rotationWindow.store(window, std::memory_order_relaxed);
    g_setEventFilter(&CaptureMouseMotion, nullptr);
}

void StopRotation()
{
    if (!g_rotationWindow.exchange(0, std::memory_order_relaxed))
    {
        return;
    }
    SdlEventFilter filter{};
    void *data{};
    if (g_getEventFilter(&filter, &data) && filter == &CaptureMouseMotion)
    {
        g_setEventFilter(g_previousEventFilter, g_previousEventData);
    }
}

LRESULT CALLBACK MouseHookProc(int nCode, WPARAM wParam, LPARAM lParam)
{
    if (nCode == HC_ACTION && wParam == WM_MOUSEWHEEL)
    {
        const auto *hook = reinterpret_cast<const MSLLHOOKSTRUCT *>(lParam);
        g_wheelDelta.fetch_add(GET_WHEEL_DELTA_WPARAM(hook->mouseData), std::memory_order_relaxed);
    }
    return CallNextHookEx(g_mouseHook, nCode, wParam, lParam);
}

void EnsureWheelHook()
{
    if (g_hookTried)
    {
        return;
    }
    g_hookTried = true;
    g_mouseHook = SetWindowsHookExW(WH_MOUSE_LL, &MouseHookProc, g_module, 0);
    if (!g_mouseHook && !g_hookLoggedFailure)
    {
        g_hookLoggedFailure = true;
        g_engine.Log("Physgun: mouse wheel hook unavailable, use PgUp/PgDn for hold distance");
    }
}

bool KeyDown(int virtualKey)
{
    return (GetAsyncKeyState(virtualKey) & 0x8000) != 0;
}

pg::Vec3 ForwardFromAngles(const pg::Angles &angles)
{
    const float pitch = angles.pitch * DegreesToRadians;
    const float yaw = angles.yaw * DegreesToRadians;
    const float cp = std::cos(pitch);
    return { cp * std::cos(yaw), cp * std::sin(yaw), -std::sin(pitch) };
}

float Length(const pg::Vec3 &v)
{
    return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
}

float Dot(const pg::Vec3 &a, const pg::Vec3 &b)
{
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

void DropHeld(bool freezeInPlace)
{
    StopRotation();
    if (!g_held)
    {
        return;
    }
    const char *result = g_heldPlayer ? "player released" : "frozen in place";
    if (!g_heldPlayer && !freezeInPlace)
    {
        if (!g_engine.IsCurrentEntity(g_heldEntity, g_heldHandle))
        {
            result = "entity gone";
        }
        else
        {
            result = g_engine.SetFrozen(g_heldEntity, false) ? "physics restored" : "could not enable motion";
        }
    }
    g_engine.Log("Physgun: dropped entity " + std::to_string(g_heldIndex) + " (" + result + ")");
    g_held = false;
    g_heldPlayer = false;
    g_heldEntity = nullptr;
    g_heldIndex = 0;
    g_heldHandle = 0;
    g_heldTicks = 0;
}

struct PickStats
{
    double scanMs{};
    int scanned{};
    int physicsProps{};
    int playerPawns{};
    int inRange{};
    // Closest physics prop to the ray overall (even when rejected), so a
    // failed grab log shows whether classification, range or threshold lost.
    int nearestIndex{};
    float nearestOff{ -1.0f };
    float nearestT{};
};

struct Target
{
    void *entity{};
    int index{};
    float distance{};
    bool player{};
};

std::string FormatVec(const pg::Vec3 &v)
{
    char buffer[96];
    std::snprintf(buffer, sizeof(buffer), "(%.1f, %.1f, %.1f)", v.x, v.y, v.z);
    return buffer;
}

// Intersect the ray with a standing or crouching pawn's approximate bounds.
bool RayHitsPawn(const pg::Vec3 &eye, const pg::Vec3 &forward, const pg::Vec3 &feet, float height, float &distance)
{
    constexpr float HalfWidth = 16.0f;
    const float start[] = { eye.x, eye.y, eye.z };
    const float direction[] = { forward.x, forward.y, forward.z };
    const float low[] = { feet.x - HalfWidth, feet.y - HalfWidth, feet.z };
    const float high[] = { feet.x + HalfWidth, feet.y + HalfWidth, feet.z + height };
    float enter = 1.0f;
    float exit = MaxGrabDistance;
    for (int axis = 0; axis < 3; ++axis)
    {
        if (std::fabs(direction[axis]) < 0.0001f)
        {
            if (start[axis] < low[axis] || start[axis] > high[axis])
            {
                return false;
            }
            continue;
        }
        const float a = (low[axis] - start[axis]) / direction[axis];
        const float b = (high[axis] - start[axis]) / direction[axis];
        enter = std::max(enter, std::min(a, b));
        exit = std::min(exit, std::max(a, b));
        if (enter > exit)
        {
            return false;
        }
    }
    distance = enter;
    return true;
}

Target PickTarget(const pg::PlayerView &player, bool includePlayers, PickStats &stats)
{
    const auto started = std::chrono::steady_clock::now();
    const pg::Vec3 forward = ForwardFromAngles(player.angles);
    float bestScore = 0.0f;
    Target prop{};
    Target pawn{};
    float propOffDistance{};
    int index = 0;
    while (void *entity = g_engine.NextEntity(index))
    {
        if (index == player.pawnIndex || index == player.controllerIndex)
        {
            continue;
        }
        ++stats.scanned;
        pg::Vec3 origin{};
        float height{};
        if (includePlayers && g_engine.ReadPlayerBounds(entity, origin, height))
        {
            ++stats.playerPawns;
            float distance{};
            if (RayHitsPawn(player.eye, forward, origin, height, distance) && (!pawn.entity || distance < pawn.distance))
            {
                pawn = { entity, index, distance, true };
            }
            continue;
        }
        if (!g_engine.IsPhysicsProp(entity))
        {
            continue;
        }
        ++stats.physicsProps;
        if (!g_engine.ReadOrigin(entity, origin))
        {
            continue;
        }
        const pg::Vec3 rel{ origin.x - player.eye.x, origin.y - player.eye.y, origin.z - player.eye.z };
        const float distance = Length(rel);
        if (!(distance > 1.0f) || distance > MaxGrabDistance)
        {
            continue;
        }
        const float t = Dot(rel, forward);
        if (t < 24.0f)
        {
            continue;
        }
        const pg::Vec3 closest{
            player.eye.x + forward.x * t,
            player.eye.y + forward.y * t,
            player.eye.z + forward.z * t,
        };
        const pg::Vec3 off{ origin.x - closest.x, origin.y - closest.y, origin.z - closest.z };
        const float offDistance = Length(off);
        ++stats.inRange;
        if (stats.nearestOff < 0.0f || offDistance < stats.nearestOff)
        {
            stats.nearestOff = offDistance;
            stats.nearestT = t;
            stats.nearestIndex = index;
        }
        const float threshold = std::min(160.0f, 96.0f + t * 0.05f);
        if (offDistance > threshold)
        {
            continue;
        }
        const float score = offDistance - t * 0.01f;
        if (!prop.entity || score < bestScore)
        {
            if (!g_engine.HasPhysicsBody(entity))
            {
                continue;
            }
            bestScore = score;
            prop = { entity, index, t, false };
            propOffDistance = offDistance;
        }
    }
    stats.scanMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    // A pawn directly under the crosshair outranks a prop picked by the
    // wider cone, unless the prop is close to the ray and in front of it.
    return pawn.entity && (!prop.entity || pawn.distance <= prop.distance || propOffDistance > 24.0f)
        ? pawn : prop;
}

bool RefreshPlayer()
{
    if (g_havePlayer && g_engine.RefreshPlayerView(g_player))
    {
        return true;
    }
    g_havePlayer = false;
    if (g_playerRescanCooldown > 0)
    {
        --g_playerRescanCooldown;
        return false;
    }
    g_playerRescanCooldown = 30;
    pg::PlayerView fresh{};
    if (!g_engine.FindLocalPlayer(fresh))
    {
        return false;
    }
    g_player = fresh;
    g_havePlayer = true;
    return true;
}

void LogPick(const char *what, const PickStats &stats, const Target &target)
{
    char buffer[512];
    std::snprintf(buffer, sizeof(buffer),
        "Physgun: %s found=%d index=%d t=%.1f | scan=%.3f ms entities=%d physics=%d players=%d inRange=%d nearest=#%d off=%.1f t=%.1f | eye=%s angles=(%.1f, %.1f)",
        what, target.entity ? 1 : 0, target.index, target.distance, stats.scanMs, stats.scanned,
        stats.physicsProps, stats.playerPawns, stats.inRange,
        stats.nearestIndex, stats.nearestOff, stats.nearestT,
        FormatVec(g_player.eye).c_str(), g_player.angles.pitch, g_player.angles.yaw);
    g_engine.Log(buffer);
}

void DoGrab()
{
    if (!g_engine.Ready() || !g_enabled || g_held)
    {
        return;
    }
    if (!RefreshPlayer())
    {
        g_engine.Log("Physgun: grab failed, no local player view");
        return;
    }
    PickStats stats{};
    const Target target = PickTarget(g_player, true, stats);
    LogPick("grab", stats, target);
    if (!target.entity)
    {
        g_lastTargetIndex = 0;
        return;
    }
    uint32_t handle{};
    pg::Vec3 origin{};
    pg::Angles angles{};
    if (!g_engine.ReadEntityHandle(target.entity, handle) || !g_engine.IsCurrentEntity(target.entity, handle)
        || !g_engine.ReadTransform(target.entity, origin, angles)
        || (!target.player && !g_engine.SetFrozen(target.entity, true)))
    {
        g_lastTargetIndex = 0;
        g_engine.Log("Physgun: could not grab entity " + std::to_string(target.index));
        return;
    }
    const pg::Vec3 forward = ForwardFromAngles(g_player.angles);
    g_holdDistance = std::clamp(target.distance, 64.0f, 512.0f);
    const float grabDistance = target.player ? g_holdDistance : target.distance;
    const pg::Vec3 rayPoint{
        g_player.eye.x + forward.x * grabDistance,
        g_player.eye.y + forward.y * grabDistance,
        g_player.eye.z + forward.z * grabDistance,
    };
    g_grabOffset = { origin.x - rayPoint.x, origin.y - rayPoint.y, origin.z - rayPoint.z };
    g_heldAngles = angles;
    g_grabTick = g_tickCounter;
    g_graceLogged = false;
    g_held = true;
    g_heldPlayer = target.player;
    g_heldEntity = target.entity;
    g_heldIndex = target.index;
    g_heldHandle = handle;
    g_heldTicks = 0;
    g_lastTargetIndex = target.index;
    g_engine.Log(std::string("Physgun: grabbed ") + (target.player ? "player " : "prop ")
        + std::to_string(target.index) + " origin=" + FormatVec(origin)
        + " holdDistance=" + std::to_string(static_cast<int>(g_holdDistance)));
}

void DoFreezeToggleAtCrosshair()
{
    if (!g_engine.Ready() || !g_enabled || g_held)
    {
        return;
    }
    if (!RefreshPlayer())
    {
        return;
    }
    PickStats stats{};
    const Target target = PickTarget(g_player, false, stats);
    LogPick("freeze-toggle", stats, target);
    if (!target.entity)
    {
        g_lastTargetIndex = 0;
        return;
    }
    uint32_t handle{};
    if (!g_engine.ReadEntityHandle(target.entity, handle) || !g_engine.IsCurrentEntity(target.entity, handle))
    {
        g_lastTargetIndex = 0;
        return;
    }
    g_lastTargetIndex = target.index;
    const bool wasFrozen = g_engine.IsFrozen(target.entity);
    const bool ok = g_engine.SetFrozen(target.entity, !wasFrozen);
    g_engine.Log("Physgun: freeze toggle entity " + std::to_string(target.index) + " wasFrozen="
        + (wasFrozen ? "yes" : "no") + " write=" + (ok ? "ok" : "FAILED")
        + " frozenNow=" + (g_engine.IsFrozen(target.entity) ? "yes" : "no"));
}

pg::Vec3 Cross(const pg::Vec3 &a, const pg::Vec3 &b)
{
    return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x };
}

pg::Vec3 RotateAround(const pg::Vec3 &vector, const pg::Vec3 &axis, float radians)
{
    const float c = std::cos(radians);
    const float s = std::sin(radians);
    const float projection = Dot(axis, vector) * (1.0f - c);
    const pg::Vec3 cross = Cross(axis, vector);
    return {
        vector.x * c + cross.x * s + axis.x * projection,
        vector.y * c + cross.y * s + axis.y * projection,
        vector.z * c + cross.z * s + axis.z * projection,
    };
}

pg::Vec3 RightFromYaw(float yaw)
{
    return { std::sin(yaw * DegreesToRadians), -std::cos(yaw * DegreesToRadians), 0.0f };
}

void RotateHeld(float dx, float dy)
{
    constexpr float RadiansPerMouseUnit = 0.35f * DegreesToRadians;
    const pg::Vec3 viewRight = RightFromYaw(g_rotationView.yaw);
    const pg::Vec3 viewUp = Cross(viewRight, ForwardFromAngles(g_rotationView));
    const auto rotate = [&](const pg::Vec3 &vector)
    {
        return RotateAround(RotateAround(vector, viewUp, -dx * RadiansPerMouseUnit),
            viewRight, -dy * RadiansPerMouseUnit);
    };

    pg::Vec3 forward = ForwardFromAngles(g_heldAngles);
    pg::Vec3 right = RotateAround(RightFromYaw(g_heldAngles.yaw), forward, g_heldAngles.roll * DegreesToRadians);
    forward = rotate(forward);
    right = rotate(right);
    const float horizontal = std::hypot(forward.x, forward.y);
    const float yaw = horizontal > 0.00001f
        ? std::atan2(forward.y, forward.x) / DegreesToRadians
        : std::atan2(right.x, -right.y) / DegreesToRadians;
    const pg::Vec3 levelRight = RightFromYaw(yaw);
    g_heldAngles = {
        std::atan2(-forward.z, horizontal) / DegreesToRadians,
        yaw,
        std::atan2(Dot(Cross(forward, levelRight), right), Dot(levelRight, right)) / DegreesToRadians,
    };
    g_grabOffset = rotate(g_grabOffset);
}

bool UpdateRotation()
{
    const uint32_t window = !g_heldPlayer && KeyDown('R') ? RotationWindow() : 0;
    if (window != g_rotationWindow.load(std::memory_order_relaxed))
    {
        StopRotation();
        if (window)
        {
            StartRotation(window, g_player.angles);
        }
    }
    if (!window)
    {
        return false;
    }
    const float dx = g_mouseDx.exchange(0.0f, std::memory_order_relaxed);
    const float dy = g_mouseDy.exchange(0.0f, std::memory_order_relaxed);
    if (dx != 0.0f || dy != 0.0f)
    {
        RotateHeld(dx, dy);
    }
    return true;
}

void UpdateHeld()
{
    if (!g_held)
    {
        return;
    }
    if (!g_engine.IsCurrentEntity(g_heldEntity, g_heldHandle) || !RefreshPlayer())
    {
        DropHeld(false);
        return;
    }
    const bool rotating = UpdateRotation();
    const pg::Vec3 forward = ForwardFromAngles(rotating ? g_rotationView : g_player.angles);
    const pg::Vec3 target{
        g_player.eye.x + forward.x * g_holdDistance + g_grabOffset.x,
        g_player.eye.y + forward.y * g_holdDistance + g_grabOffset.y,
        g_player.eye.z + forward.z * g_holdDistance + g_grabOffset.z,
    };
    if (g_heldPlayer)
    {
        if (g_heldEntity == g_player.pawn || !g_engine.MovePlayerPawn(g_heldEntity, target))
        {
            DropHeld(false);
        }
        return;
    }
    // Frozen props ignore gravity/velocity; teleporting a frozen prop with the
    // verified SetAbsOrigin wrapper is what makes the hold rigid.
    if (!g_engine.SetFrozen(g_heldEntity, true) || !g_engine.WritePosition(g_heldEntity, target)
        || !g_engine.WriteAngles(g_heldEntity, g_heldAngles))
    {
        g_engine.Log("Physgun: could not move held entity " + std::to_string(g_heldIndex));
        DropHeld(false);
        return;
    }
    ++g_heldTicks;
    if (g_heldTicks <= 5 || g_heldTicks % 120 == 0)
    {
        pg::Vec3 readback{};
        pg::Angles ignored{};
        if (g_engine.ReadTransform(g_heldEntity, readback, ignored))
        {
            const pg::Vec3 delta{ readback.x - target.x, readback.y - target.y, readback.z - target.z };
            g_engine.Log("Physgun: held tick " + std::to_string(g_heldTicks) + " entity "
                + std::to_string(g_heldIndex) + " target=" + FormatVec(target)
                + " readback=" + FormatVec(readback) + " delta=" + FormatVec(delta)
                + " frozen=" + (g_engine.IsFrozen(g_heldEntity) ? "yes" : "no"));
        }
        else
        {
            g_engine.Log("Physgun: held tick " + std::to_string(g_heldTicks)
                + " readback FAILED (entity gone?)");
        }
    }
}

const char *StateName()
{
    if (!g_enabled)
    {
        return "disabled";
    }
    if (!g_engine.Ready())
    {
        return "not_ready";
    }
    return g_held ? "held" : "idle";
}

// --- Bridge ---------------------------------------------------------------

int32_t CSFORGE_NATIVE_CALL Init(void *, const CsforgeNativeHostV1 *host)
{
    g_engine.Init(host);
    if (host && host->get_data_path)
    {
        char path[1024]{};
        const size_t size = host->get_data_path(host->context, path, sizeof(path));
        if (size > 0 && size <= sizeof(path))
        {
            const std::filesystem::path dataPath{ std::u8string(path, path + size - 1) };
            std::ifstream config(dataPath / "physgun_item.txt");
            unsigned int definition{};
            if (config >> definition && definition > 0 && definition < UINT16_MAX)
            {
                g_itemDefinition = static_cast<uint16_t>(definition);
                g_engine.Log("Physgun: equipped item definition " + std::to_string(definition));
            }
        }
    }
    char line[256];
    std::snprintf(line, sizeof(line), "Physgun: build %s, ready=%d (press P in a match)\n",
        std::string{ g_engine.BuildLabel() }.c_str(), g_engine.Ready() ? 1 : 0);
    OutputDebugStringA(line);
    return 1;
}

void CSFORGE_NATIVE_CALL Tick(void *)
{
    ++g_tickCounter;
    g_engine.RefreshProfile();
    EnsureWheelHook();

    const int wheel = g_wheelDelta.exchange(0, std::memory_order_relaxed);
    if (wheel != 0 && g_held)
    {
        const int notches = wheel / 120;
        g_holdDistance = std::clamp(g_holdDistance + static_cast<float>(notches) * 16.0f,
            MinHoldDistance, MaxHoldDistance);
    }

    const bool toggleKey = KeyDown('P');
    if (g_itemDefinition)
    {
        const bool equipped = g_engine.Ready() && RefreshPlayer()
            && g_engine.ActiveWeaponDefinition(g_player) == g_itemDefinition;
        if (equipped != g_enabled)
        {
            g_enabled = equipped;
            g_engine.Log(equipped ? "Physgun equipped" : "Physgun holstered");
        }
    }
    else if (toggleKey && !g_prevToggleKey)
    {
        g_enabled = !g_enabled;
        if (!g_enabled)
        {
            DropHeld(false);
        }
        g_engine.Log(g_enabled ? "Physgun enabled" : "Physgun disabled");
    }
    g_prevToggleKey = toggleKey;

    if (!g_enabled || !g_engine.Ready())
    {
        if (g_held)
        {
            DropHeld(false);
        }
        g_prevLmb = KeyDown(VK_LBUTTON);
        g_prevRmb = KeyDown(VK_RBUTTON);
        return;
    }

    const bool lmb = KeyDown(VK_LBUTTON);
    const bool rmb = KeyDown(VK_RBUTTON);
    if (lmb && !g_prevLmb && !g_held)
    {
        DoGrab();
    }
    if (!lmb && g_prevLmb && g_held)
    {
        // Tap-grab grace: a quick LMB tap (press+release inside ~12 ticks)
        // would otherwise grab and drop in the same breath. With the grace
        // a tap grabs and stays grabbed; the next tap (press+release after
        // the grace) drops it. Holding LMB and releasing still drops.
        if (g_tickCounter - g_grabTick < 12)
        {
            if (!g_graceLogged)
            {
                g_graceLogged = true;
                g_engine.Log("Physgun: LMB release ignored (tap-grab grace), tap LMB again to drop");
            }
        }
        else
        {
            DropHeld(false);
        }
    }
    if (rmb && !g_prevRmb)
    {
        if (g_held)
        {
            DropHeld(true);
        }
        else
        {
            DoFreezeToggleAtCrosshair();
        }
    }
    g_prevLmb = lmb;
    g_prevRmb = rmb;

    if (g_held)
    {
        if (KeyDown(VK_PRIOR)) // PgUp: farther
        {
            g_holdDistance = std::clamp(g_holdDistance + 3.0f, MinHoldDistance, MaxHoldDistance);
        }
        if (KeyDown(VK_NEXT)) // PgDn: nearer
        {
            g_holdDistance = std::clamp(g_holdDistance - 3.0f, MinHoldDistance, MaxHoldDistance);
        }
        UpdateHeld();
    }
}

int32_t CSFORGE_NATIVE_CALL CanHandle(void *, const char *method)
{
    if (!method)
    {
        return 0;
    }
    return std::strcmp(method, "physgun.status") == 0
        || std::strcmp(method, "physgun.toggle") == 0
        || std::strcmp(method, "physgun.set_enabled") == 0
        || std::strcmp(method, "physgun.grab") == 0
        || std::strcmp(method, "physgun.release") == 0
        || std::strcmp(method, "physgun.freeze_held") == 0
        || std::strcmp(method, "physgun.set_distance") == 0;
}

int WriteStatus(char *result, size_t capacity)
{
    if (!result || capacity == 0)
    {
        return 1;
    }
    const std::string reason = g_engine.Ready() ? "" : g_engine.Caps().reason;
    // The reason has no quotes/backslashes on the paths that produce it; keep
    // the JSON trivially shaped for the Panorama poller.
    std::snprintf(result, capacity,
        "{\"ok\":true,\"ready\":%s,\"enabled\":%s,\"equipment_mode\":%s,\"state\":\"%s\",\"held_index\":%d,\"held_player\":%s,"
        "\"target_index\":%d,\"hold_distance\":%d,\"build\":\"%s\",\"reason\":\"%s\"}",
        g_engine.Ready() ? "true" : "false",
        g_enabled ? "true" : "false",
        g_itemDefinition ? "true" : "false",
        StateName(),
        g_heldIndex,
        g_heldPlayer ? "true" : "false",
        g_lastTargetIndex,
        static_cast<int>(g_holdDistance + 0.5f),
        std::string{ g_engine.BuildLabel() }.c_str(),
        reason.c_str());
    return 1;
}

bool ParseBoolParam(const char *paramsJson, const char *key, bool fallback)
{
    if (!paramsJson || !key)
    {
        return fallback;
    }
    std::string needle = "\"";
    needle += key;
    needle += "\"";
    const char *at = std::strstr(paramsJson, needle.c_str());
    if (!at)
    {
        return fallback;
    }
    const char *colon = std::strchr(at + needle.size(), ':');
    const char *value = colon ? colon + 1 : at + needle.size();
    while (*value == ' ' || *value == '\t')
    {
        ++value;
    }
    if (std::strncmp(value, "true", 4) == 0)
    {
        return true;
    }
    if (std::strncmp(value, "false", 5) == 0)
    {
        return false;
    }
    return *value == '1';
}

float ParseNumberParam(const char *paramsJson, const char *key, float fallback)
{
    if (!paramsJson || !key)
    {
        return fallback;
    }
    std::string needle = "\"";
    needle += key;
    needle += "\"";
    const char *at = std::strstr(paramsJson, needle.c_str());
    if (!at)
    {
        return fallback;
    }
    const char *colon = std::strchr(at + needle.size(), ':');
    if (!colon)
    {
        return fallback;
    }
    char *end = nullptr;
    const float value = std::strtof(colon + 1, &end);
    return end == colon + 1 ? fallback : value;
}

int32_t CSFORGE_NATIVE_CALL OnBridge(void *, uint64_t, const char *method, const char *paramsJson,
    char *resultJson, size_t resultCapacity, char *error, size_t errorCapacity)
{
    if (std::strcmp(method, "physgun.status") == 0)
    {
        return WriteStatus(resultJson, resultCapacity);
    }
    if (std::strcmp(method, "physgun.toggle") == 0)
    {
        if (g_itemDefinition)
        {
            return WriteStatus(resultJson, resultCapacity);
        }
        g_enabled = !g_enabled;
        if (!g_enabled)
        {
            DropHeld(false);
        }
        return WriteStatus(resultJson, resultCapacity);
    }
    if (std::strcmp(method, "physgun.set_enabled") == 0)
    {
        if (g_itemDefinition)
        {
            return WriteStatus(resultJson, resultCapacity);
        }
        g_enabled = ParseBoolParam(paramsJson, "enabled", g_enabled);
        if (!g_enabled)
        {
            DropHeld(false);
        }
        return WriteStatus(resultJson, resultCapacity);
    }
    if (std::strcmp(method, "physgun.grab") == 0)
    {
        DoGrab();
        return WriteStatus(resultJson, resultCapacity);
    }
    if (std::strcmp(method, "physgun.release") == 0)
    {
        DropHeld(false);
        return WriteStatus(resultJson, resultCapacity);
    }
    if (std::strcmp(method, "physgun.freeze_held") == 0)
    {
        DropHeld(true);
        return WriteStatus(resultJson, resultCapacity);
    }
    if (std::strcmp(method, "physgun.set_distance") == 0)
    {
        g_holdDistance = std::clamp(ParseNumberParam(paramsJson, "distance", g_holdDistance),
            MinHoldDistance, MaxHoldDistance);
        return WriteStatus(resultJson, resultCapacity);
    }
    if (error && errorCapacity > 0)
    {
        std::snprintf(error, errorCapacity, "unknown physgun method");
    }
    return 0;
}

void CSFORGE_NATIVE_CALL Shutdown(void *)
{
    DropHeld(false);
    if (g_mouseHook)
    {
        UnhookWindowsHookEx(g_mouseHook);
        g_mouseHook = nullptr;
    }
    g_engine.Log("Physgun stopped");
}

} // namespace

extern "C" __declspec(dllexport) int32_t CSFORGE_NATIVE_CALL CsForgeNativeMod_GetApiV1(
    uint32_t hostAbi, CsforgeNativeModV1 *modApi)
{
    if (hostAbi != CSFORGE_NATIVE_HOST_ABI_V1 || !modApi)
    {
        return 0;
    }
    modApi->struct_size = sizeof(CsforgeNativeModV1);
    modApi->abi_version = CSFORGE_NATIVE_MOD_ABI_V1;
    modApi->id = "physgun";
    modApi->context = nullptr;
    modApi->init = &Init;
    modApi->tick = &Tick;
    modApi->can_handle = &CanHandle;
    modApi->on_bridge = &OnBridge;
    modApi->shutdown = &Shutdown;
    return 1;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        g_module = instance;
        DisableThreadLibraryCalls(instance);
    }
    return TRUE;
}
