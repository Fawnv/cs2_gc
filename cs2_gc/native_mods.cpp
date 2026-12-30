#include "stdafx.h"
#include "config.h"
#include "native_mod_api.h"
#include "native_mods.h"
#include "platform.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace NativeMods
{
namespace
{
constexpr size_t MaxQueuedBridgeRequests = CSFORGE_NATIVE_V1_QUEUE_CAPACITY;
constexpr size_t MaxBridgeMethodLength = CSFORGE_NATIVE_V1_METHOD_MAX;
constexpr size_t MaxBridgeParamsLength = CSFORGE_NATIVE_V1_PARAMS_MAX;
constexpr size_t BridgeResultCapacity = CSFORGE_NATIVE_V1_RESULT_CAPACITY;
constexpr size_t BridgeErrorCapacity = CSFORGE_NATIVE_V1_ERROR_CAPACITY;

struct BridgeRequest
{
    uint64_t id{};
    std::string method;
    std::string paramsJson;
    BridgeResponseSink response;
    std::vector<size_t> targets;
};

#ifdef _WIN32
struct LoadedMod
{
    HMODULE module{};
    CsforgeNativeModV1 api{};
    bool initialized{};
};

std::vector<std::shared_ptr<LoadedMod>> s_modules;

std::string BoundedString(const char *buffer, size_t capacity)
{
    if (!buffer || capacity == 0)
    {
        return {};
    }
    const char *end = std::find(buffer, buffer + capacity, '\0');
    return std::string(buffer, end);
}
#endif

std::mutex s_mutex;
std::mutex s_callbackMutex;
std::deque<BridgeRequest> s_bridgeRequests;
std::atomic_bool s_installed{};
std::atomic_bool s_shutdown{};
std::atomic_bool s_hasModules{};

std::string StripTrailingSeparator(std::string path)
{
    while (path.size() > 3 && (path.back() == '\\' || path.back() == '/'))
    {
        path.pop_back();
    }
    return path;
}

size_t CopyPath(const std::string &path, char *buffer, size_t capacity)
{
    const size_t required = path.size() + 1;
    if (buffer && capacity > 0)
    {
        const size_t copied = (std::min)(path.size(), capacity - 1);
        std::memcpy(buffer, path.data(), copied);
        buffer[copied] = '\0';
    }
    return required;
}

void CSFORGE_NATIVE_CALL HostLog(void *, uint32_t level, const char *message)
{
    if (!message)
    {
        return;
    }
    Platform::Print("Native mod [{}]: {}\n", level, message);
}

size_t CSFORGE_NATIVE_CALL HostGetDataPath(void *, char *buffer, size_t capacity)
{
    return CopyPath(StripTrailingSeparator(Platform::DataPath("")), buffer, capacity);
}

size_t CSFORGE_NATIVE_CALL HostGetGamePath(void *, char *buffer, size_t capacity)
{
    return CopyPath(StripTrailingSeparator(Platform::GamePath("")), buffer, capacity);
}

const CsforgeNativeHostV1 s_hostApi{
    sizeof(CsforgeNativeHostV1),
    CSFORGE_NATIVE_HOST_ABI_V1,
    nullptr,
    &HostLog,
    &HostGetDataPath,
    &HostGetGamePath,
};

#ifdef _WIN32
void LoadNativeMod(const std::filesystem::path &dll)
{
    // Let CSForge report invalid DLLs instead of waiting for a Windows error dialog.
    DWORD previousErrorMode{};
    const BOOL restoreErrorMode = SetThreadErrorMode(
        GetThreadErrorMode() | SEM_FAILCRITICALERRORS, &previousErrorMode);
    HMODULE module = LoadLibraryExW(dll.c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    const DWORD loadError = module ? ERROR_SUCCESS : GetLastError();
    if (restoreErrorMode)
    {
        SetThreadErrorMode(previousErrorMode, nullptr);
    }
    if (!module)
    {
        Platform::Print("Couldn't load native mod {} (Windows error {})\n", dll.string(), loadError);
        return;
    }

    auto getApi = reinterpret_cast<CsforgeNativeModGetApiV1>(
        GetProcAddress(module, CSFORGE_NATIVE_MOD_GET_API_V1));
    if (!getApi)
    {
        // Old native mods had no lifecycle. Keep loading them exactly as before.
        Platform::Print("Loaded native mod: {}\n", dll.string());
        return;
    }

    CsforgeNativeModV1 api{};
    api.struct_size = sizeof(CsforgeNativeModV1);
    if (!getApi(CSFORGE_NATIVE_HOST_ABI_V1, &api)
        || api.struct_size < sizeof(CsforgeNativeModV1)
        || api.abi_version != CSFORGE_NATIVE_MOD_ABI_V1
        || !api.id || !api.id[0] || !api.init || !api.tick
        || !api.can_handle || !api.on_bridge || !api.shutdown)
    {
        Platform::Print("Native mod rejected (invalid or incompatible ABI): {}\n", dll.string());
        return;
    }

    if (!api.init(api.context, &s_hostApi))
    {
        Platform::Print("Native mod '{}' failed init: {}\n", api.id, dll.string());
        return;
    }

    auto loaded = std::make_shared<LoadedMod>();
    loaded->module = module;
    loaded->api = api;
    loaded->initialized = true;
    {
        std::lock_guard lock{ s_mutex };
        s_modules.push_back(loaded);
        s_hasModules.store(true, std::memory_order_release);
    }
    Platform::Print("Loaded native mod '{}' (ABI {}) from {}\n",
        loaded->api.id, loaded->api.abi_version, dll.string());
}
#endif
} // namespace

void Install()
{
    if (s_installed.exchange(true) || s_shutdown.load(std::memory_order_acquire))
    {
        return;
    }

#ifndef _WIN32
    if (GetConfig().m_nativeMods)
    {
        Platform::Print("Native mods are supported only on Windows\n");
    }
#else
    const std::filesystem::path directory = std::filesystem::u8path(Platform::DataPath("native_mods"));
    std::error_code error;
    if (!std::filesystem::is_directory(directory, error))
    {
        return;
    }

    std::vector<std::filesystem::path> dlls;
    for (std::filesystem::directory_iterator it(directory, error), end; !error && it != end; it.increment(error))
    {
        if (!it->is_regular_file(error) || error)
        {
            error.clear();
            continue;
        }
        const std::wstring extension = it->path().extension().wstring();
        if (_wcsicmp(extension.c_str(), L".dll") == 0)
        {
            dlls.push_back(it->path());
        }
    }
    std::sort(dlls.begin(), dlls.end());

    if (!GetConfig().m_nativeMods)
    {
        for (const auto &dll : dlls)
        {
            Platform::Print("Native mod skipped (native_mods is disabled): {}\n", dll.string());
        }
        return;
    }

    for (const auto &dll : dlls)
    {
        LoadNativeMod(dll);
    }
#endif
}

bool IsLoaded(std::string_view id)
{
#ifdef _WIN32
    std::lock_guard lock{ s_mutex };
    return std::any_of(s_modules.begin(), s_modules.end(), [id](const auto &mod) {
        return id == mod->api.id;
    });
#else
    (void)id;
    return false;
#endif
}

void Shutdown()
{
    if (s_shutdown.exchange(true))
    {
        return;
    }

    std::lock_guard callbackLock{ s_callbackMutex };
#ifdef _WIN32
    std::vector<std::shared_ptr<LoadedMod>> modules;
    {
        std::lock_guard lock{ s_mutex };
        modules.swap(s_modules);
        s_hasModules.store(false, std::memory_order_release);
        s_bridgeRequests.clear();
    }
    for (const auto &mod : modules)
    {
        if (mod->initialized)
        {
            mod->api.shutdown(mod->api.context);
            mod->initialized = false;
            Platform::Print("Stopped native mod '{}'\n", mod->api.id);
        }
    }
#else
    std::lock_guard lock{ s_mutex };
    s_bridgeRequests.clear();
#endif
}

void Tick()
{
    if (s_shutdown.load(std::memory_order_acquire)
        || !s_hasModules.load(std::memory_order_acquire))
    {
        return;
    }

#ifndef _WIN32
    return;
#else
    std::lock_guard callbackLock{ s_callbackMutex };
    if (s_shutdown.load(std::memory_order_acquire))
    {
        return;
    }

    std::deque<BridgeRequest> requests;
    std::vector<std::shared_ptr<LoadedMod>> modules;
    {
        std::lock_guard lock{ s_mutex };
        requests.swap(s_bridgeRequests);
        modules = s_modules;
    }

    if (!requests.empty())
    {
        std::string resultBuffer(BridgeResultCapacity, '\0');
        std::string errorBuffer(BridgeErrorCapacity, '\0');
        for (BridgeRequest &request : requests)
        {
            bool handled = false;
            bool ok = false;
            std::string resultText;
            std::string errorText;

            for (size_t target : request.targets)
            {
                if (target >= modules.size())
                {
                    continue;
                }
                const std::shared_ptr<LoadedMod> &mod = modules[target];
                if (!mod || !mod->initialized)
                {
                    continue;
                }

                resultBuffer[0] = '\0';
                errorBuffer[0] = '\0';
                const int32_t status = mod->api.on_bridge(mod->api.context, request.id,
                    request.method.c_str(), request.paramsJson.c_str(),
                    resultBuffer.data(), resultBuffer.size(),
                    errorBuffer.data(), errorBuffer.size());
                resultBuffer.back() = '\0';
                errorBuffer.back() = '\0';
                if (status == 0)
                {
                    continue;
                }

                handled = true;
                ok = status > 0;
                if (ok)
                {
                    resultText = BoundedString(resultBuffer.data(), resultBuffer.size());
                }
                else
                {
                    errorText = BoundedString(errorBuffer.data(), errorBuffer.size());
                    if (errorText.empty())
                    {
                        errorText = "native mod command failed";
                    }
                }
                break;
            }

            if (!handled)
            {
                errorText = "native mod declined the request";
            }
            if (request.response)
            {
                request.response(request.id, handled, ok, resultText, errorText);
            }
        }
    }

    for (const auto &mod : modules)
    {
        if (mod->initialized)
        {
            mod->api.tick(mod->api.context);
        }
    }
#endif
}

int EnqueueBridge(uint64_t requestId, std::string_view method, std::string_view paramsJson,
    BridgeResponseSink response)
{
#ifndef _WIN32
    (void)requestId;
    (void)method;
    (void)paramsJson;
    (void)response;
    return 0;
#else
    if (s_shutdown.load(std::memory_order_acquire))
    {
        return -1;
    }

    std::vector<std::shared_ptr<LoadedMod>> modules;
    {
        std::lock_guard lock{ s_mutex };
        modules = s_modules;
    }
    if (modules.empty())
    {
        return 0;
    }
    if (method.empty() || method.size() > MaxBridgeMethodLength
        || method.find('\0') != std::string_view::npos
        || paramsJson.size() > MaxBridgeParamsLength)
    {
        return -1;
    }

    const std::string methodString{ method };
    std::vector<size_t> targets;
    for (size_t i = 0; i < modules.size(); ++i)
    {
        const std::shared_ptr<LoadedMod> &mod = modules[i];
        if (mod && mod->initialized && mod->api.can_handle(mod->api.context, methodString.c_str()))
        {
            targets.push_back(i);
        }
    }
    if (targets.empty())
    {
        return 0;
    }

    std::lock_guard lock{ s_mutex };
    if (s_shutdown.load(std::memory_order_acquire))
    {
        return -1;
    }
    if (s_bridgeRequests.size() >= MaxQueuedBridgeRequests)
    {
        return -1;
    }
    s_bridgeRequests.push_back({ requestId, methodString, std::string{ paramsJson },
        std::move(response), std::move(targets) });
    return 1;
#endif
}

} // namespace NativeMods
