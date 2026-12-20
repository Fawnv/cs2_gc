#include "stdafx.h"
#include "gc_events.h"
#include "platform.h"

const char *GcEventName(GcEventType type)
{
    switch (type)
    {
    case GcEventType::GcMessage: return "on_gc_message";
    case GcEventType::ItemCreated: return "on_item_created";
    case GcEventType::ItemChanged: return "on_item_changed";
    case GcEventType::Purchase: return "on_purchase";
    case GcEventType::CaseOpened: return "on_case_opened";
    case GcEventType::Craft: return "on_craft";
    case GcEventType::MatchEnd: return "on_match_end";
    case GcEventType::InventoryLoad: return "on_inventory_load";
    case GcEventType::InventorySave: return "on_inventory_save";
    case GcEventType::StorePrice: return "on_store_price";
    case GcEventType::Bridge: return "on_bridge";
    }
    return "unknown";
}

bool GcEventTypeFromName(std::string_view name, GcEventType &out)
{
    static constexpr GcEventType types[] = {
        GcEventType::GcMessage, GcEventType::ItemCreated, GcEventType::ItemChanged,
        GcEventType::Purchase, GcEventType::CaseOpened, GcEventType::Craft,
        GcEventType::MatchEnd, GcEventType::InventoryLoad, GcEventType::InventorySave,
        GcEventType::StorePrice, GcEventType::Bridge,
    };
    for (GcEventType type : types)
    {
        if (name == GcEventName(type))
        {
            out = type;
            return true;
        }
    }
    return false;
}

GcEventBus &GcEventBus::Get()
{
    static GcEventBus bus;
    return bus;
}

void GcEventBus::Subscribe(GcEventType type, std::string mod, int priority, GcEventHandler handler)
{
    if (!handler)
    {
        return;
    }
    auto entry = std::make_shared<HandlerEntry>();
    entry->mod = std::move(mod);
    entry->priority = priority;
    entry->handler = std::move(handler);
    std::lock_guard lock{ m_mutex };
    entry->id = ++m_nextId;
    m_handlers[type].push_back(std::move(entry));
}

void GcEventBus::UnsubscribeMod(std::string_view mod)
{
    std::lock_guard lock{ m_mutex };
    for (auto &[type, handlers] : m_handlers)
    {
        std::erase_if(handlers, [&](const std::shared_ptr<HandlerEntry> &entry) {
            return entry->mod == mod;
        });
    }
}

bool GcEventBus::Emit(GcEvent &event)
{
    if (event.name.empty())
    {
        event.name = GcEventName(event.type);
    }

    std::vector<std::shared_ptr<HandlerEntry>> handlers;
    std::chrono::milliseconds timeout;
    {
        std::lock_guard lock{ m_mutex };
        auto it = m_handlers.find(event.type);
        if (it != m_handlers.end())
        {
            handlers = it->second;
        }
        timeout = m_timeout;
    }
    std::stable_sort(handlers.begin(), handlers.end(), [](const auto &a, const auto &b) {
        if (a->priority != b->priority)
        {
            return a->priority > b->priority;
        }
        return a->id < b->id;
    });

    for (const auto &entry : handlers)
    {
        if (entry->disabled)
        {
            continue;
        }

        const auto start = std::chrono::steady_clock::now();
        std::string error;
        try
        {
            entry->handler(event);
        }
        catch (const std::exception &exception)
        {
            error = exception.what();
        }
        catch (...)
        {
            error = "unknown exception";
        }

        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start);
        if (error.empty() && elapsed > timeout)
        {
            error = std::format("timeout ({} ms > {} ms)", elapsed.count(), timeout.count());
        }
        if (!error.empty())
        {
            entry->disabled = true;
            Platform::Print("CSForge: event {} handler from mod '{}' disabled: {}\n", event.name, entry->mod, error);
        }
        if (event.cancelled)
        {
            break;
        }
    }
    return !event.cancelled;
}

size_t GcEventBus::HandlerCount(GcEventType type) const
{
    std::lock_guard lock{ m_mutex };
    auto it = m_handlers.find(type);
    if (it == m_handlers.end())
    {
        return 0;
    }
    return static_cast<size_t>(std::count_if(it->second.begin(), it->second.end(),
        [](const std::shared_ptr<HandlerEntry> &entry) { return !entry->disabled; }));
}

void GcEventBus::Reset()
{
    std::lock_guard lock{ m_mutex };
    m_handlers.clear();
}

void GcEventBus::SetHandlerTimeout(std::chrono::milliseconds timeout)
{
    std::lock_guard lock{ m_mutex };
    m_timeout = timeout;
}
