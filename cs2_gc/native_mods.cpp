#include "stdafx.h"
#include "config.h"
#include "mod_json.h"
#include "native_mod_api.h"
#include "native_mods.h"
#include "platform.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#ifdef _WIN32
#include "native_mod_trust_win.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mbedtls/sha256.h>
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
using TrustHashes = std::optional<std::vector<std::string>>;

TrustHashes FetchTrustHashes()
{
    const auto body = DownloadTrustManifest();
    ModLoader::JsonValue root;
    std::string error;
    if (!body || !ModLoader::ParseJson(*body, root, error) || root.type != ModLoader::JsonValue::Type::Object)
    {
        return std::nullopt;
    }
    const auto *sha256 = root.Find("sha256");
    if (!sha256 || sha256->type != ModLoader::JsonValue::Type::Array)
    {
        return std::nullopt;
    }

    std::vector<std::string> hashes;
    hashes.reserve(sha256->items.size());
    for (const auto &item : sha256->items)
    {
        if (item.type != ModLoader::JsonValue::Type::String || item.text.size() != 64
            || item.text.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)
        {
            return std::nullopt;
        }
        auto &digest = hashes.emplace_back(item.text);
        for (char &c : digest)
        {
            if (c >= 'A' && c <= 'F') c += 'a' - 'A';
        }
    }
    std::ranges::sort(hashes);
    return hashes;
}

using FileHandle = std::unique_ptr<void, decltype(&CloseHandle)>;

