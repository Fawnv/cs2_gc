#include "stdafx.h"
#include "gc_bridge.h"
#include "gc_events.h"
#include "inventory.h"
#include "inventory_messages.h"
#include "mod_json.h"
#include "native_mods.h"
#include "platform.h"

#include <atomic>
#include <mutex>
#include <set>

namespace
{
constexpr uint32_t ChunkAttribute = 73; // "upgrade threshold" (the upgrader's deposit, but different values)
constexpr uint32_t EndAttribute = 268; // "upgrade level" (the upgrader's go)
constexpr uint32_t Magic = 0xFFFE; // start/end marker; 0xFF 0xFE isn't valid UTF-8, so never a chunk
constexpr uint32_t Ack = 0xFFFD; // "the helper read the message", one attribute write
constexpr size_t MaxChunks = 8192; // 16 KiB of JSON
constexpr size_t MaxQueued = 256;
constexpr const char *MailboxPrefix = "CSFB1:";

uint32_t DecodeAttributeValue(uint32_t value)
{
    // SetItemAttributeValueAsync sends a number either as it is or as float bits (the upgrader
    // numbers arrive like that); 16-bit chunks are exact in a float
    if (value >= 0x3f800000u && value < 0x4b800000u)
    {
        float asFloat;
        memcpy(&asFloat, &value, sizeof(asFloat));
        if (asFloat >= 0.0f && asFloat <= 16777215.0f)
        {
            return static_cast<uint32_t>(asFloat);
        }
    }
    return value;
}

void WriteJsonString(std::string &out, std::string_view text)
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
                out += std::format("\\u{:04x}", static_cast<unsigned>(c));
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

// the mailbox has to fit in an item name, so no pretty printing here
void WriteCompact(std::string &out, const ModLoader::JsonValue &value)
{
    using Type = ModLoader::JsonValue::Type;
    switch (value.type)
    {
    case Type::Null: out += "null"; break;
    case Type::Bool: out += value.boolean ? "true" : "false"; break;
    case Type::Number: out += value.text.empty() ? "0" : value.text; break;
    case Type::String: WriteJsonString(out, value.text); break;
    case Type::Array:
        out.push_back('[');
        for (size_t i = 0; i < value.items.size(); i++)
        {
            if (i) out.push_back(',');
            WriteCompact(out, value.items[i]);
        }
        out.push_back(']');
        break;
    case Type::Object:
        out.push_back('{');
        for (size_t i = 0; i < value.members.size(); i++)
        {
            if (i) out.push_back(',');
            WriteJsonString(out, value.members[i].first);
            out.push_back(':');
            WriteCompact(out, value.members[i].second);
        }
        out.push_back('}');
        break;
    }
}

std::string Compact(const ModLoader::JsonValue &value)
{
    std::string out;
    WriteCompact(out, value);
    return out;
}

ModLoader::JsonValue MakeObject()
{
    ModLoader::JsonValue value;
    value.type = ModLoader::JsonValue::Type::Object;
    return value;
}

ModLoader::JsonValue MakeArray()
{
    ModLoader::JsonValue value;
    value.type = ModLoader::JsonValue::Type::Array;
    return value;
}

ModLoader::JsonValue MakeString(std::string text)
{
    ModLoader::JsonValue value;
    value.type = ModLoader::JsonValue::Type::String;
    value.text = std::move(text);
    return value;
}

ModLoader::JsonValue MakeNumber(int64_t number)
{
    ModLoader::JsonValue value;
    value.type = ModLoader::JsonValue::Type::Number;
    value.text = std::to_string(number);
    return value;
}

void AddMember(ModLoader::JsonValue &object, std::string name, ModLoader::JsonValue value)
{
    object.members.emplace_back(std::move(name), std::move(value));
}

ModLoader::JsonValue JsonStringMap(const std::map<std::string, std::string> &map)
{
    ModLoader::JsonValue object = MakeObject();
    for (const auto &[key, value] : map)
    {
        AddMember(object, key, MakeString(value));
    }
    return object;
}

ModLoader::JsonValue JsonNumberMap(const std::map<std::string, int64_t> &map)
{
    ModLoader::JsonValue object = MakeObject();
    for (const auto &[key, value] : map)
    {
        AddMember(object, key, MakeNumber(value));
    }
    return object;
}

std::string StringField(const ModLoader::JsonValue &object, std::string_view key)
{
    const ModLoader::JsonValue *value = object.Find(key);
    return value && value->type == ModLoader::JsonValue::Type::String ? value->text : std::string{};
}

int64_t NumberField(const ModLoader::JsonValue &object, std::string_view key, int64_t fallback = 0)
{
    const ModLoader::JsonValue *value = object.Find(key);
    if (!value || value->type != ModLoader::JsonValue::Type::Number)
    {
        return fallback;
    }
    int64_t number{};
    auto [end, ec] = std::from_chars(value->text.data(), value->text.data() + value->text.size(), number);
    return ec == std::errc{} && end == value->text.data() + value->text.size() ? number : fallback;
}

std::string EventMessage(const GcEvent &event, uint64_t seq)
{
    ModLoader::JsonValue root = MakeObject();
    AddMember(root, "kind", MakeString("event"));
    AddMember(root, "seq", MakeNumber(static_cast<int64_t>(seq)));
    AddMember(root, "event", MakeString(event.name));
    AddMember(root, "strings", JsonStringMap(event.strings));
    AddMember(root, "numbers", JsonNumberMap(event.numbers));
    return Compact(root);
}
} // namespace

