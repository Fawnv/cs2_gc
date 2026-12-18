#include "gui.h"
#include <shobjidl.h>
#include <shellapi.h>
#include <charconv>

namespace gui
{
Text pick(bool folder, const wchar_t *title, const Text &start)
{
    Text result;
    IFileOpenDialog *dialog{};
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog))))
    {
        error(W(L"Не удалось открыть системное окно выбора файла.", L"Couldn't open the system file dialog."));
        return {};
    }
    DWORD options{};
    dialog->GetOptions(&options);
    dialog->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR | (folder ? FOS_PICKFOLDERS : FOS_FILEMUSTEXIST));
    dialog->SetTitle(title);
    COMDLG_FILTERSPEC audio[]{{W(L"Аудиофайлы", L"Audio files"), L"*.mp3;*.wav;*.flac;*.m4a;*.ogg;*.wma"}};
    if (!folder) dialog->SetFileTypes(1, audio);
    IShellItem *item{};
    if (!start.empty() && SUCCEEDED(SHCreateItemFromParsingName(start.c_str(), nullptr, IID_PPV_ARGS(&item))))
    {
        dialog->SetFolder(item);
        item->Release();
    }
    if (SUCCEEDED(dialog->Show(app.window)) && SUCCEEDED(dialog->GetResult(&item)))
    {
        PWSTR path{};
        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)))
        {
            result = path;
            CoTaskMemFree(path);
        }
        item->Release();
    }
    dialog->Release();
    return result;
}

void open(const Text &path)
{
    if (INT_PTR(ShellExecuteW(app.window, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) <= 32)
        error(W(L"Не удалось открыть:\n", L"Couldn't open:\n") + path);
}

void browse(int port)
{
    if (port > 0 && port <= 65535) open(L"http://127.0.0.1:" + std::to_wstring(port) + L"/");
}

bool Task::start(const Text &title, const Text &command, Args args)
{
    if (process) { notify(W(L"Задача уже запущена: ", L"That task is already running: ") + name); return false; }
    if (command != L"pack" && !exists(app.root + L"\\game\\csgo\\pak01_dir.vpk"))
    {
        error(W(L"Укажите папку CS2 в настройках.", L"Set the CS2 folder in the settings."));
        return false;
    }
    Text exe = app.dir + L"\\tools\\gc_tools\\gc_tools.exe";
    args.insert(args.begin(), command);
    args.insert(args.end(), {L"--data", app.data});
    if (command != L"pack") args.insert(args.end(), {L"--cs2", app.root});
    if (!exists(exe))
    {
        const Text script = app.dir + L"\\..\\tools\\gui_tools.py";
        wchar_t python[32768]{};
        DWORD length = SearchPathW(nullptr, L"python.exe", nullptr, DWORD(std::size(python)), python, nullptr);
        if (!exists(script) || !length || length >= std::size(python))
        {
            error(W(L"Не найден комплект инструментов:\n", L"The tools bundle is missing:\n") + exe);
            return false;
        }
        exe = python;
        args.insert(args.begin(), {L"-u", script});
    }
    Text line = commandLine(exe, args);
    SECURITY_ATTRIBUTES attrs{sizeof(attrs), nullptr, TRUE};
    Handle childIn, childOut;
    if (!CreatePipe(&childIn.value, &input.value, &attrs, 0) ||
        !SetHandleInformation(input.value, HANDLE_FLAG_INHERIT, 0) ||
        !CreatePipe(&output.value, &childOut.value, &attrs, 0) ||
        !SetHandleInformation(output.value, HANDLE_FLAG_INHERIT, 0))
    {
        DWORD reason = GetLastError();
        input.reset();
        output.reset();
        error(systemError(reason));
        return false;
    }
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = childIn.value;
    si.hStdOutput = si.hStdError = childOut.value;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), line.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                        app.dir.c_str(), &si, &pi))
    {
        DWORD reason = GetLastError();
        input.reset();
        output.reset();
        error(systemError(reason));
        return false;
    }
    CloseHandle(pi.hThread);
    process.reset(pi.hProcess);
    name = title;
    port = 0;
    log.clear();
    stopping = false;
    notify(title + W(L" · запуск…", L" · starting…"));
    return true;
}

