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
        { category: 'containers', name: 'Steel barrel', model: 'models/props/containers/barrels/steel_drum_barrel_01a.vmdl' },
        { category: 'containers', name: 'Rusty barrel', model: 'models/props/de_dust/dust_rusty_barrel.vmdl' },
        { category: 'containers', name: 'Plastic barrel', model: 'models/de_overpass/construction/plastic_barrel/plastic_barrel_1.vmdl' },
        { category: 'containers', name: 'Plastic crate', model: 'models/de_overpass/junk/plastic_crate/plastic_crate_01.vmdl' },
        { category: 'containers', name: 'Cardboard box', model: 'models/de_overpass/overpass_cardboard_box/overpass_cardboard_box_01.vmdl' },
        { category: 'containers', name: 'CS2 case', model: 'models/props/crates/cs2_drop_crate_01.vmdl' },
        { category: 'containers', name: 'Arms Deal case', model: 'models/props/crates/csgo_drop_crate_armsdeal1.vmdl' },
        { category: 'containers', name: 'Case (series 33)', model: 'models/props/crates/csgo_drop_crate_community_33.vmdl' },

        { category: 'furniture', name: 'Wooden chair', model: 'models/cs_italy/seating/chair/wood_chair_1.vmdl' },
        { category: 'furniture', name: 'School chair', model: 'models/de_overpass/chair/school_chair_1.vmdl' },
        { category: 'furniture', name: 'Patio table', model: 'models/cs_italy/seating/patio/italy_patio_table.vmdl' },
        { category: 'furniture', name: 'Cache table', model: 'models/de_cache_s2/table_01/ch2_table_01.vmdl' },
        { category: 'furniture', name: 'Bar table', model: 'models/de_inferno/inferno_winebar_interior_01/inferno_winebar_standingtable_01.vmdl' },
        { category: 'furniture', name: 'Dumpster', model: 'models/cs_italy/props/dumpster/italy_dumpster_1.vmdl' },

        { category: 'electronics', name: 'CRT TV', model: 'models/generic/tv_crt_01/tv_crt_01.vmdl' },
        { category: 'electronics', name: 'VHS TV', model: 'models/generic/tv_crt_vhs_combo_01/tv_crt_vhs_combo_01.vmdl' },
        { category: 'electronics', name: 'Retro computer', model: 'models/generic/retro_computer_01/retro_computer_01.vmdl' },
        { category: 'electronics', name: 'Retro monitor', model: 'models/generic/retro_monitor_01/retro_monitor_01.vmdl' },
        { category: 'electronics', name: 'Office monitor', model: 'models/props/cs_office/computer_monitor.vmdl' },

        { category: 'food', name: 'Chicken', model: 'models/chicken/chicken.vmdl' },
        { category: 'food', name: 'Watermelon', model: 'models/food/fruits/watermelon01a.vmdl' },
        { category: 'food', name: 'Melon', model: 'models/cs_italy/italy_food_melon/italy_food_melon.vmdl' },
        { category: 'food', name: 'Bananas', model: 'models/cs_italy/italy_food_bananas/italy_food_bananas.vmdl' },
        { category: 'food', name: 'Orange', model: 'models/cs_italy/italy_food_orange/italy_food_orange.vmdl' },
        { category: 'food', name: 'Bread', model: 'models/food/bread/bread01a.vmdl' },

        { category: 'misc', name: 'Soccer ball', model: 'models/props/de_dust/hr_dust/dust_soccerball/dust_soccer_ball001.vmdl' },
        { category: 'misc', name: 'Traffic cone', model: 'models/de_overpass/construction/traffic_cone_1.vmdl' },
        { category: 'misc', name: 'Fire extinguisher', model: 'models/generic/fire_extinguisher_01/fire_extinguisher_01.vmdl' },
        { category: 'misc', name: 'Cinder block', model: 'models/cs_italy/props/rubble/cinder_block_01.vmdl' },
        { category: 'misc', name: 'Mug', model: 'models/food/dishes/interior_cup_mug_001.vmdl' }
    ];

    const state = { open: false, category: 0, selected: 0, note: '' };
    let overlay = null;
    let ui = null;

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
        // CS2's current entity console path: old prop_physics_create is not reliable any more.
        const entity = prop.entity || 'prop_physics_multiplayer';
        return 'ent_create ' + entity + ' { "model" "' + prop.model + '" }';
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

    function UpdateFooter() {
        if (!ui) {
            return;
        }
        const list = CurrentProps();
        const prop = list[state.selected];
        ui.status.text = state.note || ('Q / Esc — close · ← → ↑ ↓ — select · Enter — spawn · 1–5 — category');
        ui.model.text = prop ? 'Model: ' + prop.model : '';
    }

    function Render() {
        if (!overlay) {
            return;
        }
        overlay.RemoveAndDeleteChildren();
        ui = {};

        const windowPanel = Box(overlay, 'down', {
            width: '860px',
            height: '430px',
            horizontalAlign: 'center',
            verticalAlign: 'center',
            backgroundColor: '#181a1df2',
            border: '1px solid #ffffff25',
            borderRadius: '6px',
            padding: '16px'
        });

        const header = Box(windowPanel, 'right', { width: '100%', height: '34px', margin: '0px 0px 2px 0px' });
        Text(header, 'PROP SPAWN MENU', { fontSize: '24px', color: '#e8840c', margin: '0px 12px 0px 0px' });
        Text(header, 'Q menu · props only', { fontSize: '15px', color: '#ffffff77', verticalAlign: 'center', margin: '6px 0px 0px 0px' });

        const tabs = Box(windowPanel, 'right', { width: '100%', height: '34px', margin: '0px 0px 8px 0px' });
        for (let c = 0; c < CATEGORIES.length; c++) {
            const active = c === state.category;
            const button = $.CreatePanel('Button', tabs, '');
            Style(button, {
                width: '150px',
                height: '30px',
                margin: '0px 6px 0px 0px',
                padding: '2px 8px',
                backgroundColor: active ? '#e8840c' : '#ffffff14',
                border: active ? '1px solid #ffb35c' : '1px solid #ffffff22',
                borderRadius: '4px'
            });
            const label = $.CreatePanel('Label', button, '');
            label.text = (c + 1) + '. ' + CATEGORIES[c].title;
            Style(label, { fontSize: '15px', color: active ? '#17191c' : '#ffffffcc', horizontalAlign: 'center', verticalAlign: 'center' });
            (function (index) {
                button.SetPanelEvent('onactivate', function () { SelectCategory(index); });
            })(c);
        }

        const list = CurrentProps();
        if (state.selected < 0 || state.selected >= list.length) {
            state.selected = 0;
        }
        const grid = Box(windowPanel, 'right-wrap', {
            width: '100%',
            height: 'fill-parent-flow(1.0)',
            overflow: 'squish scroll'
        });
        for (let i = 0; i < list.length; i++) {
            const selected = i === state.selected;
            const tile = $.CreatePanel('Button', grid, '');
            Style(tile, {
                width: '196px',
                height: '64px',
                margin: '4px',
                padding: '4px 8px',
                flowChildren: 'down',
                backgroundColor: selected ? '#e8840c26' : '#ffffff10',
                border: selected ? '2px solid #e8840c' : '1px solid #ffffff1f',
                borderRadius: '4px'
            });
            const name = $.CreatePanel('Label', tile, '');
            name.text = list[i].name;
            Style(name, { fontSize: '16px', color: selected ? '#ffd7a8' : '#ffffffdd', width: '100%', textAlign: 'center', textOverflow: 'shrink' });
            const hint = $.CreatePanel('Label', tile, '');
            hint.text = selected ? 'Enter / click — spawn' : ' ';
            Style(hint, { fontSize: '11px', color: '#ffffff66', width: '100%', textAlign: 'center', textOverflow: 'shrink' });
            (function (index) {
                tile.SetPanelEvent('onactivate', function () {
                    state.selected = index;
                    SpawnSelected();
                    $.Schedule(0.0, Render);
                });
            })(i);
        }

        const footer = Box(windowPanel, 'down', { width: '100%', height: '42px', margin: '6px 0px 0px 0px' });
        ui.status = Text(footer, '', { fontSize: '14px', color: '#ffffffaa' });
        ui.model = Text(footer, '', { fontSize: '12px', color: '#ffffff66' });
        UpdateFooter();
    }

    function Open() {
        EnsureOverlay();
        state.open = true;
        state.note = '';
        overlay.visible = true;
        Render();
        $.Msg(TAG + 'opened\n');
    }

    function Close() {
        state.open = false;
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
            Close();
        }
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
        State: function () { return state; }
    };
})();
