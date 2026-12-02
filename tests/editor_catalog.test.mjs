// Offline browser-module tests: node --test tests/editor_catalog.test.mjs
import test from 'node:test';
import assert from 'node:assert/strict';
import { readFile } from 'node:fs/promises';
import { Catalog, loadCatalog } from '../editor/catalog.js';
import { mergeModCatalog } from '../editor/mod-catalog.js';
import { Icons, thumbnailCandidates, PLACEHOLDER } from '../editor/icons.js';
import { Presentation, filterInventory } from '../editor/presentation.js';
import { CreationPreferences } from '../editor/creation-draft.js';

const base = JSON.parse(await readFile(new URL('../editor/catalog.json', import.meta.url), 'utf8'));
const iconData = JSON.parse(await readFile(new URL('../editor/icons.json', import.meta.url), 'utf8'));
const baseLanguage = base.language || 'english';
const customName = baseLanguage === 'english' ? 'Test' : 'Custom skin';
const item = (overrides = {}) => ({ key: 'variant:7:paint:20100', kind: 'paint', kitId: 20100, defIndex: 7,
  internalName: 'cs2gc_test_ak47', sourceMod: 'skins', names: { english: 'Test', [baseLanguage]: customName },
  rarity: 6, quality: 4, wearMin: .1, wearMax: .8, statTrakAvailable: true,
  icon: './mod-catalog/0-123abcde.png', ...overrides });
const overlay = (...items) => ({ formatVersion: 1, items });

test('custom variants merge without changing the base data', () => {
  const before = JSON.stringify(base);
  const catalog = new Catalog(mergeModCatalog(base, overlay(item())).data);
  assert.equal(JSON.stringify(base), before);
  const record = catalog.records.get('variant:7:paint:20100');
  assert.equal(record.name, `AK-47 | ${customName}`);
  assert.equal(record.sourceMod, 'skins');
  assert.equal(catalog.search({ view: 'variants', customOnly: true }).length, 1);
  for (const query of [customName, 'Test', 'cs2gc_test', '20100', 'skins'])
    assert.equal(catalog.search({ view: 'variants', query }).some(r => r.key === record.key), true);
  const preferences = new CreationPreferences();
  preferences.wear = '.9'; preferences.seed = '123'; preferences.statTrak = true;
  const draft = preferences.build(catalog, record.key);
  assert.equal(draft.wear, .8);
  assert.equal(draft.item.quality, 9);
  assert.deepEqual(draft.item.attributes.map(a => [a.defIndex, a.value]), [[6, '20100'], [7, '123'], [8, '0.8'], [80, '0'], [81, '0']]);
  assert.equal(record.template.attributes.find(a => a.defIndex === 8).value, '0.1');
});

test('knives, stickers and music have the right creation attributes', () => {
  const catalog = new Catalog(mergeModCatalog(base, overlay(
    item({ defIndex: 507, key: 'variant:507:paint:20100', quality: 3 }),
    item({ defIndex: 1209, kitId: 22001, key: 'variant:1209:sticker:22001', kind: 'sticker', statTrakAvailable: false }),
    item({ defIndex: 1314, kitId: 601, key: 'variant:1314:music:601', kind: 'music' }),
  )).data);
  assert.equal(catalog.template('variant:507:paint:20100', true).quality, 3);
  assert.ok(catalog.records.get('variant:507:paint:20100').name.startsWith('★ '));
  assert.deepEqual(catalog.template('variant:1209:sticker:22001').attributes, [{ defIndex: 113, value: '22001' }]);
  assert.deepEqual(catalog.template('variant:1314:music:601', true).attributes, [
    { defIndex: 166, value: '601' }, { defIndex: 80, value: '0' }, { defIndex: 81, value: '1' },
  ]);
});

test('grenade material replacements are visible but cannot be created as individual skins', () => {
  const catalog = new Catalog(mergeModCatalog(base, overlay(item({ defIndex: 44, key: 'variant:44:paint:20100',
    statTrakAvailable: false, unavailableReason: 'Shared material replacement.' }))).data);
  const record = catalog.records.get('variant:44:paint:20100');
  assert.equal(record.template, undefined);
  assert.equal(record.statTrakTemplate, undefined);
  assert.throws(() => catalog.template(record.key), /Shared material/);
});

test('custom inventory names, badges, search and thumbnails work without official icons', () => {
  const catalog = new Catalog(mergeModCatalog(base, overlay(item())).data);
  const inventoryItem = { ...catalog.template('variant:7:paint:20100'), highId: '123', inventory: 0 };
  const presentation = new Presentation(catalog);
  assert.equal(presentation.item(inventoryItem).name, `AK-47 | ${customName}`);
  assert.ok(presentation.item(inventoryItem).badges.includes('Custom'));
  assert.equal(filterInventory([inventoryItem], presentation, { query: `skins ${customName}` }).length, 1);
  assert.deepEqual(thumbnailCandidates(null, catalog, inventoryItem), ['./mod-catalog/0-123abcde.png', PLACEHOLDER]);
});

test('invalid records and thumbnail URLs fail closed; unknown definitions are reported', () => {
  for (const change of [{ icon: 'https://example.com/a.png' }, { icon: './mod-catalog/../../config.txt' },
    { wearMin: -.1 }, { wearMax: Infinity }, { kitId: -1 }, { key: 'bad' }, { sourceMod: null }, { kind: 'unknown' }])
    assert.throws(() => mergeModCatalog(base, overlay(item(change))));
  assert.throws(() => mergeModCatalog(base, overlay(item(), item())), /Duplicate/);
  const merged = mergeModCatalog(base, overlay(item({ defIndex: 999999, key: 'variant:999999:paint:20100' })));
  assert.equal(merged.skipped, 1);
  assert.equal(merged.data.variants.length, base.variants.length);
});

test('loading the mod layer preserves the official icon SHA-256', async () => {
  const text = await readFile(new URL('../editor/catalog.json', import.meta.url), 'utf8');
  const calls = [];
  const catalog = await loadCatalog(async (url, options) => {
    calls.push([url, options.cache]);
    return url === './catalog.json' ? new Response(text) : Response.json(overlay(item()));
  });
  new Icons(iconData).assertCatalog(catalog);
  assert.equal(catalog.customCount, 1);
  assert.equal(catalog.modWarning, '');
  assert.deepEqual(calls.map(c => c[1]), ['no-store', 'no-store']);
});

test('absent or malformed optional mod layer does not break the official catalogue', async () => {
  const text = await readFile(new URL('../editor/catalog.json', import.meta.url), 'utf8');
  for (const response of [new Response('', { status: 404 }), Response.json({ wrong: true }), Response.json(overlay(item({ icon: '/etc/passwd' })))]) {
    const catalog = await loadCatalog(async url => url === './catalog.json' ? new Response(text) : response);
    assert.equal(catalog.customCount, 0);
    assert.ok(catalog.modWarning.includes('unavailable'));
    new Icons(iconData).assertCatalog(catalog);
  }
});
