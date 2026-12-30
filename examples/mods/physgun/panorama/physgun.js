@csforge:bridge_js@
// CSForge mod: physgun HUD hint. The native physgun DLL owns grabbing,
// freezing, hold distance and rotation; this layer only polls physgun.status
// over the bridge and draws one small label. No key binds live here (P/LMB/RMB
// are polled by the DLL) so there is exactly one owner of the input state.
var CsgPhysgun = (function () {
    const TAG = '[csg physgun] ';
    const POLL_SECONDS = 0.5;

    let label = null;
    let lastText = null;
    let lastError = '';
    let statusPending = false;

    function InMatch() {
        try {
            if (typeof GameStateAPI === 'undefined') {
                return true;
            }
            return GameStateAPI.IsLocalPlayerPlayingMatch();
        }
        catch (e) {
            return false;
        }
    }

    function EnsureLabel() {
        if (label) {
            return;
        }
        let root = $.GetContextPanel();
        while (root.GetParent()) {
            root = root.GetParent();
        }
        label = $.CreatePanel('Label', root, 'CsgPhysgunLabel');
        label.hittest = false;
        label.style.horizontalAlign = 'right';
        label.style.verticalAlign = 'bottom';
        label.style.margin = '0px 24px 84px 0px';
        label.style.padding = '6px 10px';
        label.style.backgroundColor = '#101216b3';
        label.style.border = '1px solid #ffffff22';
        label.style.borderRadius = '4px';
        label.style.color = '#ffffffdd';
        label.style.fontSize = '14px';
        label.visible = false;
    }

    function SetText(text) {
        EnsureLabel();
        if (text !== lastText) {
            lastText = text;
            label.text = text;
        }
        label.visible = !!text;
    }

    function StatusText(result) {
        if (result.state === 'held') {
            return (result.held_player ? 'Physgun holding player #' : 'Physgun holding prop #') + result.held_index
                + ' · wheel / PgUp / PgDn — distance ' + Math.round(result.hold_distance || 0)
                + (result.held_player ? ' · RMB — release' : ' · RMB — freeze · hold R and move the mouse');
        }
        if (result.state === 'idle') {
            return 'Physgun ready · LMB — grab · RMB — freeze'
                + (result.equipment_mode ? '' : ' · P — disable');
        }
        if (result.state === 'not_ready') {
            return 'Physgun: engine unavailable' + (result.reason ? ' (' + result.reason + ')' : '');
        }
        return result.equipment_mode ? '' : 'Physgun off · P — enable';
    }

    function Poll() {
        $.Schedule(POLL_SECONDS, Poll);
        if (!InMatch()) {
            if (label) {
                label.visible = false;
            }
            return;
        }
        if (statusPending) {
            return;
        }
        try {
            if (typeof CsforgeBridge === 'undefined') {
                SetText('Physgun: CSForge bridge unavailable');
                return;
            }
            if (!CsforgeBridge.Item() && !CsforgeBridge.Attach()) {
                SetText('Physgun: no bridge item');
                return;
            }
            statusPending = true;
            CsforgeBridge.Invoke('physgun.status', {}, function (ok, result, error) {
                statusPending = false;
                if (!InMatch()) {
                    return;
                }
                const status = result && result.native;
                if (!ok || !status || typeof status.state !== 'string') {
                    const reason = error || 'response has no native status';
                    if (reason !== lastError) {
                        lastError = reason;
                        $.Msg(TAG + 'status failed: ' + reason + '\n');
                    }
                    SetText('Physgun: native mod did not respond (native_mods?)');
                    return;
                }
                lastError = '';
                SetText(StatusText(status));
            });
        }
        catch (e) {
            statusPending = false;
            SetText('Physgun: bridge error');
            $.Msg(TAG + 'poll failed: ' + e + '\n');
        }
    }

    function Install() {
        try {
            $.Schedule(POLL_SECONDS, Poll);
            $.Msg(TAG + 'ready: status label polling (native physgun does the grabbing)\n');
        }
        catch (e) {
            $.Msg(TAG + 'install failed: ' + e + '\n');
        }
    }

    Install();

    return {
        PollNow: Poll,
        Text: function () { return lastText; }
    };
})();
