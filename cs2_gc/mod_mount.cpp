#include "stdafx.h"
#include "mod_internal.h"
#include "config.h"
#include "platform.h"
#include <mutex>
#include <funchook.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <strings.h>
#include <dlfcn.h>
#include <sys/mman.h>
#include <unistd.h>
#define _stricmp strcasecmp
#define _strnicmp strncasecmp
#endif

namespace ModLoader
{

// ------------------------------------------------------------------ filesystem hook

// IFileSystem (VFileSystem017) slot 31, from engine2's gameinfo SearchPaths code:
// AddSearchPath(path, pathID, addType, priority, unknown), addType 0 = head, 1 = tail
constexpr int AddSearchPathSlot = 31;
constexpr int PathAddToHead = 0;

using AddSearchPath_t = void (*)(void *fileSystem, const char *path, const char *pathID, int addType, int priority, int unknown);

static AddSearchPath_t s_addSearchPath;
static std::string s_mountPath; // <data>\mods\_build\csforge.vpk, AddSearchPath opens <name>_dir.vpk
static bool s_fileSystemHooked;
static void *s_fileSystem;
static int s_mounts;

static void MountMods(void *fileSystem, bool game, bool mod, std::string_view reason)
{
    for (const char *pathID : { game ? "GAME" : nullptr, mod ? "MOD" : nullptr })
    {
        if (pathID)
        {
            s_addSearchPath(fileSystem, s_mountPath.c_str(), pathID, PathAddToHead, 0, 0);
            Platform::Print("CSForge: mounted {} ({}, {})\n", s_mountPath, pathID, reason);
        }
    }

    s_mounts++;
}

static bool IsGameFolder(const char *path)
{
    // <cs2>\game\csgo (absolute by the time it gets here), not csgo_lv / csgo_addons
    std::string_view view = path ? path : "";
    while (!view.empty() && (view.back() == '\\' || view.back() == '/'))
    {
        view.remove_suffix(1);
    }

    size_t slash = view.find_last_of("\\/");
    std::string_view last = (slash == std::string_view::npos) ? view : view.substr(slash + 1);
    return last.size() == 4 && _strnicmp(last.data(), "csgo", 4) == 0;
}

static void Hk_AddSearchPath(void *fileSystem, const char *path, const char *pathID, int addType, int priority, int unknown)
{
    s_addSearchPath(fileSystem, path, pathID, addType, priority, unknown);

    if (!pathID || !IsGameFolder(path))
    {
        return;
    }

    // ours go in front of csgo every time the engine (re)adds it
    bool game = !_stricmp(pathID, "GAME");
    bool mod = !_stricmp(pathID, "MOD");
    if (game || mod)
    {
        MountMods(fileSystem, game, mod, "engine added csgo");
    }
}

#ifndef _WIN32
using dlopen_t = void *(*)(const char *, int);
static dlopen_t Og_dlopen;
#endif

static bool HookFileSystem()
{
#ifdef _WIN32
    HMODULE module = GetModuleHandleW(L"filesystem_stdio.dll");
#else
    void *module = Og_dlopen ? Og_dlopen("libfilesystem_stdio.so", RTLD_NOLOAD | RTLD_NOW) : dlopen("libfilesystem_stdio.so", RTLD_NOLOAD | RTLD_NOW);
#endif
    if (!module)
    {
        return false;
    }

    // the interface list gets filled by the dll's static constructors: while filesystem_stdio is
    // still initializing (a load nested in its own) this is null, try again on the next load
    using CreateInterface_t = void *(*)(const char *, int *);
#ifdef _WIN32
    auto createInterface = reinterpret_cast<CreateInterface_t>(GetProcAddress(module, "CreateInterface"));
#else
    auto createInterface = reinterpret_cast<CreateInterface_t>(dlsym(module, "CreateInterface"));
#endif
    void *fileSystem = createInterface ? createInterface("VFileSystem017", nullptr) : nullptr;
    if (!fileSystem)
    {
        return false;
    }

    void **vtable = *static_cast<void ***>(fileSystem);
    void **slot = &vtable[AddSearchPathSlot];

    s_fileSystem = fileSystem;
    if (*slot == reinterpret_cast<void *>(&Hk_AddSearchPath))
    {
        return true; // already done
    }

#ifdef _WIN32
    DWORD oldProtect;
    if (!VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &oldProtect))
    {
        Platform::Print("CSForge: can't patch the filesystem vtable\n");
        return true;
    }

    s_addSearchPath = reinterpret_cast<AddSearchPath_t>(*slot);
    *slot = reinterpret_cast<void *>(&Hk_AddSearchPath);
    VirtualProtect(slot, sizeof(void *), oldProtect, &oldProtect);
#else
    long pageSize = sysconf(_SC_PAGESIZE);
    if (pageSize <= 0) pageSize = 4096;
    uintptr_t pageStart = reinterpret_cast<uintptr_t>(slot) & ~(pageSize - 1);
    if (mprotect(reinterpret_cast<void *>(pageStart), pageSize, PROT_READ | PROT_WRITE | PROT_EXEC) != 0)
    {
        Platform::Print("CSForge: can't patch the filesystem vtable\n");
        return true;
    }

    s_addSearchPath = reinterpret_cast<AddSearchPath_t>(*slot);
    *slot = reinterpret_cast<void *>(&Hk_AddSearchPath);
    mprotect(reinterpret_cast<void *>(pageStart), pageSize, PROT_READ | PROT_EXEC);
#endif

    Platform::Print("CSForge: hooked VFileSystem017::AddSearchPath\n");
    return true;
}

#ifdef _WIN32