void Task::update()
{
    if (!process) return;
    DWORD bytes{};
    while (PeekNamedPipe(output.value, nullptr, 0, nullptr, &bytes, nullptr) && bytes)
    {
        char buf[4096];
        DWORD n{};
        if (!ReadFile(output.value, buf, bytes < sizeof(buf) ? bytes : DWORD(sizeof(buf)), &n, nullptr) || !n) break;
        log.append(buf, n);
        if (log.size() > 32768) log.erase(0, log.size() - 32768);
    }
    if (WaitForSingleObject(process.value, 0) == WAIT_OBJECT_0)
    {
        DWORD code{};
        GetExitCodeProcess(process.value, &code);
        process.reset();
        input.reset();
        output.reset();
        port = 0;
        if (code)
            error(name + W(L" · код ", L" · exit code ") + std::to_wstring(code) + L"\n" + utf8(log.substr(log.size() > 1600 ? log.size() - 1600 : 0)));
        else notify(name + (stopping ? W(L" · закрыт", L" · closed") : W(L" · готово", L" · done")));
        return;
    }
    if (port || stopping || this == &app.build) return;
    constexpr std::string_view marker = "GC_READY ";
    size_t pos = log.rfind(marker);
    if (pos == std::string::npos || (pos && log[pos - 1] != '\n')) return;
    pos += marker.size();
    size_t end = log.find_first_of("\r\n", pos);
    if (end == std::string::npos) return;
    int number{};
    auto parsed = std::from_chars(log.data() + pos, log.data() + end, number);
    if (parsed.ec != std::errc{} || parsed.ptr != log.data() + end || number < 1 || number > 65535) return;
    port = number;
    notify(name + W(L" · открыт в браузере", L" · opened in the browser"));
    browse(port);
}

void openEditor(Task &task)
{
    if (task.process)
    {
        if (task.port && !task.stopping) browse(task.port);
        else notify(task.name + (task.stopping ? W(L" · закрывается…", L" · closing…")
                                       : W(L" · запуск…", L" · starting…")));
        return;
    }
    Args args{L"--managed"};
    if (&task == &app.music)
    {
        Text track = pick(false, W(L"Выберите трек для музыкального набора", L"Choose the track for the music kit"));
        if (track.empty()) return;
        Text file = track.substr(track.find_last_of(L"\\/") + 1);
        args.insert(args.end(), {L"--cutter", L"--mp3", track, L"--name", file.substr(0, file.rfind('.'))});
        task.start(W(L"Нарезка музыки", L"Music cutter"), L"music", args);
    }
    else if (&task == &app.skin) task.start(L"Skin Editor", L"skin", args);
    else task.start(L"Weapon Editor", L"weapon", args);
}

void shutdownEditors()
{
    for (auto *editor : app.editors)
    {
        editor->stopping = true;
        editor->input.reset();
    }
}

void pack()
{
    Text mods = app.data + L"\\mods";
    Text folder = pick(true, W(L"Выберите папку мода", L"Choose the mod folder"), mods);
    if (folder.empty()) return;
    size_t slash = folder.find_last_of(L'\\');
    if (slash == Text::npos || _wcsicmp(folder.substr(0, slash).c_str(), mods.c_str()) || !exists(folder + L"\\mod.txt"))
        return error(W(L"Выберите мод с mod.txt из папки:\n", L"Choose a mod folder with mod.txt in it:\n") + mods);
    Text out = pick(true, W(L"Куда сохранить ZIP?", L"Where should the ZIP go?"));
    if (out.empty()) return;
    Text name = folder.substr(slash + 1);
    if (!_wcsnicmp((out + L"\\").c_str(), (folder + L"\\").c_str(), folder.size() + 1))
        return error(W(L"Сохраните архив вне папки мода.", L"Save the archive outside the mod folder."));
    if (exists(out + L"\\" + name + L".zip") &&
        MessageBoxW(app.window, W(L"Заменить существующий ZIP?", L"Replace the existing ZIP?"),
                    L"CS2_GC", MB_YESNO | MB_DEFBUTTON2) != IDYES) return;
    app.build.start(W(L"Упаковка мода", L"Packing the mod"), L"pack", {name, L"--out", out});
}

void bots(const Text &level)
{
    if (app.game.process) return error(W(L"Закройте игру перед изменением мода ботов.",
                                         L"Close the game before changing the bot mod."));
    if (MessageBoxW(app.window, W(L"Создать или обновить мод bots для всех режимов? Изменения применятся при запуске с модами.",
                                      L"Create or update the bots mod for every mode? It applies the next time the game runs with mods."),
                    L"CS2_GC", MB_YESNO) == IDYES)
        app.build.start(W(L"Сложность ботов", L"Bot difficulty"), L"bots", {L"--difficulty", level});
}
}
