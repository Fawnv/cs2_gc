#include "stdafx.h"
#include "mod_bridge_js.h"
#include "mod_internal.h"
#include "mod_upgrader.h"
#include "mod_version.h"
#include "keyvalue.h"
#include "platform.h"
#include "vpk.h"

namespace ModLoader
{

// ------------------------------------------------------------------ built-in Panorama fixes

namespace
{
std::string_view TrimView(std::string_view text)
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' || text.front() == '\n'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' || text.back() == '\n'))
        text.remove_suffix(1);
    return text;
}

bool FindMatchingBrace(std::string_view text, size_t open, size_t &close, std::string &error)
{
    int depth = 0;
    for (size_t i = open; i < text.size();)
    {
        char c = text[i];
        if (c == '/' && i + 1 < text.size() && text[i + 1] == '/')
        {
            size_t end = text.find('\n', i + 2);
            i = end == std::string_view::npos ? text.size() : end + 1;
            continue;
        }
        if (c == '/' && i + 1 < text.size() && text[i + 1] == '*')
        {
            size_t end = text.find("*/", i + 2);
            if (end == std::string_view::npos)
            {
                error = "unterminated comment in method body";
                return false;
            }
            i = end + 2;
            continue;
        }
        if (c == '"' || c == '\'' || c == '`')
        {
            const char quote = c;
            i++;
            while (i < text.size())
            {
                if (text[i] == '\\' && i + 1 < text.size())
                {
                    i += 2;
                }
                else if (text[i] == quote)
                {
                    i++;
                    break;
                }
                else
                {
                    i++;
                }
            }
            continue;
        }
        if (c == '{')
        {
            depth++;
        }
        else if (c == '}')
        {
            depth--;
            if (depth == 0)
            {
                close = i;
                return true;
            }
        }
        i++;
    }
    error = "unterminated method body";
    return false;
}

bool FindMethodSpan(std::string_view text, std::string_view selector, size_t &start, size_t &end, std::string &error)
{
    std::string name{ TrimView(selector) };
    for (std::string_view prefix : { "function ", "method ", "override " })
    {
        if (name.starts_with(prefix))
        {
            name = name.substr(prefix.size());
            break;
        }
    }
    name = std::string{ TrimView(name) };
    if (name.empty())
    {
        error = "override_method needs a method name";
        return false;
    }

    const std::array<std::string, 3> patterns = {
        "function " + name + "(",
        name + " = function(",
        name + ": function(",
    };
    size_t found = std::string_view::npos;
    for (const std::string &pattern : patterns)
    {
        size_t at = 0;
        while ((at = text.find(pattern, at)) != std::string_view::npos)
        {
            if (found != std::string_view::npos)
            {
                error = "selector matches more than one method";
                return false;
            }
            found = at;
            at += pattern.size();
        }
    }
    if (found == std::string_view::npos)
    {
        error = "method not found";
        return false;
    }

    size_t paren = text.find(')', found);
    if (paren == std::string_view::npos)
    {
        error = "method parameters not found";
        return false;
    }
    size_t open = text.find('{', paren);
    if (open == std::string_view::npos)
    {
        error = "method body not found";
        return false;
    }
    size_t close = 0;
    if (!FindMatchingBrace(text, open, close, error))
    {
        return false;
    }
    start = found;
    end = close + 1;
    return true;
}
}

