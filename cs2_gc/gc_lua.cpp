#include "stdafx.h"
#include "gc_lua.h"
#include "gc_events.h"
#include "inventory.h"
#include "inventory_messages.h"
#include "mod_internal.h"
#include "native_mods.h"
#include "mod_loader.h"
#include "platform.h"

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <list>
#include <memory>

extern "C"
{
#include <lua.h>
#include <lauxlib.h>
#include <lualib.h>
}

namespace
{

constexpr int LuaInstructionLimit = 100000;
constexpr uint64_t LuaMaxDeferred = 256;
constexpr size_t LuaMaxLogged = 4000;

void InstructionHook(lua_State *L, lua_Debug *)
{
    luaL_error(L, "instruction limit exceeded");
}

int LuaTraceback(lua_State *L)
{
    const char *msg = lua_tostring(L, 1);
    if (!msg)
    {
        msg = "(error object is not a string)";
    }

    luaL_traceback(L, L, msg, 1);
    return 1;
}

bool ProtectedCall(lua_State *L, int nargs, int nresults, std::string &error)
{
    int base = lua_gettop(L) - nargs;
    lua_pushcfunction(L, LuaTraceback);
    lua_insert(L, base);
    int status = lua_pcall(L, nargs, nresults, base);
    lua_remove(L, base);
    if (status != LUA_OK)
    {
        const char *msg = lua_tostring(L, -1);
        error = msg ? msg : "(error)";
        lua_pop(L, 1);
        return false;
    }

    return true;
}

void AppendJsonString(std::string &out, std::string_view text)
{
    out.push_back('"');
    for (unsigned char c : text)
    {
        switch (c)
        {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20)
            {
                char buffer[8];
                std::snprintf(buffer, sizeof(buffer), "\\u%04x", c);
                out += buffer;
            }
            else
            {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    out.push_back('"');
}

void WriteCompactJson(std::string &out, const ModLoader::JsonValue &value)
{
    switch (value.type)
    {
    case ModLoader::JsonValue::Type::Null:
        out += "null";
        break;
    case ModLoader::JsonValue::Type::Bool:
        out += value.boolean ? "true" : "false";
        break;
    case ModLoader::JsonValue::Type::Number:
        out += value.text.empty() ? "0" : value.text;
        break;
    case ModLoader::JsonValue::Type::String:
        AppendJsonString(out, value.text);
        break;
    case ModLoader::JsonValue::Type::Array:
    {
        out.push_back('[');
        for (size_t i = 0; i < value.items.size(); i++)
        {
            if (i)
            {
                out.push_back(',');
            }
            WriteCompactJson(out, value.items[i]);
        }
        out.push_back(']');
        break;
    }
    case ModLoader::JsonValue::Type::Object:
    {
        out.push_back('{');
        for (size_t i = 0; i < value.members.size(); i++)
        {
            if (i)
            {
                out.push_back(',');
            }
            AppendJsonString(out, value.members[i].first);
            out.push_back(':');
            WriteCompactJson(out, value.members[i].second);
        }
        out.push_back('}');
        break;
    }
    }
}

void PushJsonValue(lua_State *L, const ModLoader::JsonValue &value, int depth)
{
    if (depth > 64)
    {
        lua_pushnil(L);
        return;
    }

    switch (value.type)
    {
    case ModLoader::JsonValue::Type::Null:
        lua_pushnil(L);
        break;
    case ModLoader::JsonValue::Type::Bool:
        lua_pushboolean(L, value.boolean ? 1 : 0);
        break;
    case ModLoader::JsonValue::Type::Number:
    {
        int64_t integer = 0;
        auto [ptr, ec] = std::from_chars(value.text.data(), value.text.data() + value.text.size(), integer);
        if (ec == std::errc{} && ptr == value.text.data() + value.text.size())
        {
            lua_pushinteger(L, static_cast<lua_Integer>(integer));
        }
        else
        {
            char *end = nullptr;
            double number = std::strtod(value.text.c_str(), &end);
            lua_pushnumber(L, static_cast<lua_Number>(number));
        }
        break;
    }
    case ModLoader::JsonValue::Type::String:
        lua_pushlstring(L, value.text.data(), value.text.size());
        break;
    case ModLoader::JsonValue::Type::Array:
        lua_createtable(L, static_cast<int>(value.items.size()), 0);
        for (size_t i = 0; i < value.items.size(); i++)
        {
            PushJsonValue(L, value.items[i], depth + 1);
            lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
        }
        break;
    case ModLoader::JsonValue::Type::Object:
        lua_createtable(L, 0, static_cast<int>(value.members.size()));
        for (const auto &[key, item] : value.members)
        {
            lua_pushlstring(L, key.data(), key.size());
            PushJsonValue(L, item, depth + 1);
            lua_rawset(L, -3);
        }
        break;
    }
}

bool LuaToJson(lua_State *L, int index, ModLoader::JsonValue &out, int depth, std::vector<const void *> &seen, std::string &error)
{
    int idx = lua_absindex(L, index);
    switch (lua_type(L, idx))
    {
    case LUA_TNIL:
        out.type = ModLoader::JsonValue::Type::Null;
        return true;

    case LUA_TBOOLEAN:
        out.type = ModLoader::JsonValue::Type::Bool;
        out.boolean = lua_toboolean(L, idx) != 0;
        return true;

    case LUA_TNUMBER:
    {
        out.type = ModLoader::JsonValue::Type::Number;
        if (lua_isinteger(L, idx))
        {
            out.text = std::to_string(static_cast<int64_t>(lua_tointeger(L, idx)));
        }
        else
        {
            double number = static_cast<double>(lua_tonumber(L, idx));
            if (!std::isfinite(number))
            {
                error = "non-finite number";
                return false;
            }
            out.text = std::format("{}", number);
        }
        return true;
    }

    case LUA_TSTRING:
    {
        size_t size = 0;
        const char *text = lua_tolstring(L, idx, &size);
        out.type = ModLoader::JsonValue::Type::String;
        out.text.assign(text, size);
        return true;
    }

    case LUA_TTABLE:
    {
        if (depth > 32)
        {
            error = "nesting too deep";
            return false;
        }

        const void *pointer = lua_topointer(L, idx);
        if (std::find(seen.begin(), seen.end(), pointer) != seen.end())
        {
            error = "cyclic table";
            return false;
        }
        seen.push_back(pointer);

        int top = lua_gettop(L);
        size_t len = lua_rawlen(L, idx);
        size_t total = 0;
        size_t inRange = 0;

        lua_pushnil(L);
        while (lua_next(L, idx) != 0)
        {
            total++;
            if (lua_isinteger(L, -2))
            {
                lua_Integer key = lua_tointeger(L, -2);
                if (key >= 1 && static_cast<uint64_t>(key) <= len)
                {
                    inRange++;
                }
            }
            lua_pop(L, 1);
        }

        bool isArray = total > 0 && inRange == total && len == total;
        bool ok = true;

        if (isArray)
        {
            out.type = ModLoader::JsonValue::Type::Array;
            out.items.reserve(len);
            for (size_t i = 1; i <= len && ok; i++)
            {
                lua_rawgeti(L, idx, static_cast<lua_Integer>(i));
                ModLoader::JsonValue item;
                ok = LuaToJson(L, lua_gettop(L), item, depth + 1, seen, error);
                lua_pop(L, 1);
                if (ok)
                {
                    out.items.push_back(std::move(item));
                }
            }
        }
        else
        {
            out.type = ModLoader::JsonValue::Type::Object;
            lua_pushnil(L);
            while (lua_next(L, idx) != 0)
            {
                std::string key;
                int keyType = lua_type(L, -2);
                if (keyType == LUA_TSTRING)
                {
                    size_t keyLen = 0;
                    const char *keyText = lua_tolstring(L, -2, &keyLen);
                    key.assign(keyText, keyLen);
                }
                else if (keyType == LUA_TNUMBER)
                {
                    if (lua_isinteger(L, -2))
                    {
                        key = std::to_string(static_cast<int64_t>(lua_tointeger(L, -2)));
                    }
                    else
                    {
                        key = std::format("{}", static_cast<double>(lua_tonumber(L, -2)));
                    }
                }
                else
                {
                    error = "table keys must be strings or numbers";
                    lua_pop(L, 2);
                    ok = false;
                    break;
                }

                ModLoader::JsonValue item;
                ok = LuaToJson(L, lua_gettop(L), item, depth + 1, seen, error);
                lua_pop(L, 1);
                if (!ok)
                {
                    lua_pop(L, 1);
                    break;
                }
                out.members.emplace_back(std::move(key), std::move(item));
            }
        }

        lua_settop(L, top);
        seen.pop_back();
        return ok;
    }

    default:
        error = "unsupported value type";
        return false;
    }
}

// key copy is pushed before tostring so lua_next's original numeric key isn't converted in place
std::string TableKey(lua_State *L, int index)
{
    std::string key;
    lua_pushvalue(L, index);
    size_t len = 0;
    const char *text = lua_tolstring(L, -1, &len);
    if (text)
    {
        key.assign(text, len);
    }
    lua_pop(L, 1);
    return key;
}

void ReadStringsTable(lua_State *L, int index, std::map<std::string, std::string> &out)
{
    out.clear();
    int idx = lua_absindex(L, index);
    if (lua_type(L, idx) != LUA_TTABLE)
    {
        return;
    }

    lua_pushnil(L);
    while (lua_next(L, idx) != 0)
    {
        std::string key = TableKey(L, -2);
        std::string value;
        size_t len = 0;
        const char *text = lua_tolstring(L, -1, &len);
        if (text)
        {
            value.assign(text, len);
        }
        else
        {
            luaL_tolstring(L, -1, &len);
            const char *converted = lua_tolstring(L, -1, &len);
            if (converted)
            {
                value.assign(converted, len);
            }
            lua_pop(L, 1);
        }
        out[std::move(key)] = std::move(value);
        lua_pop(L, 1);
    }
}

void ReadNumbersTable(lua_State *L, int index, std::map<std::string, int64_t> &out)
{
    out.clear();
    int idx = lua_absindex(L, index);
    if (lua_type(L, idx) != LUA_TTABLE)
    {
        return;
    }

    lua_pushnil(L);
    while (lua_next(L, idx) != 0)
    {
        std::string key = TableKey(L, -2);
        if (lua_isinteger(L, -1))
        {
            out[std::move(key)] = static_cast<int64_t>(lua_tointeger(L, -1));
        }
        else if (lua_isnumber(L, -1))
        {
            out[std::move(key)] = static_cast<int64_t>(std::llround(static_cast<double>(lua_tonumber(L, -1))));
        }
        lua_pop(L, 1);
    }
}

} // namespace

struct HandlerState
{
    bool disabled{};
};

struct LuaMod
{
    std::string folder;
    std::string id;
    std::string owner;
    std::map<std::string, ModLoader::JsonValue> storage;
};

struct LuaTimer
{
    uint64_t id{};
    int modIndex{};
    std::chrono::steady_clock::time_point due{};
    std::chrono::milliseconds interval{};
    int fnRef{ LUA_NOREF };
};

struct DeferredCall
{
    int modIndex{};
    int fnRef{ LUA_NOREF };
    std::shared_ptr<HandlerState> state;
    GcEvent event;
};

struct ScriptStamp
{
    std::string folder;
    std::string file;
    std::filesystem::file_time_type time{};
    uintmax_t size{};
};

struct LuaRuntimeImpl
{
    Inventory *m_inventory{};
    lua_State *m_lua{};
    int m_libsRef{ LUA_NOREF };
    std::vector<std::unique_ptr<LuaMod>> m_mods;
    std::vector<ScriptStamp> m_stamps;
    std::list<LuaTimer> m_timers;
    uint64_t m_nextTimerId{ 1 };
    std::deque<DeferredCall> m_deferred;
    std::vector<InventoryChangeMessages> m_pending;
    bool m_inLua{};
    bool m_inEvent{};
    bool m_initialized{};
    std::chrono::steady_clock::time_point m_nextWatch{};
    size_t m_scriptCount{};

    LuaMod *GetMod(int index)
    {
        if (index < 0 || static_cast<size_t>(index) >= m_mods.size())
        {
            return nullptr;
        }
        return m_mods[static_cast<size_t>(index)].get();
    }

    void LogLine(std::string_view folder, std::string_view text);
    void LogError(std::string_view folder, std::string_view error);
    void ClearState();
    void LoadLibraries();
    void CreateCsforgeTable(int modIndex);
    bool LoadScript(LuaMod &mod, const std::string &chunkName, const std::string &code, int envIndex, std::string &error);
    bool Reload(std::string &firstError);
    void InvokeHandler(int modIndex, int fnRef, const std::shared_ptr<HandlerState> &state, GcEvent &event);
    void OnBusEvent(int modIndex, int fnRef, const std::shared_ptr<HandlerState> &state, GcEvent &event);
    void ProcessDeferred();
    void ProcessTimers();
    void CollectStamps(std::vector<ScriptStamp> &out) const;
    bool ScriptsChanged() const;
    void Tick(std::vector<InventoryChangeMessages> &outMessages);
    void Shutdown();
    void Init(Inventory &inventory);
    bool ReloadPublic(std::string &error) { return Reload(error); }
    bool WriteStorage(int modIndex, std::string &error);
    void LoadStorage(LuaMod &mod);
};

namespace
{

LuaRuntimeImpl *Self(lua_State *L)
{
    return static_cast<LuaRuntimeImpl *>(lua_touserdata(L, lua_upvalueindex(1)));
}

int CurrentMod(lua_State *L)
{
    return static_cast<int>(lua_tointeger(L, lua_upvalueindex(2)));
}

LuaRuntimeImpl *CheckInventoryMutable(lua_State *L)
{
    LuaRuntimeImpl *self = Self(L);
    if (!self->m_inventory)
    {
        luaL_error(L, "inventory is not available");
        return nullptr;
    }
    if (self->m_inEvent)
    {
        luaL_error(L, "inventory can't be changed from an event handler; use csforge.after(0, fn)");
        return nullptr;
    }
    return self;
}

int LuaLog(lua_State *L)
{
    LuaRuntimeImpl *self = Self(L);
    int modIndex = CurrentMod(L);
    LuaMod *mod = self->GetMod(modIndex);
    int count = lua_gettop(L);
    std::string text;
    for (int i = 1; i <= count; i++)
    {
        if (i > 1)
        {
            text.push_back(' ');
        }
        size_t len = 0;
        const char *part = luaL_tolstring(L, i, &len);
        if (part)
        {
            text.append(part, len);
        }
        lua_pop(L, 1);
        if (text.size() > LuaMaxLogged)
        {
            break;
        }
    }
    if (mod)
    {
        self->LogLine(mod->folder, text);
    }
    return 0;
}

int LuaNow(lua_State *L)
{
    lua_pushinteger(L, static_cast<lua_Integer>(std::time(nullptr)));
    return 1;
}

int LuaOn(lua_State *L)
{
    LuaRuntimeImpl *self = Self(L);
    int modIndex = CurrentMod(L);
    LuaMod *mod = self->GetMod(modIndex);
    if (!mod)
    {
        return luaL_error(L, "internal: no mod");
    }
    const char *eventName = luaL_checkstring(L, 1);
    luaL_checktype(L, 2, LUA_TFUNCTION);
    int priority = static_cast<int>(luaL_optinteger(L, 3, 0));

    GcEventType type{};
    if (!GcEventTypeFromName(eventName, type))
    {
        return luaL_error(L, "unknown event: %s", eventName);
    }

    lua_pushvalue(L, 2);
    int ref = luaL_ref(L, LUA_REGISTRYINDEX);
    auto state = std::make_shared<HandlerState>();
    GcEventBus::Get().Subscribe(type, mod->owner, priority,
        [self, modIndex, ref, state](GcEvent &event) { self->OnBusEvent(modIndex, ref, state, event); });
    return 0;
}

int LuaEmit(lua_State *L)
{
    const char *eventName = luaL_checkstring(L, 1);
    GcEventType type{};
    if (!GcEventTypeFromName(eventName, type))
    {
        return luaL_error(L, "unknown event: %s", eventName);
    }

    GcEvent event{};
    event.type = type;
    event.name = eventName;
    if (!lua_isnoneornil(L, 2))
    {
        luaL_checktype(L, 2, LUA_TTABLE);
        ReadStringsTable(L, 2, event.strings);
    }
    if (!lua_isnoneornil(L, 3))
    {
        luaL_checktype(L, 3, LUA_TTABLE);
        ReadNumbersTable(L, 3, event.numbers);
    }

    bool result = GcEventBus::Get().Emit(event);
    lua_pushboolean(L, result ? 1 : 0);
    return 1;
}

int CreateTimer(lua_State *L, bool repeating)
{
    LuaRuntimeImpl *self = Self(L);
    int modIndex = CurrentMod(L);
    lua_Number seconds = luaL_checknumber(L, 1);
    luaL_checktype(L, 2, LUA_TFUNCTION);
    if (!std::isfinite(static_cast<double>(seconds)) || seconds < 0)
    {
        return luaL_error(L, "timer seconds must be a finite number >= 0");
    }

    constexpr double MaxSeconds = 30.0 * 24.0 * 60.0 * 60.0;
    if (seconds > MaxSeconds)
    {
        seconds = MaxSeconds;
    }

    int64_t milliseconds = static_cast<int64_t>(static_cast<double>(seconds) * 1000.0);
    if (repeating && milliseconds < 1)
    {
        milliseconds = 1;
    }

    lua_pushvalue(L, 2);
    int ref = luaL_ref(L, LUA_REGISTRYINDEX);

    LuaTimer timer{};
    timer.id = self->m_nextTimerId++;
    timer.modIndex = modIndex;
    timer.due = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
    timer.interval = repeating ? std::chrono::milliseconds(milliseconds) : std::chrono::milliseconds(0);
    timer.fnRef = ref;
    self->m_timers.push_back(timer);
    lua_pushinteger(L, static_cast<lua_Integer>(timer.id));
    return 1;
}

int LuaAfter(lua_State *L)
{
    return CreateTimer(L, false);
}

int LuaEvery(lua_State *L)
{
    return CreateTimer(L, true);
}

int LuaCancelTimer(lua_State *L)
{
    LuaRuntimeImpl *self = Self(L);
    uint64_t id = static_cast<uint64_t>(luaL_checkinteger(L, 1));
    bool found = false;
    for (auto it = self->m_timers.begin(); it != self->m_timers.end(); ++it)
    {
        if (it->id == id)
        {
            luaL_unref(L, LUA_REGISTRYINDEX, it->fnRef);
            self->m_timers.erase(it);
            found = true;
            break;
        }
    }
    lua_pushboolean(L, found ? 1 : 0);
    return 1;
}

int LuaJsonEncode(lua_State *L)
{
    ModLoader::JsonValue value;
    std::vector<const void *> seen;
    std::string error;
    if (!LuaToJson(L, 1, value, 0, seen, error))
    {
        lua_pushnil(L);
        lua_pushlstring(L, error.data(), error.size());
        return 2;
    }
    std::string out;
    WriteCompactJson(out, value);
    lua_pushlstring(L, out.data(), out.size());
    return 1;
}

int LuaJsonDecode(lua_State *L)
{
    size_t len = 0;
    const char *text = luaL_checklstring(L, 1, &len);
    ModLoader::JsonValue value;
    std::string error;
    if (!ModLoader::ParseJson(std::string_view(text, len), value, error))
    {
        lua_pushnil(L);
        lua_pushlstring(L, error.data(), error.size());
        return 2;
    }
    PushJsonValue(L, value, 0);
    return 1;
}

int LuaStorageGet(lua_State *L)
{
    LuaRuntimeImpl *self = Self(L);
    LuaMod *mod = self->GetMod(CurrentMod(L));
    const char *key = luaL_checkstring(L, 1);
    if (!mod)
    {
        lua_pushnil(L);
        return 1;
    }
    auto it = mod->storage.find(key);
    if (it == mod->storage.end())
    {
        lua_pushnil(L);
        return 1;
    }
    PushJsonValue(L, it->second, 0);
    return 1;
}

int LuaStorageSet(lua_State *L)
{
    LuaRuntimeImpl *self = Self(L);
    int modIndex = CurrentMod(L);
    LuaMod *mod = self->GetMod(modIndex);
    std::string key{ luaL_checkstring(L, 1) };
    std::string error;
    if (!mod)
    {
        lua_pushboolean(L, 0);
        lua_pushliteral(L, "no mod");
        return 2;
    }

    if (lua_isnoneornil(L, 2))
    {
        mod->storage.erase(key);
    }
    else
    {
        ModLoader::JsonValue value;
        std::vector<const void *> seen;
        if (!LuaToJson(L, 2, value, 0, seen, error))
        {
            lua_pushboolean(L, 0);
            lua_pushlstring(L, error.data(), error.size());
            return 2;
        }
        mod->storage[std::move(key)] = std::move(value);
    }

    if (!self->WriteStorage(modIndex, error))
    {
        lua_pushboolean(L, 0);
        lua_pushlstring(L, error.data(), error.size());
        return 2;
    }

    lua_pushboolean(L, 1);
    return 1;
}

int LuaStorageSave(lua_State *L)
{
    LuaRuntimeImpl *self = Self(L);
    std::string error;
    if (!self->WriteStorage(CurrentMod(L), error))
    {
        lua_pushboolean(L, 0);
        lua_pushlstring(L, error.data(), error.size());
        return 2;
    }
    lua_pushboolean(L, 1);
    return 1;
}

int LuaInventoryAdd(lua_State *L)
{
    LuaRuntimeImpl *self = CheckInventoryMutable(L);
    if (!self)
    {
        return 0;
    }
    lua_Integer def = luaL_checkinteger(L, 1);
    lua_Integer count = luaL_optinteger(L, 2, 1);
    if (def <= 0 || def > static_cast<lua_Integer>(UINT32_MAX))
    {
        return luaL_error(L, "def_index out of range");
    }
    if (count < 1 || count > 100)
    {
        return luaL_error(L, "count must be 1..100");
    }

    std::vector<uint32_t> defs(static_cast<size_t>(count), static_cast<uint32_t>(def));
    std::vector<uint64_t> ids;
    InventoryChangeMessages message = self->m_inventory->PurchaseItems(defs, ids);
    if (HasInventoryChanges(message))
    {
        self->m_pending.push_back(std::move(message));
    }

    lua_createtable(L, static_cast<int>(ids.size()), 0);
    for (size_t i = 0; i < ids.size(); i++)
    {
        lua_pushinteger(L, static_cast<lua_Integer>(ids[i]));
        lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
    }
    return 1;
}

int LuaInventoryItems(lua_State *L)
{
    LuaRuntimeImpl *self = Self(L);
    if (!self->m_inventory)
    {
        return luaL_error(L, "inventory is not available");
    }

    std::vector<Inventory::ItemSummary> items = self->m_inventory->ItemSummaries();
    lua_createtable(L, static_cast<int>(items.size()), 0);
    for (size_t i = 0; i < items.size(); i++)
    {
        const Inventory::ItemSummary &item = items[i];
        lua_createtable(L, 0, 7);
        lua_pushinteger(L, static_cast<lua_Integer>(item.id));
        lua_setfield(L, -2, "id");
        lua_pushinteger(L, static_cast<lua_Integer>(item.defIndex));
        lua_setfield(L, -2, "def_index");
        lua_pushinteger(L, static_cast<lua_Integer>(item.paintKit));
        lua_setfield(L, -2, "paint_kit");
        lua_pushnumber(L, static_cast<lua_Number>(item.wear));
        lua_setfield(L, -2, "wear");
        lua_pushinteger(L, static_cast<lua_Integer>(item.rarity));
        lua_setfield(L, -2, "rarity");
        lua_pushinteger(L, static_cast<lua_Integer>(item.quality));
        lua_setfield(L, -2, "quality");
        lua_pushboolean(L, item.statTrak ? 1 : 0);
        lua_setfield(L, -2, "stat_trak");
        lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
    }
    return 1;
}

int LuaInventoryCount(lua_State *L)
{
    LuaRuntimeImpl *self = Self(L);
    if (!self->m_inventory)
    {
        return luaL_error(L, "inventory is not available");
    }
    size_t count = self->m_inventory->ItemSummaries().size();
    lua_pushinteger(L, static_cast<lua_Integer>(count));
    return 1;
}

int LuaInventoryGrantXp(lua_State *L)
{
    LuaRuntimeImpl *self = CheckInventoryMutable(L);
    if (!self)
    {
        return 0;
    }
    lua_Integer amount = luaL_checkinteger(L, 1);
    const char *reason = luaL_optstring(L, 2, "lua");
    if (amount < 0 || amount > 1000000)
    {
        return luaL_error(L, "xp amount out of range");
    }
    InventoryChangeMessages message = self->m_inventory->AddXp(static_cast<uint32_t>(amount), reason);
    if (HasInventoryChanges(message))
    {
        self->m_pending.push_back(std::move(message));
    }
    lua_pushboolean(L, 1);
    return 1;
}

// Cursor visibility lives on the game thread, so Lua (GC thread) only queues the
// request: NativeMods routes it to the native mod that claims
// "ui.set_cursor_visible" (examples/native_mods/csforge_api) and its on_bridge
// callback applies it there. Returns (queued, errorOrNil).
int QueueCursorVisible(lua_State *L, bool visible)
{
    const char *params = visible ? "{\"visible\":true}" : "{\"visible\":false}";
    const int route = NativeMods::EnqueueBridge(0, "ui.set_cursor_visible", params, {});
    lua_pushboolean(L, route == 1 ? 1 : 0);
    if (route == 1)
    {
        lua_pushnil(L);
    }
    else if (route == 0)
    {
        lua_pushliteral(L, "no native mod handles ui.set_cursor_visible (load csforge_api.dll with \"native_mods\" \"1\")");
    }
    else
    {
        lua_pushliteral(L, "native bridge queue is full");
    }
    return 2;
}

int LuaUiSetCursorVisible(lua_State *L)
{
    return QueueCursorVisible(L, lua_toboolean(L, 1) != 0);
}

int LuaUiShowCursor(lua_State *L)
{
    return QueueCursorVisible(L, true);
}

int LuaUiHideCursor(lua_State *L)
{
    return QueueCursorVisible(L, false);
}

int LuaInventoryTouch(lua_State *L)
{
    LuaRuntimeImpl *self = CheckInventoryMutable(L);
    if (!self)
    {
        return 0;
    }
    uint64_t itemId = static_cast<uint64_t>(luaL_checkinteger(L, 1));
    if (!self->m_inventory->HasItem(itemId))
    {
        lua_pushboolean(L, 0);
        return 1;
    }
    InventoryChangeMessages message = self->m_inventory->TouchItem(itemId);
    if (HasInventoryChanges(message))
    {
        self->m_pending.push_back(std::move(message));
    }
    lua_pushboolean(L, 1);
    return 1;
}

} // namespace

void LuaRuntimeImpl::LogLine(std::string_view folder, std::string_view text)
{
    Platform::Print("CSForge: lua {}: {}\n", folder, text.substr(0, LuaMaxLogged));
}

void LuaRuntimeImpl::LogError(std::string_view folder, std::string_view error)
{
    Platform::Print("CSForge: lua {} error: {}\n", folder, error.substr(0, LuaMaxLogged));
}

void LuaRuntimeImpl::LoadLibraries()
{
    lua_State *L = m_lua;
    luaL_requiref(L, LUA_GNAME, luaopen_base, 1);
    lua_pop(L, 1);
    luaL_requiref(L, LUA_TABLIBNAME, luaopen_table, 1);
    lua_pop(L, 1);
    luaL_requiref(L, LUA_STRLIBNAME, luaopen_string, 1);
    lua_pop(L, 1);
    luaL_requiref(L, LUA_MATHLIBNAME, luaopen_math, 1);
    lua_pop(L, 1);
    luaL_requiref(L, LUA_UTF8LIBNAME, luaopen_utf8, 1);
    lua_pop(L, 1);
    luaL_requiref(L, LUA_COLIBNAME, luaopen_coroutine, 1);
    lua_pop(L, 1);

    static constexpr const char *blocked[] = { "dofile", "loadfile", "load", "require", "collectgarbage", "print", "warn" };
    for (const char *name : blocked)
    {
        lua_pushnil(L);
        lua_setglobal(L, name);
    }

    static constexpr const char *keep[] = {
        "assert", "error", "getmetatable", "ipairs", "next", "pairs", "pcall", "rawequal", "rawget",
        "rawlen", "rawset", "select", "setmetatable", "tonumber", "tostring", "type", "xpcall",
        "table", "string", "math", "utf8", "coroutine",
    };

    lua_newtable(L);
    for (const char *name : keep)
    {
        lua_getglobal(L, name);
        if (!lua_isnil(L, -1))
        {
            lua_setfield(L, -2, name);
        }
        else
        {
            lua_pop(L, 1);
        }
    }
    m_libsRef = luaL_ref(L, LUA_REGISTRYINDEX);
}

void LuaRuntimeImpl::CreateCsforgeTable(int modIndex)
{
    lua_State *L = m_lua;
    lua_newtable(L);
    int tableIndex = lua_gettop(L);

    auto setFunction = [L, this, modIndex](const char *name, lua_CFunction function)
    {
        lua_pushlightuserdata(L, this);
        lua_pushinteger(L, modIndex);
        lua_pushcclosure(L, function, 2);
        lua_setfield(L, -2, name);
    };

    setFunction("log", LuaLog);
    setFunction("now", LuaNow);
    setFunction("on", LuaOn);
    setFunction("emit", LuaEmit);
    setFunction("after", LuaAfter);
    setFunction("every", LuaEvery);
    setFunction("cancel", LuaCancelTimer);

    lua_newtable(L);
    setFunction("encode", LuaJsonEncode);
    setFunction("decode", LuaJsonDecode);
    lua_setfield(L, tableIndex, "json");

    lua_newtable(L);
    setFunction("get", LuaStorageGet);
    setFunction("set", LuaStorageSet);
    setFunction("save", LuaStorageSave);
    lua_setfield(L, tableIndex, "storage");

    lua_newtable(L);
    setFunction("set_cursor_visible", LuaUiSetCursorVisible);
    setFunction("show_cursor", LuaUiShowCursor);
    setFunction("hide_cursor", LuaUiHideCursor);
    lua_setfield(L, tableIndex, "ui");

    lua_newtable(L);
    setFunction("add_item", LuaInventoryAdd);
    setFunction("items", LuaInventoryItems);
    setFunction("count", LuaInventoryCount);
    setFunction("grant_xp", LuaInventoryGrantXp);
    setFunction("touch", LuaInventoryTouch);
    lua_setfield(L, tableIndex, "inventory");
}

bool LuaRuntimeImpl::LoadScript(LuaMod &mod, const std::string &chunkName, const std::string &code, int envIndex, std::string &error)
{
    (void)mod;
    lua_State *L = m_lua;
    std::string chunk = "@" + chunkName;
    int status = luaL_loadbufferx(L, code.data(), code.size(), chunk.c_str(), "t");
    if (status != LUA_OK)
    {
        const char *message = lua_tostring(L, -1);
        error = message ? message : "syntax error";
        lua_pop(L, 1);
        return false;
    }

    lua_pushvalue(L, envIndex);
    if (!lua_setupvalue(L, -2, 1))
    {
        lua_pop(L, 1);
        error = "chunk has no _ENV";
        return false;
    }

    bool previous = m_inLua;
    m_inLua = true;
    std::string callError;
    bool ok = ProtectedCall(L, 0, 0, callError);
    m_inLua = previous;
    if (!ok)
    {
        error = callError;
        return false;
    }
    return true;
}

void LuaRuntimeImpl::ClearState()
{
    for (const auto &mod : m_mods)
    {
        GcEventBus::Get().UnsubscribeMod(mod->owner);
    }
    m_timers.clear();
    m_deferred.clear();
    if (m_lua)
    {
        lua_close(m_lua);
        m_lua = nullptr;
    }
    m_libsRef = LUA_NOREF;
    m_mods.clear();
}

void LuaRuntimeImpl::LoadStorage(LuaMod &mod)
{
    mod.storage.clear();
    std::string path = Platform::DataPath("mods/_state/" + mod.folder + ".json");
    std::string text;
    if (!ModLoader::ReadWholeFile(path, text))
    {
        return;
    }

    ModLoader::JsonValue root;
    std::string error;
    if (!ModLoader::ParseJson(text, root, error) || root.type != ModLoader::JsonValue::Type::Object)
    {
        Platform::Print("CSForge: lua {}: bad storage file: {}\n", mod.folder, error.empty() ? "not an object" : error);
        return;
    }
    for (const auto &[key, value] : root.members)
    {
        mod.storage[key] = value;
    }
}

bool LuaRuntimeImpl::WriteStorage(int modIndex, std::string &error)
{
    LuaMod *mod = GetMod(modIndex);
    if (!mod)
    {
        error = "no mod";
        return false;
    }

    ModLoader::JsonValue root;
    root.type = ModLoader::JsonValue::Type::Object;
    for (const auto &[key, value] : mod->storage)
    {
        root.members.emplace_back(key, value);
    }
    std::string text = ModLoader::WriteJson(root);

    std::string path = Platform::DataPath("mods/_state/" + mod->folder + ".json");
    std::error_code ec;
    std::filesystem::create_directories(ModLoader::Utf8Path(path).parent_path(), ec);
    std::string temporary = path + ".tmp";
    FILE *file = Platform::OpenFile(temporary, "wb");
    if (!file)
    {
        error = "can't write " + path;
        return false;
    }
    bool written = std::fwrite(text.data(), 1, text.size(), file) == text.size() && std::fflush(file) == 0;
    std::fclose(file);
    if (!written || !Platform::ReplaceWith(temporary, path))
    {
        Platform::RemoveFile(temporary);
        error = "can't write " + path;
        return false;
    }
    return true;
}

bool LuaRuntimeImpl::Reload(std::string &firstError)
{
    ClearState();
    firstError.clear();
    m_stamps.clear();
    m_scriptCount = 0;
    m_lua = luaL_newstate();
    if (!m_lua)
    {
        firstError = "luaL_newstate failed";
        LogError("?", firstError);
        return false;
    }

    lua_sethook(m_lua, InstructionHook, LUA_MASKCOUNT, LuaInstructionLimit);
    LoadLibraries();

    bool anyError = false;
    std::vector<ModLoader::ModInfo> mods = ModLoader::ListMods();
    for (const ModLoader::ModInfo &info : mods)
    {
        if (!info.enabled || info.blocked || info.infoBroken)
        {
            continue;
        }

        std::filesystem::path scriptsDir = ModLoader::Utf8Path(Platform::DataPath("mods/" + info.folder + "/scripts"));
        std::error_code ec;
        if (!std::filesystem::is_directory(scriptsDir, ec))
        {
            continue;
        }

        std::vector<std::filesystem::path> files;
        for (std::filesystem::directory_iterator it(scriptsDir, ec), end; !ec && it != end; it.increment(ec))
        {
            std::error_code fileEc;
            if (!it->is_regular_file(fileEc))
            {
                continue;
            }
            std::string extension = ModLoader::Lower(ModLoader::PathUtf8(it->path().extension()));
            if (extension == ".lua")
            {
                files.push_back(it->path());
            }
        }
        std::sort(files.begin(), files.end(), [](const std::filesystem::path &a, const std::filesystem::path &b)
            { return ModLoader::PathUtf8(a.filename()) < ModLoader::PathUtf8(b.filename()); });
        if (files.empty())
        {
            continue;
        }

        auto mod = std::make_unique<LuaMod>();
        mod->folder = info.folder;
        mod->id = info.id;
        mod->owner = "lua:" + info.folder;
        LoadStorage(*mod);
        int modIndex = static_cast<int>(m_mods.size());
        m_mods.push_back(std::move(mod));
        LuaMod *modPtr = m_mods.back().get();

        lua_State *L = m_lua;
        lua_newtable(L);
        int envIndex = lua_gettop(L);
        lua_newtable(L);
        lua_rawgeti(L, LUA_REGISTRYINDEX, m_libsRef);
        lua_setfield(L, -2, "__index");
        lua_setmetatable(L, envIndex);
        lua_pushvalue(L, envIndex);
        lua_setfield(L, envIndex, "_G");
        CreateCsforgeTable(modIndex);
        lua_setfield(L, envIndex, "csforge");

        for (const std::filesystem::path &path : files)
        {
            std::string fullPath = ModLoader::PathUtf8(path);
            std::string fileName = ModLoader::PathUtf8(path.filename());
            std::string code;
            if (!ModLoader::ReadWholeFile(fullPath, code))
            {
                anyError = true;
                std::string message = fileName + ": can't read file";
                if (firstError.empty())
                {
                    firstError = modPtr->folder + ": " + message;
                }
                LogError(modPtr->folder, message);
                continue;
            }

            std::error_code timeEc;
            std::filesystem::file_time_type modified = std::filesystem::last_write_time(path, timeEc);
            std::error_code sizeEc;
            uintmax_t size = std::filesystem::file_size(path, sizeEc);
            m_stamps.push_back({ modPtr->folder, fileName, timeEc ? std::filesystem::file_time_type{} : modified, sizeEc ? 0 : size });
            m_scriptCount++;

            lua_settop(L, envIndex);
            std::string error;
            if (!LoadScript(*modPtr, fileName, code, envIndex, error))
            {
                anyError = true;
                std::string message = fileName + ": " + error;
                if (firstError.empty())
                {
                    firstError = modPtr->folder + ": " + message;
                }
                LogError(modPtr->folder, message);
            }
        }
        lua_settop(L, envIndex - 1);
    }

    m_nextWatch = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    if (m_scriptCount)
    {
        Platform::Print("CSForge: lua loaded {} script(s) from {} mod(s)\n", m_scriptCount, m_mods.size());
    }
    return !anyError;
}

void LuaRuntimeImpl::InvokeHandler(int modIndex, int fnRef, const std::shared_ptr<HandlerState> &state, GcEvent &event)
{
    if (!state || state->disabled || !m_lua)
    {
        return;
    }
    LuaMod *mod = GetMod(modIndex);
    if (!mod)
    {
        return;
    }

    lua_State *L = m_lua;
    lua_newtable(L);
    for (const auto &[key, value] : event.strings)
    {
        lua_pushlstring(L, key.data(), key.size());
        lua_pushlstring(L, value.data(), value.size());
        lua_rawset(L, -3);
    }
    int stringsRef = luaL_ref(L, LUA_REGISTRYINDEX);

    lua_newtable(L);
    for (const auto &[key, value] : event.numbers)
    {
        lua_pushlstring(L, key.data(), key.size());
        lua_pushinteger(L, static_cast<lua_Integer>(value));
        lua_rawset(L, -3);
    }
    int numbersRef = luaL_ref(L, LUA_REGISTRYINDEX);

    lua_rawgeti(L, LUA_REGISTRYINDEX, fnRef);
    lua_rawgeti(L, LUA_REGISTRYINDEX, stringsRef);
    lua_rawgeti(L, LUA_REGISTRYINDEX, numbersRef);

    bool previousLua = m_inLua;
    bool previousEvent = m_inEvent;
    m_inLua = true;
    m_inEvent = true;
    std::string error;
    bool ok = ProtectedCall(L, 2, 1, error);
    m_inLua = previousLua;
    m_inEvent = previousEvent;

    if (!ok)
    {
        state->disabled = true;
        LogError(mod->folder, error);
        luaL_unref(L, LUA_REGISTRYINDEX, stringsRef);
        luaL_unref(L, LUA_REGISTRYINDEX, numbersRef);
        return;
    }

    bool cancel = lua_isboolean(L, -1) && lua_toboolean(L, -1) == 0;
    lua_pop(L, 1);

    lua_rawgeti(L, LUA_REGISTRYINDEX, stringsRef);
    ReadStringsTable(L, lua_gettop(L), event.strings);
    lua_pop(L, 1);

    lua_rawgeti(L, LUA_REGISTRYINDEX, numbersRef);
    ReadNumbersTable(L, lua_gettop(L), event.numbers);
    lua_pop(L, 1);

    luaL_unref(L, LUA_REGISTRYINDEX, stringsRef);
    luaL_unref(L, LUA_REGISTRYINDEX, numbersRef);

    if (cancel)
    {
        event.cancelled = true;
    }
}

void LuaRuntimeImpl::OnBusEvent(int modIndex, int fnRef, const std::shared_ptr<HandlerState> &state, GcEvent &event)
{
    if (!state || state->disabled || !m_lua)
    {
        return;
    }
    if (m_inLua)
    {
        if (m_deferred.size() < LuaMaxDeferred)
        {
            m_deferred.push_back({ modIndex, fnRef, state, event });
        }
        return;
    }
    InvokeHandler(modIndex, fnRef, state, event);
}

void LuaRuntimeImpl::ProcessDeferred()
{
    size_t budget = 256;
    while (!m_deferred.empty() && budget--)
    {
        DeferredCall call = std::move(m_deferred.front());
        m_deferred.pop_front();
        if (!call.state || call.state->disabled || !m_lua)
        {
            continue;
        }
        InvokeHandler(call.modIndex, call.fnRef, call.state, call.event);
    }
    if (!m_deferred.empty())
    {
        Platform::Print("CSForge: lua: dropped {} deferred event(s)\n", m_deferred.size());
        m_deferred.clear();
    }
}

void LuaRuntimeImpl::ProcessTimers()
{
    if (!m_lua)
    {
        return;
    }

    auto now = std::chrono::steady_clock::now();
    for (;;)
    {
        auto chosen = m_timers.end();
        for (auto it = m_timers.begin(); it != m_timers.end(); ++it)
        {
            if (it->due <= now && (chosen == m_timers.end() || it->due < chosen->due))
            {
                chosen = it;
            }
        }
        if (chosen == m_timers.end())
        {
            break;
        }

        LuaTimer timer = *chosen;
        bool repeating = timer.interval.count() > 0;
        if (repeating)
        {
            timer.due = now + timer.interval;
            *chosen = timer;
        }
        else
        {
            m_timers.erase(chosen);
        }

        LuaMod *mod = GetMod(timer.modIndex);
        lua_State *L = m_lua;
        bool previousLua = m_inLua;
        bool previousEvent = m_inEvent;
        m_inLua = true;
        m_inEvent = false;

        lua_rawgeti(L, LUA_REGISTRYINDEX, timer.fnRef);
        std::string error;
        bool ok = ProtectedCall(L, 0, 0, error);

        m_inLua = previousLua;
        m_inEvent = previousEvent;

        if (!ok)
        {
            if (mod)
            {
                LogError(mod->folder, error);
            }
            else
            {
                LogError("?", error);
            }

            if (!repeating)
            {
                luaL_unref(L, LUA_REGISTRYINDEX, timer.fnRef);
            }
            else
            {
                for (auto it = m_timers.begin(); it != m_timers.end(); ++it)
                {
                    if (it->id == timer.id)
                    {
                        luaL_unref(L, LUA_REGISTRYINDEX, it->fnRef);
                        m_timers.erase(it);
                        break;
                    }
                }
            }
        }
        else if (!repeating)
        {
            luaL_unref(L, LUA_REGISTRYINDEX, timer.fnRef);
        }
    }
}

void LuaRuntimeImpl::CollectStamps(std::vector<ScriptStamp> &out) const
{
    out.clear();
    std::vector<ModLoader::ModInfo> mods = ModLoader::ListMods();
    for (const ModLoader::ModInfo &info : mods)
    {
        if (!info.enabled || info.blocked || info.infoBroken)
        {
            continue;
        }
        std::filesystem::path scriptsDir = ModLoader::Utf8Path(Platform::DataPath("mods/" + info.folder + "/scripts"));
        std::error_code ec;
        if (!std::filesystem::is_directory(scriptsDir, ec))
        {
            continue;
        }
        std::vector<std::filesystem::path> files;
        for (std::filesystem::directory_iterator it(scriptsDir, ec), end; !ec && it != end; it.increment(ec))
        {
            std::error_code fileEc;
            if (!it->is_regular_file(fileEc))
            {
                continue;
            }
            if (ModLoader::Lower(ModLoader::PathUtf8(it->path().extension())) == ".lua")
            {
                files.push_back(it->path());
            }
        }
        std::sort(files.begin(), files.end(), [](const std::filesystem::path &a, const std::filesystem::path &b)
            { return ModLoader::PathUtf8(a.filename()) < ModLoader::PathUtf8(b.filename()); });
        for (const std::filesystem::path &path : files)
        {
            std::error_code timeEc;
            std::filesystem::file_time_type modified = std::filesystem::last_write_time(path, timeEc);
            std::error_code sizeEc;
            uintmax_t size = std::filesystem::file_size(path, sizeEc);
            out.push_back({ info.folder, ModLoader::PathUtf8(path.filename()),
                timeEc ? std::filesystem::file_time_type{} : modified, sizeEc ? 0 : size });
        }
    }
}

bool LuaRuntimeImpl::ScriptsChanged() const
{
    std::vector<ScriptStamp> current;
    CollectStamps(current);
    if (current.size() != m_stamps.size())
    {
        return true;
    }
    for (size_t i = 0; i < current.size(); i++)
    {
        if (current[i].folder != m_stamps[i].folder || current[i].file != m_stamps[i].file
            || current[i].time != m_stamps[i].time || current[i].size != m_stamps[i].size)
        {
            return true;
        }
    }
    return false;
}

void LuaRuntimeImpl::Tick(std::vector<InventoryChangeMessages> &outMessages)
{
    if (!m_initialized)
    {
        return;
    }

    auto now = std::chrono::steady_clock::now();
    if (now >= m_nextWatch)
    {
        m_nextWatch = now + std::chrono::seconds(1);
        if (ScriptsChanged())
        {
            std::string error;
            Reload(error);
        }
    }

    ProcessDeferred();
    ProcessTimers();

    for (InventoryChangeMessages &message : m_pending)
    {
        if (HasInventoryChanges(message))
        {
            outMessages.push_back(std::move(message));
        }
    }
    m_pending.clear();
}

void LuaRuntimeImpl::Init(Inventory &inventory)
{
    if (m_initialized)
    {
        return;
    }
    m_inventory = &inventory;
    m_initialized = true;
    std::string error;
    Reload(error);
}

void LuaRuntimeImpl::Shutdown()
{
    if (!m_initialized)
    {
        return;
    }
    ClearState();
    m_pending.clear();
    m_stamps.clear();
    m_scriptCount = 0;
    m_inventory = nullptr;
    m_initialized = false;
}

LuaRuntime::LuaRuntime()
    : m_impl{ std::make_unique<LuaRuntimeImpl>() }
{
}

LuaRuntime::~LuaRuntime()
{
    if (m_impl)
    {
        m_impl->Shutdown();
    }
}

void LuaRuntime::Init(Inventory &inventory)
{
    m_impl->Init(inventory);
}

void LuaRuntime::Shutdown()
{
    m_impl->Shutdown();
}

void LuaRuntime::Tick(std::vector<InventoryChangeMessages> &outMessages)
{
    m_impl->Tick(outMessages);
}

bool LuaRuntime::Reload(std::string &error)
{
    return m_impl->ReloadPublic(error);
}

bool LuaRuntime::HasScripts() const
{
    return m_impl->m_scriptCount != 0;
}

size_t LuaRuntime::ScriptCount() const
{
    return m_impl->m_scriptCount;
}
