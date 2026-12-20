-- CSForge Lua example: a free weekly case plus a tiny persistent currency.
-- Put this folder into cs2_gc\mods\lua_weekly and start CS2 through run_cs2_gc.cmd.

local WEEK_SECONDS = 7 * 24 * 60 * 60
local DROP_DEF_INDEX = 4001 -- weapon case

local function grant_weekly_drop()
    local week = math.floor(csforge.now() / WEEK_SECONDS)
    if csforge.storage.get("last_week") == week then
        return
    end

    local ids = csforge.inventory.add_item(DROP_DEF_INDEX, 1)
    local coins = (csforge.storage.get("coins") or 0) + 10

    csforge.storage.set("last_week", week)
    csforge.storage.set("coins", coins)
    csforge.log("weekly drop granted:", ids[1] or 0, "coins:", coins)
end

-- Check shortly after the GC comes up, then once an hour while the game runs.
csforge.after(2, grant_weekly_drop)
csforge.every(3600, grant_weekly_drop)

-- Event handlers must not change the inventory directly: schedule a timer.
csforge.on("on_purchase", function(strings, numbers)
    local defIndex = numbers.def_index or 0
    csforge.after(0, function()
        csforge.storage.set("last_purchase_def", defIndex)
        csforge.storage.set("coins", (csforge.storage.get("coins") or 0) + 1)
    end)
end)
