"""The mod.json manifest the tools write for their CSForge mods."""
import json
import os


def write_manifest(mod_dir, name, description, priority=0, *, replace=True):
    """Write <mod_dir>/mod.json and return its path.

    replace=False creates one only when the mod has neither mod.json nor the old mod.txt, so an
    existing mod keeps the manifest the Mods tab edits (enabled, priority, dependencies...)."""
    path = os.path.join(mod_dir, "mod.json")
    legacy = os.path.join(mod_dir, "mod.txt")
    if not replace and (os.path.exists(path) or os.path.exists(legacy)):
        return path
    os.makedirs(mod_dir, exist_ok=True)
    if replace and os.path.exists(legacy):
        os.remove(legacy)
    data = {
        "name": name,
        "description": description,
        "api": 1,
        "enabled": True,
        "priority": int(priority),
    }
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        json.dump(data, f, ensure_ascii=False, indent=2)
        f.write("\n")
    return path
