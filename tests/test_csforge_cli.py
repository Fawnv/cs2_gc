"""Tests for tools/csforge.py: run with python -m unittest discover -s tests -p "test_csforge_cli.py"."""
import hashlib
import importlib.util
import json
import subprocess
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CLI = ROOT / "tools" / "csforge.py"

_spec = importlib.util.spec_from_file_location("csforge_cli", CLI)
csforge = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(csforge)


def write(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8", newline="\n")


class VersionTests(unittest.TestCase):
    def test_ranges(self):
        self.assertTrue(csforge.matches_range("1.42.0.2", ">=1.42.0 <1.43.0"))
        self.assertFalse(csforge.matches_range("1.43.0", ">=1.42.0 <1.43.0"))
        self.assertTrue(csforge.matches_range("1.9.9", "^1.2.3"))
        self.assertFalse(csforge.matches_range("2.0.0", "^1.2.3"))
        self.assertTrue(csforge.matches_range("1.2.9", "~1.2.3"))
        self.assertFalse(csforge.matches_range("1.3.0", "~1.2.3"))
        self.assertTrue(csforge.matches_range("1.2.5", "1.2"))
        self.assertFalse(csforge.matches_range("1.3.0", "1.2"))
        self.assertTrue(csforge.matches_range("1.2.5", "1.2.*"))
        self.assertTrue(csforge.matches_range("5.0.0", "*"))
        self.assertTrue(csforge.matches_range("0.4.0", ">=1.0 || <0.5"))
        self.assertFalse(csforge.matches_range("0.7.0", ">=1.0 || <0.5"))

    def test_bad_range(self):
        with self.assertRaises(ValueError):
            csforge.validate_range(">=banana")
        with self.assertRaises(ValueError):
            csforge.validate_range("^")


class CliTests(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory(prefix="csforge_cli_")
        self.tmp = Path(self._tmp.name)

    def tearDown(self):
        self._tmp.cleanup()

    def run_cli(self, *args, cwd=None):
        return subprocess.run(
            [sys.executable, str(CLI), *map(str, args)],
            cwd=str(cwd or self.tmp), capture_output=True, text=True, encoding="utf-8", errors="replace")

    def test_new_build_publish_run(self):
        res = self.run_cli("new", "life_mod")
        self.assertEqual(res.returncode, 0, res.stderr)
        project = self.tmp / "life_mod"
        self.assertTrue((project / "mod.json").is_file())
        self.assertTrue((project / "scripts" / "main.lua").is_file())
        manifest = json.loads((project / "mod.json").read_text(encoding="utf-8"))
        self.assertEqual(manifest["id"], "life_mod")
        self.assertEqual(manifest["api"], 1)

        res = self.run_cli("doctor", "--project-only", "--strict", cwd=project)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)

        res = self.run_cli("build", cwd=project)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        archive = project / "dist" / "life_mod-0.1.0.zip"
        self.assertTrue(archive.is_file())
        with zipfile.ZipFile(archive) as z:
            names = z.namelist()
        self.assertIn("life_mod/mod.json", names)
        self.assertIn("life_mod/scripts/main.lua", names)
        self.assertTrue(all(n.startswith("life_mod/") for n in names))

        res = self.run_cli("publish", "--base-url", "https://example.invalid/mods", cwd=project)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        index = json.loads((project / "dist" / "index.json").read_text(encoding="utf-8"))
        entry = index["mods"]["life_mod"]["versions"]["0.1.0"]
        self.assertEqual(entry["sha256"], hashlib.sha256(archive.read_bytes()).hexdigest())
        self.assertEqual(entry["url"], "https://example.invalid/mods/life_mod-0.1.0.zip")
        self.assertEqual(index["mods"]["life_mod"]["latest"], "0.1.0")

        data = self.tmp / "data"
        res = self.run_cli("run", "--no-launch", "--data", data, cwd=project)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        deployed = data / "mods" / "life_mod"
        self.assertTrue((deployed / "scripts" / "main.lua").is_file())
        self.assertIn('"mods"\t"1"', (data / "config.txt").read_text(encoding="utf-8"))
        self.assertFalse((deployed / "dist").exists())

        # edits are synced, stale files in the deployed copy are removed
        write(project / "scripts" / "main.lua", "-- edited\n")
        write(deployed / "scripts" / "stale.lua", "-- old\n")
        res = self.run_cli("run", "--no-launch", "--data", data, cwd=project)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertEqual((deployed / "scripts" / "main.lua").read_text(encoding="utf-8"), "-- edited\n")
        self.assertFalse((deployed / "scripts" / "stale.lua").exists())

        res = self.run_cli("watch", "--once", "--data", data, cwd=project)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)

    def test_doctor_errors_and_json(self):
        project = self.tmp / "broken"
        write(project / "mod.json", json.dumps({
            "id": "broken", "version": "1.0.0", "api": 2, "depends": ["missing >=1.0.0"],
        }))
        write(project / "panorama.txt", '"panorama" { "1" { "file" "panorama/scripts/mainmenu.vts_c" "anchor" "anchor.js" "code" "missing.js" } }')
        write(project / "scripts" / "bad.lua", "local t = os.time()\n")
        res = self.run_cli("doctor", "broken", "--project-only", "--json")
        self.assertNotEqual(res.returncode, 0)
        payload = json.loads(res.stdout)
        self.assertFalse(payload["ok"])
        texts = " | ".join(d["text"] for d in payload["diagnostics"])
        self.assertIn("API 2", texts)
        self.assertIn("anchor.js", texts)
        self.assertIn("code \"missing.js\"", texts)
        self.assertTrue(any(d["level"] == "warning" and "os" in d["text"] for d in payload["diagnostics"]))

        # a warning alone fails only with --strict
        write(project / "mod.json", json.dumps({"id": "broken", "version": "1.0.0"}))
        (project / "panorama.txt").unlink()
        res = self.run_cli("doctor", "broken", "--project-only")
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        res = self.run_cli("doctor", "broken", "--project-only", "--strict")
        self.assertNotEqual(res.returncode, 0)

    def test_doctor_valid_panorama(self):
        project = self.tmp / "pano"
        write(project / "mod.json", json.dumps({"id": "pano", "version": "0.1.0", "api": 1}))
        write(project / "panorama.txt", '''"panorama" {
            "1" {
                "file" "panorama/scripts/mainmenu.vts_c"
                "selector" "function _Init"
                "patchpoint" "test.init"
                "mode" "after"
                "code" "panorama/init.js"
            }
        }''')
        write(project / "panorama" / "init.js", "console.log('hi');\n")
        res = self.run_cli("doctor", "pano", "--project-only", "--strict")
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)

    def test_ids_duplicates_and_auto(self):
        data = self.tmp / "data"
        for folder, entry_id in (("a", 50001), ("b", 50001)):
            write(data / "mods" / folder / "mod.json", json.dumps({"id": folder, "version": "1.0.0"}))
            write(data / "mods" / folder / "content.json", json.dumps({"entries": [{
                "type": "paint_kit", "id": entry_id, "name": "kit_" + folder,
                "material": "materials/x.vcompmat", "rarity": "rare",
                "style": 0, "wear_min": 0.0, "wear_max": 1.0,
            }]}))
        write(data / "mods" / "c" / "mod.json", json.dumps({"id": "c", "version": "1.0.0"}))
        write(data / "mods" / "c" / "content.json", json.dumps({"entries": [{
            "type": "paint_kit", "id": "auto", "name": "kit_c",
            "material": "materials/x.vcompmat", "rarity": "rare",
            "style": 0, "wear_min": 0.0, "wear_max": 1.0,
        }]}))
        res = self.run_cli("ids", "--data", data, "--json")
        self.assertEqual(res.returncode, 1)
        payload = json.loads(res.stdout)
        self.assertEqual(payload["duplicates"][0]["id"], 50001)
        auto = [r for r in payload["mods"] if r["mod"] == "c"][0]
        self.assertEqual(auto["declared"], "auto")
        self.assertEqual(auto["resolved"], 50000)
        (data / "mods" / "b" / "content.json").unlink()
        res = self.run_cli("ids", "--data", data, "--json")
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)

    def test_panorama_conflict_and_deps(self):
        diag = csforge.Diagnostics()
        one = self.tmp / "one"
        two = self.tmp / "two"
        for folder, mod_id in ((one, "one"), (two, "two")):
            write(folder / "mod.json", json.dumps({"id": mod_id, "version": "1.0.0"}))
            write(folder / "panorama.txt", '''"panorama" { "1" {
                "file" "panorama/scripts/mainmenu_inventory.vts_c"
                "anchor" "a.js" "patchpoint" "shared.point" "code" "c.js" } }''')
            write(folder / "a.js", "anchor();\n")
            write(folder / "c.js", "patch();\n")
        write(two / "mod.json", json.dumps({"id": "two", "version": "1.0.0", "depends": ["one >=2.0.0"]}))
        mods = [csforge.load_project(one, diag, "one", True), csforge.load_project(two, diag, "two", True)]
        csforge.check_set(mods, diag, game_version="1.42.0.2")
        texts = [item[2] for item in diag.items]
        self.assertTrue(any("panorama patch conflict" in t for t in texts), texts)
        self.assertTrue(any("has 1.0.0" in t for t in texts), texts)


    def test_install_from_index_with_deps_and_site(self):
        dist = self.tmp / "dist"
        index = dist / "index.json"
        base = self.tmp / "base_mod"
        addon = self.tmp / "addon_mod"
        write(base / "mod.json", json.dumps({"id": "base_mod", "name": "Base Mod", "version": "1.0.0", "api": 1, "author": "tester"}))
        write(base / "scripts" / "base.lua", "csforge.log('base')\n")
        write(addon / "mod.json", json.dumps({
            "id": "addon_mod", "name": "Addon Mod", "version": "2.0.0", "api": 1,
            "description": "needs the base", "depends": ["base_mod >=1.0.0 <1.1.0"],
        }))
        write(addon / "scripts" / "addon.lua", "csforge.log('addon')\n")
        res = self.run_cli("publish", str(base), "--out", dist, "--index", index)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        # add a newer base version that the addon's range excludes
        write(base / "mod.json", json.dumps({"id": "base_mod", "name": "Base Mod", "version": "1.1.0", "api": 1}))
        res = self.run_cli("publish", str(base), "--out", dist, "--index", index)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        res = self.run_cli("publish", str(addon), "--out", dist, "--index", index)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)

        data = self.tmp / "data"
        res = self.run_cli("install", "addon_mod", "--index", index, "--data", data, "--dry-run")
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertIn("base_mod 1.0.0", res.stdout)
        self.assertIn("addon_mod 2.0.0", res.stdout)
        self.assertLess(res.stdout.index("base_mod 1.0.0"), res.stdout.index("addon_mod 2.0.0"))
        self.assertFalse((data / "mods" / "addon_mod").exists())

        res = self.run_cli("install", "addon_mod", "--index", index, "--data", data)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertTrue((data / "mods" / "base_mod" / "scripts" / "base.lua").is_file())
        self.assertTrue((data / "mods" / "addon_mod" / "scripts" / "addon.lua").is_file())
        base_manifest = json.loads((data / "mods" / "base_mod" / "mod.json").read_text(encoding="utf-8"))
        self.assertEqual(base_manifest["version"], "1.0.0")

        # update/migration keeps user state and moves an old folder with the same id to _trash
        base_manifest["enabled"] = False
        base_manifest["priority"] = 7
        (data / "mods" / "base_mod" / "mod.json").write_text(json.dumps(base_manifest), encoding="utf-8")
        shutil_move = self.tmp / "moved"
        old_folder = data / "mods" / "base_mod"
        renamed = data / "mods" / "old_base"
        old_folder.rename(renamed)
        res = self.run_cli("install", "base_mod", "--index", index, "--data", data, "--version", "1.0.0")
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertFalse(renamed.exists())
        self.assertTrue((data / "mods" / "_trash" / "old_base").is_dir())
        updated = json.loads((data / "mods" / "base_mod" / "mod.json").read_text(encoding="utf-8"))
        self.assertFalse(updated["enabled"])
        self.assertEqual(updated["priority"], 7)

        # downgrade is refused unless --force
        res = self.run_cli("install", "base_mod", "--index", index, "--data", data, "--version", "1.0.0")
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        write(base / "mod.json", json.dumps({"id": "base_mod", "name": "Base Mod", "version": "1.1.0", "api": 1}))
        res = self.run_cli("install", "base_mod", "--index", index, "--data", data, "--version", "1.1.0")
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        res = self.run_cli("install", "base_mod", "--index", index, "--data", data, "--version", "1.0.0")
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("downgrade", res.stderr)

        # a tampered checksum fails before touching the mods folder
        bad_data = self.tmp / "bad_data"
        tampered = json.loads(index.read_text(encoding="utf-8"))
        tampered["mods"]["addon_mod"]["versions"]["2.0.0"]["sha256"] = "0" * 64
        bad_index = dist / "bad_index.json"
        bad_index.write_text(json.dumps(tampered), encoding="utf-8")
        res = self.run_cli("install", "addon_mod", "--index", bad_index, "--data", bad_data, "--no-deps")
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("sha256 mismatch", res.stderr)
        self.assertFalse((bad_data / "mods" / "addon_mod").exists())

        # static site from the index
        site = self.tmp / "site"
        res = self.run_cli("site", "--index", index, "--out", site)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        catalog = (site / "index.html").read_text(encoding="utf-8")
        self.assertIn("Base Mod", catalog)
        self.assertIn("Addon Mod", catalog)
        self.assertTrue((site / "index.json").is_file())
        page = (site / "mods" / "addon_mod.html").read_text(encoding="utf-8")
        self.assertIn("2.0.0", page)
        self.assertIn("base_mod &gt;=1.0.0 &lt;1.1.0", page)


if __name__ == "__main__":
    unittest.main()