static bool IsClientDll(LPCWSTR name)
{
    std::wstring_view view = name ? name : L"";
    size_t slash = view.find_last_of(L"\\/");
    std::wstring_view file = (slash == std::wstring_view::npos) ? view : view.substr(slash + 1);
    return _wcsicmp(std::wstring{ file }.c_str(), L"client.dll") == 0;
}

using LoadLibraryExW_t = HMODULE(WINAPI *)(LPCWSTR, HANDLE, DWORD);
static LoadLibraryExW_t Og_LoadLibraryExW;

static HMODULE WINAPI Hk_LoadLibraryExW(LPCWSTR name, HANDLE file, DWORD flags)
{
    HMODULE result = Og_LoadLibraryExW(name, file, flags);
    if (!result || (s_fileSystemHooked && s_mounts))
    {
        return result;
    }

    static std::mutex mutex;
    std::lock_guard lock{ mutex };

    // the engine loads filesystem_stdio through tier0's Plat_LoadModule, hook it as soon as
    // it's there, before the engine reads gameinfo.gi and adds the search paths
    if (!s_fileSystemHooked)
    {
        s_fileSystemHooked = HookFileSystem();
    }

    // hooked too late to see the engine add game\csgo: the search paths are set up by the
    // time client.dll gets loaded and the client reads items_game.txt only later, in its
    // init, so put ours in front now
    if (s_fileSystemHooked && !s_mounts && IsClientDll(name))
    {
        MountMods(s_fileSystem, true, true, "client.dll loaded");
    }

    return result;
}

// kernelbase has the real function, kernel32's export jumps to it
static void HookKernelBase(const char *name, void *hook, void **original)
{
    HMODULE kernelBase = GetModuleHandleW(L"kernelbase.dll");
    void *target = kernelBase ? reinterpret_cast<void *>(GetProcAddress(kernelBase, name)) : nullptr;
    if (!target)
    {
        target = reinterpret_cast<void *>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), name));
    }

    funchook_t *funchook = target ? funchook_create() : nullptr;
    if (!funchook)
    {
        Platform::Print("CSForge: can't hook {}\n", name);
        return;
    }

    void *temp = target;
    if (funchook_prepare(funchook, &temp, hook) != 0)
    {
        Platform::Print("CSForge: can't hook {}: {}\n", name, funchook_error_message(funchook));
        return;
    }

    *original = temp;
    if (funchook_install(funchook, 0) != 0)
    {
        Platform::Print("CSForge: can't hook {}: {}\n", name, funchook_error_message(funchook));
    }
}

#else // Linux

static bool IsClientDll(const char *name)
{
    std::string_view view = name ? name : "";
    size_t slash = view.find_last_of("/\\");
    std::string_view file = (slash == std::string_view::npos) ? view : view.substr(slash + 1);
    return file == "client.dll" || file == "libclient.so" || file == "client.so";
}

static void *Hk_dlopen(const char *filename, int flags)
{
    void *result = Og_dlopen(filename, flags);
    if (!result || (s_fileSystemHooked && s_mounts))
    {
        return result;
    }

    static std::mutex mutex;
    std::lock_guard lock{ mutex };

    if (!s_fileSystemHooked)
    {
        s_fileSystemHooked = HookFileSystem();
    }

    if (s_fileSystemHooked && !s_mounts && IsClientDll(filename))
    {
        MountMods(s_fileSystem, true, true, "client loaded");
    }

    return result;
}

static void HookDlopen()
{
    void *target = dlsym(RTLD_DEFAULT, "dlopen");
    if (!target)
    {
        void *libdl = dlopen("libdl.so.2", RTLD_LAZY | RTLD_NOLOAD);
        if (!libdl) libdl = dlopen("libc.so.6", RTLD_LAZY | RTLD_NOLOAD);
        if (libdl) target = dlsym(libdl, "dlopen");
    }
    if (!target)
    {
        Platform::Print("CSForge: can't find dlopen\n");
        return;
    }

    funchook_t *funchook = funchook_create();
    if (!funchook)
    {
        Platform::Print("CSForge: can't create funchook for dlopen\n");
        return;
    }

    void *temp = target;
    if (funchook_prepare(funchook, &temp, reinterpret_cast<void *>(&Hk_dlopen)) != 0)
    {
        Platform::Print("CSForge: can't hook dlopen: {}\n", funchook_error_message(funchook));
        funchook_destroy(funchook);
        return;
    }

    Og_dlopen = reinterpret_cast<dlopen_t>(temp);
    if (funchook_install(funchook, 0) != 0)
    {
        Platform::Print("CSForge: can't install dlopen hook: {}\n", funchook_error_message(funchook));
        funchook_destroy(funchook);
    }
}

#endif // _WIN32

void Install()
{
    if (!GetConfig().m_mods)
    {
        return;
    }

    if (!Build())
    {
        return;
    }

#ifdef _WIN32
    s_mountPath = Platform::DataPath("mods") + "\\" + BuildFolder + "\\" + VpkName + ".vpk";

    // filesystem_stdio isn't loaded yet when launched normally, the LoadLibraryExW hook is also
    // what notices client.dll, so it's needed either way
    s_fileSystemHooked = HookFileSystem();
    HookKernelBase("LoadLibraryExW", reinterpret_cast<void *>(&Hk_LoadLibraryExW), reinterpret_cast<void **>(&Og_LoadLibraryExW));
#else
    s_mountPath = Platform::DataPath("mods") + "/" + BuildFolder + "/" + VpkName + ".vpk";

    s_fileSystemHooked = HookFileSystem();
    HookDlopen();
#endif
}

} // namespace ModLoader
