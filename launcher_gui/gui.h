#pragma once

#include <windows.h>
#include <array>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gui
{
using Text = std::wstring;
using Args = std::vector<Text>;

// the launcher's own language, saved in launcher.ini; the first start takes it from Windows
enum class Lang
{
    Ru,
    En,
};
inline Lang lang = Lang::Ru;

// every user-visible string goes through here: W(russian, english)
inline const wchar_t *W(const wchar_t *ru, const wchar_t *en)
{
    return lang == Lang::Ru ? ru : en;
}
inline const wchar_t *LanguageName(Lang value)
{
    return value == Lang::Ru ? L"Русский" : L"English";
}

struct Handle
{
    HANDLE value{};
    explicit Handle(HANDLE h = nullptr) : value(h == INVALID_HANDLE_VALUE ? nullptr : h) {}
    Handle(const Handle &) = delete;
    Handle &operator=(const Handle &) = delete;
    ~Handle() { reset(); }
    void reset(HANDLE h = nullptr)
    {
        if (value) CloseHandle(value);
        value = h;
    }
    explicit operator bool() const { return value != nullptr; }
};

struct Task
{
    Handle process, input, output;
    std::string log;
    Text name;
    int port{};
    bool stopping{};
    bool start(const Text &title, const Text &command, Args args);
    void update();
};

struct Session
{
    Handle process;
    Text copy;
    DWORD pid{};
    int port{};
    bool mods{};
    void launch(bool enable);
    void update();
    void inventory();
};

struct App
{
    HWND window{};
    Text dir, data, root, ini, status;
    bool console{}, novid{}, nativeMods{true}, allowUntrustedNativeMods{};
    Session game;
    Task skin, weapon, music, build;
    std::array<Task *, 3> editors{&skin, &weapon, &music};
    bool quitting{};
};
inline App app;

bool exists(const Text &path);
Text utf8(std::string_view bytes);
Text systemError(DWORD code);
Text commandLine(const Text &exe, const Args &args);
Text findGame();
Text pick(bool folder, const wchar_t *title, const Text &start = {});
void notify(const Text &message);
void error(const Text &message);
void open(const Text &path);
void browse(int port);
void openEditor(Task &task);
void pack();
void showMods();
void bots(const Text &level);
void shutdownEditors();
void loadNativeModSettings();
bool setNativeMods(bool enabled);
bool setAllowUntrustedNativeMods(bool enabled);
}
