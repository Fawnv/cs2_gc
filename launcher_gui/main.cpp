#include "gui.h"
#include "release_version.h"
#include <windowsx.h>
#include <objidl.h>
#include <gdiplus.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <memory>

namespace gui
{
enum class Page { Home, Tools, Settings, Bots };
static Page page = Page::Home;
static constexpr wchar_t windowClass[] = L"CS2GC_Launcher_Window";
static int selected = -1, pressed = -1;
static float scale = 1, fade = 1;
// one entry per menu row; the window buttons have their own ids
static std::array<float, 10> highlight{};
static constexpr int MinimizeId = 100;
static constexpr int CloseId = 101;
static ULONGLONG messageUntil{};
using Clock = std::chrono::steady_clock;
static Clock::time_point pageStart, lastFrame;
static Handle frameTimer;
static bool animating{};

static void startAnimation()
{
    if (animating) return;
    lastFrame = Clock::now();
    animating = true;
    if (frameTimer)
    {
        MONITORINFOEXW monitor{};
        monitor.cbSize = sizeof(monitor);
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        int hz = 60;
        if (GetMonitorInfoW(MonitorFromWindow(app.window, MONITOR_DEFAULTTONEAREST), &monitor) &&
            EnumDisplaySettingsW(monitor.szDevice, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1)
            hz = std::clamp(int(mode.dmDisplayFrequency), 60, 240);
        LARGE_INTEGER first{};
        first.QuadPart = -10000;
        if (SetWaitableTimer(frameTimer.value, &first, 1000 / hz, nullptr, nullptr, FALSE)) return;
        frameTimer.reset();
    }
    SetTimer(app.window, 2, 10, nullptr);
}

void notify(const Text &message)
{
    app.status = message;
    messageUntil = GetTickCount64() + 4500;
    InvalidateRect(app.window, nullptr, FALSE);
}

void error(const Text &message)
{
    notify(W(L"Не удалось выполнить действие", L"That didn't work"));
    MessageBoxW(app.window, message.c_str(), L"CS2_GC", MB_ICONWARNING | MB_OK);
}

static Text title();

static void show(Page next)
{
    page = next;
    selected = -1;
    highlight.fill(0);
    pageStart = Clock::now();
    fade = 0.25f;
    // the taskbar and the tests can tell the pages apart
    SetWindowTextW(app.window, title().c_str());
    startAnimation();
    InvalidateRect(app.window, nullptr, FALSE);
}

static void selectItem(int index)
{
    if (selected == index) return;
    selected = index;
    startAnimation();
}

static void animate()
{
    const auto now = Clock::now();
    float delta = std::chrono::duration<float>(now - lastFrame).count();
    lastFrame = now;
    float p = std::min(1.f, std::chrono::duration<float>(now - pageStart).count() / .16f);
    fade = 1.f - .75f * (1.f - p) * (1.f - p);
    const float weight = 1.f - std::exp(-delta / .040f);
    bool more = fade < 1;
    for (int i = 0; i < int(highlight.size()); ++i)
    {
        float target = i == selected ? 1.f : 0.f;
        float &t = highlight[i];
        t += (target - t) * weight;
        if (std::abs(t - target) < .005f) t = target;
        else more = true;
    }
    if (!more)
    {
        animating = false;
        if (frameTimer) CancelWaitableTimer(frameTimer.value);
        else KillTimer(app.window, 2);
    }
    InvalidateRect(app.window, nullptr, FALSE);
}

static bool haveEditors()
{
    for (auto *task : app.editors) if (task->process) return true;
    return false;
}

static int count()
{
    switch (page)
    {
    case Page::Home: return 8;
    case Page::Tools: return 7;
    case Page::Settings: return 10;
    case Page::Bots: return 5;
    }
    return 0;
}

static float row(int index)
{
    if (page == Page::Home) return 115.f + 44 * index + (index >= 3 ? 22 : 0) + (index >= 6 ? 22 : 0);
    if (page == Page::Bots) return 181.f + 48 * index + (index == 4 ? 34 : 0);
    if (page == Page::Settings) return 110.f + 37 * index + (index >= 2 ? 10 : 0) + (index >= 6 ? 10 : 0);
    return 133.f + 47 * index + (index == 6 ? 28 : 0);
}

static Text title()
{
    switch (page)
    {
    case Page::Home: return L"CS2_GC";
    case Page::Settings: return W(L"Настройки", L"Settings");
    case Page::Tools: return W(L"Другие инструменты", L"Other tools");
    case Page::Bots: return W(L"Сложность ботов", L"Bot difficulty");
    }
    return {};
}

static Args labels()
{
    switch (page)
    {
    case Page::Home:
        return {W(L"Запустить GC с модами", L"Play with mods"), W(L"Запустить GC без модов", L"Play without mods"),
                W(L"Моды", L"Mods"),
                W(L"Открыть Skin Editor", L"Open Skin Editor"), W(L"Открыть Weapon Editor", L"Open Weapon Editor"),
                W(L"Другие инструменты", L"Other tools"), W(L"Настройки", L"Settings"), W(L"Выход", L"Quit")};
    case Page::Tools:
        return {W(L"Редактор инвентаря", L"Inventory editor"), W(L"Нарезка музыки", L"Music cutter"),
                W(L"Сложность ботов", L"Bot difficulty"), W(L"Упаковать мод в ZIP", L"Pack a mod to ZIP"),
                W(L"Открыть папку модов", L"Open the mods folder"), W(L"Закрыть редакторы", L"Close the editors"),
                W(L"Назад", L"Back")};
    case Page::Settings:
        return {W(L"Выбрать папку CS2", L"Choose the CS2 folder"), W(L"Найти CS2 в Steam", L"Find CS2 in Steam"),
                app.console ? W(L"Консоль: вкл.", L"Console: on") : W(L"Консоль: выкл.", L"Console: off"),
                app.novid ? W(L"Пропускать заставку: да", L"Skip the intro: yes") : W(L"Пропускать заставку: нет", L"Skip the intro: no"),
                app.nativeMods ? W(L"Нативные моды: вкл.", L"Native mods: on")
                               : W(L"Нативные моды: выкл.", L"Native mods: off"),
                app.allowUntrustedNativeMods ? W(L"Недоверенные нативные моды: вкл.", L"Untrusted native mods: on")
                               : W(L"Недоверенные нативные моды: выкл.", L"Untrusted native mods: off"),
                Text(W(L"Язык: ", L"Language: ")) + LanguageName(lang),
                W(L"Открыть config.txt", L"Open config.txt"), W(L"Открыть папку данных", L"Open the data folder"),
                W(L"Назад", L"Back")};
    case Page::Bots:
        return {W(L"Лёгкие", L"Easy"), W(L"Обычные", L"Normal"), W(L"Сложные", L"Hard"), W(L"Эксперты", L"Expert"),
                W(L"Назад", L"Back")};
    }
    return {};
}

static int hit(int x, int y)
{
    float px = x / scale, py = y / scale;
    if (py <= 46 && px >= 710) return px < 755 ? MinimizeId : CloseId;
    if (px > 107 && px < 693)
        for (int i = 0; i < count(); ++i) if (std::abs(py - row(i)) <= 20) return i;
    return -1;
}

struct PaintCache
{
    Gdiplus::FontFamily geometric{L"Century Gothic"}, light{L"Segoe UI Light"};
    const Gdiplus::FontFamily *family = geometric.IsAvailable() ? &geometric : &light;
    BITMAPINFO info{};
    std::vector<BYTE> pixels;
    std::unique_ptr<Gdiplus::Bitmap> buffer;
    std::array<Gdiplus::GraphicsPath, 12> outlines;
    Args strings;
    Page current = Page::Home;

    void resize(int width, int height)
    {
        auto &header = info.bmiHeader;
        if (header.biWidth == width && header.biHeight == -height) return;
        header.biSize = sizeof(header);
        header.biWidth = width;
        header.biHeight = -height; // top-down rows shared with GDI+
        header.biPlanes = 1;
        header.biBitCount = 32;
        header.biCompression = BI_RGB;
        buffer.reset();
        pixels.resize(size_t(width) * height * 4);
        buffer = std::make_unique<Gdiplus::Bitmap>(width, height, width * 4, PixelFormat32bppPARGB, pixels.data());
    }
};
static std::unique_ptr<PaintCache> cache;

static void paint(HWND window, HDC dc)
{
    using namespace Gdiplus;
    RECT rect{};
    GetClientRect(window, &rect);
    if (rect.right <= 0 || rect.bottom <= 0) return;
    cache->resize(rect.right, rect.bottom);
    Graphics g(cache->buffer.get());
    g.Clear(Color(38, 38, 38));
    g.ScaleTransform(scale, scale);
    g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    const FontFamily *family = cache->family;
    auto text = [&](const Text &s, float y, float size, Color color, bool left = false) {
        Font font(family, size, FontStyleRegular, UnitPixel);
        StringFormat format;
        format.SetAlignment(left ? StringAlignmentNear : StringAlignmentCenter);
        format.SetLineAlignment(StringAlignmentCenter);
        format.SetTrimming(StringTrimmingEllipsisPath);
        format.SetFormatFlags(StringFormatFlagsNoWrap);
        SolidBrush brush(color);
        g.DrawString(s.c_str(), -1, &font, RectF(11, y - 32, 778, 64), &format, &brush);
    };
    text(title(), 32, 38, Color(250, 250, 250));
    if (page == Page::Settings)
        text(app.root.empty() ? W(L"CS2 не найдена", L"CS2 not found") : app.root, 78, 16, Color(185, 185, 185));
    Args items = labels();
    // Scale fixed outlines about their centres: hinted text would snap at each integer font size.
    if (cache->current != page || cache->strings != items)
    {
        cache->current = page;
        cache->strings = items;
        StringFormat format;
        format.SetAlignment(StringAlignmentCenter);
        format.SetLineAlignment(StringAlignmentCenter);
        for (int i = 0; i < int(items.size()); ++i)
        {
            auto &path = cache->outlines[i];
            path.Reset();
            path.AddString(items[i].c_str(), -1, family, FontStyleRegular, page == Page::Home ? 36.f : 33.f,
                           PointF(0, 0), &format);
        }
    }
    for (int i = 0; i < int(items.size()); ++i)
    {
        float t = highlight[i];
        float zoom = 1.f + t * .027f;
        Color color(BYTE(255 * fade), BYTE(245 + 10 * t), BYTE(245 - 54 * t), BYTE(245 - 132 * t));
        if (app.game.process && page == Page::Home && i < 2) color = Color(130, 130, 130);
        if (pressed == i) color = Color(255, 161, 77);
        SolidBrush ink(color);
        auto state = g.Save();
        g.TranslateTransform(400.f, row(i));
        g.ScaleTransform(zoom, zoom);
        g.FillPath(&ink, &cache->outlines[i]);
        g.Restore(state);
    }
    Pen minPen(Color(BYTE(145 + 110 * highlight[MinimizeId % highlight.size()]), 245, 245, 245), 1.4f);
    Pen closePen(Color(BYTE(145 + 110 * highlight[CloseId % highlight.size()]), 245, 245, 245), 1.4f);
    g.DrawLine(&minPen, 725, 24, 739, 24);
    g.DrawLine(&closePen, 771, 17, 783, 29);
    g.DrawLine(&closePen, 783, 17, 771, 29);
    Text status = app.status;
    if (status.empty() && app.game.process)
        status = app.game.mods ? W(L"GC запущен с модами · -insecure", L"GC is running with mods · -insecure")
                               : W(L"GC запущен без модов · -insecure", L"GC is running without mods · -insecure");
    if (!status.empty()) text(status, 521, 18, Color(228, 194, 150));
    text(L"cs2_gc v. " CS2_GC_VERSION_WIDE L" by wr4th", 574, 26, Color(236, 236, 236), true);
    g.Flush(FlushIntentionSync);
    SetDIBitsToDevice(dc, 0, 0, rect.right, rect.bottom, 0, 0, 0, rect.bottom,
                      cache->pixels.data(), &cache->info, DIB_RGB_COLORS);
}

static bool save(const wchar_t *key, const Text &value)
{
    // Seed a new profile with the UTF-16 BOM for paths containing non-ANSI characters.
    if (!exists(app.ini))
    {
        Handle file(CreateFileW(app.ini.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr));
        DWORD n{};
        if (file) WriteFile(file.value, "\xff\xfe", 2, &n, nullptr);
    }
    if (WritePrivateProfileStringW(L"Launcher", key, value.c_str(), app.ini.c_str())) return true;
    error(W(L"Не удалось сохранить launcher.ini", L"Couldn't save launcher.ini"));
    return false;
}

static bool save(const wchar_t *key, const Text &value);

static void settings(int i)
{
    if (i <= 1)
    {
        if (app.game.process || haveEditors() || app.build.process)
            return error(W(L"Сначала закройте игру и редакторы.", L"Close the game and the editors first."));
        Text path = i == 0 ? pick(true, W(L"Выберите Counter-Strike Global Offensive", L"Choose Counter-Strike Global Offensive"), app.root)
                           : findGame();
        if (!i && path.empty()) return;
        if (path.empty() || !exists(path + L"\\game\\csgo\\pak01_dir.vpk"))
            return error(W(L"В этой папке не найдена CS2.", L"CS2 isn't in that folder."));
        if (save(L"CS2", path)) app.root = path;
    }
    else if (i == 2 && save(L"Console", app.console ? L"0" : L"1")) app.console = !app.console;
    else if (i == 3 && save(L"NoVid", app.novid ? L"0" : L"1")) app.novid = !app.novid;
    else if (i == 4)
    {
        if (!setNativeMods(!app.nativeMods))
            return error(W(L"Не удалось сохранить native_mods в config.txt. Закройте игру и проверьте доступ к файлу.",
                           L"Couldn't save native_mods to config.txt. Close the game and check file access."));
    }
    else if (i == 5)
    {
        if (!app.allowUntrustedNativeMods && MessageBoxW(app.window,
                W(L"Нативные моды — это DLL-файлы, которые выполняют произвольный код внутри CS2. Они могут содержать вирусы и причинить вред компьютеру. Включайте эту функцию только для DLL из источников, которым доверяете. Разрешить запуск недоверенных DLL?",
                  L"Native mods are DLL files that run arbitrary code inside CS2. They may contain viruses and harm your computer. Only enable this for DLLs from sources you trust. Allow untrusted DLLs?"),
                L"CS2_GC", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) return;
        if (!setAllowUntrustedNativeMods(!app.allowUntrustedNativeMods))
            return error(W(L"Не удалось сохранить allow_untrusted_native_mods в config.txt. Закройте игру и проверьте доступ к файлу.",
                           L"Couldn't save allow_untrusted_native_mods to config.txt. Close the game and check file access."));
    }
    else if (i == 6)
    {
        Lang next = lang == Lang::Ru ? Lang::En : Lang::Ru;
        if (!save(L"Language", next == Lang::Ru ? L"ru" : L"en")) return;
        lang = next;
        cache->strings.clear();
        SetWindowTextW(app.window, title().c_str());
        InvalidateRect(app.window, nullptr, FALSE);
    }
    else if (i == 7) open(app.data + L"\\config.txt");
    else if (i == 8) open(app.data);
    InvalidateRect(app.window, nullptr, FALSE);
}

static void back()
{
    if (page == Page::Home) PostMessageW(app.window, WM_CLOSE, 0, 0);
    else show(page == Page::Bots ? Page::Tools : Page::Home);
}

static void activate(int i)
{
    if (app.quitting) return;
    if (i == MinimizeId) { ShowWindow(app.window, SW_MINIMIZE); return; }
    if (i == CloseId) { PostMessageW(app.window, WM_CLOSE, 0, 0); return; }
    if (i < 0 || i >= count()) return;
    if (i == count() - 1) return back();
    if (page == Page::Home)
    {
        if (i < 2) app.game.launch(i == 0);
        else if (i == 2) showMods();
        else if (i == 3) openEditor(app.skin);
        else if (i == 4) openEditor(app.weapon);
        else show(i == 5 ? Page::Tools : Page::Settings);
    }
    else if (page == Page::Settings) settings(i);
    else if (page == Page::Tools)
    {
        if (i == 0) app.game.inventory();
        if (i == 1) openEditor(app.music);
        if (i == 2) show(Page::Bots);
        if (i == 3) pack();
        if (i == 4) open(app.data + L"\\mods");
        if (i == 5)
        {
            if (!haveEditors()) return notify(W(L"Редакторы не запущены", L"No editors are running"));
            if (MessageBoxW(app.window, W(L"Закрыть серверы редакторов? Сохраните изменения в браузере.",
                                          L"Close the editor servers? Save your work in the browser first."),
                            L"CS2_GC", MB_YESNO | MB_DEFBUTTON2) == IDYES) shutdownEditors();
        }
    }
    else
    {
        constexpr const wchar_t *levels[]{L"easy", L"normal", L"hard", L"expert"};
        bots(levels[i]);
    }
}

static void tick(HWND w)
{
    app.game.update();
    for (auto *task : app.editors) task->update();
    app.build.update();
    if (app.quitting && !haveEditors() && !app.build.process) { DestroyWindow(w); return; }
    if (!app.status.empty() && GetTickCount64() >= messageUntil)
    {
        app.status.clear();
        InvalidateRect(w, nullptr, FALSE);
    }
}

static LRESULT CALLBACK windowProc(HWND w, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_PRINTCLIENT: paint(w, HDC(wp)); return 0;
    case WM_PAINT:
    {
        PAINTSTRUCT ps{};
        paint(w, BeginPaint(w, &ps));
        EndPaint(w, &ps);
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_SIZE:
        if (wp != SIZE_MINIMIZED) scale = std::min(LOWORD(lp) / 800.f, HIWORD(lp) / 600.f);
        return 0;
    case WM_DPICHANGED:
    {
        auto r = reinterpret_cast<RECT *>(lp);
        SetWindowPos(w, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER);
        return 0;
    }
    case WM_MOUSEMOVE:
    {
        TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, w};
        TrackMouseEvent(&track);
        selectItem(hit(GET_X_LPARAM(lp), GET_Y_LPARAM(lp)));
        SetCursor(LoadCursorW(nullptr, selected >= 0 ? IDC_HAND : IDC_ARROW));
        return 0;
    }
    case WM_MOUSELEAVE: selectItem(-1); return 0;
    case WM_LBUTTONDOWN:
        pressed = hit(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
        if (pressed == -1) return SendMessageW(w, WM_NCLBUTTONDOWN, HTCAPTION, GetMessagePos());
        SetCapture(w);
        InvalidateRect(w, nullptr, FALSE);
        return 0;
    case WM_CAPTURECHANGED: pressed = -1; return 0;
    case WM_LBUTTONUP:
    {
        int item = std::exchange(pressed, -1);
        ReleaseCapture();
        InvalidateRect(w, nullptr, FALSE);
        if (item == hit(GET_X_LPARAM(lp), GET_Y_LPARAM(lp))) activate(item);
        return 0;
    }
    case WM_KEYDOWN:
        if (wp == VK_UP || wp == VK_DOWN || wp == VK_TAB)
        {
            bool up = wp == VK_UP || (wp == VK_TAB && GetKeyState(VK_SHIFT) < 0);
            int i = selected >= 0 && selected < count() ? selected : (up ? 0 : -1);
            selectItem((i + count() + (up ? -1 : 1)) % count());
        }
        else if (!(lp & (1 << 30)))
        {
            if (wp == VK_ESCAPE) back();
            if (wp == VK_RETURN || wp == VK_SPACE) activate(selected);
        }
        return 0;
    case WM_TIMER:
        if (wp == 2) animate();
        else tick(w);
        return 0;
    case WM_CLOSE:
        if (app.game.process) { ShowWindow(w, SW_MINIMIZE); return 0; }
        if (app.quitting) return 0;
        if (haveEditors() && MessageBoxW(w, W(L"Сохраните работу в браузере. Закрыть редакторы и выйти?",
                                              L"Save your work in the browser. Close the editors and quit?"),
                                          L"CS2_GC", MB_YESNO | MB_DEFBUTTON2) != IDYES) return 0;
        app.quitting = true;
        shutdownEditors();
        notify(W(L"Завершение работы…", L"Closing…"));
        return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show)
{
    using namespace gui;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    Handle mutex(CreateMutexW(nullptr, FALSE, L"Local\\CS2GC_Launcher_Window"));
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS)
    {
        HWND other = FindWindowW(windowClass, nullptr);
        if (other) { ShowWindow(other, SW_RESTORE); SetForegroundWindow(other); }
        return 0;
    }
    wchar_t path[32768]{};
    if (!GetModuleFileNameW(nullptr, path, DWORD(std::size(path)))) return 1;
    app.dir = path;
    app.dir.resize(app.dir.find_last_of(L'\\'));
    app.ini = app.dir + L"\\launcher.ini";
    app.data = app.dir + L"\\cs2_gc";
    loadNativeModSettings();
    GetPrivateProfileStringW(L"Launcher", L"CS2", L"", path, DWORD(std::size(path)), app.ini.c_str());
    app.root = *path ? Text(path) : findGame();
    app.console = GetPrivateProfileIntW(L"Launcher", L"Console", 0, app.ini.c_str()) != 0;
    app.novid = GetPrivateProfileIntW(L"Launcher", L"NoVid", 0, app.ini.c_str()) != 0;
    // the system speaks for the first start; after that the choice is in launcher.ini
    wchar_t saved[8]{};
    GetPrivateProfileStringW(L"Launcher", L"Language", L"", saved, DWORD(std::size(saved)), app.ini.c_str());
    if (!_wcsicmp(saved, L"en")) lang = Lang::En;
    else if (!_wcsicmp(saved, L"ru")) lang = Lang::Ru;
    else lang = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_RUSSIAN ? Lang::Ru : Lang::En;
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 1;
    Gdiplus::GdiplusStartupInput start;
    ULONG_PTR token{};
    if (Gdiplus::GdiplusStartup(&token, &start, nullptr) != Gdiplus::Ok) return 1;
    cache = std::make_unique<PaintCache>();
    frameTimer.reset(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                            TIMER_MODIFY_STATE | SYNCHRONIZE));
    WNDCLASSW wc{};
    wc.hInstance = instance;
    wc.lpfnWndProc = windowProc;
    wc.lpszClassName = windowClass;
    wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(1));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&wc);
    RECT area{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &area, 0);
    float factor = std::min({GetDpiForSystem() / 96.f, (area.right - area.left) / 800.f, (area.bottom - area.top) / 600.f});
    int width = int(800 * factor), height = int(600 * factor);
    app.window = CreateWindowExW(WS_EX_APPWINDOW, windowClass, L"CS2_GC", WS_POPUP | WS_MINIMIZEBOX | WS_SYSMENU,
                                 (area.left + area.right - width) / 2, (area.top + area.bottom - height) / 2,
                                 width, height, nullptr, nullptr, instance, nullptr);
    if (!app.window) return 1;
    SetTimer(app.window, 1, 150, nullptr);
    ShowWindow(app.window, show);
    MSG msg{};
    for (;;)
    {
        if (animating && frameTimer)
        {
            DWORD ready = MsgWaitForMultipleObjectsEx(1, &frameTimer.value, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            if (ready == WAIT_OBJECT_0) animate();
            if (!PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) continue;
            if (msg.message == WM_QUIT) break;
        }
        else if (GetMessageW(&msg, nullptr, 0, 0) <= 0) break;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    cache.reset();
    Gdiplus::GdiplusShutdown(token);
    CoUninitialize();
    return int(msg.wParam);
}
