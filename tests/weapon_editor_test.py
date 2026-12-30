r"""Tests of the weapon editor (tools/weapon_editor.py) against the installed CS2 files.

    python -B tests\weapon_editor_test.py
    python -m unittest tests.weapon_editor_test

Needs CS2 (found through Steam, or CS2_DIR set) and numpy/pillow. Writes only into a temporary
folder. In-game behaviour (does the client accept the new item?) is not testable offline.
"""
import io
import json
import os
import re
import shutil
import sys
import tempfile
import unittest

import numpy as np
from PIL import Image

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, "tools"))

import make_skin_mod as msm  # noqa: E402
import source2 as s2  # noqa: E402
import weapon_editor as we  # noqa: E402
import weapon_model as wm  # noqa: E402


def find_cs2():
    if os.environ.get("CS2_DIR"):
        return os.environ["CS2_DIR"]
    try:
        return we.find_cs2()
    except Exception:
        return None


CS2 = find_cs2()


@unittest.skipUnless(CS2, "CS2 not found (set CS2_DIR)")
class WeaponEditorTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.data = tempfile.mkdtemp(prefix="we_test_", dir=os.environ.get("TEMP"))
        with open(os.path.join(cls.data, "inventory.txt"), "w", encoding="utf-8", newline="\n") as f:
            f.write('"items"\n{\n}\n"account"\n{\n}\n"default_equips"\n{\n}\n')
        cls.game = msm.Game(CS2)
        cls.editor = we.WeaponEditor(cls.game, cls.data, "Custom weapons")

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.data, ignore_errors=True)

    def setUp(self):
        """Every test starts from an empty mod: the tools share one data folder, and a weapon left by
        another test would change the ids and the file list it sees."""
        mods = os.path.join(self.data, "mods")
        if os.path.isdir(mods):
            shutil.rmtree(mods, ignore_errors=True)
        with open(os.path.join(self.data, "inventory.txt"), "w", encoding="utf-8", newline="\n") as f:
            f.write('"items"\n{\n}\n"account"\n{\n}\n"default_equips"\n{\n}\n')
        self.__class__.editor = we.WeaponEditor(self.game, self.data, "Custom weapons")

    def mod_path(self, *parts):
        return os.path.join(self.data, "mods", "weapons", *parts)

    # -- the pieces --

    def test_game_model(self):
        donor = self.editor.donor("weapon_knife_karambit")
        info = donor.model_info(self.game)
        self.assertIn("weapon", info.bones)
        self.assertGreater(len(info.triangles), 1000)
        blob = info.mesh_bytes()
        self.assertEqual(blob[:4], b"WGeo")
        length = int.from_bytes(blob[4:8], "little")
        header = json.loads(blob[8:8 + length])
        self.assertEqual(header["triangles"], len(info.triangles))
        self.assertEqual(blob[8 + length:], blob[8 + length:])  # arrays follow the header
        self.assertEqual(len(blob), 8 + length + header["vertices"] * (3 + 3 + 2) * 4 + header["triangles"] * 12)

    def test_donors_are_readable(self):
        donors = self.editor.donors()
        self.assertGreaterEqual(len(donors), 20)
        for key, donor in donors.items():
            self.assertTrue(donor.model.endswith(".vmdl"), key)
            self.assertTrue(donor.skeleton.endswith(".vnmskel"), key)
            self.assertGreater(len(donor.model_info(self.game).bones), 0, key)
            self.assertEqual(self.editor.donor_color(donor).ndim, 3, key)

    def test_bones_group_the_donors(self):
        groups = {}
        for key, donor in self.editor.donors().items():
            groups.setdefault(tuple(donor.model_info(self.game).bones), []).append(key)
        self.assertIn(("weapon", "weapon_offset", "ag1_hand_r"), groups)
        self.assertGreaterEqual(len(groups), 3)

    def test_large_kv3_buffer(self):
        """weapons.vdata_c's DATA block is bigger than the game's 16 KB LZ4 frame: it has to decode,
        and a changed entry has to encode back with every other entry the same."""
        res, entries = self.editor.script()
        block = res.block("DATA")
        self.assertGreater(len(block), 0)
        kv = s2.KV3(block)
        root = kv.nodes()
        root.get("weapon_knife_karambit").get("m_nDamage").set(123)
        again = s2.KV3(kv.encode(root)).decode()
        self.assertEqual(again["weapon_knife_karambit"]["m_nDamage"], 123)
        expected = json.loads(json.dumps(entries))
        expected["weapon_knife_karambit"]["m_nDamage"] = 123
        self.assertEqual(json.loads(json.dumps(again)), expected)

    def test_kv3_header_sizes_are_updated(self):
        """h[5] in a KV3 v5 header is the size of the type stream at the end of buffer 1. A block that
        grew but kept the old number made the client read types past the end of the buffer (a crash
        when the weapon was equipped), and our own decoder can't see it: it reads by buffer length."""
        _, entries = self.editor.script()
        kv = s2.KV3(self.editor.script()[0].block("DATA"))
        root = kv.nodes()
        root.get("weapon_ak47").get("m_nDamage").set(77)
        block = kv.encode(root)
        back = s2.KV3(block)
        tail = back.buffers[1]
        ints_at = s2._align(4 * back.h[22] + back.h[17], back.h[19], 4)
        doubles_at = s2._align(ints_at + 4 * back.h[19], back.h[20], 8)
        types_len = len(tail) - (doubles_at + 8 * back.h[20]) - 4  # minus the trailer
        self.assertEqual(back.h[5], types_len)
        self.assertGreater(back.h[5], 0)

    def test_bad_uploads(self):
        draft = self.editor.new_draft({"donor": "weapon_knife_karambit"})
        with self.assertRaises(ValueError):
            self.editor.update_draft({"id": draft["id"], "model": we._decode("not base64 at all!")})
        with self.assertRaises(KeyError):
            self.editor.draft("no such draft")
        with self.assertRaises(KeyError):
            self.editor.donor("weapon_knife_bayonet_that_isnt_there")

    # -- drafts --

    def test_draft_preview(self):
        draft = self.editor.new_draft({"donor": "weapon_knife_karambit"})
        self.assertEqual(len(draft["compatible"]), len(self.editor.donors()))
        self.assertTrue(self.editor.draft_mesh(self.editor.draft(draft["id"]))[:4] == b"WGeo")
        png = self.editor.draft_color_png(self.editor.draft(draft["id"]))
        self.assertEqual(Image.open(io.BytesIO(png)).size, (self.editor.donor_color(self.editor.donor("weapon_knife_karambit")).shape[1],
                                                            self.editor.donor_color(self.editor.donor("weapon_knife_karambit")).shape[0]))
        icon = Image.open(io.BytesIO(self.editor.draft_icon(self.editor.draft(draft["id"]))))
        self.assertEqual(icon.size, (msm.ICON_W, msm.ICON_H))

    def test_uploaded_model_limits_the_bases(self):
        donor = self.editor.donor("weapon_knife_butterfly")
        info = donor.model_info(self.game)
        import base64
        url = "data:application/octet-stream;base64," + base64.b64encode(info.blob).decode()
        draft = self.editor.new_draft({"donor": "weapon_knife_karambit"})
        updated = self.editor.update_draft({"id": draft["id"], "model": url, "modelName": "butterfly.vmdl_c"})
        self.assertTrue(updated["hasModel"])
        self.assertFalse(updated["imported"])
        self.assertEqual(updated["bones"], info.bones)
        # only the bases with the same bone names
        self.assertIn("weapon_knife_butterfly", updated["compatible"])
        self.assertNotIn("weapon_knife_karambit", updated["compatible"])

    # -- v2: obj / glb / gltf --

    def _obj_url(self):
        """A small knife-shaped OBJ (a blade and a handle) as a data URL."""
        box = [((-0.03, -0.9, -6), (0.03, -0.9, -6), (0.03, 0.9, -6), (-0.03, 0.9, -6)),
               ((-0.03, -0.3, 0), (0.03, -0.3, 0), (0.03, 0.3, 0), (-0.03, 0.3, 0)),
               ((-0.12, -0.32, 0), (0.12, -0.32, 0), (0.12, 0.32, 0), (-0.12, 0.32, 0)),
               ((-0.12, -0.32, 3.2), (0.12, -0.32, 3.2), (0.12, 0.32, 3.2), (-0.12, 0.32, 3.2))]
        lines, count = ["o knife"], 0
        for quad in box:
            lines += ["v %.5f %.5f %.5f" % v for v in quad]
            a, b, c, d = count + 1, count + 2, count + 3, count + 4
            lines += ["f %d %d %d" % (a, b, c), "f %d %d %d" % (a, c, d)]
            count += 4
        raw = ("\n".join(lines) + "\n").encode()
        import base64
        return "data:application/octet-stream;base64," + base64.b64encode(raw).decode()

    def _glb_url(self):
        """A quad as a .glb: 4 vertices, 2 triangles, normals and uv of its own."""
        import base64
        import struct
        pos = np.array([[0, 0, 0], [1, 0, 0], [1, 1, 0], [0, 1, 0]], np.float32)
        uv = np.array([[0, 0], [1, 0], [1, 1], [0, 1]], np.float32)
        nrm = np.array([[0, 0, 1]] * 4, np.float32)
        idx = np.array([0, 1, 2, 0, 2, 3], np.uint16)
        binary = b"".join(a.tobytes() for a in (pos, uv, nrm, idx))
        doc = {"asset": {"version": "2.0"}, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
               "meshes": [{"primitives": [{"attributes": {"POSITION": 0, "TEXCOORD_0": 1, "NORMAL": 2}, "indices": 3}]}],
               "accessors": [{"bufferView": 0, "componentType": 5126, "count": 4, "type": "VEC3"},
                             {"bufferView": 1, "componentType": 5126, "count": 4, "type": "VEC2"},
                             {"bufferView": 2, "componentType": 5126, "count": 4, "type": "VEC3"},
                             {"bufferView": 3, "componentType": 5123, "count": 6, "type": "SCALAR"}],
               "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 48},
                               {"buffer": 0, "byteOffset": 48, "byteLength": 32},
                               {"buffer": 0, "byteOffset": 80, "byteLength": 48},
                               {"buffer": 0, "byteOffset": 128, "byteLength": 12}],
               "buffers": [{"byteLength": len(binary)}]}
        js = json.dumps(doc).encode()
        js += b" " * ((4 - len(js) % 4) % 4)
        body = (struct.pack("<II", len(js), 0x4E4F534A) + js
                + struct.pack("<II", len(binary), 0x004E4942) + binary)
        blob = b"glTF" + struct.pack("<II", 2, 12 + len(body)) + body
        return "data:application/octet-stream;base64," + base64.b64encode(blob).decode()

    def test_import_obj(self):
        draft = self.editor.new_draft({"donor": "weapon_knife_karambit"})
        updated = self.editor.update_draft({"id": draft["id"], "model": self._obj_url(),
                                            "modelName": "knife.obj", "importSize": 9})
        self.assertTrue(updated["imported"])
        self.assertEqual(len(updated["compatible"]), len(self.editor.donors()))  # follows any base
        info = self.editor.draft_model(self.editor.draft(draft["id"]))
        self.assertGreater(len(info.triangles), 0)
        self.assertAlmostEqual(float(np.ptp(info.position[:, 2])), 9.0, places=3)
        self.assertEqual(info.bones, self.editor.donor("weapon_knife_karambit").model_info(self.game).bones)

    def test_import_obj_resizes_and_rebakes_on_another_base(self):
        draft = self.editor.new_draft({"donor": "weapon_knife_karambit"})
        self.editor.update_draft({"id": draft["id"], "model": self._obj_url(), "modelName": "knife.obj"})
        bigger = self.editor.update_draft({"id": draft["id"], "importSize": 14})
        self.assertEqual(bigger["importSize"], 14.0)
        info = self.editor.draft_model(self.editor.draft(draft["id"]))
        self.assertAlmostEqual(float(np.ptp(info.position[:, 2])), 14.0, places=3)
        other = self.editor.update_draft({"id": draft["id"], "donor": "weapon_knife_butterfly"})
        self.assertTrue(other["imported"])
        self.assertEqual(other["bones"], self.editor.donor("weapon_knife_butterfly").model_info(self.game).bones)

    def test_import_glb(self):
        draft = self.editor.new_draft({"donor": "weapon_knife_karambit"})
        updated = self.editor.update_draft({"id": draft["id"], "model": self._glb_url(), "modelName": "quad.glb"})
        self.assertTrue(updated["imported"])
        info = self.editor.draft_model(self.editor.draft(draft["id"]))
        self.assertEqual(len(info.position), 4)
        self.assertEqual(len(info.triangles), 2)
        self.assertEqual(len(info.materials), 1)

    def test_import_builds_a_weapon(self):
        draft = self.editor.new_draft({"donor": "weapon_knife_karambit"})
        self.editor.update_draft({"id": draft["id"], "model": self._obj_url(), "modelName": "knife.obj"})
        result = self.editor.build({"draft": draft["id"], "name": "Imported", "slug": "imported_knife", "size": 512})
        self.assertIn("imported_knife", self.editor.weapons)
        record = self.editor.weapons["imported_knife"]
        with open(self.mod_path("files", *(record["model"] + "_c").split("/")), "rb") as f:
            model = s2.Model(f.read())
        self.assertEqual(model.draws[0]["material"], record["material"])
        self.assertGreater(len(model.draws[0]["triangles"]), 0)
        self.editor.remove("imported_knife")

    def test_import_refuses_other_formats(self):
        draft = self.editor.new_draft({"donor": "weapon_knife_karambit"})
        import base64
        with self.assertRaises(ValueError):
            self.editor.update_draft({"id": draft["id"], "modelName": "notes.txt",
                                      "model": "data:;base64," + base64.b64encode(b"hello").decode()})

    # -- v3: any weapon, not just knives --

    def test_donors_cover_guns(self):
        categories = {d.category for d in self.editor.donors().values()}
        self.assertTrue({"rifle", "smg", "secondary", "melee"} <= categories, categories)
        ak = self.editor.donor("weapon_ak47")
        self.assertEqual(ak.category, "rifle")
        self.assertAlmostEqual(ak.length, 37.7462, places=3)
        self.assertGreater(len(ak.model_info(self.game).bones), 3)  # a gun has more than a knife

    def test_gun_model_layout(self):
        """A gun's vertex is 28 bytes with two uvs; the knife's is 24 with one."""
        gun = self.editor.donor("weapon_ak47").model_info(self.game)
        self.assertGreater(len(gun.materials), 1)
        size, fields = wm.layout(self.game.read("weapons/models/ak47/weapon_rif_ak47.vmdl_c"), 1)
        self.assertEqual(size, 28)
        self.assertIn(("TEXCOORD", 1, 34, 16), fields)
        knife = self.editor.donor("weapon_knife_karambit").model_info(self.game)
        self.assertEqual(wm.layout(self.game.read("weapons/models/knife/knife_karambit/weapon_knife_karambit.vmdl_c"), 0)[0], 24)

    def test_import_into_a_gun(self):
        draft = self.editor.new_draft({"donor": "weapon_ak47"})
        updated = self.editor.update_draft({"id": draft["id"], "model": self._obj_url(),
                                            "modelName": "ak.obj", "importSize": 30})
        self.assertEqual(updated["category"], "rifle")
        # a converted model follows any base, a gun's too
        self.assertEqual(len(updated["compatible"]), len(self.editor.donors()))
        result = self.editor.build({"draft": draft["id"], "name": "Custom AK", "slug": "custom_ak",
                                    "size": 512, "rarity": "uncommon"})
        self.assertEqual(result["weaponName"], "weapon_custom_ak")
        record = self.editor.weapons["custom_ak"]
        with open(self.mod_path("files", *(record["model"] + "_c").split("/")), "rb") as f:
            model = s2.Model(f.read())
        # both the legacy and the high-detail mesh are ours, with our material
        self.assertEqual({d["mesh"] for d in model.draws}, {"body_legacy", "body_hd"})
        for draw in model.draws:
            self.assertEqual(draw["material"], record["material"])
        with open(self.mod_path("files", "scripts", "weapons.vdata_c"), "rb") as f:
            script = s2.KV3(s2.Resource.parse(f.read()).block("DATA")).decode()
        entry = script["weapon_custom_ak"]
        self.assertEqual(entry["m_szAnimSkeleton"], self.editor.donor("weapon_ak47").skeleton)
        self.assertEqual(entry["m_szWorldModel"], record["model"])
        self.assertEqual(script["weapon_ak47"]["m_szWorldModel"],
                         "weapons/models/ak47/weapon_rif_ak47.vmdl")  # the game's own entry stays
        with open(self.mod_path("items_game.txt"), encoding="utf-8") as f:
            items = msm.to_dict(msm.parse_kv(f.read()))
        item = items["items_game"]["items"][str(record["defIndex"])]
        self.assertEqual(item["prefab"], "weapon_ak47_prefab")  # the base's class, loadout slot and sounds
        self.assertEqual(item["item_quality"], "normal")
        self.editor.remove("custom_ak")

    def test_zeus_rebuild_removes_meter_draw_without_empty_buffers(self):
        donor = self.editor.donor("weapon_taser")
        stock = s2.Resource.parse(donor.model_info(self.game).blob)
        draft = self.editor.new_draft({"donor": donor.key})
        self.editor.update_draft({"id": draft["id"], "model": self._obj_url(), "modelName": "tool.obj"})
        rebuilt = s2.Resource.parse(self.editor.draft_model(self.editor.draft(draft["id"])).blob)
        mesh = s2.KV3(rebuilt.block("CTRL")).decode()["embedded_meshes"][0]
        metadata = s2.KV3(rebuilt.blocks[mesh["m_nDataBlock"]][1]).decode()
        self.assertEqual(len(metadata["m_sceneObjects"][0]["m_drawCalls"]), 1)
        for key in ("m_vertexBuffers", "m_indexBuffers"):
            meter = mesh[key][1]
            self.assertGreater(meter["m_nElementCount"], 0)
            slot = meter["m_nBlockIndex"]
            self.assertEqual(rebuilt.blocks[slot], stock.blocks[slot])

    def test_model_names_itself(self):
        """The model file has to carry the path it is stored at: a model whose own m_name is the
        donor's is a model the client resolves under a name it doesn't have. Its material is a `.vmat`
        like every material a model refers to (a `.vcompmat` is a paint kit, not a model material)."""
        draft = self.editor.new_draft({"donor": "weapon_knife_karambit"})
        self.editor.update_draft({"id": draft["id"], "model": self._obj_url(), "modelName": "k.obj"})
        result = self.editor.build({"draft": draft["id"], "name": "Names", "slug": "names",
                                    "size": 512})
        record = self.editor.weapons["names"]
        self.assertTrue(record["material"].endswith(".vmat"), record["material"])
        with open(self.mod_path("files", *(record["model"] + "_c").split("/")), "rb") as f:
            blob = f.read()
        self.assertEqual(s2.KV3(s2.Resource.parse(blob).block("DATA")).decode()["m_name"], record["model"])
        for draw in s2.Model(blob).draws:
            self.assertEqual(draw["material"], record["material"])
        self.editor.remove("names")

    def test_single_cycle_time_guns(self):
        """An AK has one cycle time (a number), a knife a pair: both have to be written back."""
        donor = self.editor.donor("weapon_ak47")
        self.assertAlmostEqual(donor.summary(self.game)["cycles"][0], 0.1, places=4)
        draft = self.editor.new_draft({"donor": "weapon_ak47"})
        self.editor.update_draft({"id": draft["id"], "model": self._obj_url(), "modelName": "ak.obj"})
        self.editor.build({"draft": draft["id"], "name": "Slow AK", "slug": "slow_ak",
                           "size": 512, "cycleLight": 0.25})
        with open(self.mod_path("files", "scripts", "weapons.vdata_c"), "rb") as f:
            entry = s2.KV3(s2.Resource.parse(f.read()).block("DATA")).decode()["weapon_slow_ak"]
        self.assertAlmostEqual(entry["m_flCycleTime"], 0.25, places=4)
        self.editor.remove("slow_ak")

    # -- build --

    def test_build(self):
        # escaped Cyrillic: the names still go through the localization writer
        name = "\u0422\u0435\u0441\u0442\u043e\u0432\u044b\u0439 \u043d\u043e\u0436"
        description = "\u041e\u043f\u0438\u0441\u0430\u043d\u0438\u0435"
        draft = self.editor.new_draft({"donor": "weapon_knife_karambit"})
        result = self.editor.build({"draft": draft["id"], "name": name, "slug": "test_knife",
                                    "description": description, "rarity": "ancient", "damage": 61,
                                    "cycleLight": 0.2, "addItem": True, "size": 1024})
        self.assertEqual(result["slug"], "test_knife")
        self.assertEqual(result["weaponName"], "weapon_knife_test_knife")
        record = self.editor.weapons["test_knife"]
        self.assertEqual(record["defIndex"], 45000)
        for path in record["files"]:
            self.assertTrue(os.path.exists(self.mod_path("files", *path.split("/"))), path)

        model_path = record["model"] + "_c"
        with open(self.mod_path("files", *model_path.split("/")), "rb") as f:
            model = s2.Model(f.read())
        self.assertEqual(model.draws[0]["material"], record["material"])

        with open(self.mod_path("files", *(record["material"] + "_c").split("/")), "rb") as f:
            material = s2.KV3(s2.Resource.parse(f.read()).block("DATA")).decode()
        colors = {t["m_name"]: t["m_pValue"] for t in material["m_textureParams"]}
        self.assertEqual(colors["g_tColor"], record["texture"])

        with open(self.mod_path("files", "scripts", "weapons.vdata_c"), "rb") as f:
            script = s2.KV3(s2.Resource.parse(f.read()).block("DATA")).decode()
        entry = script["weapon_knife_test_knife"]
        self.assertEqual(entry["m_szName"], "weapon_knife_test_knife")
        self.assertEqual(entry["m_szWorldModel"], record["model"])
        self.assertEqual(entry["m_szAnimSkeleton"], self.editor.donor("weapon_knife_karambit").skeleton)
        self.assertEqual(entry["m_nDamage"], 61)
        self.assertAlmostEqual(entry["m_flCycleTime"][0], 0.2)
        self.assertAlmostEqual(entry["m_flCycleTime"][1], 0.3)
        self.assertIn("weapon_knife_karambit", script)  # the game's own entries stay
        self.assertEqual(script["weapon_knife_karambit"]["m_nDamage"], 50)

        with open(os.path.join(self.data, "mods", "weapons", "items_game.txt"), encoding="utf-8") as f:
            items = msm.to_dict(msm.parse_kv(f.read()))
        item = items["items_game"]["items"]["45000"]
        self.assertEqual(item["name"], "weapon_knife_test_knife")
        self.assertEqual(item["model_player"], record["model"])
        self.assertEqual(item["used_by_classes"], {"terrorists": "1", "counter-terrorists": "1"})
        with open(os.path.join(self.data, "mods", "weapons", "localization.txt"), encoding="utf-8") as f:
            loc = msm.to_dict(msm.parse_kv(f.read()))
        tokens = loc["lang"].get("Tokens") or loc["lang"].get("tokens")
        self.assertEqual(tokens["Weapon_knife_test_knife"], name)

        with open(os.path.join(self.data, "inventory.txt"), encoding="utf-8") as f:
            inventory = f.read()
        self.assertIn('"def_index"\t\t"45000"', inventory)

    def test_rebuild_keeps_the_id_and_a_second_weapon_takes_the_next(self):
        second = "\u0412\u0442\u043e\u0440\u043e\u0439"
        # the first weapon of this editor takes 45000, so a second one has to land on 45001
        draft = self.editor.new_draft({"donor": "weapon_knife_butterfly"})
        self.editor.build({"draft": draft["id"], "name": "First", "slug": "first_knife", "size": 512})
        self.assertEqual(self.editor.weapons["first_knife"]["defIndex"], 45000)
        draft = self.editor.new_draft({"donor": "weapon_knife_butterfly"})
        first = self.editor.build({"draft": draft["id"], "name": second, "slug": "second_knife", "size": 512})
        self.assertEqual(self.editor.weapons["second_knife"]["defIndex"], 45001)
        self.assertEqual(first["weapons"][-1]["slug"], "second_knife")
        # rebuilding the same slug keeps its id instead of taking the next free one
        draft = self.editor.new_draft({"donor": "weapon_knife_butterfly"})
        again = self.editor.build({"draft": draft["id"], "name": second, "slug": "second_knife", "size": 512})
        self.assertEqual(self.editor.weapons["second_knife"]["defIndex"], 45001)
        self.assertEqual([w["slug"] for w in again["weapons"]].count("second_knife"), 1)
        self.assertEqual(sorted(self.editor.weapons), ["first_knife", "second_knife"])

    def test_bones_mismatch_is_refused(self):
        import base64
        donor = self.editor.donor("weapon_knife_butterfly")
        url = "data:application/octet-stream;base64," + base64.b64encode(donor.model_info(self.game).blob).decode()
        draft = self.editor.new_draft({"donor": "weapon_knife_karambit"})
        self.editor.update_draft({"id": draft["id"], "model": url})
        with self.assertRaisesRegex(ValueError, "bones"):
            self.editor.build({"draft": draft["id"], "name": "Bad", "slug": "bad_knife", "size": 512})

    def test_bad_names(self):
        draft = self.editor.new_draft({"donor": "weapon_knife_karambit"})
        with self.assertRaises(ValueError):
            self.editor.build({"draft": draft["id"], "name": "", "slug": "x", "size": 512})
        with self.assertRaises(ValueError):
            self.editor.build({"draft": draft["id"], "name": "x", "slug": "Bad Slug!", "size": 512})
        with self.assertRaises(ValueError):
            self.editor.build({"draft": draft["id"], "name": "x", "slug": "weapon_knife_karambit", "size": 512})

    def test_side_projection(self):
        """A gun's uv layout is islands, so a whole picture drawn on it is noise: the editor can lay
        the picture on both sides of the weapon through the base's position map instead."""
        donor = self.editor.donor("weapon_ak47")
        self.assertTrue(self.editor.supports_side(donor))
        picture = np.zeros((128, 256, 4), np.uint8)
        picture[..., 0] = 210
        picture[..., 3] = 255
        texture = self.editor.side_texture(donor, picture, 512)
        self.assertEqual(texture.shape, (512, 512, 4))
        self.assertEqual(int(texture[..., 3].min()), 255)
        # the picture has to reach a good part of the layout, not a single corner
        self.assertGreater(float((texture[..., 0] > 120).mean()), 0.3)

    def test_side_projection_builds(self):
        import base64
        picture = np.zeros((64, 128, 4), np.uint8)
        picture[..., 1] = 200
        picture[..., 3] = 255
        out = io.BytesIO()
        Image.fromarray(picture, "RGBA").save(out, "PNG")
        url = "data:image/png;base64," + base64.b64encode(out.getvalue()).decode()
        draft = self.editor.new_draft({"donor": "weapon_ak47"})
        updated = self.editor.update_draft({"id": draft["id"], "texture": url, "projection": "side",
                                            "fit": "cover"})
        self.assertEqual(updated["projection"], "side")
        result = self.editor.build({"draft": draft["id"], "name": "Side", "slug": "side_build", "size": 512})
        self.assertEqual(result["weaponName"], "weapon_side_build")
        record = self.editor.weapons["side_build"]
        with open(self.mod_path("files", *(record["texture"] + "_c").split("/")), "rb") as f:
            texture = s2.Texture(f.read()).image(0)
        self.assertGreater(float((texture[..., 1] > 120).mean()), 0.3)
        self.editor.remove("side_build")

    def test_bad_projection(self):
        draft = self.editor.new_draft({"donor": "weapon_ak47"})
        with self.assertRaises(ValueError):
            self.editor.update_draft({"id": draft["id"], "projection": "nonsense"})

    def test_gun_item_has_loadout_fields(self):
        """A gun's item needs the loadout fields its base has (baseitem, item_gear_slot, the flexible
        loadout slot, the inspect camera): without them it shows in the inventory but can't be
        equipped or inspected."""
        draft = self.editor.new_draft({"donor": "weapon_ak47"})
        self.editor.build({"draft": draft["id"], "name": "Slots", "slug": "slots", "size": 512})
        record = self.editor.weapons["slots"]
        with open(self.mod_path("items_game.txt"), encoding="utf-8") as f:
            item = msm.to_dict(msm.parse_kv(f.read()))["items_game"]["items"][str(record["defIndex"])]
        base = self.editor.donor("weapon_ak47").item
        for field in ("item_class", "baseitem", "item_gear_slot", "flexible_loadout_slot",
                      "flexible_loadout_category", "inv_group_equipment"):
            self.assertEqual(str(item.get(field)), str(self.game.resolved(base, field)), field)
        self.assertIn("inventory_image_data", item)
        # the base's own teams, not both
        self.assertEqual(item["used_by_classes"], {"terrorists": "1"})
        self.editor.remove("slots")

    def test_hud_silhouette(self):
        """The equip-slot outline is a compiled SVG the game can only get as a file: the editor builds
        one from the model, on the game's own 66x32 canvas."""
        model = self.editor.donor("weapon_knife_karambit").model_info(self.game)
        svg = we.hud_silhouette(model)
        self.assertIn("<svg", svg)
        self.assertIn('width="66px"', svg)
        self.assertIn('height="32px"', svg)
        import re
        points = [(float(a), float(b)) for a, b in re.findall(r"([\d.]+),([\d.]+)", svg)]
        self.assertGreater(len(points), 20)
        self.assertLess(len(svg), 20_000)  # a shape, not one path per triangle
        self.assertTrue(all(0 <= x <= 66 and 0 <= y <= 32 for x, y in points))
        # it has to fill the canvas, not sit in a corner
        self.assertGreater(max(x for x, _ in points) - min(x for x, _ in points), 40)

    def test_hud_icon_is_written(self):
        draft = self.editor.new_draft({"donor": "weapon_knife_karambit"})
        self.editor.build({"draft": draft["id"], "name": "Hud", "slug": "hud_knife", "size": 512})
        record = self.editor.weapons["hud_knife"]
        hud = [p for p in record["files"] if p.endswith(".vsvg_c")]
        # the named icon (the kill feed and item panels look the weapon up by name) and melee.vsvg,
        # which is what the loadout screen draws for the melee slot whatever knife is in it
        self.assertEqual(hud, ["panorama/images/icons/equipment/knife_hud_knife.vsvg_c",
                               "panorama/images/icons/equipment/melee.vsvg_c"])
        for path in hud:
            with open(self.mod_path("files", *path.split("/")), "rb") as f:
                blob = f.read()
            data = s2.Resource.parse(blob).block("DATA")
            start = data.find(b"<svg")
            self.assertGreater(start, 0, path)
            self.assertIn(b"<svg", data[start:])
            self.assertIn(b"</svg>", data[start:])
            self.assertIn(b'fill="white"', data[start:])
        self.editor.remove("hud_knife")

    def test_gltf_is_y_up(self):
        """glTF is Y-up and the game's models are Z-up: without the swap a weapon comes out lying on
        its side, and the editor stretches the wrong axis to the requested length."""
        pos = np.array([[0, 1, 0], [0, 0, 2], [3, 0, 0]], np.float64)
        mesh = wm.Mesh(pos, np.zeros((3, 2)), None, np.zeros((0, 3), np.int64))
        swapped = wm._yup_to_zup(mesh)
        # x stays, y becomes z, z becomes -y
        self.assertEqual(swapped.position[0].tolist(), [0, 0, 1])
        self.assertEqual(swapped.position[1].tolist(), [0, -2, 0])
        self.assertEqual(swapped.position[2].tolist(), [3, 0, 0])

    def test_fit_uses_the_bounding_box(self):
        """The axes come from the bounding box, not from PCA: a curved blade's principal axis runs
        across its curve, which used to turn a claw into a slab."""
        # a hook: long in z, tall in y, thin in x, with a curve so PCA would prefer a diagonal
        z = np.linspace(-3, 3, 40)
        y = 0.6 * np.sin(z * 0.6)
        x = np.linspace(-0.05, 0.05, 40)
        pos = np.stack([x, y, z], 1)
        mesh = wm.Mesh(pos, np.zeros((40, 2)), None, np.zeros((0, 3), np.int64))
        fitted = wm.fit(mesh, 9.0, True, log=lambda *a: None)
        spans = np.ptp(fitted.position, axis=0)
        self.assertAlmostEqual(float(spans[2]), 9.0, places=3)   # length along z
        self.assertLess(float(spans[0]), 1.0)                     # still thin
        self.assertGreater(float(spans[1]), 1.0)                  # the curve shows as height

    def test_remove(self):
        draft = self.editor.new_draft({"donor": "weapon_knife_karambit"})
        self.editor.build({"draft": draft["id"], "name": "Keep", "slug": "keep_knife", "size": 512})
        draft = self.editor.new_draft({"donor": "weapon_knife_karambit"})
        self.editor.build({"draft": draft["id"], "name": "Drop", "slug": "drop_knife", "size": 512})
        result = self.editor.remove("drop_knife")
        self.assertNotIn("drop_knife", self.editor.weapons)
        with open(self.mod_path("files", "scripts", "weapons.vdata_c"), "rb") as f:
            script = s2.KV3(s2.Resource.parse(f.read()).block("DATA")).decode()
        self.assertNotIn("weapon_knife_drop_knife", script)
        self.assertIn("weapon_knife_keep_knife", script)
        self.assertFalse(os.path.exists(self.mod_path("files", "weapons", "models", "custom", "drop_knife")))
        self.assertEqual(result["weapons"][0]["slug"], "keep_knife")
        # the last one out leaves no mod behind: no shared script, no items_game, no localization
        self.editor.remove("keep_knife")
        self.assertEqual(self.editor.weapons, {})
        self.assertFalse(os.path.exists(self.mod_path("files", "scripts", "weapons.vdata_c")))
        self.assertFalse(os.path.exists(self.mod_path("items_game.txt")))


if __name__ == "__main__":
    unittest.main(verbosity=2)
