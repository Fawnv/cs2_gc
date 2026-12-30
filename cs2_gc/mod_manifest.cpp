#include "stdafx.h"
#include "config.h"
#include "mod_internal.h"
#include "mod_json.h"
#include "mod_version.h"
#include "keyvalue.h"
#include "native_mods.h"
#include "platform.h"
#include "vpk.h"

#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <optional>
#include <set>
#include <tuple>

namespace ModLoader
{

// folder -> enabled, priority as Build saw them, to tell the editor what changed since the game started
static std::map<std::string, std::pair<bool, int>> s_loadedState;
static std::set<std::tuple<std::string, std::string, int64_t>> s_generatedContent;

void ClearLoadedState()
{
    s_loadedState.clear();
}

void RecordLoadedState(const std::string &folder, bool enabled, int priority)
{
    s_loadedState[folder] = { enabled, priority };
}

namespace
{

struct Dependency
{
    std::string name;
    std::string rangeText; // as written, empty = any version
    VersionRange range;
};

constexpr std::string_view CsforgeApiId = "csforge_api";

std::string CsforgeApiProblem(const Dependency &dep)
{
    if (!dep.rangeText.empty() && dep.rangeText != "*")
    {
        return "csforge_api has no version metadata; use \"csforge_api\" or \"csforge_api *\" in depends";
    }
    if (NativeMods::IsLoaded(CsforgeApiId))
    {
        return {};
    }
#ifdef _WIN32
    if (!GetConfig().m_nativeMods)
    {
        return "requires csforge_api.dll; enable \"native_mods\" \"1\" in config.txt";
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(Utf8Path(Platform::DataPath("native_mods/csforge_api.dll")), ec))
    {
        return "requires csforge_api.dll; install it in cs2_gc/native_mods and restart CSForge";
    }
    return "requires csforge_api.dll, but it isn't loaded; check earlier native mod messages in gc_log.txt and restart CSForge";
#else
    return "requires csforge_api.dll; native DLLs are supported only on Windows";
#endif
}

struct ModManifest
{
    ModInfo info;
    bool usable{ true }; // the manifest is there and parses; false: the mod is not loaded
    bool versionValid{};
    Version version;
    int api{ ApiVersion };
    bool hasGameBuild{};
    std::string gameBuildText;
    VersionRange gameBuild;
    std::vector<Dependency> depends;
    std::vector<Dependency> optionalDepends;
    std::vector<Dependency> conflicts;
    std::vector<std::string> loadAfter;
    std::vector<std::string> loadBefore;
};

std::string_view TrimView(std::string_view text)
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' || text.front() == '\n'))
    {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' || text.back() == '\n'))
    {
        text.remove_suffix(1);
    }
    return text;
}

void AddProblem(std::vector<std::pair<std::string, ModProblem>> &problems, std::string_view folder, bool error, std::string text)
{
    for (const auto &[name, problem] : problems)
    {
        if (name == folder && problem.text == text)
        {
            return;
        }
    }
    problems.emplace_back(std::string{ folder }, ModProblem{ error, std::move(text) });
}

bool ValidModId(std::string_view id)
{
    if (id.empty() || id.size() > 64 || id == "." || id == "..")
    {
        return false;
    }
    for (unsigned char c : id)
    {
        if (!(std::isalnum(c) || c == '_' || c == '-' || c == '.'))
        {
            return false;
        }
    }
    return true;
}

// the game's own version (steam.inf "PatchVersion", like 1.42.0.2); empty if unknown
std::string GameBuildText()
{
    std::string text;
    if (!ReadWholeFile(Platform::GamePath("steam.inf"), text))
    {
        return {};
    }

    constexpr std::string_view Key = "PatchVersion=";
    size_t start = 0;
    while (start < text.size())
    {
        size_t end = text.find('\n', start);
        std::string_view line = std::string_view{ text }.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (!line.empty() && line.back() == '\r')
        {
            line.remove_suffix(1);
        }
        if (line.starts_with(Key))
        {
            return std::string{ TrimView(line.substr(Key.size())) };
        }
        if (end == std::string::npos)
        {
            break;
        }
        start = end + 1;
    }
    return {};
}

ModManifest ReadJsonManifest(const std::string &folder, const std::string &path, std::vector<std::pair<std::string, ModProblem>> &problems)
{
    ModManifest manifest;
    manifest.info.folder = folder;
    manifest.info.id = folder;
    manifest.info.name = folder;

    std::string text;
    if (!ReadWholeFile(path, text))
    {
        AddProblem(problems, folder, true, "mod.json can't be read");
        manifest.usable = false;
        return manifest;
    }

    JsonValue root;
    std::string parseError;
    if (!ParseJson(text, root, parseError))
    {
        AddProblem(problems, folder, true, std::format("mod.json doesn't parse: {}", parseError));
        manifest.usable = false;
        return manifest;
    }
    if (root.type != JsonValue::Type::Object)
    {
        AddProblem(problems, folder, true, "mod.json has to be a JSON object, like { \"id\": \"my_mod\" }");
        manifest.usable = false;
        return manifest;
    }

    auto fieldString = [&](const JsonValue &value, const char *key, std::string &out) {
        if (value.type != JsonValue::Type::String)
        {
            AddProblem(problems, folder, true, std::format("mod.json: \"{}\" has to be a string", key));
            manifest.usable = false;
            return false;
        }
        out = value.text;
        return true;
    };
    auto fieldBool = [&](const JsonValue &value, const char *key, bool &out) {
        if (value.type != JsonValue::Type::Bool)
        {
            AddProblem(problems, folder, true, std::format("mod.json: \"{}\" has to be true or false", key));
            manifest.usable = false;
            return false;
        }
        out = value.boolean;
        return true;
    };
    auto fieldInt = [&](const JsonValue &value, const char *key, int &out) {
        if (value.type != JsonValue::Type::Number)
        {
            AddProblem(problems, folder, true, std::format("mod.json: \"{}\" has to be a whole number", key));
            manifest.usable = false;
            return false;
        }
        int parsed = 0;
        auto [ptr, ec] = std::from_chars(value.text.data(), value.text.data() + value.text.size(), parsed);
        if (ec != std::errc{} || ptr != value.text.data() + value.text.size())
        {
            AddProblem(problems, folder, true, std::format("mod.json: \"{}\" has to be a whole number", key));
            manifest.usable = false;
            return false;
        }
        out = parsed;
        return true;
    };
    auto fieldIdList = [&](const JsonValue &value, const char *key, std::vector<std::string> &out) {
        if (value.type != JsonValue::Type::Array)
        {
            AddProblem(problems, folder, true, std::format("mod.json: \"{}\" has to be a list of mod ids like [\"base\"]", key));
            manifest.usable = false;
            return;
        }
        for (const JsonValue &item : value.items)
        {
            std::string_view id = item.type == JsonValue::Type::String ? TrimView(item.text) : std::string_view{};
            if (id.empty())
            {
                AddProblem(problems, folder, true, std::format("mod.json: \"{}\" has to be a list of mod ids (strings)", key));
                manifest.usable = false;
                return;
            }
            out.emplace_back(id);
        }
    };
    auto fieldDependencies = [&](const JsonValue &value, const char *key, std::vector<Dependency> &out) {
        if (value.type != JsonValue::Type::Array)
        {
            AddProblem(problems, folder, true, std::format("mod.json: \"{}\" has to be a list of strings like [\"base >=1.0.0\"]", key));
            manifest.usable = false;
            return;
        }
        for (const JsonValue &item : value.items)
        {
            if (item.type != JsonValue::Type::String)
            {
                AddProblem(problems, folder, true, std::format("mod.json: \"{}\" has to be a list of strings", key));
                manifest.usable = false;
                return;
            }

            std::string_view entry = TrimView(item.text);
            size_t sep = entry.find_first_of(" \t<>=^~");
            std::string_view name = entry.substr(0, sep);
            std::string_view rangeText = sep == std::string_view::npos ? std::string_view{} : TrimView(entry.substr(sep));
            if (name.empty())
            {
                AddProblem(problems, folder, true, std::format("mod.json: \"{}\" has an empty entry", key));
                manifest.usable = false;
                continue;
            }

            Dependency dependency;
            dependency.name = std::string{ name };
            dependency.rangeText = std::string{ rangeText };
            std::string rangeError;
            if (!ParseVersionRange(rangeText, dependency.range, rangeError))
            {
                AddProblem(problems, folder, true, std::format("mod.json: \"{}\": {}", key, rangeError));
                manifest.usable = false;
                continue;
            }
            out.push_back(std::move(dependency));
        }
    };

    bool hasId = false;
    bool idOk = true;
    std::string explicitId;

    for (const auto &[key, value] : root.members)
    {
        if (key == "id")
        {
            hasId = true;
            idOk = fieldString(value, "id", explicitId);
        }
        else if (key == "name")
        {
            fieldString(value, "name", manifest.info.name);
        }
        else if (key == "author")
        {
            fieldString(value, "author", manifest.info.author);
        }
        else if (key == "version")
        {
            fieldString(value, "version", manifest.info.version);
        }
        else if (key == "description")
        {
            fieldString(value, "description", manifest.info.description);
        }
        else if (key == "enabled")
        {
            fieldBool(value, "enabled", manifest.info.enabled);
        }
        else if (key == "priority")
        {
            fieldInt(value, "priority", manifest.info.priority);
        }
        else if (key == "api")
        {
            int api = 0;
            if (fieldInt(value, "api", api))
            {
                if (api < 1)
                {
                    AddProblem(problems, folder, true, "mod.json: \"api\" has to be 1 or more");
                    manifest.usable = false;
                }
                else
                {
                    manifest.api = api;
                }
            }
        }
        else if (key == "game_build")
        {
            if (value.type != JsonValue::Type::String)
            {
                AddProblem(problems, folder, true, "mod.json: \"game_build\" has to be a version range string like \">=1.42.0\"");
                manifest.usable = false;
            }
            else
            {
                std::string rangeError;
                if (!ParseVersionRange(value.text, manifest.gameBuild, rangeError))
                {
                    AddProblem(problems, folder, true, std::format("mod.json: \"game_build\": {}", rangeError));
                    manifest.usable = false;
                }
                else
                {
                    manifest.hasGameBuild = true;
                    manifest.gameBuildText = value.text;
                }
            }
        }
        else if (key == "depends")
        {
            fieldDependencies(value, "depends", manifest.depends);
        }
        else if (key == "optional_depends")
        {
            fieldDependencies(value, "optional_depends", manifest.optionalDepends);
        }
        else if (key == "conflicts")
        {
            fieldDependencies(value, "conflicts", manifest.conflicts);
        }
        else if (key == "load_after")
        {
            fieldIdList(value, "load_after", manifest.loadAfter);
        }
        else if (key == "load_before")
        {
            fieldIdList(value, "load_before", manifest.loadBefore);
        }
        else
        {
            AddProblem(problems, folder, false, std::format("mod.json: unknown field \"{}\" (ignored)", key));
        }
    }

    if (hasId && idOk)
    {
        if (!ValidModId(explicitId))
        {
            AddProblem(problems, folder, true, "mod.json: \"id\" has to be 1 to 64 letters, digits, '_', '-' or '.' (no spaces)");
            manifest.usable = false;
        }
        else
        {
            manifest.info.id = explicitId;
        }
    }

    if (!manifest.info.version.empty())
    {
        std::string versionError;
        if (ParseVersion(manifest.info.version, manifest.version, versionError))
        {
            manifest.versionValid = true;
        }
        else
        {
            AddProblem(problems, folder, false, std::format("mod.json: \"version\": {}: mods can't require it by version range", versionError));
        }
    }

    return manifest;
}

ModManifest ReadLegacyManifest(const std::string &folder, const std::string &path, std::vector<std::pair<std::string, ModProblem>> &problems)
{
    ModManifest manifest;
    manifest.info.folder = folder;
    manifest.info.id = folder;
    manifest.info.name = folder;

    KeyValueRead info{ path.c_str() };
    const KeyValue *key = info.Good() ? info.Root().GetSubkey("mod") : nullptr;
    if (!key)
    {
        AddProblem(problems, folder, true, "mod.txt doesn't parse (expected \"mod\" { ... }): the mod isn't loaded");
        manifest.usable = false;
        return manifest;
    }

    manifest.info.name = key->GetString("name", folder);
    manifest.info.author = key->GetString("author");
    manifest.info.version = key->GetString("version");
    manifest.info.description = key->GetString("description");
    manifest.info.enabled = key->GetNumber<int>("enabled", 1) != 0;
    manifest.info.priority = key->GetNumber<int>("priority", 0);

    if (!manifest.info.version.empty())
    {
        std::string versionError;
        if (ParseVersion(manifest.info.version, manifest.version, versionError))
        {
            manifest.versionValid = true;
        }
        else
        {
            AddProblem(problems, folder, false, std::format("mod.txt: \"version\": {}: mods can't require it by version range", versionError));
        }
    }

    return manifest;
}

ModManifest ReadManifest(const std::string &folder, std::vector<std::pair<std::string, ModProblem>> &problems)
{
    ModInfo info;
    info.folder = folder;
    std::string jsonPath = ModPath(info, "mod.json");
    if (FileExists(jsonPath))
    {
        return ReadJsonManifest(folder, jsonPath, problems);
    }
    std::string txtPath = ModPath(info, "mod.txt");
    if (FileExists(txtPath))
    {
        return ReadLegacyManifest(folder, txtPath, problems);
    }

    ModManifest manifest;
    manifest.info.folder = folder;
    manifest.info.id = folder;
    manifest.info.name = folder;
    return manifest;
}

} // namespace

// reads every mod's manifest, checks api/game_build, conflicts, dependencies and load order
ResolvedMods ResolveMods()
{
    ResolvedMods result;
    std::vector<ModManifest> mods;
    std::vector<std::pair<std::string, ModProblem>> &problems = result.problems;

    std::error_code ec;
    std::filesystem::path root = Utf8Path(Platform::DataPath("mods"));
    for (auto it = std::filesystem::directory_iterator{ root, ec }; !ec && it != std::filesystem::directory_iterator{}; it.increment(ec))
    {
        if (!it->is_directory(ec))
        {
            continue;
        }

        std::string folder = PathUtf8(it->path().filename());
        if (folder.empty() || folder[0] == '_' || folder[0] == '.')
        {
            continue;
        }
        mods.push_back(ReadManifest(folder, problems));
    }
    std::sort(mods.begin(), mods.end(), [](const ModManifest &a, const ModManifest &b) { return a.info.folder < b.info.folder; });

    const size_t count = mods.size();
    std::vector<bool> blocked(count, false);
    std::vector<std::string> reason(count);

    auto block = [&](size_t index, std::string text) {
        if (blocked[index])
        {
            return;
        }
        blocked[index] = true;
        reason[index] = text;
        AddProblem(problems, mods[index].info.folder, true, std::move(text));
    };

    for (size_t i = 0; i < count; i++)
    {
        if (!mods[i].usable)
        {
            blocked[i] = true;
            reason[i] = "its manifest doesn't parse";
        }
    }

    // a mod with a broken manifest doesn't take its id away from a working one, but a
    // dependency on it still says its manifest doesn't parse rather than "isn't installed"
    auto findMod = [&](std::string_view name) -> size_t {
        std::string lower = Lower(name);
        size_t fallback = count;
        for (size_t i = 0; i < count; i++)
        {
            if (Lower(mods[i].info.id) != lower)
            {
                continue;
            }
            if (mods[i].usable)
            {
                return i;
            }
            if (fallback == count)
            {
                fallback = i;
            }
        }
        return fallback;
    };

    // ids name mods in dependencies and load order: they have to be unique
    for (size_t i = 0; i < count; i++)
    {
        if (!mods[i].usable)
        {
            continue;
        }
        for (size_t j = i + 1; j < count; j++)
        {
            if (!mods[j].usable || Lower(mods[i].info.id) != Lower(mods[j].info.id))
            {
                continue;
            }
            if (mods[i].info.enabled && !blocked[i])
            {
                block(i, std::format("id \"{}\" is also used by mods\\{}", mods[i].info.id, mods[j].info.folder));
            }
            if (mods[j].info.enabled && !blocked[j])
            {
                block(j, std::format("id \"{}\" is also used by mods\\{}", mods[j].info.id, mods[i].info.folder));
            }
        }
    }

    std::string gameBuildText = GameBuildText();
    Version gameVersion;
    bool gameVersionKnown = false;
    if (!gameBuildText.empty())
    {
        std::string versionError;
        gameVersionKnown = ParseVersion(gameBuildText, gameVersion, versionError);
    }

    for (size_t i = 0; i < count; i++)
    {
        if (!mods[i].info.enabled || blocked[i])
        {
            continue;
        }

        if (mods[i].api > ApiVersion)
        {
            block(i, std::format("made for CSForge API {}, this cs2_gc has API {} (update cs2_gc or use an older version of the mod)",
                      mods[i].api, ApiVersion));
            continue;
        }

        if (mods[i].hasGameBuild)
        {
            if (!gameVersionKnown)
            {
                AddProblem(problems, mods[i].info.folder, false, "game_build isn't checked: the game's version (steam.inf) can't be read");
            }
            else if (!MatchesVersion(mods[i].gameBuild, gameVersion))
            {
                block(i, std::format("game_build \"{}\" doesn't match the game ({})", mods[i].gameBuildText, gameBuildText));
            }
        }
    }

    // conflicts: both mods don't load
    for (size_t i = 0; i < count; i++)
    {
        if (!mods[i].info.enabled || blocked[i])
        {
            continue;
        }
        for (const Dependency &conflict : mods[i].conflicts)
        {
            if (blocked[i])
            {
                break;
            }
            size_t j = findMod(conflict.name);
            if (j == count || j == i || !mods[j].info.enabled || blocked[j])
            {
                continue;
            }
            if (!conflict.range.Any())
            {
                if (!mods[j].versionValid)
                {
                    AddProblem(problems, mods[i].info.folder, false,
                        std::format("conflicts: can't compare with \"{}\", it has no valid version", mods[j].info.id));
                    continue;
                }
                if (!MatchesVersion(conflict.range, mods[j].version))
                {
                    continue;
                }
            }

            std::string versionJ = mods[j].info.version.empty() ? "no version" : mods[j].info.version;
            std::string versionI = mods[i].info.version.empty() ? "no version" : mods[i].info.version;
            block(i, std::format("conflicts with \"{}\" ({})", mods[j].info.id, versionJ));
            block(j, std::format("conflicts with \"{}\" ({})", mods[i].info.id, versionI));
        }
    }

    // required dependencies; repeats until nothing changes, so a blocked mod blocks its dependents too
    bool changed = true;
    while (changed)
    {
        changed = false;
        for (size_t i = 0; i < count; i++)
        {
            if (!mods[i].info.enabled || blocked[i])
            {
                continue;
            }
            for (const Dependency &dep : mods[i].depends)
            {
                if (Lower(dep.name) == CsforgeApiId)
                {
                    if (std::string why = CsforgeApiProblem(dep); !why.empty())
                    {
                        block(i, std::move(why));
                        changed = true;
                        break;
                    }
                    continue;
                }
                size_t j = findMod(dep.name);
                std::string why;
                if (j == count)
                {
                    why = std::format("depends on \"{}\", which isn't installed", dep.name);
                }
                else if (j == i)
                {
                    why = std::format("depends on itself (\"{}\")", dep.name);
                }
                else if (!mods[j].info.enabled)
                {
                    why = std::format("depends on \"{}\", which is disabled", dep.name);
                }
                else if (blocked[j])
                {
                    why = std::format("depends on \"{}\", which isn't loaded ({})", dep.name, reason[j]);
                }
                else if (!dep.range.Any())
                {
                    if (!mods[j].versionValid)
                    {
                        std::string versionJ = mods[j].info.version.empty() ? "no version" : mods[j].info.version;
                        why = std::format("depends on \"{}\" {}, it has no valid version ({})", dep.name, dep.rangeText, versionJ);
                    }
                    else if (!MatchesVersion(dep.range, mods[j].version))
                    {
                        why = std::format("depends on \"{}\" {}, it has {}", dep.name, dep.rangeText, mods[j].info.version);
                    }
                }
                if (!why.empty())
                {
                    block(i, std::move(why));
                    changed = true;
                    break;
                }
            }
        }
    }

    // optional dependencies: only warnings on a mismatch, and an ordering edge when it's there
    std::vector<std::vector<size_t>> optionalEdges(count);
    for (size_t i = 0; i < count; i++)
    {
        if (!mods[i].info.enabled || blocked[i])
        {
            continue;
        }
        for (const Dependency &dep : mods[i].optionalDepends)
        {
            size_t j = findMod(dep.name);
            if (j == count || j == i || !mods[j].info.enabled || blocked[j])
            {
                continue;
            }
            if (!dep.range.Any())
            {
                if (!mods[j].versionValid)
                {
                    std::string versionJ = mods[j].info.version.empty() ? "no version" : mods[j].info.version;
                    AddProblem(problems, mods[i].info.folder, false,
                        std::format("optional dependency \"{}\" {}: it has no valid version ({})", dep.name, dep.rangeText, versionJ));
                    continue;
                }
                if (!MatchesVersion(dep.range, mods[j].version))
                {
                    AddProblem(problems, mods[i].info.folder, false,
                        std::format("optional dependency \"{}\" is {}, the mod asks for {}", dep.name, mods[j].info.version, dep.rangeText));
                    continue;
                }
            }
            optionalEdges[i].push_back(j);
        }
    }

    // load order edges: from loads before to; dependencies and load_after/load_before constrain it,
    // priority and folder name only break ties
    std::vector<std::pair<size_t, size_t>> edges;
    auto addEdge = [&](size_t from, size_t to) { edges.emplace_back(from, to); };

    for (size_t i = 0; i < count; i++)
    {
        if (!mods[i].info.enabled || blocked[i])
        {
            continue;
        }
        for (const Dependency &dep : mods[i].depends)
        {
            if (Lower(dep.name) == CsforgeApiId)
            {
                continue;
            }
            size_t j = findMod(dep.name);
            if (j < count && mods[j].info.enabled && !blocked[j])
            {
                addEdge(j, i);
            }
        }
        for (size_t j : optionalEdges[i])
        {
            addEdge(j, i);
        }
        for (const std::string &name : mods[i].loadAfter)
        {
            size_t j = findMod(name);
            if (j == count)
            {
                AddProblem(problems, mods[i].info.folder, false, std::format("load_after: no mod with id \"{}\"", name));
                continue;
            }
            if (mods[j].info.enabled && !blocked[j])
            {
                addEdge(j, i);
            }
        }
        for (const std::string &name : mods[i].loadBefore)
        {
            size_t j = findMod(name);
            if (j == count)
            {
                AddProblem(problems, mods[i].info.folder, false, std::format("load_before: no mod with id \"{}\"", name));
                continue;
            }
            if (mods[j].info.enabled && !blocked[j])
            {
                addEdge(i, j);
            }
        }
    }

    std::sort(edges.begin(), edges.end());
    edges.erase(std::unique(edges.begin(), edges.end()), edges.end());

    std::vector<std::vector<size_t>> out(count);
    std::vector<size_t> indegree(count, 0);
    for (const auto &[from, to] : edges)
    {
        out[from].push_back(to);
        indegree[to]++;
    }

    auto orderKey = [&](size_t a, size_t b) {
        return mods[a].info.priority != mods[b].info.priority ? mods[a].info.priority < mods[b].info.priority
                                                             : mods[a].info.folder < mods[b].info.folder;
    };
    std::set<size_t, decltype(orderKey)> ready(orderKey);
    for (size_t i = 0; i < count; i++)
    {
        if (indegree[i] == 0)
        {
            ready.insert(i);
        }
    }

    std::vector<size_t> order;
    order.reserve(count);
    std::vector<bool> placed(count, false);
    while (!ready.empty())
    {
        auto it = ready.begin();
        size_t current = *it;
        ready.erase(it);
        order.push_back(current);
        placed[current] = true;
        for (size_t next : out[current])
        {
            if (--indegree[next] == 0)
            {
                ready.insert(next);
            }
        }
    }

    // what's left is a load order cycle and the mods waiting for it
    std::vector<size_t> leftover;
    for (size_t i = 0; i < count; i++)
    {
        if (!placed[i])
        {
            leftover.push_back(i);
        }
    }

    if (!leftover.empty())
    {
        std::vector<bool> inLeftover(count, false);
        for (size_t i : leftover)
        {
            inLeftover[i] = true;
        }

        auto reachable = [&](size_t from) {
            std::vector<bool> seen(count, false);
            auto dfs = [&](auto &&self, size_t node) -> void {
                seen[node] = true;
                for (size_t next : out[node])
                {
                    if (inLeftover[next] && !seen[next])
                    {
                        self(self, next);
                    }
                }
            };
            dfs(dfs, from);
            return seen;
        };
        std::vector<std::vector<bool>> reach(count);
        for (size_t i : leftover)
        {
            reach[i] = reachable(i);
        }

        std::vector<bool> cycleMember(count, false);
        for (size_t a : leftover)
        {
            if (cycleMember[a])
            {
                continue;
            }

            std::vector<size_t> component;
            for (size_t b : leftover)
            {
                if (b == a || (reach[a][b] && reach[b][a]))
                {
                    component.push_back(b);
                }
            }
            bool selfLoop = std::find(out[a].begin(), out[a].end(), a) != out[a].end();
            if (component.size() == 1 && !selfLoop)
            {
                continue;
            }
            for (size_t member : component)
            {
                cycleMember[member] = true;
            }

            // a readable cycle inside the component: walk in folder order until a node repeats
            auto inComponent = [&](size_t node) { return std::find(component.begin(), component.end(), node) != component.end(); };
            std::vector<int> state(count, 0);
            std::vector<size_t> path;
            std::vector<size_t> cycle;
            auto findCycle = [&](auto &&self, size_t node) -> bool {
                state[node] = 1;
                path.push_back(node);
                for (size_t next : out[node])
                {
                    if (!inLeftover[next] || !inComponent(next))
                    {
                        continue;
                    }
                    if (state[next] == 0)
                    {
                        if (self(self, next))
                        {
                            return true;
                        }
                    }
                    else if (state[next] == 1)
                    {
                        auto at = std::find(path.begin(), path.end(), next);
                        cycle.assign(at, path.end());
                        cycle.push_back(next);
                        return true;
                    }
                }
                path.pop_back();
                state[node] = 2;
                return false;
            };
            findCycle(findCycle, component[0]);

            std::string trace;
            for (size_t k = 0; k < cycle.size(); k++)
            {
                trace += k ? " -> " : "";
                trace += mods[cycle[k]].info.id;
            }
            if (trace.empty())
            {
                trace = mods[component[0]].info.id;
            }
            std::string text = std::format("load order cycle: {}", trace);
            for (size_t member : component)
            {
                block(member, text);
            }
        }

        // mods waiting for a cycle member: tell them what they're waiting for
        bool progress = true;
        while (progress)
        {
            progress = false;
            for (size_t i : leftover)
            {
                if (blocked[i])
                {
                    continue;
                }
                for (const auto &[from, to] : edges)
                {
                    if (to == i && inLeftover[from] && blocked[from])
                    {
                        block(i, std::format("can't be ordered: waits for \"{}\", which isn't loaded ({})", mods[from].info.id, reason[from]));
                        progress = true;
                        break;
                    }
                }
            }
        }
        for (size_t i : leftover)
        {
            if (!blocked[i])
            {
                block(i, "can't be ordered: load order cycle");
            }
        }

        std::sort(leftover.begin(), leftover.end(), orderKey);
        order.insert(order.end(), leftover.begin(), leftover.end());
    }

    result.mods.reserve(count);
    for (size_t i : order)
    {
        ModInfo info = std::move(mods[i].info);
        info.infoBroken = !mods[i].usable;
        info.blocked = info.enabled && blocked[i];
        result.mods.push_back(std::move(info));
    }
    return result;
}

std::vector<ModInfo> ListMods()
{
    return ResolveMods().mods;
}

std::vector<ModStatus> ModStatuses()
{
    constexpr size_t MaxListedLost = 20;

    std::vector<ModInfo> mods = ListMods();
    std::vector<ModStatus> statuses;
    std::vector<std::vector<std::string>> modFiles;
    statuses.reserve(mods.size());

    for (ModInfo &mod : mods)
    {
        ModStatus status;
        std::vector<std::pair<std::string, std::filesystem::path>> files;
        CollectModFiles(Utf8Path(ModPath(mod, "files")), files);
        status.files = files.size();
        status.items = FileExists(ModPath(mod, "items_game.txt"));

        std::error_code ec;
        for (auto it = std::filesystem::directory_iterator{ Utf8Path(ModPath(mod, "")), ec }; !ec && it != std::filesystem::directory_iterator{}; it.increment(ec))
        {
            std::string name = Lower(PathUtf8(it->path().filename()));
            if (it->is_regular_file(ec) && name.starts_with("localization") && name.ends_with(".txt"))
            {
                status.localization = true;
            }
        }

        auto loaded = s_loadedState.find(mod.folder);
        status.changed = loaded == s_loadedState.end() || loaded->second.first != mod.enabled
            || (mod.enabled && loaded->second.second != mod.priority);

        status.problems = ProblemsOf(mod.folder);
        std::string contentText;
        status.content = FileExists(ModPath(mod, "content.json"))
            && ReadWholeFile(ModPath(mod, "content.json"), contentText);

        std::vector<std::string> paths;
        for (auto &[path, source] : files)
        {
            paths.push_back(path);
        }
        modFiles.push_back(std::move(paths));
        status.info = std::move(mod);
        statuses.push_back(std::move(status));
    }

    // the same file from two enabled mods: the later one in load order (higher priority) wins
    std::map<std::string, size_t> winner;
    for (size_t i = 0; i < statuses.size(); i++)
    {
        if (statuses[i].info.enabled && !statuses[i].info.blocked)
        {
            for (const std::string &path : modFiles[i])
            {
                winner[path] = i;
            }
        }
    }

    for (size_t i = 0; i < statuses.size(); i++)
    {
        if (!statuses[i].info.enabled || statuses[i].info.blocked)
        {
            continue;
        }

        for (const std::string &path : modFiles[i])
        {
            size_t won = winner[path];
            if (won != i)
            {
                statuses[i].lostFiles++;
                if (statuses[i].lost.size() < MaxListedLost)
                {
                    statuses[i].lost.emplace_back(path, statuses[won].info.folder);
                }
            }
        }
    }

    return statuses;
}

namespace
{
bool ContentEntries(const ModInfo &mod, JsonValue &root, std::string &error)
{
    std::string text;
    if (!ReadWholeFile(ModPath(mod, "content.json"), text))
    {
        error = "content.json can't be read";
        return false;
    }
    if (!ParseJson(text, root, error) || root.type != JsonValue::Type::Object)
    {
        if (error.empty()) error = "content.json has to be a JSON object";
        return false;
    }
    const JsonValue *entries = root.Find("entries");
    if (!entries || entries->type != JsonValue::Type::Array)
    {
        error = "content.json needs an \"entries\" array";
        return false;
    }
    for (const auto &[key, value] : root.members)
    {
        if (key != "entries")
        {
            error = std::format("content.json: unknown field \"{}\"", key);
            return false;
        }
    }
    for (const JsonValue &entry : entries->items)
    {
        if (entry.type != JsonValue::Type::Object)
        {
            error = "content.json: every entry has to be an object";
            return false;
        }
    }
    return true;
}

bool ValidRarity(std::string_view rarity)
{
    static constexpr std::array<std::string_view, 6> rarities = { "common", "uncommon", "rare", "mythical", "legendary", "ancient" };
    return std::find(rarities.begin(), rarities.end(), rarity) != rarities.end();
}

std::string ContentResourcePath(std::string_view type, std::string_view resource)
{
    if (resource.starts_with("panorama/"))
    {
        return std::string{ resource };
    }
    if (type == "paint_kit") return "panorama/images/econ/default_generated/" + std::string{ resource };
    if (type == "sticker") return "panorama/images/econ/stickers/" + std::string{ resource };
    if (type == "case") return "panorama/images/econ/weapon_cases/" + std::string{ resource };
    return std::string{ resource };
}

std::string StickerMaterialName(std::string_view material)
{
    std::string name{ material };
    if (name.starts_with("stickers/")) name.erase(0, 9);
    if (name.ends_with(".vmat")) name.resize(name.size() - 5);
    return name;
}

std::string CaseImageInventory(std::string_view resource)
{
    std::string image{ resource };
    if (image.starts_with("panorama/images/")) image.erase(0, 16);
    if (!image.starts_with("econ/")) image = "econ/weapon_cases/" + image;
    if (image.ends_with("_png.vtex_c")) image.resize(image.size() - 11);
    return image;
}

std::string ImageInventoryResource(std::string_view imageInventory)
{
    return "panorama/images/" + std::string{ imageInventory } + "_png.vtex_c";
}

int BotDifficultyLevel(const JsonValue *difficulty)
{
    if (!difficulty) return -1;
    if (difficulty->type == JsonValue::Type::String)
    {
        if (difficulty->text == "easy") return 0;
        if (difficulty->text == "normal") return 1;
        if (difficulty->text == "hard") return 2;
        if (difficulty->text == "expert") return 3;
        return -1;
    }
    if (difficulty->type == JsonValue::Type::Number)
    {
        int64_t level{};
        auto [end, ec] = std::from_chars(difficulty->text.data(), difficulty->text.data() + difficulty->text.size(), level);
        if (ec == std::errc{} && end == difficulty->text.data() + difficulty->text.size() && level >= 0 && level <= 3)
            return static_cast<int>(level);
    }
    return -1;
}

std::string AutoIconPath(std::string_view type, std::string_view name)
{
    if (type == "paint_kit") return "panorama/images/econ/default_generated/" + std::string{ name } + "_png.vtex_c";
    if (type == "sticker") return "panorama/images/econ/stickers/cs2gc/" + std::string{ name } + "_png.vtex_c";
    if (type == "case") return "panorama/images/econ/weapon_cases/crate_" + std::string{ name } + "_png.vtex_c";
    if (type == "keychain") return "panorama/images/econ/keychains/" + std::string{ name } + "_png.vtex_c";
    if (type == "music_kit") return "panorama/images/econ/music_kits/" + std::string{ name } + "_png.vtex_c";
    return {};
}

std::vector<std::string_view> FallbackIconCandidates(std::string_view type)
{
    if (type == "paint_kit")
        return { "panorama/images/econ/default_generated/weapon_ak47_ak_porcelain_light_png.vtex_c" };
    if (type == "sticker")
        return { "panorama/images/econ/stickers/alyx/art_vort_png.vtex_c" };
    if (type == "case")
        return { "panorama/images/econ/weapon_cases/weapon_case_generic_png.vtex_c" };
    if (type == "keychain")
        return { "panorama/images/econ/keychains/aus2025/kc_aus2025_png.vtex_c" };
    if (type == "music_kit")
        return { "panorama/images/econ/music_kits/3kliksphilip_01_png.vtex_c" };
    return {};
}

bool SafeContentPath(std::string_view path)
{
    return !path.empty() && path.find('\\') == std::string_view::npos
        && !path.starts_with('/') && path.find("..") == std::string_view::npos;
}

bool ContentOrGameFileExists(const ModInfo &mod, std::string_view path)
{
    if (FileExists(ModPath(mod, std::string{"files/"} + std::string{ path })))
        return true;
    std::vector<char> ignored;
    return VpkReadFile(Platform::GamePath("pak01_dir.vpk"), path, ignored);
}
}

void ValidateContent(const std::vector<ModInfo> &mods)
{
    std::map<std::pair<std::string, int64_t>, std::string> ids;
    std::set<std::string> paintKitNames;
    std::set<std::string> knownWeapons;
    s_generatedContent.clear();
    static constexpr std::array<std::string_view, 9> types = {
        "paint_kit", "music_kit", "sticker", "keychain", "case", "sound", "hud", "bot_profile", "localization" };
    auto firstId = [](std::string_view type) -> int64_t {
        if (type == "paint_kit") return 50000;
        if (type == "music_kit") return 20000;
        if (type == "sticker") return 30000;
        if (type == "keychain") return 40000;
        if (type == "case") return 40000;
        return 60000;
    };
    auto endId = [&](std::string_view type) -> int64_t {
        if (type == "paint_kit") return 59999;
        if (type == "music_kit") return 29999;
        if (type == "sticker") return 39999;
        if (type == "keychain") return 49999;
        if (type == "case") return 49999;
        return 69999;
    };
    auto sectionFor = [](std::string_view type) -> std::string_view {
        if (type == "paint_kit") return "paint_kits";
        if (type == "music_kit") return "music_definitions";
        if (type == "sticker") return "sticker_kits";
        if (type == "keychain") return "keychain_definitions";
        if (type == "case") return "items";
        return {};
    };
    auto reserveSchemaIds = [&](const KeyValue &schema, std::string_view owner) {
        const KeyValue *itemsGame = schema.GetSubkey("items_game");
        if (!itemsGame) return;
        for (std::string_view type : types)
        {
            const std::string_view sectionName = sectionFor(type);
            const KeyValue *section = sectionName.empty() ? nullptr : itemsGame->GetSubkey(sectionName);
            if (!section) continue;
            for (const KeyValue &definition : section->Subkeys())
            {
                int64_t value{};
                const std::string_view text = definition.Name();
                auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
                if (ec == std::errc{} && end == text.data() + text.size() && value > 0)
                    ids.try_emplace(std::pair{ std::string{type}, value }, std::string{owner});
                if (sectionName == "items")
                {
                    const std::string_view name = definition.GetString("name");
                    if (!name.empty()) knownWeapons.insert(std::string{ name });
                }
                if (sectionName == "paint_kits")
                {
                    const std::string_view name = definition.GetString("name");
                    if (!name.empty()) paintKitNames.insert(std::string{ name });
                }
            }
        }
    };
    std::vector<char> baseItemsData;
    if (VpkReadFile(Platform::GamePath("pak01_dir.vpk"), "scripts/items/items_game.txt", baseItemsData))
    {
        KeyValueRead baseSchema;
        if (baseSchema.MergeToFromBuffer("scripts/items/items_game.txt", baseItemsData.data(), baseItemsData.size()))
            reserveSchemaIds(baseSchema.Root(), "the game");
    }
    for (const ModInfo &candidate : mods)
    {
        if (!candidate.enabled || candidate.blocked || !FileExists(ModPath(candidate, "items_game.txt"))) continue;
        const std::string customPath = ModPath(candidate, "items_game.txt");
        KeyValueRead customSchema{ customPath.c_str() };
        if (customSchema.Good()) reserveSchemaIds(customSchema.Root(), candidate.folder);
    }
    for (const ModInfo &candidate : mods)
    {
        if (!candidate.enabled || candidate.blocked || !FileExists(ModPath(candidate, "content.json"))) continue;
        JsonValue content;
        std::string contentError;
        if (!ContentEntries(candidate, content, contentError)) continue;
        const JsonValue *entries = content.Find("entries");
        if (!entries) continue;
        for (const JsonValue &entry : entries->items)
        {
            const JsonValue *type = entry.Find("type");
            const JsonValue *name = entry.Find("name");
            if (type && type->type == JsonValue::Type::String && type->text == "paint_kit"
                && name && name->type == JsonValue::Type::String && !name->text.empty())
            {
                paintKitNames.insert(name->text);
            }
        }
    }
    for (const ModInfo &mod : mods)
    {
        if (!mod.enabled || mod.blocked || !FileExists(ModPath(mod, "content.json"))) continue;
        JsonValue root;
        std::string error;
        if (!ContentEntries(mod, root, error))
        {
            Problem(mod.folder, true, error);
            continue;
        }
        JsonValue *entries = root.Find("entries");
        if (!entries) continue;
        bool changed = false;
        std::string contentPath = ModPath(mod, "content.json");
        for (size_t i = 0; i < entries->items.size(); ++i)
        {
            JsonValue &entry = entries->items[i];
            const JsonValue *type = entry.type == JsonValue::Type::Object ? entry.Find("type") : nullptr;
            const JsonValue *id = entry.type == JsonValue::Type::Object ? entry.Find("id") : nullptr;
            if (!type || type->type != JsonValue::Type::String
                || std::find(types.begin(), types.end(), type->text) == types.end())
            {
                Problem(mod.folder, true, std::format("content.json: entries[{}].type is unknown", i));
                continue;
            }
            if (std::any_of(type->text.begin(), type->text.end(), [](unsigned char c) { return !std::islower(c) && c != '_'; }))
            {
                Problem(mod.folder, true, std::format("content.json: entries[{}].type must use lowercase letters and underscores", i));
                continue;
            }
            for (const auto &[key, value] : entry.members)
            {
                if (key != "type" && key != "id" && key != "resource" && key != "name" && key != "material"
                    && key != "display_name" && key != "description" && key != "rarity" && key != "style"
                    && key != "wear_min" && key != "wear_max" && key != "loot" && key != "image_inventory"
                    && key != "model" && key != "icon_base" && key != "tokens" && key != "difficulty"
                    && key != "modes" && key != "soundevent")
                {
                    Problem(mod.folder, false, std::format("content.json: entries[{}] has unknown field \"{}\"", i, key));
                }
            }
            if (!id || (id->type != JsonValue::Type::Number
                && !(id->type == JsonValue::Type::String && id->text == "auto")))
            {
                Problem(mod.folder, true, std::format("content.json: entries[{}].id has to be a positive integer or \"auto\"", i));
                continue;
            }
            int64_t number{};
            if (id->type == JsonValue::Type::String)
            {
                number = firstId(type->text);
                while (ids.contains({ type->text, number }) && number <= endId(type->text)) ++number;
                if (number > endId(type->text))
                {
                    Problem(mod.folder, true, std::format("content.json: no free auto ID for {}", type->text));
                    continue;
                }
                JsonValue *mutableId = entry.Find("id");
                mutableId->type = JsonValue::Type::Number;
                mutableId->text = std::to_string(number);
                changed = true;
            }
            else
            {
                auto [end, ec] = std::from_chars(id->text.data(), id->text.data() + id->text.size(), number);
                if (ec != std::errc{} || end != id->text.data() + id->text.size() || number <= 0)
                {
                    number = 0;
                }
            }
            if (number <= 0)
            {
                Problem(mod.folder, true, std::format("content.json: entries[{}].id has to be a positive integer", i));
                continue;
            }
            bool entryValid = true;
            auto requireString = [&](std::string_view field) -> const JsonValue * {
                const JsonValue *value = entry.Find(field);
                if (!value || value->type != JsonValue::Type::String)
                {
                    Problem(mod.folder, true, std::format("content.json: {} / {} needs field \"{}\"", type->text, number, field));
                    entryValid = false;
                    return nullptr;
                }
                return value;
            };
            auto optionalString = [&](std::string_view field) {
                const JsonValue *value = entry.Find(field);
                if (value && value->type != JsonValue::Type::String)
                {
                    Problem(mod.folder, true, std::format("content.json: {} / {} field \"{}\" has to be a string", type->text, number, field));
                    entryValid = false;
                }
            };
            if (type->text == "paint_kit")
            {
                for (const auto &[field, expected] : { std::pair<std::string_view, JsonValue::Type>{"name", JsonValue::Type::String},
                         {"material", JsonValue::Type::String}, {"rarity", JsonValue::Type::String},
                         {"style", JsonValue::Type::Number}, {"wear_min", JsonValue::Type::Number}, {"wear_max", JsonValue::Type::Number} })
                {
                    const JsonValue *value = entry.Find(field);
                    if (!value || value->type != expected)
                    {
                        Problem(mod.folder, true, std::format("content.json: paint_kit / {} needs field \"{}\"", number, field));
                        entryValid = false;
                    }
                }
                for (std::string_view field : { "display_name", "description", "resource" }) optionalString(field);
            }
            else if (type->text == "sticker")
            {
                for (std::string_view field : { "name", "rarity", "material" })
                    requireString(field);
                for (std::string_view field : { "display_name", "description", "resource" }) optionalString(field);
                if (entryValid)
                {
                    const JsonValue *name = entry.Find("name");
                    const JsonValue *rarity = entry.Find("rarity");
                    const JsonValue *material = entry.Find("material");
                    if (name->text.empty())
                    {
                        Problem(mod.folder, true, std::format("content.json: sticker / {} name is empty", number));
                        entryValid = false;
                    }
                    if (!ValidRarity(rarity->text))
                    {
                        Problem(mod.folder, true, std::format("content.json: sticker / {} rarity is invalid", number));
                        entryValid = false;
                    }
                    if (material->text.empty() || material->text.find("..") != std::string::npos
                        || material->text.find('\\') != std::string::npos
                        || !FileExists(ModPath(mod, std::string{"files/"} + material->text + "_c")))
                    {
                        Problem(mod.folder, true, std::format("content.json: sticker / {} material resource is missing or invalid", number));
                        entryValid = false;
                    }
                }
            }
            else if (type->text == "case")
            {
                requireString("name");
                for (std::string_view field : { "display_name", "description", "resource" }) optionalString(field);
                const JsonValue *loot = entry.Find("loot");
                if (!loot || loot->type != JsonValue::Type::Array || loot->items.empty())
                {
                    Problem(mod.folder, true, std::format("content.json: case / {} needs a non-empty \"loot\" array", number));
                    entryValid = false;
                }
                else
                {
                    for (size_t lootIndex = 0; lootIndex < loot->items.size(); ++lootIndex)
                    {
                        const JsonValue &item = loot->items[lootIndex];
                        if (item.type != JsonValue::Type::Object)
                        {
                            Problem(mod.folder, true, std::format("content.json: case / {} loot[{}] has to be an object", number, lootIndex));
                            entryValid = false;
                            continue;
                        }
                        const JsonValue *paintKit = item.Find("paint_kit");
                        const JsonValue *weapon = item.Find("weapon");
                        const JsonValue *rarity = item.Find("rarity");
                        if (!paintKit || paintKit->type != JsonValue::Type::String || paintKit->text.empty())
                        {
                            Problem(mod.folder, true, std::format("content.json: case / {} loot[{}] needs \"paint_kit\"", number, lootIndex));
                            entryValid = false;
                        }
                        else if (!paintKitNames.contains(paintKit->text))
                        {
                            Problem(mod.folder, true, std::format("content.json: case / {} references unknown paint_kit \"{}\"", number, paintKit->text));
                            entryValid = false;
                        }
                        if (!weapon || weapon->type != JsonValue::Type::String || !weapon->text.starts_with("weapon_"))
                        {
                            Problem(mod.folder, true, std::format("content.json: case / {} loot[{}] needs \"weapon\" like \"weapon_ak47\"", number, lootIndex));
                            entryValid = false;
                        }
                        else if (!knownWeapons.contains(weapon->text))
                        {
                            Problem(mod.folder, true, std::format("content.json: case / {} references unknown weapon \"{}\"", number, weapon->text));
                            entryValid = false;
                        }
                        if (!rarity || rarity->type != JsonValue::Type::String || !ValidRarity(rarity->text))
                        {
                            Problem(mod.folder, true, std::format("content.json: case / {} loot[{}] rarity is invalid", number, lootIndex));
                            entryValid = false;
                        }
                    }
                }
            }
            else if (type->text == "sound")
            {
                const JsonValue *resource = requireString("resource");
                optionalString("soundevent");
                if (entryValid && resource && !resource->text.ends_with(".vsnd_c"))
                {
                    Problem(mod.folder, true, std::format("content.json: sound / {} resource has to be a .vsnd_c file", number));
                    entryValid = false;
                }
            }
            else if (type->text == "keychain" || type->text == "music_kit")
            {
                const std::vector<std::string_view> fields = type->text == "keychain"
                    ? std::vector<std::string_view>{ "name", "rarity", "model" }
                    : std::vector<std::string_view>{ "name" };
                for (std::string_view field : fields) requireString(field);
                for (std::string_view field : { "display_name", "description", "image_inventory", "model", "soundevent" })
                    optionalString(field);
                const JsonValue *image = entry.Find("image_inventory");
                if (image && image->type == JsonValue::Type::String)
                {
                    const bool validPath = SafeContentPath(image->text);
                    const std::string imageFile = validPath ? ImageInventoryResource(image->text) : std::string{};
                    if (!validPath || !FileExists(ModPath(mod, std::string{"files/"} + imageFile)))
                    {
                        Problem(mod.folder, true, std::format("content.json: {} / {} image_inventory is missing files/{}", type->text, number, imageFile));
                        entryValid = false;
                    }
                }
                if (type->text == "keychain")
                {
                    const JsonValue *rarity = entry.Find("rarity");
                    if (entryValid && rarity && rarity->type == JsonValue::Type::String && !ValidRarity(rarity->text))
                    {
                        Problem(mod.folder, true, std::format("content.json: keychain / {} rarity is invalid", number));
                        entryValid = false;
                    }
                    if (const JsonValue *iconBase = entry.Find("icon_base"); iconBase && iconBase->type != JsonValue::Type::String)
                    {
                        Problem(mod.folder, true, std::format("content.json: keychain / {} icon_base has to be a string", number));
                        entryValid = false;
                    }
                }
                if (const JsonValue *model = entry.Find("model"); model && model->type == JsonValue::Type::String)
                {
                    if (!SafeContentPath(model->text) || !FileExists(ModPath(mod, std::string{"files/"} + model->text + "_c")))
                    {
                        Problem(mod.folder, true, std::format("content.json: {} / {} model is missing or invalid", type->text, number));
                        entryValid = false;
                    }
                }
            }
            else if (type->text == "localization")
            {
                const JsonValue *tokens = entry.Find("tokens");
                if (!tokens || tokens->type != JsonValue::Type::Object || tokens->members.empty())
                {
                    Problem(mod.folder, true, std::format("content.json: localization / {} needs a non-empty \"tokens\" object", number));
                    entryValid = false;
                }
                else
                {
                    for (const auto &[key, value] : tokens->members)
                    {
                        if (key.empty() || value.type != JsonValue::Type::String)
                        {
                            Problem(mod.folder, true, std::format("content.json: localization / {} tokens have to map names to strings", number));
                            entryValid = false;
                            break;
                        }
                    }
                }
            }
            else if (type->text == "hud")
            {
                requireString("resource");
            }
            else if (type->text == "bot_profile")
            {
                const JsonValue *difficulty = entry.Find("difficulty");
                const JsonValue *modes = entry.Find("modes");
                if (BotDifficultyLevel(difficulty) < 0)
                {
                    Problem(mod.folder, true, std::format("content.json: bot_profile / {} difficulty has to be easy, normal, hard, expert or 0-3", number));
                    entryValid = false;
                }
                if (!modes || modes->type != JsonValue::Type::Array || modes->items.empty())
                {
                    Problem(mod.folder, true, std::format("content.json: bot_profile / {} needs a non-empty \"modes\" array", number));
                    entryValid = false;
                }
                else
                {
                    for (size_t modeIndex = 0; modeIndex < modes->items.size(); ++modeIndex)
                    {
                        const JsonValue &mode = modes->items[modeIndex];
                        const bool validMode = mode.type == JsonValue::Type::String && !mode.text.empty()
                            && std::all_of(mode.text.begin(), mode.text.end(), [](unsigned char c) {
                                return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
                            });
                        if (!validMode)
                        {
                            Problem(mod.folder, true, std::format("content.json: bot_profile / {} modes[{}] is invalid", number, modeIndex));
                            entryValid = false;
                        }
                    }
                }
            }
            if (const JsonValue *soundevent = entry.Find("soundevent"); soundevent && soundevent->type == JsonValue::Type::String)
            {
                if (!SafeContentPath(soundevent->text) || !ContentOrGameFileExists(mod, soundevent->text))
                {
                    Problem(mod.folder, true, std::format("content.json: {} / {} references missing soundevent \"{}\"", type->text, number, soundevent->text));
                    entryValid = false;
                }
            }
            if (const JsonValue *resource = entry.Find("resource"))
            {
                const bool validPath = resource->type == JsonValue::Type::String && !resource->text.empty()
                    && resource->text.find('\\') == std::string::npos
                    && !resource->text.starts_with('/')
                    && resource->text.find("..") == std::string::npos;
                if (!validPath)
                {
                    Problem(mod.folder, true, std::format("content.json: {} / {} has an invalid resource path", type->text, number));
                    entryValid = false;
                }
                else
                {
                    const std::string resourceFile = ContentResourcePath(type->text, resource->text);
                    if (!FileExists(ModPath(mod, std::string{"files/"} + resourceFile)))
                    {
                        Problem(mod.folder, true, std::format("content.json: {} / {} references missing files/{}", type->text, number, resourceFile));
                        entryValid = false;
                    }
                }
            }
            if (type->text == "paint_kit" && entryValid)
            {
                double wearMin{}, wearMax{};
                const JsonValue *min = entry.Find("wear_min"), *max = entry.Find("wear_max");
                auto parseFloat = [](const JsonValue *value, double &out) {
                    if (!value || value->type != JsonValue::Type::Number) return false;
                    char *end{};
                    out = std::strtod(value->text.c_str(), &end);
                    return end == value->text.c_str() + value->text.size() && std::isfinite(out);
                };
                const JsonValue *style = entry.Find("style");
                const JsonValue *rarity = entry.Find("rarity");
                const JsonValue *material = entry.Find("material");
                const std::string rarityName = rarity ? rarity->text : "";
                const std::string materialPath = material ? material->text : "";
                if (!parseFloat(min, wearMin) || !parseFloat(max, wearMax) || wearMin < 0 || wearMax > 1 || wearMin > wearMax)
                {
                    Problem(mod.folder, true, std::format("content.json: paint_kit / {} has invalid wear range", number));
                    entryValid = false;
                }
                if (!style || style->type != JsonValue::Type::Number || style->text.find_first_not_of("0123456789") != std::string::npos)
                {
                    Problem(mod.folder, true, std::format("content.json: paint_kit / {} style has to be a non-negative integer", number));
                    entryValid = false;
                }
                if (!rarity || rarity->type != JsonValue::Type::String || !ValidRarity(rarityName))
                {
                    Problem(mod.folder, true, std::format("content.json: paint_kit / {} rarity is invalid", number));
                    entryValid = false;
                }
                if (!material || material->type != JsonValue::Type::String || materialPath.empty()
                    || materialPath.find("..") != std::string::npos || materialPath.find('\\') != std::string::npos
                    || !FileExists(ModPath(mod, std::string{"files/"} + materialPath + "_c")))
                {
                    Problem(mod.folder, true, std::format("content.json: paint_kit / {} material resource is missing or invalid", number));
                    entryValid = false;
                }
            }
            if (!entryValid) continue;
            auto [it, inserted] = ids.emplace(std::pair{ type->text, number }, mod.folder);
            if (!inserted)
            {
                Problem(mod.folder, true, std::format("content conflict: {} / {} is also declared by {}", type->text, number, it->second));
            }
            else if (type->text == "paint_kit" || type->text == "sticker" || type->text == "case"
                || type->text == "music_kit" || type->text == "keychain" || type->text == "localization"
                || type->text == "bot_profile")
            {
                s_generatedContent.emplace(type->text, mod.folder, number);
            }
        }
        if (changed)
        {
            std::string serialized = WriteJson(root);
            FILE *file = Platform::OpenFile(contentPath, "wb");
            if (file)
            {
                fwrite(serialized.data(), 1, serialized.size(), file);
                fclose(file);
                Platform::Print("CSForge: {}: assigned persistent content IDs\n", mod.folder);
            }
            else
            {
                Problem(mod.folder, true, "content.json: can't save assigned IDs");
            }
        }
    }
}

std::vector<std::pair<std::string, std::string>> GeneratedContent(const ModInfo &mod)
{
    std::vector<std::pair<std::string, std::string>> result;
    if (!mod.enabled || mod.blocked || !FileExists(ModPath(mod, "content.json"))) return result;
    JsonValue root;
    std::string error;
    if (!ContentEntries(mod, root, error)) return result;
    const JsonValue *entries = root.Find("entries");
    if (!entries) return result;
    auto string = [](const JsonValue &object, std::string_view key, std::string fallback = {}) {
        const JsonValue *value = object.Find(key);
        return value && value->type == JsonValue::Type::String ? value->text : std::string{ fallback };
    };
    auto number = [](const JsonValue &object, std::string_view key, std::string_view fallback) {
        const JsonValue *value = object.Find(key);
        return value && value->type == JsonValue::Type::Number ? value->text : std::string{ fallback };
    };
    auto quote = [](std::string_view value) {
        std::string out;
        for (char c : value) { if (c == '\\' || c == '"') out.push_back('\\'); out.push_back(c); }
        return out;
    };
    auto generated = [&](const JsonValue &entry, const std::string &type, const std::string &id) {
        int64_t parsedId{};
        auto [end, ec] = std::from_chars(id.data(), id.data() + id.size(), parsedId);
        return ec == std::errc{} && end == id.data() + id.size()
            && s_generatedContent.contains({ type, mod.folder, parsedId });
    };
    std::string kits, rarities, stickerKits, musicKits, keychains, items, revolving, clientLoot, itemSets, localization;
    std::vector<std::pair<std::string, std::string>> extraFiles;
    for (const JsonValue &entry : entries->items)
    {
        const std::string type = string(entry, "type");
        const std::string id = number(entry, "id", "0");
        if (type == "paint_kit" && generated(entry, type, id))
        {
            const std::string name = string(entry, "name", std::string{"csforge_content_"} + id);
            const std::string rarity = string(entry, "rarity", "common");
            const std::string material = string(entry, "material");
            const JsonValue *display = entry.Find("display_name"), *description = entry.Find("description");
            const JsonValue *style = entry.Find("style"), *wearMin = entry.Find("wear_min"), *wearMax = entry.Find("wear_max");
            const JsonValue *resource = entry.Find("resource");
            if (id == "0" || name.empty() || rarity.empty() || material.empty()
                || !style || style->type != JsonValue::Type::Number
                || !wearMin || wearMin->type != JsonValue::Type::Number
                || !wearMax || wearMax->type != JsonValue::Type::Number) continue;
            if (resource && resource->type == JsonValue::Type::String)
            {
                const std::string preview = ContentResourcePath("paint_kit", resource->text);
                if (!FileExists(ModPath(mod, std::string{"files/"} + preview))) continue;
            }
            const std::string materialFile = material + "_c";
            if (!FileExists(ModPath(mod, std::string{"files/"} + materialFile))) continue;
            const std::string displayText = display && display->type == JsonValue::Type::String ? display->text : name;
            const std::string descriptionText = description && description->type == JsonValue::Type::String ? description->text : std::string{};
            kits += std::format("\n\t\t\"{}\"\n\t\t{{\n\t\t\t\"name\"\t\t\"{}\"\n\t\t\t\"description_string\"\t\t\"#PaintKit_{}_Description\"\n\t\t\t\"description_tag\"\t\t\"#PaintKit_{}_Tag\"\n\t\t\t\"style\"\t\t\"{}\"\n\t\t\t\"wear_remap_min\"\t\t\"{}\"\n\t\t\t\"wear_remap_max\"\t\t\"{}\"\n\t\t\t\"composite_material_path\"\t\t\"{}\"\n\t\t}}", id, quote(name), quote(name), quote(name), number(entry, "style", "0"), number(entry, "wear_min", "0.000000"), number(entry, "wear_max", "1.000000"), quote(material));
            rarities += std::format("\n\t\t\"{}\"\t\t\"{}\"", quote(name), quote(rarity));
            localization += std::format("\n\t\t\"PaintKit_{}_Tag\"\t\t\"{}\"\n\t\t\"PaintKit_{}_Description\"\t\t\"{}\"", quote(name), quote(displayText), quote(name), quote(descriptionText));
        }
        else if (type == "sticker" && generated(entry, type, id))
        {
            const std::string name = string(entry, "name");
            const std::string rarity = string(entry, "rarity");
            const std::string material = string(entry, "material");
            const std::string display = string(entry, "display_name", name);
            const std::string description = string(entry, "description");
            const JsonValue *resource = entry.Find("resource");
            if (id == "0" || name.empty() || material.empty() || !ValidRarity(rarity)
                || !FileExists(ModPath(mod, std::string{"files/"} + material + "_c"))) continue;
            if (resource && resource->type == JsonValue::Type::String
                && !FileExists(ModPath(mod, std::string{"files/"} + ContentResourcePath("sticker", resource->text)))) continue;
            stickerKits += "\n\t\t\"" + id + "\"\n\t\t{\n";
            stickerKits += "\t\t\t\"name\"\t\t\"" + quote(name) + "\"\n";
            stickerKits += "\t\t\t\"item_name\"\t\t\"#StickerKit_" + quote(name) + "\"\n";
            stickerKits += "\t\t\t\"description_string\"\t\t\"#StickerKit_desc_" + quote(name) + "\"\n";
            stickerKits += "\t\t\t\"sticker_material\"\t\t\"" + quote(StickerMaterialName(material)) + "\"\n";
            stickerKits += "\t\t\t\"item_rarity\"\t\t\"" + quote(rarity) + "\"\n\t\t}\n";
            localization += "\n\t\t\"StickerKit_" + quote(name) + "\"\t\t\"" + quote(display) + "\"\n";
            localization += "\t\t\"StickerKit_desc_" + quote(name) + "\"\t\t\"" + quote(description) + "\"\n";
        }
        else if (type == "case" && generated(entry, type, id))
        {
            const std::string name = string(entry, "name");
            const std::string display = string(entry, "display_name", name);
            const std::string description = string(entry, "description");
            const JsonValue *resource = entry.Find("resource");
            const JsonValue *loot = entry.Find("loot");
            if (id == "0" || name.empty() || !loot || loot->type != JsonValue::Type::Array) continue;
            if (resource && resource->type == JsonValue::Type::String
                && !FileExists(ModPath(mod, std::string{"files/"} + ContentResourcePath("case", resource->text)))) continue;
            std::map<std::string, std::vector<std::string>> byRarity;
            std::vector<std::string> allLoot;
            for (const JsonValue &lootEntry : loot->items)
            {
                if (lootEntry.type != JsonValue::Type::Object) continue;
                const std::string paintKit = string(lootEntry, "paint_kit");
                const std::string weapon = string(lootEntry, "weapon");
                const std::string rarity = string(lootEntry, "rarity");
                if (paintKit.empty() || weapon.empty() || !ValidRarity(rarity)) continue;
                const std::string listEntry = "[" + paintKit + "]" + weapon;
                byRarity[rarity].push_back(listEntry);
                allLoot.push_back(listEntry);
            }
            if (allLoot.empty()) continue;
            const std::string imageInventory = resource && resource->type == JsonValue::Type::String
                ? CaseImageInventory(resource->text) : "econ/weapon_cases/crate_" + name;
            items += "\n\t\t\"" + id + "\"\n\t\t{\n";
            items += "\t\t\t\"name\"\t\t\"crate_" + quote(name) + "\"\n";
            items += "\t\t\t\"item_name\"\t\t\"#CSGO_crate_" + quote(name) + "\"\n";
            items += "\t\t\t\"item_description\"\t\t\"#CSGO_crate_" + quote(name) + "_desc\"\n";
            items += "\t\t\t\"image_inventory\"\t\t\"" + quote(imageInventory) + "\"\n";
            items += "\t\t\t\"prefab\"\t\t\"weapon_case_selfopening_collection\"\n";
            items += "\t\t\t\"attributes\"\n\t\t\t{\n\t\t\t\t\"set supply crate series\"\n\t\t\t\t{\n";
            items += "\t\t\t\t\t\"attribute_class\"\t\t\"supply_crate_series\"\n";
            items += "\t\t\t\t\t\"value\"\t\t\"" + id + "\"\n\t\t\t\t}\n\t\t\t}\n";
            items += "\t\t\t\"tags\"\n\t\t\t{\n\t\t\t\t\"ItemSet\"\n\t\t\t\t{\n";
            items += "\t\t\t\t\t\"tag_value\"\t\t\"set_" + quote(name) + "\"\n";
            items += "\t\t\t\t\t\"tag_text\"\t\t\"#CSGO_set_" + quote(name) + "\"\n";
            items += "\t\t\t\t\t\"tag_group\"\t\t\"ItemSet\"\n";
            items += "\t\t\t\t\t\"tag_group_text\"\t\t\"#SFUI_InvTooltip_SetTag\"\n\t\t\t\t}\n\t\t\t}\n\t\t}\n";
            revolving += "\n\t\t\"" + id + "\"\t\t\"crate_" + quote(name) + "_lootlist\"";
            static constexpr std::array<std::string_view, 6> order = { "common", "uncommon", "rare", "mythical", "legendary", "ancient" };
            for (std::string_view rarity : order)
            {
                auto found = byRarity.find(std::string{ rarity });
                if (found == byRarity.end()) continue;
                clientLoot += "\n\t\t\"crate_" + quote(name) + "_" + std::string{ rarity } + "\"\n\t\t{\n";
                for (const std::string &listEntry : found->second)
                    clientLoot += "\t\t\t\"" + quote(listEntry) + "\"\t\t\"1\"\n";
                clientLoot += "\t\t}\n";
            }
            clientLoot += "\n\t\t\"crate_" + quote(name) + "_lootlist\"\n\t\t{\n";
            for (std::string_view rarity : order)
            {
                if (byRarity.contains(std::string{ rarity }))
                    clientLoot += "\t\t\t\"crate_" + quote(name) + "_" + std::string{ rarity } + "\"\t\t\"1\"\n";
            }
            clientLoot += "\t\t}\n";
            itemSets += "\n\t\t\"set_" + quote(name) + "\"\n\t\t{\n";
            itemSets += "\t\t\t\"name\"\t\t\"#CSGO_set_" + quote(name) + "\"\n";
            itemSets += "\t\t\t\"set_description\"\t\t\"#CSGO_set_" + quote(name) + "_desc\"\n";
            itemSets += "\t\t\t\"is_collection\"\t\t\"1\"\n";
            itemSets += "\t\t\t\"items\"\n\t\t\t{\n";
            for (const std::string &listEntry : allLoot)
                itemSets += "\t\t\t\t\"" + quote(listEntry) + "\"\t\t\"1\"\n";
            itemSets += "\t\t\t}\n\t\t}\n";
            localization += "\n\t\t\"CSGO_crate_" + quote(name) + "\"\t\t\"" + quote(display) + "\"\n";
            localization += "\t\t\"CSGO_crate_" + quote(name) + "_desc\"\t\t\"" + quote(description) + "\"\n";
            localization += "\t\t\"CSGO_set_" + quote(name) + "\"\t\t\"" + quote(display) + "\"\n";
            localization += "\t\t\"CSGO_set_" + quote(name) + "_desc\"\t\t\"" + quote(description) + "\"\n";
        }
        else if (type == "keychain" && generated(entry, type, id))
        {
            const std::string name = string(entry, "name");
            const std::string display = string(entry, "display_name", name);
            const std::string description = string(entry, "description");
            const std::string rarity = string(entry, "rarity");
            const std::string imageInventory = string(entry, "image_inventory", "econ/keychains/" + name);
            const std::string model = string(entry, "model");
            const std::string iconBase = string(entry, "icon_base");
            const JsonValue *image = entry.Find("image_inventory");
            if (id == "0" || name.empty() || !ValidRarity(rarity) || model.empty()
                || !FileExists(ModPath(mod, std::string{"files/"} + model + "_c"))) continue;
            if (image && image->type == JsonValue::Type::String
                && !FileExists(ModPath(mod, std::string{"files/"} + ImageInventoryResource(imageInventory)))) continue;
            keychains += "\n\t\t\"" + id + "\"\n\t\t{\n";
            keychains += "\t\t\t\"name\"\t\t\"" + quote(name) + "\"\n";
            keychains += "\t\t\t\"loc_name\"\t\t\"#keychain_" + quote(name) + "\"\n";
            keychains += "\t\t\t\"loc_description\"\t\t\"#keychain_" + quote(name) + "_desc\"\n";
            keychains += "\t\t\t\"item_rarity\"\t\t\"" + quote(rarity) + "\"\n";
            keychains += "\t\t\t\"image_inventory\"\t\t\"" + quote(imageInventory) + "\"\n";
            keychains += "\t\t\t\"pedestal_display_model\"\t\t\"" + quote(model) + "\"\n";
            if (!iconBase.empty()) keychains += "\t\t\t\"icon_base\"\t\t\"" + quote(iconBase) + "\"\n";
            keychains += "\t\t}\n";
            localization += "\n\t\t\"keychain_" + quote(name) + "\"\t\t\"" + quote(display) + "\"\n";
            localization += "\t\t\"keychain_" + quote(name) + "_desc\"\t\t\"" + quote(description) + "\"\n";
        }
        else if (type == "music_kit" && generated(entry, type, id))
        {
            const std::string name = string(entry, "name");
            const std::string display = string(entry, "display_name", name);
            const std::string description = string(entry, "description");
            const std::string imageInventory = string(entry, "image_inventory", "econ/music_kits/" + name);
            const std::string model = string(entry, "model");
            const JsonValue *image = entry.Find("image_inventory");
            if (id == "0" || name.empty()
                || (!model.empty() && !FileExists(ModPath(mod, std::string{"files/"} + model + "_c")))) continue;
            if (image && image->type == JsonValue::Type::String
                && !FileExists(ModPath(mod, std::string{"files/"} + ImageInventoryResource(imageInventory)))) continue;
            musicKits += "\n\t\t\"" + id + "\"\n\t\t{\n";
            musicKits += "\t\t\t\"name\"\t\t\"" + quote(name) + "\"\n";
            musicKits += "\t\t\t\"loc_name\"\t\t\"#musickit_" + quote(name) + "\"\n";
            musicKits += "\t\t\t\"loc_description\"\t\t\"#musickit_" + quote(name) + "_desc\"\n";
            musicKits += "\t\t\t\"image_inventory\"\t\t\"" + quote(imageInventory) + "\"\n";
            if (!model.empty()) musicKits += "\t\t\t\"pedestal_display_model\"\t\t\"" + quote(model) + "\"\n";
            musicKits += "\t\t}\n";
            localization += "\n\t\t\"musickit_" + quote(name) + "\"\t\t\"" + quote(display) + "\"\n";
            localization += "\t\t\"musickit_" + quote(name) + "_desc\"\t\t\"" + quote(description) + "\"\n";
        }
        else if (type == "localization" && generated(entry, type, id))
        {
            const JsonValue *tokens = entry.Find("tokens");
            if (!tokens || tokens->type != JsonValue::Type::Object) continue;
            for (const auto &[key, value] : tokens->members)
            {
                if (value.type == JsonValue::Type::String)
                    localization += "\n\t\t\"" + quote(key) + "\"\t\t\"" + quote(value.text) + "\"\n";
            }
        }
        else if (type == "bot_profile" && generated(entry, type, id))
        {
            const JsonValue *modes = entry.Find("modes");
            const int level = BotDifficultyLevel(entry.Find("difficulty"));
            if (level < 0 || !modes || modes->type != JsonValue::Type::Array) continue;
            for (const JsonValue &mode : modes->items)
            {
                if (mode.type != JsonValue::Type::String || mode.text.empty()) continue;
                const std::string cfgPath = "cfg/gamemode_" + mode.text + "_server.cfg";
                std::string cfg = "// made by CSForge content.json\n";
                cfg += "bot_difficulty " + std::to_string(level) + "\n";
                cfg += "custom_bot_difficulty " + std::to_string(level + 2) + "\n";
                cfg += "bot_dont_shoot 0\n";
                cfg += "echo \"CSForge bots: bot_difficulty " + std::to_string(level)
                    + ", custom_bot_difficulty " + std::to_string(level + 2) + " (" + mode.text + ")\"\n";
                extraFiles.emplace_back(cfgPath, std::move(cfg));
            }
        }
    }
    std::string itemsGame = "\"items_game\"\n{\n";
    bool hasItemsGame = false;
    if (!kits.empty())
    {
        hasItemsGame = true;
        itemsGame += "\t\"paint_kits\"\n\t{\n" + kits + "\t}\n";
        itemsGame += "\t\"paint_kits_rarity\"\n\t{\n" + rarities + "\t}\n";
    }
    if (!stickerKits.empty())
    {
        hasItemsGame = true;
        itemsGame += "\t\"sticker_kits\"\n\t{\n" + stickerKits + "\t}\n";
    }
    if (!musicKits.empty())
    {
        hasItemsGame = true;
        itemsGame += "\t\"music_definitions\"\n\t{\n" + musicKits + "\t}\n";
    }
    if (!keychains.empty())
    {
        hasItemsGame = true;
        itemsGame += "\t\"keychain_definitions\"\n\t{\n" + keychains + "\t}\n";
    }
    if (!items.empty())
    {
        hasItemsGame = true;
        itemsGame += "\t\"items\"\n\t{\n" + items + "\t}\n";
    }
    if (!revolving.empty())
    {
        hasItemsGame = true;
        itemsGame += "\t\"revolving_loot_lists\"\n\t{\n" + revolving + "\n\t}\n";
    }
    if (!clientLoot.empty())
    {
        hasItemsGame = true;
        itemsGame += "\t\"client_loot_lists\"\n\t{\n" + clientLoot + "\t}\n";
    }
    if (!itemSets.empty())
    {
        hasItemsGame = true;
        itemsGame += "\t\"item_sets\"\n\t{\n" + itemSets + "\t}\n";
    }
    if (hasItemsGame)
    {
        result.emplace_back("scripts/items/items_game.txt", itemsGame + "}\n");
    }
    if (!localization.empty())
    {
        result.emplace_back("resource/csgo_english.txt", "\"lang\" { \"Tokens\" {" + localization + "} }");
    }
    for (auto &file : extraFiles)
    {
        result.push_back(std::move(file));
    }
    return result;
}

std::vector<std::pair<std::string, std::string>> GeneratedBinaryContent(const ModInfo &mod)
{
    std::vector<std::pair<std::string, std::string>> result;
    if (!mod.enabled || mod.blocked || !FileExists(ModPath(mod, "content.json"))) return result;
    JsonValue root;
    std::string error;
    if (!ContentEntries(mod, root, error)) return result;
    const JsonValue *entries = root.Find("entries");
    if (!entries) return result;
    auto string = [](const JsonValue &object, std::string_view key, std::string fallback = {}) {
        const JsonValue *value = object.Find(key);
        return value && value->type == JsonValue::Type::String ? value->text : std::string{ fallback };
    };
    auto number = [](const JsonValue &object, std::string_view key, std::string_view fallback) {
        const JsonValue *value = object.Find(key);
        return value && value->type == JsonValue::Type::Number ? value->text : std::string{ fallback };
    };
    for (const JsonValue &entry : entries->items)
    {
        const std::string type = string(entry, "type");
        if (type != "paint_kit" && type != "sticker" && type != "case" && type != "keychain" && type != "music_kit") continue;
        const std::string name = string(entry, "name");
        const std::string id = number(entry, "id", "0");
        int64_t parsedId{};
        auto [end, ec] = std::from_chars(id.data(), id.data() + id.size(), parsedId);
        if (ec != std::errc{} || end != id.data() + id.size()
            || !s_generatedContent.contains({ type, mod.folder, parsedId }) || name.empty()) continue;
        const JsonValue *iconField = entry.Find(type == "keychain" || type == "music_kit" ? "image_inventory" : "resource");
        if (iconField && iconField->type == JsonValue::Type::String && !iconField->text.empty()) continue;
        const std::string iconPath = AutoIconPath(type, name);
        if (iconPath.empty() || FileExists(ModPath(mod, std::string{"files/"} + iconPath))) continue;
        std::vector<char> icon;
        bool found = false;
        for (std::string_view candidate : FallbackIconCandidates(type))
        {
            if (VpkReadFile(Platform::GamePath("pak01_dir.vpk"), candidate, icon))
            {
                found = true;
                break;
            }
        }
        if (!found)
        {
            Problem(mod.folder, true, std::format("content.json: {} / {} auto icon isn't available", type, id));
            continue;
        }
        result.emplace_back(iconPath, std::string(icon.begin(), icon.end()));
    }
    return result;
}

// "key" "value" in a flat KeyValues text: replaces the first value of key, or adds the pair before
// the last closing brace. Text level, so comments and the other keys stay as they are.
static bool SetKeyValueText(std::string &text, std::string_view key, std::string_view value)
{
    std::string lower = Lower(text);
    std::string quotedKey = "\"" + Lower(key) + "\"";

    for (size_t at = lower.find(quotedKey); at != std::string::npos; at = lower.find(quotedKey, at + 1))
    {
        size_t open = at + quotedKey.size();
        while (open < text.size() && (text[open] == ' ' || text[open] == '\t'))
        {
            open++;
        }

        if (open == at + quotedKey.size() || open >= text.size() || text[open] != '"')
        {
            continue; // not a key followed by a quoted value
        }

        size_t close = text.find('"', open + 1);
        if (close == std::string::npos || text.find('\n', open) < close)
        {
            continue;
        }

        text.replace(open + 1, close - open - 1, value);
        return true;
    }

    size_t brace = text.rfind('}');
    if (brace == std::string::npos)
    {
        return false;
    }

    text.insert(brace, "\t\"" + std::string{ key } + "\"\t\"" + std::string{ value } + "\"\n");
    return true;
}

// Writes the requested settings into mod.json, preserving other fields.
static bool SetJsonState(const std::string &path, bool enabled, std::optional<int> priority, std::string &error)
{
    std::string text;
    if (!ReadWholeFile(path, text))
    {
        error = "can't read " + path;
        return false;
    }

    JsonValue root;
    std::string parseError;
    if (!ParseJson(text, root, parseError) || root.type != JsonValue::Type::Object)
    {
        error = "mod.json doesn't parse: " + (parseError.empty() ? std::string{ "expected an object at the top" } : parseError);
        return false;
    }

    auto set = [&](std::string_view key, JsonValue value) {
        for (auto &[name, current] : root.members)
        {
            if (name == key)
            {
                current = std::move(value);
                return;
            }
        }
        root.members.emplace_back(std::string{ key }, std::move(value));
    };

    JsonValue enabledValue;
    enabledValue.type = JsonValue::Type::Bool;
    enabledValue.boolean = enabled;
    set("enabled", std::move(enabledValue));

    if (priority)
    {
        JsonValue priorityValue;
        priorityValue.type = JsonValue::Type::Number;
        priorityValue.text = std::to_string(*priority);
        set("priority", std::move(priorityValue));
    }

    std::string out = WriteJson(root);
    std::string temp = path + ".tmp";
    FILE *f = Platform::OpenFile(temp, "wb");
    if (!f)
    {
        error = "can't write " + path;
        return false;
    }
    bool written = fwrite(out.data(), 1, out.size(), f) == out.size();
    fclose(f);
    if (!written || !Platform::ReplaceWith(temp, path))
    {
        Platform::RemoveFile(temp);
        error = "can't write " + path;
        return false;
    }
    return true;
}

static bool WriteModState(std::string_view folder, bool enabled, std::optional<int> priority, std::string &error)
{
    // only folders ListMods knows: the name comes from the editor's websocket
    std::vector<ModInfo> mods = ListMods();
    auto mod = std::find_if(mods.begin(), mods.end(), [&](const ModInfo &m) { return m.folder == folder; });
    if (mod == mods.end())
    {
        error = "no mod folder named " + std::string{ folder };
        return false;
    }

    std::string jsonPath = ModPath(*mod, "mod.json");
    if (FileExists(jsonPath))
    {
        if (!SetJsonState(jsonPath, enabled, priority, error))
        {
            return false;
        }
    }
    else
    {
        std::string path = ModPath(*mod, "mod.txt");
        std::string text;
        if (!FileExists(path) || !ReadWholeFile(path, text) || text.find('{') == std::string::npos)
        {
            text = "\"mod\"\n{\n\t\"name\"\t\"" + mod->folder + "\"\n}\n";
        }

        if (!SetKeyValueText(text, "enabled", enabled ? "1" : "0")
            || (priority && !SetKeyValueText(text, "priority", std::to_string(*priority))))
        {
            error = "mod.txt has no \"mod\" { } block";
            return false;
        }

        FILE *f = Platform::OpenFile(path, "wb");
        if (!f)
        {
            error = "can't write " + path;
            return false;
        }

        bool written = fwrite(text.data(), 1, text.size(), f) == text.size();
        fclose(f);
        if (!written)
        {
            error = "can't write " + path;
            return false;
        }
    }

    Platform::Print("CSForge: {} set to {} priority {} (next game start)\n", mod->folder,
        enabled ? "enabled" : "disabled", priority.value_or(mod->priority));
    return true;
}

bool SetModState(std::string_view folder, bool enabled, int priority, std::string &error)
{
    return WriteModState(folder, enabled, priority, error);
}

bool SetModEnabled(std::string_view folder, bool enabled, std::string &error)
{
    return WriteModState(folder, enabled, std::nullopt, error);
}

} // namespace ModLoader
