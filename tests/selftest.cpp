// Offline self test: exercises the parts of cs2_gc that don't need the game running.
// Reads (never writes) the CS2 install; writes only to the given data dir.
//
//   cs2_gc_selftest.exe "<cs2 install dir>" "<scratch data dir>"
//
// Checks: items_game.txt out of pak01_dir.vpk, item schema parsing, case opening
// on CS2 crates, inventory.txt round trip, SO cache build and the CS2 equip slot
// (CSOEconEquipSlot) messages produced by CMsgAdjustEquipSlots.
#include "stdafx.h"
#include "case_opening.h"
#include "config.h"
#include "gc_client.h"
#include "gc_bridge.h"
#include "gc_events.h"
#include "gc_lua.h"
#include "gc_mod_events.h"
#include "mod_loader.h"
#include "mod_json.h"
#include "mod_version.h"
#include "editor_catalog.h"
#include "skin_prices.h"
#include "gc_const.h"
#include "inventory.h"
#include "inventory_messages.h"
#include "keyvalue.h"
#include "item_schema.h"
#include "match_tracker.h"
#include "steamgameserverproxy.h"
#include "steampipecontext.h"
#include "vpk.h"
#include "base_gcmessages.pb.h"
#include "cstrike15_gcmessages.pb.h"
#include <steam/steamnetworkingtypes.h>
#include <proxy/steamgameserverproxy015.h>
#include <filesystem>
#include <set>
#include <thread>
#include <chrono>

#ifdef _WIN32
#include <windows.h>
#endif

static int s_failures;

#define CHECK(cond, ...) \
    do \
    { \
        if (cond) \
        { \
            printf("  ok   " __VA_ARGS__); \
        } \
        else \
        { \
            printf("  FAIL " __VA_ARGS__); \
            s_failures++; \
        } \
        printf("\n"); \
    } while (0)

static size_t CountType(const std::vector<CMsgSOSingleObject> &objects, int type)
{
    return std::count_if(objects.begin(), objects.end(), [type](const CMsgSOSingleObject &o) { return o.type_id() == type; });
}

static size_t CountUnusualItems(const LootList &lootList)
{
    size_t count = lootList.isUnusual ? lootList.items.size() : 0;
    for (const LootList *subList : lootList.subLists)
    {
        count += CountUnusualItems(*subList);
    }

    return count;
}

template<typename T>
static T AttributeValue(const ItemDesc &desc, AttributeDefIndex defIndex)
{
    for (const ItemAttribute &attribute : desc.attributes)
    {
        if (attribute.DefIndex() == defIndex)
        {
            return attribute.ValueAs<T>();
        }
    }

    return T{};
}

// stand-in for steamclient's ISteamGameServer015 object: a raw vtable with the slot
// numbers read from the SteamAPI_ISteamGameServer_* thunks in CS2's steam_api64.dll
namespace FakeGameServer
{
    uint32 s_initFlags = ~0u;
    const void *s_ticketIdentity;
    void *s_vtable[44];
    void *s_object = s_vtable;

    bool InitGameServer(void *, uint32, uint16, uint16, uint32 flags, AppId_t, const char *)
    {
        s_initFlags = flags;
        return true;
    }

    HAuthTicket GetAuthSessionTicket(void *, void *, int, uint32 *, const SteamNetworkingIdentity *identity)
    {
        s_ticketIdentity = identity;
        return 1234;
    }
}

