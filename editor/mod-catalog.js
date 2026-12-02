// The GC serves this launch's successful mod additions separately from the shipped snapshot.
// Never change the base catalogue SHA-256: icons.json is deliberately tied to that base only.
export function mergeModCatalog(base, mods) {
  if (mods?.formatVersion !== 1 || !Array.isArray(mods.items)) throw new Error('Invalid mod catalogue.');
  const data = { ...base, variants: [...base.variants], paintKits: [...(base.paintKits ?? [])],
    stickerKits: [...(base.stickerKits ?? [])], musicDefinitions: [...(base.musicDefinitions ?? [])] };
  const definitions = new Map(base.definitions.map(record => [record.defIndex, record]));
  const variants = new Map(data.variants.map(record => [record.key, record]));
  const paint = new Map(data.paintKits.map(kit => [kit.id, kit]));
  const stickers = new Map(data.stickerKits.map(kit => [`${kit.kind}:${kit.id}`, kit]));
  const music = new Map(data.musicDefinitions.map(kit => [kit.id, kit]));
  const seen = new Set();
  let skipped = 0;
  const integer = (value, min, max) => Number.isInteger(value) && value >= min && value <= max;
  for (const item of mods.items) {
    if (!item || !['paint', 'sticker', 'graffiti', 'patch', 'music'].includes(item.kind) ||
        !integer(item.defIndex, 1, 0xffffffff) || !integer(item.kitId, 1, 0xffffffff) ||
        !integer(item.rarity, 0, 7) || !integer(item.quality, 0, 12) ||
        typeof item.internalName !== 'string' || typeof item.sourceMod !== 'string' ||
        !item.names || typeof item.names !== 'object' || Array.isArray(item.names) ||
        Object.values(item.names).some(name => typeof name !== 'string') ||
        typeof item.statTrakAvailable !== 'boolean' ||
        (item.unavailableReason !== undefined && typeof item.unavailableReason !== 'string') ||
        (item.icon !== undefined && !/^\.\/mod-catalog\/\d+-[a-f0-9]{8}\.png$/.test(item.icon))) {
      throw new Error('Invalid mod catalogue item.');
    }
    const key = `variant:${item.defIndex}:${item.kind}:${item.kitId}`;
    if (item.key !== key || seen.has(key)) throw new Error('Duplicate or invalid mod catalogue key.');
    seen.add(key);
    const definition = definitions.get(item.defIndex);
    if (!definition) { skipped++; continue; } // A newer game definition requires refreshing the base exporter.
    const category = definition.category;
    const expected = { sticker: 'stickers', graffiti: 'graffiti', patch: 'patches', music: 'music' }[item.kind];
    if ((expected && category !== expected) || (item.kind === 'paint' && !['weapons', 'knives', 'gloves'].includes(category))) {
      throw new Error('Mod catalogue item category mismatch.');
    }
    if (item.kind === 'paint' && (!Number.isFinite(item.wearMin) || !Number.isFinite(item.wearMax) ||
        item.wearMin < 0 || item.wearMax > 1 || item.wearMin > item.wearMax)) throw new Error('Invalid mod paint wear limits.');
    const name = item.names[base.language] || item.names.english || item.internalName;
    const baseName = `${['knives', 'gloves'].includes(category) && !definition.name.startsWith('★') ? '★ ' : ''}${definition.name}`;
    const attributes = item.kind === 'paint' ? [
      { defIndex: 6, value: String(item.kitId) }, { defIndex: 7, value: '0' }, { defIndex: 8, value: String(item.wearMin) },
    ] : [{ defIndex: item.kind === 'music' ? 166 : 113, value: String(item.kitId) }];
    if (item.kind === 'graffiti') attributes.push({ defIndex: 233, value: '1' });
    const template = { attributes, defIndex: item.defIndex, equips: [], flags: 0, inUse: 0,
      inventory: 0x40000005, level: 1, origin: 8, quality: item.quality, rarity: item.rarity };
    const record = { ...item, key, category, name: `${baseName} | ${name}`, custom: true, creationPolicy: 'crate',
      aliases: [name, item.names.english, item.internalName, definition.internalName, item.sourceMod].filter(Boolean),
      template: item.unavailableReason ? undefined : template };
    if (item.statTrakAvailable && record.template) {
      record.statTrakTemplate = { ...template, quality: category === 'knives' ? 3 : 9,
        attributes: [...attributes, { defIndex: 80, value: '0' }, { defIndex: 81, value: item.kind === 'music' ? '1' : '0' }] };
    }
    variants.set(key, record);
    const kit = { id: item.kitId, name, internalName: item.internalName, custom: true };
    if (item.kind === 'paint') paint.set(item.kitId, { ...kit, wearMin: item.wearMin, wearMax: item.wearMax });
    else if (item.kind === 'music') music.set(item.kitId, kit);
    else stickers.set(`${item.kind}:${item.kitId}`, { ...kit, kind: item.kind, rarity: item.rarity });
  }
  data.variants = [...variants.values()];
  data.paintKits = [...paint.values()];
  data.stickerKits = [...stickers.values()];
  data.musicDefinitions = [...music.values()];
  return { data, skipped };
}
