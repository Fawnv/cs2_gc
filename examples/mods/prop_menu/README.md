# Prop Spawn Menu

GMod-style Q menu for CSForge, first pass: prop spawning only.

## Controls

- **Q** — open / close the menu in a match.
- **1–5** — switch category (or click a tab if the cursor is available).
- **← → ↑ ↓** — move the selection.
- **Enter** — spawn the selected prop; clicking a tile also spawns it.
- **Esc** — close the menu.

## What it does

On spawn it sends `sv_cheats 1` and then CS2's entity console command:

```
ent_create prop_physics_multiplayer { "model" "models/....vmdl" }
```

The prop appears in front of you, so it only works on a local server / offline
practice with cheats allowed. Official matchmaking servers ignore both commands.

## Physics for all props

Every prop is spawned as `prop_physics_multiplayer`, so its model needs a dynamic
physics body (a PHYS block in the `.vmdl_c`). Some game models don't have one, so the
mod ships its own copies of them in `files\` (CSForge mounts the mod's files in front of
the game VPK):

- the three crate models have no PHYS block at all — they get the box hull of
  `models/ar_baggage/baggage_luggage/csgo_drop_crate.vmdl_c` (same crate), with the hull
  bind pose rotated to the crate orientation and the root bone renamed to `case` to match
  the physics bone:
  `files\models\props\crates\{csgo_drop_crate_armsdeal1,csgo_drop_crate_community_33,cs2_drop_crate_01}.vmdl_c`
- ten props only have static mesh collision in the game files (the engine gives a
  `prop_physics_multiplayer` no collider for those): the steel and plastic barrels, the
  plastic crate, the cardboard box, the school chair, the patio and cache tables, the
  winebar standing table, the retro computer and the retro monitor. Their PHYS block is
  replaced with the hull physics of a same-shape, same-size model that has dynamic
  physics.

Regenerate all of them from the game files with:

```
python tools\make_prop_physics.py --cs2 "C:\Program Files (x86)\Steam\steamapps\common\Counter-Strike Global Offensive"
```

## Install / run

```
csforge run examples/mods/prop_menu
```

or build the zip and install it in the Mods tab:

```
csforge build examples/mods/prop_menu
```

In the game: `"mods" "1"` in `config.txt`, the mod enabled in the Mods tab, then
start an offline match with bots (`Practice with bots`). Press Q.
