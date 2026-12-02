#include "stdafx.h"
#include "editor_catalog.h"
#include "config.h"
#include "item_schema.h"
#include "keyvalue.h"
#include "mod_loader.h"
#include "vpk.h"
#include <cctype>
#include <cmath>
#include <cstring>
#include <filesystem>

namespace EditorCatalog
{
namespace
{

std::string Quote(std::string_view value)
{
    std::string out = "\"";
    for (unsigned char c : value)
    {
        switch (c)
        {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 32) out += std::format("\\u{:04x}", c);
            else out += static_cast<char>(c);
        }
    }
    return out + '"';
}

using Tokens = StringMap<std::string>;

Tokens ReadTokens(const std::string &vpk, std::string_view language)
{
    std::vector<char> data;
    std::string path = std::format("resource/csgo_{}.txt", language);
    if (!VpkReadFile(vpk, path, data) && !VpkReadFile(Platform::GamePath("pak01_dir.vpk"), path, data)) return {};
    // The game's localization has platform conditionals and doesn't parse as our reduced KV1.
    // Like the market-name reader, read quoted token/value lines; later merged entries win.
    auto quoted = [](std::string_view &line, std::string &out) {
        size_t start = line.find_first_not_of(" \t\r");
        if (start == std::string_view::npos || line[start] != '"') return false;
        out.clear();
        for (size_t i = start + 1; i < line.size(); i++)
        {
            if (line[i] == '\\' && i + 1 < line.size())
            {
                char c = line[++i];
                out += c == 'n' ? '\n' : c == 'r' ? '\r' : c == 't' ? '\t' : c;
            }
            else if (line[i] == '"')
            {
                line.remove_prefix(i + 1);
                return true;
            }
            else out += line[i];
        }
        return false;
    };
    Tokens out;
    std::string_view text{ data.data(), data.size() };
    std::string key, value;
    while (!text.empty())
    {
        size_t end = text.find('\n');
        std::string_view line = text.substr(0, end);
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
        if (quoted(line, key) && quoted(line, value))
        {
            std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            out[key] = value;
        }
    }
    return out;
}

std::string Names(const std::map<std::string, Tokens> &languages, std::string_view token, std::string_view fallback)
{
    if (token.starts_with('#')) token.remove_prefix(1);
    std::string key{ token };
    std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    std::string out = "{";
    for (const auto &[lang, tokens] : languages)
    {
        auto value = tokens.find(key);
        if (out.size() > 1) out += ',';
        out += Quote(lang) + ':' + Quote(value == tokens.end() ? fallback : std::string_view{ value->second });
    }
    return out + '}';
}

// Copy, don't expose a mod directory over HTTP. Older tools have a preview sheet instead of a thumbnail.
std::string CopyIcon(const std::string &dir, std::string_view folder, std::string_view kit, size_t index)
{
    if (kit.empty() || kit.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string_view::npos) return {};
    std::string mod = Platform::DataPath("mods") + '/' + std::string{ folder };
    for (std::string_view sub : { "thumbnails", "previews", "sources" })
    {
        std::string source = mod + '/' + std::string{ sub } + '/' + std::string{ kit } + ".png";
        FILE *file = Platform::OpenFile(source, "rb");
        if (!file) continue;
        std::vector<char> bytes;
        char buffer[8192];
        size_t count;
        while ((count = fread(buffer, 1, sizeof(buffer), file)) && bytes.size() <= 10 * 1024 * 1024)
            bytes.insert(bytes.end(), buffer, buffer + count);
        bool valid = !ferror(file) && bytes.size() >= 8 && bytes.size() <= 10 * 1024 * 1024
            && !memcmp(bytes.data(), "\x89PNG\r\n\x1a\n", 8);
        fclose(file);
        if (!valid) continue;
        // Content-addressed names prevent the browser using a previous launch's thumbnail.
        std::string name = std::format("{}-{:08x}.png", index, Crc32({ bytes.data(), bytes.size() }));
        FILE *output = Platform::OpenFile(dir + '/' + name, "wb");
        if (!output) return {};
        bool written = fwrite(bytes.data(), 1, bytes.size(), output) == bytes.size();
        written = fclose(output) == 0 && written;
        return written ? "./mod-catalog/" + name : std::string{};
    }
    return {};
}

} // namespace

