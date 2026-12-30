@csforge:bridge_js@
// CSForge mod: GMod-style Q menu with prop spawning only.
// Injected into panorama/scripts/hud/hudmoney.vts_c right after "use strict";
var CsgPropMenu = (function () {
    const TAG = '[csg prop menu] ';
    const COLUMNS = 4;
    const PROPS_PER_ROW = COLUMNS;
    const CATEGORIES = [
        { id: 'containers', title: 'Containers' },
        { id: 'furniture', title: 'Furniture' },
        { id: 'electronics', title: 'Electronics' },
        { id: 'food', title: 'Food' },
        { id: 'misc', title: 'Miscellaneous' }
    ];
    // every path was checked against pak01_dir.vpk; the game command wants the .vmdl name
    const PROPS = [
        { category: 'containers', name: 'Steel barrel', icon: 'drum', tint: '#a4bfce', model: 'models/props/containers/barrels/steel_drum_barrel_01a.vmdl' },
        { category: 'containers', name: 'Rusty barrel', icon: 'drum', tint: '#c46a42', model: 'models/props/de_dust/dust_rusty_barrel.vmdl' },
        { category: 'containers', name: 'Plastic barrel', icon: 'drum', tint: '#4399eb', model: 'models/de_overpass/construction/plastic_barrel/plastic_barrel_1.vmdl' },
        { category: 'containers', name: 'Plastic crate', icon: 'crate', tint: '#51b998', model: 'models/de_overpass/junk/plastic_crate/plastic_crate_01.vmdl' },
        { category: 'containers', name: 'Cardboard box', icon: 'box', tint: '#c99861', model: 'models/de_overpass/overpass_cardboard_box/overpass_cardboard_box_01.vmdl' },
        { category: 'containers', name: 'CS2 case', icon: 'case', tint: '#f9b83b', model: 'models/props/crates/cs2_drop_crate_01.vmdl' },
        { category: 'containers', name: 'Arms Deal case', icon: 'case', tint: '#84ae85', model: 'models/props/crates/csgo_drop_crate_armsdeal1.vmdl' },
        { category: 'containers', name: 'Case (series 33)', icon: 'case', tint: '#b58aec', model: 'models/props/crates/csgo_drop_crate_community_33.vmdl' },

        { category: 'furniture', name: 'Wooden chair', icon: 'chair', tint: '#c58c59', model: 'models/cs_italy/seating/chair/wood_chair_1.vmdl' },
        { category: 'furniture', name: 'School chair', icon: 'chair', tint: '#72aec4', model: 'models/de_overpass/chair/school_chair_1.vmdl' },
        { category: 'furniture', name: 'Patio table', icon: 'table', tint: '#eab978', model: 'models/cs_italy/seating/patio/italy_patio_table.vmdl' },
        { category: 'furniture', name: 'Cache table', icon: 'table', tint: '#9a745d', model: 'models/de_cache_s2/table_01/ch2_table_01.vmdl' },
        { category: 'furniture', name: 'Bar table', icon: 'table', tint: '#e5aa70', model: 'models/de_inferno/inferno_winebar_interior_01/inferno_winebar_standingtable_01.vmdl' },
        { category: 'furniture', name: 'Dumpster', icon: 'box', tint: '#6fac91', model: 'models/cs_italy/props/dumpster/italy_dumpster_1.vmdl' },

        { category: 'electronics', name: 'CRT TV', icon: 'tv', tint: '#c89563', model: 'models/generic/tv_crt_01/tv_crt_01.vmdl' },
        { category: 'electronics', name: 'VHS TV', icon: 'tv', tint: '#8299ae', model: 'models/generic/tv_crt_vhs_combo_01/tv_crt_vhs_combo_01.vmdl' },
        { category: 'electronics', name: 'Retro computer', icon: 'screen', tint: '#bfd1c9', model: 'models/generic/retro_computer_01/retro_computer_01.vmdl' },
        { category: 'electronics', name: 'Retro monitor', icon: 'screen', tint: '#e5cfaa', model: 'models/generic/retro_monitor_01/retro_monitor_01.vmdl' },
        { category: 'electronics', name: 'Office monitor', icon: 'screen', tint: '#7eace1', model: 'models/props/cs_office/computer_monitor.vmdl' },

        { category: 'food', name: 'Chicken', icon: 'chicken', tint: '#f1dfbc', model: 'models/chicken/chicken.vmdl' },
        { category: 'food', name: 'Watermelon', icon: 'melon', tint: '#62c787', model: 'models/food/fruits/watermelon01a.vmdl' },
        { category: 'food', name: 'Melon', icon: 'melon', tint: '#a4db85', model: 'models/cs_italy/italy_food_melon/italy_food_melon.vmdl' },
        { category: 'food', name: 'Bananas', icon: 'banana', tint: '#ffd65e', model: 'models/cs_italy/italy_food_bananas/italy_food_bananas.vmdl' },
        { category: 'food', name: 'Orange', icon: 'fruit', tint: '#ff9442', model: 'models/cs_italy/italy_food_orange/italy_food_orange.vmdl' },
        { category: 'food', name: 'Bread', icon: 'bread', tint: '#e2a15b', model: 'models/food/bread/bread01a.vmdl' },

        { category: 'misc', name: 'Soccer ball', icon: 'ball', tint: '#e2edf8', model: 'models/props/de_dust/hr_dust/dust_soccerball/dust_soccer_ball001.vmdl' },
        { category: 'misc', name: 'Traffic cone', icon: 'cone', tint: '#ff843d', model: 'models/de_overpass/construction/traffic_cone_1.vmdl' },
        { category: 'misc', name: 'Fire extinguisher', icon: 'bottle', tint: '#ed544d', model: 'models/generic/fire_extinguisher_01/fire_extinguisher_01.vmdl' },
        { category: 'misc', name: 'Cinder block', icon: 'block', tint: '#98a7b3', model: 'models/cs_italy/props/rubble/cinder_block_01.vmdl' },
        { category: 'misc', name: 'Mug', icon: 'cup', tint: '#59cbcb', model: 'models/food/dishes/interior_cup_mug_001.vmdl' }
    ];

    const state = { open: false, category: 0, selected: 0, note: '' };
    let overlay = null;
    let ui = null;
    // Handle returned by UiToolkitAPI.AddDenyInputFlagsToGame while the menu is open.
    // This is the same Panorama API the scoreboard/map-draft screens use to give the
    // player a mouse cursor in a match: while the handle is held, mouse input is
    // denied to the game (no view rotation) and delivered to the HUD panels instead.
    let denyCursorHandle = null;
    let cursorShownViaBridge = false;
    let pauseOpen = false;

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

    function CurrentProps() {
        const out = [];
        const category = CATEGORIES[state.category].id;
        for (let i = 0; i < PROPS.length; i++) {
            if (PROPS[i].category === category) {
                out.push(PROPS[i]);
            }
        }
        return out;
    }

    function Style(target, style) {
        for (const key in style) {
            target.style[key] = style[key];
        }
        return target;
    }

    function Box(parent, flow, style) {
        const panel = $.CreatePanel('Panel', parent, '');
        panel.style.flowChildren = flow;
        return Style(panel, style || {});
    }

    function Text(parent, text, style) {
        const label = $.CreatePanel('Label', parent, '');
        label.text = text;
        return Style(label, Object.assign({ color: '#ffffffdd', fontSize: '17px' }, style || {}));
    }

    function EnsureOverlay() {
        if (overlay) {
            return;
        }
        let root = $.GetContextPanel();
        while (root.GetParent()) {
            root = root.GetParent();
        }
        overlay = $.CreatePanel('Panel', root, 'CsgPropMenuOverlay');
        overlay.hittest = true;
        overlay.hittestchildren = true;
        Style(overlay, {
            width: '100%',
            height: '100%',
            flowChildren: 'none',
            backgroundColor: '#00000066',
            zIndex: '5000'
        });
        overlay.visible = false;
    }

    function UiToolkitAvailable() {
        try {
            return typeof UiToolkitAPI !== 'undefined' && UiToolkitAPI
                && typeof UiToolkitAPI.AddDenyInputFlagsToGame === 'function'
                && typeof UiToolkitAPI.ReleaseDenyInputFlagsToGame === 'function';
        }
        catch (e) {
            return false;
        }
    }

    // Diagnostic note: goes to the game console via $.Msg and, when the native
    // csforge_api mod is loaded, into gc_log.txt (bridge method ui.log).
    // This is how the cursor path is checked from the log after a run.
    function Note(text) {
        const line = TAG + text;
        try {
            $.Msg(line + '\n');
        }
        catch (e) {
        }
        try {
            if (typeof CsforgeBridge !== 'undefined' && CsforgeBridge.Item()) {
                CsforgeBridge.Invoke('ui.log', { note: text }, function () { });
            }
        }
        catch (e) {
        }
    }

    // Fallback when UiToolkitAPI is not exposed in this HUD script: ask the native
    // csforge_api mod (bridge method ui.set_cursor_visible, see
    // examples/native_mods/csforge_api) to show/hide the Win32 cursor. That path
    // needs "native_mods" "1" and the DLL loaded; it is best-effort only.
    function SetCursorVisibleViaBridge(visible) {
        try {
            if (typeof CsforgeBridge === 'undefined') {
                return false;
            }
            if (!CsforgeBridge.Item() && !CsforgeBridge.Attach()) {
                return false;
            }
            CsforgeBridge.Invoke('ui.set_cursor_visible', { visible: !!visible }, function (ok, result, error) {
                if (!ok) {
                    $.Msg(TAG + 'cursor bridge failed: ' + error + '\n');
                }
            });
            return true;
        }
        catch (e) {
            $.Msg(TAG + 'cursor bridge failed: ' + e + '\n');
            return false;
        }
    }

    function CaptureCursor(flag) {
        const handle = UiToolkitAPI.AddDenyInputFlagsToGame(overlay, 'CsgPropMenu', flag);
        Note('UiToolkitAPI ' + flag + ' handle=' + typeof handle + ':' + String(handle));
        return handle === null || handle === undefined || handle === '' || handle === false ? null : handle;
    }

    function ReleaseFallbackCursor() {
        if (cursorShownViaBridge && !pauseOpen && SetCursorVisibleViaBridge(false)) {
            cursorShownViaBridge = false;
        }
    }

    // Show the mouse cursor (visible=true) or give mouse control back to the game.
    // Returns true when a path accepted the request.
    function SetCursorVisible(visible, fromEscape) {
        if (visible) {
            if (pauseOpen) {
                return false;
            }
            if (denyCursorHandle !== null || cursorShownViaBridge) {
                return true;
            }
            if (UiToolkitAvailable()) {
                EnsureOverlay();
                try {
                    // 'CaptureMouse' is the flag the scoreboard screen uses;
                    // 'ShareMouse' (map draft) is the fallback.
                    denyCursorHandle = CaptureCursor('CaptureMouse');
                    if (denyCursorHandle === null) {
                        denyCursorHandle = CaptureCursor('ShareMouse');
                    }
                }
                catch (e) {
                    denyCursorHandle = null;
                    Note('UiToolkitAPI mouse capture threw: ' + e);
                }
            }
            else {
                Note('UiToolkitAPI not available in this HUD context');
            }
            if (denyCursorHandle !== null) {
                return true;
            }
            cursorShownViaBridge = SetCursorVisibleViaBridge(true);
            return cursorShownViaBridge;
        }
        let released = false;
        if (denyCursorHandle !== null && UiToolkitAvailable()) {
            try {
                UiToolkitAPI.ReleaseDenyInputFlagsToGame(denyCursorHandle);
                released = true;
            }
            catch (e) {
                $.Msg(TAG + 'UiToolkitAPI mouse release failed: ' + e + '\n');
            }
            denyCursorHandle = null;
        }
        if (fromEscape && cursorShownViaBridge) {
            // Let the game publish its pause event before returning Win32 cursor control.
            $.Schedule(0.1, function () {
                if (!state.open) {
                    ReleaseFallbackCursor();
                }
            });
        }
        else {
            ReleaseFallbackCursor();
        }
        return released;
    }

    function SelectCategory(index) {
        if (index < 0 || index >= CATEGORIES.length) {
            return;
        }
        state.category = index;
        state.selected = 0;
        state.note = '';
        Render();
    }

    function SpawnCommand(prop) {
        // Solid, server-side physics keeps the model's collider active for CS2 and Physgun.
        return 'ent_create prop_physics_multiplayer { "model" "' + prop.model
            + '" "physicsmode" "1" "spawnflags" "0" "phys_start_asleep" "0"'
            + ' "forcemotiondisabled" "0" "damagetoenablemotion" "0" "forcetoenablemotion" "0" }';
    }

    function SpawnSelected() {
        const list = CurrentProps();
        if (!list.length) {
            return;
        }
        const prop = list[Math.max(0, Math.min(list.length - 1, state.selected))];
        state.note = 'Spawn: ' + prop.name;
        UpdateFooter();
        try {
            // sv_cheats is a server cvar; give the server a tick to apply it before ent_create.
            GameInterfaceAPI.ConsoleCommand('sv_cheats 1');
        }
        catch (e) {
            state.note = 'Error: ' + e;
            $.Msg(TAG + 'sv_cheats failed: ' + e + '\n');
            UpdateFooter();
            return;
        }
        $.Schedule(0.05, function () {
            try {
                GameInterfaceAPI.ConsoleCommand(SpawnCommand(prop));
                state.note = 'Spawned: ' + prop.name;
            }
            catch (e) {
                state.note = 'Error: ' + e;
                $.Msg(TAG + 'spawn failed: ' + e + '\n');
            }
            UpdateFooter();
        });
    }

    const accent = '#bcf56b';
    const muted = '#abb4bd';
    const fill = 'fill-parent-flow(1.0)';

    function Button(parent, style, hover, activate) {
        const button = Style($.CreatePanel('Button', parent, ''), style);
        button.SetPanelEvent('onmouseover', function () { button.style.backgroundColor = hover; });
        button.SetPanelEvent('onmouseout', function () { button.style.backgroundColor = style.backgroundColor; });
        button.SetPanelEvent('onactivate', activate);
        return button;
    }

    // Small silhouettes drawn in a 64 x 56 panel, without external HUD assets.
    function Icon(parent, kind, color) {
        const canvas = Box(parent, 'none', { width: '64px', height: '56px', horizontalAlign: 'center', marginTop: '25px', transform: 'scale3d(1.45, 1.45, 1)' });
        canvas.hittest = false;
        canvas.hittestchildren = false;
        const dark = '#17212c';
        function rect(x, y, w, h, ink, radius) {
            Box(canvas, 'none', {
                position: x + 'px ' + y + 'px 0px', width: w + 'px', height: h + 'px',
                backgroundColor: ink || color, borderRadius: (radius || 0) + 'px'
            });
        }
        rect(5, 46, 54, 7, '#00000055', 4);
        if (kind === 'drum') {
            rect(17, 6, 30, 44, color, 4);
            rect(19, 7, 5, 42, '#ffffff38');
            rect(38, 7, 8, 42, '#00000035');
            rect(16, 5, 32, 4, '#ffffff77', 2);
            for (let y = 16; y <= 34; y += 18) {
                rect(16, y, 32, 3, dark);
                rect(14, y + 3, 36, 3);
            }
        } else if (kind === 'crate') {
            rect(9, 15, 46, 30, color, 3);
            rect(6, 12, 52, 6, color, 2);
            rect(10, 18, 44, 3, '#00000040');
            for (let x = 14; x < 50; x += 8) rect(x, 24, 4, 16, dark, 2);
        } else if (kind === 'block') {
            rect(6, 18, 52, 26, color, 2);
            rect(11, 23, 16, 15, dark);
            rect(36, 23, 16, 15, dark);
        } else if (kind === 'chair' || kind === 'table') {
            if (kind === 'chair') rect(14, 5, 5, 24);
            const y = kind === 'chair' ? 26 : 17;
            rect(10, y, 44, 6, color, 2);
            rect(15, y + 6, 5, 43 - y);
            rect(44, y + 6, 5, 43 - y);
        } else if (kind === 'screen' || kind === 'tv') {
            rect(7, 7, 50, 34, color, 4);
            rect(11, 11, kind === 'tv' ? 33 : 42, 26, dark, 2);
            if (kind === 'tv') rect(48, 14, 5, 5, dark, 3);
            rect(28, 41, 8, 5);
            rect(18, 46, 28, 3);
        } else if (kind === 'fruit' || kind === 'ball' || kind === 'melon') {
            const w = kind === 'melon' ? 48 : 38;
            rect(32 - w / 2, 11, w, 38, color, 20);
            if (kind === 'fruit') rect(32, 4, 12, 6, color, 4);
            else rect(24, 21, 16, 16, dark, 8);
        } else if (kind === 'cone' || kind === 'bottle') {
            rect(27, 6, 10, 14);
            rect(21, 17, 22, 28, color, 4);
            rect(21, 25, 22, 5, dark);
            if (kind === 'cone') rect(10, 43, 44, 5);
            else rect(30, 4, 14, 4);
        } else if (kind === 'cup') {
            rect(36, 18, 21, 20, color, 8);
            rect(39, 22, 14, 12, dark, 5);
            rect(11, 13, 33, 32, color, 5);
        } else if (kind === 'bread' || kind === 'banana' || kind === 'chicken') {
            rect(9, 17, 46, 25, color, 13);
            if (kind === 'banana') rect(8, 10, 48, 20, dark, 10);
            if (kind === 'chicken') {
                rect(38, 7, 14, 17, color, 6);
                rect(50, 13, 8, 4);
                rect(30, 40, 4, 9);
            }
            if (kind === 'bread') for (let x = 20; x < 45; x += 10) rect(x, 17, 4, 9, dark);
        } else {
            if (kind === 'case') rect(23, 8, 18, 10, color, 3);
            rect(9, 15, 46, 30, color, 3);
            rect(9, 24, 46, 3, dark);
            rect(9, 27, 46, 18, '#00000026');
            if (kind === 'case') {
                rect(27, 10, 10, 5, dark);
                rect(14, 14, 5, 32, '#00000042');
                rect(45, 14, 5, 32, '#00000042');
                rect(27, 22, 10, 9, dark, 2);
                rect(30, 24, 4, 4, '#ffffffaa');
            } else {
                rect(28, 15, 8, 15, '#f6d79a');
                rect(14, 33, 12, 8, '#fff0d4');
            }
        }
    }

    function UpdateFooter() {
        if (!ui) return;
        const prop = CurrentProps()[state.selected];
        ui.status.text = state.note || (prop ? prop.name : '');
        ui.model.text = prop ? prop.model.split('/').pop() : '';
    }

    function Render() {
        if (!overlay) return;
        overlay.RemoveAndDeleteChildren();
        ui = {};
        const list = CurrentProps();
        if (!list[state.selected]) state.selected = 0;
        const frame = Box(overlay, 'down', {
            width: '1000px', height: '622px', horizontalAlign: 'center', verticalAlign: 'center',
            backgroundColor: '#111519fa', border: '1px solid #40474c', borderRadius: '14px'
        });
        const header = Box(frame, 'right', { width: '100%', height: '84px', padding: '0px 28px' });
        Text(header, 'Q', { backgroundColor: accent, color: '#131b10', fontWeight: 'bold', fontSize: '24px',
            padding: '4px 11px', borderRadius: '8px', verticalAlign: 'center' });
        Text(header, 'Props', { fontSize: '30px', fontWeight: 'bold', marginLeft: '14px', verticalAlign: 'center' });
        Text(header, String(PROPS.length), { width: fill, marginLeft: '10px', color: muted, verticalAlign: 'center' });
        const close = Button(header, { padding: '7px 12px', borderRadius: '6px', backgroundColor: '#272e34',
            verticalAlign: 'center' }, '#404950', function () { Close(false); });
        Text(close, 'Esc    ×', { fontSize: '16px' });

        const tabs = Box(frame, 'right', { width: '100%', height: '46px', padding: '0px 28px' });
        for (let c = 0; c < CATEGORIES.length; c++) {
            const active = c === state.category;
            const tab = Button(tabs, {
                width: fill, height: '100%', flowChildren: 'right', padding: '0px 14px',
                backgroundColor: active ? '#bcf56b12' : '#ffffff00',
                borderBottom: active ? '3px solid #bcf56b' : '3px solid #30373e'
            }, active ? '#bcf56b22' : '#252c32', function () { SelectCategory(c); });
            Text(tab, String(c + 1), { backgroundColor: active ? accent : '#30373e', color: active ? '#141b12' : '#d1d8dd',
                padding: '2px 7px', borderRadius: '4px', fontSize: '14px', verticalAlign: 'center' });
            Text(tab, CATEGORIES[c].title, { color: active ? accent : '#d1d8dd', marginLeft: '10px', verticalAlign: 'center' });
        }

        const grid = Box(frame, 'right-wrap', { width: '100%', height: fill, padding: '16px 22px', overflow: 'squish scroll' });
        for (let i = 0; i < list.length; i++) {
            const selected = i === state.selected;
            const prop = list[i];
            const tile = Button(grid, {
                width: '226px', height: '168px', margin: '6px', flowChildren: 'down',
                backgroundColor: selected ? '#283323' : '#21272e',
                border: selected ? '2px solid #bcf56b' : '2px solid #30383f', borderRadius: '10px'
            }, selected ? '#36452c' : '#323e48', function () {
                state.selected = i;
                SpawnSelected();
                $.Schedule(0.0, Render);
            });
            const art = Box(tile, 'none', { width: '100%', height: '111px',
                backgroundColor: 'gradient( linear, 0% 0%, 0% 100%, from( ' + prop.tint + '20 ), to( #ffffff00 ) )' });
            Icon(art, prop.icon, prop.tint);
            if (selected) Text(art, '✓', { horizontalAlign: 'right', margin: '6px 12px', color: accent, fontSize: '20px' });
            Text(tile, prop.name, { color: selected ? accent : '#eef3f6', width: '100%', height: '44px',
                padding: '0px 6px', textAlign: 'center', textOverflow: 'shrink', fontSize: '17px', marginTop: '5px' });
        }
        const footer = Box(frame, 'right', { width: '100%', height: '82px', padding: '0px 28px',
            backgroundColor: '#191f24', borderTop: '1px solid #30373e' });
        const details = Box(footer, 'down', { width: fill, verticalAlign: 'center', marginRight: '20px' });
        ui.status = Text(details, '', { width: '100%', height: '26px', textOverflow: 'shrink', fontSize: '19px', fontWeight: 'bold' });
        ui.model = Text(details, '', { width: '100%', height: '20px', textOverflow: 'shrink', fontSize: '14px', color: muted });
        Text(footer, 'Select with arrow keys or mouse', { color: muted, fontSize: '15px', verticalAlign: 'center', marginRight: '22px' });
        const spawn = Button(footer, { backgroundColor: accent, padding: '12px 20px', borderRadius: '7px',
            verticalAlign: 'center', flowChildren: 'right' }, '#d4ff98', SpawnSelected);
        Text(spawn, 'Spawn', { color: '#131b10', fontWeight: 'bold' });
        Text(spawn, 'Enter', { color: '#24341a', backgroundColor: '#00000015', fontSize: '14px',
            marginLeft: '16px', padding: '2px 6px', borderRadius: '4px' });
        UpdateFooter();
    }

    function Open() {
        if (pauseOpen) {
            return;
        }
        EnsureOverlay();
        state.open = true;
        state.note = '';
        overlay.visible = true;
        // Unlock the mouse together with the panel, so tiles/tabs are clickable
        // without pressing Esc first. Close() takes the capture back.
        if (!SetCursorVisible(true)) {
            state.note = 'Cursor not unlocked: no UiToolkitAPI and native csforge_api';
        }
        Render();
        $.Msg(TAG + 'opened\n');
    }

    function Close(fromEscape) {
        state.open = false;
        SetCursorVisible(false, fromEscape);
        if (overlay) {
            overlay.visible = false;
        }
    }

    function OnKeyQ() {
        if (!InMatch()) {
            return;
        }
        if (state.open) {
            Close();
        }
        else {
            Open();
        }
    }

    function OnKeyEscape() {
        if (state.open) {
            Close(true);
        }
    }

    function OnPauseShown() {
        pauseOpen = true;
        if (state.open) {
            Close();
        }
    }

    function OnPauseHidden() {
        pauseOpen = false;
        ReleaseFallbackCursor();
    }

    function MoveSelection(delta) {
        if (!state.open) {
            return;
        }
        const list = CurrentProps();
        if (!list.length) {
            return;
        }
        state.selected = (state.selected + delta + list.length) % list.length;
        state.note = '';
        Render();
    }

    function MoveRow(delta) {
        if (!state.open) {
            return;
        }
        const list = CurrentProps();
        if (!list.length) {
            return;
        }
        const next = state.selected + delta * PROPS_PER_ROW;
        if (next >= 0 && next < list.length) {
            state.selected = next;
            state.note = '';
            Render();
        }
    }

    function OnKeyEnter() {
        if (state.open) {
            SpawnSelected();
        }
    }

    function OnNumber(index) {
        return function () {
            if (state.open) {
                SelectCategory(index);
            }
        };
    }

    function Install() {
        try {
            $.RegisterKeyBind('', 'key_q', OnKeyQ);
            $.RegisterKeyBind('', 'key_escape', OnKeyEscape);
            $.RegisterForUnhandledEvent('CSGOShowPauseMenu', OnPauseShown);
            $.RegisterForUnhandledEvent('CSGOHidePauseMenu', OnPauseHidden);
            $.RegisterKeyBind('', 'key_left', function () { MoveSelection(-1); });
            $.RegisterKeyBind('', 'key_right', function () { MoveSelection(1); });
            $.RegisterKeyBind('', 'key_up', function () { MoveRow(-1); });
            $.RegisterKeyBind('', 'key_down', function () { MoveRow(1); });
            $.RegisterKeyBind('', 'key_enter', OnKeyEnter);
            for (let i = 0; i < CATEGORIES.length; i++) {
                $.RegisterKeyBind('', 'key_' + (i + 1), OnNumber(i));
            }
            $.Msg(TAG + 'ready: Q in a match opens the prop spawn menu\n');
        }
        catch (e) {
            $.Msg(TAG + 'install failed: ' + e + '\n');
        }
    }

    Install();

    return {
        Open: Open,
        Close: Close,
        Spawn: SpawnSelected,
        SetCursorVisible: SetCursorVisible,
        State: function () { return state; }
    };
})();
