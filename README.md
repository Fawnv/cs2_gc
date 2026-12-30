# cs2_gc 2.3.0

> [!WARNING]
> cs2_gc always runs the game with `-insecure`: VAC is off and official servers won't let you in. It is not affiliated with or endorsed by Valve. Use it at your own risk, ideally on a secondary Steam account.

In Valve games, the Game Coordinator (GC) is the backend service behind inventories, loadouts, cases, stickers and ranks. cs2_gc is a port of [csgo_gc](https://github.com/mikkokko/csgo_gc) to Counter-Strike 2. It redirects the game's GC traffic to an implementation that runs inside the game process, so everything works offline and locally. Your inventory lives in `cs2_gc\inventory.txt`.

Version **2.0.0** is the CSForge 2.0 release: the mod loader grows into a full local mod platform with a versioned manifest, declarative content, a Lua 5.4 runtime, GC events, the Panorama SDK, a project CLI and a mod index. Existing inventories, mods and the original `run_cs2_gc.cmd` / `run_cs2_gc.sh` workflow keep working.

## What's new in 2.0.0

- **Manifest v2 (`mod.json`):** semver versions, `api` and `game_build` compatibility checks, `depends`, `optional_depends`, `conflicts`, ordering with `load_after` / `load_before`, deterministic cycle detection and per-mod problems in the Mods tab. The old `mod.txt` is still read as a fallback.
- **Declarative content (`content.json`):** paint kits, music kits, stickers, charms, cases, sounds, HUD scripts, bot profiles and localization entries, with `"id": "auto"` allocation, schema writing, resource/loot validation and inventory fallbacks.
- **GC event bus:** `on_gc_message`, `on_item_created`, `on_item_changed`, `on_purchase`, `on_case_opened`, `on_craft`, `on_match_end`, `on_inventory_load`, `on_inventory_save`, `on_store_price` and `on_bridge`, usable from Lua or `events.json`.
- **Lua 5.4 runtime:** sandboxed per-mod scripts in `scripts\*.lua` with `csforge.inventory`, `csforge.storage`, timers, JSON, event handlers and hot reload, with instruction limits and isolated errors.
- **Panorama SDK:** `before` / `after` / `replace` / `override_method` patches, selector and patchpoint targeting, per-patch `game_build` ranges, `@csforge:` placeholders and the JS↔GC bridge (`@csforge:bridge_js@`).
- **CSForge CLI and index:** `new`, `build`, `pack`, `run`, `watch`, `doctor`, `ids`, `publish`, `install` and `site`, a JSON Schema for `mod.json`, a CI workflow template, checksum-verified installs from an index, and a static catalogue in `webe/csforge/`.
- **Windows GUI launcher:** `cs2_gc_launcher.exe` starts CS2 with or without mods, edits settings, opens the inventory and asset editors, sets bot difficulty and packs mods. Linux has no GUI launcher and keeps using `run_cs2_gc.sh`.

## Features

- **Inventory:** equipping (CS2 equip slots), case opening including the newest cases, 7-day case rentals, stickers (with rotation, scale and offset, scraping to any wear or off), charms (applying and removing), name tags, storage units, music kits, StatTrak and StatTrak swaps, souvenirs and the in-game store
- **Trade up contracts**, including five coverts for a knife or gloves
- **Armory:** pass activation, stars and rewards
- **Progression:** level and XP kept in the inventory file, XP for matches with bots and on community servers, the weekly care package and the Service Medal at level 40
- **Terminals** (Genesis, Dead Hand), Sticker Slabs, tournament items (viewer passes, souvenir tokens) and inspect links for your own items
- **Ranks:** Competitive, Wingman and Premier CS Rating, set in the config
- **Web inventory editor** served by the GC: add anything from a catalogue of the whole game, edit items you have (rarity, quality, wear, pattern, StatTrak counter, name tag), changes show up in game right away. Custom skins, stickers and music from loaded CSForge mods are added automatically and can be filtered with *Custom only*
- **CSForge 2.0 mod loader:** custom skins, music kits, sounds, intro video and texts, Lua scripts, GC-side logic, events and Panorama patches, or any game file replaced, without touching the game folder
- **CSForge project tools:** manifest/content validation, zip packing, live sync, index publishing and verified installs with dependency resolution
- **Upgrader:** an inventory tab where skins, cases, capsules, music kits, stickers, charms and other market-priced items go in for a chance at a pricier one, with chances from real market prices
- **Dedicated server** on Windows, no Steam client needed (experimental)
- **Windows GUI launcher:** `cs2_gc_launcher.exe` for launching, settings, editors and bot difficulty
- **Linux support:** native x64 build with GCC/Clang, `cs2_gc_launcher`, Steam Runtime compatibility, no GUI launcher — start it with the `run_cs2_gc.sh` script

> [!NOTE]
> Most inventory features are checked in game on Windows and fully verified on Linux via offline self-test. CSForge 2.0 (manifest/dependency resolution, declarative content, Lua runtime, GC events, Panorama patchpoints, index install) is covered by the offline self-test; a few newer parts (terminals, StatTrak swaps, Sticker Slabs, tournament items, XP for matches, sound and intro mods, some asset editors) have so far only been checked by the offline self-test. Weekly missions and matchmaking are not implemented.

## Safety

- The game always starts with `-insecure`. The entry point restarts itself with it if it's missing and refuses `-trusted`. A local server can't become secure either (`BSecureAllowed` returns false, the secure flag is stripped from `InitGameServer`).
- Game files are never modified. cs2_gc only reads the game's DLLs and `pak01_dir.vpk`. Everything it writes (config, inventory, log, mods) stays in its own `cs2_gc\` data folder.
- CS2 only starts when the entry point sits next to the game engine (`game\bin\win64\` on Windows or `game/bin/linuxsteamrt64/` on Linux). `run_cs2_gc.cmd` / `run_cs2_gc.sh` copy the launcher only while you play and remove it, along with any crash dumps, when the game exits. The Windows GUI launcher uses the same copy-and-cleanup mechanism. `cleanup_cs2_folder.cmd` / `cleanup_cs2_folder.sh` do the same cleanup on demand and check that nothing named `cs2_gc*` is left.
- Launching CS2 from Steam as usual gives you the normal game with VAC. cs2_gc doesn't hook into it.

## Installation

### Windows

1. Requirements: Windows 10 or 11 (x64), Steam running, CS2 installed.
2. Download the latest zip from the [releases page](../../releases/latest) and extract it anywhere outside the game folder.
3. If CS2 isn't in `C:\Program Files (x86)\Steam\steamapps\common\Counter-Strike Global Offensive`, use the GUI launcher's settings to choose the game folder, or set `CS2_ROOT` at the top of `run_cs2_gc.cmd` and `cleanup_cs2_folder.cmd`.
4. Start the game in one of two ways:
   - **GUI launcher (recommended):** run `release\cs2_gc_launcher.exe` and press *Play with mods* or *Play without mods*. From the same window you can open the inventory editor, Skin Editor, Weapon Editor, music cutter, bot difficulty, pack a mod to ZIP, open the mods folder, edit `config.txt` and choose the language. Keep the launcher open while playing; it closes the game and editors together.
   - **Script:** run `run_cs2_gc.cmd` and keep its window open while you play. Launch options are passed on to the game, e.g. `run_cs2_gc.cmd -novid -console`.
5. If the window was closed early or the game crashed, run `cleanup_cs2_folder.cmd`.

The log is in `release\cs2_gc\gc_log.txt` and in the game console (`[GC]` lines). The GUI launcher stores its own settings in `launcher.ini` next to the exe.

### Linux

There is no GUI launcher on Linux: the release archive ships the native binary and you start it through the original `run_cs2_gc.sh` script.

1. Requirements: x86_64 Linux (Ubuntu 22.04+, Debian 12+, Fedora, Arch, SteamOS), Steam running, native CS2 installed.
2. Extract the Linux archive somewhere outside the game folder and run:
   ```bash
   ./run_cs2_gc.sh -novid -console
   ```
   If CS2 isn't in a default Steam library, set `CS2_ROOT` or edit `run_cs2_gc.sh` and `cleanup_cs2_folder.sh`. Keep the terminal open while playing.
3. Build from source (optional):
   ```bash
   sudo apt update && sudo apt install -y build-essential cmake ninja-build \
       libprotobuf-dev protobuf-compiler libmbedtls-dev libwebsockets-dev
   chmod +x build.sh run_cs2_gc.sh cleanup_cs2_folder.sh
   ./build.sh
   ```
4. Offline self-test:
   ```bash
   ./build_linux/tests/cs2_gc_selftest "$HOME/.steam/steam/steamapps/common/Counter-Strike Global Offensive" /tmp/cs2_gc_test
   ```

## Inventory editing

While the game is running, open http://127.0.0.1:13001/ (or `open_editor.cmd`) and press *Connect*.

- **Catalogue:** every item of the current game (weapons and their finishes, knives, gloves, stickers, charms, music kits, graffiti, patches), searchable by name, internal name or id. *Add to inventory* puts it straight into the game. `tools/gen_invedit_catalog.py --lang <language>` makes it with the names of another game language.
- **Custom only:** finishes, stickers and music kits from the mods loaded in this game session, including skins made with `tools/skin_editor.py`. The GC builds a separate snapshot from the mods that actually loaded, so skipped ids and disabled mods aren't shown. Restart CS2 after adding a skin, then refresh the page; grenade and C4 skins replace a shared material and can't be added as separate inventory items.
- **Edit item:** for an item you have, change its rarity, quality (including the ★ of knives), wear and pattern seed, the StatTrak counter and the name tag.
- **Mods:** turn CSForge mods on and off, change their priority, read per-mod errors and warnings, install a mod from a `.zip` (a `mod.json` or legacy `mod.txt` archive; or drop it on the tab), and delete one (it moves to `cs2_gc\mods\_trash`). *Update from index:* reads a local `index.json`, compares installed versions and fetches newer archives from their `url`. Takes effect at the next game start.

Changes are saved to `inventory.txt`. `"inventory_editor_port"` sets the port. To connect another csgo_gc editor, set `"inventory_editor_origin"` to the `Origin` it provides.

`inventory.txt` has the same format as in csgo_gc, so its offline editors work too. Edit it only while the game is closed, or the GC will overwrite it.

The GC saves the inventory to `inventory.txt.tmp` and then renames it over `inventory.txt`, so a crash in the middle of a save leaves the old file intact. At every start the file, once read, is copied to `inventory.txt.bak`. A damaged `inventory.txt` (unreadable, an unclosed block or string, a `}` too many) stops the game with a message instead of being read in part and saved over: fix it, restore `inventory.txt.bak`, or delete it to start a new inventory. The tools in `tools/` leave `inventory.txt` alone while `cs2_gc.exe` is running.

## Configuration

See [examples/config.txt](examples/config.txt) (it becomes `release\cs2_gc\config.txt`). The main options:

| Option | What it does |
|---|---|
| `ranks` | Competitive, Wingman and Premier rank and wins |
| `player_level`, `player_cur_xp` | level and XP of a new inventory; after that they're kept in `inventory.txt` |
| `mods` | `1` turns on CSForge, the built-in interface fixes and the mods, the upgrader among them |
| `native_mods` | `1` enables Windows DLL mods in `cs2_gc\native_mods`; enabled by default |
| `allow_untrusted_native_mods` | `1` also allows DLLs whose SHA-256 is missing from the GitHub list or could not be verified; disabled by default |
| `panorama_fixes` | the built-in interface fixes, on by default when mods are on |
| `match_xp` | XP for matches with bots and on community servers |
| `upgrader_prices`, `upgrader_prices_hours` | the upgrader's price list currency (`RUB`, `USD`, `EUR`, or `off`) and how often it's refreshed |
| `inventory_editor_port` | the editor's port, 13001 by default |
| `mod_languages` | extra languages whose game resource file gets the mods' `localization.txt` (the game's own language is always added) |
| `log_output` | 0 nothing, 1 the game console, 2 the console and `gc_log.txt` |

## Mods (CSForge)

CSForge builds every enabled mod into one VPK at game start (`cs2_gc\mods\_build\csforge_dir.vpk`) and mounts it in front of the game's own files from inside the process. The game folder isn't touched. Turn it on with `"mods" "1"`. If the game crashes with mods, set it back to `0`; if something goes wrong loading a specific mod, the Mods tab and `CSForge:` lines in `gc_log.txt` name it.

On Windows, put native DLL mods in `cs2_gc\native_mods`. The launcher's **Mods** window and `cs2_gc.exe` each verify DLLs against the [SHA-256 list on GitHub](https://github.com/Fawnv/trusted_dlls/blob/main/trusted_dlls.json). If the list is unavailable or invalid, the launcher marks all DLLs **Can't be trusted**. The **Native mods** setting controls all DLL mods. With it on, **Untrusted native mods** also permits DLLs with an unknown or mismatched SHA-256. These settings are independent of `mods`.

Windows builds generate `build/trusted_dlls.json`. Maintainers with write access to the trust repository can set `CS2_GC_PUBLISH_TRUST=1` before running `build.cmd` to publish the list.

### Physgun and Prop Spawn Menu

The Windows 2.3.0 release includes Physgun, Prop Spawn Menu and the CSForge native API. Enable **Mods** and **Native mods** in the launcher and start a local practice match. Press **Q** to open the prop menu or **P** to toggle the Physgun in legacy mode. Physgun requires CS2 patch `1.42.0.2`, source revision `11349698`.

To use the Physgun through the Zeus x27 equipment slot, close the game and run the installer from the release folder. It needs Python with NumPy and Pillow. Use the same command with the path to your Steam library if CS2 is installed elsewhere.

```powershell
python tools/make_physgun_weapon.py --cs2 'C:\Program Files (x86)\Steam\steamapps\common\Counter-Strike Global Offensive' --data release/cs2_gc
```

In the launcher, enable **Custom weapons** and **Physgun**, then buy and equip Zeus x27 in local practice.

A mod is a folder in `cs2_gc\mods\`:

```
cs2_gc\mods\<mod>\
  mod.json                 manifest v2: id, version, api, dependencies, game_build, enabled, priority
  mod.txt                  old KeyValues manifest, read as a fallback when mod.json is absent
  content.json             declarative content entries (paint kits, stickers, cases, ...)
  events.json              GC event handlers with built-in actions
  scripts\*.lua            Lua 5.4 scripts with access to csforge.*
  items_game.txt           "items_game" { "paint_kits" { ... } ... } appended to the schema
  localization.txt         "lang" { "Tokens" { ... } } texts; localization_<lang>.txt for one language
  items_game_override.txt  deep changes to entries the schema already has
  items_extra.txt          schema sections only the GC reads (e.g. a case's knife list)
  panorama.txt             Panorama SDK patches: selectors, patchpoints, mode and code
  files\...                compiled game files (.vtex_c, .vsnd_c, .vmdl_c...) at their game paths
```

### Manifest v2 (`mod.json`)

`mod.json` is validated against [schemas/mod.schema.json](schemas/mod.schema.json). Unknown fields are ignored with a warning in `gc_log.txt`.

| Field | What it does |
|---|---|
| `id` | unique mod id used by dependencies, conflicts and ordering; defaults to the folder name |
| `name`, `author`, `version`, `description` | shown in the Mods tab; `version` is 1-4 dot-separated numbers, required for publishing |
| `api` | CSForge API version the mod was built for; cs2_gc exposes API **1**, newer mods are refused with a message and other mods keep loading |
| `enabled`, `priority` | load switch and tie-breaker; higher priority wins conflicting files and loads later |
| `game_build` | range matched against `PatchVersion` in `game\csgo\steam.inf`, e.g. `>=1.42.0 <1.43.0` |
| `depends`, `optional_depends` | required and optional mod ids with optional version ranges; a missing or disabled required dependency blocks the mod |
| `conflicts` | mods that cannot load together; when versions match both sides are blocked |
| `load_after`, `load_before` | ordering constraints; a cycle is reported as an error |

Ranges use `=`, `>`, `>=`, `<`, `<=`, `^`, `~`, `1.2.*`, `*`, spaces or commas for AND and `||` for OR. Missing dependencies, version/API/game-build mismatches, conflicts and ordering cycles are reported per mod. The Mods tab shows every mod's version, author, files, tags, lost file overrides and problem list; `CSForge:` lines in `gc_log.txt` repeat the same details.

- `items_game.txt` sections are appended to the game's schema. Ids the game or an earlier mod already has are skipped (duplicates crash the client); existing entries can't be changed.
- `localization.txt` tokens are added to every language in `"mod_languages"` (English and Russian by default) and replace existing ones, so anything in the game can be renamed.
- For the same path in `files\`, the mod with the higher `priority` wins. Mods load by priority, then by folder name.
- `items_game_override.txt` changes what's there already, at any depth: a text replaces the text at the same place, a block adds to the block there. For example, `"client_loot_lists" { "crate_community_33_ancient" { "[my_kit]weapon_ak47" "1" } }` puts a skin into the Kilowatt Case.
- `items_extra.txt` has schema sections only the GC reads, like a case's knife list (the game keeps its own the same way).
- A `*_c` file whose header isn't a compiled Source 2 file's is left out, the game could crash on it. The mods' texts always go into the game's own language too (`-language`, or what Steam set for CS2).

### Declarative content (`content.json`)

Most mods don't need to write KeyValues by hand. `content.json` has an `entries` array; supported types are `paint_kit`, `music_kit`, `sticker`, `keychain`, `case`, `sound`, `hud`, `bot_profile` and `localization`. An entry can use `"id": "auto"` to get the next free id at build time. Paint kits, stickers, cases, charms and music kits are written into `items_game.txt`; cases build loot lists from their referenced paint kits and weapons; localization merges tokens; sounds and HUD files go into `files/`; bot profiles set `cfg/gamemode_<mode>_server.cfg`. Invalid resources, duplicate ids and unknown references are reported in the mod's problems.

### GC events (`events.json`)

Handlers react to GC activity with built-in actions: `cancel`, `set_number`, `add_number`, `set_string` and `replace_string`. Events include `on_gc_message`, `on_item_created`, `on_item_changed`, `on_purchase`, `on_case_opened`, `on_craft`, `on_match_end`, `on_inventory_load`, `on_inventory_save`, `on_store_price` and `on_bridge`. Example:

```json
{
  "handlers": [
    { "event": "on_case_opened", "priority": 5,
      "actions": [ { "type": "set_number", "field": "item_def_index", "value": 4001 } ] }
  ]
}
```

### Lua scripting (`scripts\*.lua`)

Each mod gets its own Lua 5.4 environment. Scripts can log, emit and listen for GC events, run timers, read and write inventory, grant XP and store JSON in `mods\_state\<folder>.json` (separate from the mod folder and kept across reloads). Globals such as `os`, `io`, `debug`, `package`, `dofile`, `loadfile`, `load`, `require`, `print` and `warn` are blocked; each call has an instruction limit, errors are isolated to the mod, inventory changes inside event handlers are refused (use `csforge.after(0, fn)`), and saved Lua files are hot-reloaded. The complete function reference, sandbox list and event list is in [CSForge API reference](CSForge_API.md). `examples\mods\lua_weekly` is a runnable example.

### Panorama SDK (`panorama.txt`)

`panorama.txt` inserts code into compiled interface scripts before the game's UI loads. A patch names a `file`, an optional `selector` (a JS function such as `function _Init`) or `anchor`, a `patchpoint`, a `mode` (`before`, `after`, `replace` or `override_method`), an optional `game_build` range and the `code` file. `@csforge:game_version@` is replaced with the current game version, `@csforge:bridge_js@` inserts the JS↔GC bridge helper (`CsforgeBridge`) and `@csforge:...@` placeholders expose GC-side data. Conflicting patches are reported per mod. `mods\upgrader` is the reference mod for Panorama + GC code.

### CSForge CLI, index and publishing

`tools/csforge.py` manages mod projects from a checkout and runs on the Python standard library:

| Command | What it does |
|---|---|
| `new <id> [--template lua\|empty]` | create a project with `mod.json`, `.gitignore`, `README.md` and an optional Lua starter |
| `build` / `pack [project]` | validate the project and create an installable zip in `dist/` with its sha256; sources and previews only with `--with-sources` |
| `run [project]` | deploy into the data folder (`--data`, default `release\cs2_gc`), enable mods in `config.txt` and start CS2 through the run script; `--no-launch`, `--watch`, `--game-arg` |
| `watch [project]` | sync edits into the data folder (`--interval`, `--once`) |
| `doctor [project]` | check CS2, `steam.inf`, binaries, config, manifest, dependencies, ordering, Panorama selectors, events, content references and Lua usage; `--project-only`, `--strict`, `--json` for CI |
| `ids [project...]` | list `content.json` ids and find duplicates or auto-id conflicts |
| `publish [project]` | pack the mod and add its version, dependencies, game_build, size and sha256 to `dist/index.json` (`--index`, `--base-url`, `--signature`) |
| `install <id>` | resolve an index (file or URL), pick the newest compatible version, resolve semver dependencies, verify sha256 and size, safely unpack the zip, validate the manifest/id/version/api and move replaced ids to `_trash`; `--dry-run`, `--no-deps`, `--force`, `--version`, `--data`, `--index` |
| `site --index ... --out ...` | render a static catalogue and per-mod pages from an index |

The in-game Mods tab updates installed mods from a local `index.json` using the `url` in its version entries. The static catalogue lives in `webe/csforge/` (`#mod/<id>` pages with versions, dependencies, conflicts, checksums and downloads). A CI workflow template is in `templates/ci/github-workflows-mod.yml`.

Compile your assets with the free CS2 Workshop Tools (`resourcecompiler`). Use ids above 10100 for paint kits and above 110 for music kits.

### Mod tools

The asset tools below work without the Workshop Tools. They only read the game folder and write mods into the data folder: `--data release\cs2_gc` by default, and before a build (no `release\` yet) `_data` next to the tools, made on first use. Use `tools/csforge.py` above for project scaffolding, validation, packing, running, watching, publishing and installing.

Needs `pip install numpy pillow` for the skin, sticker and case tools and the skin editor.

| Tool | What it makes |
|---|---|
| `tools/make_demo_mod.py` | a demo mod: a custom AK-47 finish and the old CS:GO theme in the menu |
| `tools/make_skin_mod.py` | a weapon skin from any picture, with inventory icons. Needs `pip install numpy pillow` |
| `tools/skin_editor.py` | a skin editor in the browser: paint on the texture layout or on the 3D model, then build the skin |
| `tools/make_music_mod.py` | a music kit from one mp3: replaces the tracks of an existing kit and renames it. `--cutter` opens a page to pick each slot's start on the waveform. [music_kits.md](music_kits.md) lists the kits |
| `tools/make_sound_mod.py` | replaces any game sound (shots, footsteps, the bomb, UI) with your own file. `--list ak47` shows the game's sounds |
| `tools/make_intro_mod.py` | replaces the COUNTER-STRIKE 2 intro video |
| `tools/make_bot_mod.py` | sets the bot difficulty per game mode (the game has no menu for it) |
| `tools/make_case_mod.py` | a keyless case of your skins: loot lists by rarity, a collection, knives as the rare special item. Also in the skin editor's "My skins" |
| `tools/make_sticker_mod.py` | a sticker from any picture: paper, holo, glitter, foil or gold (`--finish`; `--mask` limits holo and glitter to the white of a mask), with its inventory icon. Also the skin editor's "Stickers" window: pick, drop or paste a picture, pick the finish, build. The finishes are switches of the game's sticker shader, so each starts from a game sticker that has it and gets textures made from your picture |
| `tools/weapon_editor.py` | a custom knife from a compiled `.vmdl_c` model or an `.obj` / `.glb` / `.gltf`, and a texture, borrowing a game knife's animations and numbers |
| `tools/weapon_model.py` | turns an `.obj` / `.glb` / `.gltf` into the compiled weapon model the editor uses (also its own command line) |
| `tools/pack_mod.py` | packs a mod into a `.zip` the Mods tab installs (also `tools/csforge.py build`) |
| `tools/renumber_mod.py` | gives a mod free ids where the game or an earlier mod has its ids (`--move-items` moves the inventory's items too) |

The tools convert other audio formats to MP3 with ffmpeg, or with the codecs built into Windows when ffmpeg isn't installed.

`make_skin_mod.py` wraps the picture around both sides of the weapon, over the weapon's own colors. To paint the texture yourself, `--template ak47 ak47.png` saves the weapon's texture layout and `--mode uv` builds a skin from the painted file. `--finish` picks the finish: `custom` (paint, the default), `gunsmith` (paint over metal, `--paint-mask` marks the bare metal) or `patina` (the texture is the metal color). `--colors`, `--roughness` and `--pearlescence` set the finish's values. `--map SLOT IMAGE` (repeatable) adds separate material maps (normal, roughness, AO, pearlescence mask, paint mask, metalness, overlay, overlay mask; which slots a finish has depends on it), `--pattern` repeats the texture with `--pattern-scale`, `--pattern-offset` and `--pattern-rotation`, and `--glitter-*`, `--iridescence-*` and `--overlay-*` drive the extended material effects. Requesting metalness, overlay, overlay mask or effects uses Valve's extended template (KV3 v5); otherwise the simple workshop example (v4) is used. Every weapon gets its own paint kit, and its inventory icons are drawn from the same texture. `--weapons` lists what it can paint: the 55 guns and knives, the six grenades and the C4. `previews\` in the mod folder shows the result before you start the game.

The game doesn't draw paint kits on grenades and the C4 (tested: even with the maps and the paintable flag the client never starts the paint for them), so a grenade skin replaces the grenade's own texture: the mod carries the painted texture and a copy of the grenade's material pointing at it. Every grenade of that kind looks like that, the bots' too, there is no wear, and the newest skin of each grenade is the one in use (removing it brings back the previous one). `tools/mesh_inputs.py` bakes the maps the editor and the icons need from the model (the meshoptimizer-compressed mesh is read by `source2.py`). On the molotov only the rag, neck and cap take paint (the bottle is a separate glass and liquid material). `--add-item` still puts the item into the inventory, equipped.

`python tools\skin_editor.py` opens the same thing as a page (http://127.0.0.1:13002/, it finds CS2 through Steam; `--data` picks another data folder). The texture layout is on the left and the weapon's 3D model is on the right, and the brush, eraser and fill work on both. A picture can go on the layout as a layer you move and turn, or onto the model as a sticker projected from the current view. "Game light" shades the model with the weapon's own baked normals and ambient occlusion and the matte paint of Valve's custom paint material, close to how the game draws it (lighting on a map still varies). The finish (custom paint, gunsmith or patina) is picked at the top, with its metal colors, roughness and pearlescence on the right; on gunsmith a layer ticked "Metal" becomes bare metal. Extra maps have their own panel with a slot for each map the finish supports (normal, roughness, AO, pearlescence mask, paint mask, metalness, overlay, overlay mask); pick a picture per slot or leave it empty. A pattern toggle repeats the texture on the 3D model with scale, rotation and offset, while the layout on the left stays editable. Glitter, iridescence and overlay effects are in the material effects panel; metalness, overlay, overlay mask or effects select the extended material. Grenades and the C4 are a group of their own in the weapon list (their maps take a few seconds to bake the first time); their skins replace the grenade's own texture. "Build skin" writes the skin into `mods\skins` like `--mode uv` and keeps the painted texture in `mods\skins\sources\` (extra maps as `<kit>_<slot>.png`), so the skin, its maps, pattern and effects can be opened and edited again later.

Skins built here don't need any catalogue editing. Enable `"mods" "1"` in `config.txt`, restart CS2 and open *Catalogue → Custom only*. The editor shows the skin's name, finish wear range and a local thumbnail from `mods\<mod>\thumbnails\` (older skins use the sheet in `previews\`). Languages in the exported custom snapshot come from the merged game localization; the official catalogue stays language-specific.

```bat
python tools\make_skin_mod.py --cs2 "C:\Program Files (x86)\Steam\steamapps\common\Counter-Strike Global Offensive" --data release\cs2_gc --image pic.png --weapon ak47 --name "My AK" --add-item
python tools\make_music_mod.py --cs2 "C:\Program Files (x86)\Steam\steamapps\common\Counter-Strike Global Offensive" --data release\cs2_gc --mp3 track.mp3 --name "My kit" --kit theverkkars_01 --add-item
python tools\make_sound_mod.py --cs2 "..." --data release\cs2_gc --audio shot.mp3 --sound "sounds/weapons/ak47/ak47_0*" --length 0.6
python tools\make_bot_mod.py --cs2 "..." --data release\cs2_gc --difficulty expert
```

### A weapon of your own (Weapon Editor)

`tools\weapon_editor.py` builds a custom weapon - a knife, a pistol, a rifle, an AWP: your own model and texture, and the numbers of the weapon, while the animations come from a weapon the game already has. A local server on 127.0.0.1:13003; CS2 is found through Steam (or `--cs2`), the data folder is `release\cs2_gc` (`--data`). Needs `numpy` and `pillow`.

```bat
python tools\weapon_editor.py
```

- **The base.** In `scripts\weapons.vdata_c` every weapon has its own entry: the class, the skeleton (`m_szAnimSkeleton`), the animation graph, the sounds, the loadout slot and the numbers. The editor takes any of the game's 62 bases - rifles, SMGs, pistols, knives, grenades, the C4 - and copies its entry, putting your model into the copy. The list is grouped by category.
- **Model.** A `.vmdl_c` (a model compiled by the game or the Workshop Tools) is accepted, and without the Workshop Tools `.obj`, `.glb` or `.gltf`: they are rebuilt into a `.vmdl_c` on the base's skeleton (`tools\weapon_model.py`). The length comes from the base (a knife about 9, an AK about 38, an AWP about 54) and is edited in the "Model length" field. Without a file the base weapon's model is used.
- **Animation set.** An uploaded `.vmdl_c` must name its bones like the base - after a model is uploaded the list of bases shrinks to the compatible ones, and a build with other bones is refused. An imported `.obj`/`.glb` is baked on the chosen base's skeleton right away, so every base stays available and switching the base rebuilds the model.
- **Texture.** A PNG/JPG goes on the model's uv layout and is encoded into `.vtex_c`; the material is a copy of the base's material with `g_tColor` swapped. A `.glb`/`.gltf` brings its base colour picture along, which fills the texture box. Without a file the base's own texture stays.
- **What the weapon does.** Damage, kill award, headshot multiplier, range and the attack time are changed in the `scripts\weapons.vdata_c` entry; the rest of the behaviour (sounds, slot, animations, type) comes from the base. A rifle's `m_flCycleTime` is one number, a knife's a pair (light and heavy attack); the editor writes whichever the base's entry has.
- **Build.** "Build the weapon" writes into the `mods\weapons` mod (item ids from 45000): `items_game.txt` with the new item (id, name, rarity, icon, model, team), `localization.txt`, the model, the material, the texture, a 512×384 icon, `weapons.vdata_c` and `weapons.json` that all of it is rebuilt from. A knife uses the `melee_unusual` prefab, everything else the base's own prefab, so the class, the loadout slot and the sounds are inherited. The icon is drawn from the model with its texture and placed where the base's icon has it. "Put into the inventory" adds the item when the game is closed.
- **"My weapons"** opens a built weapon back into the form (its model and texture are kept in `mods\weapons\sources\`) and deletes ones you don't need together with their files. The page's texts are in `tools\weapon_editor_text.js`.
- **Formats** (from the game's own files, see `tools\source2.py` and `tools\weapon_model.py`). A knife vertex is 24 bytes, a gun's 28: position (3 floats), uv (2 signed 16-bit fractions), a second uv (half float, guns only), normal (10+10 bits of an octahedron in a uint32, `pack_normals` / `unpack_normals`) and bone indices (4 bytes). The layout is read from the base model itself, the geometry goes into its `MVTX` / `MIDX` blocks, the counts and the material into `MDAT` / `CTRL`. A gun has two embedded meshes (`body_legacy` and `body_hd`); both are filled, and the extra draw calls (the sticker gaps) are emptied. A converted model rides the base's first bone: a custom mesh has no weights, and the game's weapons likewise put a whole part on one bone.
- **Not tested in the game.** Whether the client accepts a new item and shows its own model with borrowed animations is the first thing to check by running the game; `scripts\weapons.vdata_c`, `items_game.txt` and the built model are read back by our own tools and by the offline tests (`tests\weapon_editor_test.py`).

### Built-in interface fixes

With mods on, CSForge also patches the game's own Panorama scripts at every start (`"panorama_fixes" "1"`). The current scripts are read from the game, so a game update can't bring back an old copy, and a fix whose anchor is gone is skipped with a line in the log.

- A case without a key used to open a window with no buttons at all during a match, not even Close. Now it opens for viewing only, with Close.
## Upgrader

The mod `mods\upgrader`, which comes with cs2_gc (needs `"mods" "1"`, turn it off in the Mods tab): an *Upgrader* tab in the inventory, and *Upgrade* in a marketable item's right-click menu. Put up to 10 items in (skins, knives, gloves, cases, capsules, music kits, stickers, charms, ...) and pick a target of the same or another kind. If the wheel stops in the chance arc you get the target, otherwise the items are gone.

- **Chance:** what the bet is worth divided by the target's price. An item worth 50 for one worth 100 is 50%. The target has to cost more than the bet, so cheaper targets aren't offered.
- **Targets:** skins in a given wear (FN, MW, FT, WW, BS) or other items without wear, cheapest first, each with its price and your chance. Filters: rarity, item kind (guns, knives, gloves, cases/capsules, music, stickers, patches, graffiti, charms, agents), same definition, StatTrak™, and x1.5-x10 multipliers that only show targets at least that many times the bet. The skin you win gets a float within the wear you picked; other items come with their exact kit, color and StatTrak where applicable.
- **Prices:** [market.csgo.com](https://market.csgo.com)'s public price list (lowest offers, no key needed). cs2_gc downloads it at game start when the saved one (`cs2_gc\prices_RUB.json`) is older than 12 hours and keeps using the old one when there's no internet. A skin's price depends on its wear, StatTrak™ and souvenir status; other items use their market name, music kit StatTrak™ and graffiti color. An item that isn't on sale can't go in or be targeted. Doppler phases and gems share one market name and so one price.
- **No price list:** with `"upgrader_prices" "off"`, or without internet on the first start, skins are priced by rarity, 1:10 per rarity step; other items need a market price list.

The roll happens in the GC, with the same prices the window shows. The won item stays hidden until the wheel stops.

The window is the mod's JavaScript (`mods\upgrader\panorama\`), put into the inventory scripts through its `panorama.txt`, so it can be changed without building cs2_gc. The GC fills in the catalog (`@csforge:upgrader_catalog@`) and does the bets. `build.cmd` refreshes the built-in mod in `release\cs2_gc\mods` and keeps your `enabled` and `priority` settings in `mod.json`.

## Building

### Windows

Requires Visual Studio 2022 with the C++ workload, which includes CMake and vcpkg.

```bat
build.cmd
```

The first build takes 20-30 minutes while vcpkg builds protobuf, mbedtls and libwebsockets. The result is in `release\`: `cs2_gc.exe`, the GUI launcher `cs2_gc_launcher.exe`, the built-in mods and editor. Rebuilding never overwrites your `config.txt` and `inventory.txt`. `python tools\build_gui_tools.py` produces the standalone editor bundle in `release\tools\gc_tools` that packaging bundles with the GUI launcher.

### Linux

Supported on x86_64 distributions (Ubuntu 22.04+, Debian 12+, Fedora, Arch, SteamOS).

Install dependencies (Ubuntu/Debian):
```bash
sudo apt update && sudo apt install -y build-essential cmake ninja-build \
    libprotobuf-dev protobuf-compiler libmbedtls-dev libwebsockets-dev
```

Build:
```bash
chmod +x build.sh run_cs2_gc.sh cleanup_cs2_folder.sh
./build.sh
```

Output is placed in `release_linux/` (`cs2_gc_launcher`, `cs2_gc/...`). Linux has no GUI launcher; start it with `./run_cs2_gc.sh`.

### Packaging Releases

- **Windows (.zip):** `python tools/make_release_zip.py --exe release/cs2_gc.exe`
- **Linux (.tar.gz and .zip):** `./build.sh --package` (or `python3 tools/make_release_zip.py --bin release_linux/cs2_gc_launcher`)
- **Both platforms:** `python tools/make_release_zip.py --all`

For the Windows ZIP with Physgun, build the DLLs with `examples\native_mods\physgun\build.cmd` and `examples\native_mods\csforge_api\build.cmd`, then run `python tools/make_release_zip.py --exe release/cs2_gc.exe --with-physgun`.

Only the binaries come from the build. The scripts (`run_cs2_gc.sh` with `0755` executable permissions), clean example configuration and inventory, editor, and built-in mods are packaged into `dist/`. The Windows archive additionally includes the GUI launcher `release/cs2_gc_launcher.exe` and its `release/tools/gc_tools` bundle when present; the Linux archives have no GUI launcher and keep the `run_cs2_gc.sh` entry point.

### Offline self-test

Runs without the game or Steam and checks reading the VPK and the item schema, opening every case, trade ups, rentals, the store, the editor protocol, CSForge manifests and dependencies, declarative content, the Lua runtime, GC events, Panorama patches, the upgrader and more. The Python tests cover the CSForge CLI, publishing/installing from an index, the static site and API-doc generation.

**Windows:**
```bat
build\tests\cs2_gc_selftest.exe "C:\Program Files (x86)\Steam\steamapps\common\Counter-Strike Global Offensive" "%TEMP%\cs2_gc_test"
```

**Linux:**
```bash
./build_linux/tests/cs2_gc_selftest "$HOME/.steam/steam/steamapps/common/Counter-Strike Global Offensive" /tmp/cs2_gc_test
```

`--serve <seconds>` runs only the editor's server on top of the data folder's `inventory.txt`, to try the page without the game. `--prices <currency>` downloads the upgrader's price list.

### After a game update

- `tools/dump_protos.py` and `tools/gen_message_names.py` refresh the GC message definitions from `client.dll`.
- `tools/gen_unusual_lists.py` prints the knife and glove lists of new cases for `examples/items_extra.txt` (the public `items_game.txt` doesn't have them).
- `tools/gen_invedit_catalog.py` rebuilds the editor's catalogue.

## How it works

**Windows (`cs2_gc.exe`):**
```
cs2_gc.exe (the game entry point; the optional GUI front end cs2_gc_launcher.exe starts it)
 ├─ restarts itself with -insecure if needed
 ├─ finds CS2 (libraryfolders.vdf / -cs2path / its own folder)
 ├─ loads game\bin\win64\tier0.dll, then engine2 through tier0!Plat_LoadModule
 ├─ installs the GC:
 │   ├─ finds steamclient64.dll through the registry (HKCU\Software\Valve\Steam\ActiveProcess)
 │   ├─ hooks steamclient64!CreateInterface with an ISteamClient023 proxy
 │   │     ├─ SteamGameCoordinator001 → our GC (ClientGC / ServerGC)
 │   │     └─ SteamUser023 / SteamGameServer015 / SteamUtils010 / SteamMatchMakingServers002 / SteamFriends017
 │   └─ hooks SteamAPI_RegisterCallback / RunCallbacks (for GCMessageAvailable_t)
 └─ Source2Main(hInst, 0, cmdline, nShow, "<game\bin\win64>", "csgo"), the way cs2.exe does it
```

**Linux (`cs2_gc_launcher`, started by `run_cs2_gc.sh`; no GUI launcher):**
```
cs2_gc_launcher (native ELF x64 entry point)
 ├─ exports BSecureAllowed, CountFilesCompletedTrustCheck, etc.
 ├─ restarts itself with -insecure if needed
 ├─ finds CS2 (libraryfolders.vdf / -cs2path / its own folder)
 ├─ loads game/bin/linuxsteamrt64/libtier0.so and libengine2.so
 ├─ installs the GC:
 │   ├─ finds steamclient.so via dl_iterate_phdr or Steam paths
 │   ├─ hooks steamclient.so!CreateInterface via funchook
 │   │     ├─ SteamGameCoordinator001 → ClientGC / ServerGC
 │   │     └─ SteamUser023 / SteamGameServer015 / SteamFriends017
 │   └─ hooks SteamAPI_RegisterCallback / RunCallbacks
 └─ Source2Main(argc, argv, "<game/bin/linuxsteamrt64>", "csgo")
```

The CS2 GC protobufs are dumped from the descriptors in `client.dll`, the Steam interface layouts from the flat API in `steam_api64.dll`, and `items_game.txt` is read from `pak01_dir.vpk` at runtime.

## Project layout

```
cs2_gc/        the GC: client and server logic, inventory, item schema, Steam hooks, VPK, CSForge (manifest v2, content.json, Lua, events, Panorama, install)
launcher/      cs2_gc.exe (Windows) / cs2_gc_launcher (Linux)
launcher_gui/  cs2_gc_launcher.exe: Windows GUI launcher (launch, settings, editors, bot difficulty, pack mod)
protobufs/     CS2 GC protobufs (dumped from client.dll); csgo_original/ has csgo_gc's for comparison
steamworks/    Steamworks headers and the generated interface proxies
tests/         the offline self-test (cs2_gc_selftest.exe / cs2_gc_selftest) and Python tests
tools/         protobuf/interface dumpers, the editor catalogue generator, csforge.py CLI, mod tools, packaging
mods/upgrader/ the upgrader mod, installed into release\cs2_gc\mods by the build
examples/mods/ a demo mod and the lua_weekly Lua example
schemas/       mod.schema.json (mod.json Draft-07 schema)
CSForge_API.md generated Lua/events/manifest API reference
templates/ci/  GitHub Actions workflow template for CSForge mod projects
webe/csforge/  static CSForge mod catalogue and mod pages
editor/        the web inventory editor (a fork of csgo_invedit) with the CS2 catalogue
build.cmd, build.sh                Windows & Linux build scripts
run_cs2_gc.cmd, run_cs2_gc.sh      Windows & Linux launcher scripts
cleanup_cs2_folder.cmd, cleanup_cs2_folder.sh  Windows & Linux game folder cleanup scripts
open_editor.cmd                    inventory editor shortcut
examples/      config.txt, inventory.txt, items_extra.txt, price_sheet.txt, a demo mod
reference/     the original csgo_gc README
```

## Bug reports

Open an issue with what you did, what happened and `gc_log.txt`. If it doesn't look GC related, check first that it doesn't happen in the normal game launched from Steam.

## License

[2-Clause BSD](LICENSE), like csgo_gc.

## Credits

- **Mikko Kokko** - author of [csgo_gc](https://github.com/mikkokko/csgo_gc) and [csgo_invedit](https://github.com/mikkokko/csgo_invedit)
- **Theeto** - code reused in csgo_gc from its predecessor project, unusual loot lists
- **wr4th** - the CS2 port, CSForge, the upgrader
- [ByMykel/CSGO-API](https://github.com/ByMykel/CSGO-API) - item image links and case data
- [market.csgo.com](https://market.csgo.com) - the upgrader's prices

Counter-Strike and Counter-Strike 2 are trademarks of Valve Corporation.
