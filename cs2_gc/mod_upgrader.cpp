#include "stdafx.h"
#include "mod_internal.h"
#include "mod_upgrader.h"
#include "config.h"
#include "inventory.h"
#include "item_schema.h"
#include "keyvalue.h"
#include "platform.h"
#include "skin_prices.h"
#include "vpk.h"

namespace ModLoader
{

// ------------------------------------------------------------------ the upgrader

// The upgrader's window is the mod mods\upgrader (it ships with cs2_gc): its JavaScript goes into the
// game's inventory scripts through its panorama.txt, the catalog comes in as @csforge:upgrader_catalog@.
// The window sends the choice as SetItemAttributeValueAsync (k_EMsgGCModifyItemAttribute, any
// stored_as_integer attribute passes): "upgrade threshold" = target index + 1 on every deposit, then
// "upgrade level" = deposit count. Version 2 adds item kind and graffiti tint to the catalog,
// and uses kit IDs for non-skins. The target number stays index * 16 + wear * 2 + StatTrak + 1.

static std::vector<UpgradeTarget> s_upgraderCatalog;
static bool s_upgraderBuilt; // this Build made the catalog already
static std::map<std::tuple<uint32_t, uint32_t, uint32_t>, size_t> s_upgraderIndex; // def, kit, graffiti tint
static std::string s_upgraderCurrency;
static int64_t s_upgraderPriceTime;

std::span<const UpgradeTarget> UpgraderCatalog()
{
    return s_upgraderCatalog;
}

const std::string &UpgraderCurrency()
{
    return s_upgraderCurrency;
}

int64_t UpgraderPriceTime()
{
    return s_upgraderPriceTime;
}

// the game's English texts (resource/csgo_english.txt, lines of "token" "text"), lowercase tokens:
// the market names skins in English whatever the game's language
static std::unordered_map<std::string, std::string> ReadEnglishTokens(const std::string &gameVpk)
{
    std::unordered_map<std::string, std::string> tokens;
    std::vector<char> data;
    if (!VpkReadFile(gameVpk, "resource/csgo_english.txt", data))
    {
        return tokens;
    }

    auto quoted = [](std::string_view &line, std::string &out) {
        size_t start = line.find_first_not_of(" \t");
        if (start == std::string_view::npos || line[start] != '"')
        {
            return false;
        }
        out.clear();
        for (size_t i = start + 1; i < line.size(); i++)
        {
            if (line[i] == '\\' && i + 1 < line.size())
            {
                out += line[++i];
            }
            else if (line[i] == '"')
            {
                line.remove_prefix(i + 1);
                return true;
            }
            else
            {
                out += line[i];
            }
        }
        return false;
    };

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
            tokens.try_emplace(key, value);
        }
    }
    return tokens;
}

size_t BuildUpgraderCatalog()
{
    const GCConfig &config = GetConfig();
    SkinPrices::PriceList prices;
    bool priced = !config.m_upgraderPrices.empty()
        && SkinPrices::LoadPriceList(config.m_upgraderPrices, config.m_upgraderPricesHours, prices);
    return BuildUpgraderCatalog(priced ? &prices : nullptr);
}

