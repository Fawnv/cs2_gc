#pragma once

#include <memory>
#include <string>
#include <vector>

class Inventory;
struct InventoryChangeMessages;
struct LuaRuntimeImpl;

// CSForge's GC-side scripting runtime: Lua 5.4 in the gc process (not in the game).
//
// Mods put scripts in <data>/mods/<folder>/scripts/*.lua, loaded in mod load order. Each mod runs
// in its own environment; there is no io/os/debug/package, no dofile/loadfile/load, and every call
// has an instruction limit. A broken script is logged and doesn't take the GC down.
//
// API in a script:
//   csforge.log(...)                       writes to gc_log.txt
//   csforge.now()                          unix time, seconds
//   csforge.on(event, fn, priority?)       GcEvent handler fn(strings, numbers); false cancels
//   csforge.emit(event, strings?, numbers?)  emits a GC event; returns false if cancelled
//   csforge.after(seconds, fn)             runs fn on the gc thread after the delay
//   csforge.every(seconds, fn)             runs fn on the gc thread repeatedly
//   csforge.cancel(timerId)                stops a timer made by after/every
//   csforge.json.encode(value)             returns JSON text, or nil, error
//   csforge.json.decode(text)              returns a Lua value, or nil, error
//   csforge.storage.get(key)               reads this mod's storage (nil when missing)
//   csforge.storage.set(key, value)        stores a JSON value; nil removes the key
//   csforge.storage.save()                 writes the mod's storage file now
//   csforge.inventory.add_item(defIndex, count?) -> {itemIds}
//   csforge.inventory.items() -> { {id, def_index, paint_kit, wear, rarity, quality, stat_trak} }
//   csforge.inventory.count()              number of items in the inventory
//   csforge.inventory.grant_xp(amount, reason)  adds xp to the player
//   csforge.inventory.touch(itemId)        marks an item changed (new item notification)
//   csforge.ui.set_cursor_visible(bool)    -> (queued, errorOrNil); show/hide the in-game mouse cursor
//   csforge.ui.show_cursor()               -> (queued, errorOrNil); same with a fixed true, queued to the native csforge_api mod
//   csforge.ui.hide_cursor()               -> (queued, errorOrNil); same with a fixed false
//
// Inventory-changing calls are refused inside event handlers (the inventory is mid-change there);
// use csforge.after(0, fn) from a handler. Timers are the place to give items, change xp, etc.
// Changes are sent to the client from Tick().
//
// Script files are watched; editing one (or adding/removing a script or mod) reloads all Lua
// scripts within a second. Reload() does the same on demand. Storage survives reloads.
class LuaRuntime
{
public:
    LuaRuntime();
    ~LuaRuntime();

    LuaRuntime(const LuaRuntime &) = delete;
    LuaRuntime &operator=(const LuaRuntime &) = delete;

    void Init(Inventory &inventory);
    void Shutdown();

    // timers, deferred events, file watching and sending what Lua changed in the inventory
    void Tick(std::vector<InventoryChangeMessages> &outMessages);

    // reloads the scripts now; false and the first error if something failed to load
    bool Reload(std::string &error);

    bool HasScripts() const;
    size_t ScriptCount() const;

private:
    std::unique_ptr<LuaRuntimeImpl> m_impl;
};
