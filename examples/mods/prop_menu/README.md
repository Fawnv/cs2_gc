# Prop Spawn Menu

GMod-style Q menu for CSForge, first pass: prop spawning only.

## Controls

- **Q** — open / close the menu in a match. Opening also unlocks the mouse cursor.
- **1–5** — switch category (or click a tab).
- **← → ↑ ↓** — move the selection.
- **Enter** — spawn the selected prop; clicking a tile also spawns it.
- **Esc** — close the menu (and lock the mouse back to the game).

## Mouse cursor

CS2 captures the mouse for view control in a match, so a HUD panel alone gets no
cursor. On open the menu asks Panorama for the cursor with the same API the game
uses for its own in-match screens (scoreboard player card, map draft):

```js
handle = UiToolkitAPI.AddDenyInputFlagsToGame(overlay, 'CsgPropMenu', 'CaptureMouse');
// ...on close:
UiToolkitAPI.ReleaseDenyInputFlagsToGame(handle);
```

While the handle is held, mouse input is denied to the game (the view does not
rotate) and delivered to the panel, so tabs and tiles are clickable. If
`UiToolkitAPI` is not exposed in the HUD script, the menu falls back to the
`ui.set_cursor_visible` bridge method of the native `csforge_api` mod
(`examples/native_mods/csforge_api`, Win32-level). With `"native_mods" "1"`, the DLL must match a SHA-256
on the GitHub list or be allowed by `"allow_untrusted_native_mods" "1"`. Lua mods can use the same native mod through
`csforge.ui.set_cursor_visible(bool)` / `csforge.ui.show_cursor()` /
`csforge.ui.hide_cursor()`.

## What it does

On spawn it sends `sv_cheats 1` and then CS2's entity console command:

```
ent_create prop_physics_multiplayer { "model" "models/....vmdl" "physicsmode" "1" "spawnflags" "0" "phys_start_asleep" "0" "forcemotiondisabled" "0" "damagetoenablemotion" "0" "forcetoenablemotion" "0" }
```

The prop appears in front of you, so it only works on a local server / offline
practice with cheats allowed. Official matchmaking servers ignore both commands.

## Physics for all props

Every prop is spawned as `prop_physics_multiplayer` with `physicsmode 1` for solid,
server-side physics. Each catalog model needs a dynamic collider in its `.vmdl_c` PHYS
block. CSForge mounts the model overrides in `files\` ahead of the game VPK.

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
- The retro monitor and fire extinguisher retain their hulls with the player collision
  exclusion removed.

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
