import { mergeModCatalog } from './mod-catalog.js';

export const PAGE_SIZE = 50;

// The exporter uses casefold and collapses whitespace, underscores, pipes and #.
// These folds cover the localized English catalogue and common query variants.
export function normalizeSearch(text) {
  return String(text).toLowerCase().replace(/ß/g, 'ss').replace(/ς/g, 'σ')
    .replace(/[\s_|#]+/gu, ' ').trim();
}

export class Catalog {
  constructor(data) {
    if (data?.formatVersion !== 1) throw new Error(`Unsupported catalogue format: ${data?.formatVersion}. Expected 1.`);
    for (const name of ['definitions', 'variants', 'attributes']) {
      if (!Array.isArray(data[name])) throw new Error(`Invalid catalogue: missing ${name}.`);
    }
    this.data = data;
    this.records = new Map();
    this.definitions = new Map();
    this.attributes = new Map();
    this.searchTexts = new Map();
    for (const record of [...data.definitions, ...data.variants]) {
      if (!record || typeof record.key !== 'string' || this.records.has(record.key)) throw new Error('Invalid catalogue record key.');
      this.records.set(record.key, record);
      this.searchTexts.set(record.key, normalizeSearch([record.searchText ?? '', ...(record.aliases ?? []), record.defIndex, record.kitId ?? ''].join(' ')));
    }
    for (const record of data.definitions) this.definitions.set(record.defIndex, record);
    for (const record of data.attributes) this.attributes.set(record.id, record);
  }

  search({ view = 'definitions', category = '', query = '', allDefinitions = false, customOnly = false } = {}) {
    const tokens = normalizeSearch(query).split(' ').filter(Boolean);
    return this.data[view].filter(record =>
      (view !== 'definitions' || allDefinitions || !record.advancedOnly) &&
      (!customOnly || record.custom) &&
      (!category || record.category === category) &&
      tokens.every(token => this.searchTexts.get(record.key).includes(token)));
  }

  page(options, page = 0) {
    const matches = this.search(options);
    const pages = Math.max(1, Math.ceil(matches.length / PAGE_SIZE));
    page = Math.max(0, Math.min(page, pages - 1));
    return { records: matches.slice(page * PAGE_SIZE, (page + 1) * PAGE_SIZE), total: matches.length, page, pages };
  }

  template(key, statTrak = false) {
    const record = this.records.get(key);
    if (!record) throw new Error('Select a catalogue record.');
    const template = statTrak ? record.statTrakTemplate : record.template;
    if (!template) throw new Error(record.unavailableReason || 'This template is unavailable.');
    return structuredClone(template);
  }

  variantForItem(item) {
    const category = this.definitions.get(item?.defIndex)?.category;
    const kind = { weapons: 'paint', knives: 'paint', gloves: 'paint', stickers: 'sticker', graffiti: 'graffiti',
      patches: 'patch', music: 'music', keychains: 'keychain' }[category];
    const attribute = { paint: 6, music: 166, keychain: 299 }[kind] ?? 113;
    const kit = Number(item?.attributes?.find(attr => attr.defIndex === attribute)?.value);
    return kind && kit ? this.records.get(`variant:${item.defIndex}:${kind}:${kit}`) : undefined;
  }
}

export async function loadCatalog(fetcher = globalThis.fetch) {
  const response = await fetcher('./catalog.json', { cache: 'no-store' });
  if (!response.ok) throw new Error(`Catalogue request failed (HTTP ${response.status}).`);
  const text = await response.text();
  const base = JSON.parse(text);
  let data = base, modWarning = '';
  // A missing/invalid optional layer must not make the official catalogue unusable.
  try {
    const response = await fetcher('./mod-catalog/catalog.json', { cache: 'no-store' });
    if (!response.ok) throw new Error(`HTTP ${response.status}`);
    const merged = mergeModCatalog(base, await response.json());
    data = merged.data;
    if (merged.skipped) modWarning = `${merged.skipped} custom variants need a newer base catalogue.`;
  } catch (error) { modWarning = `Custom catalogue unavailable (${error.message}).`; }
  const catalog = new Catalog(data);
  const digest = await globalThis.crypto.subtle.digest('SHA-256', new TextEncoder().encode(text));
  catalog.sha256 = [...new Uint8Array(digest)].map(byte => byte.toString(16).padStart(2, '0')).join('');
  catalog.modWarning = modWarning;
  catalog.customCount = data.variants.filter(record => record.custom).length;
  return catalog;
}
