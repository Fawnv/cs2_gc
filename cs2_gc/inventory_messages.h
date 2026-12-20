#pragma once

#include "gcsdk_gcmessages.pb.h"
#include "econ_gcmessages.pb.h"

struct SOCacheMessages
{
    std::vector<CMsgSOSingleObject> created;
    std::vector<CMsgSOSingleObject> destroyed;
    CMsgSOMultipleObjects updated;
};

struct InventoryChangeMessages
{
    SOCacheMessages client;
    SOCacheMessages gameServer;

    // client only
    CMsgGCItemCustomizationNotification notification;

    // level or xp changed: the client needs a new CMsgGCCStrike15_v2_MatchmakingGC2ClientHello
    bool levelChanged{};
};

inline bool HasInventoryChanges(const InventoryChangeMessages &messages)
{
    return !messages.client.created.empty() || !messages.client.destroyed.empty()
        || messages.client.updated.objects_modified_size() != 0
        || !messages.gameServer.created.empty() || !messages.gameServer.destroyed.empty()
        || messages.gameServer.updated.objects_modified_size() != 0
        || messages.notification.has_request() || messages.levelChanged;
}
