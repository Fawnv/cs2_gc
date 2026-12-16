import assert from 'node:assert/strict';
import fs from 'node:fs';
import vm from 'node:vm';
import { test } from 'node:test';

const source = fs.readFileSync(new URL('../mods/upgrader/panorama/upgrader.js', import.meta.url), 'utf8');
const row = (def, kit, kind, plain, st = 0, tint = 0) => [def, kit, 3, kind, tint,
    plain, 0, 0, 0, 0, st, 0, 0, 0, 0, 0, 0, 0, 0, 0];
const catalog = [row(7, 44, 0, 5000), row(4818, 0, 1, 2500), row(4007, 0, 1, 20000),
    row(1314, 3, 2, 6000, 12000), row(1209, 18, 3, 500), row(1355, 1, 6, 1000),
    row(1348, 1697, 5, 700, 0, 1), row(1348, 1697, 5, 800, 0, 2), row(4619, 0, 7, 9000),
    row(4609, 100, 4, 1500), row(1200, 0, 8, 2000)].flat();

function harness() {
    const items = {
        skin: { def: 7, attrs: { 'set item texture prefab': 44 } },
        case: { def: 4818 }, capsule: { def: 4007 },
        music: { def: 1314, attrs: { 'music id': 3 } },
        stMusic: { def: 1314, attrs: { 'music id': 3, 'kill eater': 0 } },
        sticker: { def: 1209, attrs: { 'sticker slot 0 id': 18 } },
        charm: { def: 1355, attrs: { 'keychain slot 0 id': 1 } },
        red: { def: 1348, attrs: { 'sticker slot 0 id': 1697, 'spray tint id': 1 } },
        blood: { def: 1348, attrs: { 'sticker slot 0 id': 1697, 'spray tint id': 2 } },
        agent: { def: 4619 }, patch: { def: 4609, attrs: { 'sticker slot 0 id': 100 } }, tool: { def: 1200 },
        stock: { def: 7, quality: 0 }, medal: { def: 999 }, unpriced: { def: 4904 },
        defaultMusic: { def: 1314, attrs: { 'music id': 1 } },
        rental: { def: 4818, rental: true }, stored: { def: 4818, attrs: { 'casket item id low': 1 } },
        slab: { def: 1355, attrs: { 'keychain slot 0 id': 1, 'keychain slot 0 sticker': 18 } },
        unsealed: { def: 1349, attrs: { 'sticker slot 0 id': 1697, 'spray tint id': 1 } },
        nontrade: { def: 4818, attrs: { 'cannot trade': 1 } },
    };
    let listed = [];
    const filters = [];
    const buttons = [];
    const panels = [];
    const makePanel = () => ({ style: {}, SetPanelEvent(event, callback) { this[event] = callback; } });
    const api = {
        GetItemDefinitionIndex: id => items[id]?.def,
        GetItemAttributeValue: (id, key) => items[id]?.attrs?.[key],
        GetWear: () => 0,
        GetItemQuality: id => items[id]?.quality ?? 4,
        GetItemRarity: () => 3,
        GetDefaultSlot: id => items[id]?.def === 1314 ? 'musickit' : '',
        IsValidItemID: id => Boolean(items[id]), IsFauxItemID: id => id.startsWith('faux'),
        IsRental: id => Boolean(items[id]?.rental),
        GetFauxItemIDFromDefAndPaintIndex: (def, kit) => `faux:${def}:${kit}`,
        GetItemName: id => id,
        GetCategories: () => 'equipment,containers,graphic_art',
        GetSubCategories: category => category === 'containers' ? 'rare_capsule' : '',
        SetInventorySortAndFilters(sort, descending, filter) {
            filters.push(filter);
            const category = filter.split(',')[0];
            listed = category === 'equipment' ? ['skin', 'music', 'agent', 'stock']
                : category === 'containers' ? ['case', 'rental'] : category === 'rare_capsule' ? ['capsule', 'case']
                : category === 'graphic_art' ? ['sticker', 'charm', 'red', 'patch', 'unsealed'] : [];
        },
        GetInventoryCount: () => listed.length,
        GetInventoryItemIDByIndex: index => listed[index],
    };
    const context = vm.createContext({ InventoryAPI: api, $: {
        Localize: token => token, Msg() {},
        CreatePanel(type) {
            const panel = makePanel();
            panels.push(panel);
            if (type === 'Button') buttons.push(panel);
            return panel;
        },
    } });
    const instrumented = source.replace('@csforge:upgrader_catalog@', catalog.join(','))
        .replace('@csforge:upgrader_currency@', 'RUB').replace('@csforge:upgrader_price_time@', '0')
        .replace('return { Install: Install };', 'return { Install, ItemPrice, CanDeposit, InventoryItems, RenderTargets, TargetLine, state };');
    vm.runInContext(instrumented, context);
    return { upgrader: context.CsgcUpgrader, filters, buttons, panels, items };
}

test('market items are accepted on both sides with the same identity and prices', () => {
    const { upgrader: u } = harness();
    for (const [id, price] of Object.entries({ skin: 5000, case: 2500, capsule: 20000, music: 6000,
        stMusic: 12000, sticker: 500, charm: 1000, red: 700, blood: 800, agent: 9000, patch: 1500, tool: 2000 })) {
        assert.equal(u.ItemPrice(id), price, id);
        assert.equal(u.CanDeposit(id), true, id);
    }
    const targets = [];
    u.RenderTargets({}, targets);
    assert.equal(targets.length, catalog.length / 20);
    assert.equal(targets.filter(target => target.index === 1).length, 1, 'no fake wear variants for cases');
    assert.equal(u.TargetLine({ index: 1, wear: 0, st: false }, 0).includes('FN'), false);
    assert.equal(u.TargetLine({ index: 0, wear: 0, st: false }, 0).includes('FN'), true);
});

test('unmarketable and unavailable items cannot be deposited', () => {
    const { upgrader: u } = harness();
    for (const id of ['stock', 'medal', 'unpriced', 'defaultMusic', 'rental', 'stored', 'slab', 'unsealed', 'nontrade'])
        assert.equal(u.CanDeposit(id), false, id);
});

test('inventory enumeration visits all categories and subcategories without duplicates', () => {
    const { upgrader: u, filters } = harness();
    const ids = Array.from(u.InventoryItems());
    for (const id of ['skin', 'music', 'agent', 'case', 'capsule', 'sticker', 'charm', 'red', 'patch'])
        assert.ok(ids.includes(id), id);
    assert.equal(ids.filter(id => id === 'case').length, 1);
    assert.ok(filters.includes('rare_capsule,is_rental:false'));
});

test('type and StatTrak filters support non-skins', () => {
    const { upgrader: u } = harness();
    u.state.kind = 'containers';
    const cases = [];
    u.RenderTargets({}, cases);
    assert.deepEqual(cases.map(item => item.index), [1, 2]);
    u.state.kind = 'music';
    u.state.statTrak = true;
    const music = [];
    u.RenderTargets({}, music);
    assert.equal(music.length, 1);
    assert.equal(music[0].price, 12000);
    u.state.kind = 'containers';
    const impossible = [];
    u.RenderTargets({}, impossible);
    assert.equal(impossible.length, 0, 'no StatTrak cases');
});
