/* Legacy native mod fixture: no CsForgeNativeMod_GetApiV1 export. */
#include <windows.h>

static void WriteMarker(HMODULE module)
{
    wchar_t path[MAX_PATH];
    DWORD length = GetModuleFileNameW(module, path, MAX_PATH);
    if (!length || length >= MAX_PATH)
    {
        return;
    }

    wchar_t *slash = path + length;
    while (slash > path && slash[-1] != L'\\' && slash[-1] != L'/')
    {
        --slash;
    }

    size_t directoryLength = (size_t)(slash - path);
    const wchar_t name[] = L"legacy_loaded.txt";
    const size_t nameLength = sizeof(name) / sizeof(name[0]);
    if (directoryLength + nameLength > MAX_PATH)
    {
        return;
    }

    wchar_t marker[MAX_PATH];
    for (size_t i = 0; i < directoryLength; ++i)
    {
        marker[i] = path[i];
    }
    for (size_t i = 0; i < nameLength; ++i)
    {
        marker[directoryLength + i] = name[i];
    }

    HANDLE file = CreateFileW(marker, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
    {
        return;
    }
    const char text[] = "legacy native mod loaded\r\n";
    DWORD written = 0;
    WriteFile(file, text, (DWORD)(sizeof(text) - 1), &written, NULL);
    CloseHandle(file);
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls(instance);
        WriteMarker(instance);
    }
    return TRUE;
}
