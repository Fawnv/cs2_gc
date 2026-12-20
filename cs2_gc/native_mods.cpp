#include "stdafx.h"
#include "config.h"
#include "platform.h"

#include <filesystem>

#ifdef _WIN32
#include <windows.h>
#endif

namespace NativeMods
{

void Install()
{
#ifndef _WIN32
    if (GetConfig().m_nativeMods)
    {
        Platform::Print("Native mods are supported only on Windows\n");
    }
    return;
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
        std::wstring extension = it->path().extension().wstring();
        if (_wcsicmp(extension.c_str(), L".dll") == 0)
        {
            dlls.push_back(it->path());
        }
    }
    std::sort(dlls.begin(), dlls.end());

    for (const auto &dll : dlls)
    {
        if (!GetConfig().m_nativeMods)
        {
            Platform::Print("Native mod skipped (native_mods is disabled): {}\n", dll.string());
            continue;
        }

        HMODULE module = LoadLibraryExW(dll.c_str(), nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (module)
        {
            Platform::Print("Loaded native mod: {}\n", dll.string());
        }
        else
        {
            Platform::Print("Couldn't load native mod {} (Windows error {})\n", dll.string(), GetLastError());
        }
    }
#endif
}

} // namespace NativeMods