#ifdef _WIN32
int wmain(int argc, wchar_t **argv)
{
    if (argc < 3)
    {
        printf("usage: cs2_gc_selftest <cs2 install dir> <data dir>\n");
        return 2;
    }

    std::wstring root = argv[1];
    std::wstring dataDir = argv[2];
    std::wstring binDir = root + L"\\game\\bin\\win64";
    std::wstring gameDir = root + L"\\game\\csgo";
    std::filesystem::create_directories(dataDir);

    Platform::SetPaths(binDir.c_str(), gameDir.c_str(), dataDir.c_str());

    // no price download from the mod build in a test: the upgrader tests give their own list
    if (FILE *w = Platform::OpenFile(Platform::DataPath("config.txt"), "wb"))
    {
        fprintf(w, "\"upgrader_prices\"\t\"off\"\n");
        if (argc >= 5 && !wcscmp(argv[3], L"--serve-mods"))
            fprintf(w, "\"mods\"\t\"1\"\n\"inventory_editor_port\"\t\"13011\"\n");
        fclose(w);
    }
    for (const char *file : { "items_extra.txt", "price_sheet.txt" })
    {
        std::string p = Platform::DataPath(file);
        if (!Platform::FileExists(p))
        {
            Platform::CopyTo(std::string{ CS2GC_SOURCE_DIR } + "/examples/" + file, p);
        }
    }
    LoadConfig();

    // --prices <currency>: download the upgrader's price list into <data dir> (the network, so not
    // part of the normal run) and say what came
    if (argc >= 5 && !wcscmp(argv[3], L"--prices"))
    {
        std::wstring wide = argv[4];
        std::string currency(wide.begin(), wide.end());
        SkinPrices::PriceList list;
        bool loaded = SkinPrices::LoadPriceList(currency, 0, list);
        printf("prices: %s, %s, %zu items, made %lld, AK-47 | Redline (Field-Tested) = %llu\n", loaded ? "loaded" : "none",
            list.Currency().c_str(), list.Size(), static_cast<long long>(list.Time()),
            static_cast<unsigned long long>(list.Find("AK-47 | Redline (Field-Tested)")));
        return loaded ? 0 : 1;
    }

    // --case <def index> <openings>: what a case gives, with the mods built the way the game builds
    // them (config "mods" "1"), to check a mod's case without the game
    if (argc >= 6 && !wcscmp(argv[3], L"--case"))
    {
        if (GetConfig().m_mods)
        {
            ModLoader::Build();
        }

        ItemSchema schema;
        CaseOpening caseOpening{ schema };
        uint32_t def = static_cast<uint32_t>(_wtoi(argv[4]));
        int openings = _wtoi(argv[5]);
        ItemDefIndex defIndex = ToEnum<ItemDefIndex>(def);
        ItemDesc crate{};
        bool known = schema.GetItemDesc(defIndex, ItemOriginBaseItem, UnacknowledgedInvalid, crate);
        printf("case %u: %s, %s\n", def, known ? "an item of the schema" : "NOT in the schema",
            schema.GetCrateLootList(defIndex) ? "has a loot list" : "NO loot list");

        std::map<std::array<uint32_t, 4>, int> counts; // def, paint, quality, rarity
        int failed = 0;
        for (int i = 0; i < openings; i++)
        {
            ItemDesc desc{};
            if (!caseOpening.SelectItemFromCrate(defIndex, desc))
            {
                failed++;
                continue;
            }

            uint32_t paint = 0;
            for (const ItemAttribute &attribute : desc.attributes)
            {
                if (attribute.DefIndex() == AttributeDefIndex::TexturePrefab)
                {
                    paint = static_cast<uint32_t>(attribute.ValueAs<float>());
                }
            }
            counts[{ FromEnum(desc.defIndex), paint, static_cast<uint32_t>(desc.quality), static_cast<uint32_t>(desc.rarity) }]++;
        }

        for (const auto &[key, count] : counts)
        {
            printf("  def %u paint %u quality %u rarity %u: %d (%.1f%%)\n", key[0], key[1], key[2], key[3], count, 100.0 * count / openings);
        }
        printf("%d openings, %d failed\n", openings, failed);
        return (known && !failed && !counts.empty()) ? 0 : 1;
    }

    // --serve <seconds>: run only the inventory editor server (http + websocket on
    // 127.0.0.1:13001) on top of <data dir>\inventory.txt, to test the editor page
    if (argc >= 5 && (!wcscmp(argv[3], L"--serve") || !wcscmp(argv[3], L"--serve-mods")))
    {
        int seconds = _wtoi(argv[4]);
        if (GetConfig().m_mods)
        {
            ModLoader::Build(); // as the game does at its start, so the Mods tab has this "run" to show
        }
        Inventory inventory{ 76561197960287930ull };
        printf("serving the inventory editor for %d s\n", seconds);
        fflush(stdout);

        auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
        while (std::chrono::steady_clock::now() < end)
        {
            InventoryChangeMessages changes;
            inventory.Update(changes);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }

        return 0;
    }
#else
int main(int argc, char **argv)
{
    if (argc < 3)
    {
        printf("usage: cs2_gc_selftest <cs2 install dir> <data dir>\n");
        return 2;
    }

    std::string root = argv[1];
    std::string dataDir = argv[2];
    std::string binDir = root + "/game/bin/linuxsteamrt64";
    if (!std::filesystem::exists(binDir))
    {
        binDir = root + "/game/bin/win64";
    }
    std::string gameDir = root + "/game/csgo";
    std::filesystem::create_directories(dataDir);

    Platform::SetPaths(binDir.c_str(), gameDir.c_str(), dataDir.c_str());

    // no price download from the mod build in a test: the upgrader tests give their own list
    if (FILE *w = Platform::OpenFile(Platform::DataPath("config.txt"), "wb"))
    {
        fprintf(w, "\"upgrader_prices\"\t\"off\"\n");
        if (argc >= 5 && !strcmp(argv[3], "--serve-mods"))
            fprintf(w, "\"mods\"\t\"1\"\n\"inventory_editor_port\"\t\"13011\"\n");
        fclose(w);
    }
    for (const char *file : { "items_extra.txt", "price_sheet.txt" })
    {
        std::string p = Platform::DataPath(file);
        if (!Platform::FileExists(p))
        {
            Platform::CopyTo(std::string{ CS2GC_SOURCE_DIR } + "/examples/" + file, p);
        }
    }
    LoadConfig();

    // --prices <currency>: download the upgrader's price list into <data dir> (the network, so not
    // part of the normal run) and say what came
    if (argc >= 5 && !strcmp(argv[3], "--prices"))
    {
        std::string currency = argv[4];
        SkinPrices::PriceList list;
        bool loaded = SkinPrices::LoadPriceList(currency, 0, list);
        printf("prices: %s, %s, %zu items, made %lld, AK-47 | Redline (Field-Tested) = %llu\n", loaded ? "loaded" : "none",
            list.Currency().c_str(), list.Size(), static_cast<long long>(list.Time()),
            static_cast<unsigned long long>(list.Find("AK-47 | Redline (Field-Tested)")));
        return loaded ? 0 : 1;
    }

    // --case <def index> <openings>: what a case gives, with the mods built the way the game builds
    // them (config "mods" "1"), to check a mod's case without the game
    if (argc >= 6 && !strcmp(argv[3], "--case"))
    {
        if (GetConfig().m_mods)
        {
            ModLoader::Build();
        }

        ItemSchema schema;
        CaseOpening caseOpening{ schema };
        uint32_t def = static_cast<uint32_t>(std::strtoul(argv[4], nullptr, 10));
        int openings = std::atoi(argv[5]);
        ItemDefIndex defIndex = ToEnum<ItemDefIndex>(def);
        ItemDesc crate{};
        bool known = schema.GetItemDesc(defIndex, ItemOriginBaseItem, UnacknowledgedInvalid, crate);
        printf("case %u: %s, %s\n", def, known ? "an item of the schema" : "NOT in the schema",
            schema.GetCrateLootList(defIndex) ? "has a loot list" : "NO loot list");

        std::map<std::array<uint32_t, 4>, int> counts; // def, paint, quality, rarity
        int failed = 0;
        for (int i = 0; i < openings; i++)
        {
            ItemDesc desc{};
            if (!caseOpening.SelectItemFromCrate(defIndex, desc))
            {
                failed++;
                continue;
            }

            uint32_t paint = 0;
            for (const ItemAttribute &attribute : desc.attributes)
            {
                if (attribute.DefIndex() == AttributeDefIndex::TexturePrefab)
                {
                    paint = static_cast<uint32_t>(attribute.ValueAs<float>());
                }
            }
            counts[{ FromEnum(desc.defIndex), paint, static_cast<uint32_t>(desc.quality), static_cast<uint32_t>(desc.rarity) }]++;
        }

        for (const auto &[key, count] : counts)
        {
            printf("  def %u paint %u quality %u rarity %u: %d (%.1f%%)\n", key[0], key[1], key[2], key[3], count, 100.0 * count / openings);
        }
        printf("%d openings, %d failed\n", openings, failed);
        return (known && !failed && !counts.empty()) ? 0 : 1;
    }

    // --serve <seconds>: run only the inventory editor server (http + websocket on
    // 127.0.0.1:13001) on top of <data dir>\inventory.txt, to test the editor page
    if (argc >= 5 && (!strcmp(argv[3], "--serve") || !strcmp(argv[3], "--serve-mods")))
    {
        int seconds = std::atoi(argv[4]);
        if (GetConfig().m_mods)
        {
            ModLoader::Build(); // as the game does at its start, so the Mods tab has this "run" to show
        }
        Inventory inventory{ 76561197960287930ull };
        printf("serving the inventory editor for %d s\n", seconds);
        fflush(stdout);

        auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
        while (std::chrono::steady_clock::now() < end)
        {
            InventoryChangeMessages changes;
            inventory.Update(changes);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }

        return 0;
    }
#endif

    printf("[vpk]\n");
    {
        std::vector<char> data;
        auto start = std::chrono::steady_clock::now();
        bool ok = VpkReadFile(Platform::GamePath("pak01_dir.vpk"), "scripts/items/items_game.txt", data);
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        CHECK(ok && data.size() > 1000000, "items_game.txt from pak01_dir.vpk: %zu bytes in %lld ms", data.size(), static_cast<long long>(ms));
        CHECK(data.size() > 12 && !memcmp(data.data(), "\"items_game\"", 12), "starts with \"items_game\"");
        CHECK(!VpkReadFile(Platform::GamePath("pak01_dir.vpk"), "scripts/items/does_not_exist.txt", data), "missing file is reported as missing");
    }

    printf("[item schema]\n");
    auto start = std::chrono::steady_clock::now();
    ItemSchema schema;
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    printf("  parsed in %lld ms\n", static_cast<long long>(ms));

    {
        ItemDesc desc{};
        CHECK(schema.GetItemDesc(ToEnum<ItemDefIndex>(7), ItemOriginBaseItem, UnacknowledgedInvalid, desc), "AK-47 (def 7) exists");
        CHECK(schema.GetItemDesc(ToEnum<ItemDefIndex>(507), ItemOriginBaseItem, UnacknowledgedInvalid, desc), "Karambit (def 507) exists");
        CHECK(schema.GetAttributeType(AttributeDefIndex::StickerOffsetX0) == AttributeType::Float, "attribute 278 'sticker slot 0 offset x' is float");
        CHECK(schema.GetAttributeType(AttributeDefIndex::KeychainId0) == AttributeType::Uint32, "attribute 299 'keychain slot 0 id' is uint32");
    }

    printf("[case opening]\n");
    {
        int crates = 0, opened = 0, failed = 0, keychains = 0, guns = 0, normalGuns = 0;
        std::map<int, int> rarities;
        CaseOpening caseOpening{ schema };

        for (uint32_t def = 1; def < 20000; def++)
        {
            ItemDefIndex defIndex = ToEnum<ItemDefIndex>(def);
            if (!schema.GetCrateLootList(defIndex))
            {
                continue;
            }

            crates++;
            for (int i = 0; i < 20; i++)
            {
                ItemDesc desc{};
                if (caseOpening.SelectItemFromCrate(defIndex, desc))
                {
                    opened++;
                    rarities[static_cast<int>(desc.rarity)]++;

                    for (const ItemAttribute &attribute : desc.attributes)
                    {
                        if (attribute.DefIndex() == AttributeDefIndex::KeychainId0)
                        {
                            keychains++;
                        }
                        if (attribute.DefIndex() == AttributeDefIndex::TexturePrefab && FromEnum(desc.defIndex) < 500)
                        {
                            guns++;
                            normalGuns += desc.quality == Quality::Normal ? 1 : 0;
                        }
                    }
                }
                else
                {
                    failed++;
                }
            }
        }

        CHECK(crates > 50, "%d crates with loot lists", crates);
        CHECK(opened > 0 && failed * 10 < opened, "%d openings ok, %d failed", opened, failed);
        CHECK(keychains > 0, "%d charms dropped from charm capsules", keychains);
        CHECK(guns > 1000 && normalGuns == 0, "%d painted guns from cases, %d of normal quality (trade ups want unique/strange/tournament)", guns, normalGuns);

        // X-Ray P250 Package: loot list comes from items_extra.txt
        ItemDesc xray{};
        bool xrayOk = caseOpening.SelectItemFromCrate(ToEnum<ItemDefIndex>(4668), xray);
        uint32_t xrayPaint = 0;
        for (const ItemAttribute &attribute : xray.attributes)
        {
            if (attribute.DefIndex() == AttributeDefIndex::TexturePrefab)
            {
                xrayPaint = static_cast<uint32_t>(attribute.ValueAs<float>());
            }
        }
        CHECK(xrayOk && FromEnum(xray.defIndex) == 36 && xrayPaint == 125, "X-Ray P250 Package (4668) -> P250 | X-Ray (def %u paint %u)", FromEnum(xray.defIndex), xrayPaint);

        // cases whose knife/glove lists only exist in items_extra.txt
        const std::pair<uint32_t, const char *> newCrates[] = {
            { 4904, "Kilowatt Case" },
            { 7003, "Gallery Case" },
            { 7007, "Fever Case" },
            { 5181, "Sealed Dead Hand Terminal" },
        };

        for (auto [def, name] : newCrates)
        {
            const LootList *lootList = schema.GetCrateLootList(ToEnum<ItemDefIndex>(def));
            size_t unusuals = lootList ? CountUnusualItems(*lootList) : 0;
            ItemDesc desc{};
            bool ok = lootList && caseOpening.SelectItemFromCrate(ToEnum<ItemDefIndex>(def), desc);
            CHECK(ok && unusuals >= 13, "%s (%u) opens, %zu knives/gloves in the rare list", name, def, unusuals);
        }

        // 2025 souvenir packages: souvenir comes with a highlight reel charm (kc_aus2025 = keychain 36)
        const LootList *souvenir = schema.GetCrateLootList(ToEnum<ItemDefIndex>(5120));
        ItemDesc souvenirDesc{};
        bool souvenirOk = souvenir && caseOpening.SelectItemFromCrate(ToEnum<ItemDefIndex>(5120), souvenirDesc);
        uint32_t charm = AttributeValue<uint32_t>(souvenirDesc, AttributeDefIndex::KeychainId0);
        uint32_t reel = AttributeValue<uint32_t>(souvenirDesc, AttributeDefIndex::KeychainHighlight0);
        bool reelValid = souvenir && std::find(souvenir->highlightReels.begin(), souvenir->highlightReels.end(), reel) != souvenir->highlightReels.end();
        CHECK(souvenirOk && charm == 36 && reelValid, "Austin 2025 Inferno souvenir package (5120) -> charm %u, highlight %u of %zu inferno reels",
            charm, reel, souvenir ? souvenir->highlightReels.size() : 0);

        // souvenir quality: event 24 (Austin 2025), two different teams, BLAST logo + both teams + an autograph, all gold
        uint32_t team0 = AttributeValue<uint32_t>(souvenirDesc, AttributeDefIndex::TournamentEventTeam0Id);
        uint32_t team1 = AttributeValue<uint32_t>(souvenirDesc, AttributeDefIndex::TournamentEventTeam1Id);
        uint32_t logo = AttributeValue<uint32_t>(souvenirDesc, AttributeDefIndex::StickerId0);
        uint32_t autograph = AttributeValue<uint32_t>(souvenirDesc, AttributeDefIndex::StickerId3);
        const ItemSchema::TournamentStickers *aus2025 = schema.GetTournamentStickers(24);
        CHECK(souvenirDesc.quality == Quality::Tournament && AttributeValue<uint32_t>(souvenirDesc, AttributeDefIndex::TournamentEventId) == 24
                && team0 && team1 && team0 != team1 && aus2025 && logo == aus2025->organizer && logo == 8685
                && AttributeValue<uint32_t>(souvenirDesc, AttributeDefIndex::StickerId1) == aus2025->teams.at(team0)
                && AttributeValue<uint32_t>(souvenirDesc, AttributeDefIndex::StickerId2) == aus2025->teams.at(team1) && autograph,
            "souvenir: quality 12, Austin 2025 teams %u vs %u, gold stickers %u %u %u %u (%zu teams known)", team0, team1, logo,
            AttributeValue<uint32_t>(souvenirDesc, AttributeDefIndex::StickerId1), AttributeValue<uint32_t>(souvenirDesc, AttributeDefIndex::StickerId2),
            autograph, aus2025 ? aus2025->teams.size() : 0);
        ItemDesc caseDesc{};
        caseOpening.SelectItemFromCrate(ToEnum<ItemDefIndex>(7007), caseDesc);
        CHECK(caseDesc.quality != Quality::Tournament && !AttributeValue<uint32_t>(caseDesc, AttributeDefIndex::TournamentEventId),
            "a weapon case stays a weapon case (no souvenir attributes)");

        const LootList *souvenirBud = schema.GetCrateLootList(ToEnum<ItemDefIndex>(5219));
        CHECK(souvenirBud && souvenirBud->highlightKeychainId && !souvenirBud->highlightReels.empty(),
            "Budapest 2025 Inferno souvenir package (5219) -> keychain %u, %zu reels",
            souvenirBud ? souvenirBud->highlightKeychainId : 0, souvenirBud ? souvenirBud->highlightReels.size() : 0);
        for (auto [rarity, count] : rarities)
        {
            printf("       rarity %d: %d\n", rarity, count);
        }
    }

    printf("[inventory + cs2 equip slots]\n");
    {
        // 76561197960287930 = gabe, any valid id works
        constexpr uint64_t SteamId = 76561197960287930ull;
        Inventory inventory{ SteamId };

        CMsgSOCacheSubscribed cache;
        inventory.BuildCacheSubscription(cache, 1, false);

        size_t items = 0, equipSlots = 0;
        bool hasType43 = false;
        for (const auto &object : cache.objects())
        {
            if (object.type_id() == SOTypeItem)
            {
                items += object.object_data_size();
                for (const std::string &data : object.object_data())
                {
                    CSOEconItem item;
                    item.ParseFromString(data);
                    printf("       item %llx def %u quality %u rarity %u",
                        static_cast<unsigned long long>(item.id()), item.def_index(), item.quality(), item.rarity());
                    for (const CSOEconItemAttribute &attribute : item.attribute())
                    {
                        float value = 0;
                        if (attribute.value_bytes().size() == 4)
                        {
                            memcpy(&value, attribute.value_bytes().data(), 4);
                        }
                        // 6 paint kit, 7 pattern seed, 8 wear (all floats)
                        printf(" [%u]=%.9g", attribute.def_index(), value);
                    }
                    printf("\n");
                }
            }
            else if (object.type_id() == SOTypeEquipSlot)
            {
                equipSlots += object.object_data_size();
                for (const std::string &data : object.object_data())
                {
                    CSOEconEquipSlot slot;
                    slot.ParseFromString(data);
                    printf("       equip slot: class %u slot %u item %llx def %u\n",
                        slot.class_id(), slot.slot_id(), static_cast<unsigned long long>(slot.item_id()), slot.item_definition());
                }
            }
            else if (object.type_id() == SOTypeDefaultEquippedDefinitionInstanceClient)
            {
                hasType43 = true;
            }
        }

        CHECK(cache.has_owner_soid() && cache.owner_soid().id() == SteamId, "socache owner_soid set");
        printf("       %zu items, %zu equip slots\n", items, equipSlots);
        CHECK(!hasType43, "no SO type 43 (removed in cs2)");

        // equip a default AK-47 into T (class 2) rifle slot 14
        CMsgAdjustEquipSlots adjust;
        CMsgAdjustEquipSlot *slot = adjust.add_slots();
        slot->set_class_id(2);
        slot->set_slot_id(14);
        slot->set_item_id(ItemIdDefaultItemMask | 7);
        adjust.set_change_num(1);

        InventoryChangeMessages equip = inventory.AdjustEquipSlots(adjust);
        size_t created = CountType(equip.client.created, SOTypeEquipSlot);
        CHECK(created == 1, "equip default AK-47 -> %zu CSOEconEquipSlot created", created);
        if (created == 1)
        {
            CSOEconEquipSlot proto;
            proto.ParseFromString(equip.client.created[0].object_data());
            CHECK(proto.class_id() == 2 && proto.slot_id() == 14 && proto.item_definition() == 7, "created slot is class 2 / slot 14 / def 7");
        }

        GcEventBus &bus = GcEventBus::Get();
        int saves = 0;
        bus.Subscribe(GcEventType::InventorySave, "equip_test", 0, [&](GcEvent &) { ++saves; });
        inventory.AdjustEquipSlots(adjust);
        CHECK(saves == 0, "equipping the same default item again skips the save");

        // same slot, different default item -> update
        slot->set_item_id(ItemIdDefaultItemMask | 60);
        InventoryChangeMessages change = inventory.AdjustEquipSlots(adjust);
        CHECK(change.client.updated.objects_modified_size() == 1, "re-equip same slot -> %d update", change.client.updated.objects_modified_size());
        CHECK(saves == 1, "changing the equipped item saves the inventory");
        bus.UnsubscribeMod("equip_test");

        // clear the slot
        slot->set_item_id(0);
        InventoryChangeMessages clear = inventory.AdjustEquipSlots(adjust);
        size_t destroyed = CountType(clear.client.destroyed, SOTypeEquipSlot);
        CHECK(destroyed == 1, "clear slot -> %zu CSOEconEquipSlot destroyed", destroyed);
    }

    printf("[mod items without their mod]\n");
    {
        // a custom weapon (45000) and a custom finish (20101) come from CSForge: with "mods" off the
        // schema doesn't have them, and the client crashes on an item it can't look up. They stay in
        // inventory.txt, but out of the socache until the mod is back.
        constexpr uint64_t SteamId = 76561197960287930ull;
        {
            FILE *f = Platform::OpenFile(Platform::DataPath("inventory.txt").c_str(), "wb");
            fprintf(f, "\"items\"\n{\n"
                       "\t\"1\"\n\t{\n\t\t\"inventory\"\t\t\"1\"\n\t\t\"def_index\"\t\t\"7\"\n\t\t\"level\"\t\t\"1\"\n"
                       "\t\t\"quality\"\t\t\"3\"\n\t\t\"flags\"\t\t\"0\"\n\t\t\"origin\"\t\t\"8\"\n\t\t\"in_use\"\t\t\"0\"\n"
                       "\t\t\"rarity\"\t\t\"4\"\n\t\t\"attributes\"\n\t\t{\n\t\t\t\"6\"\t\t\"44\"\n\t\t\t\"7\"\t\t\"1\"\n"
                       "\t\t\t\"8\"\t\t\"0.1\"\n\t\t}\n\t}\n"
                       "\t\"2\"\n\t{\n\t\t\"inventory\"\t\t\"2\"\n\t\t\"def_index\"\t\t\"45000\"\n\t\t\"level\"\t\t\"1\"\n"
                       "\t\t\"quality\"\t\t\"3\"\n\t\t\"flags\"\t\t\"0\"\n\t\t\"origin\"\t\t\"8\"\n\t\t\"in_use\"\t\t\"0\"\n"
                       "\t\t\"rarity\"\t\t\"6\"\n\t}\n"
                       "\t\"3\"\n\t{\n\t\t\"inventory\"\t\t\"3\"\n\t\t\"def_index\"\t\t\"7\"\n\t\t\"level\"\t\t\"1\"\n"
                       "\t\t\"quality\"\t\t\"3\"\n\t\t\"flags\"\t\t\"0\"\n\t\t\"origin\"\t\t\"8\"\n\t\t\"in_use\"\t\t\"0\"\n"
                       "\t\t\"rarity\"\t\t\"4\"\n\t\t\"attributes\"\n\t\t{\n\t\t\t\"6\"\t\t\"20101\"\n\t\t\t\"7\"\t\t\"1\"\n"
                       "\t\t\t\"8\"\t\t\"0.1\"\n\t\t}\n\t}\n"
                       "}\n");
            fclose(f);
        }

        Inventory inventory{ SteamId };
        CMsgSOCacheSubscribed cache;
        inventory.BuildCacheSubscription(cache, 1, false);

        std::vector<uint32_t> defs;
        for (const auto &object : cache.objects())
        {
            if (object.type_id() != SOTypeItem)
            {
                continue;
            }

            for (const std::string &data : object.object_data())
            {
                CSOEconItem item;
                item.ParseFromString(data);
                defs.push_back(item.def_index());
            }
        }

        bool hasReal = false, hasCustomWeapon = false, hasCustomFinish = false;
        for (uint32_t def : defs)
        {
            hasReal = hasReal || def == 7;
            hasCustomWeapon = hasCustomWeapon || def == 45000;
        }
        // item 3 is an AK-47 with a finish of the mod: same def, unknown paint kit. It's out too, so
        // all that's left is item 1.
        hasCustomFinish = defs.size() > 1;
        printf("       %zu items in the socache, defs:", defs.size());
        for (uint32_t def : defs)
        {
            printf(" %u", def);
        }
        printf("\n");

        CHECK(hasReal, "an item of the schema is in the socache");
        CHECK(!hasCustomWeapon, "a custom weapon the schema doesn't have stays out of the socache");
        CHECK(!hasCustomFinish, "an item with a finish the schema doesn't have stays out of the socache");

        Inventory reloaded{ SteamId };
        (void)reloaded;
        FILE *f = Platform::OpenFile(Platform::DataPath("inventory.txt").c_str(), "rb");
        std::string text;
        if (f)
        {
            char buffer[4096];
            size_t got;
            while ((got = fread(buffer, 1, sizeof(buffer), f)) > 0)
            {
                text.append(buffer, got);
            }
            fclose(f);
        }
        CHECK(text.find("45000") != std::string::npos && text.find("20101") != std::string::npos,
            "inventory.txt still has the mod's items");

        // with the mod's schema back (the same items in the same list), nothing is filtered
        CHECK(schema.HasItemDefinition(ToEnum<ItemDefIndex>(7)), "schema knows the AK-47");
        CHECK(!schema.HasItemDefinition(ToEnum<ItemDefIndex>(45000)), "schema doesn't have the custom weapon");
        CHECK(!schema.HasPaintKit(20101), "schema doesn't have the custom finish");
    }

    printf("[case rental]\n");
    {
        constexpr uint64_t SteamId = 76561197960287930ull;
        Inventory inventory{ SteamId };

        auto countRentals = [&](int &knives) {
            CMsgSOCacheSubscribed cache;
            inventory.BuildCacheSubscription(cache, 1, false);
            int rentals = 0;
            knives = 0;
            for (const auto &object : cache.objects())
            {
                if (object.type_id() != SOTypeItem)
                {
                    continue;
                }

                for (const std::string &data : object.object_data())
                {
                    CSOEconItem item;
                    item.ParseFromString(data);
                    bool rental = false, expires = false;
                    for (const CSOEconItemAttribute &attribute : item.attribute())
                    {
                        rental |= attribute.def_index() == FromEnum(AttributeDefIndex::IsRental);
                        expires |= attribute.def_index() == FromEnum(AttributeDefIndex::ExpirationDate);
                    }
                    if (rental && expires)
                    {
                        rentals++;
                        knives += item.quality() == FromEnum(Quality::Unusual);
                    }
                }
            }
            return rentals;
        };

        // CS:GO Weapon Case (4001) has "can open for rental"
        std::vector<uint64_t> bought;
        inventory.PurchaseItems({ 4001 }, bought);
        CHECK(bought.size() == 1, "bought a CS:GO Weapon Case to rent");

        if (bought.size() == 1)
        {
            InventoryChangeMessages rent = inventory.RentCrate(bought[0], 0);
            int knives = 0;
            int rentals = countRentals(knives);
            // the CS:GO Weapon Case has 9 regular finishes + the knife pool
            CHECK(rentals == 9 && rent.notification.item_id_size() == rentals,
                "rental gave %d items (notification lists %d)", rentals, rent.notification.item_id_size());
            CHECK(knives == 0, "no knives/gloves in the rental (%d)", knives);

            InventoryChangeMessages expire;
            uint32_t later = static_cast<uint32_t>(time(nullptr)) + 8 * 24 * 60 * 60;
            bool expired = inventory.ExpireRentals(later, expire);
            int left = countRentals(knives);
            CHECK(expired && left == 0, "8 days later the rented items are gone (%d left)", left);
            CHECK(!inventory.ExpireRentals(static_cast<uint32_t>(time(nullptr)), expire), "nothing expires before the date");
        }
    }

    printf("[trade up contracts]\n");
    {
        ItemSchema schema;

        // Kilowatt collection: MP7 | Just Smile (def 33, paint 1163, mythical), AWP | Chrome Cannon (def 9, paint 1170, covert)
        std::vector<TradeUpInput> mythicals(10, TradeUpInput{ ToEnum<ItemDefIndex>(33u), 1163, 0.5f });
        const std::map<uint32_t, float> legendaryMaxWear = { { 60, 0.7f }, { 31, 0.67f }, { 61, 1.0f } };

        bool allLegendary = true, wearOk = true;
        std::set<uint32_t> seen;
        for (int i = 0; i < 200; i++)
        {
            ItemDesc desc{};
            if (!schema.SelectTradeUpOutput(mythicals, Rarity::Mythical, false, false, desc))
            {
                allLegendary = false;
                break;
            }

            uint32_t def = FromEnum(desc.defIndex);
            seen.insert(def);
            auto it = legendaryMaxWear.find(def);
            allLegendary &= (desc.rarity == Rarity::Legendary && it != legendaryMaxWear.end());
            if (it != legendaryMaxWear.end())
            {
                float wear = AttributeValue<float>(desc, AttributeDefIndex::TextureWear);
                wearOk &= std::abs(wear - 0.5f * it->second) < 0.001f;
            }
        }
        CHECK(allLegendary && seen.size() == 3, "10 mythical Kilowatt -> legendary Kilowatt only (%zu of 3 outcomes seen)", seen.size());
        CHECK(wearOk, "output wear = normalized input wear (0.5) on the output's range");

        std::vector<TradeUpInput> coverts(5, TradeUpInput{ ToEnum<ItemDefIndex>(9u), 1170, 0.1f });
        ItemDesc knife{};
        bool knifeOk = schema.SelectTradeUpOutput(coverts, Rarity::Ancient, true, false, knife);
        CHECK(knifeOk && knife.quality == Quality::Unusual && FromEnum(knife.defIndex) == 526,
            "5 covert Kilowatt -> knife (def %u quality %u, kukri is 526)", FromEnum(knife.defIndex), FromEnum(knife.quality));

        ItemDesc stKnife{};
        bool stOk = schema.SelectTradeUpOutput(coverts, Rarity::Ancient, true, true, stKnife);
        CHECK(stOk && stKnife.quality == Quality::Unusual && std::any_of(stKnife.attributes.begin(), stKnife.attributes.end(), [](const ItemAttribute &a) { return a.DefIndex() == AttributeDefIndex::KillEater; }), "5 StatTrak covert -> StatTrak knife");

        // Fever knives have 7 finishes (vanilla, Marble Fade, Tiger Tooth, Doppler, Damascus, Ultraviolet,
        // Rust Coat), the Doppler phases and gems (paint 415-421) must share one finish's chance
        std::vector<TradeUpInput> feverCoverts(5, TradeUpInput{ ToEnum<ItemDefIndex>(10u), 1184, 0.1f }); // FAMAS | Bad Trip
        int feverTotal = 0, dopplers = 0, gems = 0;
        for (int i = 0; i < 20000; i++)
        {
            ItemDesc desc{};
            if (!schema.SelectTradeUpOutput(feverCoverts, Rarity::Ancient, true, false, desc))
            {
                break;
            }

            feverTotal++;
            uint32_t paint = static_cast<uint32_t>(AttributeValue<float>(desc, AttributeDefIndex::TexturePrefab));
            dopplers += (paint >= 415 && paint <= 421);
            gems += (paint >= 415 && paint <= 417);
        }

        float dopplerShare = feverTotal ? float(dopplers) / feverTotal : 0.0f;
        float gemShare = dopplers ? float(gems) / dopplers : 0.0f;
        CHECK(feverTotal == 20000 && dopplerShare > 0.12f && dopplerShare < 0.165f,
            "Fever knives: Doppler is one finish of 7 (%.1f%% of %d, expected ~14.3%%)", dopplerShare * 100, feverTotal);
        CHECK(gemShare > 0.09f && gemShare < 0.17f,
            "Ruby/Sapphire/Black Pearl are rarer than phases (%.1f%% of dopplers, expected ~13%%)", gemShare * 100);

        // end to end through the inventory: 10 MP7 | Just Smile in inventory.txt
        {
            FILE *f = Platform::OpenFile(Platform::DataPath("inventory.txt").c_str(), "wb");
            fprintf(f, "\"items\"\n{\n");
            for (int i = 1; i <= 10; i++)
            {
                fprintf(f, "\t\"%d\"\n\t{\n\t\t\"inventory\"\t\t\"%d\"\n\t\t\"def_index\"\t\t\"33\"\n\t\t\"level\"\t\t\"1\"\n"
                           "\t\t\"quality\"\t\t\"4\"\n\t\t\"flags\"\t\t\"0\"\n\t\t\"origin\"\t\t\"8\"\n\t\t\"in_use\"\t\t\"0\"\n"
                           "\t\t\"rarity\"\t\t\"4\"\n\t\t\"attributes\"\n\t\t{\n\t\t\t\"6\"\t\t\"1163\"\n\t\t\t\"7\"\t\t\"%d\"\n\t\t\t\"8\"\t\t\"0.2\"\n\t\t}\n\t}\n",
                    i, i, i);
            }
            fprintf(f, "}\n");
            fclose(f);
        }

        constexpr uint64_t SteamId = 76561197960287930ull;
        Inventory inventory{ SteamId };
        std::vector<uint64_t> ids;
        for (uint32_t i = 1; i <= 10; i++)
        {
            ids.push_back(ComposeItemId(static_cast<uint32_t>(SteamId), i));
        }

        uint64_t createdId = 0;
        InventoryChangeMessages bad = inventory.TradeUp(4, ids, createdId);
        CHECK(!createdId, "wrong recipe (legendary inputs expected) is rejected");

        InventoryChangeMessages trade = inventory.TradeUp(3, ids, createdId);
        CMsgSOCacheSubscribed cache;
        inventory.BuildCacheSubscription(cache, 1, false);
        int items = 0;
        uint32_t createdOrigin = 0, createdRarity = 0;
        for (const auto &object : cache.objects())
        {
            if (object.type_id() != SOTypeItem)
            {
                continue;
            }

            for (const std::string &data : object.object_data())
            {
                CSOEconItem item;
                item.ParseFromString(data);
                items++;
                if (item.id() == createdId)
                {
                    createdOrigin = item.origin();
                    createdRarity = item.rarity();
                }
            }
        }
        CHECK(createdId && items == 1 && createdOrigin == ItemOriginCrafted && createdRarity == FromEnum(Rarity::Legendary),
            "inventory trade up: 10 inputs consumed, 1 legendary crafted item left (%d items, origin %u, rarity %u)", items, createdOrigin, createdRarity);
    }

    printf("[charm removal + Armory]\n");
    {
        // 1 AK-47 with a patterned charm, 2 a stock AWP that only carries a charm, 3 Remove Keychain Tool Pack,
        // 4 and 5 Armory Passes, 6 an AK-47 without a charm. No "account" block: the config's starting charges
        {
            FILE *f = Platform::OpenFile(Platform::DataPath("inventory.txt").c_str(), "wb");
            auto item = [&](int id, int def, int quality, int rarity, const char *attributes) {
                fprintf(f, "\t\"%d\"\n\t{\n\t\t\"inventory\"\t\t\"%d\"\n\t\t\"def_index\"\t\t\"%d\"\n\t\t\"level\"\t\t\"1\"\n"
                           "\t\t\"quality\"\t\t\"%d\"\n\t\t\"flags\"\t\t\"0\"\n\t\t\"origin\"\t\t\"8\"\n\t\t\"in_use\"\t\t\"0\"\n"
                           "\t\t\"rarity\"\t\t\"%d\"\n\t\t\"attributes\"\n\t\t{\n%s\t\t}\n\t}\n",
                    id, id, def, quality, rarity, attributes);
            };
            fprintf(f, "\"items\"\n{\n");
            item(1, 7, 4, 3, "\t\t\t\"6\"\t\t\"44\"\n\t\t\t\"8\"\t\t\"0.2\"\n\t\t\t\"299\"\t\t\"1\"\n\t\t\t\"300\"\t\t\"1.5\"\n\t\t\t\"306\"\t\t\"77\"\n");
            item(2, 9, 0, 0, "\t\t\t\"299\"\t\t\"2\"\n");
            item(3, 4950, 4, 1, "");
            item(4, 1354, 4, 1, "");
            item(5, 1354, 4, 1, "");
            item(6, 7, 4, 3, "\t\t\t\"6\"\t\t\"44\"\n");
            fprintf(f, "}\n");
            fclose(f);
        }

        constexpr uint64_t SteamId = 76561197960287930ull;
        auto id = [&](uint32_t low) { return ComposeItemId(static_cast<uint32_t>(SteamId), low); };
        auto items = [](Inventory &inventory) {
            std::map<uint64_t, CSOEconItem> out;
            CMsgSOCacheSubscribed cache;
            inventory.BuildCacheSubscription(cache, 1, false);
            for (const auto &object : cache.objects())
            {
                for (const std::string &data : object.object_data())
                {
                    if (object.type_id() == SOTypeItem)
                    {
                        CSOEconItem item;
                        item.ParseFromString(data);
                        out[item.id()] = item;
                    }
                }
            }
            return out;
        };
        auto attribute = [](const CSOEconItem &item, AttributeDefIndex defIndex) -> const CSOEconItemAttribute * {
            for (const CSOEconItemAttribute &a : item.attribute())
            {
                if (a.def_index() == FromEnum(defIndex))
                {
                    return &a;
                }
            }
            return nullptr;
        };
        auto updatedTypes = [](const InventoryChangeMessages &messages) {
            std::set<uint32_t> types;
            for (const auto &object : messages.client.updated.objects_modified())
            {
                types.insert(object.type_id());
            }
            return types;
        };

        {
            Inventory inventory{ SteamId };

            CMsgSOCacheSubscribed cache;
            inventory.BuildCacheSubscription(cache, 1, false);
            uint32_t charges = 0, balance = 99;
            bool hasCharges = false, hasXpShop = false;
            for (const auto &object : cache.objects())
            {
                if (object.type_id() == SOTypeAccountKeychainRemoveToolCharges && object.object_data_size() == 1)
                {
                    CSOAccountKeychainRemoveToolCharges proto;
                    proto.ParseFromString(object.object_data(0));
                    charges = proto.charges();
                    hasCharges = true;
                }
                if (object.type_id() == SOTypeAccountXpShop && object.object_data_size() == 1)
                {
                    CSOAccountXpShop proto;
                    proto.ParseFromString(object.object_data(0));
                    balance = proto.redeemable_balance();
                    hasXpShop = true;
                }
            }
            CHECK(hasCharges && charges == GetConfig().m_keychainRemoveCharges && hasXpShop && balance == 0,
                "SO cache has KeychainRemoveToolCharges (type 15, %u charges) and XpShop (type 6, %u stars)", charges, balance);

            InventoryChangeMessages removed = inventory.RemoveKeychain(id(1), 0);
            auto after = items(inventory);
            const CSOEconItem *charm = nullptr;
            for (const auto &[itemId, item] : after)
            {
                if (item.def_index() == FromEnum(ItemDefIndex::Keychain))
                {
                    charm = &item;
                }
            }
            CHECK(!attribute(after[id(1)], AttributeDefIndex::KeychainId0) && !attribute(after[id(1)], AttributeDefIndex::KeychainOffsetX0)
                    && attribute(after[id(1)], AttributeDefIndex::TexturePrefab),
                "charm removed from the AK-47, its skin kept");
            CHECK(charm && attribute(*charm, AttributeDefIndex::KeychainId0) && attribute(*charm, AttributeDefIndex::KeychainSeed0),
                "the charm is back in the inventory as a keychain item with its pattern seed");
            CHECK(inventory.KeychainRemoveCharges() == GetConfig().m_keychainRemoveCharges - 1
                    && removed.notification.request() == k_EGCItemCustomizationNotification_RemoveKeychain
                    && updatedTypes(removed).contains(SOTypeAccountKeychainRemoveToolCharges),
                "a removal uses a charge (%u left) and tells the client", inventory.KeychainRemoveCharges());

            inventory.RemoveKeychain(id(2), 0);
            CHECK(!items(inventory).contains(id(2)), "a stock weapon that only carried the charm goes away");
            CHECK(!inventory.RemoveKeychain(id(6), 0).notification.has_request(), "no charm, nothing to remove");

            InventoryChangeMessages pack = inventory.UseItem(id(3));
            CHECK(inventory.KeychainRemoveCharges() == GetConfig().m_keychainRemoveCharges - 2 + 3 && !items(inventory).contains(id(3))
                    && updatedTypes(pack).contains(SOTypeAccountKeychainRemoveToolCharges),
                "Remove Keychain Tool Pack adds 3 charges (%u)", inventory.KeychainRemoveCharges());

            InventoryChangeMessages pass = inventory.UseItem(id(4));
            CHECK(inventory.XpShopBalance() == 40 && inventory.XpShopTrackCount() == 1 && !items(inventory).contains(id(4))
                    && pass.notification.request() == k_EGCItemCustomizationNotification_XpShopUseTicket
                    && updatedTypes(pass).contains(SOTypeAccountXpShop),
                "Armory Pass activated: 40 stars, one full track (%u stars)", inventory.XpShopBalance());

            // redeem_id values the game sent (gc_log, 2026-11-07): CRC-32 of the entry's item_name
            auto entryFor = [&](uint32_t redeemId) { return schema.GetXpShopEntry(11, redeemId); };
            const ItemSchema::XpShopEntry *gameCase = entryFor(1025083006), *drBoom = entryFor(1986856372),
                                          *community = entryFor(4187462448), *arabesque = entryFor(1716898345);
            CHECK(gameCase && gameCase->itemName == "crate_community_35" && gameCase->points == 2
                    && drBoom && drBoom->itemName == "lootlist:keychain_pack_kc_drboom_lootlist" && drBoom->points == 3
                    && community && community->points == 3 && arabesque && arabesque->itemName == "lootlist:set_arabesque"
                    && arabesque->points == 4,
                "Armory: the redeem_ids the game sends find their entries (case 2, charms 3, collection 4 stars)");

            // every shop entry once: 3 collections (4), a case (2), 4 charm packs (3), 3 sticker packs (1) = 29 stars
            std::span<const ItemSchema::XpShopEntry> shop = schema.GetXpShopEntries(11);
            int rewards = 0;
            bool caseOk = false, charmOk = false, originOk = true;
            for (const ItemSchema::XpShopEntry &entry : shop)
            {
                uint64_t createdId = 0;
                inventory.RedeemXpShopReward(11, entry.redeemId, entry.points, createdId);
                auto now = items(inventory);
                if (createdId && now.contains(createdId))
                {
                    rewards++;
                    originOk &= now[createdId].origin() == ItemOriginQuestDrop;
                    caseOk |= &entry == gameCase && now[createdId].def_index() != 0 && !attribute(now[createdId], AttributeDefIndex::TexturePrefab);
                    charmOk |= &entry == drBoom && now[createdId].def_index() == FromEnum(ItemDefIndex::Keychain);
                }
            }
            CHECK(shop.size() == 11 && rewards == 11 && caseOk && charmOk && originOk && inventory.XpShopBalance() == 40 - 29,
                "Armory: all %zu entries give an item (case, charm...), 29 stars spent, %u left", shop.size(), inventory.XpShopBalance());

            uint64_t createdId = 0;
            const uint32_t collection = arabesque ? arabesque->redeemId : 0;
            inventory.RedeemXpShopReward(11, collection, 4, createdId); // 11 -> 7
            inventory.RedeemXpShopReward(11, collection, 4, createdId); // 7 -> 3
            inventory.RedeemXpShopReward(11, collection, 4, createdId);
            CHECK(!createdId && inventory.XpShopBalance() == 3, "Armory: not enough stars, nothing bought (%u left)", inventory.XpShopBalance());
            inventory.RedeemXpShopReward(11, 3, 1, createdId); // a shop index, not a redeem_id
            CHECK(!createdId, "Armory: unknown shop entry rejected");

            InventoryChangeMessages ack = inventory.AckXpShopTracks();
            CHECK(inventory.XpShopTrackCount() == 0 && updatedTypes(ack).contains(SOTypeAccountXpShop), "finished pass acknowledged and dropped");
        }

        {
            Inventory reloaded{ SteamId };
            CHECK(reloaded.KeychainRemoveCharges() == GetConfig().m_keychainRemoveCharges + 1 && reloaded.XpShopBalance() == 3
                    && reloaded.XpShopTrackCount() == 0,
                "charges (%u) and stars (%u) kept in inventory.txt", reloaded.KeychainRemoveCharges(), reloaded.XpShopBalance());
            InventoryChangeMessages pass = reloaded.UseItem(id(5));
            CHECK(reloaded.XpShopBalance() == 43, "the second pass adds 40 more (%u)", reloaded.XpShopBalance());
        }
    }

    printf("[StatTrak swap + terminals + xp + care package]\n");
    {
        // 1 StatTrak AK-47 (100 kills), 2 StatTrak AWP (7 kills), 3 and 6 StatTrak Swap Tools,
        // 4 StatTrak music kit (MVP counter), 5 Sealed Genesis Terminal, 7 Sealed Dead Hand Terminal.
        // Level 2 with 4000 xp, no care package yet
        {
            FILE *f = Platform::OpenFile(Platform::DataPath("inventory.txt").c_str(), "wb");
            auto item = [&](int id, int def, int quality, int rarity, const char *attributes) {
                fprintf(f, "\t\"%d\"\n\t{\n\t\t\"inventory\"\t\t\"%d\"\n\t\t\"def_index\"\t\t\"%d\"\n\t\t\"level\"\t\t\"1\"\n"
                           "\t\t\"quality\"\t\t\"%d\"\n\t\t\"flags\"\t\t\"0\"\n\t\t\"origin\"\t\t\"8\"\n\t\t\"in_use\"\t\t\"0\"\n"
                           "\t\t\"rarity\"\t\t\"%d\"\n\t\t\"attributes\"\n\t\t{\n%s\t\t}\n\t}\n",
                    id, id, def, quality, rarity, attributes);
            };
            fprintf(f, "\"items\"\n{\n");
            item(1, 7, 9, 3, "\t\t\t\"6\"\t\t\"44\"\n\t\t\t\"80\"\t\t\"100\"\n\t\t\t\"81\"\t\t\"0\"\n");
            item(2, 9, 9, 3, "\t\t\t\"6\"\t\t\"51\"\n\t\t\t\"80\"\t\t\"7\"\n\t\t\t\"81\"\t\t\"0\"\n");
            item(3, 1324, 4, 1, "");
            item(4, 1314, 9, 3, "\t\t\t\"166\"\t\t\"3\"\n\t\t\t\"80\"\t\t\"5\"\n\t\t\t\"81\"\t\t\"1\"\n");
            item(5, 5176, 4, 1, "");
            item(6, 1324, 4, 1, "");
            item(7, 5181, 4, 1, "");
            fprintf(f, "}\n\"account\"\n{\n\t\"player_level\"\t\t\"2\"\n\t\"player_xp\"\t\t\"4000\"\n}\n");
            fclose(f);
        }

        constexpr uint64_t SteamId = 76561197960287930ull;
        auto id = [&](uint32_t low) { return ComposeItemId(static_cast<uint32_t>(SteamId), low); };
        auto cacheObjects = [](Inventory &inventory, uint32_t type) {
            std::vector<std::string> out;
            CMsgSOCacheSubscribed cache;
            inventory.BuildCacheSubscription(cache, 1, false);
            for (const auto &object : cache.objects())
            {
                if (object.type_id() == type)
                {
                    out.insert(out.end(), object.object_data().begin(), object.object_data().end());
                }
            }
            return out;
        };
        auto items = [&](Inventory &inventory) {
            std::map<uint64_t, CSOEconItem> out;
            for (const std::string &data : cacheObjects(inventory, SOTypeItem))
            {
                CSOEconItem item;
                item.ParseFromString(data);
                out[item.id()] = item;
            }
            return out;
        };
        auto attribute = [](const CSOEconItem &item, AttributeDefIndex defIndex) -> const CSOEconItemAttribute * {
            for (const CSOEconItemAttribute &a : item.attribute())
            {
                if (a.def_index() == FromEnum(defIndex))
                {
                    return &a;
                }
            }
            return nullptr;
        };
        auto u32 = [&](const CSOEconItem &item, AttributeDefIndex defIndex) -> uint32_t {
            const CSOEconItemAttribute *a = attribute(item, defIndex);
            uint32_t value = 0;
            if (a && a->value_bytes().size() == 4)
            {
                memcpy(&value, a->value_bytes().data(), 4);
            }
            return value;
        };
        auto stored = [&](std::map<uint64_t, CSOEconItem> &all, uint64_t casketId) {
            std::vector<uint64_t> out;
            for (const auto &[itemId, item] : all)
            {
                uint64_t casket = (static_cast<uint64_t>(u32(item, AttributeDefIndex::CasketIdHigh)) << 32)
                    | u32(item, AttributeDefIndex::CasketIdLow);
                if (casket == casketId)
                {
                    out.push_back(itemId);
                }
            }
            return out;
        };

        CHECK(Inventory::XpWeekStart(1794052800) == 1793750400, "xp week of Sat 2026-11-07 starts Wed 2026-11-04 00:00 UTC");

        {
            Inventory inventory{ SteamId };

            // StatTrak swap
            InventoryChangeMessages swap = inventory.StatTrakSwap(id(3), id(1), id(2));
            auto now = items(inventory);
            CHECK(u32(now[id(1)], AttributeDefIndex::KillEater) == 7 && u32(now[id(2)], AttributeDefIndex::KillEater) == 100
                    && !now.contains(id(3)) && swap.notification.request() == k_EGCItemCustomizationNotification_StatTrakSwap
                    && swap.notification.item_id_size() == 2,
                "StatTrak swap: AK-47 100 <-> AWP 7 kills, tool used up");
            InventoryChangeMessages wrongKind = inventory.StatTrakSwap(id(6), id(1), id(4));
            CHECK(!wrongKind.notification.has_request() && items(inventory).contains(id(6)),
                "StatTrak swap: kills and a music kit's MVPs don't mix, tool kept");

            // terminal: unseal, 5 offers, decline the final one
            CHECK(inventory.IsSealedTerminal(id(5)) && !inventory.IsActiveTerminal(id(5)) && !inventory.IsSealedTerminal(id(1)),
                "Sealed Genesis Terminal recognised by its volatile container attribute");
            uint64_t terminal = 0;
            InventoryChangeMessages unseal = inventory.UnsealTerminal(id(5), terminal);
            now = items(inventory);
            CHECK(terminal && now.contains(terminal) && !now.contains(id(5)) && now[terminal].quality() == 14
                    && u32(now[terminal], AttributeDefIndex::IsRental) == 1
                    && u32(now[terminal], AttributeDefIndex::ExpirationDate) > static_cast<uint32_t>(time(nullptr))
                    && unseal.notification.request() == k_EGCItemCustomizationNotification_UnlockCrate
                    && unseal.notification.item_id(0) == terminal && inventory.IsActiveTerminal(terminal),
                "unsealed: an active terminal (quality 14, rental), crate_unlock with its id");

            std::vector<int32_t> numbers;
            bool oneOfferEach = true, priced = true, notified = true;
            uint64_t lastOffer = 0;
            for (uint32_t i = 0; i < Inventory::TerminalOffers; i++)
            {
                InventoryChangeMessages offer = inventory.NextTerminalOffer(terminal, 0);
                now = items(inventory);
                std::vector<uint64_t> inside = stored(now, terminal);
                oneOfferEach &= inside.size() == 1 && inside[0] != lastOffer;
                if (inside.size() == 1)
                {
                    lastOffer = inside[0];
                    priced &= u32(now[lastOffer], AttributeDefIndex::PurchasePrice) > 0;
                }
                notified &= offer.notification.request() == k_EGCItemCustomizationNotification_CasketContents
                    && offer.notification.item_id_size() == 1 && offer.notification.item_id(0) == terminal;
                numbers.push_back(static_cast<int32_t>(u32(now[terminal], AttributeDefIndex::QuestPointsRemaining)));
            }
            CHECK(oneOfferEach && priced && notified && numbers == std::vector<int32_t>({ 1, 2, 3, 4, -5 }),
                "5 offers, one stored in the terminal at a time with a price, numbered 1 2 3 4 -5 (final)");

            std::vector<std::string> seen = cacheObjects(inventory, SOTypeVolatileItemOffer);
            CSOVolatileItemOffer history;
            if (!seen.empty())
            {
                history.ParseFromString(seen[0]);
            }
            CHECK(seen.size() == 1 && history.defidx() == 5176 && history.faux_itemid_size() >= 1
                    && (history.faux_itemid(0) >> 60) == 0xF,
                "offers seen go to SO type 20 for the collection catalog (%d faux ids)", history.faux_itemid_size());

            InventoryChangeMessages ended = inventory.NextTerminalOffer(terminal, 0);
            now = items(inventory);
            CHECK(!now.contains(terminal) && !now.contains(lastOffer)
                    && ended.notification.request() == k_EGCItemCustomizationNotification_CasketContents,
                "asking after the final offer closes the terminal, its offer goes with it");

            // terminal: buy an offer under a price limit
            uint64_t deadHand = 0;
            inventory.UnsealTerminal(id(7), deadHand);
            inventory.NextTerminalOffer(deadHand, 500);
            now = items(inventory);
            std::vector<uint64_t> inside = stored(now, deadHand);
            uint32_t price = inside.size() == 1 ? u32(now[inside[0]], AttributeDefIndex::PurchasePrice) : 0;
            uint64_t found = 0;
            uint64_t offerId = inventory.TerminalOfferFor(5181, 0, price, &found);
            CHECK(inside.size() == 1 && offerId == inside[0] && found == deadHand && price <= 500
                    && inventory.TerminalOfferFor(5181, deadHand, 0) == offerId && !inventory.TerminalOfferFor(5181, 0, 1)
                    && !inventory.TerminalOfferFor(5176, deadHand, price),
                "Dead Hand offer under the 500 limit (%u), found by terminal id or price; a sealed one from the store isn't", price);
            InventoryChangeMessages reopened = inventory.TerminalContents(deadHand);
            CHECK(reopened.notification.request() == k_EGCItemCustomizationNotification_CasketContents,
                "reopening an active terminal answers casket_contents");
            uint64_t bought = 0;
            inventory.BuyTerminalOffer(deadHand, bought);
            now = items(inventory);
            CHECK(bought == offerId && now.contains(bought) && !now.contains(deadHand) && stored(now, deadHand).empty()
                    && !attribute(now[bought], AttributeDefIndex::CasketIdLow)
                    && u32(now[bought], AttributeDefIndex::PurchaserAccountId) == static_cast<uint32_t>(SteamId),
                "bought: the item keeps its id, leaves the terminal with an original owner certificate, terminal gone");

            // collection xp, levels, the weekly care package
            InventoryChangeMessages claim = inventory.ClaimTerminalReward(5176, 3);
            std::vector<std::string> claimedObjects = cacheObjects(inventory, SOTypeVolatileItemClaimedRewards);
            CSOVolatileItemClaimedRewards claimed;
            if (!claimedObjects.empty())
            {
                claimed.ParseFromString(claimedObjects[0]);
            }
            CHECK(claim.levelChanged && inventory.PlayerLevel() == 2 && inventory.PlayerXp() == 4500
                    && claimed.reward_size() == 1 && claimed.reward(0) == 3,
                "collection tier 3 claimed: +500 xp (%u), recorded in SO type 21", inventory.PlayerXp());
            CHECK(!inventory.ClaimTerminalReward(5176, 3).levelChanged, "a tier can't be claimed twice");

            InventoryChangeMessages levelUp = inventory.AddXp(1000, "test");
            now = items(inventory);
            std::vector<uint64_t> package = inventory.CarePackageItems();
            bool hidden = package.size() == Inventory::CarePackageSize;
            for (uint64_t itemId : package)
            {
                // an acknowledged position (0 or the unacknowledged bit = the client's "new items" popup)
                hidden &= now.contains(itemId) && now[itemId].inventory() != 0 && !(now[itemId].inventory() & (1u << 30))
                    && attribute(now[itemId], AttributeDefIndex::FreeRewardStatus);
            }
            std::vector<std::string> storeObjects = cacheObjects(inventory, SOTypeAccountItemPersonalStore);
            CSOAccountItemPersonalStore store;
            if (!storeObjects.empty())
            {
                store.ParseFromString(storeObjects[0]);
            }
            CHECK(levelUp.levelChanged && inventory.PlayerLevel() == 3 && inventory.PlayerXp() == 500 && hidden
                    && store.redeemable_balance() == 2 && store.items_size() == 4 && inventory.CarePackageEarnedThisWeek(),
                "level 3: the week's care package, 4 items to pick 2 (SO type 4), no \"new items\" popup for them");

            InventoryChangeMessages picked = inventory.RedeemFreeRewards(std::vector<uint64_t>{ package[0], package[2] });
            now = items(inventory);
            CHECK(picked.notification.request() == k_EGCItemCustomizationNotification_ClientRedeemFreeReward
                    && now.contains(package[0]) && now.contains(package[2]) && !now.contains(package[1]) && !now.contains(package[3])
                    && !attribute(now[package[0]], AttributeDefIndex::FreeRewardStatus),
                "picked 2: they join the inventory, the other 2 are gone");

            inventory.AddXp(5000, "test");
            CHECK(inventory.PlayerLevel() == 4 && inventory.CarePackageItems() == package,
                "the next level up in the same week brings no second package");
            inventory.AddXp(500000, "test");
            CHECK(inventory.PlayerLevel() == Inventory::MaxLevel && inventory.PlayerXp() == 500,
                "level 40 is the top, its bar starts over (%u, %u xp)", inventory.PlayerLevel(), inventory.PlayerXp());
        }

        {
            Inventory reloaded{ SteamId };
            std::vector<std::string> seen = cacheObjects(reloaded, SOTypeVolatileItemOffer);
            CHECK(reloaded.PlayerLevel() == Inventory::MaxLevel && reloaded.CarePackageEarnedThisWeek() && seen.size() == 2
                    && !reloaded.ClaimTerminalReward(5176, 3).levelChanged,
                "level, care package week, terminal history and claims kept in inventory.txt");
        }
    }

    printf("[sticker slab + inspect + viewer pass + store]\n");
    {
        // 1 and 3 stickers, 2 a Sticker Slab, 4 AK-47 Redline-ish (paint 44, wear 0.2), 5 Austin 2025 Viewer Pass + 3 tokens
        {
            FILE *f = Platform::OpenFile(Platform::DataPath("inventory.txt").c_str(), "wb");
            auto item = [&](int id, int def, int quality, int rarity, const char *attributes) {
                fprintf(f, "\t\"%d\"\n\t{\n\t\t\"inventory\"\t\t\"%d\"\n\t\t\"def_index\"\t\t\"%d\"\n\t\t\"level\"\t\t\"1\"\n"
                           "\t\t\"quality\"\t\t\"%d\"\n\t\t\"flags\"\t\t\"0\"\n\t\t\"origin\"\t\t\"8\"\n\t\t\"in_use\"\t\t\"0\"\n"
                           "\t\t\"rarity\"\t\t\"%d\"\n\t\t\"attributes\"\n\t\t{\n%s\t\t}\n\t}\n",
                    id, id, def, quality, rarity, attributes);
            };
            fprintf(f, "\"items\"\n{\n");
            item(1, 1209, 4, 6, "\t\t\t\"113\"\t\t\"8557\"\n");
            item(2, 4000, 4, 1, "");
            item(3, 1209, 4, 3, "\t\t\t\"113\"\t\t\"8554\"\n");
            item(4, 7, 4, 3, "\t\t\t\"6\"\t\t\"44\"\n\t\t\t\"7\"\t\t\"321\"\n\t\t\t\"8\"\t\t\"0.2\"\n");
            item(5, 5115, 4, 1, "");
            for (int sticker = 6; sticker <= 11; sticker++)
            {
                item(sticker, 1209, 4, 3, sticker % 2 ? "\t\t\t\"113\"\t\t\"8554\"\n" : "\t\t\t\"113\"\t\t\"8557\"\n");
            }
            item(12, 4609, 4, 3, "\t\t\t\"113\"\t\t\"8554\"\n"); // a patch, no wear
            fprintf(f, "}\n");
            fclose(f);
        }

        constexpr uint64_t SteamId = 76561197960287930ull;
        auto id = [&](uint32_t low) { return ComposeItemId(static_cast<uint32_t>(SteamId), low); };
        auto items = [](Inventory &inventory) {
            std::map<uint64_t, CSOEconItem> out;
            CMsgSOCacheSubscribed cache;
            inventory.BuildCacheSubscription(cache, 1, false);
            for (const auto &object : cache.objects())
            {
                for (const std::string &data : object.object_data())
                {
                    if (object.type_id() == SOTypeItem)
                    {
                        CSOEconItem item;
                        item.ParseFromString(data);
                        out[item.id()] = item;
                    }
                }
            }
            return out;
        };
        auto u32 = [](const CSOEconItem &item, AttributeDefIndex defIndex) -> uint32_t {
            for (const CSOEconItemAttribute &a : item.attribute())
            {
                if (a.def_index() == FromEnum(defIndex) && a.value_bytes().size() == 4)
                {
                    uint32_t value;
                    memcpy(&value, a.value_bytes().data(), 4);
                    return value;
                }
            }
            return 0;
        };
        auto created = [](const std::map<uint64_t, CSOEconItem> &before, const std::map<uint64_t, CSOEconItem> &after) {
            std::vector<CSOEconItem> out;
            for (const auto &[itemId, item] : after)
            {
                if (!before.contains(itemId))
                {
                    out.push_back(item);
                }
            }
            return out;
        };

        Inventory inventory{ SteamId };

        // sticker slab: sticker + slab, then a sticker on its own (InventoryAPI.RemoveKeychain(sticker, 0))
        auto before = items(inventory);
        CMsgApplySticker wrap;
        wrap.set_sticker_item_id(id(1));
        wrap.set_item_item_id(id(2));
        InventoryChangeMessages slabbed;
        bool wrapped = inventory.TryEncapsulateSticker(wrap, slabbed);
        auto after = items(inventory);
        std::vector<CSOEconItem> fresh = created(before, after);
        CHECK(wrapped && fresh.size() == 1 && fresh[0].def_index() == FromEnum(ItemDefIndex::Keychain)
                && u32(fresh[0], AttributeDefIndex::KeychainId0) == 37 && u32(fresh[0], AttributeDefIndex::KeychainSticker0) == 8557
                && fresh[0].rarity() == 6 && !after.contains(id(1)) && !after.contains(id(2))
                && slabbed.notification.request() == k_EGCItemCustomizationNotification_EncapsulateSticker,
            "sticker slab: sticker 8557 + slab -> charm of keychain 37 showing it, both used up, keychain_seal");

        before = after;
        CMsgApplySticker wrapAlone;
        wrapAlone.set_sticker_item_id(ItemIdDefaultItemMask | FromEnum(ItemDefIndex::KeychainRemoveTool));
        wrapAlone.set_item_item_id(id(3));
        bool wrappedAlone = inventory.TryEncapsulateSticker(wrapAlone, slabbed);
        fresh = created(before, items(inventory));
        CHECK(wrappedAlone && fresh.size() == 1 && u32(fresh[0], AttributeDefIndex::KeychainSticker0) == 8554,
            "sticker slab without a slab item (RemoveKeychain on the sticker) works too");
        CMsgApplySticker notSlab;
        notSlab.set_sticker_item_id(ItemIdDefaultItemMask | FromEnum(ItemDefIndex::KeychainRemoveTool));
        notSlab.set_item_item_id(id(4));
        CHECK(!inventory.TryEncapsulateSticker(notSlab, slabbed), "charm removal on a weapon isn't taken for a slab");

        // inspect links
        CEconItemPreviewDataBlock block;
        bool inspected = inventory.PreviewDataBlock(id(4), block);
        CEconItemPreviewDataBlock missing;
        CHECK(inspected && block.defindex() == 7 && block.paintindex() == 44 && block.paintseed() == 321
                && block.paintwear() == std::bit_cast<uint32_t>(0.2f) && !inventory.PreviewDataBlock(id(99), missing),
            "inspect: AK-47 paint 44 seed 321, exact float 0.2 as bits; unknown items have no data");

        // stickers on the AK-47 (4), all placed at slot 3: the first is stored there, the others in free
        // slots with "sticker slot N schema" 3, none over another; a sixth is refused and kept (5 at most)
        {
            auto slotAttribute = [](AttributeDefIndex first, uint32_t slot, uint32_t stride) {
                return ToEnum<AttributeDefIndex>(FromEnum(first) + slot * stride);
            };
            for (uint32_t sticker = 6; sticker <= 11; sticker++)
            {
                CMsgApplySticker apply;
                apply.set_sticker_item_id(id(sticker));
                apply.set_item_item_id(id(4));
                apply.set_sticker_slot(3);
                apply.set_sticker_offset_x(0.01f * sticker);
                apply.set_sticker_offset_y(0.0f);
                inventory.ApplySticker(apply);
            }
            auto now = items(inventory);
            const CSOEconItem &ak = now[id(4)];
            std::vector<uint32_t> kits;
            bool offsetsKept = true;
            for (uint32_t slot = 0; slot < 6; slot++)
            {
                kits.push_back(u32(ak, slotAttribute(AttributeDefIndex::StickerId0, slot, 4)));
            }
            // slot 3 got sticker 6, then 7, 8, 9, 10 went into 0, 1, 2, 4 with their own offsets
            uint32_t expectedSticker[] = { 7, 8, 9, 6, 10 };
            for (uint32_t slot = 0; slot < 5; slot++)
            {
                offsetsKept &= u32(ak, slotAttribute(AttributeDefIndex::StickerOffsetX0, slot, 2)) == std::bit_cast<uint32_t>(0.01f * expectedSticker[slot]);
            }
            bool schemas = true;
            for (uint32_t slot : { 0u, 1u, 2u, 4u })
            {
                schemas &= u32(ak, slotAttribute(AttributeDefIndex::StickerSchema0, slot, 1)) == 3;
            }
            bool storedAtThree = true;
            for (const CSOEconItemAttribute &a : ak.attribute())
            {
                storedAtThree &= a.def_index() != FromEnum(AttributeDefIndex::StickerSchema0) + 3;
            }
            CEconItemPreviewDataBlock akBlock;
            inventory.PreviewDataBlock(id(4), akBlock);
            bool previewAtThree = akBlock.stickers_size() == 5;
            for (const auto &sticker : akBlock.stickers())
            {
                previewAtThree &= sticker.slot() == 3;
            }
            CHECK(kits[0] && kits[1] && kits[2] && kits[3] == 8557 && kits[4] && !kits[5] && offsetsKept && schemas && storedAtThree
                    && previewAtThree && !now.contains(id(6)) && !now.contains(id(10)) && now.contains(id(11)),
                "6 stickers placed at slot 3: 5 stored in slots 0-4 with their offsets, the moved ones with schema 3 (inspect says 3), the 6th kept (%u %u %u %u %u %u)",
                kits[0], kits[1], kits[2], kits[3], kits[4], kits[5]);
        }

        // scraping: the popup sends the wear the sticker has now in sticker_wear and the wear to
        // scrape it to (0..1) in sticker_wear_target; a complete removal sends 1.0 in sticker_wear
        // (the 111 target is clamped to 1.0). Patches have no wear and go with RemovePatch
        {
            auto slotAttribute = [](AttributeDefIndex first, uint32_t slot, uint32_t stride) {
                return ToEnum<AttributeDefIndex>(FromEnum(first) + slot * stride);
            };
            auto wear = [&](uint32_t slot) {
                return std::bit_cast<float>(u32(items(inventory)[id(4)], slotAttribute(AttributeDefIndex::StickerWear0, slot, 4)));
            };

            // cs2 sends the current wear in sticker_wear and the wear to scrape to in sticker_wear_target
            CMsgApplySticker scrape;
            scrape.set_item_item_id(id(4));
            scrape.set_sticker_slot(3);
            scrape.set_sticker_wear(0.0f);
            scrape.set_sticker_wear_target(0.4444f);
            inventory.ScrapeSticker(scrape);
            CHECK(wear(3) == 0.4444f
                    && u32(items(inventory)[id(4)], slotAttribute(AttributeDefIndex::StickerId0, 3, 4)) == 8557,
                "scrape to target wear 0.4444: the sticker stays and its wear is what the client asked for");

            // 1.0 is extreme wear (a faint sticker), not removal
            scrape.set_sticker_slot(0);
            scrape.set_sticker_wear(0.0f);
            scrape.set_sticker_wear_target(1.0f);
            inventory.ScrapeSticker(scrape);
            CHECK(wear(0) == 1.0f
                    && u32(items(inventory)[id(4)], slotAttribute(AttributeDefIndex::StickerId0, 0, 4)) == 8554,
                "scrape to target wear 1.0: extreme wear, the sticker is still there");

            // a complete removal sends sticker_wear = 1.0 (111 clamped to 1.0) and takes the sticker
            // off even when it is still fresh (stored wear 0), not only when it is already at 1.0
            scrape.set_sticker_slot(1);
            scrape.set_sticker_wear(1.0f);
            scrape.set_sticker_wear_target(1.0f);
            InventoryChangeMessages freshGone = inventory.ScrapeSticker(scrape);
            CHECK(freshGone.notification.request() == k_EGCItemCustomizationNotification_RemoveSticker
                    && !u32(items(inventory)[id(4)], slotAttribute(AttributeDefIndex::StickerId0, 1, 4)),
                "remove a fresh sticker (client wear 1.0, target 1.0): it is scraped off");

            // the next scrape on a sticker already at extreme wear takes it off (111 clamped to 1.0)
            scrape.set_sticker_slot(0);
            scrape.set_sticker_wear(1.0f);
            scrape.set_sticker_wear_target(1.0f);
            InventoryChangeMessages extremeGone = inventory.ScrapeSticker(scrape);
            CHECK(extremeGone.notification.request() == k_EGCItemCustomizationNotification_RemoveSticker
                    && !u32(items(inventory)[id(4)], slotAttribute(AttributeDefIndex::StickerId0, 0, 4)),
                "another scrape at extreme wear scrapes the sticker off");

            // 111 ("WearItemSticker(item, slot, 111)") scrapes it off
            scrape.set_sticker_slot(3);
            scrape.set_sticker_wear(0.4444f);
            scrape.set_sticker_wear_target(111.0f);
            InventoryChangeMessages removed = inventory.ScrapeSticker(scrape);
            auto afterScrape = items(inventory);
            CHECK(removed.notification.request() == k_EGCItemCustomizationNotification_RemoveSticker
                    && !u32(afterScrape[id(4)], slotAttribute(AttributeDefIndex::StickerId0, 3, 4))
                    && !u32(afterScrape[id(4)], slotAttribute(AttributeDefIndex::StickerWear0, 3, 4))
                    && u32(afterScrape[id(4)], slotAttribute(AttributeDefIndex::StickerId0, 2, 4)) != 0,
                "scrape with 111: the sticker is gone (RemoveSticker), the others stay");

            // patches have no wear: remove_patch sends 0 and the patch goes
            CMsgApplySticker patch;
            patch.set_sticker_item_id(id(12));
            patch.set_item_item_id(id(4));
            patch.set_sticker_slot(3);
            inventory.ApplySticker(patch);
            CHECK(u32(items(inventory)[id(4)], slotAttribute(AttributeDefIndex::StickerId0, 3, 4)) == 8554
                    && !u32(items(inventory)[id(4)], slotAttribute(AttributeDefIndex::StickerWear0, 3, 4)),
                "a patch is stored without a wear attribute");
            scrape.set_sticker_slot(3);
            scrape.set_sticker_wear(0.0f);
            scrape.set_sticker_wear_target(0.0f);
            InventoryChangeMessages patchGone = inventory.ScrapeSticker(scrape);
            CHECK(patchGone.notification.request() == k_EGCItemCustomizationNotification_RemovePatch
                    && !u32(items(inventory)[id(4)], slotAttribute(AttributeDefIndex::StickerId0, 3, 4)),
                "removing a patch (wear 0) scrapes it off with RemovePatch");
        }

        // viewer pass: coin + 3 souvenir tokens, a token is a souvenir package
        before = items(inventory);
        InventoryChangeMessages pass = inventory.UseItem(id(5));
        after = items(inventory);
        fresh = created(before, after);
        std::map<uint32_t, int> defs;
        for (const CSOEconItem &item : fresh)
        {
            defs[item.def_index()]++;
        }
        CHECK(!after.contains(id(5)) && defs[5111] == 1 && defs[5116] == 3
                && pass.notification.request() == k_EGCItemCustomizationNotification_ActivateFanToken,
            "Austin 2025 Viewer Pass + tokens -> coin 5111 and 3 souvenir tokens 5116");
        uint64_t token = 0;
        for (const CSOEconItem &item : fresh)
        {
            token = item.def_index() == 5116 ? item.id() : token;
        }
        before = after;
        inventory.UseItem(token);
        fresh = created(before, items(inventory));
        CHECK(fresh.size() == 1 && fresh[0].def_index() >= 5120 && fresh[0].def_index() <= 5126,
            "a souvenir token -> an Austin 2025 souvenir package (%u)", fresh.empty() ? 0 : fresh[0].def_index());

        // the store has the new majors and the terminals, all of them real items
        KeyValueRead priceSheet{ Platform::DataPath("price_sheet.txt").c_str() };
        const KeyValue *entries = nullptr;
        if (const KeyValue *store = priceSheet.Good() ? priceSheet.Root().GetSubkey("store") : nullptr)
        {
            entries = store->GetSubkey("entries");
        }
        bool known = entries != nullptr;
        int found = 0;
        for (const char *name : { "tournament_pass_aus2025", "crate_sticker_pack_bud2025_legends", "crate_bud2025_promo_de_train",
                 "tournament_pass_cologne2026", "crate_community_36", "crate_community_37", "sticker_display_case",
                 "coupon - alleycvt_01", "coupon - alleycvt_01_stattrak", "coupon - vicetone_01", "coupon - vicetone_01_stattrak",
                 "coupon - initiators_musickit_capsule", "coupon - initiators_stattrak_musickit_capsule" })
        {
            const KeyValue *entry = entries ? entries->GetSubkey(name) : nullptr;
            found += entry ? 1 : 0;
            known &= entry && schema.ItemDefIndexByName(entry->GetString("item_link")).has_value();
        }
        CHECK(known && found == 13, "price sheet sells the 2025/2026 majors, terminals, the slab and the new music kits, every link is a real item (%d/13)", found);

        // a user who has never replaced their price_sheet.txt still gets the new kits: the GC adds
        // the missing coupons from the game's own item schema when it sends the store its price list
        std::string sheetText;
        if (FILE *f = Platform::OpenFile(Platform::DataPath("price_sheet.txt"), "rb"))
        {
            char buffer[65536];
            size_t got;
            while ((got = fread(buffer, 1, sizeof(buffer), f)) > 0)
            {
                sheetText.append(buffer, got);
            }
            fclose(f);
        }
        KeyValueRead sheet{ Platform::DataPath("price_sheet.txt").c_str() };
        bool unchanged = sheet.Good() && PriceSheetWithMusicKits(sheetText, sheet) == sheetText;
        size_t at = sheetText.find("\"coupon - alleycvt_01\"");
        size_t brace = at == std::string::npos ? std::string::npos : sheetText.find('{', at);
        size_t end = std::string::npos;
        if (brace != std::string::npos)
        {
            int depth = 0;
            bool quoted = false, escaped = false;
            for (size_t i = brace; i < sheetText.size(); i++)
            {
                char c = sheetText[i];
                if (quoted)
                {
                    if (escaped)
                    {
                        escaped = false;
                    }
                    else if (c == '\\')
                    {
                        escaped = true;
                    }
                    else if (c == '"')
                    {
                        quoted = false;
                    }
                }
                else if (c == '"')
                {
                    quoted = true;
                }
                else if (c == '{')
                {
                    depth++;
                }
                else if (c == '}' && --depth == 0)
                {
                    end = i + 1;
                    break;
                }
            }
        }
        bool merged = false;
        if (end != std::string::npos)
        {
            std::string old = sheetText.substr(0, at) + sheetText.substr(end);
            // the store lists items from store_banner_layout, not from entries: remove that too
            size_t bannerAt = old.find("\"7053\"");
            size_t bannerBrace = bannerAt == std::string::npos ? std::string::npos : old.find('{', bannerAt);
            size_t bannerEnd = std::string::npos;
            if (bannerBrace != std::string::npos)
            {
                int depth = 0;
                bool quoted = false, escaped = false;
                for (size_t i = bannerBrace; i < old.size(); i++)
                {
                    char c = old[i];
                    if (quoted)
                    {
                        if (escaped)
                        {
                            escaped = false;
                        }
                        else if (c == '\\')
                        {
                            escaped = true;
                        }
                        else if (c == '"')
                        {
                            quoted = false;
                        }
                    }
                    else if (c == '"')
                    {
                        quoted = true;
                    }
                    else if (c == '{')
                    {
                        depth++;
                    }
                    else if (c == '}' && --depth == 0)
                    {
                        bannerEnd = i + 1;
                        break;
                    }
                }
            }
            if (bannerEnd != std::string::npos)
            {
                old = old.substr(0, bannerAt) + old.substr(bannerEnd);
            }
            KeyValueRead oldSheet;
            oldSheet.MergeToFromBuffer("old price sheet", old.data(), old.size());
            std::string fixed = PriceSheetWithMusicKits(old, oldSheet);
            KeyValueRead fixedSheet;
            fixedSheet.MergeToFromBuffer("fixed price sheet", fixed.data(), fixed.size());
            const KeyValue *fixedStore = fixedSheet.Root().GetSubkey("store");
            const KeyValue *fixedEntries = fixedStore ? fixedStore->GetSubkey("entries") : nullptr;
            const KeyValue *fixedBanner = fixedStore ? fixedStore->GetSubkey("store_banner_layout") : nullptr;
            merged = bannerAt != std::string::npos && fixed != old && fixedEntries && fixedBanner
                && fixedEntries->GetSubkey("coupon - alleycvt_01") && fixedEntries->GetSubkey("coupon - alleycvt_01_stattrak")
                && fixedEntries->GetSubkey("coupon - vicetone_01") && fixedBanner->GetSubkey("7053");
        }
        CHECK(unchanged && merged, "the old store price sheet is topped up with the missing music kit coupons and banners at runtime");
    }

    printf("[storage unit activation]\n");
    {
        // 1 a new Storage Unit straight from the store, no name yet
        {
            FILE *f = Platform::OpenFile(Platform::DataPath("inventory.txt").c_str(), "wb");
            fprintf(f, "\"items\"\n{\n\t\"1\"\n\t{\n\t\t\"inventory\"\t\t\"1\"\n\t\t\"def_index\"\t\t\"1201\"\n\t\t\"level\"\t\t\"1\"\n"
                       "\t\t\"quality\"\t\t\"4\"\n\t\t\"flags\"\t\t\"0\"\n\t\t\"origin\"\t\t\"2\"\n\t\t\"in_use\"\t\t\"0\"\n"
                       "\t\t\"rarity\"\t\t\"1\"\n\t\t\"attributes\"\n\t\t{\n\t\t}\n\t}\n}\n");
            fclose(f);
        }

        constexpr uint64_t SteamId = 76561197960287930ull;
        uint64_t casketId = ComposeItemId(static_cast<uint32_t>(SteamId), 1);
        Inventory inventory{ SteamId };

        // the client names a storage unit with a faux Name Tag (def 1200) as the tool
        constexpr uint64_t FauxNameTag = ItemIdDefaultItemMask | 1200;
        InventoryChangeMessages named = inventory.NameItem(FauxNameTag, casketId, "my skins");

        CMsgSOCacheSubscribed cache;
        inventory.BuildCacheSubscription(cache, 1, false);
        bool hasName = false, hasCount = false, hasDate = false;
        int count = 0;
        for (const auto &object : cache.objects())
        {
            for (const std::string &data : object.object_data())
            {
                CSOEconItem item;
                if (object.type_id() != SOTypeItem || !item.ParseFromString(data))
                {
                    continue;
                }
                count++;
                for (const CSOEconItemAttribute &a : item.attribute())
                {
                    hasName |= a.def_index() == FromEnum(AttributeDefIndex::CustomName) && a.value_bytes().find("my skins") != std::string::npos;
                    hasCount |= a.def_index() == FromEnum(AttributeDefIndex::CasketItemsCount);
                    hasDate |= a.def_index() == FromEnum(AttributeDefIndex::CasketModificationDate);
                }
            }
        }
        CHECK(hasName && hasCount && hasDate && count == 1
                && named.notification.request() == k_EGCItemCustomizationNotification_NameItem
                && named.notification.item_id_size() == 1 && named.notification.item_id(0) == casketId,
            "a new storage unit named with the faux Name Tag gets its name, item count and date, the client is notified");
    }

    printf("[old normal quality skins]\n");
    {
        // 1 AK-47 with a paint and normal quality (older builds, csgo_gc), 2 a stock AK-47, 3 a knife
        {
            FILE *f = Platform::OpenFile(Platform::DataPath("inventory.txt").c_str(), "wb");
            auto item = [&](int id, int def, int quality, int rarity, const char *attributes) {
                fprintf(f, "\t\"%d\"\n\t{\n\t\t\"inventory\"\t\t\"%d\"\n\t\t\"def_index\"\t\t\"%d\"\n\t\t\"level\"\t\t\"1\"\n"
                           "\t\t\"quality\"\t\t\"%d\"\n\t\t\"flags\"\t\t\"0\"\n\t\t\"origin\"\t\t\"8\"\n\t\t\"in_use\"\t\t\"0\"\n"
                           "\t\t\"rarity\"\t\t\"%d\"\n\t\t\"attributes\"\n\t\t{\n%s\t\t}\n\t}\n",
                    id, id, def, quality, rarity, attributes);
            };
            fprintf(f, "\"items\"\n{\n");
            item(1, 7, 0, 3, "\t\t\t\"6\"\t\t\"44\"\n\t\t\t\"8\"\t\t\"0.2\"\n");
            item(2, 7, 0, 1, "");
            item(3, 507, 0, 6, "\t\t\t\"6\"\t\t\"38\"\n");
            fprintf(f, "}\n");
            fclose(f);
        }

        constexpr uint64_t SteamId = 76561197960287930ull;
        Inventory inventory{ SteamId };
        CMsgSOCacheSubscribed cache;
        inventory.BuildCacheSubscription(cache, 1, false);
        std::map<uint32_t, uint32_t> quality; // low id -> quality
        for (const auto &object : cache.objects())
        {
            for (const std::string &data : object.object_data())
            {
                CSOEconItem item;
                if (object.type_id() == SOTypeItem && item.ParseFromString(data))
                {
                    quality[static_cast<uint32_t>(item.id())] = item.quality();
                }
            }
        }
        CHECK(quality[1] == FromEnum(Quality::Unique) && quality[2] == FromEnum(Quality::Normal) && quality[3] == FromEnum(Quality::Normal),
            "on load a painted gun of normal quality becomes unique (trade up), a stock gun and a knife stay (%u %u %u)",
            quality[1], quality[2], quality[3]);
    }

    printf("[match xp]\n");
    {
        // one rich presence batch, in the order client.dll sends it
        auto batch = [](MatchTracker &tracker, uint32_t now, const char *state, const char *mode, const char *map,
                         const char *score, const char *server) {
            std::optional<MatchSummary> ended;
            const std::pair<const char *, const char *> keys[] = {
                { "game:state", state }, { "game:mode", mode }, { "game:map", map }, { "game:score", score }, { "game:server", server }
            };
            for (const auto &[key, value] : keys)
            {
                std::optional<MatchSummary> match = tracker.Update(key, value, now);
                if (match)
                {
                    ended = match;
                }
            }
            return ended;
        };

        {
            // competitive with bots, won 13:7, then back to the main menu
            MatchTracker tracker;
            bool quiet = !batch(tracker, 1000, "game", "competitive", "de_dust2", "", "offline")
                && !batch(tracker, 1600, "game", "competitive", "de_dust2", "[ 5 : 3 ]", "offline")
                && !batch(tracker, 2800, "game", "competitive", "de_dust2", "[ 13 : 7 ]", "offline");
            std::optional<MatchSummary> match = batch(tracker, 2900, "lobby", "", "", "", "");
            CHECK(quiet && match && match->mode == "competitive" && match->map == "de_dust2" && match->server == "offline"
                    && match->roundsWon == 13 && match->roundsLost == 7 && match->seconds == 1900 && MatchBaseXp(*match) == 390
                    && MatchFinished(*match) && !tracker.InMatch(),
                "bot competitive 13:7: the match ends in the lobby, 30 xp per round won = 390");
        }

        {
            // left a bot match at 2:0 after 145 s: not over, no xp (as in CS2)
            MatchTracker tracker;
            batch(tracker, 0, "game", "competitive", "de_nuke", "", "offline");
            batch(tracker, 140, "game", "competitive", "de_nuke", "[ 2 : 0 ]", "offline");
            std::optional<MatchSummary> left = batch(tracker, 145, "lobby", "", "", "", "");
            MatchSummary draw{ "competitive", "de_dust2", "offline", 12, 12, 2400 };
            MatchSummary casualWon{ "casual", "de_dust2", "offline", 8, 3, 1200 };
            MatchSummary casualLeft{ "casual", "de_dust2", "offline", 5, 3, 900 };
            MatchSummary dmFull{ "deathmatch", "de_dust2", "offline", 0, 0, 610 };
            MatchSummary dmLeft{ "deathmatch", "de_dust2", "offline", 0, 0, 300 };
            MatchSummary armsRace{ "gungameprogressive", "ar_shoots", "offline", 0, 0, 400 };
            CHECK(left && left->roundsWon == 2 && !MatchFinished(*left) && MatchFinished(draw) && MatchFinished(casualWon)
                    && !MatchFinished(casualLeft) && MatchFinished(dmFull) && !MatchFinished(dmLeft) && !MatchFinished(armsRace),
                "only finished matches pay: 2:0 left early no, 12:12 draw yes, casual 8:3 yes 5:3 no, deathmatch 10 min yes 5 no");
        }

        {
            // a community casual server changes the map: that match is over, the next one starts
            MatchTracker tracker;
            batch(tracker, 0, "game", "casual", "de_mirage", "", "community");
            batch(tracker, 600, "game", "casual", "de_mirage", "[ 4 : 2 ]", "community");
            std::optional<MatchSummary> mirage = batch(tracker, 900, "game", "casual", "de_inferno", "", "community");
            std::optional<MatchSummary> inferno = tracker.End(930);
            CHECK(mirage && mirage->map == "de_mirage" && mirage->roundsWon == 4 && mirage->seconds == 900
                    && MatchBaseXp(*mirage) == 150 && MatchFinished(*mirage) && !inferno,
                "community casual: the map change ends the match (15 min = 150 xp), 30 s on the next map count for nothing");
        }

        {
            // the score starts over on the same map (a new match), a demo, deathmatch and wingman rates
            MatchTracker tracker;
            batch(tracker, 0, "game", "scrimcomp2v2", "de_vertigo", "[ 9 : 4 ]", "offline");
            std::optional<MatchSummary> restarted = batch(tracker, 1200, "game", "scrimcomp2v2", "de_vertigo", "", "offline");
            MatchTracker demo;
            batch(demo, 0, "game", "competitive", "de_nuke", "[ 13 : 0 ]", "watch");
            MatchSummary deathmatch{ "deathmatch", "de_dust2", "offline", 0, 0, 600 };
            MatchSummary longCasual{ "casual", "de_dust2", "offline", 8, 7, 3600 };
            CHECK(restarted && restarted->roundsWon == 9 && MatchBaseXp(*restarted) == 135 && MatchFinished(*restarted) && tracker.InMatch()
                    && !demo.End(3000) && MatchBaseXp(deathmatch) == 150 && MatchBaseXp(longCasual) == 350,
                "wingman 9:4 = 135 xp when the score starts over; demos give nothing; deathmatch 10 min = 150, casual tops at 350");
        }

        {
            FILE *f = Platform::OpenFile(Platform::DataPath("inventory.txt").c_str(), "wb");
            fprintf(f, "\"items\"\n{\n}\n\"account\"\n{\n\t\"player_level\"\t\t\"3\"\n\t\"player_xp\"\t\t\"0\"\n}\n");
            fclose(f);
        }

        constexpr uint64_t SteamId = 76561197960287930ull;
        {
            Inventory inventory{ SteamId };
            InventoryChangeMessages first = inventory.AddMatchXp(390, "test");
            bool firstOk = inventory.WeeklyXpEarned() == 1560 && first.levelChanged && inventory.PlayerXp() == 1560;
            inventory.AddMatchXp(1000, "test"); // 735 at x4 fills 4500, the other 265 at x2
            bool secondOk = inventory.WeeklyXpEarned() == 5030 && inventory.PlayerLevel() == 4;
            inventory.AddMatchXp(100000, "test"); // x2 to 7500, x1 to 11167, the rest at x0.175
            CHECK(firstOk && secondOk && inventory.WeeklyXpEarned() == 27809,
                "weekly bonus: 390 -> 1560 (x4), 1000 -> 3470 (x4 then x2), past 11167 only x0.175 (%u this week)",
                inventory.WeeklyXpEarned());
        }
        {
            Inventory reloaded{ SteamId };
            CHECK(reloaded.WeeklyXpEarned() == 27809, "the week's match xp is kept in inventory.txt");
        }
    }

    printf("[CSForge: merge]\n");
    {
        auto parseFile = [](const std::string &name, std::string_view text) {
            std::string path = Platform::DataPath(name);
            FILE *f = Platform::OpenFile(path, "wb");
            fwrite(text.data(), 1, text.size(), f);
            fclose(f);
            return std::make_unique<KeyValueRead>(path.c_str());
        };

        using ModLoader::MergeMode;
        ModLoader::MergeReport report;
        std::string error;

        std::string base = "\"r\"\n{\n\t\"a\"\n\t{\n\t\t\"1\" \"x\" // comment {\n\t}\n\t\"b\" \"v\"\n\t\"a\"\n\t{\n\t\t\"9\" \"second block\"\n\t}\n}\n";
        bool merged = ModLoader::MergeSections(base, "\"r\" { \"A\" { \"2\" \"y\" \"9\" \"dup\" \"1\" \"dup\" } \"c\" { \"3\" \"z\" } }", MergeMode::SkipExisting, report, error);
        auto smallKv = parseFile("merge_small.txt", base);
        const KeyValue *root = smallKv->Good() ? smallKv->Root().GetSubkey("r") : nullptr;
        const KeyValue *a = root ? root->GetSubkey("a") : nullptr;
        const KeyValue *c = root ? root->GetSubkey("c") : nullptr;
        CHECK(merged && a && a->GetString("1") == "x" && a->GetString("2") == "y" && c && c->GetString("3") == "z"
                && report.added == 2 && report.skipped.size() == 2 && base.find("dup") == std::string::npos,
            "merge: new keys appended (case insensitive), keys of any same-named block skipped (%zu added, %zu skipped) %s",
            report.added, report.skipped.size(), error.c_str());

        std::string tokens = "\"lang\" { \"Tokens\" { \"Old\" \"old text\" \"Keep\" \"keep\" } }";
        report = {};
        merged = ModLoader::MergeSections(tokens, "\"lang\" { \"Tokens\" { \"old\" \"new text\" \"New\" \"added\" } }", MergeMode::OverrideExisting, report, error);
        CHECK(merged && tokens.find("\"Old\" \"new text\"") != std::string::npos && tokens.find("old text") == std::string::npos
                && tokens.find("\"New\" \"added\"") != std::string::npos && tokens.find("\"Keep\" \"keep\"") != std::string::npos,
            "merge: localization overrides existing tokens in place, adds new ones (%zu overridden) %s", report.overridden.size(), error.c_str());

        std::vector<char> data;
        bool read = VpkReadFile(Platform::GamePath("pak01_dir.vpk"), "scripts/items/items_game.txt", data);
        std::string itemsGame{ data.begin(), data.end() };
        size_t before = itemsGame.size();
        report = {};
        bool itemsMerged = read && ModLoader::MergeSections(itemsGame,
            "// comment with \"quotes\" and { braces\n\"items_game\"\n{\n\t\"paint_kits\"\n\t{\n"
            "\t\t\"20001\" { \"name\" \"cs2gc_test\" }\n\t\t\"44\" { \"name\" \"overwrite_attempt\" }\n\t}\n}\n",
            MergeMode::SkipExisting, report, error);
        auto parsed = parseFile("merge_items_game.txt", itemsGame);
        const KeyValue *game = parsed->Good() ? parsed->Root().GetSubkey("items_game") : nullptr;
        const KeyValue *paintKits = game ? game->GetSubkey("paint_kits") : nullptr;
        const KeyValue *kit = paintKits ? paintKits->GetSubkey("20001") : nullptr;
        const KeyValue *oiled = paintKits ? paintKits->GetSubkey("44") : nullptr;
        CHECK(itemsMerged && kit && kit->GetString("name") == "cs2gc_test" && oiled && oiled->GetString("name") == "aq_oiled"
                && report.skipped.size() == 1 && itemsGame.find("overwrite_attempt") == std::string::npos,
            "items_game.txt: new paint kit added, existing kit 44 not touched (+%zu bytes) %s", itemsGame.size() - before, error.c_str());

        // the client takes the first paint kit ("0", name "default") as the template for the rest
        // and crashes if a custom one comes before it
        size_t kitsAt = itemsGame.find("\"paint_kits\"");
        size_t defaultAt = itemsGame.find("\"default\"", kitsAt);
        size_t customAt = itemsGame.find("\"cs2gc_test\"", kitsAt);
        CHECK(kitsAt != std::string::npos && defaultAt < customAt && customAt != std::string::npos,
            "custom paint kit goes after paint kit 0 (default at %zu, custom at %zu)", defaultAt, customAt);
    }

    printf("[CSForge: build]\n");
    {
        // three mods: low (priority 0), high (priority 10), off (disabled)
        auto write = [](const std::string &name, std::string_view text) {
            std::string path = Platform::DataPath(name);
            std::filesystem::create_directories(std::filesystem::path{ path }.parent_path());
            FILE *f = Platform::OpenFile(path, "wb");
            fwrite(text.data(), 1, text.size(), f);
            fclose(f);
        };

        std::error_code ec;
        std::filesystem::remove_all(std::filesystem::path{ Platform::DataPath("mods") }, ec);

        write("mods\\low\\mod.txt", "\"mod\" { \"name\" \"Low\" \"priority\" \"0\" }");
        write("mods\\low\\files\\sounds\\cs2gc_test\\Shared.txt", "low");
        write("mods\\low\\files\\sounds\\cs2gc_test\\only_low.txt", std::string(70000, 'L'));
        write("mods\\low\\items_game.txt", "\"items_game\" { \"paint_kits\" { \"20001\" { \"name\" \"low_kit\" } } \"paint_kits_rarity\" { \"low_kit\" \"ancient\" } }");
        write("mods\\low\\localization.txt", "\"lang\" { \"Tokens\" { \"PaintKit_aq_oiled_Tag\" \"Low override\" \"cs2gc_mod_token\" \"cs2gc low marker\" } }");

        write("mods\\high\\mod.txt", "\"mod\" { \"name\" \"High\" \"priority\" \"10\" \"version\" \"1.2\" }");
        write("mods\\high\\files\\sounds\\cs2gc_test\\shared.txt", "high");
        write("mods\\high\\items_game.txt", "\"items_game\" { \"paint_kits\" { \"20001\" { \"name\" \"high_dup\" } \"20002\" { \"name\" \"high_kit\" } } }");
        write("mods\\high\\localization_russian.txt", "\"lang\" { \"Tokens\" { \"cs2gc_mod_token\" \"cs2gc high marker\" } }");

        write("mods\\off\\mod.txt", "\"mod\" { \"name\" \"Off\" \"enabled\" \"0\" \"priority\" \"99\" }");
        write("mods\\off\\files\\sounds\\cs2gc_test\\shared.txt", "off");

        std::vector<ModLoader::ModInfo> mods = ModLoader::ListMods();
        CHECK(mods.size() == 3 && mods[0].folder == "low" && mods[1].folder == "high" && mods[2].folder == "off" && !mods[2].enabled
                && mods[1].version == "1.2",
            "3 mods listed in load order low, high, off (disabled)");

        bool built = ModLoader::Build();
        const std::string &vpk = ModLoader::BuiltVpkPath();

        std::vector<char> shared, onlyLow, items, russian, english;
        VpkReadFile(vpk, "sounds/cs2gc_test/shared.txt", shared);
        VpkReadFile(vpk, "sounds/cs2gc_test/only_low.txt", onlyLow);
        VpkReadFile(vpk, "scripts/items/items_game.txt", items);
        VpkReadFile(vpk, "resource/csgo_russian.txt", russian);
        VpkReadFile(vpk, "resource/csgo_english.txt", english);

        std::string_view itemsText{ items.data(), items.size() };
        std::string_view russianText{ russian.data(), russian.size() };
        std::string_view englishText{ english.data(), english.size() };

        CHECK(built && std::string_view(shared.data(), shared.size()) == "high" && onlyLow.size() == 70000,
            "files: the higher priority mod wins a shared path (case insensitive), the disabled one is ignored");
        CHECK(itemsText.find("\"low_kit\"") != std::string_view::npos && itemsText.find("\"high_kit\"") != std::string_view::npos
                && itemsText.find("high_dup") == std::string_view::npos,
            "items_game.txt: both mods' kits merged, the second 20001 skipped");
        CHECK(russianText.find("\"cs2gc high marker\"") != std::string_view::npos && russianText.find("Low override") != std::string_view::npos
                && englishText.find("\"cs2gc low marker\"") != std::string_view::npos && englishText.find("cs2gc high marker") == std::string_view::npos,
            "localization: low's tokens in every language, high's localization_russian.txt on top of russian only (%d%d%d%d, %zu/%zu bytes)",
            russianText.find("\"cs2gc high marker\"") != std::string_view::npos, russianText.find("Low override") != std::string_view::npos,
            englishText.find("\"cs2gc low marker\"") != std::string_view::npos, englishText.find("cs2gc high marker") == std::string_view::npos,
            russianText.size(), englishText.size());

        // the gc's item schema reads the same items_game.txt as the client
        ItemSchema modSchema;
        ItemDesc desc{};
        CHECK(modSchema.GetItemDesc(ToEnum<ItemDefIndex>(7u), ItemOriginBaseItem, UnacknowledgedInvalid, desc),
            "gc item schema loads from the mods vpk");

        // the inventory editor's Mods tab
        auto status = [](const std::vector<ModLoader::ModStatus> &statuses, std::string_view folder) {
            auto it = std::find_if(statuses.begin(), statuses.end(), [&](const ModLoader::ModStatus &s) { return s.info.folder == folder; });
            return it != statuses.end() ? *it : ModLoader::ModStatus{};
        };
        std::vector<ModLoader::ModStatus> statuses = ModLoader::ModStatuses();
        ModLoader::ModStatus low = status(statuses, "low");
        CHECK(statuses.size() == 3 && low.files == 2 && low.items && low.localization && low.lostFiles == 1
                && low.lost.size() == 1 && low.lost[0].second == "high" && !low.changed && !status(statuses, "high").changed,
            "Mods tab: files, items/texts, low's shared.vsnd_c lost to high, nothing changed since the build");

        // items_game_override.txt: a deep merge into what's there
        {
            std::string deep = "\"r\" { \"a\" { \"x\" { \"k\" \"1\" \"m\" \"2\" } } \"a\" { \"y\" { \"k\" \"3\" } } \"s\" \"t\" }";
            ModLoader::MergeReport deepReport;
            std::string deepError;
            bool deepMerged = ModLoader::MergeSections(deep,
                "\"r\" { \"a\" { \"y\" { \"k\" \"9\" \"n\" \"new\" } \"z\" { \"q\" \"1\" } \"x\" \"str\" } \"b\" { \"c\" \"d\" } }",
                ModLoader::MergeMode::DeepOverride, deepReport, deepError);
            KeyValueStorage deepStorage;
            KeyValueRead deepRead{ [&] {
                std::string path = Platform::DataPath("selftest_deep.txt");
                FILE *f = Platform::OpenFile(path, "wb");
                fwrite(deep.data(), 1, deep.size(), f);
                fclose(f);
                return path;
            }().c_str() };
            const KeyValue *r = deepRead.Root().GetSubkey("r");
            const KeyValue *a = r ? r->GetSubkey("a") : nullptr;
            const KeyValue *y = a ? a->GetSubkey("y") : nullptr;
            const KeyValue *x = a ? a->GetSubkey("x") : nullptr;
            CHECK(deepMerged && y && y->GetString("k") == "9" && y->GetString("n") == "new" && a->GetSubkey("z") && x && x->GetString("m") == "2"
                    && r->GetSubkey("b") && r->GetString("s") == "t" && deepReport.overridden.size() == 1 && deepReport.skipped.size() == 1
                    && deepReport.added == 3,
                "items_game_override.txt: a text replaced at depth, a key and a block added, a block in place of a text skipped, a new section (%s)",
                deepMerged ? "merged" : deepError.c_str());
            Platform::RemoveFile(Platform::DataPath("selftest_deep.txt"));
        }

        // the game's language gets the mods' texts even when the config doesn't list it
        {
            std::string language = Platform::GameLanguage();
            const auto &languages = GetConfig().m_modLanguages;
            CHECK(!language.empty() && std::find(languages.begin(), languages.end(), language) != languages.end(),
                "the game's language is '%s' (Steam's appmanifest_730.acf), the mods' texts go into it", language.c_str());
        }

        // a *_c that isn't a compiled game file stays out of the vpk
        {
            write("mods\\junk\\files\\sounds\\cs2gc_test\\junk.vsnd_c", "not a resource at all");
            std::string resource(48, '\0');
            uint32_t header[] = { 48, 12 | (1u << 16), 8, 1 };
            memcpy(resource.data(), header, sizeof(header));
            memcpy(resource.data() + 16, "DATA", 4);
            uint32_t block[] = { 8, 20 };
            memcpy(resource.data() + 20, block, sizeof(block));
            write("mods\\junk\\files\\sounds\\cs2gc_test\\good.vsnd_c", resource);
            ModLoader::Build();
            std::vector<char> junk, good;
            bool junkIn = VpkReadFile(ModLoader::BuiltVpkPath(), "sounds/cs2gc_test/junk.vsnd_c", junk);
            bool goodIn = VpkReadFile(ModLoader::BuiltVpkPath(), "sounds/cs2gc_test/good.vsnd_c", good);
            ModLoader::ModStatus junkMod = status(ModLoader::ModStatuses(), "junk");
            CHECK(!junkIn && goodIn && junkMod.problems.size() == 1 && junkMod.problems[0].error,
                "a .vsnd_c that is text is left out with an error, a well formed one goes in (%s)",
                junkMod.problems.empty() ? "no problem" : junkMod.problems[0].text.c_str());
            std::error_code junkEc;
            std::filesystem::remove_all(std::filesystem::path{ Platform::DataPath("mods\\junk") }, junkEc);
        }

        // panorama.txt: code into a game script before an anchor
        {
            write("mods\\ui\\mod.txt", "\"mod\" { \"name\" \"UI\" }");
            write("mods\\ui\\panorama.txt", "\"panorama\" { \"1\" { \"file\" \"panorama/scripts/mainmenu.vts_c\" \"anchor\" \"anchor.js\" \"code\" \"code.js\" }"
                                             " \"2\" { \"file\" \"panorama/scripts/mainmenu.vts_c\" \"anchor\" \"missing.js\" \"code\" \"code.js\" }"
                                             " \"3\" { \"file\" \"panorama/scripts/mainmenu.vts_c\" \"anchor\" \"..\\\\low\\\\mod.txt\" \"code\" \"code.js\" } }");
            write("mods\\ui\\anchor.js", "var MainMenu;\n");
            write("mods\\ui\\code.js", "/* cs2gc mod patch */\n@csforge:bridge_js@\n");
            ModLoader::Build();
            std::vector<char> menu;
            VpkReadFile(ModLoader::BuiltVpkPath(), "panorama/scripts/mainmenu.vts_c", menu);
            std::string_view menuText{ menu.data(), menu.size() };
            size_t patchAt = menuText.find("/* cs2gc mod patch */\nvar CsforgeBridge =");
            size_t bridgeAt = menuText.find("var CsforgeBridge =");
            ModLoader::ModStatus ui = status(ModLoader::ModStatuses(), "ui");
            CHECK(patchAt != std::string_view::npos && bridgeAt != std::string_view::npos
                    && menuText.find("InventoryAPI.SetItemAttributeValueAsync") != std::string_view::npos
                    && menuText.find("@csforge:") == std::string_view::npos
                    && ui.problems.size() == 2 && ui.problems[0].error,
                "panorama.txt: the code is in mainmenu.vts_c in front of its anchor, @csforge:bridge_js@ inserts the bridge helper, a missing file and a path out of the mod are errors (%zu problems, bridge at %zu)",
                ui.problems.size(), bridgeAt);
            std::error_code uiEc;
            std::filesystem::remove_all(std::filesystem::path{ Platform::DataPath("mods\\ui") }, uiEc);
        }

        // what went wrong for a mod is on the tab too, not only in gc_log.txt
        ModLoader::ModStatus high = status(statuses, "high");
        CHECK(low.problems.empty() && high.problems.size() == 1 && !high.problems[0].error
                && high.problems[0].text.find("paint_kits/20001") != std::string::npos
                && high.problems[0].text.find("the mod low") != std::string::npos,
            "Mods tab: high's duplicate kit is its problem, naming who has the id (%s)",
            high.problems.empty() ? "none" : high.problems[0].text.c_str());

        write("mods\\broken\\mod.txt", "\"mod\" { \"name\" \"Broken\" }");
        write("mods\\broken\\items_game.txt", "\"items_game\" { \"paint_kits\" { \"20003\" { \"name\" \"never_closed\" }");
        write("mods\\broken\\localization.txt", "\"lang\" { \"Tokens\" { \"PaintKit_aq_oiled_Tag\" { \"a block\" \"where a text is\" } \"1\" { } } }");
        ModLoader::Build();
        ModLoader::ModStatus broken = status(ModLoader::ModStatuses(), "broken");
        size_t brokenErrors = 0, brokenWarnings = 0;
        for (const ModLoader::ModProblem &problem : broken.problems)
        {
            (problem.error ? brokenErrors : brokenWarnings)++;
        }
        CHECK(brokenErrors >= 1 && brokenWarnings >= 1 && status(ModLoader::ModStatuses(), "high").problems.size() == 1,
            "Mods tab: a mod with a broken items_game.txt and localization.txt gets %zu errors and %zu warnings, the others keep theirs",
            brokenErrors, brokenWarnings);
        for (const ModLoader::ModProblem &problem : broken.problems)
        {
            printf("       %s: %s\n", problem.error ? "error" : "warning", problem.text.c_str());
        }
        std::error_code brokenEc;
        std::filesystem::remove_all(std::filesystem::path{ Platform::DataPath("mods\\broken") }, brokenEc);
        ModLoader::Build();

        write("mods\\low\\mod.txt", "// keep me\n\"mod\"\n{\n\t\"name\"\t\"Low\"\n\t\"priority\"\t\"0\"\n}\n");
        std::string error;
        bool saved = ModLoader::SetModState("low", false, 7, error);
        std::string lowText;
        {
            FILE *f = Platform::OpenFile(Platform::DataPath("mods\\low\\mod.txt"), "rb");
            char buffer[512]{};
            lowText.assign(buffer, f ? fread(buffer, 1, sizeof(buffer), f) : 0);
            if (f)
            {
                fclose(f);
            }
        }
        statuses = ModLoader::ModStatuses();
        CHECK(saved && lowText.starts_with("// keep me") && lowText.find("\"priority\"\t\"7\"") != std::string::npos
                && lowText.find("\"enabled\"\t\"0\"") != std::string::npos && status(statuses, "low").changed
                && !status(statuses, "low").info.enabled && status(statuses, "high").lostFiles == 0,
            "Mods tab: low switched off with priority 7 in mod.txt (comment kept), marked changed");
        CHECK(!ModLoader::SetModState("..\\..\\evil", true, 0, error) && !ModLoader::SetModState("_build", true, 0, error),
            "Mods tab: only real mod folders can be written (%s)", error.c_str());

        // installing from the Mods tab: the page sends the archive's files in pieces
        {
            std::string summary, installError;
            bool begun = ModLoader::InstallBegin("New mod-1.0", installError);
            bool wrote = begun && ModLoader::InstallWrite("mod.txt", true, "\"mod\" { \"name\" \"New\" }", 22, installError)
                && ModLoader::InstallWrite("files/sounds/t/a.vsnd_c", true, "abc", 3, installError)
                && ModLoader::InstallWrite("files/sounds/t/a.vsnd_c", false, "def", 3, installError);
            bool installed = wrote && ModLoader::InstallEnd(true, summary, installError);
            std::string piece;
            {
                FILE *f = Platform::OpenFile(Platform::DataPath("mods\\New mod-1.0\\files\\sounds\\t\\a.vsnd_c"), "rb");
                char buffer[16]{};
                if (f)
                {
                    piece.assign(buffer, fread(buffer, 1, sizeof(buffer), f));
                    fclose(f);
                }
            }
            std::vector<ModLoader::ModInfo> listed = ModLoader::ListMods();
            CHECK(installed && piece == "abcdef" && std::any_of(listed.begin(), listed.end(), [](const ModLoader::ModInfo &m) { return m.folder == "New mod-1.0" && m.name == "New"; })
                    && !std::filesystem::exists(std::filesystem::path{ Platform::DataPath("mods\\_install") }),
                "install: the pieces make the files, the mod is listed, nothing left in _install (%s)", installed ? summary.c_str() : installError.c_str());

            // replacing it: the old one goes to the trash
            ModLoader::InstallBegin("New mod-1.0", installError);
            ModLoader::InstallWrite("mod.txt", true, "\"mod\" { \"name\" \"Newer\" }", 24, installError);
            bool replaced = ModLoader::InstallEnd(true, summary, installError);
            CHECK(replaced && std::filesystem::exists(std::filesystem::path{ Platform::DataPath("mods\\_trash\\New mod-1.0\\files") })
                    && !std::filesystem::exists(std::filesystem::path{ Platform::DataPath("mods\\New mod-1.0\\files") }),
                "install over a mod of the same name: the old one is in mods\\_trash");

            const char *badPaths[] = { "../evil.txt", "files/../../evil.txt", "C:/evil.txt", "files/a:stream", "files\\a.txt", "/abs.txt", "files//a", "files/aux. " };
            int refused = 0;
            ModLoader::InstallBegin("pathtest", installError);
            for (const char *bad : badPaths)
            {
                refused += ModLoader::InstallWrite(bad, true, "x", 1, installError) ? 0 : 1;
            }
            ModLoader::InstallEnd(false, summary, installError);
            const char *badFolders[] = { "..", "_build", ".hidden", "a/b", "a\\b", "", "c:", "end." };
            int refusedFolders = 0;
            for (const char *bad : badFolders)
            {
                refusedFolders += ModLoader::InstallBegin(bad, installError) ? 0 : 1;
            }
            ModLoader::InstallEnd(false, summary, installError);
            CHECK(refused == static_cast<int>(std::size(badPaths)) && refusedFolders == static_cast<int>(std::size(badFolders))
                    && !std::filesystem::exists(std::filesystem::path{ Platform::DataPath("mods\\pathtest") })
                    && !std::filesystem::exists(std::filesystem::path{ Platform::DataPath("evil.txt") }),
                "install: %d of %zu bad paths and %d of %zu bad folder names refused, a stopped install leaves nothing",
                refused, std::size(badPaths), refusedFolders, std::size(badFolders));

            bool deleted = ModLoader::DeleteMod("New mod-1.0", installError);
            CHECK(deleted && !std::filesystem::exists(std::filesystem::path{ Platform::DataPath("mods\\New mod-1.0") })
                    && std::filesystem::exists(std::filesystem::path{ Platform::DataPath("mods\\_trash\\New mod-1.0\\mod.txt") })
                    && !ModLoader::DeleteMod("_trash", installError) && !ModLoader::DeleteMod("..", installError),
                "delete: the mod goes to mods\\_trash, only mod folders can be deleted");
        }

        std::filesystem::remove_all(std::filesystem::path{ Platform::DataPath("mods") }, ec);
    }

    printf("[CSForge: manifest and dependencies]\n");
    {
        using ModLoader::ModInfo;
        using ModLoader::ModStatus;
        using ModLoader::ModProblem;

        auto write = [](const std::string &name, std::string_view text) {
            std::string path = Platform::DataPath(name);
            std::filesystem::create_directories(std::filesystem::path{ path }.parent_path());
            FILE *f = Platform::OpenFile(path, "wb");
            if (f)
            {
                fwrite(text.data(), 1, text.size(), f);
                fclose(f);
            }
        };
        auto readText = [](const std::string &name) {
            std::string out;
            if (FILE *f = Platform::OpenFile(Platform::DataPath(name), "rb"))
            {
                char buffer[4096];
                size_t n;
                while ((n = fread(buffer, 1, sizeof(buffer), f)) > 0)
                {
                    out.append(buffer, n);
                }
                fclose(f);
            }
            return out;
        };
        const std::filesystem::path modsRoot{ Platform::DataPath("mods") };
        auto reset = [&]() {
            std::error_code ec;
            std::filesystem::remove_all(modsRoot, ec);
        };
        auto find = [](const std::vector<ModInfo> &mods, std::string_view folder) -> const ModInfo * {
            for (const ModInfo &mod : mods)
            {
                if (mod.folder == folder)
                {
                    return &mod;
                }
            }
            return nullptr;
        };
        auto position = [](const std::vector<ModInfo> &mods, std::string_view folder) {
            for (size_t i = 0; i < mods.size(); i++)
            {
                if (mods[i].folder == folder)
                {
                    return i;
                }
            }
            return static_cast<size_t>(-1);
        };
        auto statusOf = [](const std::vector<ModStatus> &statuses, std::string_view folder) {
            for (const ModStatus &status : statuses)
            {
                if (status.info.folder == folder)
                {
                    return status;
                }
            }
            return ModStatus{};
        };
        auto hasProblem = [](const ModStatus &status, bool error, std::string_view text) {
            return std::any_of(status.problems.begin(), status.problems.end(), [&](const ModProblem &problem) {
                return problem.error == error && problem.text.find(text) != std::string::npos;
            });
        };
        auto errorCount = [](const ModStatus &status) {
            return std::count_if(status.problems.begin(), status.problems.end(), [](const ModProblem &problem) { return problem.error; });
        };
        auto readVpkText = [](std::string_view path) {
            std::vector<char> data;
            bool found = VpkReadFile(ModLoader::BuiltVpkPath(), path, data);
            return std::pair<bool, std::string>{ found, found ? std::string{ data.begin(), data.end() } : std::string{} };
        };

        reset();
        {
            auto matches = [](std::string_view rangeText, std::string_view versionText) {
                ModLoader::VersionRange range;
                ModLoader::Version version;
                std::string error;
                return ModLoader::ParseVersionRange(rangeText, range, error) && ModLoader::ParseVersion(versionText, version, error)
                    && ModLoader::MatchesVersion(range, version);
            };
            bool ranges = matches("1.0.0", "1.0.0") && !matches("1.0.0", "1.0.1")
                && matches("^1.2.3", "1.9.0") && !matches("^1.2.3", "2.0.0")
                && matches("~1.2.3", "1.2.9") && !matches("~1.2.3", "1.3.0")
                && matches(">=1.0.0 <2.0.0", "1.5.0") && !matches(">=1.0.0 <2.0.0", "2.0.0")
                && matches("1.2", "1.2.7") && !matches("1.2", "1.3.0")
                && matches("1.2.*", "1.2.5") && !matches("1.2.*", "1.3.0")
                && matches("1.0.0 || >=2.0.0", "2.3.0") && !matches("1.0.0 || >=2.0.0", "1.5.0")
                && matches("*", "0.0.1") && matches("", "9.9.9")
                && matches(">=1.42.0", "1.42.0.2") && !matches("<1.42.0", "1.42.0.2")
                && matches("2.0.0-beta.2", "2.0.0-beta.2") && !matches(">=2.0.0", "2.0.0-beta.1")
                && !matches(">=", "1.0.0") && !matches("1.2.3.4.5", "1.0.0");
            CHECK(ranges, "version ranges: exact, partial prefixes, ^ ~ comparators, ||, *, 4-part game versions, pre-release, bad ranges refused");
        }

        // mod.json: fields, depends constrain the order even against priority, unknown fields warn
        reset();
        write("mods\\base\\mod.json", R"({ "id": "base", "name": "Base", "version": "1.2.0", "priority": 50 })");
        write("mods\\base\\files\\sounds\\cs2gc_test\\base.txt", "base");
        write("mods\\addon\\mod.json", R"({
  "name": "Addon",
  "author": "Tester",
  "description": "an addon",
  "version": "1.0.0",
  "priority": -10,
  "depends": ["base >=1.0.0 <2.0.0"],
  "optional_depends": ["extra"],
  "unknown_field": 1
})");
        write("mods\\addon\\files\\sounds\\cs2gc_test\\addon.txt", "addon");
        write("mods\\extra\\mod.txt", "\"mod\" { \"name\" \"Extra\" \"version\" \"2.0\" \"enabled\" \"0\" }");
        std::vector<ModInfo> mods = ModLoader::ListMods();
        const ModInfo *base = find(mods, "base");
        const ModInfo *addon = find(mods, "addon");
        CHECK(mods.size() == 3 && base && addon && position(mods, "base") < position(mods, "addon")
                && base->id == "base" && addon->id == "addon" && addon->name == "Addon" && addon->author == "Tester"
                && addon->description == "an addon" && addon->priority == -10 && !addon->blocked && !addon->infoBroken,
            "mod.json: fields read, the dependency loads base before addon despite addon's lower priority");
        bool built = ModLoader::Build();
        std::vector<ModStatus> statuses = ModLoader::ModStatuses();
        ModStatus addonStatus = statusOf(statuses, "addon");
        auto [addonIn, addonText] = readVpkText("sounds/cs2gc_test/addon.txt");
        CHECK(built && addonIn && addonText == "addon" && addonStatus.problems.size() == 1
                && hasProblem(addonStatus, false, "unknown field \"unknown_field\"") && statusOf(statuses, "base").problems.empty(),
            "manifest: addon loaded, its unknown field is one warning and base has no problems");

        reset();
        write("mods\\fake_api\\mod.json", R"({ "id": "csforge_api" })");
        write("mods\\needs_api\\mod.json", R"({ "id": "needs_api", "depends": ["csforge_api"] })");
        write("mods\\needs_api\\files\\sounds\\cs2gc_test\\needs_api.txt", "needs API");
        write("mods\\api_addon\\mod.json", R"({ "id": "api_addon", "depends": ["needs_api"] })");
        write("mods\\free\\mod.json", R"({ "id": "free" })");
        write("mods\\free\\files\\sounds\\cs2gc_test\\free.txt", "free");
        built = ModLoader::Build();
        statuses = ModLoader::ModStatuses();
        const ModStatus needsApi = statusOf(statuses, "needs_api");
        const ModStatus apiAddon = statusOf(statuses, "api_addon");
        CHECK(built && needsApi.info.blocked && hasProblem(needsApi, true, "requires csforge_api.dll")
                && apiAddon.info.blocked && hasProblem(apiAddon, true, "requires csforge_api.dll")
                && !readVpkText("sounds/cs2gc_test/needs_api.txt").first
                && readVpkText("sounds/cs2gc_test/free.txt").first,
            "depends: csforge_api needs a loaded native provider, and only its dependents are blocked");

        // a disabled dependency blocks only its dependents; other mods still load
        reset();
        write("mods\\dep\\mod.json", R"({ "id": "dep", "version": "2.1.0", "enabled": false })");
        write("mods\\uses\\mod.json", R"({ "id": "uses", "depends": ["dep >=2.0.0"] })");
        write("mods\\uses\\files\\sounds\\cs2gc_test\\uses.txt", "uses");
        write("mods\\chain\\mod.json", R"({ "id": "chain", "depends": ["uses"] })");
        write("mods\\free\\mod.json", R"({ "id": "free", "version": "1.0.0" })");
        write("mods\\free\\files\\sounds\\cs2gc_test\\free.txt", "free");
        built = ModLoader::Build();
        statuses = ModLoader::ModStatuses();
        ModStatus usesStatus = statusOf(statuses, "uses");
        ModStatus chainStatus = statusOf(statuses, "chain");
        ModStatus freeStatus = statusOf(statuses, "free");
        auto [usesIn, usesText] = readVpkText("sounds/cs2gc_test/uses.txt");
        auto [freeIn, freeText] = readVpkText("sounds/cs2gc_test/free.txt");
        CHECK(built && freeIn && freeText == "free" && !usesIn
                && hasProblem(usesStatus, true, "depends on \"dep\", which is disabled")
                && hasProblem(chainStatus, true, "depends on \"uses\", which isn't loaded")
                && errorCount(usesStatus) == 1 && errorCount(chainStatus) == 1 && freeStatus.problems.empty()
                && !statusOf(statuses, "dep").info.enabled,
            "dependencies: a disabled dependency blocks its dependent and the chain, an unrelated mod still loads (%s)",
            usesStatus.problems.empty() ? "none" : usesStatus.problems[0].text.c_str());

        // missing, wrong version, optional dependency
        reset();
        write("mods\\lib\\mod.json", R"({ "id": "lib", "version": "2.1.0" })");
        write("mods\\needsghost\\mod.json", R"({ "id": "needsghost", "depends": ["ghost"] })");
        write("mods\\needsnew\\mod.json", R"({ "id": "needsnew", "depends": ["lib>=3.0.0"] })");
        write("mods\\optional\\mod.json", R"({ "id": "optional", "optional_depends": ["lib >=3.0.0", "not_there"] })");
        write("mods\\optional\\files\\sounds\\cs2gc_test\\optional.txt", "optional");
        ModLoader::Build();
        statuses = ModLoader::ModStatuses();
        auto [optionalIn, optionalText] = readVpkText("sounds/cs2gc_test/optional.txt");
        CHECK(hasProblem(statusOf(statuses, "needsghost"), true, "depends on \"ghost\", which isn't installed")
                && hasProblem(statusOf(statuses, "needsnew"), true, "depends on \"lib\" >=3.0.0, it has 2.1.0")
                && optionalIn && optionalText == "optional" && errorCount(statusOf(statuses, "optional")) == 0
                && hasProblem(statusOf(statuses, "optional"), false, "optional dependency \"lib\" is 2.1.0"),
            "dependencies: a missing mod and a wrong version are errors, an optional one is a warning and the mod loads");

        // conflicts: both sides don't load
        reset();
        write("mods\\old\\mod.json", R"({ "id": "old", "version": "2.0.0" })");
        write("mods\\new\\mod.json", R"({ "id": "new", "version": "1.0.0", "conflicts": ["old <3.0.0"] })");
        write("mods\\other\\mod.json", R"({ "id": "other", "version": "1.0.0" })");
        write("mods\\other\\files\\sounds\\cs2gc_test\\other.txt", "other");
        ModLoader::Build();
        statuses = ModLoader::ModStatuses();
        ModStatus oldStatus = statusOf(statuses, "old");
        ModStatus newStatus = statusOf(statuses, "new");
        CHECK(oldStatus.info.blocked && newStatus.info.blocked
                && hasProblem(oldStatus, true, "conflicts with \"new\"") && hasProblem(newStatus, true, "conflicts with \"old\" (2.0.0)")
                && errorCount(oldStatus) == 1 && errorCount(newStatus) == 1 && !statusOf(statuses, "other").info.blocked
                && readVpkText("sounds/cs2gc_test/other.txt").first,
            "conflicts: both mods are blocked with the reason, the unrelated mod loads");

        // load order cycle: the same error names the cycle, dependents are blocked, no hang
        reset();
        write("mods\\cyc_a\\mod.json", R"({ "id": "cyc_a", "load_after": ["cyc_b"] })");
        write("mods\\cyc_b\\mod.json", R"({ "id": "cyc_b", "load_after": ["cyc_a"] })");
        write("mods\\cyc_c\\mod.json", R"({ "id": "cyc_c", "load_after": ["cyc_a"] })");
        write("mods\\cyc_d\\mod.json", R"({ "id": "cyc_d", "load_after": ["cyc_c"] })");
        write("mods\\free\\mod.json", R"({ "id": "free" })");
        write("mods\\free\\files\\sounds\\cs2gc_test\\free.txt", "free");
        built = ModLoader::Build();
        statuses = ModLoader::ModStatuses();
        ModStatus cycA = statusOf(statuses, "cyc_a");
        ModStatus cycB = statusOf(statuses, "cyc_b");
        ModStatus cycC = statusOf(statuses, "cyc_c");
        ModStatus cycD = statusOf(statuses, "cyc_d");
        CHECK(built && cycA.info.blocked && cycB.info.blocked && cycC.info.blocked && cycD.info.blocked
                && errorCount(cycA) == 1 && errorCount(cycB) == 1 && cycA.problems[0].text == cycB.problems[0].text
                && cycA.problems[0].text.starts_with("load order cycle: ")
                && hasProblem(cycC, true, "waits for \"cyc_a\"") && hasProblem(cycD, true, "waits for \"cyc_c\"")
                && !statusOf(statuses, "free").info.blocked && readVpkText("sounds/cs2gc_test/free.txt").first,
            "load order cycle: cyc_a and cyc_b get the same cycle error, cyc_c/cyc_d wait for it, free loads (%s)",
            cycA.problems.empty() ? "none" : cycA.problems[0].text.c_str());

        // a cycle through depends too
        reset();
        write("mods\\dep_a\\mod.json", R"({ "id": "dep_a", "depends": ["dep_b"] })");
        write("mods\\dep_b\\mod.json", R"({ "id": "dep_b", "depends": ["dep_a"] })");
        ModLoader::Build();
        statuses = ModLoader::ModStatuses();
        CHECK(errorCount(statusOf(statuses, "dep_a")) == 1 && errorCount(statusOf(statuses, "dep_b")) == 1
                && hasProblem(statusOf(statuses, "dep_a"), true, "load order cycle: ")
                && statusOf(statuses, "dep_a").info.blocked && statusOf(statuses, "dep_b").info.blocked,
            "a dependency cycle is one load order cycle error, not a hang (%s)",
            statusOf(statuses, "dep_a").problems.empty() ? "none" : statusOf(statuses, "dep_a").problems[0].text.c_str());

        // api, game_build, broken manifests, duplicate ids
        reset();
        write("mods\\future\\mod.json", R"({ "id": "future", "api": 99 })");
        write("mods\\oldapi\\mod.json", R"({ "id": "oldapi", "api": 1 })");
        write("mods\\oldgame\\mod.json", R"({ "id": "oldgame", "game_build": "<1.0.0" })");
        write("mods\\anygame\\mod.json", R"({ "id": "anygame", "game_build": ">=1.0.0" })");
        write("mods\\badjson\\mod.json", "{ \"name\": \"Bad\", }");
        write("mods\\badjson\\files\\sounds\\cs2gc_test\\badjson.txt", "badjson");
        write("mods\\badtxt\\mod.txt", "\"not_a_mod\" { \"x\" \"1\" }");
        write("mods\\badtxt\\files\\sounds\\cs2gc_test\\badtxt.txt", "badtxt");
        write("mods\\dup1\\mod.json", R"({ "id": "same" })");
        write("mods\\dup2\\mod.json", R"({ "id": "same" })");
        write("mods\\good\\mod.json", R"({ "id": "good" })");
        write("mods\\good\\files\\sounds\\cs2gc_test\\good.txt", "good");
        built = ModLoader::Build();
        statuses = ModLoader::ModStatuses();
        CHECK(built
                && statusOf(statuses, "future").info.blocked
                && hasProblem(statusOf(statuses, "future"), true, "made for CSForge API 99, this cs2_gc has API 1")
                && !statusOf(statuses, "oldapi").info.blocked
                && hasProblem(statusOf(statuses, "oldgame"), true, "game_build \"<1.0.0\" doesn't match the game")
                && !statusOf(statuses, "anygame").info.blocked
                && hasProblem(statusOf(statuses, "badjson"), true, "mod.json doesn't parse: line 1:")
                && hasProblem(statusOf(statuses, "badtxt"), true, "mod.txt doesn't parse")
                && hasProblem(statusOf(statuses, "dup1"), true, "id \"same\" is also used by mods\\dup2")
                && hasProblem(statusOf(statuses, "dup2"), true, "id \"same\" is also used by mods\\dup1")
                && !readVpkText("sounds/cs2gc_test/badjson.txt").first && !readVpkText("sounds/cs2gc_test/badtxt.txt").first
                && readVpkText("sounds/cs2gc_test/good.txt").first && statusOf(statuses, "good").problems.empty(),
            "api/game_build mismatches, broken manifests and duplicate ids block only the bad mods, the good one loads");

        // a broken manifest doesn't reserve its id, the working mod with that id still loads
        reset();
        write("mods\\aaa_broken\\mod.json", R"({ "id": "shared", "priority": "high" })");
        write("mods\\shared\\mod.json", R"({ "id": "shared", "version": "1.0.0" })");
        write("mods\\needs_shared\\mod.json", R"({ "id": "needs_shared", "depends": ["shared"] })");
        ModLoader::Build();
        statuses = ModLoader::ModStatuses();
        CHECK(statusOf(statuses, "aaa_broken").info.blocked && !statusOf(statuses, "shared").info.blocked
                && !statusOf(statuses, "needs_shared").info.blocked
                && hasProblem(statusOf(statuses, "aaa_broken"), true, "\"priority\" has to be a whole number"),
            "a broken manifest doesn't take its id from a working mod (the dependency on it loads)");

        // SetModState writes enabled/priority into mod.json, keeping the rest
        reset();
        write("mods\\jsonmod\\mod.json", R"({
  "name": "Json Mod",
  "version": "1.2.3",
  "depends": ["base >=1.0.0"],
  "custom": { "keep": true }
})");
        std::string error;
        bool saved = ModLoader::SetModState("jsonmod", false, 7, error);
        std::string jsonText = readText("mods\\jsonmod\\mod.json");
        mods = ModLoader::ListMods();
        const ModInfo *jsonMod = find(mods, "jsonmod");
        CHECK(saved && jsonMod && !jsonMod->enabled && jsonMod->priority == 7 && jsonMod->name == "Json Mod"
                && jsonMod->version == "1.2.3"
                && jsonText.find("\"enabled\": false") != std::string::npos && jsonText.find("\"priority\": 7") != std::string::npos
                && jsonText.find("\"custom\"") != std::string::npos && jsonText.find("\"keep\": true") != std::string::npos
                && jsonText.find("\"depends\"") != std::string::npos && !std::filesystem::exists(modsRoot / "jsonmod" / "mod.json.tmp"),
            "Mods tab: SetModState writes enabled/priority into mod.json and keeps the other fields (%s)",
            saved ? "saved" : error.c_str());
        saved = ModLoader::SetModEnabled("jsonmod", true, error);
        mods = ModLoader::ListMods();
        jsonMod = find(mods, "jsonmod");
        CHECK(saved && jsonMod && jsonMod->enabled && jsonMod->priority == 7,
            "Launcher: enabling a mod preserves its priority");

        write("mods\\badstate\\mod.json", "{ not json");
        std::string badStateError;
        CHECK(!ModLoader::SetModState("badstate", true, 0, badStateError) && badStateError.find("mod.json doesn't parse") != std::string::npos
                && readText("mods\\badstate\\mod.json") == "{ not json",
            "SetModState refuses a broken mod.json instead of overwriting it (%s)", badStateError.c_str());

        reset();
        ModLoader::Build();
    }

    printf("[CSForge: content registry]\n");
    {
        using ModLoader::ModStatus;
        using ModLoader::ModProblem;
        auto write = [](const std::string &name, std::string_view text) {
            std::string path = Platform::DataPath(name);
            std::filesystem::create_directories(std::filesystem::path{ path }.parent_path());
            if (FILE *f = Platform::OpenFile(path, "wb"))
            {
                fwrite(text.data(), 1, text.size(), f);
                fclose(f);
            }
        };
        std::error_code ec;
        const std::filesystem::path modsRoot{ Platform::DataPath("mods") };
        std::filesystem::remove_all(modsRoot, ec);
        write("mods\\legacy\\mod.json", R"({ "id": "legacy" })");
        write("mods\\legacy\\items_game.txt", R"("items_game" { "paint_kits" { "50000" { "name" "legacy_kit" } } })");
        write("mods\\content_a\\mod.json", R"({ "id": "content_a" })");
        write("mods\\content_a\\content.json", R"({"entries":[{"type":"paint_kit","id":"auto","name":"registry_test","display_name":"Registry Test","description":"A generated finish","rarity":"rare","style":0,"wear_min":0.1,"wear_max":0.8,"material":"materials/test.vmat","resource":"registry_test_png.vtex_c"},{"type":"paint_kit","id":"auto","name":"registry_auto","rarity":"common","style":0,"wear_min":0,"wear_max":1,"material":"materials/test.vmat"},{"type":"sticker","id":"auto","name":"registry_sticker","display_name":"Registry Sticker","description":"A generated sticker","rarity":"rare","material":"stickers/cs2gc/registry_sticker.vmat","resource":"cs2gc/registry_sticker_png.vtex_c"},{"type":"case","id":"auto","name":"registry_case","display_name":"Registry Case","description":"A generated case","resource":"crate_registry_case_png.vtex_c","loot":[{"paint_kit":"registry_test","weapon":"weapon_ak47","rarity":"rare"}]},{"type":"sound","id":"auto","resource":"sounds/cs2gc_test/registry.vsnd_c"},{"type":"keychain","id":"auto","name":"registry_charm","display_name":"Registry Charm","description":"A generated charm","rarity":"rare","image_inventory":"econ/keychains/cs2gc/registry_charm","model":"weapons/keychains/cs2gc/registry_charm.vmdl"},{"type":"music_kit","id":"auto","name":"registry_music","display_name":"Registry Music","description":"A generated music kit","image_inventory":"econ/music_kits/registry_music"},{"type":"localization","id":"auto","tokens":{"RegistryToken":"Registry token text"}},{"type":"hud","id":"auto","resource":"hud_test.txt"},{"type":"bot_profile","id":"auto","difficulty":"hard","modes":["casual","deathmatch"]}]})");
        std::string fixture(48, '\0');
        uint32_t resourceHeader[] = { 48, 12 | (1u << 16), 8, 1 };
        memcpy(fixture.data(), resourceHeader, sizeof(resourceHeader));
        memcpy(fixture.data() + 16, "DATA", 4);
        write("mods\\content_a\\files\\materials\\test.vmat_c", fixture);
        write("mods\\content_a\\files\\panorama\\images\\econ\\default_generated\\registry_test_png.vtex_c", fixture);
        write("mods\\content_a\\files\\stickers\\cs2gc\\registry_sticker.vmat_c", fixture);
        write("mods\\content_a\\files\\panorama\\images\\econ\\stickers\\cs2gc\\registry_sticker_png.vtex_c", fixture);
        write("mods\\content_a\\files\\panorama\\images\\econ\\weapon_cases\\crate_registry_case_png.vtex_c", fixture);
        write("mods\\content_a\\files\\sounds\\cs2gc_test\\registry.vsnd_c", fixture);
        write("mods\\content_a\\files\\panorama\\images\\econ\\keychains\\cs2gc\\registry_charm_png.vtex_c", fixture);
        write("mods\\content_a\\files\\weapons\\keychains\\cs2gc\\registry_charm.vmdl_c", fixture);
        write("mods\\content_a\\files\\panorama\\images\\econ\\music_kits\\registry_music_png.vtex_c", fixture);
        write("mods\\content_a\\files\\hud_test.txt", "hud");
        write("mods\\content_b\\mod.json", R"({ "id": "content_b" })");
        write("mods\\content_b\\content.json", R"({"entries":[{"type":"sound","id":70001,"resource":"sound/missing.vsnd_c"},{"type":"bad_type","id":1},{"type":"music_kit","id":20001,"name":"bad_music","soundevent":"soundevents/missing.vsndevts_c"}]})");
        ModLoader::Build();
        const auto statuses = ModLoader::ModStatuses();
        auto getStatus = [&](std::string_view folder) -> ModStatus {
            auto it = std::find_if(statuses.begin(), statuses.end(), [&](const ModStatus &s) { return s.info.folder == folder; });
            if (it == statuses.end()) return ModStatus{};
            return *it;
        };
        const ModStatus a = getStatus("content_a");
        const ModStatus b = getStatus("content_b");
        CHECK(a.content && a.problems.empty() && b.content && b.problems.size() == 3
                && std::any_of(b.problems.begin(), b.problems.end(), [](const ModProblem &p) { return p.text.find("missing files/") != std::string::npos; })
                && std::any_of(b.problems.begin(), b.problems.end(), [](const ModProblem &p) { return p.text.find("type is unknown") != std::string::npos; })
                && std::any_of(b.problems.begin(), b.problems.end(), [](const ModProblem &p) { return p.text.find("missing soundevent") != std::string::npos; }),
            "content.json: typed IDs, invalid types, missing resources and soundevents appear in mod status");
        const std::string assigned = [&]() {
            FILE *f = Platform::OpenFile(Platform::DataPath("mods\\content_a\\content.json"), "rb");
            std::string value;
            if (f) { char buffer[4096]; size_t n; while ((n = fread(buffer, 1, sizeof(buffer), f))) value.append(buffer, n); fclose(f); }
            return value;
        }();
        CHECK(assigned.find("\"id\": 50001") != std::string::npos,
            "content.json auto ID skips legacy items_game IDs and is persisted to its mod");
        ModLoader::Build();
        std::vector<char> generated;
        CHECK(VpkReadFile(ModLoader::BuiltVpkPath(), "scripts/items/items_game.txt", generated)
                && std::string_view(generated.data(), generated.size()).find("registry_test") != std::string_view::npos
                && VpkReadFile(ModLoader::BuiltVpkPath(), "resource/csgo_english.txt", generated)
                && std::string_view(generated.data(), generated.size()).find("Registry Test") != std::string_view::npos,
            "paint_kit content generates the item schema, English localization and retains the supplied icon");
        const bool stickerSchema = VpkReadFile(ModLoader::BuiltVpkPath(), "scripts/items/items_game.txt", generated)
            && std::string_view(generated.data(), generated.size()).find("registry_sticker") != std::string_view::npos;
        const bool caseSchema = VpkReadFile(ModLoader::BuiltVpkPath(), "scripts/items/items_game.txt", generated)
            && std::string_view(generated.data(), generated.size()).find("crate_registry_case") != std::string_view::npos
            && std::string_view(generated.data(), generated.size()).find("revolving_loot_lists") != std::string_view::npos
            && std::string_view(generated.data(), generated.size()).find("client_loot_lists") != std::string_view::npos
            && std::string_view(generated.data(), generated.size()).find("item_sets") != std::string_view::npos;
        const bool contentLocalization = VpkReadFile(ModLoader::BuiltVpkPath(), "resource/csgo_english.txt", generated)
            && std::string_view(generated.data(), generated.size()).find("Registry Sticker") != std::string_view::npos
            && std::string_view(generated.data(), generated.size()).find("Registry Case") != std::string_view::npos;
        const bool soundFile = VpkReadFile(ModLoader::BuiltVpkPath(), "sounds/cs2gc_test/registry.vsnd_c", generated)
            && generated.size() == fixture.size();
        CHECK(stickerSchema && caseSchema && contentLocalization && soundFile,
            "sticker, case and sound content entries generate schema, localization and package their resources");
        const bool extraSchema = VpkReadFile(ModLoader::BuiltVpkPath(), "scripts/items/items_game.txt", generated)
            && std::string_view(generated.data(), generated.size()).find("keychain_definitions") != std::string_view::npos
            && std::string_view(generated.data(), generated.size()).find("registry_charm") != std::string_view::npos
            && std::string_view(generated.data(), generated.size()).find("music_definitions") != std::string_view::npos
            && std::string_view(generated.data(), generated.size()).find("registry_music") != std::string_view::npos;
        const bool extraLocalization = VpkReadFile(ModLoader::BuiltVpkPath(), "resource/csgo_english.txt", generated)
            && std::string_view(generated.data(), generated.size()).find("Registry Charm") != std::string_view::npos
            && std::string_view(generated.data(), generated.size()).find("Registry Music") != std::string_view::npos
            && std::string_view(generated.data(), generated.size()).find("Registry token text") != std::string_view::npos;
        CHECK(extraSchema && extraLocalization,
            "keychain, music_kit and localization content entries generate definitions and tokens");
        const bool botCfg = VpkReadFile(ModLoader::BuiltVpkPath(), "cfg/gamemode_casual_server.cfg", generated)
            && std::string_view(generated.data(), generated.size()).find("bot_difficulty 2") != std::string_view::npos
            && std::string_view(generated.data(), generated.size()).find("custom_bot_difficulty 4") != std::string_view::npos
            && std::string_view(generated.data(), generated.size()).find("(casual)") != std::string_view::npos;
        const bool hudFile = VpkReadFile(ModLoader::BuiltVpkPath(), "hud_test.txt", generated)
            && std::string_view(generated.data(), generated.size()) == "hud";
        CHECK(botCfg && hudFile,
            "bot_profile generates server configs and hud validates and packages its resource");
        const bool autoIcon = VpkReadFile(ModLoader::BuiltVpkPath(), "panorama/images/econ/default_generated/registry_auto_png.vtex_c", generated)
            && !generated.empty();
        const bool autoLocalization = VpkReadFile(ModLoader::BuiltVpkPath(), "resource/csgo_english.txt", generated)
            && std::string_view(generated.data(), generated.size()).find("PaintKit_registry_auto_Tag") != std::string_view::npos;
        CHECK(autoIcon && autoLocalization,
            "content.json auto icon and localization placeholders are generated when optional fields are omitted");
        CHECK(assigned.find("\"id\": 20000") != std::string::npos
                && assigned.find("\"id\": 30000") != std::string::npos
                && assigned.find("\"id\": 40000") != std::string::npos
                && assigned.find("\"id\": 60000") != std::string::npos,
            "auto IDs are assigned independently for sticker, case and sound entries");
        write("mods\\content_b\\content.json", R"({"entries":[{"type":"paint_kit","id":50001,"name":"collision","display_name":"Collision","description":"","rarity":"common","style":0,"wear_min":0,"wear_max":1,"material":"materials/collision.vmat","resource":"collision_png.vtex_c"}]})");
        write("mods\\content_b\\files\\materials\\collision.vmat_c", fixture);
        write("mods\\content_b\\files\\panorama\\images\\econ\\default_generated\\collision_png.vtex_c", fixture);
        ModLoader::Build();
        const auto conflictStatuses = ModLoader::ModStatuses();
        auto conflictMod = std::find_if(conflictStatuses.begin(), conflictStatuses.end(), [](const ModStatus &s) { return s.info.folder == "content_b"; });
        CHECK(conflictMod != conflictStatuses.end() && std::any_of(conflictMod->problems.begin(), conflictMod->problems.end(),
            [](const ModProblem &p) { return p.text.find("content conflict") != std::string::npos; }),
            "a manually allocated content ID conflicts with a prior mod's persistent ID");
        ModLoader::Build();
        const ModStatus preserved = [&]() -> ModStatus {
            auto current = ModLoader::ModStatuses();
            auto it = std::find_if(current.begin(), current.end(), [](const ModStatus &s) { return s.info.folder == "content_a"; });
            return it == current.end() ? ModStatus{} : *it;
        }();
        CHECK(preserved.content && preserved.problems.empty(),
            "content.json validation is repeatable across a rebuild without duplicating diagnostics");
        std::filesystem::remove_all(modsRoot, ec);
    }

    printf("[Inventory editor: custom catalogue]\n");
    {
        auto write = [](const std::string &name, std::string_view text) {
            std::string path = Platform::DataPath(name);
            std::filesystem::create_directories(std::filesystem::path{ path }.parent_path());
            FILE *f = Platform::OpenFile(path, "wb");
            if (f) { fwrite(text.data(), 1, text.size(), f); fclose(f); }
        };
        auto textFile = [](const std::string &path) {
            std::string text;
            if (FILE *f = Platform::OpenFile(path, "rb"))
            {
                char buffer[8192];
                size_t count;
                while ((count = fread(buffer, 1, sizeof(buffer), f))) text.append(buffer, count);
                fclose(f);
            }
            return text;
        };
        // A structurally valid compiled resource is enough for an offline icon-path test.
        std::string resource(48, '\0');
        uint32_t header[] = { 48, 12 | (1u << 16), 8, 1 };
        memcpy(resource.data(), header, sizeof(header));
        memcpy(resource.data() + 16, "DATA", 4);
        uint32_t block[] = { 8, 20 };
        memcpy(resource.data() + 20, block, sizeof(block));
        write("mods\\cat_low\\mod.txt", "\"mod\" { \"priority\" \"0\" }");
        write("mods\\cat_low\\items_game.txt", "\"items_game\" { \"paint_kits\" { \"20001\" { \"name\" \"cat_kit\" \"description_tag\" \"#CatKit\" \"wear_remap_min\" \"0.2\" \"wear_remap_max\" \"0.7\" } } \"paint_kits_rarity\" { \"cat_kit\" \"ancient\" } }");
        write("mods\\cat_low\\localization.txt", "\"lang\" { \"Tokens\" { \"CatKit\" \"Custom \\\"quoted\\\" name\" } }");
        write("mods\\cat_low\\localization_russian.txt", "\"lang\" { \"Tokens\" { \"CatKit\" \"Localized kit\" } }");
        for (std::string_view weapon : { "weapon_ak47", "weapon_knife_karambit", "weapon_hegrenade" })
            write("mods\\cat_low\\files\\panorama\\images\\econ\\default_generated\\" + std::string{ weapon } + "_cat_kit_light_png.vtex_c", resource);
        write("mods\\cat_high\\mod.txt", "\"mod\" { \"priority\" \"10\" }");
        write("mods\\cat_high\\items_game.txt", "\"items_game\" { \"paint_kits\" { \"20001\" { \"name\" \"cat_duplicate\" } \"20002\" { \"name\" \"cat_no_icon\" } } \"sticker_kits\" { \"22001\" { \"name\" \"cat_sticker\" \"item_name\" \"#CatSticker\" \"item_rarity\" \"rare\" } } \"music_definitions\" { \"601\" { \"name\" \"cat_music\" \"loc_name\" \"#CatMusic\" } } }");
        write("mods\\cat_high\\files\\panorama\\images\\econ\\default_generated\\weapon_ak47_cat_kit_light_png.vtex_c", resource);
        write("mods\\cat_high\\files\\panorama\\images\\econ\\default_generated\\weapon_ak47_cat_duplicate_light_png.vtex_c", resource);
        write("mods\\cat_high\\thumbnails\\cat_kit.png", std::string_view{ "\x89PNG\r\n\x1a\nfixture", 15 });
        write("mods\\cat_off\\mod.txt", "\"mod\" { \"enabled\" \"0\" }");
        write("mods\\cat_off\\items_game.txt", "\"items_game\" { \"paint_kits\" { \"20003\" { \"name\" \"cat_disabled\" } } }");
        write("mods\\cat_off\\files\\panorama\\images\\econ\\default_generated\\weapon_ak47_cat_disabled_light_png.vtex_c", resource);
        CHECK(ModLoader::Build(), "custom catalogue fixture builds");
        ItemSchema schema;
        auto painted = schema.DescribePaintedItem("weapon_ak47", "cat_kit");
        CHECK(painted && painted->paintKit == 20001 && painted->rarity == Rarity::Ancient
            && painted->minFloat == .2f && painted->maxFloat == .7f,
            "a custom finish without a loot list resolves with the GC's rarity and wear");
        auto additions = ModLoader::CatalogKits();
        CHECK(additions.size() == 4 && std::none_of(additions.begin(), additions.end(), [](const auto &kit) { return kit.id == 20003; }),
            "only successful enabled kit additions are captured (duplicate and disabled IDs excluded)");
        std::string dir = EditorCatalog::Build(schema);
        std::string json = textFile(dir + "/catalog.json");
        CHECK(json.find("variant:7:paint:20001") != std::string::npos && json.find("variant:507:paint:20001") != std::string::npos
            && json.find("variant:1209:sticker:22001") != std::string::npos && json.find("variant:1314:music:601") != std::string::npos,
            "custom weapon, knife, sticker and music variants are exported");
        CHECK(json.find("cat_duplicate") == std::string::npos && json.find("cat_disabled") == std::string::npos && json.find("cat_no_icon") == std::string::npos,
            "skipped IDs and paint kits without weapon associations aren't advertised");
        CHECK(json.find("Localized kit") != std::string::npos && json.find("Custom \\\"quoted\\\" name") != std::string::npos,
            "merged localization and escaped quoted names are exported");
        CHECK(json.find("variant:44:paint:20001") != std::string::npos && json.find("shared material") != std::string::npos,
            "grenade material replacements are explicitly unavailable as individual skins");
        CHECK(json.find("./mod-catalog/") != std::string::npos && json.find("\"sourceMod\":\"cat_low\"") != std::string::npos,
            "a winning icon's PNG is copied, while the kit keeps its actual source mod");
        std::string error;
        ModLoader::SetModState("cat_low", false, 0, error);
        CHECK(textFile(dir + "/catalog.json") == json, "changing a mod on disk doesn't change this launch's catalogue snapshot");
        std::error_code ec;
        std::filesystem::remove_all(std::filesystem::path{ Platform::DataPath("mods") }, ec);
        ModLoader::Build();
        ItemSchema emptySchema;
        std::string emptyDir = EditorCatalog::Build(emptySchema);
        CHECK(textFile(emptyDir + "/catalog.json") == "{\"formatVersion\":1,\"items\":[]}",
            "a new run without custom kits exports an empty layer, not stale variants");
        std::filesystem::remove_all(std::filesystem::path{ Platform::DataPath("mods") }, ec);
    }

    printf("[CSForge: Panorama fixes]\n");
    {
        constexpr std::string_view Script = "panorama/scripts/popups/popup_capability_decodable.vts_c";
        std::string gameVpk = Platform::GamePath("pak01_dir.vpk");
        std::vector<char> original;
        bool read = VpkReadFile(gameVpk, Script, original);
        std::vector<VpkFile> out;
        size_t applied = ModLoader::ApplyPanoramaFixes(gameVpk, out);
        auto fixed = [&](std::string_view path) -> const VpkFile * {
            for (const VpkFile &file : out)
            {
                if (file.path == path)
                {
                    return &file;
                }
            }
            return nullptr;
        };

        // the rebuilt resource: size field, the block table, DATA = the old text with the code in, STAT as it was
        auto blocks = [](std::string_view file) {
            std::map<std::string, std::string_view> result;
            uint32_t size = 0, table = 0, count = 0;
            memcpy(&size, file.data(), 4);
            memcpy(&table, file.data() + 8, 4);
            memcpy(&count, file.data() + 12, 4);
            if (size != file.size())
            {
                return result;
            }
            for (uint32_t i = 0; i < count; i++)
            {
                size_t entry = 8 + table + i * 12;
                uint32_t offset = 0, length = 0;
                memcpy(&offset, file.data() + entry + 4, 4);
                memcpy(&length, file.data() + entry + 8, 4);
                if (entry + 4 + offset + length > file.size())
                {
                    return std::map<std::string, std::string_view>{};
                }
                result[std::string{ file.substr(entry, 4) }] = file.substr(entry + 4 + offset, length);
            }
            return result;
        };
        std::string_view originalFile{ original.data(), original.size() };
        auto before = blocks(originalFile);
        std::map<std::string, std::string_view> after;
        if (fixed(Script))
        {
            after = blocks(fixed(Script)->data);
        }
        std::string_view newText = after.contains("DATA") ? after["DATA"] : std::string_view{};
        std::string_view oldText = before.contains("DATA") ? before["DATA"] : std::string_view{};
        // the texts match up to the inserted code and from its end on
        size_t insertedAt = 0;
        while (insertedAt < oldText.size() && insertedAt < newText.size() && oldText[insertedAt] == newText[insertedAt])
        {
            insertedAt++;
        }
        bool sameAround = newText.size() > oldText.size() && newText.ends_with(oldText.substr(insertedAt))
            && newText.substr(insertedAt, newText.size() - oldText.size()).find("csgcInMatch") != std::string_view::npos;
        CHECK(read && applied == 1 && out.size() == 1 && fixed(Script) && after.size() == before.size()
                && after.contains("STAT") && after["STAT"] == before["STAT"] && after["RED2"] == before["RED2"] && sameAround
                && newText.find("#SFUI_InvError_OpenCrate_PauseMenu") != std::string_view::npos,
            "case popup: Close and the in-match message go into the game's current script, the rest of the resource intact");

        std::string copy{ originalFile };
        std::string error;
        CHECK(!ModLoader::PatchResourceText(copy, "no such anchor in the script", "x", error) && copy == originalFile,
            "an anchor the game's script doesn't have leaves it alone (%s)", error.c_str());

        {
            auto dataOf = [&](const std::string &file) {
                auto b = blocks(file);
                return b.contains("DATA") ? std::string{ b["DATA"] } : std::string{};
            };
            std::vector<char> menuData;
            VpkReadFile(gameVpk, "panorama/scripts/mainmenu.vts_c", menuData);
            std::string base(menuData.begin(), menuData.end());
            std::string before = base, after = base, replaced = base;
            bool okBefore = ModLoader::PatchResourceTextWithMode(before, "var MainMenu;", "/*BEFORE*/", "before", error);
            bool okAfter = ModLoader::PatchResourceTextWithMode(after, "var MainMenu;", "/*AFTER*/", "after", error);
            bool okReplace = ModLoader::PatchResourceTextWithMode(replaced, "var MainMenu;", "var MainMenu; /*REPLACED*/", "replace", error);
            std::string beforeText = dataOf(before), afterText = dataOf(after), replacedText = dataOf(replaced);
            CHECK(okBefore && okAfter && okReplace
                    && beforeText.find("/*BEFORE*/var MainMenu;") != std::string::npos
                    && afterText.find("var MainMenu;/*AFTER*/") != std::string::npos
                    && replacedText.find("var MainMenu; /*REPLACED*/") != std::string::npos,
                "panorama patch modes before/after/replace work on a script fragment");

            std::vector<char> invData;
            VpkReadFile(gameVpk, "panorama/scripts/mainmenu_inventory.vts_c", invData);
            std::string inv(invData.begin(), invData.end());
            bool okMethod = ModLoader::PatchResourceTextWithMode(inv, "function _Init",
                "function _Init() { /*OVERRIDE*/ }", "override_method", error);
            std::string invText = dataOf(inv);
            CHECK(okMethod && invText.find("function _Init() { /*OVERRIDE*/ }") != std::string::npos
                    && invText.find("function _Init() {\n        if (!_m_InventoryUpdatedHandler)") == std::string::npos,
                "override_method replaces a method definition without copying the script");
        }

        // two mods on the same selector: a visible conflict, not last-wins
        {
            auto writeFile = [](const std::string &name, std::string_view text) {
                const std::string path = Platform::DataPath(name);
                std::filesystem::create_directories(std::filesystem::path{ path }.parent_path());
                if (FILE *f = Platform::OpenFile(path, "wb"))
                {
                    fwrite(text.data(), 1, text.size(), f);
                    fclose(f);
                }
            };
            std::error_code conflictEc;
            std::filesystem::remove_all(std::filesystem::path{ Platform::DataPath("mods") }, conflictEc);
            writeFile("mods\\pan_a\\mod.json", R"({ "id": "pan_a" })");
            writeFile("mods\\pan_a\\panorama.txt", R"("panorama" { "1" { "file" "panorama/scripts/mainmenu.vts_c" "selector" "var MainMenu;" "patchpoint" "main_menu_root" "mode" "before" "code" "patch.js" } })");
            writeFile("mods\\pan_a\\patch.js", "/*A*/");
            writeFile("mods\\pan_b\\mod.json", R"({ "id": "pan_b" })");
            writeFile("mods\\pan_b\\panorama.txt", R"("panorama" { "1" { "file" "panorama/scripts/mainmenu.vts_c" "selector" "var MainMenu;" "patchpoint" "main_menu_root" "mode" "after" "code" "patch.js" } })");
            writeFile("mods\\pan_b\\patch.js", "/*B*/");
            writeFile("mods\\pan_old\\mod.json", R"({ "id": "pan_old" })");
            writeFile("mods\\pan_old\\panorama.txt", R"("panorama" { "1" { "file" "panorama/scripts/mainmenu.vts_c" "selector" "var MainMenu;" "game_build" "<1.0.0" "code" "patch.js" } })");
            writeFile("mods\\pan_old\\patch.js", "/*OLD*/");
            ModLoader::Build();
            std::vector<ModLoader::ModStatus> conflictStatuses = ModLoader::ModStatuses();
            auto conflictMod = std::find_if(conflictStatuses.begin(), conflictStatuses.end(), [](const ModLoader::ModStatus &s) { return s.info.folder == "pan_b"; });
            auto oldVersionMod = std::find_if(conflictStatuses.begin(), conflictStatuses.end(), [](const ModLoader::ModStatus &s) { return s.info.folder == "pan_old"; });
            CHECK(conflictMod != conflictStatuses.end() && std::any_of(conflictMod->problems.begin(), conflictMod->problems.end(),
                    [](const ModLoader::ModProblem &problem) { return problem.text.find("panorama patch conflict") != std::string::npos; }),
                "two mods patching the same named Panorama patchpoint report a conflict");
            CHECK(oldVersionMod != conflictStatuses.end() && std::any_of(oldVersionMod->problems.begin(), oldVersionMod->problems.end(),
                    [](const ModLoader::ModProblem &problem) { return problem.text.find("game_build") != std::string::npos; }),
                "a Panorama patch can constrain its supported game_build");
            std::filesystem::remove_all(std::filesystem::path{ Platform::DataPath("mods") }, conflictEc);
        }

        // the upgrader is the mod mods\upgrader that ships with cs2_gc: built from the repo the way the
        // game builds the mods (its catalog by rarity: "upgrader_prices" "off", no download in a test)
        std::error_code upgraderEc;
        const std::filesystem::path upgraderMod{ Platform::DataPath("mods\\upgrader") };
        std::filesystem::remove_all(std::filesystem::path{ Platform::DataPath("mods") }, upgraderEc);
        std::filesystem::create_directories(upgraderMod.parent_path(), upgraderEc);
        std::filesystem::copy(std::filesystem::path{ CS2GC_SOURCE_DIR } / "mods" / "upgrader", upgraderMod,
            std::filesystem::copy_options::recursive, upgraderEc);
        bool upgraderBuilt = ModLoader::Build();
        size_t targets = ModLoader::UpgraderCatalog().size();
        for (std::string_view path : { "panorama/scripts/common/item_context_entries.vts_c", "panorama/scripts/mainmenu_inventory.vts_c" })
        {
            std::vector<char> data;
            if (VpkReadFile(ModLoader::BuiltVpkPath(), path, data))
            {
                out.push_back({ std::string{ path }, std::string{ data.begin(), data.end() } });
            }
        }
        auto upgraderProblems = [] {
            for (const ModLoader::ModStatus &mod : ModLoader::ModStatuses())
            {
                if (mod.info.folder == "upgrader")
                {
                    return mod.problems;
                }
            }
            return std::vector<ModLoader::ModProblem>{ { true, "not listed" } };
        };
        std::vector<ModLoader::ModProblem> problems = upgraderProblems();
        CHECK(!upgraderEc && upgraderBuilt && problems.empty(), "mods\\upgrader from the repo builds without problems (%s)",
            upgraderEc ? upgraderEc.message().c_str() : problems.empty() ? "none" : problems[0].text.c_str());

        // the upgrader: the menu entry and the window, with the catalog in; the scripts go to
        // <data>\panorama_fix_*.js so node --check can look at them
        auto dataText = [&](std::string_view path) {
            const VpkFile *file = fixed(path);
            if (!file)
            {
                return std::string{};
            }
            auto b = blocks(file->data);
            return b.contains("DATA") ? std::string{ b["DATA"] } : std::string{};
        };
        std::string menu = dataText("panorama/scripts/common/item_context_entries.vts_c");
        std::string inventoryScript = dataText("panorama/scripts/mainmenu_inventory.vts_c");
        // the module alone too, for a run with fake Panorama APIs
        size_t moduleStart = inventoryScript.find("var CsgcUpgrader");
        size_t moduleEnd = inventoryScript.find("var InventoryPanel;");
        std::string window = (moduleStart != std::string::npos && moduleEnd != std::string::npos && moduleEnd > moduleStart)
            ? inventoryScript.substr(moduleStart, moduleEnd - moduleStart) : std::string{};
        for (const auto &[name, text] : { std::pair{ "menu", &menu }, std::pair{ "window", &window }, std::pair{ "inventory", &inventoryScript } })
        {
            FILE *f = Platform::OpenFile(Platform::DataPath(std::format("panorama_fix_{}.js", name)), "wb");
            if (f)
            {
                fwrite(text->data(), 1, text->size(), f);
                fclose(f);
            }
        }
        std::span<const ModLoader::UpgradeTarget> catalog = ModLoader::UpgraderCatalog();
        size_t knives = 0, bad = 0;
        for (const ModLoader::UpgradeTarget &target : catalog)
        {
            knives += target.tier == 7 && target.defIndex >= 500 && target.defIndex < 1000;
            // made up from the rarity: 10^tier in every wear the finish comes in
            bool anyWear = false;
            for (uint64_t price : target.price)
            {
                bad += price && price != static_cast<uint64_t>(std::pow(10.0, target.tier));
                anyWear |= price != 0;
            }
            bad += target.tier < 1 || target.tier > 7 || !anyWear;
        }
        CHECK(targets > 1500 && targets == catalog.size() && knives > 300 && !bad
                && menu.find("name: 'csgc_upgrade'") != std::string::npos && menu.find("name: 'tradeup_add'") != std::string::npos
                && window.find("var CsgcUpgrader") != std::string::npos && window.find("@csforge:") == std::string::npos
                && window.find("R\"JS(") == std::string::npos && window.find(")JS\"") == std::string::npos
                && window.find(std::format("{},{},{},", catalog[0].defIndex, catalog[0].paintKit, catalog[0].tier)) != std::string::npos
                && window.find("const PRICE_TIME = 0;") != std::string::npos
                && inventoryScript.find("CsgcUpgrader.Install($.GetContextPanel(), _m_elInventoryMain, NavigateToTab);") != std::string::npos
                && inventoryScript.find("_InitMarketLink();") != std::string::npos,
            "upgrader: %zu targets (%zu knives), Upgrade in the skin menu, the Upgrader tab in the inventory script",
            targets, knives);

        // a copy of the mod made for another version of cs2_gc's upgrader: nothing of it goes in
        {
            std::string panorama;
            std::string panoramaPath = Platform::DataPath("mods\\upgrader\\panorama.txt");
            if (FILE *f = Platform::OpenFile(panoramaPath, "rb"))
            {
                char buffer[4096];
                size_t got;
                while ((got = fread(buffer, 1, sizeof(buffer), f)) > 0)
                {
                    panorama.append(buffer, got);
                }
                fclose(f);
            }
            size_t versionAt = panorama.find("\"upgrader 2\"");
            if (versionAt != std::string::npos)
            {
                panorama.replace(versionAt, 12, "\"upgrader 99\"");
            }
            if (FILE *f = Platform::OpenFile(panoramaPath, "wb"))
            {
                fwrite(panorama.data(), 1, panorama.size(), f);
                fclose(f);
            }
            ModLoader::Build();
            std::vector<char> menuData;
            bool menuIn = VpkReadFile(ModLoader::BuiltVpkPath(), "panorama/scripts/common/item_context_entries.vts_c", menuData);
            std::vector<ModLoader::ModProblem> versionProblems = upgraderProblems();
            CHECK(versionAt != std::string::npos && !menuIn && ModLoader::UpgraderCatalog().empty() && versionProblems.size() == 1
                    && versionProblems[0].error && versionProblems[0].text.find("upgrader 99, this cs2_gc has upgrader 2") != std::string::npos,
                "an upgrader mod for another version: an error, no menu entry, no catalog (%s)",
                versionProblems.empty() ? "no problem" : versionProblems[0].text.c_str());
        }
        std::filesystem::remove_all(std::filesystem::path{ Platform::DataPath("mods") }, upgraderEc);
    }

    printf("[upgrader prices]\n");
    {
        // market.csgo.com's list: ★ written as ★, ™ as UTF-8, a price with 3 decimals, one not on sale
        std::string json = "{\"success\":true,\"time\":1794140264,\"currency\":\"RUB\",\"items\":["
            "{\"market_hash_name\":\"AK-47 | Case Hardened (Field-Tested)\",\"volume\":10,\"price\":\"50.00\"},"
            "{\"market_hash_name\":\"AK-47 | Case Hardened (Factory New)\",\"volume\":3,\"price\":\"60.00\"},"
            "{\"market_hash_name\":\"StatTrak\xE2\x84\xA2 AK-47 | Case Hardened (Factory New)\",\"volume\":1,\"price\":\"80.004\"},"
            "{\"market_hash_name\":\"AK-47 | Fire Serpent (Factory New)\",\"volume\":1,\"price\":\"2000.00\"},"
            "{\"market_hash_name\":\"AK-47 | Redline (Field-Tested)\",\"volume\":400,\"price\":\"100.00\"},"
            "{\"market_hash_name\":\"AK-47 | Redline (Factory New)\",\"volume\":0,\"price\":\"999.00\"},"
            "{\"market_hash_name\":\"StatTrak\xE2\x84\xA2 AK-47 | Redline (Field-Tested)\",\"volume\":90,\"price\":\"300.00\"},"
            "{\"market_hash_name\":\"\\u2605 Karambit | Fade (Factory New)\",\"volume\":5,\"price\":\"80000.00\"},"
             "{\"market_hash_name\":\"\\u2605 StatTrak\\u2122 Karambit | Fade (Factory New)\",\"volume\":1,\"price\":\"160000\"},"
            "{\"market_hash_name\":\"Dreams & Nightmares Case\",\"volume\":10,\"price\":\"25.00\"},"
            "{\"market_hash_name\":\"Sticker Capsule\",\"volume\":10,\"price\":\"200.00\"},"
            "{\"market_hash_name\":\"Music Kit | Daniel Sadowski, Crimson Assault\",\"volume\":10,\"price\":\"60.00\"},"
            "{\"market_hash_name\":\"StatTrak\xE2\x84\xA2 Music Kit | Daniel Sadowski, Crimson Assault\",\"volume\":10,\"price\":\"120.00\"},"
            "{\"market_hash_name\":\"Sticker | Black Dog\",\"volume\":10,\"price\":\"5.00\"},"
            "{\"market_hash_name\":\"Charm | Lil' Ava\",\"volume\":10,\"price\":\"10.00\"},"
            "{\"market_hash_name\":\"Sealed Graffiti | X-Axes (Brick Red)\",\"volume\":10,\"price\":\"7.00\"},"
            "{\"market_hash_name\":\"Sealed Graffiti | X-Axes (Blood Red)\",\"volume\":10,\"price\":\"8.00\"},"
            "{\"market_hash_name\":\"Storage Unit\",\"volume\":10,\"price\":\"100.00\"},"
            "{\"market_hash_name\":\"Dust II Pin\",\"volume\":10,\"price\":\"150.00\"},"
            "{\"market_hash_name\":\"Special Agent Ava | FBI\",\"volume\":10,\"price\":\"100.00\"},"
            "{\"market_hash_name\":\"Sticker | Nothing } here\",\"volume\":1,\"price\":\"0\"}]}";
        SkinPrices::PriceList list;
        std::string error;
        bool parsed = list.Parse(json, error);
        CHECK(parsed && list.Currency() == "RUB" && list.Time() == 1794140264 && list.Size() == 20
                && list.Find("AK-47 | Redline (Field-Tested)") == 10000
                && list.Find(SkinPrices::MarketHashName("AK-47", "Case Hardened", 0, false, true, false)) == 8000
                && list.Find(SkinPrices::MarketHashName("Karambit", "Fade", 0, true, true, false)) == 16000000,
            "the price list: currency, time, kopecks, \\u escapes and UTF-8 names (%zu prices, %s)", list.Size(), error.c_str());
        // a list made an hour ago is fresh for 12 hours: read from the data dir, nothing downloaded
        {
            std::string fresh = json;
            fresh.replace(fresh.find("1794140264"), 10, std::to_string(time(nullptr) - 3600));
            fresh.replace(fresh.find("\"RUB\""), 5, "\"TST\"");
            FILE *f = Platform::OpenFile(Platform::DataPath("prices_TST.json"), "wb");
            fwrite(fresh.data(), 1, fresh.size(), f);
            fclose(f);
            SkinPrices::PriceList cached;
            CHECK(SkinPrices::LoadPriceList("TST", 12, cached) && cached.Currency() == "TST" && cached.Size() == 20,
                "a cached list an hour old is used as it is (%zu prices)", cached.Size());
        }
        CHECK(SkinPrices::WearOf(0.0f) == 0 && SkinPrices::WearOf(0.07f) == 1 && SkinPrices::WearOf(0.2f) == 2
                && SkinPrices::WearOf(0.449f) == 3 && SkinPrices::WearOf(1.0f) == 4
                && !SkinPrices::WearPossible(0, 0.1f, 0.7f) && SkinPrices::WearPossible(4, 0.1f, 0.7f),
            "wears by float: 0.07 is Minimal Wear, a 0.1-0.7 finish has no Factory New");

        size_t skins = ModLoader::BuildUpgraderCatalog(&list);
        std::span<const ModLoader::UpgradeTarget> catalog = ModLoader::UpgraderCatalog();
        auto find = [&](uint32_t def, uint32_t paint) -> const ModLoader::UpgradeTarget * {
            for (const ModLoader::UpgradeTarget &target : catalog)
            {
                if (target.defIndex == def && target.paintKit == paint)
                {
                    return &target;
                }
            }
            return nullptr;
        };
        const ModLoader::UpgradeTarget *redline = find(7, 282);
        const ModLoader::UpgradeTarget *fade = find(507, 38);
        const ModLoader::UpgradeTarget *dreams = find(4818, 0);
        const ModLoader::UpgradeTarget *capsule = find(4007, 0);
        const ModLoader::UpgradeTarget *music = find(1314, 3);
        const ModLoader::UpgradeTarget *sticker = find(1209, 18);
        const ModLoader::UpgradeTarget *charm = find(1355, 1);
        const ModLoader::UpgradeTarget *graffiti = find(1348, 1697);
        const ModLoader::UpgradeTarget *agent = find(5308, 0);
        CHECK(skins > 1500 && ModLoader::UpgraderCurrency() == "RUB" && redline && fade
                && redline->price[2] == 10000 && redline->statTrak[2] == 30000 && redline->price[0] == 0 && redline->price[1] == 0
                && fade->price[0] == 8000000 && fade->statTrak[0] == 16000000 && fade->souvenir[0] == 0,
            "the catalog: English names from the game, Redline FT 100 (ST 300), no Factory New for it (0.1-0.7); Karambit Fade FN 80000");
        CHECK(dreams && dreams->kind == 1 && dreams->price[0] == 2500 && !dreams->price[1]
                && capsule && capsule->kind == 1 && capsule->price[0] == 20000
                && music && music->kind == 2 && music->price[0] == 6000 && music->statTrak[0] == 12000
                && sticker && sticker->price[0] == 500 && charm && charm->price[0] == 1000
                && graffiti && graffiti->tint == 1 && graffiti->price[0] == 700
                && agent && agent->kind == 7 && agent->price[0] == 10000
                && !find(1201, 0) && !find(6001, 0) && find(6101, 0),
            "market items: cases, capsules, music + StatTrak, stickers, charms, tinted graffiti, agents; no storage unit or genuine pin even with a matching price");

        // 1-4 AK-47 Case Hardened FT (50), 5 one in Battle-Scarred (not on sale), 11 StatTrak FN (80),
        // 12 Fire Serpent FN (2000), 13 a rental, 14 Case Hardened FN with the star from the editor (60)
        {
            FILE *f = Platform::OpenFile(Platform::DataPath("inventory.txt").c_str(), "wb");
            auto item = [&](int id, int def, int quality, int rarity, const char *attributes) {
                fprintf(f, "\t\"%d\"\n\t{\n\t\t\"inventory\"\t\t\"%d\"\n\t\t\"def_index\"\t\t\"%d\"\n\t\t\"level\"\t\t\"1\"\n"
                           "\t\t\"quality\"\t\t\"%d\"\n\t\t\"flags\"\t\t\"0\"\n\t\t\"origin\"\t\t\"8\"\n\t\t\"in_use\"\t\t\"0\"\n"
                           "\t\t\"rarity\"\t\t\"%d\"\n\t\t\"attributes\"\n\t\t{\n%s\t\t}\n\t}\n",
                    id, id, def, quality, rarity, attributes);
            };
            fprintf(f, "\"items\"\n{\n");
            for (int i = 1; i <= 4; i++)
            {
                item(i, 7, 4, 3, "\t\t\t\"6\"\t\t\"44\"\n\t\t\t\"8\"\t\t\"0.2\"\n");
            }
            item(5, 7, 4, 3, "\t\t\t\"6\"\t\t\"44\"\n\t\t\t\"8\"\t\t\"0.9\"\n");
            item(11, 7, 9, 3, "\t\t\t\"6\"\t\t\"44\"\n\t\t\t\"80\"\t\t\"3\"\n\t\t\t\"81\"\t\t\"0\"\n");
            item(12, 7, 4, 6, "\t\t\t\"6\"\t\t\"180\"\n");
            item(13, 7, 4, 3, "\t\t\t\"6\"\t\t\"44\"\n\t\t\t\"8\"\t\t\"0.2\"\n\t\t\t\"297\"\t\t\"1\"\n");
            item(14, 7, 3, 3, "\t\t\t\"6\"\t\t\"44\"\n");
            item(20, 4818, 4, 1, "");
            item(21, 1314, 4, 3, "\t\t\t\"166\"\t\t\"3\"\n");
            item(22, 1209, 4, 1, "\t\t\t\"113\"\t\t\"18\"\n");
            item(23, 1355, 4, 3, "\t\t\t\"299\"\t\t\"1\"\n");
            item(24, 1348, 4, 1, "\t\t\t\"113\"\t\t\"1697\"\n\t\t\t\"233\"\t\t\"2\"\n");
            // inventory.txt stores the casket ID halves reversed (Item remaps them on load).
            item(25, 4818, 4, 1, "\t\t\t\"272\"\t\t\"0\"\n\t\t\t\"273\"\t\t\"26\"\n");
            item(26, 1201, 4, 1, "");
            item(27, 1314, 9, 3, "\t\t\t\"166\"\t\t\"3\"\n\t\t\t\"80\"\t\t\"0\"\n\t\t\t\"81\"\t\t\"1\"\n");
            item(28, 1349, 4, 1, "\t\t\t\"113\"\t\t\"1697\"\n\t\t\t\"233\"\t\t\"1\"\n\t\t\t\"232\"\t\t\"50\"\n");
            item(29, 7, 0, 1, "");
            item(30, 4818, 4, 1, "");
            item(31, 1209, 4, 1, "\t\t\t\"113\"\t\t\"18\"\n");
            item(32, 1209, 4, 1, "\t\t\t\"113\"\t\t\"18\"\n");
            item(33, 5308, 4, 1, ""); // Special Agent Ava | FBI
            item(34, 4818, 4, 1, "");
            fprintf(f, "}\n");
            fclose(f);
        }

        constexpr uint64_t SteamId = 76561197960287930ull;
        auto id = [&](uint32_t low) { return ComposeItemId(static_cast<uint32_t>(SteamId), low); };
        Inventory inventory{ SteamId };
        auto items = [&]() {
            std::map<uint64_t, CSOEconItem> result;
            CMsgSOCacheSubscribed cache;
            inventory.BuildCacheSubscription(cache, 1, false);
            for (const auto &object : cache.objects())
            {
                for (const std::string &data : object.object_data())
                {
                    CSOEconItem item;
                    if (object.type_id() == SOTypeItem && item.ParseFromString(data))
                    {
                        result[item.id()] = item;
                    }
                }
            }
            return result;
        };
        auto floatOf = [](const CSOEconItem &item, AttributeDefIndex attribute) {
            for (const CSOEconItemAttribute &a : item.attribute())
            {
                if (a.def_index() == FromEnum(attribute) && a.value_bytes().size() == 4)
                {
                    float value;
                    memcpy(&value, a.value_bytes().data(), 4);
                    return value;
                }
            }
            return -1.0f;
        };

        if (redline && fade)
        {
            auto offer = [](const ModLoader::UpgradeTarget &target, int wear, bool statTrak) {
                return Inventory::UpgradeOffer{ ToEnum<ItemDefIndex>(target.defIndex), target.paintKit, wear, statTrak,
                    statTrak ? target.statTrak[wear] : target.price[wear], target.tint };
            };
            const auto price = &ModLoader::UpgraderItemPrice;

            Inventory::UpgradeResult won;
            inventory.Upgrade(std::vector<uint64_t>{ id(1) }, offer(*redline, 2, false), price, won, 0.4f);
            auto now = items();
            float wear = now.contains(won.itemId) ? floatOf(now[won.itemId], AttributeDefIndex::TextureWear) : -1.0f;
            CHECK(won.done && won.won && std::abs(won.chance - 0.5) < 1e-9 && !now.contains(id(1)) && now.contains(won.itemId)
                    && now[won.itemId].def_index() == 7 && static_cast<uint32_t>(floatOf(now[won.itemId], AttributeDefIndex::TexturePrefab)) == 282
                    && wear >= 0.15f && wear < 0.38f && now[won.itemId].quality() == FromEnum(Quality::Unique),
                "50 for a Redline FT at 100: 50%%, won with a roll of 40%%, the new one Field-Tested (%.3f) (%s)", wear, won.error.c_str());

            size_t before = items().size();
            Inventory::UpgradeResult even, dearer, unpriced, rental, wrongWear;
            inventory.Upgrade(std::vector<uint64_t>{ id(2), id(3) }, offer(*redline, 2, false), price, even, 0.0f);
            inventory.Upgrade(std::vector<uint64_t>{ id(12) }, offer(*redline, 2, false), price, dearer, 0.0f);
            inventory.Upgrade(std::vector<uint64_t>{ id(5) }, offer(*redline, 2, false), price, unpriced, 0.0f);
            inventory.Upgrade(std::vector<uint64_t>{ id(13) }, offer(*redline, 2, false), price, rental, 0.0f);
            inventory.Upgrade(std::vector<uint64_t>{ id(2) }, Inventory::UpgradeOffer{ ToEnum<ItemDefIndex>(7), 282, 0, false, 99900 },
                price, wrongWear, 0.0f);
            CHECK(!even.done && !dearer.done && !unpriced.done && !rental.done && !wrongWear.done && items().size() == before,
                "refused, nothing burns: 50+50 for 100 (%s); a Fire Serpent at 2000 for 100 (%s); no price in Battle-Scarred (%s); "
                "a rental (%s); a Factory New Redline that can't be (%s)",
                even.error.c_str(), dearer.error.c_str(), unpriced.error.c_str(), rental.error.c_str(), wrongWear.error.c_str());

            Inventory::UpgradeResult lost;
            inventory.Upgrade(std::vector<uint64_t>{ id(2), id(3) }, offer(*redline, 2, true), price, lost, 0.5f);
            now = items();
            CHECK(lost.done && !lost.won && std::abs(lost.chance - 1.0 / 3.0) < 1e-9 && !now.contains(id(2)) && !now.contains(id(3)) && !lost.itemId,
                "50+50 for a StatTrak Redline FT at 300: 33.3%%, a roll of 50%% burns both");

            Inventory::UpgradeResult starred;
            inventory.Upgrade(std::vector<uint64_t>{ id(14) }, offer(*redline, 2, false), price, starred, 0.99f);
            CHECK(starred.done && std::abs(starred.chance - 0.6) < 1e-9,
                "a Case Hardened with the star from the editor counts at its price (FN, 60): 60%% for 100 (%s)", starred.error.c_str());

            Inventory::UpgradeResult gold;
            inventory.Upgrade(std::vector<uint64_t>{ id(11) }, offer(*fade, 0, true), price, gold, 0.0001f);
            now = items();
            bool hasKills = false;
            for (const CSOEconItemAttribute &a : now[gold.itemId].attribute())
            {
                hasKills |= a.def_index() == FromEnum(AttributeDefIndex::KillEater);
            }
            wear = now.contains(gold.itemId) ? floatOf(now[gold.itemId], AttributeDefIndex::TextureWear) : -1.0f;
            CHECK(gold.won && std::abs(gold.chance - 8000.0 / 16000000.0) < 1e-12 && now[gold.itemId].quality() == FromEnum(Quality::Unusual)
                    && hasKills && wear >= 0.0f && wear < 0.07f,
                "a StatTrak Case Hardened FN (80) for a StatTrak Karambit Fade FN (160000): 0.05%%, the knife comes StatTrak, unusual, Factory New (%s)",
                gold.error.c_str());

            if (dreams && capsule && music && sticker && charm && graffiti && agent)
            {
                Inventory::UpgradeResult caseToSkin, musicToCase, mixed, toMusic, toGraffiti, toCharm;
                inventory.Upgrade(std::vector<uint64_t>{ id(20) }, offer(*redline, 2, false), price, caseToSkin, 0.0f);
                now = items();
                CHECK(caseToSkin.done && caseToSkin.won && std::abs(caseToSkin.chance - 0.25) < 1e-9
                        && !now.contains(id(20)) && now[caseToSkin.itemId].def_index() == 7,
                    "Dreams & Nightmares Case -> skin, real market prices and 25%% chance");
                inventory.Upgrade(std::vector<uint64_t>{ id(21) }, offer(*capsule, 0, false), price, musicToCase, 0.0f);
                now = items();
                CHECK(musicToCase.done && musicToCase.won && std::abs(musicToCase.chance - 0.3) < 1e-9
                        && now[musicToCase.itemId].def_index() == 4007 && now[musicToCase.itemId].attribute_size() == 0,
                    "music kit -> capsule: a plain container, no fake paint or wear");
                inventory.Upgrade(std::vector<uint64_t>{ id(4), id(22), id(23), id(24) }, offer(*capsule, 0, false), price, mixed, 0.99f);
                now = items();
                CHECK(mixed.done && !mixed.won && std::abs(mixed.chance - 0.365) < 1e-9
                        && !now.contains(id(4)) && !now.contains(id(22)) && !now.contains(id(23)) && !now.contains(id(24)),
                    "mixed bet: skin + sticker + charm + Blood Red graffiti, all consumed on a loss");
                inventory.Upgrade(std::vector<uint64_t>{ id(30) }, offer(*music, 0, true), price, toMusic, 0.0f);
                now = items();
                auto uintOf = [](const CSOEconItem &item, AttributeDefIndex attribute) {
                    for (const CSOEconItemAttribute &a : item.attribute())
                    {
                        if (a.def_index() == FromEnum(attribute) && a.value_bytes().size() == 4)
                        {
                            uint32_t value;
                            memcpy(&value, a.value_bytes().data(), 4);
                            return value;
                        }
                    }
                    return UINT32_MAX;
                };
                CHECK(toMusic.done && toMusic.won && now[toMusic.itemId].def_index() == 1314
                        && uintOf(now[toMusic.itemId], AttributeDefIndex::MusicId) == 3
                        && uintOf(now[toMusic.itemId], AttributeDefIndex::KillEater) == 0
                        && uintOf(now[toMusic.itemId], AttributeDefIndex::KillEaterScoreType) == 1,
                    "case -> StatTrak music kit, correct music ID and MVP counter");
                inventory.Upgrade(std::vector<uint64_t>{ id(31) }, offer(*graffiti, 0, false), price, toGraffiti, 0.0f);
                now = items();
                CHECK(toGraffiti.done && toGraffiti.won && now[toGraffiti.itemId].def_index() == 1348
                        && uintOf(now[toGraffiti.itemId], AttributeDefIndex::StickerId0) == 1697
                        && uintOf(now[toGraffiti.itemId], AttributeDefIndex::SprayTintId) == 1,
                    "sticker -> sealed graffiti, exact kit and priced tint");
                inventory.Upgrade(std::vector<uint64_t>{ id(32) }, offer(*charm, 0, false), price, toCharm, 0.0f);
                now = items();
                CHECK(toCharm.done && toCharm.won && now[toCharm.itemId].def_index() == 1355
                        && uintOf(now[toCharm.itemId], AttributeDefIndex::KeychainId0) == 1
                        && floatOf(now[toCharm.itemId], AttributeDefIndex::KeychainSeed0) >= 1.0f,
                    "sticker -> charm, correct charm ID and pattern seed");
                size_t count = items().size();
                Inventory::UpgradeResult stored, storage, unsealed, stock, badWear, badStatTrak;
                inventory.Upgrade(std::vector<uint64_t>{ id(25) }, offer(*capsule, 0, false), price, stored, 0.0f);
                inventory.Upgrade(std::vector<uint64_t>{ id(26) }, offer(*capsule, 0, false), price, storage, 0.0f);
                inventory.Upgrade(std::vector<uint64_t>{ id(28) }, offer(*capsule, 0, false), price, unsealed, 0.0f);
                inventory.Upgrade(std::vector<uint64_t>{ id(29) }, offer(*capsule, 0, false), price, stock, 0.0f);
                auto invalid = offer(*capsule, 0, false);
                invalid.wear = 1;
                inventory.Upgrade(std::vector<uint64_t>{ id(27) }, invalid, price, badWear, 0.0f);
                invalid.wear = 0;
                invalid.statTrak = true;
                inventory.Upgrade(std::vector<uint64_t>{ id(27) }, invalid, price, badStatTrak, 0.0f);
                CHECK(!stored.done && !storage.done && !unsealed.done && !stock.done && !badWear.done && !badStatTrak.done
                        && items().size() == count,
                    "refused without burning: stored item, storage unit, unsealed graffiti, stock gun, capsule wear or StatTrak");
                // A won skin is a regular deposit too.
                inventory.Upgrade(std::vector<uint64_t>{ caseToSkin.itemId }, offer(*capsule, 0, false), price, mixed, 0.0f);
                now = items();
                CHECK(mixed.done && mixed.won && now[mixed.itemId].def_index() == 4007,
                    "skin -> capsule: market items work in both directions");
                Inventory::UpgradeResult toAgent, fromAgent;
                inventory.Upgrade(std::vector<uint64_t>{ id(34) }, offer(*agent, 0, false), price, toAgent, 0.0f);
                now = items();
                CHECK(toAgent.done && toAgent.won && now[toAgent.itemId].def_index() == 5308
                        && now[toAgent.itemId].attribute_size() == 0,
                    "case -> agent, no paint or wear on the new agent (%s)", toAgent.error.c_str());
                inventory.Upgrade(std::vector<uint64_t>{ id(33) }, offer(*capsule, 0, false), price, fromAgent, 0.0f);
                now = items();
                CHECK(fromAgent.done && fromAgent.won && std::abs(fromAgent.chance - 0.5) < 1e-9
                        && now[fromAgent.itemId].def_index() == 4007,
                    "agent -> capsule: agents are priced and can be deposited (50%%) (%s)", fromAgent.error.c_str());
            }
        }
        else
        {
            CHECK(false, "upgrader: no Redline or Karambit Fade in the catalog");
        }

        // the real list, when one is put in the data dir: how many skins the names find
        std::string realJson;
        if (FILE *f = Platform::OpenFile(Platform::DataPath("prices_real.json"), "rb"))
        {
            char buffer[65536];
            size_t read;
            while ((read = fread(buffer, 1, sizeof(buffer), f)) > 0)
            {
                realJson.append(buffer, read);
            }
            fclose(f);
            SkinPrices::PriceList real;
            if (real.Parse(realJson, error))
            {
                ModLoader::BuildUpgraderCatalog(&real);
                size_t priced = 0, knivesPriced = 0, glovesPriced = 0, knivesAll = 0, glovesAll = 0, agentsPriced = 0;
                for (const ModLoader::UpgradeTarget &target : ModLoader::UpgraderCatalog())
                {
                    bool any = false;
                    for (uint64_t p : target.price)
                    {
                        any |= p != 0;
                    }
                    priced += any;
                    bool knife = !target.kind && target.defIndex >= 500 && target.defIndex < 1000;
                    bool gloves = !target.kind && target.defIndex >= 4700;
                    knivesAll += knife;
                    glovesAll += gloves;
                    knivesPriced += knife && any;
                    glovesPriced += gloves && any;
                    agentsPriced += target.kind == 7 && any;
                    if (!any)
                    {
                        printf("    no price: def %u paint %u\n", target.defIndex, target.paintKit);
                    }
                }
                printf("  info real list (%zu prices): %zu of %zu items priced, knives %zu/%zu, gloves %zu/%zu, agents %zu\n", real.Size(), priced,
                    ModLoader::UpgraderCatalog().size(), knivesPriced, knivesAll, glovesPriced, glovesAll, agentsPriced);
                CHECK(agentsPriced > 0, "the real list: agents get their own upgrader targets (%zu)", agentsPriced);
            }
        }
    }

    printf("[service medal]\n");
    {
        // level 39, no medal yet; this week's care package already in (no drop on the level ups)
        {
            FILE *f = Platform::OpenFile(Platform::DataPath("inventory.txt").c_str(), "wb");
            fprintf(f, "\"items\"\n{\n}\n\"account\"\n{\n\t\"player_level\"\t\t\"39\"\n\t\"player_xp\"\t\t\"100\"\n\t\"xp_week\"\t\t\"%u\"\n}\n",
                Inventory::XpWeekStart(static_cast<uint32_t>(time(nullptr))));
            fclose(f);
        }

        constexpr uint64_t SteamId = 76561197960287930ull;
        Inventory inventory{ SteamId };
        ItemSchema schema;
        auto items = [&]() {
            std::map<uint64_t, CSOEconItem> result;
            CMsgSOCacheSubscribed cache;
            inventory.BuildCacheSubscription(cache, 1, false);
            for (const auto &object : cache.objects())
            {
                for (const std::string &data : object.object_data())
                {
                    CSOEconItem item;
                    if (object.type_id() == SOTypeItem && item.ParseFromString(data))
                    {
                        result[item.id()] = item;
                    }
                }
            }
            return result;
        };
        auto nameOf = [&](ItemDefIndex def) { return std::string{ schema.ItemDefName(def) }; };

        std::optional<Inventory::PrestigeCoin> first = inventory.NextPrestigeCoin();
        uint64_t medalId = 0;
        std::string error;
        inventory.RedeemPrestigeCoin(first ? first->defIndex : ItemDefIndex{}, medalId, error);
        std::string firstName = first ? nameOf(first->defIndex) : "";
        CHECK(first && !first->upgradeId && firstName.starts_with("prestige coin ") && firstName.find("level") == std::string::npos
                && !medalId && !error.empty() && items().empty() && inventory.PlayerLevel() == 39,
            "level 39: the check names %s (%u) to get new, getting it is refused (%s)", firstName.c_str(),
            first ? FromEnum(first->defIndex) : 0u, error.c_str());

        inventory.AddXp(5000, "test");
        InventoryChangeMessages got = inventory.RedeemPrestigeCoin(first ? first->defIndex : ItemDefIndex{}, medalId, error = {});
        auto now = items();
        bool gotOk = error.empty() && medalId && now.contains(medalId) && first && now[medalId].def_index() == FromEnum(first->defIndex)
            && (now[medalId].inventory() & (1u << 30)) && now[medalId].origin() == ItemOriginEarned && got.levelChanged
            && inventory.PlayerLevel() == 1 && inventory.PlayerXp() == 0;
        CHECK(gotOk, "level 40: the medal comes new and unacknowledged (earned), the level starts over at 1 with 0 xp (%s)", error.c_str());

        // back to 40: the next one upgrades the same item to level 2
        inventory.AddXp(39 * 5000, "test");
        std::optional<Inventory::PrestigeCoin> second = inventory.NextPrestigeCoin();
        std::string secondName = second ? nameOf(second->defIndex) : "";
        uint64_t upgradedId = 0;
        inventory.RedeemPrestigeCoin(second ? second->defIndex : ItemDefIndex{}, upgradedId, error = {});
        now = items();
        CHECK(second && second->upgradeId == medalId && secondName == firstName + " level 2" && upgradedId == medalId
                && now.size() == 1 && now[medalId].def_index() == FromEnum(second->defIndex) && inventory.PlayerLevel() == 1,
            "level 40 again: the check names %s to upgrade the medal owned, the same item becomes it (%s)", secondName.c_str(), error.c_str());

        inventory.AddXp(39 * 5000, "test");
        uint64_t wrongId = 0;
        inventory.RedeemPrestigeCoin(first ? first->defIndex : ItemDefIndex{}, wrongId, error = {});
        CHECK(!wrongId && !error.empty() && inventory.PlayerLevel() == 40, "asking for another medal than the next one is refused (%s)", error.c_str());
    }

    printf("[StatTrak storage unit]\n");
    {
        // the editor could put a StatTrak counter on a storage unit, which crashes the client
        {
            FILE *f = Platform::OpenFile(Platform::DataPath("inventory.txt").c_str(), "wb");
            fprintf(f, "\"items\"\n{\n"
                       "\t\"1\"\n\t{\n\t\t\"inventory\"\t\t\"1\"\n\t\t\"def_index\"\t\t\"1201\"\n\t\t\"quality\"\t\t\"4\"\n\t\t\"rarity\"\t\t\"1\"\n"
                       "\t\t\"attributes\"\n\t\t{\n\t\t\t\"270\"\t\t\"0\"\n\t\t\t\"80\"\t\t\"80085\"\n\t\t\t\"81\"\t\t\"0\"\n\t\t}\n\t}\n"
                       "\t\"2\"\n\t{\n\t\t\"inventory\"\t\t\"2\"\n\t\t\"def_index\"\t\t\"5270\"\n\t\t\"quality\"\t\t\"4\"\n\t\t\"rarity\"\t\t\"1\"\n"
                       "\t\t\"attributes\"\n\t\t{\n\t\t\t\"80\"\t\t\"1337\"\n\t\t\t\"81\"\t\t\"0\"\n\t\t}\n\t}\n}\n");
            fclose(f);
        }

        constexpr uint64_t SteamId = 76561197960287930ull;
        Inventory inventory{ SteamId };
        CMsgSOCacheSubscribed cache;
        inventory.BuildCacheSubscription(cache, 1, false);
        int casketKills = -1, medalKills = -1;
        for (const auto &object : cache.objects())
        {
            for (const std::string &data : object.object_data())
            {
                CSOEconItem item;
                if (object.type_id() != SOTypeItem || !item.ParseFromString(data))
                {
                    continue;
                }
                int &kills = item.def_index() == 1201 ? casketKills : item.def_index() == 5270 ? medalKills : casketKills;
                kills = 0;
                for (const CSOEconItemAttribute &a : item.attribute())
                {
                    kills += a.def_index() == FromEnum(AttributeDefIndex::KillEater) ? 1 : 0;
                }
            }
        }
        CHECK(casketKills == 0 && medalKills == 1, "on load the storage unit loses its StatTrak counter, a medal keeps its own (%d, %d)", casketKills, medalKills);
    }

    printf("[inventory file: damage and saving]\n");
    {
        constexpr uint64_t SteamId = 76561197960287930ull;
        const std::string path = Platform::DataPath("inventory.txt");
        auto write = [](const std::string &to, const std::string &text) {
            FILE *f = Platform::OpenFile(to, "wb");
            fwrite(text.data(), 1, text.size(), f);
            fclose(f);
        };
        auto readAll = [](const std::string &from) {
            std::string text;
            FILE *f = Platform::OpenFile(from, "rb");
            if (f)
            {
                char buffer[4096];
                size_t read;
                while ((read = fread(buffer, 1, sizeof(buffer), f)) > 0)
                {
                    text.append(buffer, read);
                }
                fclose(f);
            }
            return text;
        };

        const std::string whole = "\"items\"\n{\n"
                                  "\t\"1\"\n\t{\n\t\t\"inventory\"\t\t\"1\"\n\t\t\"def_index\"\t\t\"7\"\n\t\t\"quality\"\t\t\"4\"\n\t\t\"rarity\"\t\t\"1\"\n\t}\n"
                                  "\t\"2\"\n\t{\n\t\t\"inventory\"\t\t\"2\"\n\t\t\"def_index\"\t\t\"9\"\n\t\t\"quality\"\t\t\"4\"\n\t\t\"rarity\"\t\t\"1\"\n\t}\n"
                                  "}\n\"account\"\n{\n\t\"player_level\"\t\t\"7\"\n}\n";

        // the parser reads all of these without an error and drops what it can't place: an inventory
        // read like that came out smaller and got saved over the file
        std::string cutOff = whole.substr(0, whole.find("\t\"2\"\n")); // the file ends after item 1, "items" still open
        std::string extraBrace = whole;
        extraBrace.insert(extraBrace.find("\t\"2\"\n"), "}\n"); // closes "items" early, then the root
        std::string openQuote = whole.substr(0, whole.rfind("\"\n}"));

        struct Case
        {
            const char *what;
            const std::string *text;
            bool complete;
        };
        const std::string testPath = Platform::DataPath("selftest_keyvalues.txt");
        for (const Case &test : { Case{ "a whole file", &whole, true }, Case{ "a file cut off after the first item", &cutOff, false },
                 Case{ "a '}' too many", &extraBrace, false }, Case{ "a string without its closing quote", &openQuote, false } })
        {
            write(testPath, *test.text);
            KeyValueRead read{ testPath.c_str() };
            const KeyValue *items = read.Root().GetSubkey("items");
            CHECK(read.Good() && read.Complete() == test.complete, "%s: parsed with %zu items, %s",
                test.what, items ? items->Subkeys().size() : 0, read.Complete() ? "whole" : "told apart as damaged");
        }
        Platform::RemoveFile(testPath);

        write(path, whole);
        Platform::RemoveFile(path + ".bak");
        {
            Inventory inventory{ SteamId };
        } // saves on the way out
        {
            KeyValueRead saved{ path.c_str() };
            const KeyValue *items = saved.Root().GetSubkey("items");
            CHECK(saved.Complete() && items && items->Subkeys().size() == 2 && !Platform::FileExists(path + ".tmp"),
                "saved through inventory.txt.tmp: it's gone and inventory.txt reads whole (%zu items)",
                items ? items->Subkeys().size() : 0);
        }
        CHECK(readAll(path + ".bak") == whole, "inventory.txt.bak is the file as the start found it");

        // a stale .tmp of a run that died while writing doesn't get in the way
        write(path + ".tmp", "\"items\"\n{\n\t\"1\"\n\t{\n");
        {
            Inventory inventory{ SteamId };
        }
        {
            KeyValueRead saved{ path.c_str() };
            CHECK(saved.Complete() && !Platform::FileExists(path + ".tmp"), "a leftover inventory.txt.tmp is replaced, then gone");
        }

        Platform::RemoveFile(path);
        Platform::RemoveFile(path + ".bak");
        {
            Inventory inventory{ SteamId };
        }
        CHECK(Platform::FileExists(path) && !Platform::FileExists(path + ".bak"), "no inventory.txt: a new one is saved, nothing to back up");
    }

    printf("[SteamGameServer015 proxy]\n");
    {
        FakeGameServer::s_vtable[0] = reinterpret_cast<void *>(&FakeGameServer::InitGameServer);
        FakeGameServer::s_vtable[25] = reinterpret_cast<void *>(&FakeGameServer::GetAuthSessionTicket);

        // neither is touched on this path
        alignas(16) char dummy[64]{};
        SteamPipeContext context{ 1, true, *reinterpret_cast<ISteamClient *>(dummy), *reinterpret_cast<CCallbackMgr *>(dummy) };
        context.SetUser(1);

        void *original = &FakeGameServer::s_object;
        auto *server = static_cast<ISteamGameServer015 *>(context.GetInterface("SteamGameServer015", original));
        CHECK(server && server != original, "SteamGameServer015 gets proxied");

        if (server && server != original)
        {
            constexpr uint32 k_unServerFlagSecure = 2;
            server->InitGameServer(0, 27015, 27016, k_unServerFlagSecure | 1, 730, "1.0");
            CHECK(FakeGameServer::s_initFlags == 1, "InitGameServer (slot 0) reaches steam with the secure flag removed (flags %u)", FakeGameServer::s_initFlags);

            SteamNetworkingIdentity identity{};
            uint32 size = 0;
            char ticket[64];
            HAuthTicket handle = server->GetAuthSessionTicket(ticket, sizeof(ticket), &size, &identity);
            CHECK(handle == 1234 && FakeGameServer::s_ticketIdentity == &identity, "GetAuthSessionTicket (slot 25) forwards all 4 parameters");
        }
    }

    printf("[GC events]\n");
    {
        GcEventBus &bus = GcEventBus::Get();
        bus.Reset();
        std::vector<std::string> order;
        bus.Subscribe(GcEventType::Purchase, "high", 10, [&](GcEvent &event) {
            order.push_back("high");
            event.numbers["price"] = 42;
        });
        bus.Subscribe(GcEventType::Purchase, "low", 0, [&](GcEvent &event) {
            order.push_back("low");
            event.strings["seen"] = std::to_string(event.numbers["price"]);
        });
        GcEvent event;
        event.type = GcEventType::Purchase;
        const bool emitted = bus.Emit(event);
        CHECK(emitted && order.size() == 2 && order[0] == "high" && order[1] == "low" && event.numbers["price"] == 42
                && event.strings["seen"] == "42",
            "event handlers run by priority and can change the event");

        bus.Reset();
        bool lowerRan = false;
        bus.Subscribe(GcEventType::Purchase, "stop", 10, [](GcEvent &event) { event.cancelled = true; });
        bus.Subscribe(GcEventType::Purchase, "later", 0, [&](GcEvent &) { lowerRan = true; });
        event = GcEvent{};
        event.type = GcEventType::Purchase;
        const bool notCancelled = bus.Emit(event);
        CHECK(!notCancelled && event.cancelled && !lowerRan, "a handler can cancel an event and stop later handlers");

        bus.Reset();
        bool afterError = false;
        bus.Subscribe(GcEventType::Purchase, "bad", 10, [](GcEvent &) { throw std::runtime_error("boom"); });
        bus.Subscribe(GcEventType::Purchase, "good", 0, [&](GcEvent &) { afterError = true; });
        event = GcEvent{};
        event.type = GcEventType::Purchase;
        const bool survived = bus.Emit(event);
        CHECK(survived && afterError && bus.HandlerCount(GcEventType::Purchase) == 1,
            "a throwing handler is disabled and the other handler still runs");

        bus.Reset();
        bus.SetHandlerTimeout(std::chrono::milliseconds(5));
        bool afterTimeout = false;
        bus.Subscribe(GcEventType::Purchase, "slow", 10, [](GcEvent &) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        });
        bus.Subscribe(GcEventType::Purchase, "fast", 0, [&](GcEvent &) { afterTimeout = true; });
        event = GcEvent{};
        event.type = GcEventType::Purchase;
        const bool afterSlow = bus.Emit(event);
        CHECK(afterSlow && afterTimeout && bus.HandlerCount(GcEventType::Purchase) == 1,
            "a timed-out handler is disabled and the other handler still runs");
        bus.SetHandlerTimeout(std::chrono::milliseconds(250));

        GcEventType mapped{};
        CHECK(std::string_view{ GcEventName(GcEventType::CaseOpened) } == "on_case_opened"
                && GcEventTypeFromName("on_case_opened", mapped) && mapped == GcEventType::CaseOpened
                && !GcEventTypeFromName("on_nope", mapped),
            "event names match the documented on_* names");
        bus.Reset();
    }

    printf("[CSForge: mod events]\n");
    {
        const std::filesystem::path modsRoot{ Platform::DataPath("mods") };
        std::error_code ec;
        std::filesystem::remove_all(modsRoot, ec);
        const std::filesystem::path modDir = modsRoot / "events_test";
        std::filesystem::create_directories(modDir, ec);
        auto write = [&](const std::filesystem::path &path, std::string_view text) {
            FILE *file = Platform::OpenFile(path.string(), "wb");
            if (file) { fwrite(text.data(), 1, text.size(), file); fclose(file); }
        };
        write(modDir / "mod.json", R"({ "id": "events_test", "version": "1.0.0" })");
        write(modDir / "events.json", R"({"handlers":[
            {"event":"on_store_price","priority":10,"actions":[{"type":"replace_string","field":"price_sheet","from":"\"price\" \"100\"","to":"\"price\" \"50\""}]},
            {"event":"on_case_opened","priority":5,"actions":[{"type":"set_number","field":"item_def_index","value":4001}]}
        ]})");

        GcEventBus &bus = GcEventBus::Get();
        bus.Reset();
        LoadModEvents();
        GcEvent price;
        price.type = GcEventType::StorePrice;
        price.strings["price_sheet"] = "\"price\" \"100\"";
        bus.Emit(price);
        GcEvent opened;
        opened.type = GcEventType::CaseOpened;
        opened.numbers["item_def_index"] = 1;
        bus.Emit(opened);
        CHECK(price.strings["price_sheet"] == "\"price\" \"50\"" && opened.numbers["item_def_index"] == 4001,
            "mod events.json handlers change store prices and case drops");
        std::filesystem::remove_all(modsRoot, ec);
        bus.Reset();
    }

    printf("[CSForge: JS bridge]\n");
    {
        constexpr uint64_t SteamId = 76561197960287930ull;
        GcEventBus &bus = GcEventBus::Get();
        bus.Reset();

        Inventory inventory{ SteamId };
        std::vector<uint64_t> bought;
        inventory.PurchaseItems({ 4001 }, bought);
        const uint64_t mailboxItem = bought.empty() ? 0 : bought[0];
        CHECK(mailboxItem != 0, "bridge test has a real item to use as the mailbox");

        int saves = 0;
        bus.Subscribe(GcEventType::InventorySave, "bridge_save_test", 0, [&](GcEvent &) { ++saves; });

        GcBridge bridge;
        bridge.Init();

        CMsgSOCacheSubscribed subscribed;
        inventory.BuildCacheSubscription(subscribed, 1, false);

        auto floatBits = [](uint32_t value) {
            const float asFloat = static_cast<float>(value);
            uint32_t bits{};
            memcpy(&bits, &asFloat, sizeof(bits));
            return bits;
        };

        auto sendRequest = [&](std::string_view json, bool asFloatBits) {
            InventoryChangeMessages scratch;
            const uint32_t magic = asFloatBits ? floatBits(0xFFFE) : 0xFFFE;
            bool handled = bridge.HandleAttribute(mailboxItem, 73, magic, inventory, scratch);
            for (size_t i = 0; i < json.size(); i += 2)
            {
                const uint32_t chunk = static_cast<uint8_t>(json[i])
                    | ((i + 1 < json.size() ? static_cast<uint8_t>(json[i + 1]) : 0u) << 8);
                handled = bridge.HandleAttribute(mailboxItem, 73, asFloatBits ? floatBits(chunk) : chunk, inventory, scratch)
                    && handled;
            }
            handled = bridge.HandleAttribute(mailboxItem, 268, magic, inventory, scratch) && handled;
            return handled;
        };

        auto readMailbox = [&](uint64_t itemId) {
            CMsgSOCacheSubscribed cache;
            inventory.BuildCacheSubscription(cache, 1, false);
            for (const auto &object : cache.objects())
            {
                if (object.type_id() != SOTypeItem)
                {
                    continue;
                }
                for (const std::string &data : object.object_data())
                {
                    CSOEconItem item;
                    if (!item.ParseFromString(data) || item.id() != itemId)
                    {
                        continue;
                    }
                    if (item.has_custom_name() && !item.custom_name().empty())
                    {
                        return item.custom_name();
                    }
                    for (const auto &attribute : item.attribute())
                    {
                        if (attribute.def_index() == FromEnum(AttributeDefIndex::CustomName))
                        {
                            CAttribute_String parsed;
                            if (parsed.ParseFromString(attribute.value_bytes()))
                            {
                                return parsed.value();
                            }
                        }
                    }
                }
            }
            return std::string{};
        };

        auto ack = [&]() {
            InventoryChangeMessages restore;
            bridge.HandleAttribute(mailboxItem, 268, floatBits(0xFFFD), inventory, restore);
        };

        auto readFileText = [](const std::string &path) {
            std::string text;
            if (FILE *file = Platform::OpenFile(path.c_str(), "rb"))
            {
                fseek(file, 0, SEEK_END);
                const long size = ftell(file);
                fseek(file, 0, SEEK_SET);
                if (size > 0)
                {
                    text.resize(static_cast<size_t>(size));
                    fread(text.data(), 1, text.size(), file);
                }
                fclose(file);
            }
            return text;
        };

        const std::string ping = R"({"id":1,"method":"ping","params":{}})";
        CHECK(sendRequest(ping, true), "bridge accepts a request split into chunks sent as float bits");

        InventoryChangeMessages mailbox;
        CHECK(bridge.Flush(inventory, mailbox), "bridge sends the ping response into the mailbox");
        const std::string pingName = readMailbox(mailboxItem);
        CHECK(pingName.rfind("CSFB1:", 0) == 0 && pingName.find("\"pong\":true") != std::string::npos
                && pingName.find("\"id\":1") != std::string::npos,
            "the mailbox carries the response JSON (%s)", pingName.c_str());
        CHECK(readFileText(Platform::DataPath("inventory.txt")).find("CSFB1:") == std::string::npos,
            "the mailbox name is not written to inventory.txt");
        CHECK(bridge.HasPendingMessage(), "bridge waits for the ack before the next message");
        CHECK(!bridge.Flush(inventory, mailbox), "nothing is sent while a message is unacknowledged");

        ack();
        CHECK(!bridge.HasPendingMessage() && readMailbox(mailboxItem).empty(),
            "after the ack the original name comes back");
        CHECK(saves == 0, "sending and acknowledging a bridge response skips inventory saves");

        InventoryChangeMessages refreshed = inventory.TouchItem(mailboxItem);
        CHECK(refreshed.client.updated.objects_modified_size() == 1 && saves == 0,
            "refreshing an item sends an update without saving the inventory");

        // subscription and a real GC event on the way out
        CHECK(sendRequest(R"({"id":2,"method":"subscribe","params":{"events":["on_purchase"]}})", false)
                && bridge.Flush(inventory, mailbox),
            "bridge subscribes a mod to GC events");
        const std::string subscribeName = readMailbox(mailboxItem);
        CHECK(subscribeName.find("\"on_purchase\"") != std::string::npos, "subscribe response lists the events");
        ack();

        std::vector<uint64_t> more;
        inventory.PurchaseItems({ 4001 }, more);
        CHECK(saves == 1, "a real purchase still saves the inventory");
        CHECK(bridge.QueuedMessages() == 1, "a subscribed GC event is queued for the browser (%zu)", bridge.QueuedMessages());
        CHECK(bridge.Flush(inventory, mailbox), "bridge sends the event");
        const std::string eventName = readMailbox(mailboxItem);
        CHECK(eventName.find("\"kind\":\"event\"") != std::string::npos
                && eventName.find("\"event\":\"on_purchase\"") != std::string::npos,
            "the mailbox carries on_purchase (%s)", eventName.c_str());
        ack();

        CHECK(sendRequest(R"({"id":21,"method":"subscribe","params":{"events":["on_item_changed"]}})", false)
                && bridge.Flush(inventory, mailbox),
            "bridge subscribes to on_item_changed");
        CHECK(readMailbox(mailboxItem).find("\"on_item_changed\"") != std::string::npos
                && bridge.QueuedMessages() == 0,
            "the bridge's own subscribe response doesn't queue on_item_changed (%zu)", bridge.QueuedMessages());
        ack();

        // sending a message changes the item's custom name; the bridge's own on_item_changed must
        // not bounce back as an event
        CHECK(sendRequest(R"({"id":3,"method":"ping","params":{}})", false) && bridge.Flush(inventory, mailbox),
            "bridge sends another response");
        ack();
        CHECK(bridge.QueuedMessages() == 0,
            "the bridge's own item change is not queued as on_item_changed (%zu)", bridge.QueuedMessages());

        // RPC into events.json / C++ handlers
        std::string rpcMethod, rpcParams;
        bus.Subscribe(GcEventType::Bridge, "rpc_test", 0, [&](GcEvent &event) {
            rpcMethod = event.strings["method"];
            rpcParams = event.strings["params"];
            event.strings["result"] = "pong";
        });
        CHECK(sendRequest(R"({"id":4,"method":"invoke","params":{"method":"hello","params":{"x":1}}})", true)
                && bridge.Flush(inventory, mailbox),
            "bridge sends an invoke request");
        const std::string rpcName = readMailbox(mailboxItem);
        CHECK(rpcMethod == "hello" && rpcParams.find("\"x\":1") != std::string::npos
                && rpcName.find("\"method\":\"hello\"") != std::string::npos
                && rpcName.find("\"result\":\"pong\"") != std::string::npos,
            "invoke reaches the on_bridge handler and its result goes back (%s / %s)", rpcMethod.c_str(), rpcName.c_str());
        ack();

        // a request from another item is swallowed, not forwarded to the upgrader, and doesn't
        // change the bound mailbox
        InventoryChangeMessages ignored;
        const bool strangerHandled = bridge.HandleAttribute(0xdeadbeefull, 73, 0xFFFE, inventory, ignored)
            && bridge.HandleAttribute(0xdeadbeefull, 268, 0xFFFE, inventory, ignored);
        CHECK(strangerHandled && bridge.QueuedMessages() == 0 && bridge.BoundItem() == mailboxItem,
            "a request from an item the bridge isn't attached to is ignored");

        InventoryChangeMessages other;
        CHECK(!bridge.HandleAttribute(mailboxItem, 73, 1500, inventory, other)
                && !bridge.HandleAttribute(mailboxItem, 268, 3, inventory, other),
            "ordinary upgrader values pass through the bridge untouched");

        bridge.Shutdown();
        bus.Reset();
    }

    printf("[CSForge: Lua runtime]\n");
    {
        constexpr uint64_t SteamId = 76561197960287930ull;
        const std::filesystem::path modsRoot{ Platform::DataPath("mods") };
        std::error_code ec;
        std::filesystem::remove_all(modsRoot, ec);
        const std::filesystem::path modDir = modsRoot / "lua_test";
        const std::filesystem::path scriptsDir = modDir / "scripts";
        std::filesystem::create_directories(scriptsDir, ec);

        auto write = [&](const std::filesystem::path &path, std::string_view text) {
            FILE *file = Platform::OpenFile(path.string(), "wb");
            if (file)
            {
                fwrite(text.data(), 1, text.size(), file);
                fclose(file);
            }
        };
        auto readText = [](const std::string &path) {
            std::string text;
            if (FILE *file = Platform::OpenFile(path, "rb"))
            {
                fseek(file, 0, SEEK_END);
                const long size = ftell(file);
                fseek(file, 0, SEEK_SET);
                if (size > 0)
                {
                    text.resize(static_cast<size_t>(size));
                    fread(text.data(), 1, text.size(), file);
                }
                fclose(file);
            }
            return text;
        };

        write(modDir / "mod.json", R"({ "id": "lua_test", "version": "1.0.0" })");
        write(scriptsDir / "01_core.lua", R"LUA(
local boot = (csforge.storage.get("boot") or 0) + 1
csforge.storage.set("boot", boot)
csforge.storage.set("sandbox", tostring(io == nil and os == nil and debug == nil and package == nil and dofile == nil and loadfile == nil and load == nil))
csforge.storage.set("encoded", csforge.json.encode({ 1, 2, a = "x" }))
local decoded = csforge.json.decode('{"n":5,"ok":true,"arr":[1,2]}')
csforge.storage.set("decoded", { n = decoded.n, ok = decoded.ok, len = #decoded.arr })

local purchases = 0
csforge.on("on_purchase", function(strings, numbers)
    purchases = purchases + 1
    csforge.storage.set("seen_purchase", purchases)
    csforge.storage.set("last_purchase_def", numbers.def_index or 0)
end)

csforge.after(0.02, function()
    csforge.storage.set("items_before", csforge.inventory.count())
    local ids = csforge.inventory.add_item(4001, 1)
    csforge.storage.set("added_id", ids[1] or 0)
    csforge.storage.set("items_after", csforge.inventory.count())
    csforge.storage.set("items_len", #csforge.inventory.items())
    csforge.after(0, function() csforge.storage.set("done", 1) end)
end)

csforge.after(0.04, function()
    csforge.emit("on_purchase", { note = "lua" }, { def_index = 777 })
    csforge.storage.set("emitted", 1)
end)
)LUA");
        write(scriptsDir / "02_errors.lua", R"LUA(
csforge.after(0, function() error("timer boom") end)
csforge.after(0, function()
    local x = 0
    while true do x = x + 1 end
end)
csforge.on("on_purchase", function() error("handler boom") end)
csforge.after(0.03, function() csforge.storage.set("survived", 1) end)
)LUA");

        GcEventBus &bus = GcEventBus::Get();
        bus.Reset();
        Inventory inventory{ SteamId };
        LuaRuntime lua;
        lua.Init(inventory);
        CHECK(lua.HasScripts() && lua.ScriptCount() == 2, "lua loads the mod's scripts (%zu)", lua.ScriptCount());

        auto storage = [&]() {
            ModLoader::JsonValue root;
            std::string error;
            ModLoader::ParseJson(readText(Platform::DataPath("mods/_state/lua_test.json")), root, error);
            return root;
        };
        auto numberAt = [&](const ModLoader::JsonValue &root, std::string_view key) -> int64_t {
            const ModLoader::JsonValue *value = root.Find(key);
            if (!value || value->type != ModLoader::JsonValue::Type::Number)
            {
                return -1;
            }
            int64_t result = 0;
            std::from_chars(value->text.data(), value->text.data() + value->text.size(), result);
            return result;
        };
        auto stringAt = [&](const ModLoader::JsonValue &root, std::string_view key) {
            const ModLoader::JsonValue *value = root.Find(key);
            return value && value->type == ModLoader::JsonValue::Type::String ? value->text : std::string{};
        };

        auto tickUntil = [&](auto &&condition, int tries) {
            std::vector<InventoryChangeMessages> out;
            for (int i = 0; i < tries && !condition(); i++)
            {
                lua.Tick(out);
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            return condition();
        };

        ModLoader::JsonValue root = storage();
        CHECK(numberAt(root, "boot") == 1 && stringAt(root, "sandbox") == "true",
            "lua runs in the sandbox on load (boot=%lld sandbox=%s)", static_cast<long long>(numberAt(root, "boot")), stringAt(root, "sandbox").c_str());
        CHECK(stringAt(root, "encoded").find("\"a\":\"x\"") != std::string::npos,
            "csforge.json encode handles values (%s)", stringAt(root, "encoded").c_str());
        const ModLoader::JsonValue *decoded = root.Find("decoded");
        const ModLoader::JsonValue *decodedN = decoded ? decoded->Find("n") : nullptr;
        const ModLoader::JsonValue *decodedOk = decoded ? decoded->Find("ok") : nullptr;
        const ModLoader::JsonValue *decodedLen = decoded ? decoded->Find("len") : nullptr;
        CHECK(decodedN && decodedN->text == "5" && decodedOk && decodedOk->boolean && decodedLen && decodedLen->text == "2",
            "csforge.json decodes objects, booleans and arrays");

        CHECK(tickUntil([&]() { return numberAt(storage(), "done") == 1; }, 200), "timers fire from Tick");
        root = storage();
        CHECK(numberAt(root, "seen_purchase") >= 1 && numberAt(root, "last_purchase_def") >= 4001,
            "on_purchase handlers see GC events (seen=%lld def=%lld)", static_cast<long long>(numberAt(root, "seen_purchase")), static_cast<long long>(numberAt(root, "last_purchase_def")));
        CHECK(numberAt(root, "added_id") != 0 && numberAt(root, "items_after") == numberAt(root, "items_before") + 1
                && numberAt(root, "items_len") == numberAt(root, "items_after"),
            "csforge.inventory.add_item creates an item and returns its id (%lld)", static_cast<long long>(numberAt(root, "added_id")));
        CHECK(tickUntil([&]() {
                root = storage();
                return numberAt(root, "emitted") == 1 && numberAt(root, "last_purchase_def") == 777 && numberAt(root, "survived") == 1;
            }, 200),
            "errors and an instruction-limit loop don't stop other timers or events (survived=%lld def=%lld)",
            static_cast<long long>(numberAt(storage(), "survived")), static_cast<long long>(numberAt(storage(), "last_purchase_def")));
        CHECK(inventory.ItemSummaries().size() >= 1, "the Lua-created item is in the inventory (%zu items)", inventory.ItemSummaries().size());

        // hot reload: a changed script is picked up without restarting the runtime
        std::filesystem::remove(scriptsDir / "02_errors.lua", ec);
        write(scriptsDir / "01_core.lua", R"LUA(
csforge.storage.set("reloaded", 1)
csforge.after(0.01, function() csforge.storage.set("reload_timer", 1) end)
)LUA");
        std::error_code timeEc;
        std::filesystem::last_write_time(scriptsDir / "01_core.lua",
            std::filesystem::file_time_type::clock::now() + std::chrono::seconds(5), timeEc);
        std::this_thread::sleep_for(std::chrono::milliseconds(1100));
        CHECK(tickUntil([&]() {
                root = storage();
                return numberAt(root, "reloaded") == 1 && numberAt(root, "reload_timer") == 1;
            }, 100),
            "editing a script reloads it on the next Tick (%lld/%lld)",
            static_cast<long long>(numberAt(storage(), "reloaded")), static_cast<long long>(numberAt(storage(), "reload_timer")));
        root = storage();
        CHECK(numberAt(root, "boot") == 1 && bus.HandlerCount(GcEventType::Purchase) == 0,
            "reload keeps storage and drops the old handlers (boot=%lld handlers=%zu)",
            static_cast<long long>(numberAt(root, "boot")), bus.HandlerCount(GcEventType::Purchase));

        // syntax errors are reported and don't take the runtime down
        write(scriptsDir / "bad.lua", "this is not lua !!!");
        std::string error;
        CHECK(!lua.Reload(error) && error.find("bad.lua") != std::string::npos && lua.HasScripts(),
            "Reload reports a broken script and keeps the rest (%s)", error.c_str());
        std::filesystem::remove(scriptsDir / "bad.lua", ec);
        CHECK(lua.Reload(error), "Reload succeeds once the broken script is fixed (%s)", error.c_str());
        std::vector<InventoryChangeMessages> afterReload;
        lua.Tick(afterReload);
        CHECK(numberAt(storage(), "reloaded") == 1, "a successful Reload runs the scripts again");

        // storage.set(nil) removes a key and saves
        write(scriptsDir / "01_core.lua", "csforge.storage.set(\"gone\", 1) csforge.storage.set(\"gone\", nil) csforge.after(0, function() csforge.storage.set(\"alive\", 1) end)");
        CHECK(lua.Reload(error) && tickUntil([&]() { return numberAt(storage(), "alive") == 1; }, 50),
            "storage survives remove-and-set through Reload");
        CHECK(storage().Find("gone") == nullptr, "storage.set(key, nil) removes the key");

        lua.Shutdown();
        CHECK(bus.HandlerCount(GcEventType::Purchase) == 0, "Shutdown unsubscribes the Lua handlers");
        bus.Reset();
        std::filesystem::remove_all(modsRoot, ec);
    }

    printf("\n%s (%d failures)\n", s_failures ? "FAILED" : "PASSED", s_failures);
    return s_failures ? 1 : 0;
}
