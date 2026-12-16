// the upgrader: market items in, a chance at one dearer item (see Inventory::Upgrade)
#include "stdafx.h"
#include "inventory.h"
#include "inventory_messages.h"
#include "inventory_modify.h"
#include "random.h"
#include "skin_prices.h"
#include <cmath>

InventoryChangeMessages Inventory::TouchItem(uint64_t itemId)
{
    Item *item = FindItem(itemId);
    if (!item)
    {
        return {};
    }

    InventoryModify modify;
    ItemDesc desc = item->GetDesc();
    modify.UpdateFromDesc(*item, std::move(desc));
    return FinishChanges(modify);
}

uint32_t Inventory::UpgradeTier(Rarity rarity, Quality quality)
{
    if (quality == Quality::Unusual)
    {
        return 7; // knives and gloves, above covert
    }

    uint32_t tier = FromEnum(rarity);
    return (tier >= 1 && tier <= 7) ? tier : 0;
}

InventoryChangeMessages Inventory::Upgrade(std::span<const uint64_t> depositIds, const UpgradeOffer &target, UpgradePriceFn depositPrice,
    UpgradeResult &result, std::optional<float> roll)
{
    result = {};
    if (depositIds.empty() || depositIds.size() > UpgradeMaxDeposits)
    {
        result.error = std::format("{} deposits, 1 to {} can go in", depositIds.size(), UpgradeMaxDeposits);
        return {};
    }

    if (!target.price)
    {
        result.error = std::format("the target {} paint {} wear {} isn't on sale", FromEnum(target.defIndex), target.paintKit, target.wear);
        return {};
    }

    std::vector<Item *> deposits;
    uint64_t worth = 0;
    for (uint64_t itemId : depositIds)
    {
        Item *item = FindItem(itemId);
        if (!item || std::find(deposits.begin(), deposits.end(), item) != deposits.end())
        {
            result.error = std::format("item {} is missing or twice", itemId);
            return {};
        }

        if (item->HasAttribute(AttributeDefIndex::IsRental) || item->HasAttribute(AttributeDefIndex::ExpirationDate)
            || item->HasAttribute(AttributeDefIndex::CasketIdLow) || item->HasAttribute(AttributeDefIndex::CasketIdHigh)
            || item->HasAttribute(AttributeDefIndex::FreeRewardStatus)
            || item->GetDesc().quality == Quality::Volatile || item->GetAttributeValue<uint32_t>(ToEnum<AttributeDefIndex>(2)))
        {
            result.error = std::format("item {} isn't an available market item of your own", itemId);
            return {};
        }

        uint64_t price = depositPrice ? depositPrice(*item) : 0;
        if (!price)
        {
            result.error = std::format("item {} has no price (not on sale in its wear)", itemId);
            return {};
        }

        worth += price;
        deposits.push_back(item);
    }

    // an upgrade goes to something dearer: at the target's price or above it'd be a sure thing
    if (worth >= target.price)
    {
        result.error = std::format("the deposits are worth {} and the target {}: pick a dearer one", worth, target.price);
        return {};
    }

    const LootListItem *lootItem = m_itemSchema.FindPaintedLootListItem(target.defIndex, target.paintKit);
    std::optional<LootListItem> unpainted;
    bool painted = lootItem != nullptr;
    if (!painted)
    {
        unpainted = m_itemSchema.FindUnpaintedItem(target.defIndex, target.paintKit);
        lootItem = unpainted ? &*unpainted : nullptr;
    }
    float minWear = lootItem ? (std::max)(SkinPrices::WearMin(target.wear), lootItem->minFloat) : 0.0f;
    float maxWear = lootItem ? (std::min)(SkinPrices::WearMax(target.wear), lootItem->maxFloat) : 0.0f;
    bool canStatTrak = lootItem && (lootItem->type == LootListItemMusicKit || (painted && FromEnum(target.defIndex) < 1000));
    if (!lootItem || target.wear < 0 || target.wear >= SkinPrices::WearCount || (painted && minWear >= maxWear)
        || (!painted && target.wear != 0) || (target.statTrak && !canStatTrak)
        || (target.tint && (lootItem->type != LootListItemSpray || target.tint > FromEnum(GraffitiTint::Max))))
    {
        result.error = std::format("no such target {} paint {} wear {}", FromEnum(target.defIndex), target.paintKit, target.wear);
        return {};
    }

    // Prepare the reward before consuming anything: an invalid/uncreatable target must not burn
    // the bet, even when the roll would lose.
    ItemDesc desc{};
    if (!m_itemSchema.ItemDescForLootListItem(*lootItem, target.statTrak, ItemOriginCrafted, UnacknowledgedCrafted, desc))
    {
        result.error = "the target couldn't be made";
        return {};
    }
    for (ItemAttribute &attribute : desc.attributes)
    {
        if (painted && attribute.DefIndex() == AttributeDefIndex::TextureWear)
        {
            float wear = Random::Float(minWear, maxWear);
            attribute.Value() = (std::min)(wear, std::nextafter(maxWear, minWear));
        }
        if (lootItem->type == LootListItemSpray && attribute.DefIndex() == AttributeDefIndex::SprayTintId)
        {
            attribute.Value() = target.tint;
        }
    }
    if (lootItem->type == LootListItemKeychain)
    {
        desc.attributes.emplace_back(AttributeDefIndex::KeychainSeed0, static_cast<float>(Random::Uint32(1, 100000)));
    }

    result.chance = static_cast<double>(worth) / static_cast<double>(target.price);
    float rolled = roll ? *roll : Random::Float(0.0f, 1.0f);
    result.won = rolled < result.chance;

    InventoryModify modify;
    for (Item *item : deposits)
    {
        DestroyItem(modify, item);
    }

    if (result.won)
    {
        Item &created = CreateItem(modify, std::move(desc));
        result.itemId = created.FullIdFor(AccountId());
    }

    result.done = true;
    Platform::Print("Upgrader: {} deposits worth {} for {} paint {} wear {}{} worth {}, chance {:.4f}%, roll {:.4f}%: {}\n",
        deposits.size(), worth, FromEnum(target.defIndex), target.paintKit, painted ? SkinPrices::WearName(target.wear) : "none",
        target.statTrak ? " StatTrak" : "", target.price, result.chance * 100.0, rolled * 100.0, result.won ? "won" : "lost");
    return FinishChanges(modify);
}