bool PatchResourceTextWithMode(std::string &file, std::string_view selector, std::string_view insert,
    std::string_view mode, std::string &error)
{
    // a compiled resource: uint32 file size, uint16 header version, uint16 version, uint32 offset of
    // the block table (from its own field), uint32 block count; then { char[4] type, uint32 offset
    // (from its own field), uint32 size } per block. A .vts_c has RED2 (input dependencies), DATA
    // (the JavaScript as plain text) and STAT (no checksum of the text)
    auto read32 = [&](size_t pos) {
        uint32_t value = 0;
        memcpy(&value, file.data() + pos, 4);
        return value;
    };
    auto write32 = [](std::string &out, size_t pos, size_t value) {
        uint32_t v = static_cast<uint32_t>(value);
        memcpy(out.data() + pos, &v, 4);
    };

    if (file.size() < 16 || read32(0) != file.size())
    {
        error = "not a compiled resource";
        return false;
    }

    struct Block
    {
        size_t entry;
        std::string type;
        size_t start;
        size_t size;
    };
    std::vector<Block> blocks;
    size_t table = 8 + read32(8);
    uint32_t count = read32(12);
    for (uint32_t i = 0; i < count; i++)
    {
        size_t entry = table + i * 12;
        if (entry + 12 > file.size())
        {
            error = "broken block table";
            return false;
        }
        Block block{ entry, file.substr(entry, 4), entry + 4 + read32(entry + 4), read32(entry + 8) };
        if (block.start + block.size > file.size())
        {
            error = "broken block " + block.type;
            return false;
        }
        blocks.push_back(std::move(block));
    }

    auto data = std::find_if(blocks.begin(), blocks.end(), [](const Block &block) { return block.type == "DATA"; });
    if (data == blocks.end())
    {
        error = "no DATA block";
        return false;
    }

    const std::string_view text{ file.data() + data->start, data->size };
    if (selector.empty())
    {
        error = "empty selector";
        return false;
    }
    if (mode != "before" && mode != "after" && mode != "replace" && mode != "override_method")
    {
        error = "unknown mode (expected before, after, replace or override_method)";
        return false;
    }

    size_t editStart = 0, editEnd = 0;
    const bool methodSelector = mode == "override_method" || selector.starts_with("function ") || selector.starts_with("method ");
    if (methodSelector)
    {
        if (!FindMethodSpan(text, selector, editStart, editEnd, error))
        {
            return false;
        }
    }
    else
    {
        size_t at = text.find(selector);
        if (at == std::string_view::npos || text.find(selector, at + 1) != std::string_view::npos)
        {
            error = "the game's script changed (anchor not found once)";
            return false;
        }
        editStart = at;
        editEnd = at + selector.size();
    }

    if (mode == "before")
    {
        editEnd = editStart;
    }
    else if (mode == "after")
    {
        editStart = editEnd;
    }

    // everything up to DATA stays, the edited text, then the blocks that came after it, 16 byte aligned
    std::string out = file.substr(0, data->start);
    out.append(text.substr(0, editStart));
    out.append(insert);
    out.append(text.substr(editEnd));
    write32(out, data->entry + 8, data->size - (editEnd - editStart) + insert.size());

    std::vector<const Block *> after;
    for (const Block &block : blocks)
    {
        if (block.start > data->start)
        {
            after.push_back(&block);
        }
    }
    std::sort(after.begin(), after.end(), [](const Block *a, const Block *b) { return a->start < b->start; });
    for (const Block *block : after)
    {
        out.resize((out.size() + 15) & ~size_t{ 15 }, '\0');
        write32(out, block->entry + 4, out.size() - (block->entry + 4));
        out.append(file, block->start, block->size);
    }

    write32(out, 0, out.size());
    file = std::move(out);
    return true;
}

bool PatchResourceText(std::string &file, std::string_view anchor, std::string_view insert, std::string &error)
{
    return PatchResourceTextWithMode(file, anchor, insert, "before", error);
}

// JavaScript put into the game's own Panorama scripts at every start (so a game update can't make a
// stale copy override the new script; if the anchor moved, the fix is skipped with a line in the log)
struct PanoramaFix
{
    std::string_view path;
    std::string_view anchor; // the code goes right before it
    std::string_view code;
    std::string_view what;
};

