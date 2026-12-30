# CSForge API

Windows native library for shared CSForge mod features. Install one copy of
`csforge_api.dll` in `cs2_gc\native_mods` for all mods that use its bridge methods.

## UI methods

- Panorama JS: `CsforgeBridge.Invoke('ui.set_cursor_visible', { visible: true })`
  (also `ui.show_cursor`, `ui.hide_cursor`, `ui.get_cursor_visible`)
- Panorama diagnostics: `CsforgeBridge.Invoke('ui.log', { note: 'HUD ready' })`
  writes to `gc_log.txt`.
- Lua: `csforge.ui.set_cursor_visible(bool)`, `csforge.ui.show_cursor()`,
  `csforge.ui.hide_cursor()` — the host Lua runtime queues the same bridge
  method, applied by this DLL on the game thread.

## Build and install

```bat
examples\native_mods\csforge_api\build.cmd
```

The build writes to `release\cs2_gc\native_mods\csforge_api.dll`. Run the root
`build.cmd` afterward to publish this DLL's SHA-256 to `Fawnv/trusted_dlls`. Publishing requires write access.
When upgrading, replace `cursor_unlock.dll`
with `csforge_api.dll` so one provider handles the UI methods.

Panorama's `UiToolkitAPI.AddDenyInputFlagsToGame(..., 'CaptureMouse')` directs
clicks to the HUD and stops view rotation. The cursor methods provide the Win32
visibility fallback used by `prop_menu`.

## Require the API from a mod

Add the API id to the existing `depends` array in `mod.json`:

```json
{
  "id": "my_hud",
  "depends": ["csforge_api"]
}
```

CSForge checks that a native mod with the id `csforge_api` initialized successfully.
If it is unavailable, CSForge skips the dependent mod and reports the reason in
`gc_log.txt` and the Mods tab. The DLL has no version metadata, so this dependency
accepts the id alone or `csforge_api *`.

## Add a bridge method

Implement a handler and add it to `kBridgeMethods` in `csforge_api.cpp`.
CSForge uses the same table to discover and dispatch methods. Handlers run on
the game thread through the native mod ABI.
