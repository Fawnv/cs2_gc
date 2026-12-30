#include "gui.h"
#include <winsock2.h>
#include <iphlpapi.h>
#include <tlhelp32.h>
#include <algorithm>
#include <charconv>
#include <cctype>

namespace gui
{
bool exists(const Text &path)
{
    DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}

Text utf8(std::string_view bytes)
{
    int len = MultiByteToWideChar(CP_UTF8, 0, bytes.data(), int(bytes.size()), nullptr, 0);
    Text result(len, 0);
    if (len) MultiByteToWideChar(CP_UTF8, 0, bytes.data(), int(bytes.size()), result.data(), len);
    return result;
}

Text systemError(DWORD code)
{
    wchar_t buffer[1024]{};
    FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0,
                   buffer, DWORD(std::size(buffer)), nullptr);
    return std::to_wstring(code) + L": " + buffer;
}

Text commandLine(const Text &exe, const Args &args)
{
    Text line = L"\"" + exe + L"\"";
    for (const Text &arg : args)
    {
        line += L" \"";
        size_t slashes = 0;
        for (wchar_t c : arg)
        {
            if (c == L'\\') { ++slashes; continue; }
            line.append(c == L'"' ? 2 * slashes + 1 : slashes, L'\\');
            line += c;
            slashes = 0;
        }
        line.append(2 * slashes, L'\\');
        line += L'"';
    }
    return line;
}

static bool readText(const Text &path, std::string &out)
{
    Handle file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
    LARGE_INTEGER size{};
    if (!file || !GetFileSizeEx(file.value, &size) || size.QuadPart > 4 * 1024 * 1024) return false;
    out.resize(size_t(size.QuadPart));
    DWORD count{};
    return ReadFile(file.value, out.data(), DWORD(out.size()), &count, nullptr) && count == out.size();
}

Text findGame()
{
    wchar_t steam[1024]{};
    DWORD size = sizeof(steam);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ,
                     nullptr, steam, &size) != ERROR_SUCCESS) return {};
    Args libraries{steam};
    std::string paths;
    readText(libraries[0] + L"\\steamapps\\libraryfolders.vdf", paths);
    for (size_t i = 0; (i = paths.find("\"path\"", i)) != std::string::npos;)
    {
        size_t begin = paths.find('"', i + 6);
        if (begin == std::string::npos) break;
        size_t end = paths.find('"', begin + 1);
        if (end == std::string::npos) break;
        Text library = utf8(paths.substr(begin + 1, end - begin - 1));
        for (size_t p = 0; (p = library.find(L"\\\\", p)) != Text::npos; ++p) library.erase(p, 1);
        libraries.push_back(library);
        i = end + 1;
    }
    for (const auto &library : libraries)
    {
        Text path = library + L"\\steamapps\\common\\Counter-Strike Global Offensive";
        if (exists(path + L"\\game\\csgo\\pak01_dir.vpk")) return path;
    }
    return {};
}

