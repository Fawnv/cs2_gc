#include "stdafx.h"
#include "mod_internal.h"
#include "mod_upgrader.h"
#include "config.h"
#include "keyvalue.h"
#include "platform.h"
#include "vpk.h"

namespace ModLoader
{

static std::string s_builtVpk;
static std::vector<CatalogKit> s_catalogKits;
static std::vector<CatalogIcon> s_catalogIcons;

std::span<const CatalogKit> CatalogKits() { return s_catalogKits; }
std::span<const CatalogIcon> CatalogIcons() { return s_catalogIcons; }

const std::string &BuiltVpkPath()
{
    return s_builtVpk;
}

bool LoadedThisRun()
{
    return !s_builtVpk.empty();
}

bool Build()
{
    s_builtVpk.clear();
    s_catalogKits.clear();
    s_catalogIcons.clear();
    ResetUpgraderCatalog(); // made again if an enabled mod asks for it (the upgrader mod)

#ifdef _WIN32
    std::string buildDir = Platform::DataPath("mods") + "\\" + BuildFolder;
#else
    std::string buildDir = Platform::DataPath("mods") + "/" + BuildFolder;
#endif
    std::error_code ec;
    std::filesystem::remove_all(Utf8Path(buildDir), ec);

    ResolvedMods resolved = ResolveMods();
    ClearLoadedState();
    ClearProblems();
    ValidateContent(resolved.mods);
    std::vector<const ModInfo *> enabled;
    for (const ModInfo &mod : resolved.mods)
    {
        RecordLoadedState(mod.folder, mod.enabled, mod.priority);
        Platform::Print("CSForge: {} '{}' {} priority {}{}\n", mod.folder, mod.name, mod.version, mod.priority,
            mod.enabled ? "" : " (disabled)");
        if (mod.enabled && !mod.blocked)
        {
            enabled.push_back(&mod);
        }
    }
    for (const auto &[folder, problem] : resolved.problems)
    {
        Problem(folder, problem.error, problem.text);
    }

    // files: later mods (higher priority) replace earlier ones
    struct Source
    {
        std::filesystem::path path;
        const ModInfo *mod;
    };
    std::map<std::string, Source> files;

    for (const ModInfo *mod : enabled)
    {
        std::vector<std::pair<std::string, std::filesystem::path>> modFiles;
        CollectModFiles(Utf8Path(ModPath(*mod, "files")), modFiles);
        for (auto &[path, source] : modFiles)
        {
            auto [it, inserted] = files.try_emplace(path, Source{ source, mod });
            if (!inserted)
            {
                Platform::Print("CSForge: {} replaces {}'s {}\n", mod->folder, it->second.mod->folder, path);
                it->second = Source{ source, mod };
            }
        }
    }

    std::vector<VpkFile> out;
    for (const auto &[path, source] : files)
    {
        VpkFile file{ path, {} };
        if (ReadWholeFile(PathUtf8(source.path), file.data))
        {
            if (path.ends_with("_c") && !ValidResource(file.data))
            {
                Problem(source.mod->folder, true, std::format("files\\{} isn't a compiled game file or it's damaged, "
                                                              "left out (the game could crash on it)", path));
                continue;
            }
            out.push_back(std::move(file));
        }
        else
        {
            Problem(source.mod->folder, true, std::format("files\\{} can't be read, it isn't in the game", path));
        }
    }

    // a mod can ship a whole file in files\ too, merge on top of that then
    auto baseText = [&](std::string_view gameFile, std::string &text) {
        for (VpkFile &file : out)
        {
            if (file.path == gameFile)
            {
                text = std::move(file.data);
                std::erase_if(out, [&](const VpkFile &f) { return f.path == gameFile; });
                return true;
            }
        }

        std::vector<char> data;
        if (!VpkReadFile(Platform::GamePath("pak01_dir.vpk"), gameFile, data))
        {
            return false;
        }
        text.assign(data.begin(), data.end());
        return true;
    };

    auto generatedItemsGame = [&]() -> std::string * {
        auto it = std::find_if(out.begin(), out.end(), [](const VpkFile &file) { return file.path == "scripts/items/items_game.txt"; });
        return it == out.end() ? nullptr : &it->data;
    };

    // game file -> "paint_kits/20001" -> the mod that added it, to say who a skipped id lost to
    std::map<std::string, std::map<std::string, std::string>> addedBy;

    auto mergeInto = [&](std::string_view gameFile, MergeMode mode, auto &&modFileFor) {
        std::string text;
        bool loaded = false;
        bool changed = false;
        auto &owners = addedBy[std::string{ gameFile }];

        for (const ModInfo *mod : enabled)
        {
            std::string modFile = modFileFor(*mod);
            std::string custom;
            if (modFile.empty() || !ReadWholeFile(ModPath(*mod, modFile), custom))
            {
                continue;
            }

            if (!loaded)
            {
                if (!baseText(gameFile, text))
                {
                    Problem(mod->folder, true, std::format("{} isn't merged: {} not found in the game files", modFile, gameFile));
                    return;
                }
                loaded = true;
            }

            MergeReport report;
            std::string error;
            std::string merged = text;
            if (!MergeSections(merged, custom, mode, report, error))
            {
                Problem(mod->folder, true, std::format("{} isn't merged into {}, nothing of it is in the game: {}", modFile, gameFile, error));
                continue;
            }

            text = std::move(merged);
            changed = true;
            Platform::Print("CSForge: {}\\{} -> {}: {} added, {} overridden, {} skipped\n", mod->folder, modFile, gameFile,
                report.added, report.overridden.size(), report.skipped.size());
            for (const std::string &skipped : report.skipped)
            {
                if (mode == MergeMode::OverrideExisting)
                {
                    Problem(mod->folder, false, std::format("{}: {} isn't replaced (a block where the game has a text, "
                                                            "or the file sets it twice)", modFile, skipped));
                    continue;
                }
                if (mode == MergeMode::DeepOverride)
                {
                    Problem(mod->folder, false, std::format("{}: {} isn't changed: the mod has a block where the game has "
                                                            "a text, or the other way round", modFile, skipped));
                    continue;
                }

                auto owner = owners.find(skipped);
                Problem(mod->folder, false, std::format("{}: {} isn't added, {} already has it", modFile, skipped,
                    owner != owners.end() ? "the mod " + owner->second : std::string{ "the game" }));
            }
            for (const std::string &added : report.addedKeys)
            {
                owners.try_emplace(added, mod->folder);
            }
        }

        if (changed)
        {
            out.push_back({ std::string{ gameFile }, std::move(text) });
        }
    };

    std::map<std::string, std::string> generatedFiles;
    std::map<std::string, std::string> generatedSources;
    for (const ModInfo *mod : enabled)
    {
        for (auto &[path, text] : GeneratedContent(*mod))
        {
            auto [source, sourceFirst] = generatedSources.emplace(path, std::string{});
            if (path.starts_with("resource/csgo_"))
            {
                if (sourceFirst) source->second = text;
                else
                {
                    MergeReport sourceReport;
                    std::string sourceError;
                    if (!MergeDeepSections(source->second, text, sourceReport, sourceError))
                    {
                        Problem(mod->folder, true, std::format("content.json localization isn't combined: {}", sourceError));
                        continue;
                    }
                }
            }
            auto [fileIt, first] = generatedFiles.emplace(path, std::string{});
            if (first)
            {
                if (path == "scripts/items/items_game.txt")
                {
                    std::string initial;
                    if (!baseText(path, initial))
                    {
                        Problem(mod->folder, true, std::format("content.json isn't generated: {} isn't in the game files", path));
                        continue;
                    }
                    fileIt->second = std::move(initial);
                }
                else if (path.starts_with("resource/csgo_"))
                {
                    fileIt->second = "\"lang\" { \"Tokens\" { } }";
                }
                else
                {
                    fileIt->second.clear(); // raw generated file, such as a cfg or HUD resource
                }
            }
            MergeReport report;
            std::string error;
            if (path.starts_with("resource/csgo_"))
            {
                // Merge token fragments into the accumulator, preserving duplicate-token diagnostics.
                if (!MergeDeepSections(fileIt->second, text, report, error))
                {
                    Problem(mod->folder, true, std::format("content.json isn't generated: {}", error));
                    continue;
                }
            }
            else if (path == "scripts/items/items_game.txt")
            {
                if (!MergeSections(fileIt->second, text, MergeMode::SkipExisting, report, error))
                {
                    Problem(mod->folder, true, std::format("content.json isn't generated: {}", error));
                    continue;
                }
            }
            else
            {
                fileIt->second = text;
            }
            Platform::Print("CSForge: {}: generated content entries into {}\n", mod->folder, path);
        }
    }
    for (const ModInfo *mod : enabled)
    {
        for (auto &[path, data] : GeneratedBinaryContent(*mod))
        {
            const bool exists = std::any_of(out.begin(), out.end(), [&](const VpkFile &file) { return file.path == path; });
            if (exists) continue;
            out.push_back({ path, std::move(data) });
            Platform::Print("CSForge: {}: generated content icon {}\n", mod->folder, path);
        }
    }
    for (auto &[path, text] : generatedFiles)
    {
            if (path == "scripts/items/items_game.txt")
            {
                std::string *existing = generatedItemsGame();
                if (existing)
                {
                    std::string error;
                    MergeReport report;
                    if (!MergeSections(*existing, text, MergeMode::SkipExisting, report, error))
                    {
                        Problem({}, true, std::format("generated content merge failed: {}", error));
                    }
                    continue;
                }
            }
            if (path.starts_with("resource/csgo_")) continue; // merged into each locale below
            out.push_back({ std::move(path), std::move(text) });
        }
    mergeInto("scripts/items/items_game.txt", MergeMode::SkipExisting, [](const ModInfo &) { return std::string{ "items_game.txt" }; });
    mergeInto("scripts/items/items_game.txt", MergeMode::DeepOverride, [](const ModInfo &) { return std::string{ "items_game_override.txt" }; });

    for (const std::string &language : GetConfig().m_modLanguages)
    {
        // localization.txt for every language, then localization_<lang>.txt on top
        mergeInto(std::format("resource/csgo_{}.txt", language), MergeMode::OverrideExisting,
            [](const ModInfo &) { return std::string{ "localization.txt" }; });
        mergeInto(std::format("resource/csgo_{}.txt", language), MergeMode::OverrideExisting,
            [&](const ModInfo &) { return std::format("localization_{}.txt", language); });
    }

    auto generatedEnglish = generatedFiles.find("resource/csgo_english.txt");
    if (generatedEnglish != generatedFiles.end())
    {
        const std::string text = generatedSources["resource/csgo_english.txt"];
        generatedEnglish->second.clear();
        for (const std::string &language : GetConfig().m_modLanguages)
        {
            std::string gameFile = std::format("resource/csgo_{}.txt", language);
            std::string base;
            auto alreadyMerged = std::find_if(out.begin(), out.end(), [&](const VpkFile &file) { return file.path == gameFile; });
            if (alreadyMerged != out.end())
            {
                std::string error;
                MergeReport report;
                if (!MergeDeepSections(alreadyMerged->data, text, report, error))
                    Problem({}, true, std::format("generated content localization isn't merged into {}: {}", gameFile, error));
                continue;
            }
            if (!baseText(gameFile, base)) continue;
            MergeReport report;
            std::string error;
            if (!MergeDeepSections(base, text, report, error))
            {
                Problem({}, true, std::format("generated content localization isn't merged into {}: {}", gameFile, error));
                continue;
            }
            out.push_back({ std::move(gameFile), std::move(base) });
        }
        if (std::find(GetConfig().m_modLanguages.begin(), GetConfig().m_modLanguages.end(), "english") == GetConfig().m_modLanguages.end())
        {
            std::string base;
            if (baseText("resource/csgo_english.txt", base))
            {
                MergeReport report;
                std::string error;
                if (MergeDeepSections(base, text, report, error))
                {
                    out.push_back({ "resource/csgo_english.txt", std::move(base) });
                }
            }
        }
    }

    if (GetConfig().m_panoramaFixes)
    {
        ApplyPanoramaFixes(Platform::GamePath("pak01_dir.vpk"), out);
    }

    ApplyModPanoramaPatches(enabled, out);

    if (out.empty())
    {
        Platform::Print("CSForge: nothing to load ({} mods, {} enabled)\n", resolved.mods.size(), enabled.size());
        return false;
    }

    std::filesystem::create_directories(Utf8Path(buildDir), ec);
#ifdef _WIN32
    std::string vpkPath = buildDir + "\\" + VpkName + "_dir.vpk";
#else
    std::string vpkPath = buildDir + "/" + VpkName + "_dir.vpk";
#endif
    std::string vpkError;
    if (!VpkWrite(vpkPath, out, &vpkError))
    {
        Problem({}, true, std::format("can't write {} ({}): no mod is loaded", vpkPath, vpkError));
        return false;
    }

    size_t total = 0;
    for (const VpkFile &file : out)
    {
        total += file.data.size();
    }

    Platform::Print("CSForge: built {} ({} files, {} bytes from {} mods)\n", vpkPath, out.size(), total, enabled.size());
    s_builtVpk = vpkPath;
    for (const auto &[key, folder] : addedBy["scripts/items/items_game.txt"])
    {
        size_t slash = key.find('/');
        if (slash == std::string::npos)
        {
            continue;
        }
        std::string section = key.substr(0, slash);
        uint32_t id{};
        if ((section == "paint_kits" || section == "sticker_kits" || section == "music_definitions")
            && FromString(std::string_view{ key }.substr(slash + 1), id) && id)
        {
            s_catalogKits.push_back({ std::move(section), id, folder });
        }
    }
    for (const VpkFile &file : out)
    {
        if (file.path.starts_with("panorama/images/econ/") && file.path.ends_with("_png.vtex_c"))
        {
            auto source = files.find(file.path);
            if (source != files.end())
            {
                s_catalogIcons.push_back({ file.path, source->second.mod->folder });
            }
        }
    }
    return true;
}

} // namespace ModLoader
