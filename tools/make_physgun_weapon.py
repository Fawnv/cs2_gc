"""Install Physgun controls on the stock Zeus equipment slot."""

import argparse
import re
from pathlib import Path

import weapon_editor as editor

SLUG = "csforge_physgun"
STOCK_DEFINITION = 31
OVERRIDE_HEADER = "// Generated Physgun equipment override\n"


def remove_old_inventory_item(path, definition):
    if not path.is_file():
        return
    original = path.read_text(encoding="utf-8")
    item = re.compile(r'^\t"\d+"\s*\n\t\{\n(?P<fields>(?:(?!^\t\}).*\n)*)\t\}\n', re.MULTILINE)
    target = re.compile(r'^\t\t"def_index"\s+"' + str(definition) + r'"$', re.MULTILINE)
    updated = item.sub(lambda m: "" if target.search(m["fields"]) else m[0], original)
    if updated != original:
        path.with_name(path.name + ".before_physgun_zeus").write_bytes(path.read_bytes())
        path.write_text(updated, encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cs2", required=True, help="CS2 installation folder")
    parser.add_argument("--data", type=Path, required=True, help="CSForge data folder")
    parser.add_argument("--add-item", action="store_true", help=argparse.SUPPRESS)
    options = parser.parse_args()
    we = editor.WeaponEditor(editor.msm.Game(options.cs2), str(options.data.resolve()), "Custom weapons")
    previous = we.weapons.get(SLUG)
    donor = we.donor("weapon_taser")
    if previous:
        shared = {path for key, weapon in we.weapons.items() if key != SLUG for path in weapon.get("files", [])}
        for path in previous.get("files", []):
            if path not in shared:
                we.remove_file(path)
        if not previous.get("stockSlot"):
            remove_old_inventory_item(options.data / "inventory.txt", previous["defIndex"])

    override = Path(we.mod.dir) / "items_game_override.txt"
    if override.is_file() and override.read_text(encoding="utf-8").startswith(OVERRIDE_HEADER):
        override.unlink()

    we.weapons[SLUG] = {
        "slug": SLUG, "name": "Physgun", "description": "CSForge tool in the Zeus slot.",
        "weaponName": donor.key, "donor": donor.key, "defIndex": STOCK_DEFINITION,
        "rarity": "ancient", "stats": we.stats({}, donor), "model": donor.model,
        "files": [], "icon": editor.ICON_PATH.format(name=donor.key),
        "nonFiring": True, "stockSlot": STOCK_DEFINITION,
    }
    we.save_manifest()
    we.write_weapons_script()
    we.write_items()
    (options.data / "physgun_item.txt").write_text(f"{STOCK_DEFINITION}\n", encoding="ascii")
    print("Physgun configured for stock Zeus x27 (definition 31)")


if __name__ == "__main__":
    main()