// Read only top-level scalar keys. Preserve comments, whitespace and nested blocks byte-for-byte.
static bool configure(std::string &text, int &port, std::string_view setting = {}, bool enabled = false,
                      bool *nativeMods = nullptr, bool *allowUntrustedNativeMods = nullptr)
{
    if (text.find('\0') != std::string::npos) return false;
    size_t i = text.starts_with("\xef\xbb\xbf") ? 3 : 0;
    struct Setting
    {
        std::string_view name;
        bool enabled{};
        size_t at{std::string::npos}, size{};
    };
    std::array settings{Setting{"mods"}, Setting{"native_mods", true}, Setting{"allow_untrusted_native_mods"}};
    int depth = 0, editor = 1;
    port = 13001;
    std::string_view key;
    bool value = false;
    while (i < text.size())
    {
        if (std::isspace(static_cast<unsigned char>(text[i]))) { ++i; continue; }
        if (text.compare(i, 2, "//") == 0)
        {
            i = text.find('\n', i);
            if (i == std::string::npos) break;
            continue;
        }
        if (text[i] == '{' || text[i] == '}')
        {
            bool open = text[i++] == '{';
            if (open != value) return false;
            depth += open ? 1 : -1;
            if (depth < 0) return false;
            value = false;
            continue;
        }
        bool quoted = text[i] == '"';
        if (quoted) ++i;
        size_t begin = i;
        if (quoted)
        {
            i = text.find('"', begin);
            if (i == std::string::npos) return false;
        }
        else
        {
            while (i < text.size() && !std::isspace(static_cast<unsigned char>(text[i])) &&
                   text[i] != '{' && text[i] != '}' && text[i] != '"') ++i;
        }
        std::string_view token(text.data() + begin, i - begin);
        if (quoted) ++i;
        if (!value) key = token;
        else if (!depth)
        {
            const auto entry = std::ranges::find(settings, key, &Setting::name);
            if (entry != settings.end())
            {
                if (entry->at != std::string::npos) return false;
                entry->at = begin;
                entry->size = token.size();
                entry->enabled = token == "1";
            }
            else if (key == "inventory_editor" || key == "inventory_editor_port")
            {
                int &dest = key == "inventory_editor" ? editor : port;
                auto parsed = std::from_chars(token.data(), token.data() + token.size(), dest);
                if (parsed.ec != std::errc{} || parsed.ptr != token.data() + token.size()) dest = 0;
            }
        }
        value = !value;
    }
    if (depth || value) return false;
    if (!editor || port < 1 || port > 65535) port = 0;
    if (nativeMods) *nativeMods = settings[1].enabled;
    if (allowUntrustedNativeMods) *allowUntrustedNativeMods = settings[2].enabled;
    if (!setting.empty())
    {
        const auto entry = std::ranges::find(settings, setting, &Setting::name);
        if (entry == settings.end()) return false;
        if (entry->at == std::string::npos)
            text.append("\r\n\"").append(setting).append(enabled ? "\" \"1\"\r\n" : "\" \"0\"\r\n");
        else
            text.replace(entry->at, entry->size, enabled ? "1" : "0");
    }
    return true;
}

static bool saveConfig(const Text &path, const std::string &before, const std::string &after)
{
    const Text temp = path + L".launcher.tmp";
    const Text backup = path + L".launcher.bak";
    Handle file(CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file) return false;
    DWORD written{};
    bool ok = WriteFile(file.value, after.data(), DWORD(after.size()), &written, nullptr) &&
              written == after.size() && FlushFileBuffers(file.value);
    file.reset();
    std::string check;
    if (ok && readText(temp, check) && check == after && readText(path, check) && check == before &&
        ReplaceFileW(path.c_str(), temp.c_str(), backup.c_str(), 0, nullptr, nullptr)) return true;
    DeleteFileW(temp.c_str());
    return false;
}

void loadNativeModSettings()
{
    std::string text;
    if (!readText(app.data + L"\\config.txt", text)) return;
    int port{};
    configure(text, port, {}, false, &app.nativeMods, &app.allowUntrustedNativeMods);
}

static bool setNativeModSetting(std::string_view key, bool &setting, bool enabled)
{
    if (app.game.process || app.build.process) return false;
    const Text path = app.data + L"\\config.txt";
    std::string before;
    if (!readText(path, before)) return false;
    std::string after = before;
    int port{};
    if (!configure(after, port, key, enabled) ||
        (after != before && !saveConfig(path, before, after))) return false;
    setting = enabled;
    return true;
}

bool setNativeMods(bool enabled)
{
    return setNativeModSetting("native_mods", app.nativeMods, enabled);
}

bool setAllowUntrustedNativeMods(bool enabled)
{
    return setNativeModSetting("allow_untrusted_native_mods", app.allowUntrustedNativeMods, enabled);
}