static constexpr PanoramaFix StaticPanoramaFixes[] = {
    {
        "panorama/scripts/popups/popup_capability_decodable.vts_c",
        "_SetUpPanelElements();\n        $.DispatchEvent('CapabilityPopupIsOpen', true);",
        // without a key and no key to buy (during a match the store sells nothing) the popup had no
        // bar at all, not even Close, and stayed on screen. Now it's inspect only, like a rental case
        "if (!InspectShared.GetPopupSetting('tool_id') && !InspectShared.GetPopupSetting('is_keyless') &&\n"
        "            !InspectShared.GetPopupSetting('inspect_only') && !InspectShared.GetPopupSetting('store_item_id')) {\n"
        "            const csgcInMatch = GameStateAPI.IsLocalPlayerPlayingMatch();\n"
        "            const csgcKey = InspectShared.GetPopupSetting('purchase_item_id');\n"
        "            if (csgcInMatch || !csgcKey || !ItemInfo.GetStoreOriginalPrice(csgcKey, 1)) {\n"
        "                InspectShared.SetPopupSetting('show_work_type_warning', false);\n"
        "                InspectShared.SetPopupSetting('inspect_only', true);\n"
        "                InspectShared.SetPopupSetting('only_close_btn', true);\n"
        "                InspectShared.SetPopupSetting('force_hide_async_bar', true);\n"
        "                if (csgcInMatch)\n"
        "                    UiToolkitAPI.ShowGenericPopupOk($.Localize('#inv_context_open_package'), $.Localize('#SFUI_InvError_OpenCrate_PauseMenu'), '', () => { });\n"
        "            }\n"
        "        }\n"
        "        ",
        "a container without a key to buy (during a match) is inspect only, with Close",
    },
};

size_t ApplyPanoramaFixes(const std::string &gameVpk, std::vector<VpkFile> &out)
{
    // a fix is one or more pieces of code for one file, each before its own anchor
    struct Fix
    {
        std::string_view path;
        std::vector<std::pair<std::string_view, std::string>> edits; // anchor, code
        std::string what;
    };
    std::vector<Fix> fixes;
    for (const PanoramaFix &fix : StaticPanoramaFixes)
    {
        fixes.push_back({ fix.path, { { fix.anchor, std::string{ fix.code } } }, std::string{ fix.what } });
    }

    size_t applied = 0;
    for (const Fix &fix : fixes)
    {
        if (std::any_of(out.begin(), out.end(), [&](const VpkFile &file) { return file.path == fix.path; }))
        {
            Problem({}, false, std::format("built-in fix not applied, a mod ships its own {}: {}", fix.path, fix.what));
            continue;
        }

        std::vector<char> data;
        if (!VpkReadFile(gameVpk, fix.path, data))
        {
            Problem({}, false, std::format("built-in fix not applied, {} isn't in the game files: {}", fix.path, fix.what));
            continue;
        }

        std::string file{ data.begin(), data.end() };
        std::string error;
        bool patched = true;
        for (const auto &[anchor, code] : fix.edits)
        {
            if (!PatchResourceText(file, anchor, code, error))
            {
                patched = false;
                break;
            }
        }
        if (!patched)
        {
            Problem({}, false, std::format("built-in fix not applied, the game's {} changed ({}): {}", fix.path, error, fix.what));
            continue;
        }

        out.push_back({ std::string{ fix.path }, std::move(file) });
        Platform::Print("CSForge: fix: {}\n", fix.what);
        applied++;
    }
    return applied;
}

// a file of a mod named in its panorama.txt: inside the mod's folder only
static bool ReadModTextFile(const ModInfo &mod, std::string_view name, std::string &text)
{
    if (name.empty() || name.find("..") != std::string_view::npos || name.find(':') != std::string_view::npos
        || name.front() == '/' || name.front() == '\\')
    {
        return false;
    }
    std::string path{ name };
#ifdef _WIN32
    std::replace(path.begin(), path.end(), '/', '\\');
#else
    std::replace(path.begin(), path.end(), '\\', '/');
#endif
    return ReadWholeFile(ModPath(mod, path), text);
}