size_t BuildUpgraderCatalog(const SkinPrices::PriceList *prices)
{
    // the game's own schema: the same list goes into the window and stays here for the gc
    ItemSchema schema;
    std::unordered_map<std::string, std::string> english;
    if (prices)
    {
        english = ReadEnglishTokens(Platform::GamePath("pak01_dir.vpk"));
    }
    auto englishText = [&](std::string_view token) -> std::string_view {
        std::string key{ token.starts_with('#') ? token.substr(1) : token };
        std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        auto it = english.find(key);
        return it != english.end() ? std::string_view{ it->second } : std::string_view{};
    };

    s_upgraderCatalog.clear();
    s_upgraderIndex.clear();
    s_upgraderCurrency = prices ? prices->Currency() : std::string{};
    s_upgraderPriceTime = prices ? prices->Time() : 0;
    size_t wears = 0, found = 0, unnamed = 0;
    for (const ItemSchema::PaintedItem &item : schema.PaintedItems())
    {
        uint32_t tier = Inventory::UpgradeTier(item.rarity, item.quality);
        if (!tier)
        {
            continue;
        }

        UpgradeTarget target{ FromEnum(item.defIndex), item.paintKit, tier };
        bool star = item.quality == Quality::Unusual; // knives and gloves
        bool canStatTrak = target.defIndex < 1000; // not gloves
        std::string_view weapon = englishText(schema.ItemNameToken(item.defIndex));
        std::string_view finish = englishText(schema.PaintKitNameToken(item.paintKit));
        unnamed += prices && (weapon.empty() || finish.empty());
        uint64_t madeUp = 1;
        for (uint32_t i = 0; i < tier; i++)
        {
            madeUp *= 10;
        }

        for (int wear = 0; wear < SkinPrices::WearCount; wear++)
        {
            if (!SkinPrices::WearPossible(wear, item.minFloat, item.maxFloat))
            {
                continue;
            }

            if (!prices)
            {
                target.price[wear] = madeUp;
                target.statTrak[wear] = canStatTrak ? madeUp : 0;
                target.souvenir[wear] = star ? 0 : madeUp;
                continue;
            }

            if (weapon.empty() || finish.empty())
            {
                continue;
            }
            target.price[wear] = prices->Find(SkinPrices::MarketHashName(weapon, finish, wear, star, false, false));
            if (canStatTrak)
            {
                target.statTrak[wear] = prices->Find(SkinPrices::MarketHashName(weapon, finish, wear, star, true, false));
            }
            if (!star)
            {
                target.souvenir[wear] = prices->Find(SkinPrices::MarketHashName(weapon, finish, wear, false, false, true));
            }
            wears++;
            found += target.price[wear] || target.statTrak[wear] || target.souvenir[wear];
        }

        s_upgraderIndex[{ target.defIndex, target.paintKit, 0 }] = s_upgraderCatalog.size();
        s_upgraderCatalog.push_back(target);
    }

    size_t skins = s_upgraderCatalog.size();
    if (prices)
    {
        for (const ItemSchema::UnpaintedItem &candidate : schema.UnpaintedItems())
        {
            const LootListItem &item = candidate.item;
            std::string_view name = englishText(candidate.nameToken);
            if (name.empty())
            {
                continue;
            }
            uint32_t kind = item.type == LootListItemMusicKit ? 2 : item.type == LootListItemSticker ? 3
                : item.type == LootListItemPatch ? 4 : item.type == LootListItemSpray ? 5 : item.type == LootListItemKeychain ? 6
                : item.itemInfo->m_itemClass == "supply_crate" ? 1 : item.itemInfo->m_name.starts_with("customplayer_") ? 7 : 8;
            std::string marketName = item.kitDefIndex
                ? std::format("{} | {}", englishText(schema.ItemNameToken(item.itemInfo->m_defIndex)), name) : std::string{ name };
            // Colored graffiti have a separate market price per tint; multicolor ones have no suffix.
            uint32_t lastTint = kind == 5 ? FromEnum(GraffitiTint::Max) : 0;
            for (uint32_t tint = 0; tint <= lastTint; tint++)
            {
                UpgradeTarget target{ FromEnum(item.itemInfo->m_defIndex), item.kitDefIndex,
                    (std::max)(1u, Inventory::UpgradeTier(item.rarity, item.quality)) };
                target.kind = kind;
                target.tint = tint;
                std::string fullName = tint ? std::format("{} ({})", marketName, englishText(std::format("Attrib_SprayTintValue_{}", tint)))
                    : marketName;
                target.price[0] = prices->Find(fullName);
                if (kind == 2)
                {
                    target.statTrak[0] = prices->Find("StatTrak\xE2\x84\xA2 " + fullName);
                }
                if (!target.price[0] && !target.statTrak[0])
                {
                    continue;
                }
                s_upgraderIndex[{ target.defIndex, target.paintKit, tint }] = s_upgraderCatalog.size();
                s_upgraderCatalog.push_back(target);
            }
        }
    }

    if (prices)
    {
        Platform::Print("Upgrader: {} skins, {} of {} wears have a price ({} skins without an English name), {} other market items\n",
            skins, found, wears, unnamed, s_upgraderCatalog.size() - skins);
    }
    return s_upgraderCatalog.size();
}

