#pragma once

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

// GC-side event bus for CSForge mods. Mod handlers can observe and change event fields;
// setting cancelled stops later handlers and tells the caller to cancel its result.
enum class GcEventType
{
    GcMessage,
    ItemCreated,
    ItemChanged,
    Purchase,
    CaseOpened,
    Craft,
    MatchEnd,
    InventoryLoad,
    InventorySave,
    StorePrice,
    Bridge,
};

const char *GcEventName(GcEventType type);
bool GcEventTypeFromName(std::string_view name, GcEventType &out);

struct GcEvent
{
    GcEventType type{};
    std::string name;
    std::map<std::string, std::string> strings;
    std::map<std::string, int64_t> numbers;
    bool cancelled{};
};

using GcEventHandler = std::function<void(GcEvent &)>;

class GcEventBus
{
public:
    static GcEventBus &Get();

    void Subscribe(GcEventType type, std::string mod, int priority, GcEventHandler handler);
    void UnsubscribeMod(std::string_view mod);
    // true if the event wasn't cancelled. A handler that throws or runs past the timeout is
    // disabled, logged, and doesn't affect the other handlers or the GC.
    bool Emit(GcEvent &event);
    size_t HandlerCount(GcEventType type) const;
    void Reset();
    void SetHandlerTimeout(std::chrono::milliseconds timeout);

private:
    struct HandlerEntry
    {
        uint64_t id{};
        std::string mod;
        int priority{};
        GcEventHandler handler;
        bool disabled{};
    };

    mutable std::mutex m_mutex;
    std::map<GcEventType, std::vector<std::shared_ptr<HandlerEntry>>> m_handlers;
    uint64_t m_nextId{};
    std::chrono::milliseconds m_timeout{ 250 };
};
