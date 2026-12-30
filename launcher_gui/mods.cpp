#include "gui.h"
#include "resource.h"
#include "mod_loader.h"
#include "native_mods.h"
#include <commctrl.h>
#include <cstdio>
#include <format>
#include <future>
#include <thread>
#include <variant>
#include "platform.h"

namespace gui
{
namespace
{
// CSForge mods use UTF-8 folder names. Native mods use Windows DLL filenames.
using ModKey = std::variant<std::string, std::wstring>;
constexpr UINT_PTR NativeModsTimer = 1;

struct ModsDialog
{
    HWND list{};
    std::vector<ModKey> rows;
    std::future<std::vector<NativeMods::NativeModInfo>> nativeMods;
    bool updating{ true };
};

const wchar_t *trustLabel(NativeMods::Trust trust)
{
    if (trust == NativeMods::Trust::Trusted)
        return W(L"✓ Доверенный", L"✓ Trusted");
    if (trust == NativeMods::Trust::Unknown)
        return W(L"Не удалось подтвердить доверие", L"Can't be trusted");
    return app.allowUntrustedNativeMods
        ? W(L"Недоверенный", L"Untrusted")
        : W(L"Недоверенный (заблокирован)", L"Untrusted (blocked)");
}

void addRow(ModsDialog &state, ModKey key, Text name, const wchar_t *type, const wchar_t *trust, bool enabled)
{
    LVITEMW item{};
    item.mask = LVIF_TEXT;
    item.iItem = static_cast<int>(state.rows.size());
    item.pszText = name.data();
    const int index = ListView_InsertItem(state.list, &item);
    if (index < 0) return;
    state.rows.push_back(std::move(key));
    ListView_SetItemText(state.list, index, 1, const_cast<wchar_t *>(type));
    ListView_SetItemText(state.list, index, 2, const_cast<wchar_t *>(trust));
    ListView_SetCheckState(state.list, index, enabled);
}

void addNativeMods(HWND dialog, ModsDialog &state, const std::vector<NativeMods::NativeModInfo> &mods)
{
    state.updating = true;
    for (const auto &mod : mods)
    {
        addRow(state, mod.filename, mod.filename, W(L"Нативный", L"Native"), trustLabel(mod.trust), mod.enabled);
    }
    SetDlgItemTextW(dialog, IDC_MODS_HINT, state.rows.empty()
        ? W(L"Установленные моды не найдены.", L"No installed mods found.")
        : W(L"Флажок разрешает загрузку при следующем запуске.", L"Check a mod to enable it at the next launch."));
    state.updating = false;
}

void populate(HWND dialog, ModsDialog &state)
{
    SetWindowTextW(dialog, W(L"Моды", L"Mods"));
    SetDlgItemTextW(dialog, IDOK, W(L"Закрыть", L"Close"));
    state.list = GetDlgItem(dialog, IDC_MODS_LIST);
    ListView_SetExtendedListViewStyle(state.list, LVS_EX_CHECKBOXES | LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    RECT rect{};
    GetClientRect(state.list, &rect);
    const int width = rect.right - GetSystemMetricsForDpi(SM_CXVSCROLL, GetDpiForWindow(dialog));
    const wchar_t *headers[]{ W(L"Мод", L"Mod"), W(L"Тип", L"Type"), W(L"Доверие к DLL", L"DLL trust") };
    const int widths[]{ width * 45 / 100, width * 17 / 100, width * 38 / 100 };
    for (int i = 0; i < 3; ++i)
    {
        LVCOLUMNW column{};
        column.mask = LVCF_TEXT | LVCF_WIDTH;
        column.pszText = const_cast<wchar_t *>(headers[i]);
        column.cx = widths[i];
        ListView_InsertColumn(state.list, i, &column);
    }

    const Text gameDir = app.root.empty() ? Text{} : app.root + L"\\game\\csgo";
    Platform::SetPaths(nullptr, gameDir.c_str(), app.data.c_str());
    loadNativeModSettings();
    for (const auto &mod : ModLoader::ListMods())
    {
        Text name = utf8(mod.name.empty() ? mod.folder : mod.name);
        if (!mod.name.empty() && mod.name != mod.folder) name += L" (" + utf8(mod.folder) + L")";
        addRow(state, mod.folder, std::move(name), L"CSForge", L"", mod.enabled);
    }
    if (!state.rows.empty()) ListView_SetItemState(state.list, 0, LVIS_FOCUSED, LVIS_FOCUSED);
    state.updating = false;

    SetDlgItemTextW(dialog, IDC_MODS_HINT, W(L"Проверяем доверие к DLL…", L"Checking DLL trust…"));
    const std::filesystem::path dataDir{ app.data };
    if (SetTimer(dialog, NativeModsTimer, 50, nullptr))
    {
        std::packaged_task task([dataDir] { return NativeMods::List(dataDir); });
        state.nativeMods = task.get_future();
        std::thread(std::move(task)).detach();
    }
    else
    {
        addNativeMods(dialog, state, NativeMods::List(dataDir));
    }
}

void changeEnabled(HWND dialog, ModsDialog &state, const NMLISTVIEW &change)
{
    if (state.updating || !(change.uChanged & LVIF_STATE) || change.iItem < 0
        || static_cast<size_t>(change.iItem) >= state.rows.size()) return;
    const UINT before = change.uOldState & LVIS_STATEIMAGEMASK;
    const UINT after = change.uNewState & LVIS_STATEIMAGEMASK;
    if (!before || !after || before == after) return;

    const bool enabled = after == INDEXTOSTATEIMAGEMASK(2);
    const auto &key = state.rows[change.iItem];
    std::string details;
    bool saved;
    if (const auto *folder = std::get_if<std::string>(&key))
        saved = ModLoader::SetModEnabled(*folder, enabled, details);
    else
        saved = NativeMods::SetEnabled(std::get<std::wstring>(key), enabled);
    if (saved) return;

    state.updating = true;
    ListView_SetCheckState(state.list, change.iItem, before == INDEXTOSTATEIMAGEMASK(2));
    state.updating = false;
    Text message = W(L"Не удалось сохранить состояние мода.", L"Couldn't save the mod setting.");
    if (!details.empty()) message += L"\n" + utf8(details);
    MessageBoxW(dialog, message.c_str(), W(L"Моды", L"Mods"), MB_OK | MB_ICONWARNING);
}

INT_PTR CALLBACK modsProc(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam)
{
    if (message == WM_INITDIALOG)
    {
        auto &state = *reinterpret_cast<ModsDialog *>(lParam);
        SetWindowLongPtrW(dialog, DWLP_USER, lParam);
        populate(dialog, state);
        return TRUE;
    }
    if (message == WM_TIMER && wParam == NativeModsTimer)
    {
        auto &state = *reinterpret_cast<ModsDialog *>(GetWindowLongPtrW(dialog, DWLP_USER));
        if (state.nativeMods.valid() && state.nativeMods.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
        {
            KillTimer(dialog, NativeModsTimer);
            addNativeMods(dialog, state, state.nativeMods.get());
        }
        return TRUE;
    }
    if (message == WM_NOTIFY)
    {
        const auto *header = reinterpret_cast<const NMHDR *>(lParam);
        auto *state = reinterpret_cast<ModsDialog *>(GetWindowLongPtrW(dialog, DWLP_USER));
        if (state && header->idFrom == IDC_MODS_LIST && header->code == LVN_ITEMCHANGED)
            changeEnabled(dialog, *state, *reinterpret_cast<const NMLISTVIEW *>(lParam));
    }
    if (message == WM_CLOSE || (message == WM_COMMAND && (LOWORD(wParam) == IDOK || LOWORD(wParam) == IDCANCEL)))
    {
        EndDialog(dialog, 0);
        return TRUE;
    }
    return FALSE;
}
}

void showMods()
{
    INITCOMMONCONTROLSEX controls{ sizeof(controls), ICC_LISTVIEW_CLASSES };
    ModsDialog state;
    if (!InitCommonControlsEx(&controls)
        || DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_MODS), app.window, modsProc,
            reinterpret_cast<LPARAM>(&state)) == -1)
    {
        error(W(L"Не удалось открыть список модов.", L"Couldn't open the mod list."));
    }
}
}
