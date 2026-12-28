// Isolated ABI v1 fixture DLL for cs2_gc_native_abi_test.
// It only exercises the public contract in cs2_gc/native_mod_api.h; it is not a game mod.

#include "native_mod_api.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace
{
bool g_initialized{};
std::string g_dataPath;
std::string g_gamePath;
std::string g_recordPath;
#ifdef _WIN32
HMODULE g_module{};
#endif

unsigned long CurrentThreadId()
{
#ifdef _WIN32
    return static_cast<unsigned long>(GetCurrentThreadId());
#else
    return 0;
#endif
}

bool IsSecondVariant()
{
#ifdef _WIN32
    if (g_module)
    {
        wchar_t dllPath[MAX_PATH];
        const DWORD length = GetModuleFileNameW(g_module, dllPath, MAX_PATH);
        if (length && length < MAX_PATH)
        {
            return std::filesystem::path(dllPath).filename() == L"abi_fixture_b.dll";
        }
    }
#endif
    return false;
}

const char *ModId()
{
    return IsSecondVariant() ? "cs2gc_abi_test_b" : "cs2gc_abi_test";
}

std::string TestMode()
{
#ifdef _WIN32
    if (g_module)
    {
        wchar_t dllPath[MAX_PATH];
        const DWORD length = GetModuleFileNameW(g_module, dllPath, MAX_PATH);
        if (length && length < MAX_PATH)
        {
            std::filesystem::path modePath = std::filesystem::path(dllPath).parent_path() / L"abi_fixture_mode.txt";
            std::ifstream in(modePath, std::ios::binary);
            std::string mode;
            if (in)
            {
                std::getline(in, mode);
                while (!mode.empty() && (mode.back() == '\r' || mode.back() == '\n' || mode.back() == ' '))
                {
                    mode.pop_back();
                }
                if (mode == "bad-abi" || mode == "init-fail")
                {
                    return mode;
                }
            }
        }
    }
#endif
    return "normal";
}

void AppendLine(const std::string &line)
{
    if (g_recordPath.empty())
    {
        return;
    }
    std::ofstream out(std::filesystem::u8path(g_recordPath), std::ios::binary | std::ios::app);
    if (out)
    {
        out << line << '\n';
    }
}

bool SetResult(const std::string &text, char *resultJson, size_t resultCapacity)
{
    if (!resultJson || resultCapacity == 0 || text.size() + 1 > resultCapacity)
    {
        return false;
    }
    std::memcpy(resultJson, text.data(), text.size());
    resultJson[text.size()] = '\0';
    return true;
}

bool SetError(const std::string &text, char *error, size_t errorCapacity)
{
    if (!error || errorCapacity == 0)
    {
        return false;
    }
    const size_t copied = text.size() < errorCapacity - 1 ? text.size() : errorCapacity - 1;
    std::memcpy(error, text.data(), copied);
    error[copied] = '\0';
    return true;
}

bool StartsWith(const char *text, const char *prefix)
{
    return text && std::strncmp(text, prefix, std::strlen(prefix)) == 0;
}

bool ReadHostPath(size_t (CSFORGE_NATIVE_CALL *callback)(void *, char *, size_t),
    void *context, std::string &out, bool &truncatedOk)
{
    if (!callback)
    {
        return false;
    }

    const size_t needed = callback(context, nullptr, 0);
    char tiny[4] = { 'x', 'x', 'x', 'x' };
    const size_t tinyNeeded = callback(context, tiny, sizeof(tiny));
    truncatedOk = needed > sizeof(tiny) && tinyNeeded == needed && tiny[3] == '\0';

    if (needed == 0 || needed > 32768)
    {
        return false;
    }

    std::vector<char> buffer(needed, 'X');
    const size_t written = callback(context, buffer.data(), buffer.size());
    out.assign(buffer.data());
    return written == needed && buffer.back() == '\0' && out.size() + 1 == needed && !out.empty();
}

int32_t CSFORGE_NATIVE_CALL ModInit(void *, const CsforgeNativeHostV1 *host)
{
    const bool hostOk = host && host->struct_size >= sizeof(CsforgeNativeHostV1)
        && host->abi_version == CSFORGE_NATIVE_HOST_ABI_V1
        && host->log && host->get_data_path && host->get_game_path;
    if (!hostOk)
    {
        return 0;
    }

    bool dataTruncatedOk = false;
    bool gameTruncatedOk = false;
    const bool dataOk = ReadHostPath(host->get_data_path, host->context, g_dataPath, dataTruncatedOk);
    const bool gameOk = ReadHostPath(host->get_game_path, host->context, g_gamePath, gameTruncatedOk);
    if (!dataOk || !gameOk)
    {
        return 0;
    }

    g_recordPath = (std::filesystem::u8path(g_dataPath) / "abi_events.txt").string();
    const std::string mode = TestMode();
    AppendLine("init host_ok=1 data_ok=1 game_ok=1 trunc_ok="
        + std::string(dataTruncatedOk && gameTruncatedOk ? "1" : "0")
        + " mode=" + mode + " thread=" + std::to_string(CurrentThreadId()));
    AppendLine("init_data=" + g_dataPath);
    AppendLine("init_game=" + g_gamePath);
    host->log(host->context, 3, "fixture init");
    if (mode == "init-fail")
    {
        return 0;
    }

    g_initialized = true;
    return 1;
}

void CSFORGE_NATIVE_CALL ModTick(void *)
{
    if (!g_initialized)
    {
        return;
    }
    AppendLine("tick thread=" + std::to_string(CurrentThreadId()));
}

int32_t CSFORGE_NATIVE_CALL ModCanHandle(void *, const char *method)
{
    if (!method)
    {
        return 0;
    }
    if (IsSecondVariant())
    {
        return std::strcmp(method, "abi.multi") == 0 ? 1 : 0;
    }
    if (std::strcmp(method, "abi.fallback") == 0)
    {
        return 0;
    }
    if (!StartsWith(method, "abi."))
    {
        return 0;
    }
    if (std::strcmp(method, "abi.queue") != 0)
    {
        AppendLine(std::string("can method=") + method + " thread=" + std::to_string(CurrentThreadId()));
    }
    return 1;
}

int32_t CSFORGE_NATIVE_CALL ModOnBridge(void *, uint64_t requestId,
    const char *method, const char *paramsJson,
    char *resultJson, size_t resultCapacity, char *error, size_t errorCapacity)
{
    if (!g_initialized || !method || !resultJson || resultCapacity == 0 || !error || errorCapacity == 0)
    {
        return -1;
    }
    resultJson[0] = '\0';
    error[0] = '\0';

    if (std::strcmp(method, "abi.queue") != 0)
    {
        AppendLine("on_bridge id=" + std::to_string(requestId) + " method=" + method
            + " thread=" + std::to_string(CurrentThreadId()));
    }

    if (std::strcmp(method, "abi.echo") == 0)
    {
        const std::string params = paramsJson && paramsJson[0] ? paramsJson : "null";
        const std::string result = "{\"echo\":" + params
            + ",\"request\":" + std::to_string(requestId) + "}";
        return SetResult(result, resultJson, resultCapacity) ? 1 : -1;
    }
    if (std::strcmp(method, "abi.error") == 0)
    {
        SetError(std::string("fixture error: ") + method, error, errorCapacity);
        return -1;
    }
    if (std::strcmp(method, "abi.decline") == 0)
    {
        return 0;
    }
    if (std::strcmp(method, "abi.multi") == 0)
    {
        if (!IsSecondVariant())
        {
            return 0;
        }
        return SetResult("{\"second\":true}", resultJson, resultCapacity) ? 1 : -1;
    }
    if (std::strcmp(method, "abi.queue") == 0)
    {
        return SetResult("{\"ok\":true}", resultJson, resultCapacity) ? 1 : -1;
    }
    if (std::strcmp(method, "abi.badjson") == 0)
    {
        return SetResult("not json", resultJson, resultCapacity) ? 1 : -1;
    }

    SetError(std::string("fixture unknown method: ") + method, error, errorCapacity);
    return -1;
}

void CSFORGE_NATIVE_CALL ModShutdown(void *)
{
    if (!g_initialized)
    {
        return;
    }
    g_initialized = false;
    AppendLine("shutdown thread=" + std::to_string(CurrentThreadId()));
}

const CsforgeNativeModV1 kApi{
    sizeof(CsforgeNativeModV1),
    CSFORGE_NATIVE_MOD_ABI_V1,
    nullptr,
    nullptr,
    &ModInit,
    &ModTick,
    &ModCanHandle,
    &ModOnBridge,
    &ModShutdown,
};
} // namespace

CSFORGE_NATIVE_EXTERN_C CSFORGE_NATIVE_MOD_EXPORT int32_t CSFORGE_NATIVE_CALL
CsForgeNativeMod_GetApiV1(uint32_t hostAbi, CsforgeNativeModV1 *modApi)
{
    if (!modApi || hostAbi != CSFORGE_NATIVE_HOST_ABI_V1
        || modApi->struct_size != sizeof(CsforgeNativeModV1))
    {
        return 0;
    }
    // The host contract says the table is zeroed apart from struct_size.
    if (modApi->abi_version != 0 || modApi->id || modApi->context || modApi->init || modApi->tick
        || modApi->can_handle || modApi->on_bridge || modApi->shutdown)
    {
        return 0;
    }

    *modApi = kApi;
    modApi->id = ModId();
    if (TestMode() == "bad-abi")
    {
        modApi->abi_version = CSFORGE_NATIVE_MOD_ABI_V1 + 99;
    }
    return 1;
}

#ifdef _WIN32
BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH)
    {
        g_module = instance;
        DisableThreadLibraryCalls(instance);
    }
    return TRUE;
}
#endif