uint64_t UpgraderItemPrice(const Item &item)
{
    uint32_t paintKit = static_cast<uint32_t>(item.GetAttributeValue<float>(AttributeDefIndex::TexturePrefab));
    uint32_t tint = 0;
    if (item.DefIndex() == ItemDefIndex::MusicKit)
    {
        paintKit = item.GetAttributeValue<uint32_t>(AttributeDefIndex::MusicId);
    }
    else if (item.DefIndex() == ItemDefIndex::Sticker || item.DefIndex() == ItemDefIndex::Patch || item.DefIndex() == ItemDefIndex::Spray)
    {
        paintKit = item.GetAttributeValue<uint32_t>(AttributeDefIndex::StickerId0);
        tint = item.DefIndex() == ItemDefIndex::Spray ? item.GetAttributeValue<uint32_t>(AttributeDefIndex::SprayTintId) : 0;
    }
    else if (item.DefIndex() == ItemDefIndex::Keychain)
    {
        // Sticker Slabs and souvenir highlights need their own market identity, not the plain charm.
        if (item.HasAttribute(AttributeDefIndex::KeychainSticker0) || item.HasAttribute(AttributeDefIndex::KeychainHighlight0))
        {
            return 0;
        }
        paintKit = item.GetAttributeValue<uint32_t>(AttributeDefIndex::KeychainId0);
    }
    if (item.HasAttribute(AttributeDefIndex::IsRental) || item.HasAttribute(AttributeDefIndex::ExpirationDate)
        || item.HasAttribute(AttributeDefIndex::CasketIdLow) || item.HasAttribute(AttributeDefIndex::CasketIdHigh)
        || item.HasAttribute(AttributeDefIndex::FreeRewardStatus)
        || item.GetDesc().quality == Quality::Volatile || item.GetAttributeValue<uint32_t>(ToEnum<AttributeDefIndex>(2)))
    {
        return 0;
    }
    auto it = s_upgraderIndex.find({ FromEnum(item.DefIndex()), paintKit, tint });
    if (it == s_upgraderIndex.end())
    {
        return 0;
    }

    const UpgradeTarget &target = s_upgraderCatalog[it->second];
    int wear = target.kind ? 0 : SkinPrices::WearOf(item.GetAttributeValue<float>(AttributeDefIndex::TextureWear));
    if (item.HasAttribute(AttributeDefIndex::KillEater))
    {
        return target.statTrak[wear];
    }
    if (!target.kind && item.GetDesc().quality == Quality::Tournament)
    {
        return target.souvenir[wear];
    }
    return target.price[wear];
}

std::string UpgraderCatalogText()
{
    std::string catalog;
    catalog.reserve(s_upgraderCatalog.size() * 80);
    for (const UpgradeTarget &target : s_upgraderCatalog)
    {
        catalog += std::format("{},{},{},{},{},", target.defIndex, target.paintKit, target.tier, target.kind, target.tint);
        for (const auto *prices : { &target.price, &target.statTrak, &target.souvenir })
        {
            for (uint64_t price : *prices)
            {
                catalog += std::format("{},", price);
            }
        }
    }
    return catalog;
}

void EnsureUpgraderCatalog()
{
    if (s_upgraderBuilt)
    {
        return;
    }

    s_upgraderBuilt = true;
    Platform::Print("CSForge: upgrader: {} targets ({})\n", BuildUpgraderCatalog(),
        s_upgraderCurrency.empty() ? std::string{ "chances by rarity" } : s_upgraderCurrency + " prices");
}

void ResetUpgraderCatalog()
{
    s_upgraderCatalog.clear();
    s_upgraderIndex.clear();
    s_upgraderCurrency.clear();
    s_upgraderPriceTime = 0;
    s_upgraderBuilt = false;
}

} // namespace ModLoader