struct GcBridge::State
{
    std::mutex mutex;
    std::set<std::string> subscriptions;
    std::deque<std::string> outbox;
    std::atomic<int> sending{};
    uint64_t seq{};
};

GcBridge::GcBridge() = default;

GcBridge::~GcBridge()
{
    Shutdown();
}

void GcBridge::Init()
{
    if (m_state)
    {
        return;
    }

    m_state = std::make_shared<State>();
    std::shared_ptr<State> state = m_state;

    static constexpr GcEventType types[] = {
        GcEventType::GcMessage, GcEventType::ItemCreated, GcEventType::ItemChanged,
        GcEventType::Purchase, GcEventType::CaseOpened, GcEventType::Craft,
        GcEventType::MatchEnd, GcEventType::InventoryLoad, GcEventType::InventorySave,
        GcEventType::StorePrice,
    };
    for (GcEventType type : types)
    {
        GcEventBus::Get().Subscribe(type, "csforge_bridge", -1000, [state](GcEvent &event) {
            if (state->sending.load(std::memory_order_relaxed) > 0)
            {
                return;
            }

            std::lock_guard lock{ state->mutex };
            if (!state->subscriptions.contains(event.name) || state->outbox.size() >= MaxQueued)
            {
                return;
            }
            state->outbox.push_back(EventMessage(event, ++state->seq));
        });
    }
}

void GcBridge::Shutdown()
{
    if (!m_state)
    {
        return;
    }
    GcEventBus::Get().UnsubscribeMod("csforge_bridge");
    m_state.reset();
    m_itemId = 0;
    m_assembling = false;
    m_reject = false;
    m_chunks.clear();
    m_pending = false;
}

size_t GcBridge::QueuedMessages() const
{
    if (!m_state)
    {
        return 0;
    }
    std::lock_guard lock{ m_state->mutex };
    return m_state->outbox.size();
}

void GcBridge::QueueMessage(std::string message)
{
    if (!m_state)
    {
        return;
    }
    std::lock_guard lock{ m_state->mutex };
    if (m_state->outbox.size() < MaxQueued)
    {
        m_state->outbox.push_back(std::move(message));
    }
}

void GcBridge::StartRequest(uint64_t itemId, Inventory &inventory)
{
    m_chunks.clear();
    m_assembling = true;
    m_reject = false;
    m_requestItem = itemId;

    if (m_itemId == 0)
    {
        if (inventory.HasItem(itemId))
        {
            m_itemId = itemId;
            Platform::Print("CSForge: JS bridge attached to item {}\n", itemId);
        }
        else
        {
            m_reject = true;
            Platform::Print("CSForge: JS bridge request for unknown item {}, ignored\n", itemId);
        }
    }
    else if (m_itemId != itemId)
    {
        m_reject = true;
        Platform::Print("CSForge: JS bridge is attached to item {}, request from {} ignored\n", m_itemId, itemId);
    }
}

