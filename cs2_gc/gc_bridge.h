#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

class Inventory;
struct InventoryChangeMessages;
struct GcEvent;

// Two-way JS <-> GC bridge over the inventory the client already has.
//
// JS -> GC: InventoryAPI.SetItemAttributeValueAsync(itemId, "upgrade threshold", value) with a
// magic start, then 16-bit chunks of UTF-8 JSON, then "upgrade level" with the magic end. Values
// can arrive as integers or as float bits (the game does both), so both are decoded.
//
// GC -> JS: the item's CustomName is temporarily set to "CSFB1:" + JSON (in memory only, never
// saved to inventory.txt); the helper reads it with InventoryAPI.GetItemNameCustomized and sends
// one "upgrade level" ack. Then the original name comes back.
//
// Requests: subscribe/unsubscribe to GC events, invoke (an on_bridge event that mods handle in
// events.json, strings["result"] goes back), and ping.
class GcBridge
{
public:
    GcBridge();
    ~GcBridge();

    GcBridge(const GcBridge &) = delete;
    GcBridge &operator=(const GcBridge &) = delete;

    // subscribes to the GC event bus; call once when the client GC starts
    void Init();
    void Shutdown();

    // true if the attribute belongs to the bridge, the upgrader must not see it
    bool HandleAttribute(uint64_t itemId, uint32_t attribute, uint32_t value,
        Inventory &inventory, InventoryChangeMessages &messages);

    // sends at most one queued message; true if messages has changes to send
    bool Flush(Inventory &inventory, InventoryChangeMessages &messages);

    bool HasPendingMessage() const { return m_pending; }
    size_t QueuedMessages() const;
    uint64_t BoundItem() const { return m_itemId; }

private:
    struct State;
    std::shared_ptr<State> m_state;

    uint64_t m_itemId{};
    uint64_t m_requestItem{};
    bool m_assembling{};
    bool m_reject{};
    std::vector<uint16_t> m_chunks;

    bool m_pending{};

    void StartRequest(uint64_t itemId, Inventory &inventory);
    void FinishRequest(Inventory &inventory, InventoryChangeMessages &messages);
    void ProcessRequest(std::string_view json, Inventory &inventory, InventoryChangeMessages &messages);
    void QueueMessage(std::string message);
};
