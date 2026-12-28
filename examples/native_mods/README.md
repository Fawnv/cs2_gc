# Native mods

Native mods are Windows x64 DLLs placed directly in `cs2_gc\native_mods`. They are loaded
only when `config.txt` has `"native_mods" "1"` (off by default; the launcher warns before
enabling them). With `"native_mods" "0"` no DLL is loaded, and every skipped DLL is named in
a `Native mod skipped` line in `gc_log.txt`. DLLs run arbitrary code inside the game process,
so only use files from sources you trust.

The host loads only top-level `.dll` files in `native_mods`, in sorted file name order.

## ABI v1

[`cs2_gc/native_mod_api.h`](../../cs2_gc/native_mod_api.h) is the complete, self-contained C
and C++ contract. It has no dependency on other `cs2_gc` headers. The host calls:

```c
int32_t CsForgeNativeMod_GetApiV1(uint32_t host_abi, CsforgeNativeModV1 *mod_api);
```

`host_abi` is `CSFORGE_NATIVE_HOST_ABI_V1` (1). The host passes a zero-initialized
`CsforgeNativeModV1` with `struct_size` set; the mod returns non-zero and fills the table
with `abi_version = CSFORGE_NATIVE_MOD_ABI_V1`, a stable non-empty `id`, and all lifecycle
callbacks (`init`, `tick`, `can_handle`, `on_bridge`, `shutdown`). Returning 0 or an
incompatible table causes the DLL to be rejected and logged before `init` runs.

Lifecycle:

- `init(context, host)` runs once during startup, before Steam hooks are installed. It
  returns non-zero on success. If it returns 0 the mod is rejected; `shutdown` is not called.
  The host table provides `log`, `get_data_path` and `get_game_path`. The path callbacks
  return the required buffer size including the NUL byte, support size queries with
  `buffer == NULL`, truncate safely, and return absolute paths without a trailing separator.
- `tick(context)` runs on the game thread from the Steam callback hook, after that frame's
  queued bridge requests. Keep it short.
- `can_handle(context, method)` runs on the ClientGC worker thread when a bridge request
  arrives. It must only inspect the method name and return non-zero to claim it—no game or
  entity APIs and no blocking.
- `on_bridge(context, request_id, method, params_json, result_json, result_capacity,
  error, error_capacity)` runs on the game thread from `tick`. If several mods claim a
  method they are tried in load order. Return `> 0` with a NUL-terminated JSON value in
  `result_json` (delivered to JS as `result.native`), return `< 0` with an optional
  NUL-terminated error message, or return `0` to decline so the next claimant is tried. If
  all claimants decline, the bridge request fails.
- `shutdown(context)` runs once on the normal host shutdown path after the game loop
  returns, for every mod whose `init` succeeded. No callbacks follow it. It is not called
  on a crash or forced process termination.

C++ exceptions must not cross the ABI boundary. ABI v1 limits: method names up to 256 bytes,
params up to 1 MiB, result buffer 1 MiB including NUL, error buffer 4096 bytes including
NUL, and up to 256 queued bridge requests. Invalid, oversized or over-capacity requests fail
with an explicit bridge error. An unclaimed method falls back to the event bus; a method
claimed by a native mod never does.

## Legacy DLLs

A DLL without the `CsForgeNativeMod_GetApiV1` export keeps the old load-only behavior: the
host still loads it and writes `Loaded native mod: <path>` to `gc_log.txt`, but makes no
lifecycle or bridge calls into it. This preserves existing DLLs while ABI v1 mods opt in by
exporting the symbol.

## Test DLL

`hello_native_mod.c` is a minimal legacy Windows x64 DLL for testing `native_mods`. Build
and place it into the release data folder:

```bat
examples\native_mods\build.cmd
```

With `"native_mods" "1"` it writes `hello_native_mod_loaded.txt` next to itself
(`release\cs2_gc\native_mods\hello_native_mod_loaded.txt`) and adds a `Loaded native mod`
line to `gc_log.txt`. With `"native_mods" "0"` it is not executed and gets a
`Native mod skipped` line instead.

The isolated ABI host contract test is built as `cs2_gc_native_abi_test` with test fixture
DLLs; it covers validation, init failure without shutdown, legacy loading, disabled skipping,
threaded bridge routing, bounded queues, callbacks and shutdown without needing CS2.