void GcBridge::FinishRequest(Inventory &inventory, InventoryChangeMessages &messages)
{
    m_assembling = false;
    const bool reject = m_reject;
    m_reject = false;

    std::string json;
    json.reserve(m_chunks.size() * 2);
    for (uint16_t chunk : m_chunks)
    {
        json.push_back(static_cast<char>(chunk & 0xff));
        json.push_back(static_cast<char>(chunk >> 8));
    }
    m_chunks.clear();
    while (!json.empty() && json.back() == '\0')
    {
        json.pop_back();
    }

    if (reject)
    {
        return;
    }
    ProcessRequest(json, inventory, messages);
}

void GcBridge::ProcessRequest(std::string_view json, Inventory &inventory, InventoryChangeMessages &messages)
{
    (void)inventory;
    (void)messages;

    ModLoader::JsonValue root;
    std::string error;
    if (!ModLoader::ParseJson(json, root, error) || root.type != ModLoader::JsonValue::Type::Object)
    {
        Platform::Print("CSForge: JS bridge request doesn't parse: {}\n", error);
        return;
    }

    const int64_t id = NumberField(root, "id");
    const std::string method = StringField(root, "method");
    const ModLoader::JsonValue *params = root.Find("params");

    const std::shared_ptr<State> responseState = m_state;
    auto respond = [responseState, id](bool ok, ModLoader::JsonValue result, std::string_view reason) {
        if (!responseState)
        {
            return;
        }

        ModLoader::JsonValue message = MakeObject();
        {
            std::lock_guard lock{ responseState->mutex };
            AddMember(message, "seq", MakeNumber(static_cast<int64_t>(++responseState->seq)));
        }
        AddMember(message, "kind", MakeString("response"));
        AddMember(message, "id", MakeNumber(id));
        ModLoader::JsonValue okValue;
        okValue.type = ModLoader::JsonValue::Type::Bool;
        okValue.boolean = ok;
        AddMember(message, "ok", std::move(okValue));
        if (ok)
        {
            AddMember(message, "result", std::move(result));
        }
        else
        {
            AddMember(message, "error", MakeString(std::string{ reason }));
        }

        std::lock_guard lock{ responseState->mutex };
        if (responseState->outbox.size() < MaxQueued)
        {
            responseState->outbox.push_back(Compact(message));
        }
    };

    if (method == "ping")
    {
        ModLoader::JsonValue result = MakeObject();
        ModLoader::JsonValue pong;
        pong.type = ModLoader::JsonValue::Type::Bool;
        pong.boolean = true;
        AddMember(result, "pong", std::move(pong));
        respond(true, std::move(result), {});
        return;
    }

    if (method == "subscribe" || method == "unsubscribe")
    {
        ModLoader::JsonValue result = MakeObject();
        ModLoader::JsonValue events = MakeArray();
        const ModLoader::JsonValue *requested = params ? params->Find("events") : nullptr;
        if (!requested || requested->type != ModLoader::JsonValue::Type::Array)
        {
            respond(false, {}, "params.events has to be an array of event names");
            return;
        }

        {
            std::lock_guard lock{ m_state->mutex };
            for (const ModLoader::JsonValue &item : requested->items)
            {
                if (item.type != ModLoader::JsonValue::Type::String || item.text.empty())
                {
                    continue;
                }
                if (method == "subscribe")
                {
                    m_state->subscriptions.insert(item.text);
                }
                else
                {
                    m_state->subscriptions.erase(item.text);
                }
                events.items.push_back(MakeString(item.text));
            }
        }
        AddMember(result, "events", std::move(events));
        respond(true, std::move(result), {});
        return;
    }

    std::string name = method;
    const ModLoader::JsonValue *arguments = params;
    if (method == "invoke")
    {
        name = params ? StringField(*params, "method") : std::string{};
        arguments = params ? params->Find("params") : nullptr;
    }
    if (name.empty())
    {
        respond(false, {}, "invoke needs a method name");
        return;
    }

    const std::string paramsJson = arguments ? Compact(*arguments) : "{}";
    const int nativeRoute = NativeMods::EnqueueBridge(static_cast<uint64_t>(id), name, paramsJson,
        [respond](uint64_t, bool handled, bool ok, std::string_view resultJson, std::string_view error) mutable {
            if (!handled)
            {
                respond(false, {}, error.empty() ? std::string_view{ "native mod declined the request" } : error);
                return;
            }
            ModLoader::JsonValue result = MakeObject();
            ModLoader::JsonValue nativeResult;
            std::string parseError;
            if (ok && !ModLoader::ParseJson(resultJson, nativeResult, parseError))
            {
                respond(false, {}, "native mod returned invalid JSON");
                return;
            }
            if (ok)
            {
                AddMember(result, "native", std::move(nativeResult));
            }
            respond(ok, std::move(result), error);
        });
    if (nativeRoute > 0)
    {
        return;
    }
    if (nativeRoute < 0)
    {
        respond(false, {}, "native bridge request is invalid, too large, or the queue is full");
        return;
    }

    GcEvent event;
    event.type = GcEventType::Bridge;
    event.strings["method"] = name;
    event.strings["params"] = paramsJson;
    event.strings["result"] = "";
    event.numbers["id"] = id;
    const bool ok = GcEventBus::Get().Emit(event);

    ModLoader::JsonValue result = MakeObject();
    AddMember(result, "strings", JsonStringMap(event.strings));
    AddMember(result, "numbers", JsonNumberMap(event.numbers));
    respond(ok, std::move(result), ok ? std::string_view{} : std::string_view{ "cancelled by an event handler" });
}

