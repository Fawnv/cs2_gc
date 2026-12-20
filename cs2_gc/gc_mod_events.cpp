#include "stdafx.h"
#include "gc_mod_events.h"
#include "gc_events.h"
#include "mod_json.h"
#include "mod_loader.h"
#include "platform.h"

#include <stdexcept>

namespace
{
struct EventAction
{
    std::string type;
    std::string field;
    std::string from;
    std::string to;
    std::string value;
    int64_t number{};
};

std::string ReadText(const std::string &path)
{
    std::string text;
    FILE *file = Platform::OpenFile(path, "rb");
    if (!file) return text;
    char buffer[16384];
    size_t count;
    while ((count = fread(buffer, 1, sizeof(buffer), file)) > 0) text.append(buffer, count);
    fclose(file);
    return text;
}

std::string StringField(const ModLoader::JsonValue &object, std::string_view key)
{
    const ModLoader::JsonValue *value = object.Find(key);
    return value && value->type == ModLoader::JsonValue::Type::String ? value->text : std::string{};
}

int64_t NumberField(const ModLoader::JsonValue &object, std::string_view key, int64_t fallback = 0)
{
    const ModLoader::JsonValue *value = object.Find(key);
    if (!value || value->type != ModLoader::JsonValue::Type::Number) return fallback;
    int64_t number{};
    auto [end, ec] = std::from_chars(value->text.data(), value->text.data() + value->text.size(), number);
    return ec == std::errc{} && end == value->text.data() + value->text.size() ? number : fallback;
}

std::vector<EventAction> ParseActions(const ModLoader::JsonValue &handler)
{
    std::vector<EventAction> actions;
    const ModLoader::JsonValue *array = handler.Find("actions");
    if (!array || array->type != ModLoader::JsonValue::Type::Array) return actions;
    for (const ModLoader::JsonValue &item : array->items)
    {
        if (item.type != ModLoader::JsonValue::Type::Object) continue;
        EventAction action;
        action.type = StringField(item, "type");
        action.field = StringField(item, "field");
        action.from = StringField(item, "from");
        action.to = StringField(item, "to");
        action.value = StringField(item, "value");
        action.number = NumberField(item, "number", NumberField(item, "value", 0));
        if (!action.type.empty()) actions.push_back(std::move(action));
    }
    return actions;
}

void ApplyAction(const EventAction &action, GcEvent &event)
{
    if (action.type == "cancel")
    {
        event.cancelled = true;
    }
    else if (action.type == "set_number")
    {
        if (action.field.empty()) throw std::runtime_error("set_number without field");
        event.numbers[action.field] = action.number;
    }
    else if (action.type == "add_number")
    {
        if (action.field.empty()) throw std::runtime_error("add_number without field");
        event.numbers[action.field] += action.number;
    }
    else if (action.type == "set_string")
    {
        if (action.field.empty()) throw std::runtime_error("set_string without field");
        event.strings[action.field] = action.value;
    }
    else if (action.type == "replace_string")
    {
        if (action.field.empty() || action.from.empty()) throw std::runtime_error("replace_string needs field and from");
        auto it = event.strings.find(action.field);
        if (it == event.strings.end()) throw std::runtime_error("replace_string field is missing");
        size_t position = 0;
        bool replaced = false;
        while ((position = it->second.find(action.from, position)) != std::string::npos)
        {
            it->second.replace(position, action.from.size(), action.to);
            position += action.to.size();
            replaced = true;
        }
        if (!replaced) throw std::runtime_error("replace_string text wasn't found");
    }
    else
    {
        throw std::runtime_error("unknown event action " + action.type);
    }
}
}

void LoadModEvents()
{
    static bool loaded = false;
    if (loaded) return;
    loaded = true;

    for (const ModLoader::ModInfo &mod : ModLoader::ListMods())
    {
        if (!mod.enabled || mod.blocked) continue;
        const std::string path = Platform::DataPath("mods") + "/" + mod.folder + "/events.json";
        std::string text = ReadText(path);
        if (text.empty()) continue;

        ModLoader::JsonValue root;
        std::string error;
        if (!ModLoader::ParseJson(text, root, error) || root.type != ModLoader::JsonValue::Type::Object)
        {
            Platform::Print("CSForge: {}: events.json doesn't parse: {}\n", mod.folder, error);
            continue;
        }
        const ModLoader::JsonValue *handlers = root.Find("handlers");
        if (!handlers || handlers->type != ModLoader::JsonValue::Type::Array)
        {
            Platform::Print("CSForge: {}: events.json needs a \"handlers\" array\n", mod.folder);
            continue;
        }
        for (const ModLoader::JsonValue &handler : handlers->items)
        {
            if (handler.type != ModLoader::JsonValue::Type::Object) continue;
            const std::string eventName = StringField(handler, "event");
            GcEventType type{};
            if (!GcEventTypeFromName(eventName, type))
            {
                Platform::Print("CSForge: {}: events.json has unknown event \"{}\"\n", mod.folder, eventName);
                continue;
            }
            const int priority = static_cast<int>(NumberField(handler, "priority", 0));
            auto actions = ParseActions(handler);
            if (actions.empty()) continue;
            GcEventBus::Get().Subscribe(type, mod.folder, priority, [mod, actions](GcEvent &event) {
                for (const EventAction &action : actions) ApplyAction(action, event);
            });
            Platform::Print("CSForge: {}: event handler {} (priority {})\n", mod.folder, eventName, priority);
        }
    }
}