FileHandle OpenForVerification(const std::filesystem::path &dll)
{
    HANDLE file = CreateFileW(dll.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
        OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    return FileHandle{ file == INVALID_HANDLE_VALUE ? nullptr : file, &CloseHandle };
}

std::vector<std::filesystem::path> FindNativeDlls(const std::filesystem::path &dataDir)
{
    const auto directory = dataDir / "native_mods";
    std::vector<std::filesystem::path> dlls;
    std::error_code error;
    for (std::filesystem::directory_iterator it(directory, error), end; !error && it != end; it.increment(error))
    {
        if (it->is_regular_file(error) && _wcsicmp(it->path().extension().c_str(), L".dll") == 0)
        {
            dlls.push_back(it->path());
        }
        error.clear();
    }
    std::sort(dlls.begin(), dlls.end());
    return dlls;
}

std::filesystem::path DisabledMarker(const std::filesystem::path &dataDir, const std::filesystem::path &filename)
{
    return dataDir / "native_mods_disabled" / filename;
}

bool IsMissing(DWORD error)
{
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

bool IsEnabled(const std::filesystem::path &dataDir, const std::filesystem::path &filename)
{
    const auto marker = DisabledMarker(dataDir, filename);
    return GetFileAttributesW(marker.c_str()) == INVALID_FILE_ATTRIBUTES && IsMissing(GetLastError());
}

std::string NativeModSha256(HANDLE file)
{
    mbedtls_sha256_context context;
    mbedtls_sha256_init(&context);
    std::array<unsigned char, 64 * 1024> buffer;
    std::array<unsigned char, 32> digest;
    bool ok = mbedtls_sha256_starts(&context, 0) == 0;
    while (ok)
    {
        DWORD read{};
        ok = ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr) != FALSE;
        if (!ok || read == 0)
        {
            break;
        }
        ok = mbedtls_sha256_update(&context, buffer.data(), read) == 0;
    }
    ok = ok && mbedtls_sha256_finish(&context, digest.data()) == 0;
    mbedtls_sha256_free(&context);
    if (!ok)
    {
        return {};
    }

    constexpr char Hex[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(digest.size() * 2);
    for (unsigned char byte : digest)
    {
        hex.push_back(Hex[byte >> 4]);
        hex.push_back(Hex[byte & 0x0f]);
    }
    return hex;
}

Trust VerifyTrust(HANDLE file, const TrustHashes &hashes)
{
    const std::string digest = file && hashes ? NativeModSha256(file) : std::string{};
    if (digest.empty())
    {
        return Trust::Unknown;
    }
    return std::ranges::binary_search(*hashes, digest) ? Trust::Trusted : Trust::Untrusted;
}

void LoadNativeMod(const std::filesystem::path &dll, const TrustHashes &hashes, bool allowUntrusted, DWORD searchFlags)
{
    const auto pathUtf8 = dll.u8string();
    const std::string_view path{ reinterpret_cast<const char *>(pathUtf8.data()), pathUtf8.size() };
    // Keep Windows from replacing or writing the verified file before it is mapped.
    auto verifiedFile = hashes ? OpenForVerification(dll) : FileHandle{ nullptr, &CloseHandle };
    const Trust trust = VerifyTrust(verifiedFile.get(), hashes);
    if (!allowUntrusted)
    {
        if (trust == Trust::Unknown)
        {
            Platform::Print("Native mod skipped (could not verify SHA-256): {}\n", path);
            return;
        }
        if (trust == Trust::Untrusted)
        {
            Platform::Print("Native mod skipped (untrusted SHA-256): {}\n", path);
            return;
        }
    }

    // Let CSForge report invalid DLLs instead of waiting for a Windows error dialog.
    DWORD previousErrorMode{};
    const BOOL restoreErrorMode = SetThreadErrorMode(
        GetThreadErrorMode() | SEM_FAILCRITICALERRORS, &previousErrorMode);
    HMODULE module = LoadLibraryExW(dll.c_str(), nullptr, searchFlags);
    const DWORD loadError = module ? ERROR_SUCCESS : GetLastError();
    verifiedFile.reset();
    if (restoreErrorMode)
    {
        SetThreadErrorMode(previousErrorMode, nullptr);
    }
    if (!module)
    {
        Platform::Print("Couldn't load native mod {} (Windows error {})\n", path, loadError);
        return;
    }

    auto getApi = reinterpret_cast<CsforgeNativeModGetApiV1>(
        GetProcAddress(module, CSFORGE_NATIVE_MOD_GET_API_V1));
    if (!getApi)
    {
        // Old native mods had no lifecycle. Keep loading them exactly as before.
        Platform::Print("Loaded native mod: {}\n", path);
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
        Platform::Print("Native mod rejected (invalid or incompatible ABI): {}\n", path);
        return;
    }

    if (!api.init(api.context, &s_hostApi))
    {
        Platform::Print("Native mod '{}' failed init: {}\n", api.id, path);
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
        loaded->api.id, loaded->api.abi_version, path);
}
#endif
} // namespace

#ifdef _WIN32
std::vector<NativeModInfo> List(const std::filesystem::path &dataDir)
{
    std::vector<NativeModInfo> mods;
    const auto dlls = FindNativeDlls(dataDir);
    const auto hashes = dlls.empty() ? TrustHashes{} : FetchTrustHashes();
    for (const auto &dll : dlls)
    {
        const auto filename = dll.filename();
        const auto file = hashes ? OpenForVerification(dll) : FileHandle{ nullptr, &CloseHandle };
        mods.push_back({ filename.wstring(), VerifyTrust(file.get(), hashes), IsEnabled(dataDir, filename) });
    }
    return mods;
}

bool SetEnabled(std::wstring_view filename, bool enabled)
{
    const auto dataDir = std::filesystem::u8path(Platform::DataPath(""));
    const auto dlls = FindNativeDlls(dataDir);
    const auto found = std::ranges::find_if(dlls, [filename](const auto &dll) {
        return dll.filename().native() == filename;
    });
    if (found == dlls.end())
    {
        return false;
    }
    const auto marker = DisabledMarker(dataDir, found->filename());
    if (enabled)
    {
        return DeleteFileW(marker.c_str()) || IsMissing(GetLastError());
    }
    std::error_code error;
    std::filesystem::create_directory(marker.parent_path(), error);
    if (error)
    {
        return false;
    }
    FileHandle file{ CreateFileW(marker.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ, nullptr,
        OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr), &CloseHandle };
    if (file.get() == INVALID_HANDLE_VALUE)
    {
        file.release();
        return false;
    }
    return true;
}
#endif

void Install()
{
    if (s_installed.exchange(true) || s_shutdown.load(std::memory_order_acquire))
    {
        return;
    }

#ifndef _WIN32
    if (GetConfig().m_allowUntrustedNativeMods)
    {
        Platform::Print("Native mods are supported only on Windows\n");
    }
#else
    if (!GetConfig().m_nativeMods)
    {
        return;
    }
    const auto dataDir = std::filesystem::u8path(Platform::DataPath(""));
    auto dlls = FindNativeDlls(dataDir);
    const auto disabled = std::erase_if(dlls, [&dataDir](const auto &dll) {
        if (IsEnabled(dataDir, dll.filename()))
        {
            return false;
        }
        const auto path = dll.u8string();
        Platform::Print("Native mod skipped (disabled): {}\n",
            std::string_view{ reinterpret_cast<const char *>(path.data()), path.size() });
        return true;
    });
    if (dlls.empty())
    {
        return;
    }
    const auto hashes = FetchTrustHashes();
    if (!hashes)
    {
        Platform::Print("Native mod trust list unavailable from GitHub\n");
    }
    const bool allowUntrusted = GetConfig().m_allowUntrustedNativeMods;
    // An enabled DLL must not pull a disabled DLL from the mods directory as an import.
    const DWORD searchFlags = allowUntrusted && disabled == 0
        ? LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS
        : LOAD_LIBRARY_SEARCH_SYSTEM32;
    for (const auto &dll : dlls)
    {
        LoadNativeMod(dll, hashes, allowUntrusted, searchFlags);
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