bool GcBridge::HandleAttribute(uint64_t itemId, uint32_t attribute, uint32_t value,
    Inventory &inventory, InventoryChangeMessages &messages)
{
    const uint32_t decoded = DecodeAttributeValue(value);

    if (attribute == ChunkAttribute)
    {
        if (decoded == Magic)
        {
            StartRequest(itemId, inventory);
            return true;
        }
        if (m_assembling && itemId == m_requestItem)
        {
            if (m_chunks.size() >= MaxChunks)
            {
                m_reject = true;
                m_chunks.clear();
            }
            else
            {
                m_chunks.push_back(static_cast<uint16_t>(decoded));
            }
            return true;
        }
        return false;
    }

    if (attribute == EndAttribute)
    {
        if (decoded == Ack)
        {
            if (m_pending)
            {
                m_pending = false;
                if (m_state)
                {
                    m_state->sending.fetch_add(1, std::memory_order_relaxed);
                }
                InventoryChangeMessages restored = inventory.SetTransientCustomName(m_itemId, std::nullopt);
                if (m_state)
                {
                    m_state->sending.fetch_sub(1, std::memory_order_relaxed);
                }
                if (HasInventoryChanges(restored))
                {
                    messages = std::move(restored);
                }
            }
            return true;
        }
        if (decoded == Magic)
        {
            if (m_assembling && itemId == m_requestItem)
            {
                FinishRequest(inventory, messages);
            }
            return true;
        }
        return false;
    }

    return false;
}

bool GcBridge::Flush(Inventory &inventory, InventoryChangeMessages &messages)
{
    if (!m_state || m_pending || m_itemId == 0 || !inventory.IsClientSubscribed())
    {
        return false;
    }

    std::string message;
    {
        std::lock_guard lock{ m_state->mutex };
        if (m_state->outbox.empty())
        {
            return false;
        }
        message = std::move(m_state->outbox.front());
        m_state->outbox.pop_front();
    }

    if (!inventory.HasItem(m_itemId))
    {
        Platform::Print("CSForge: JS bridge item {} is gone, waiting for a new request\n", m_itemId);
        m_itemId = 0;
        return false;
    }

    if (m_state)
    {
        m_state->sending.fetch_add(1, std::memory_order_relaxed);
    }
    InventoryChangeMessages changed = inventory.SetTransientCustomName(m_itemId, std::string{ MailboxPrefix } + message);
    if (m_state)
    {
        m_state->sending.fetch_sub(1, std::memory_order_relaxed);
    }

    if (!HasInventoryChanges(changed))
    {
        return false;
    }

    messages = std::move(changed);
    m_pending = true;
    return true;
}