static bool clientRunning()
{
    Handle list(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    PROCESSENTRY32W entry{sizeof(entry)};
    if (!list || !Process32FirstW(list.value, &entry)) return true;
    do
    {
        if (!_wcsicmp(entry.szExeFile, L"cs2_gc.exe") || !_wcsicmp(entry.szExeFile, L"cs2.exe")) return true;
    } while (Process32NextW(list.value, &entry));
    return false;
}

void Session::launch(bool enable)
{
    if (process || clientRunning()) return error(W(L"Сначала закройте запущенную CS2.", L"Close the running CS2 first."));
    if (app.build.process) return error(W(L"Подождите завершения задачи.", L"Wait for the running task to finish."));
    const Text exe = app.dir + L"\\cs2_gc.exe";
    const Text bin = app.root + L"\\game\\bin\\win64";
    if (!exists(exe)) return error(W(L"Не найден клиент:\n", L"Client not found:\n") + exe);
    if (app.root.empty() || !exists(bin + L"\\cs2.exe") || !exists(bin + L"\\engine2.dll") ||
        !exists(app.root + L"\\game\\csgo\\pak01_dir.vpk"))
        return error(W(L"Укажите папку Counter-Strike Global Offensive в настройках.",
                    L"Set the Counter-Strike Global Offensive folder in the settings."));
    const Text config = app.data + L"\\config.txt";
    std::string before;
    if (!readText(config, before)) return error(W(L"Не удалось прочитать:\n", L"Couldn't read:\n") + config);
    auto after = before;
    if (!configure(after, port, "mods", enable)) return error(W(L"Проверьте формат config.txt и дубликаты настроек модов.",
                    L"Check config.txt format and duplicate mod settings."));
    copy = bin + L"\\cs2_gc.exe";
    if (!CopyFileW(exe.c_str(), copy.c_str(), TRUE))
        return error(W(L"Не удалось создать временную копию клиента:\n", L"Couldn't put a temporary copy of the client there:\n") +
              copy + L"\n" + systemError(GetLastError()));
    if (after != before && !saveConfig(config, before, after))
    {
        DeleteFileW(copy.c_str());
        return error(W(L"Не удалось сохранить режим в config.txt. Проверьте доступ к файлу.",
                    L"Couldn't save the mods setting to config.txt. Check access to the file."));
    }
    Args args{L"-insecure", L"-gcdata", app.data, L"-cs2path", app.root};
    if (app.novid) args.push_back(L"-novid");
    if (app.console) args.push_back(L"-console");
    Text command = commandLine(copy, args);
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(copy.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, bin.c_str(), &si, &pi))
    {
        Text reason = systemError(GetLastError());
        DeleteFileW(copy.c_str());
        std::string check;
        if (after != before && readText(config, check) && check == after)
            ReplaceFileW(config.c_str(), (config + L".launcher.bak").c_str(), nullptr, 0, nullptr, nullptr);
        return error(reason);
    }
    CloseHandle(pi.hThread);
    process.reset(pi.hProcess);
    pid = pi.dwProcessId;
    mods = enable;
    notify(W(L"Запуск CS2 · -insecure", L"Starting CS2 · -insecure"));
    ShowWindow(app.window, SW_MINIMIZE);
}

void Session::update()
{
    if (!process || WaitForSingleObject(process.value, 0) != WAIT_OBJECT_0) return;
    DWORD code{};
    GetExitCodeProcess(process.value, &code);
    process.reset();
    pid = 0;
    bool removed = DeleteFileW(copy.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND;
    notify(code ? W(L"Клиент завершился с кодом ", L"The client exited with code ") + std::to_wstring(code)
                   : W(L"Игра закрыта", L"The game has closed"));
    if (IsIconic(app.window)) ShowWindow(app.window, SW_RESTORE);
    if (!removed) error(W(L"Не удалось убрать временную копию:\n", L"Couldn't remove the temporary copy:\n") + copy);
}

void Session::inventory()
{
    if (!process) return error(W(L"Сначала запустите GC через это окно.", L"Start the GC from this window first."));
    if (!port) return error(W(L"Проверьте inventory_editor и inventory_editor_port в config.txt.",
                    L"Check inventory_editor and inventory_editor_port in config.txt."));
    // Do not navigate to an unrelated service occupying the configured port.
    DWORD size = 0;
    GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0);
    std::vector<BYTE> buffer(size);
    if (size && GetExtendedTcpTable(buffer.data(), &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0) == NO_ERROR)
    {
        auto table = reinterpret_cast<MIB_TCPTABLE_OWNER_PID *>(buffer.data());
        for (DWORD i = 0; i < table->dwNumEntries; ++i)
        {
            const auto &row = table->table[i];
            if (row.dwOwningPid == pid && ntohs(USHORT(row.dwLocalPort)) == port) return browse(port);
        }
    }
    notify(W(L"Редактор инвентаря ещё не готов", L"The inventory editor isn't ready yet"));
}
}
