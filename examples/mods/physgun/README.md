# Physgun

GMod-style physgun for local CS2 matches. Grab and move physics props, living bots
and other players. Rotate and freeze held props.

## Native or plain CSForge (Panorama) mod? — native

A Panorama/CSForge-only physgun cannot work: JS cannot read the local
player's eye position or view angles, cannot trace what is under the
crosshair, cannot enumerate entities with their transforms, and has no
per-tick way to move an existing entity. Its only entity tool is the
fire-and-forget `ent_create` console command, which returns no handle to
the spawned prop — there is nothing to grab afterwards.

So the physgun is a **native mod** (`examples/native_mods/physgun`). The native DLL owns entity lookup, the local-player view,
transform writes and physics freeze on the game thread; this Panorama mod is
only a status label over the bridge (`physgun.status`).

## Components

- Native DLL: `examples/native_mods/physgun` → `release\cs2_gc\native_mods\physgun.dll`
- Panorama mod: this folder (status hint only)
- Host ABI: `cs2_gc/native_mod_api.h`; loader: `cs2_gc/native_mods.cpp`

Build the DLL:

```bat
examples\native_mods\physgun\build.cmd
```

Enable CSForge mods in the game config. If you rebuilt the Physgun DLL locally, enable
**Untrusted native mods** in the launcher to load it before its SHA-256 is listed on GitHub.

```ini
"mods" "1"
```

Then `csforge run examples/mods/physgun` (or install this mod's zip from the
launcher Mods tab), start Practice with bots, and press **P**.

## Controls

To install the Physgun in the Zeus equipment slot, close the game and run:

```powershell
python tools/make_physgun_weapon.py --cs2 'C:\Program Files (x86)\Steam\steamapps\common\Counter-Strike Global Offensive' --data release/cs2_gc
```

Enable **Custom weapons** and **Physgun**. Buy **Zeus x27** in local practice and select it to use the
Physgun. Holstering it releases the held target. The Physgun mod supplies the in-match model and
materials at the stock Zeus model path. The inventory and equipment menus use the stock name and
icon. The installer removes the Zeus charge in the local weapon configuration and records its
definition in `physgun_item.txt`. The mod mutes the Zeus weapon sounds and replaces its muzzle flash
and tracer with empty particle definitions.

| Input | Action |
|---|---|
| `P` | enable / disable the physgun in legacy mode (without `physgun_item.txt`) |
| LMB tap | grab the prop, bot or player under the crosshair, then tap again to drop it |
| LMB hold | grab while held; releasing after a hold drops it |
| RMB tap while holding | freeze a prop in place or release a bot or player |
| RMB tap while idle | freeze / unfreeze the prop under the crosshair |
| Mouse wheel, `PgUp` / `PgDn` while holding | push / pull (hold distance 48–600) |
| Hold `R` and move the mouse | rotate the held prop around the grab point on the camera's horizontal and vertical axes |

Input is polled by the DLL with `GetAsyncKeyState` on the game thread, so
`P` also flips while typing in chat/console (v1 limitation). The legacy `P` mode still passes
LMB through to the equipped weapon.

Picking scans occupied chunks of the entity table with fault-guarded reads.
The search time appears as `scan=… ms` in `gc_log.txt`.

## How grabbing works

The engine is gated on the pinned build (`PatchVersion=1.42.0.2`,
`SourceRevision=11349698` in `steam.inf`) and on byte signatures of the
`server.dll` entity lookup, transform and physics motion routines; on
any other build the DLL logs the exact reason to `gc_log.txt` and does
nothing. There is no verified surface-trace interface on this build, so
picking checks prop origins against a cone around the crosshair and tests the
view ray against approximate standing or crouching player bounds. The grab
range is 600 units.
While held, the prop's physics body is frozen with `DisableMotion` and
moved each tick to `eye + forward * holdDistance + grabOffset`. Dropping
calls `EnableMotion` to return the body to simulation at its new position.
RMB deliberately leaves the body frozen until it is unfrozen again.
Held bots and players are repositioned each tick with their velocity cleared.
They retain their view angles and resume normal movement when released.

Props need a working physics body to be grabbable — the ones from the
`prop_menu` mod already have one (see its README on physics models).

## Bridge methods

`physgun.status`, `physgun.toggle`, `physgun.set_enabled {enabled}`,
`physgun.grab`, `physgun.release`, `physgun.freeze_held`,
`physgun.set_distance {distance}` — the Panorama label polls `status` twice
a second. Status reports `ready`, `enabled`, `state`
(`disabled|not_ready|idle|held`), `held_index`, `held_player`, `target_index`,
`hold_distance`, `build` and `reason`.

## Scope and limits

- Local game / Practice with bots only; writes go to the local `server.dll`.
- Physics props must be `prop_physics`, `prop_physics_multiplayer` or `prop_physics_override` with an active physics body.
- Picking uses approximate bounds for players and prop origins. World geometry
  such as walls does not occlude the pick.
- On a different CS2 build everything is disabled with a reason in `gc_log.txt`.
