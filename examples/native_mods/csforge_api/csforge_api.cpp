// Shared native bridge methods for CSForge mods.
//
// The UI methods include a Win32 cursor fallback and logging. Panorama mods reach them with
// CsforgeBridge.Invoke('ui.set_cursor_visible', { visible: true }) and Lua mods
// with csforge.ui.show_cursor() (queued by the host's Lua runtime).
//
// This is the fallback path for showing the cursor: Panorama's own
// UiToolkitAPI.AddDenyInputFlagsToGame (used by examples/mods/prop_menu) is the
// game-native way and also stops the view from rotating. This mod only shows the
// Win32 cursor and releases the cursor clip; whether CS2 then delivers clicks to
// a HUD panel depends on the engine UI state.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "native_mod_api.h"

#include <cstdio>
#include <cstring>

namespace
{

HMODULE g_module{};
const CsforgeNativeHostV1 *g_host{};
bool g_visible{};

void Log(const char *text)
{
    if (g_host && g_host->log)
    {
        g_host->log(g_host->context, 2, text);
    }
    else
    {
        OutputDebugStringA(text);
    }
}

void ApplyCursorVisible(bool visible)
{
    if (visible)
    {
        // Release any cursor confinement the game may have applied, then drive
        // the Win32 cursor counter to the "shown" side.
        ClipCursor(nullptr);
        while (ShowCursor(TRUE) < 0)
        {
        }
        SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(32512))); // IDC_ARROW
    }
    else
    {
        while (ShowCursor(FALSE) >= 0)
        {
        }
    }
    g_visible = visible;
}

// The bridge params are produced by our own JS/Lua helpers; a substring scan is
// enough and keeps this example dependency-free.
bool ParseVisible(const char *paramsJson, bool fallback)
{
    if (!paramsJson)
    {
        return fallback;
    }
    const char *key = std::strstr(paramsJson, "\"visible\"");
    if (!key)
    {
        return fallback;
    }
    const char *colon = std::strchr(key + 9, ':');
    const char *value = colon ? colon + 1 : key + 9;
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

int WriteResult(char *result, size_t capacity, const char *method, bool visible)
{
    if (!result || capacity == 0)
    {
        return 1;
    }
    std::snprintf(result, capacity, "{\"ok\":true,\"method\":\"%s\",\"visible\":%s}", method,
        visible ? "true" : "false");
    return 1;
}

int32_t CSFORGE_NATIVE_CALL Init(void *, const CsforgeNativeHostV1 *host)
{
    g_host = host;
    Log("csforge_api: ready\n");
    return 1;
}

void CSFORGE_NATIVE_CALL Tick(void *)
{
    // Nothing to poll: visibility is applied when a bridge request arrives.
}

// Extract a JSON string value for `key` (diagnostic notes are plain ASCII
// emitted by our own JS; escapes are passed through trimmed, not decoded).
bool ParseStringParam(const char *paramsJson, const char *key, char *out, size_t capacity)
{
    if (!paramsJson || !out || capacity == 0)
    {
        return false;
    }
    char needle[64];
    std::snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *at = std::strstr(paramsJson, needle);
    if (!at)
    {
        return false;
    }
    const char *colon = std::strchr(at + std::strlen(needle), ':');
    if (!colon)
    {
        return false;
    }
    const char *quote = std::strchr(colon + 1, '"');
    if (!quote)
    {
        return false;
    }
    ++quote;
    size_t length = 0;
    while (quote[length] && quote[length] != '"' && length + 1 < capacity)
    {
        out[length] = quote[length];
        ++length;
    }
    out[length] = '\0';
    return true;
}

int SetCursorVisibility(const char *method, bool visible, char *result, size_t capacity)
{
    ApplyCursorVisible(visible);
    Log(visible ? "csforge_api: cursor shown\n" : "csforge_api: cursor hidden\n");
    return WriteResult(result, capacity, method, visible);
}

int SetCursorVisible(const char *method, const char *params, char *result, size_t capacity)
{
    return SetCursorVisibility(method, ParseVisible(params, true), result, capacity);
}

int ShowGameCursor(const char *method, const char *, char *result, size_t capacity)
{
    return SetCursorVisibility(method, true, result, capacity);
}

int HideGameCursor(const char *method, const char *, char *result, size_t capacity)
{
    return SetCursorVisibility(method, false, result, capacity);
}

int GetCursorVisible(const char *method, const char *, char *result, size_t capacity)
{
    return WriteResult(result, capacity, method, g_visible);
}

int LogUiNote(const char *, const char *params, char *result, size_t capacity)
{
    char note[512]{};
    ParseStringParam(params, "note", note, sizeof(note));
    char line[600];
    std::snprintf(line, sizeof(line), "csforge_api: js note: %s", note);
    Log(line);
    if (result && capacity)
    {
        std::snprintf(result, capacity, "{\"ok\":true}");
    }
    return 1;
}

using BridgeHandler = int (*)(const char *method, const char *params, char *result, size_t capacity);

struct BridgeMethod
{
    const char *name;
    BridgeHandler handler;
};

constexpr BridgeMethod kBridgeMethods[] = {
    { "ui.set_cursor_visible", &SetCursorVisible },
    { "ui.show_cursor", &ShowGameCursor },
    { "ui.hide_cursor", &HideGameCursor },
    { "ui.get_cursor_visible", &GetCursorVisible },
    { "ui.log", &LogUiNote },
};

const BridgeMethod *FindMethod(const char *method)
{
    if (!method)
    {
        return nullptr;
    }
    for (const BridgeMethod &entry : kBridgeMethods)
    {
        if (std::strcmp(entry.name, method) == 0)
        {
            return &entry;
        }
    }
    return nullptr;
}

int32_t CSFORGE_NATIVE_CALL CanHandle(void *, const char *method)
{
    return FindMethod(method) != nullptr;
}

int32_t CSFORGE_NATIVE_CALL OnBridge(void *, uint64_t, const char *method, const char *paramsJson,
    char *resultJson, size_t resultCapacity, char *, size_t)
{
    // NativeMods::Tick dispatches handlers on the game thread.
    const BridgeMethod *entry = FindMethod(method);
    return entry ? entry->handler(entry->name, paramsJson, resultJson, resultCapacity) : 0;
}

void CSFORGE_NATIVE_CALL Shutdown(void *)
{
    if (g_visible)
    {
        ApplyCursorVisible(false);
    }
    Log("csforge_api: stopped\n");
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
    modApi->id = "csforge_api";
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
