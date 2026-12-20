#pragma once

// Put into a mod's Panorama code with the placeholder @csforge:bridge_js@.
// GC side: cs2_gc/gc_bridge.cpp. Usage:
//
//   @csforge:bridge_js@
//   CsforgeBridge.Attach();                       // any real item in the inventory
//   CsforgeBridge.Subscribe(['on_purchase'], function () {});
//   CsforgeBridge.On('on_purchase', function (strings, numbers) { ... });
//   CsforgeBridge.Invoke('my_method', { x: 1 }, function (ok, result, error) { ... });
//
// The helper speaks through the item's custom name, so the item shows "CSFB1:{...}" for a
// moment while a message is being handed over; the real name comes back on the ack.
inline constexpr std::string_view BridgeJs = R"CSFORGE_JS(var CsforgeBridge = CsforgeBridge || (function () {
    var PREFIX = 'CSFB1:';
    var MAGIC = 0xFFFE;
    var ACK = 0xFFFD;
    var CHUNK_ATTR = 'upgrade threshold';
    var END_ATTR = 'upgrade level';
    var MAX_CHUNKS = 8192;
    var TIMEOUT = 15;

    var itemId = 0;
    var nextRequest = 1;
    var lastSeq = 0;
    var sending = false;
    var queue = [];
    var pending = {};
    var listeners = {};
    var bound = false;

    function Utf8(text) {
        var out = [];
        for (var i = 0; i < text.length; i++) {
            var code = text.charCodeAt(i);
            if (code >= 0xD800 && code <= 0xDBFF && i + 1 < text.length) {
                var low = text.charCodeAt(i + 1);
                if (low >= 0xDC00 && low <= 0xDFFF) {
                    code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                    i++;
                }
            }
            if (code < 0x80) {
                out.push(code);
            } else if (code < 0x800) {
                out.push(0xC0 | (code >> 6), 0x80 | (code & 0x3F));
            } else if (code < 0x10000) {
                out.push(0xE0 | (code >> 12), 0x80 | ((code >> 6) & 0x3F), 0x80 | (code & 0x3F));
            } else {
                out.push(0xF0 | (code >> 18), 0x80 | ((code >> 12) & 0x3F),
                    0x80 | ((code >> 6) & 0x3F), 0x80 | (code & 0x3F));
            }
        }
        return out;
    }

    function SendRaw(object) {
        if (!itemId) {
            return false;
        }
        var bytes = Utf8(JSON.stringify(object));
        var chunks = [];
        for (var i = 0; i < bytes.length; i += 2) {
            chunks.push((bytes[i] | ((bytes[i + 1] || 0) << 8)) & 0xFFFF);
        }
        if (chunks.length > MAX_CHUNKS) {
            $.Msg('[csforge bridge] request too large\n');
            return false;
        }
        InventoryAPI.SetItemAttributeValueAsync(itemId, CHUNK_ATTR, MAGIC);
        for (var j = 0; j < chunks.length; j++) {
            InventoryAPI.SetItemAttributeValueAsync(itemId, CHUNK_ATTR, chunks[j]);
        }
        InventoryAPI.SetItemAttributeValueAsync(itemId, END_ATTR, MAGIC);
        return true;
    }

    function Pump() {
        if (sending || !queue.length) {
            return;
        }
        var request = queue.shift();
        sending = true;
        if (!SendRaw(request)) {
            sending = false;
            var waiter = pending[request.id];
            delete pending[request.id];
            if (waiter && waiter.callback) {
                waiter.callback(false, {}, 'the bridge has no item (call CsforgeBridge.Attach first)');
            }
            Pump();
        }
    }

    function Ack() {
        if (itemId) {
            InventoryAPI.SetItemAttributeValueAsync(itemId, END_ATTR, ACK);
        }
    }

    function Poll() {
        if (!itemId) {
            return;
        }
        var name = '';
        try {
            name = InventoryAPI.GetItemNameCustomized(itemId);
        } catch (error) {
            return;
        }
        if (!name || name.substring(0, PREFIX.length) !== PREFIX) {
            return;
        }

        var message;
        try {
            message = JSON.parse(name.substring(PREFIX.length));
        } catch (error) {
            $.Msg('[csforge bridge] bad message: ' + error + '\n');
            Ack();
            return;
        }

        Ack();
        if (message.kind === 'event') {
            if (typeof message.seq === 'number') {
                if (message.seq <= lastSeq) {
                    return;
                }
                lastSeq = message.seq;
            }
            var handlers = listeners[message.event] || [];
            for (var i = 0; i < handlers.length; i++) {
                try {
                    handlers[i](message.strings || {}, message.numbers || {});
                } catch (error) {
                    $.Msg('[csforge bridge] ' + message.event + ' handler: ' + error + '\n');
                }
            }
            return;
        }

        if (message.kind === 'response') {
            var waiter = pending[message.id];
            if (!waiter) {
                return;
            }
            delete pending[message.id];
            if (typeof message.seq === 'number' && message.seq > lastSeq) {
                lastSeq = message.seq;
            }
            sending = false;
            if (waiter.callback) {
                try {
                    waiter.callback(!!message.ok, message.result || {}, message.error || '');
                } catch (error) {
                    $.Msg('[csforge bridge] response handler: ' + error + '\n');
                }
            }
            Pump();
        }
    }

    function Request(method, params, callback) {
        var id = nextRequest++;
        queue.push({ id: id, method: method, params: params || {} });
        pending[id] = { callback: callback };
        $.Schedule(TIMEOUT, function () {
            if (!pending[id]) {
                return;
            }
            delete pending[id];
            sending = false;
            if (callback) {
                callback(false, {}, 'bridge timeout');
            }
            Pump();
        });
        Pump();
        return id;
    }

    function FindItem() {
        var categories = ['secondary', 'smg', 'rifle', 'heavy', 'melee', 'clothing_hands', 'musickit', 'customplayer',
            'weapon_case', 'sticker_capsule', 'tool', 'sticker', 'patch', 'keychain', 'spray0', 'flair0'];
        var fallback = 0;
        for (var c = 0; c < categories.length; c++) {
            try {
                InventoryAPI.SetInventorySortAndFilters('inv_sort_rarity', false, categories[c] + ',is_rental:false', '', '');
                var count = InventoryAPI.GetInventoryCount();
                for (var i = 0; i < count; i++) {
                    var id = InventoryAPI.GetInventoryItemIDByIndex(i);
                    if (!id || !InventoryAPI.IsValidItemID(id) || InventoryAPI.IsFauxItemID(id)
                        || (typeof InventoryAPI.IsRental === 'function' && InventoryAPI.IsRental(id))) {
                        continue;
                    }
                    if (typeof InventoryAPI.HasCustomName !== 'function' || !InventoryAPI.HasCustomName(id)) {
                        return id;
                    }
                    if (!fallback) {
                        fallback = id;
                    }
                }
            } catch (error) {
                // a category this build doesn't have
            }
        }
        return fallback;
    }

    function Attach(id) {
        itemId = id || FindItem();
        if (!itemId) {
            $.Msg('[csforge bridge] no real item in the inventory to use as the mailbox\n');
            return 0;
        }
        if (!bound) {
            bound = true;
            $.RegisterForUnhandledEvent('PanoramaComponent_MyPersona_InventoryUpdated', Poll);
        }
        return itemId;
    }

    function On(event, handler) {
        if (!listeners[event]) {
            listeners[event] = [];
        }
        listeners[event].push(handler);
        return function () {
            var handlers = listeners[event] || [];
            var at = handlers.indexOf(handler);
            if (at >= 0) {
                handlers.splice(at, 1);
            }
        };
    }

    return {
        Attach: Attach,
        Item: function () { return itemId; },
        On: On,
        Ping: function (callback) { return Request('ping', {}, callback); },
        Subscribe: function (events, callback) { return Request('subscribe', { events: events }, callback); },
        Unsubscribe: function (events, callback) { return Request('unsubscribe', { events: events }, callback); },
        Invoke: function (method, params, callback) { return Request('invoke', { method: method, params: params || {} }, callback); },
        Call: function (method, params, callback) { return Request(method, params || {}, callback); }
    };
})();
)CSFORGE_JS";