std::string Build(const ItemSchema &schema)
{
    std::string dir = Platform::DataPath("mods") + "/_build/editor";
    std::error_code error;
    std::filesystem::create_directories(std::filesystem::path{
        std::u8string_view{ reinterpret_cast<const char8_t *>(dir.data()), dir.size() } }, error);
    if (error) return {};

    KeyValueRead read;
    std::vector<char> data;
    const std::string &vpk = ModLoader::BuiltVpkPath();
    const KeyValue *game = nullptr;
    if (!vpk.empty() && VpkReadFile(vpk, "scripts/items/items_game.txt", data)
        && read.MergeToFromBuffer("editor items_game", data.data(), data.size()))
        game = read.Root().GetSubkey("items_game");

    std::map<std::string, Tokens> languages;
    if (game)
    {
        languages["english"] = ReadTokens(vpk, "english");
        for (const std::string &language : GetConfig().m_modLanguages)
            if (!languages.contains(language)) languages[language] = ReadTokens(vpk, language);
    }

    std::string json = "{\"formatVersion\":1,\"items\":[";
    size_t count = 0;
    std::unordered_set<std::string> keys;
    if (game)
    {
        for (const ModLoader::CatalogKit &added : ModLoader::CatalogKits())
        {
            const KeyValue *section = game->GetSubkey(added.section);
            const KeyValue *kit = section ? section->GetSubkey(std::to_string(added.id)) : nullptr;
            if (!kit) continue;
            std::string internal{ kit->GetString("name") };
            auto append = [&](std::string_view kind, uint32_t def, uint32_t rarity, uint32_t quality,
                              float min, float max, bool statTrak, std::string_view iconFolder, bool gear) {
                std::string key = std::format("variant:{}:{}:{}", def, kind, added.id);
                if (!keys.insert(key).second) return;
                if (count) json += ',';
                std::string_view token = kit->GetString(kind == "paint" ? "description_tag" : kind == "music" ? "loc_name" : "item_name");
                json += "{\"key\":" + Quote(key) + ",\"kind\":" + Quote(kind) + ",\"kitId\":" + std::to_string(added.id)
                    + ",\"defIndex\":" + std::to_string(def) + ",\"internalName\":" + Quote(internal)
                    + ",\"sourceMod\":" + Quote(added.folder) + ",\"names\":" + Names(languages, token, internal)
                    + std::format(",\"rarity\":{},\"quality\":{},\"wearMin\":{},\"wearMax\":{},\"statTrakAvailable\":{}",
                        rarity, quality, min, max, statTrak ? "true" : "false");
                std::string icon = CopyIcon(dir, iconFolder, internal, count);
                if (!icon.empty()) json += ",\"icon\":" + Quote(icon);
                if (gear) json += ",\"unavailableReason\":\"Grenade/C4 skins replace the shared material, not an individual item's paint kit. Select the active skin in the skin editor and restart CS2.\"";
                json += '}';
                count++;
            };
            if (added.section == "paint_kits")
            {
                constexpr std::string_view prefix = "panorama/images/econ/default_generated/";
                std::string suffix = '_' + internal + "_light_png.vtex_c";
                for (const ModLoader::CatalogIcon &icon : ModLoader::CatalogIcons())
                {
                    if (!icon.path.starts_with(prefix) || !icon.path.ends_with(suffix)) continue;
                    std::string_view weapon = std::string_view{ icon.path }.substr(prefix.size(), icon.path.size() - prefix.size() - suffix.size());
                    auto item = schema.DescribePaintedItem(weapon, internal);
                    if (!item || item->paintKit != added.id || !std::isfinite(item->minFloat) || !std::isfinite(item->maxFloat)
                        || item->minFloat < 0 || item->maxFloat > 1 || item->minFloat > item->maxFloat) continue;
                    bool gear = weapon == "weapon_c4" || weapon == "weapon_hegrenade" || weapon == "weapon_flashbang"
                        || weapon == "weapon_smokegrenade" || weapon == "weapon_molotov" || weapon == "weapon_incgrenade" || weapon == "weapon_decoy";
                    bool gloves = weapon.find("gloves") != std::string_view::npos || weapon.find("handwraps") != std::string_view::npos;
                    append("paint", FromEnum(item->defIndex), FromEnum(item->rarity), FromEnum(item->quality),
                        item->minFloat, item->maxFloat, !gloves && !gear, icon.folder, gear);
                }
            }
            else
            {
                std::string kind = added.section == "music_definitions" ? "music" : "sticker";
                uint32_t def = kind == "music" ? 1314 : 1209;
                std::string_view token = kit->GetString("item_name");
                if (token.starts_with("#SprayKit") || token.starts_with("#spraykit")) { kind = "graffiti"; def = 1348; }
                if (token.starts_with("#PatchKit") || token.starts_with("#patchkit")) { kind = "patch"; def = 4609; }
                uint32_t rarity = kind == "music" ? 3 : 1;
                const KeyValue *rarities = game->GetSubkey("rarities");
                const KeyValue *entry = rarities ? rarities->GetSubkey(kit->GetString("item_rarity")) : nullptr;
                if (entry) rarity = entry->GetNumber<uint32_t>("value", rarity);
                append(kind, def, rarity, 4, 0, 1, kind == "music", added.folder, false);
            }
        }
    }
    json += "]}";
    FILE *output = Platform::OpenFile(dir + "/catalog.json", "wb");
    if (!output) return {};
    bool written = fwrite(json.data(), 1, json.size(), output) == json.size();
    written = fclose(output) == 0 && written;
    if (!written) return {};
    Platform::Print("Inventory editor: {} custom catalogue variants from this run's mods\n", count);
    return dir;
}

} // namespace EditorCatalog