void ApplyModPanoramaPatches(const std::vector<const ModInfo *> &enabled, std::vector<VpkFile> &out)
{
    std::string gameVersion;
    {
        std::string steamInf;
        if (ReadWholeFile(Platform::GamePath("steam.inf"), steamInf))
        {
            constexpr std::string_view Key = "PatchVersion=";
            size_t at = steamInf.find(Key);
            if (at != std::string::npos)
            {
                size_t end = steamInf.find_first_of("\r\n", at + Key.size());
                gameVersion = steamInf.substr(at + Key.size(), end == std::string::npos ? std::string::npos : end - at - Key.size());
            }
        }
    }
    std::map<std::string, std::string> patchRegistry; // file|mode|selector -> mod folder

    for (const ModInfo *mod : enabled)
    {
        std::string infoPath = ModPath(*mod, "panorama.txt");
        if (!FileExists(infoPath))
        {
            continue;
        }

        KeyValueRead info{ infoPath.c_str() };
        const KeyValue *patches = info.Complete() ? info.Root().GetSubkey("panorama") : nullptr;
        if (!patches)
        {
            Problem(mod->folder, true, "panorama.txt doesn't parse (expected \"panorama\" { \"1\" { ... } }), none of its patches is applied");
            continue;
        }

        // "needs" "upgrader 1": the parts of cs2_gc the mod's code talks to, in the version it was made for
        std::string mismatch;
        std::string_view needs = patches->GetString("needs");
        for (auto word = needs.begin(); word != needs.end();)
        {
            auto end = std::find(word, needs.end(), ' ');
            std::string_view name{ word, end };
            auto numberEnd = end == needs.end() ? end : std::find(end + 1, needs.end(), ' ');
            std::string_view number = end == needs.end() ? std::string_view{} : std::string_view{ end + 1, numberEnd };
            if (!name.empty())
            {
                int have = name == "upgrader" ? UpgraderVersion : 0;
                if (!have)
                {
                    mismatch += std::format("{}'{}', which this cs2_gc doesn't have", mismatch.empty() ? "" : "; ", name);
                }
                else if (number != std::to_string(have))
                {
                    mismatch += std::format("{}{} {}, this cs2_gc has {} {}", mismatch.empty() ? "" : "; ", name,
                        number.empty() ? "?" : number, name, have);
                }
            }
            word = numberEnd == needs.end() ? needs.end() : numberEnd + 1;
        }
        if (!mismatch.empty())
        {
            Problem(mod->folder, true, std::format("made for another version of cs2_gc ({}): none of its panorama.txt patches is "
                                                   "applied. Get the mod's version for this cs2_gc", mismatch));
            continue;
        }

        for (const KeyValue &entry : patches->Subkeys())
        {
            if (entry.Subkeys().empty())
            {
                continue; // "needs" and the like
            }
            std::string what = std::format("panorama.txt patch {}", entry.Name());
            std::string path = Lower(entry.GetString("file"));
            std::replace(path.begin(), path.end(), '\\', '/');
            std::string mode = Lower(entry.GetString("mode", "before"));
            std::string selector{ entry.GetString("selector") };
            std::string patchpoint{ entry.GetString("patchpoint") };
            std::string code;
            if (path.empty() || !path.ends_with("_c"))
            {
                Problem(mod->folder, true, what + ": \"file\" has to be a compiled game file (panorama/scripts/....vts_c)");
                continue;
            }
            if (selector.empty())
            {
                if (!ReadModTextFile(*mod, entry.GetString("anchor"), selector))
                {
                    Problem(mod->folder, true, what + ": its \"anchor\" or \"code\" file isn't in the mod's folder");
                    continue;
                }
            }
            else
            {
                std::string selectorFile;
                if (ReadModTextFile(*mod, selector, selectorFile)) selector = std::move(selectorFile);
            }
            if (selector.empty() || !ReadModTextFile(*mod, entry.GetString("code"), code))
            {
                Problem(mod->folder, true, what + ": its \"anchor\" or \"code\" file isn't in the mod's folder");
                continue;
            }
            {
                // The code is inserted right after the selector, on the same line. If the
                // selector's last line is a line comment, the whole inserted block lands
                // inside the comment and the script dies with a syntax error (this took
                // out the whole hudmoney script once). Reject it here with a clear reason.
                std::string_view lastLine{ selector };
                const size_t newline = lastLine.find_last_of('\n');
                if (newline != std::string_view::npos)
                {
                    lastLine.remove_prefix(newline + 1);
                }
                size_t start = 0;
                while (start < lastLine.size() && (lastLine[start] == ' ' || lastLine[start] == '\t'))
                {
                    ++start;
                }
                if (lastLine.substr(start).starts_with("//") && (mode == "after" || mode == "before" || mode == "replace"))
                {
                    Problem(mod->folder, true, what
                        + ": selector ends in a line comment; the inserted code would land inside it. "
                          "Use a selector ending in code (; or }) or override_method.");
                    continue;
                }
            }

            std::string_view gameBuildRange = entry.GetString("game_build");
            if (!gameBuildRange.empty())
            {
                VersionRange range;
                Version current;
                std::string rangeError;
                if (!ParseVersionRange(gameBuildRange, range, rangeError))
                {
                    Problem(mod->folder, true, std::format("{}: game_build range is invalid: {}", what, rangeError));
                    continue;
                }
                if (gameVersion.empty() || !ParseVersion(gameVersion, current, rangeError)
                    || !MatchesVersion(range, current))
                {
                    Problem(mod->folder, true, std::format("{}: game_build \"{}\" doesn't match the game ({})",
                        what, gameBuildRange, gameVersion.empty() ? "unknown" : gameVersion));
                    continue;
                }
            }

            // the game's scripts end lines with \n, git on Windows may have checked the files out with \r\n
            for (std::string *text : { &selector, &code })
            {
                text->erase(std::remove(text->begin(), text->end(), '\r'), text->end());
            }
            // editors end a file with a newline the script may not have after the anchor
            if (mode != "override_method" && !selector.starts_with("function ") && !selector.starts_with("method ")
                && selector.ends_with("\n"))
            {
                selector.pop_back();
            }

            // values of cs2_gc the code asks for: @csforge:<name>@
            std::string unknown;
            for (size_t at = code.find("@csforge:"); at != std::string::npos; at = code.find("@csforge:", at))
            {
                size_t end = code.find('@', at + 9);
                std::string name = end == std::string::npos ? std::string{} : code.substr(at + 9, end - at - 9);
                if (name.starts_with("upgrader_"))
                {
                    EnsureUpgraderCatalog();
                }
                std::string value;
                if (name == "upgrader_catalog")
                {
                    value = UpgraderCatalogText();
                }
                else if (name == "upgrader_currency")
                {
                    value = UpgraderCurrency();
                }
                else if (name == "upgrader_price_time")
                {
                    value = std::to_string(UpgraderPriceTime());
                }
                else if (name == "game_version")
                {
                    value = gameVersion;
                }
                else if (name == "bridge_js")
                {
                    value = std::string{ BridgeJs };
                }
                else
                {
                    unknown = name.empty() ? std::string{ "@csforge: without its closing @" } : "@csforge:" + name + "@";
                    break;
                }
                code.replace(at, end + 1 - at, value);
                at += value.size();
            }
            if (!unknown.empty())
            {
                Problem(mod->folder, true, std::format("{}: this cs2_gc has no value {}, not applied", what, unknown));
                continue;
            }

            const std::string selectorKey = path + "|selector:" + selector;
            const std::string patchpointKey = patchpoint.empty() ? std::string{} : path + "|patchpoint:" + patchpoint;
            auto prior = patchRegistry.find(selectorKey);
            if (prior == patchRegistry.end() && !patchpointKey.empty()) prior = patchRegistry.find(patchpointKey);
            if (prior != patchRegistry.end())
            {
                Problem(mod->folder, true, std::format("{}: panorama patch conflict: {} ({}) is already patched by {}",
                    what, path, patchpoint.empty() ? mode : patchpoint, prior->second));
                continue;
            }

            auto existing = std::find_if(out.begin(), out.end(), [&](const VpkFile &file) { return file.path == path; });
            std::string file;
            if (existing != out.end())
            {
                file = existing->data;
            }
            else
            {
                std::vector<char> data;
                if (!VpkReadFile(Platform::GamePath("pak01_dir.vpk"), path, data))
                {
                    Problem(mod->folder, true, std::format("{}: {} isn't in the game files", what, path));
                    continue;
                }
                file.assign(data.begin(), data.end());
            }

            std::string error;
            if (!PatchResourceTextWithMode(file, selector, code, mode, error))
            {
                Problem(mod->folder, true, std::format("{}: not applied to {} ({}); the game's script may have changed", what, path, error));
                continue;
            }

            if (existing != out.end())
            {
                existing->data = std::move(file);
            }
            else
            {
                out.push_back({ path, std::move(file) });
            }
            patchRegistry.emplace(selectorKey, mod->folder);
            if (!patchpointKey.empty()) patchRegistry.emplace(patchpointKey, mod->folder);
            Platform::Print("CSForge: {}: {} applied to {} ({}, game {})\n", mod->folder, what, path, mode,
                gameVersion.empty() ? "unknown" : gameVersion);
        }
    }
}

} // namespace ModLoader
