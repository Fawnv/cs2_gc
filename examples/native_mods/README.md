# Native mods

`hello_native_mod.c` is a minimal Windows x64 DLL for testing native mod loading.
`csforge_api/` provides shared bridge methods for CSForge mods, including
Win32 cursor visibility (also exposed to Lua as `csforge.ui.*`) and Panorama
diagnostic logging. `physgun/` is a
standalone GMod-style physgun (grab/freeze physics props, `physgun.*` bridge
methods, status label in `examples/mods/physgun`).

## ABI v1

Headers: `cs2_gc/native_mod_api.h`.

A native mod exports:

```c
int32_t __cdecl CsForgeNativeMod_GetApiV1(uint32_t hostAbi, CsforgeNativeModV1 *modApi);
```

The host sends `CSFORGE_NATIVE_HOST_ABI_V1` and a table of host callbacks (`log`, `get_data_path`,
`get_game_path`). The DLL fills `CsforgeNativeModV1` with its id and lifecycle callbacks:

- `init(context, host)` — called once during `NativeMods::Install()` after config is loaded.
- `tick(context)` — called from the game-thread `SteamAPI_RunCallbacks` hook.
- `can_handle(context, method)` — called on the ClientGC thread; it must only inspect the method name.
- `on_bridge(context, request_id, method, params_json, result, error)` — called on the game thread from `tick`;
  return `1` with a JSON result, `-1` with an error, or `0` to decline.
- `shutdown(context)` — called by `NativeMods::Shutdown()`.

Legacy DLLs without the exported function still load, with a log line, and receive no lifecycle calls.

## Bridge flow

`CsforgeBridge.Invoke(method, params)` → `GcBridge::ProcessRequest` → `NativeMods::EnqueueBridge` on the ClientGC
thread. The queue only copies the method/params and asks each mod's `can_handle`. The actual `on_bridge` callback
runs in `NativeMods::Tick()` on the game thread, so entity APIs are never called from the GC worker thread.
Responses go back through `event.strings["result"]` and the existing Panorama mailbox; no new transport is needed.
If no native mod claims a method, the existing `on_bridge` event-bus fallback still runs. A full queue returns an
explicit bridge error instead of hanging.

## Examples

Build the compatibility test DLL:

```bat
examples\native_mods\build.cmd
```

Build csforge_api and physgun the same way (`csforge_api\build.cmd`,
`physgun\build.cmd`); both land in `release\cs2_gc\native_mods\`.

Run the root `build.cmd` with write access to `Fawnv/trusted_dlls` to publish the DLL's SHA-256.
`hello_native_mod` writes `hello_native_mod_loaded.txt` next to itself.

The loader uses the GitHub list to verify DLLs at startup. Set `"native_mods" "0"` in `config.txt` to
disable all DLL mods. With native mods enabled, `"allow_untrusted_native_mods" "1"` also permits DLLs
with an unknown or mismatched SHA-256.
