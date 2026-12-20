# Native mod test

`hello_native_mod.c` is a minimal Windows x64 DLL for testing `native_mods`.

Build and place it into the release data folder:

```bat
examples\native_mods\build.cmd
```

Then enable native mods in the launcher settings (or set `"native_mods" "1"` in `config.txt`) and start the game. When the DLL is loaded, it writes `hello_native_mod_loaded.txt` next to itself (`release\cs2_gc\native_mods\hello_native_mod_loaded.txt`) and adds a `Loaded native mod` line to `gc_log.txt`.

With `"native_mods" "0"` the DLL is not executed; `gc_log.txt` gets a `Native mod skipped` line instead.
