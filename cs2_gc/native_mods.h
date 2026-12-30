#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace NativeMods
{
using BridgeResponseSink = std::function<void(uint64_t requestId, bool handled, bool ok,
    std::string_view resultJson, std::string_view error)>;

#ifdef _WIN32
enum class Trust { Trusted, Untrusted, Unknown };

struct NativeModInfo
{
    std::wstring filename;
    Trust trust;
    bool enabled;
};

// Fetches the online trust list and checks the DLLs in the given data directory.
std::vector<NativeModInfo> List(const std::filesystem::path &dataDir);
bool SetEnabled(std::wstring_view filename, bool enabled);
#endif

// Loads trusted top-level DLLs from <data>/native_mods. Other DLLs require opt-in.
// DLLs that export CsForgeNativeMod_GetApiV1 receive the versioned ABI v1 lifecycle below;
// DLLs without it keep the old load-only behavior. Called once during startup.
void Install();

// Returns whether a versioned native mod with this ID initialized successfully.
bool IsLoaded(std::string_view id);

// Calls shutdown() for every ABI v1 mod whose init succeeded and drops queued requests.
// Called on the normal host shutdown path after the game loop returns.
void Shutdown();

// Called from the game-thread SteamAPI_RunCallbacks hook. Drains queued bridge requests
// (calling on_bridge on the game thread), then calls tick() for every initialized mod.
void Tick();

// Bridge requests arrive on the ClientGC worker thread. This function asks each mod's
// can_handle on that thread and, if one claims the method, copies the request into a bounded
// queue. Tick() invokes on_bridge and the response sink on the game thread.
// Returns 1 when queued, 0 when no native mod claims the method (use the event-bus fallback),
// and -1 when the method/params are invalid or the queue is full.
int EnqueueBridge(uint64_t requestId, std::string_view method, std::string_view paramsJson,
    BridgeResponseSink response);
} // namespace NativeMods
