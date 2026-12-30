r"""Weapon editor v1: make a custom knife out of a compiled Source 2 model, a texture and the
animations of a knife the game already has.

    python tools\weapon_editor.py
    python tools\weapon_editor.py --cs2 "<CS2 folder>" --data release\cs2_gc --port 13003 --no-browser

Opens http://127.0.0.1:13003/ (a local server, Ctrl+C stops it). The game files are only read. The
weapon goes into <data>\mods\weapons the way CSForge wants it: a new item in items_game.txt with its
own item id, its model (with our material), the icon, the localization, and a patched
scripts\weapons.vdata_c whose entry holds the gameplay numbers. Sources stay in the mod's sources\
folder, so a weapon can be opened and rebuilt.

What "animation set" means here: a weapon's animations, skeleton and animation graph belong to the
game's own entry in scripts\weapons.vdata_c. v1 doesn't make new animations - it copies the entry of
a knife the game has and keeps its m_szAnimSkeleton, so a model works when its bones are named like
that knife's (checked before building). Custom clips are v2.

A .vmdl_c is a model compiled by the game or the Workshop Tools; this tool doesn't compile models.
"""
import argparse
import base64
import http.server
import io
import json
import os
import re
import shutil
import sys
import threading
import types
import urllib.parse
import uuid
import webbrowser

import numpy as np
from PIL import Image, ImageDraw, ImageFilter

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import make_music_mod as mmm  # noqa: E402  (add_inventory_item, cs2_running, kv_string)
import make_skin_mod as msm  # noqa: E402  (Game, Mod, slug, ICON_W/H, ICON_BASE, encode_icon)
import mesh_inputs as mi  # noqa: E402
from mod_manifest import write_manifest  # noqa: E402
import source2 as s2  # noqa: E402
import weapon_model as wm  # noqa: E402  (obj / glb / gltf -> .vmdl_c)
from gen_invedit_catalog import load_localization  # noqa: E402

REPO = os.path.dirname(HERE)
MOD_DIR = "weapons"  # <data>\mods\weapons
FIRST_DEF = 45000  # item definitions; the game's end at about 30100, cases start at 40000
WEAPONS_SCRIPT = "scripts/weapons.vdata_c"
ICON_PATH = "panorama/images/econ/weapons/base_weapons/{name}_png"
HUD_ICON = "panorama/images/icons/equipment/{short}"
RARITIES = ["common", "uncommon", "rare", "mythical", "legendary", "ancient"]
RARITY_VALUE = {"common": 1, "uncommon": 2, "rare": 3, "mythical": 4, "legendary": 5, "ancient": 6}


def find_cs2():
    from skin_editor import find_cs2 as find
    return find()


# ---------------------------------------------------------------------- models

class ModelInfo:
    """A .vmdl_c as a drawable mesh: every draw call's triangles with positions, normals and uv
    (TEXCOORD 0), the bone names of its skeleton and the material paths it references."""

    def __init__(self, blob, path=""):
        self.blob, self.path = blob, path
        self.res = s2.Resource.parse(blob)
        if self.res.block("DATA") is None or self.res.block("MDAT") is None:
            raise ValueError("this isn't a compiled model: it has no DATA / MDAT block")
        self.data = s2.KV3(self.res.block("DATA")).decode()
        self.model = s2.Model(blob)
        if not self.model.draws:
            raise ValueError("the model has no triangles to draw")
        pos, nrm, uv, tris, off = [], [], [], [], 0
        for d in self.model.draws:
            n = len(d["position"])
            pos.append(np.asarray(d["position"], np.float64))
            nrm.append(np.asarray(d["normal"] if d["normal"] is not None else np.zeros((n, 3)), np.float64))
            uv.append(np.asarray(d["uv"] if d["uv"] is not None else np.zeros((n, 2)), np.float64))
            tris.append(d["triangles"] + off)
            off += n
        self.position = np.concatenate(pos)
        self.normal = np.concatenate(nrm)
        self.uv = np.concatenate(uv)
        self.triangles = np.concatenate(tris).astype(np.int64)
        self.materials = list(dict.fromkeys(d["material"] for d in self.model.draws))
        self.bones = list(self.data.get("m_modelSkeleton", {}).get("m_boneName", []))
        self._frame = None

    @property
    def material(self):
        return self.materials[0]

    def frame(self):
        """(origin, length, height, depth): the knife flat on screen, its length along the first
        axis, its thickness along the last, so every model is drawn the same way."""
        if self._frame is None:
            c = self.position.mean(0)
            evals, evecs = np.linalg.eigh(np.cov((self.position - c).T))
            order = np.argsort(evals)[::-1]
            length, height, depth = evecs[:, order[0]], evecs[:, order[1]], evecs[:, order[2]]
            if np.dot(np.cross(length, height), depth) < 0:
                depth = -depth
            self._frame = (c, length, height, depth)
        return self._frame

    def mesh_bytes(self):
        """The mesh for the page's WebGL view: positions and normals in the frame(), scaled so the
        length runs -1..1, then uv and triangles."""
        c, length, height, depth = self.frame()
        xyz = np.stack([(self.position - c) @ length, (self.position - c) @ height, (self.position - c) @ depth], 1)
        xyz -= (xyz.min(0) + xyz.max(0)) / 2
        xyz /= max(np.ptp(xyz[:, 0]), 1e-9) / 2
        normal = np.stack([self.normal @ length, self.normal @ height, self.normal @ depth], 1)
        norm = np.linalg.norm(normal, axis=1, keepdims=True)
        normal = np.where(norm > 1e-9, normal / np.maximum(norm, 1e-9), [0.0, 0.0, 1.0])
        header = json.dumps({"vertices": int(len(xyz)), "triangles": int(len(self.triangles))}).encode()
        header += b" " * (-len(header) % 4)
        return (b"WGeo" + len(header).to_bytes(4, "little") + header + xyz.astype("<f4").tobytes()
                + normal.astype("<f4").tobytes() + self.uv.astype("<f4").tobytes()
                + self.triangles.astype("<u4").tobytes())

    def with_material(self, material, name=None):
        """The model pointing at another material: every draw call's material string in each MDAT and
        the RERL references. A gun has several (the legacy body, the high-detail body, the sticker
        gaps) and they can sit in different MDAT blocks: all of them move to the new material, so the
        weapon draws in one look.

        `name` is the path the file is stored at. The model's own m_name has to agree with it, or the
        client resolves the file under a name it doesn't have and drops the model."""
        if not self.materials:
            raise ValueError("the model has no material to swap")
        old_materials = self.materials
        if not name and all(m == material for m in old_materials):
            return self.blob
        res = s2.Resource.parse(self.blob)
        replaced = 0
        for index, (fourcc, data) in enumerate(res.blocks):
            if fourcc not in ("MDAT", "DATA"):
                continue
            kv = s2.KV3(data)
            swaps = {old: material for old in old_materials if old in kv.strings}
            if name and fourcc == "DATA":  # the model's own m_name lives here
                current = str(kv.decode().get("m_name") or "")
                if current and current != name:
                    swaps[current] = name
            replaced += kv.replace_strings(swaps)
            res.blocks[index] = (fourcc, kv.build())
        if not replaced:
            raise ValueError("the model's materials can't be swapped on their own")
        # some materials live only in RERL (a gun's high-detail material is referenced, not named in
        # the block we can rewrite), so every reference is pointed at the new one as well
        refs = [material if p in old_materials else p for _, p in s2.read_rerl(res.block("RERL"))]
        res.set_block("RERL", s2.build_rerl(refs, 16 + 12 * len(res.blocks)))
        blob = res.build()
        draws = s2.Model(blob).draws
        if not draws or any(d["material"] != material for d in draws):
            raise ValueError("the model with the new material didn't come out right")
        if name:
            swapped = s2.KV3(s2.Resource.parse(blob).block("DATA")).decode().get("m_name")
            if swapped != name:
                raise ValueError("the model's own name didn't come out right")
        return blob

    def drawn(self, rgba, icon_rgba=None):
        """The model with `rgba` drawn as the inventory icon: every triangle projected flat on the
        frame(), turned along the base icon's main axis (the flip that fits its silhouette best),
        the same length as the base's icon, painter's algorithm with a light from above."""
        c, length, height, depth = self.frame()
        x = (self.position - c) @ length
        y = (self.position - c) @ height
        z = (self.position - c) @ depth
        normal = np.stack([self.normal @ length, self.normal @ height, self.normal @ depth], 1)
        texture = np.asarray(Image.fromarray(rgba, "RGBA").convert("RGBA"), np.uint8)
        th, tw = texture.shape[:2]
        texel = np.clip((self.uv * np.array([tw - 1, th - 1])).astype(int), [0, 0], [tw - 1, th - 1])
        W, H = msm.ICON_W, msm.ICON_H
        if icon_rgba is not None and (np.asarray(icon_rgba)[..., 3] > 24).sum() >= 50:
            icon_mask = np.asarray(icon_rgba)[..., 3] > 24
            (cx, cy), angle, icon_length = _principal(icon_mask)
            scale = icon_length / max(float(np.ptp(x)), 1e-9)
        else:
            icon_mask = None
            cx, cy, angle = W / 2, H / 2, 0.0
            scale = min(W * 0.9, H * 0.9) / max(float(np.ptp(x)), 1e-9)
        ca, sa = np.cos(angle), np.sin(angle)
        best = None
        for fx in (1.0, -1.0):
            for fy in (1.0, -1.0):
                px = cx + (x * fx * scale) * ca - (y * fy * scale) * sa
                py = cy + (x * fx * scale) * sa + (y * fy * scale) * ca
                if icon_mask is not None:
                    silhouette = Image.new("L", (W, H), 0)
                    pen = ImageDraw.Draw(silhouette)
                    for tri in self.triangles:
                        pen.polygon([(float(px[i]), float(py[i])) for i in tri], fill=255)
                    mask = np.asarray(silhouette) > 127
                    iou = (icon_mask & mask).sum() / max((icon_mask | mask).sum(), 1)
                else:
                    iou = 1.0
                if best is None or iou > best[0]:
                    best = (iou, px, py, fx, fy)
        _, px, py, _, _ = best
        image = Image.new("RGBA", (W, H), (0, 0, 0, 0))
        draw = ImageDraw.Draw(image)
        for t in np.argsort(z[self.triangles].mean(1)):  # far first
            tri = self.triangles[t]
            n = normal[tri].mean(0)
            n = n / max(np.linalg.norm(n), 1e-9)
            light = 0.42 + 0.42 * abs(float(n[2])) + 0.22 * max(float(n[1]), 0.0)
            colour = texture[texel[tri, 1], texel[tri, 0], :3].astype(np.float64).mean(0) * light
            draw.polygon([(float(px[i]), float(py[i])) for i in tri],
                         fill=tuple(int(v) for v in np.clip(colour, 0, 255)) + (255,))
        return np.asarray(image)


def hud_silhouette(model, width=66, height=32, max_points=220, fill="white"):
    """The weapon's outline for the HUD (the slot icon in a match): the model seen from the side as
    one SVG path, white fill, on the game's own canvas. The game's icons are compiled .vsvg files
    holding an SVG as text, so a path is all a weapon needs.

    The outline is built from the model's screen-space silhouette: every triangle is filled into a
    mask, the mask's boundary is traced, and the longest contour is drawn. Filling triangles one by
    one would make a megabyte of path (a knife has 14 000 of them) and the HUD only needs a shape."""
    c, length, height_axis, depth = model.frame()
    x = (model.position - c) @ length
    y = (model.position - c) @ height_axis
    margin = 2.0
    span = max(float(np.ptp(x)), 1e-9)
    scale = (width - margin * 2) / span
    fit_y = (height - margin * 2) / max(float(np.ptp(y)), 1e-9)
    scale = min(scale, fit_y)
    px = (x - x.min()) * scale + margin + ((width - margin * 2) - span * scale) / 2
    py = height - margin - (y - y.min()) * scale
    # a mask three times the icon, the outline traced there and then scaled down: no staircase edges
    W, H = int(width * 4), int(height * 4)
    mask = Image.new("L", (W, H), 0)
    pen = ImageDraw.Draw(mask)
    for tri in model.triangles:
        pen.polygon([(float(px[i]) * 4, float(py[i]) * 4) for i in tri], fill=255)
    mask = mask.filter(ImageFilter.MaxFilter(3)).filter(ImageFilter.MinFilter(3))
    contour = _longest_contour(np.asarray(mask) > 127)
    if len(contour) < 3:
        return None
    if len(contour) > max_points:  # keep the shape, drop the detail
        step = len(contour) / max_points
        contour = [contour[int(i * step)] for i in range(max_points)]
    points = " L".join(f"{x / 4:.1f},{y / 4:.1f}" for x, y in contour)
    return ('<?xml version="1.0" encoding="utf-8"?>\n'
            '<svg version="1.1" xmlns="http://www.w3.org/2000/svg" '
            f'width="{width}px" height="{height}px" viewBox="0 0 {width} {height}" xml:space="preserve">\n'
            f'<g fill="{fill}" fill-rule="evenodd" clip-rule="evenodd">'
            f'<path fill="{fill}" d="M{points} Z"/></g>\n</svg>\n')


def _longest_contour(mask):
    """The boundary of a filled region of a mask, as a list of (x, y) points (Moore-neighbour
    tracing). The mask is small, so a plain walk is fast enough and needs no library."""
    ys, xs = np.nonzero(mask)
    if len(xs) == 0:
        return []
    # the topmost-leftmost pixel is on the boundary; start there with the walker facing west
    start = int(np.lexsort((xs, ys))[0])
    sx, sy = int(xs[start]), int(ys[start])
    # the eight neighbours, clockwise from the west
    neighbours = [(-1, 0), (-1, -1), (0, -1), (1, -1), (1, 0), (1, 1), (0, 1), (-1, 1)]
    h, w = mask.shape

    def inside(px, py):
        return 0 <= px < w and 0 <= py < h and mask[py, px]

    contour = [(sx, sy)]
    cx, cy = sx, sy
    back = 4  # the previous pixel is taken to be to the east: sweep clockwise from the west
    for _ in range(len(xs) * 4 + 64):
        found = None
        for step in range(8):
            d = (back + step) % 8
            nx, ny = cx + neighbours[d][0], cy + neighbours[d][1]
            if inside(nx, ny):
                found = (nx, ny, d)
                break
        if found is None:
            return contour  # an isolated pixel: nothing to walk along
        nx, ny, d = found
        back = (d + 5) % 8  # from the new pixel, the old one lies here; sweep clockwise from it
        if (nx, ny) == (sx, sy):
            return contour
        contour.append((nx, ny))
        cx, cy = nx, ny
    return contour


def _svg_canvas(data):
    """(width, height) from the SVG text inside a .vsvg_c's DATA block, as the game's own icons have
    it; (66, 32) when it can't be read."""
    start = data.find(b"<svg")
    if start < 0:
        return 66, 32
    head = data[start:start + 400].decode("utf-8", "replace")
    match_w = re.search(r'width="([\d.]+)', head)
    match_h = re.search(r'height="([\d.]+)', head)
    if not match_w or not match_h:
        return 66, 32
    return float(match_w.group(1)), float(match_h.group(1))


def build_vsvg(template_blob, svg_text):
    """A .vsvg_c: the game's own block layout with our SVG text in DATA (the first two uint32 are the
    source's own header values, kept as they are)."""
    res = s2.Resource.parse(template_blob)
    data = res.block("DATA")
    prefix = data[:data.find(b"<?xml")]
    res.set_block("DATA", prefix + svg_text.encode("utf-8"))
    out = res.build()
    back = s2.Resource.parse(out).block("DATA")
    if back[back.find(b"<?xml"):] != svg_text.encode("utf-8"):
        raise ValueError("the built .vsvg_c didn't keep the SVG")
    return out


def _principal(mask):
    """Centre, angle and length of a silhouette along its main axis (pixels, y down)."""
    ys, xs = np.nonzero(mask)
    pts = np.stack([xs, ys], 1).astype(np.float64)
    centre = pts.mean(0)
    evals, evecs = np.linalg.eigh(np.cov((pts - centre).T))
    axis = evecs[:, int(np.argmax(evals))]
    angle = float(np.arctan2(axis[1], axis[0]))
    length = float(np.ptp(xs * np.cos(angle) + ys * np.sin(angle)))
    return centre, angle, length


# ------------------------------------------------------------------------ game

def _number(value, default):
    try:
        return float(value)
    except (TypeError, ValueError):
        return default


def _cycle_times(value):
    """m_flCycleTime is one number for most guns and a pair (light, heavy) for knives."""
    if isinstance(value, (list, tuple)):
        values = [float(v) for v in value][:2]
    else:
        values = [_number(value, 0.15)] if value is not None else [0.15, 0.3]
    while len(values) < 2:
        values.append(values[0])
    return values


class Donor:
    """A weapon the game has whose entry in scripts\\weapons.vdata.c a custom weapon copies: its
    animations (m_szAnimSkeleton), its gameplay numbers and the material to start from."""

    def __init__(self, game, key, entry, item):
        self.key, self.entry, self.item = key, entry, item
        self.name = str(entry.get("m_szName") or key)
        self.model = str(entry.get("m_szWorldModel") or "")
        self.skeleton = str(entry.get("m_szAnimSkeleton") or "")
        self.category = "equipment"
        self._model = None
        self._title = key
        # the game's own weapon length: what a converted model is scaled to by default
        paint = game.resolved(item, "paint_data") or {}
        material = paint.get("PaintableMaterial0") if isinstance(paint, dict) else None
        self.length = _number((material or {}).get("WeaponLength"), 0.0) or None

    def model_info(self, game):
        if self._model is None:
            self._model = ModelInfo(game.read(self.model + "_c"), self.model)
        return self._model

    def summary(self, game, loc=None):
        if loc:
            token = str(game.resolved(self.item, "item_name") or "").lstrip("#").lower()
            self._title = loc.get(token) or self.name
        return {"key": self.key, "name": self.name, "title": self._title, "skeleton": self.skeleton,
                "category": self.category, "length": self.length,
                "bones": self.model_info(game).bones, "damage": _number(self.entry.get("m_nDamage"), 50),
                "price": _number(self.entry.get("m_nPrice"), 0),
                "killAward": _number(self.entry.get("m_nKillAward"), 1500),
                "cycles": _cycle_times(self.entry.get("m_flCycleTime")),
                "headshot": _number(self.entry.get("m_flHeadshotMultiplier"), 4.0),
                "range": _number(self.entry.get("m_flRange"), 4096.0)}


class WeaponEditor:
    def __init__(self, game, data, mod_name, import_size=9.0):
        self.game = game
        self.data = data
        self.mod_name = mod_name
        self.import_size = import_size  # length a converted .obj / .glb gets, in game units
        self.lock = threading.Lock()
        self.cache = {}
        self._loc = {}
        self._donors = None
        self._weapons = None
        self.drafts = {}

    # -- helpers --

    def cached(self, key, make):
        with self.lock:
            if key not in self.cache:
                self.cache[key] = make()
            return self.cache[key]

    def localization(self, lang):
        if lang not in self._loc:
            path = f"resource/csgo_{lang}.txt"
            if path not in self.game.entries:
                path = "resource/csgo_english.txt"
            raw = msm.read_file(self.game.vpk, self.game.entries[path], self.game.dir_data, self.game.data_start)
            self._loc[lang] = load_localization(raw)
        return self._loc[lang]

    @property
    def mod(self):
        return msm.Mod(self.data, MOD_DIR)

    @property
    def weapons(self):
        if self._weapons is None:
            path = os.path.join(self.mod.dir, "weapons.json")
            self._weapons = json.load(open(path, encoding="utf-8")) if os.path.exists(path) else {}
        return self._weapons

    def save_manifest(self):
        os.makedirs(self.mod.dir, exist_ok=True)
        with open(os.path.join(self.mod.dir, "weapons.json"), "w", encoding="utf-8", newline="\n") as f:
            json.dump(self.weapons, f, ensure_ascii=False, indent=1)

    # -- weapons.vdata_c --

    def script(self):
        """(Resource, decoded entries) of scripts\\weapons.vdata_c, freshly read so edits don't pile up."""
        res = s2.Resource.parse(self.game.read(WEAPONS_SCRIPT))
        return res, s2.KV3(res.block("DATA")).decode()

    def entries(self):
        return self.cached("entries", lambda: self.script()[1])

    def donors(self):
        if self._donors is None:
            items = self.game.items_game.get("items", {})
            by_name = {i.get("name"): i for i in items.values() if isinstance(i, dict)}
            found = {}
            for key, entry in self.entries().items():
                if not isinstance(entry, dict) or not str(entry.get("_class", "")).startswith("weapon_"):
                    continue
                if key.startswith(("melee", "default")) or not entry.get("m_szWorldModel") \
                        or not entry.get("m_szAnimSkeleton"):
                    continue
                item = by_name.get(key)
                if item is None:
                    continue  # weapon_knifegg, weapon_knife_twinblade: an entry but no item of the game
                if entry["m_szWorldModel"] + "_c" not in self.game.entries:
                    continue
                try:
                    donor = Donor(self.game, key, entry, item)
                    donor.model_info(self.game)  # a model our reader can't open isn't a usable base
                    donor.category = self._category(donor)
                except (ValueError, KeyError, IndexError):
                    continue
                found[key] = donor
            self._donors = found
        return self._donors

    def _category(self, donor):
        """rifle / smg / secondary / melee / grenade / c4 / equipment, for the page's grouping."""
        return str(self.game.resolved(donor.item, "flexible_loadout_category") or "equipment")

    def donor(self, key):
        if key not in self.donors():
            raise KeyError(f"no animation base '{key}'")
        return self.donors()[key]

    def donor_color(self, donor):
        return self.cached(("color", donor.key), lambda: self._donor_color(donor))

    def _donor_color(self, donor):
        material = donor.model_info(self.game).material
        kv = s2.KV3(s2.Resource.parse(self.game.read(material + "_c")).block("DATA")).decode()
        params = {t["m_name"]: t["m_pValue"] for t in kv.get("m_textureParams", [])}
        if "g_tColor" not in params:
            raise ValueError(f"{material}: no color texture")
        return self.game.texture(params["g_tColor"]).image(0)

    # -- projection onto the sides of a gun --

    def donor_weapon(self, donor):
        """The base as make_skin_mod's Weapon: its composite inputs (the position map, the color a
        picture is laid over) and its inventory icon."""
        return self.cached(("weapon", donor.key), lambda: self._donor_weapon(donor))

    def _donor_weapon(self, donor):
        weapon = self.game.weapons().get(donor.name[len("weapon_"):])
        if weapon is None:
            raise ValueError(f"{donor.name} has no paint layout: a picture can't be projected on it")
        return weapon

    def supports_side(self, donor):
        try:
            self.donor_weapon(donor).image("g_tPosition", 0)
            return True
        except (ValueError, KeyError, OSError):
            return False

    def side_texture(self, donor, picture, size=1024, fit="contain"):
        """The picture laid on both sides of the base weapon over its own colors, as the texture the
        model's uv layout expects. A gun's layout is dozens of islands, so a whole picture drawn
        straight on it comes out as noise; this goes through the base's position map instead."""
        weapon = self.donor_weapon(donor)
        frame = self.cached(("frame", donor.key), lambda: self._frame(donor, weapon))
        base = weapon.image("g_tColor", size)
        args = types.SimpleNamespace(mirror=True, fit=fit, zoom=1.0, offset=(0.0, 0.0))
        rgb = msm.side_texture(frame, base, picture, args)
        alpha = np.full(rgb.shape[:2], 255, np.uint8)
        return np.dstack([rgb, alpha])

    def _frame(self, donor, weapon):
        pos = weapon.image("g_tPosition", 0)
        icon = weapon.base_icon()
        return msm.Frame(pos, icon.image(0) if icon else None, weapon.knife)

    def base_icon(self, donor):
        path = msm.ICON_BASE.format(weapon=donor.name)
        return self.game.texture(path).image(0) if path in self.game.entries else None

    # -- page data --

    def info(self, lang):
        loc = self.localization(lang)
        donors = [d.summary(self.game, loc) for d in self.donors().values()]
        donors.sort(key=lambda d: d["title"].lower())
        return {"donors": donors, "weapons": self.list_weapons(), "rarities": RARITIES,
                "modDir": self.mod.dir, "cs2Running": mmm.cs2_running(),
                "iconSize": [msm.ICON_W, msm.ICON_H]}

    def list_weapons(self):
        return [{"slug": slug, "name": w["name"], "weaponName": w["weaponName"], "donor": w["donor"],
                 "defIndex": w["defIndex"], "rarity": w["rarity"], "files": len(w.get("files", []))}
                for slug, w in sorted(self.weapons.items(), key=lambda kv: kv[1]["defIndex"])]

    # -- drafts --

    def new_draft(self, body):
        """A draft of the page: its animation base, an optional uploaded model and texture. An
        existing weapon is loaded back from its sources, so it can be rebuilt."""
        donor_key = body.get("donor")
        record = None
        model = None
        texture = None
        if body.get("weapon"):
            record = self.weapons.get(str(body["weapon"]))
            if record is None:
                raise KeyError(f"no weapon '{body['weapon']}'")
            donor_key = record["donor"]
            path = os.path.join(self.mod.dir, "sources", record["slug"] + ".vmdl_c")
            if os.path.exists(path):
                model = ModelInfo(open(path, "rb").read(), path)
            tex = self.color_source(record["slug"])
            texture = np.asarray(Image.open(tex).convert("RGBA")) if tex else None
        donor = self.donor(donor_key)
        with self.lock:
            while len(self.drafts) >= 8:  # the page keeps one draft; old ones would hold models forever
                self.drafts.pop(next(iter(self.drafts)))
            draft = {"id": uuid.uuid4().hex, "donor": donor.key, "model": model,
                     "model_blob": model.blob if model else None, "texture": texture, "record": record,
                     "icon": None, "source": None, "importSize": self.import_size,
                     "projection": "uv", "fit": "contain"}
            self.drafts[draft["id"]] = draft
        return self.draft_info(draft)

    def update_draft(self, body):
        draft = self.draft(body.get("id"))
        donor = self.donor(draft["donor"])
        if body.get("donor"):
            donor = self.donor(str(body["donor"]))
            draft["donor"] = donor.key
        if body.get("importSize") is not None:
            draft["importSize"] = _clamp(body.get("importSize"), 1.0, 80.0, self.import_size)
        if body.get("model") is not None:
            if body["model"] == "":
                draft["model"] = draft["model_blob"] = draft["source"] = None
            else:
                raw = _decode(body["model"])
                name = str(body.get("modelName", ""))
                info, texture, imported = self.import_model(name, raw, donor, draft.get("importSize"))
                draft["source"] = {"name": name, "raw": raw} if imported else None
                draft["model"] = info
                draft["model_blob"] = info.blob
                if texture is not None and draft["texture"] is None:
                    draft["texture"] = texture  # a glTF with its base colour picture
        elif draft["source"] and (body.get("donor") or body.get("importSize") is not None):
            # a converted model follows whichever base and length is picked: bake it again
            info, _, _ = self.import_model(draft["source"]["name"], draft["source"]["raw"], donor,
                                           draft.get("importSize"))
            draft["model"] = info
            draft["model_blob"] = info.blob
        if body.get("texture") is not None:
            if body["texture"] == "":
                draft["texture"] = None
            else:
                img = Image.open(io.BytesIO(_decode(body["texture"])))
                img.load()
                draft["texture"] = np.asarray(img.convert("RGBA"))
        if body.get("projection") is not None:
            draft["projection"] = self._projection(str(body["projection"]), draft)
        if body.get("fit") is not None:
            draft["fit"] = str(body["fit"]) if str(body["fit"]) in ("contain", "cover", "stretch") else "contain"
        draft["icon"] = None
        return self.draft_info(draft)

    def _projection(self, name, draft):
        """'uv' (the picture is the texture, as it is) or 'side' (the picture goes on both sides of
        the weapon through the base's position map, for a weapon whose uv layout is a gun's)."""
        if name not in ("uv", "side"):
            raise ValueError("bad texture mode")
        if name == "side" and not self.supports_side(self.donor(draft["donor"])):
            raise ValueError("this base has no paint layout a picture can be projected on")
        return name

    def import_model(self, name, raw, donor, size=None):
        """An uploaded model as ModelInfo, and a flag: True when it was converted from .obj / .glb /
        .gltf (and so can be baked on any base), plus the texture the file came with (or None). A
        .vmdl_c is taken as it is: it has to be built on the base's own skeleton."""
        lower = name.lower()
        if lower.endswith((".obj", ".glb", ".gltf")):
            info, picture = self._convert_file(name, raw, donor, size)
            return info, picture, True
        if lower.endswith((".vmdl_c", ".vmdl")) or not lower:
            try:
                return ModelInfo(raw), None, False
            except ValueError:
                if not lower:
                    raise ValueError("this file isn't a model the editor can read: give a .vmdl_c, .obj, .glb or .gltf")
                raise
        raise ValueError("give a .vmdl_c, .obj, .glb or .gltf model")

    def _convert_file(self, name, raw, donor, size=None):
        import tempfile
        folder = tempfile.mkdtemp(prefix="cs2gc_model_")
        path = os.path.join(folder, "model" + os.path.splitext(name.lower())[1])
        with open(path, "wb") as f:
            f.write(raw)
        try:
            mesh, texture = wm.read_mesh_file(path, log=lambda *a: None)
        finally:
            for entry in os.listdir(folder):
                try:
                    os.remove(os.path.join(folder, entry))
                except OSError:
                    pass
            try:
                os.rmdir(folder)
            except OSError:
                pass
        picture = None
        if isinstance(texture, str) and texture.startswith("data:"):
            picture = _decode(texture)
        elif isinstance(texture, str) and os.path.exists(texture):
            with open(texture, "rb") as f:
                picture = f.read()
        if picture:
            img = Image.open(io.BytesIO(picture))
            img.load()
            picture = np.asarray(img.convert("RGBA"))
        return self.convert(mesh, donor, size), picture

    def convert(self, mesh, donor, size=None):
        """An imported Mesh on the donor's skeleton, as the compiled model the draft and the mod use."""
        mesh = wm.fit(mesh, size or self.import_size, True, log=lambda *a: None)
        template = donor.model_info(self.game).blob
        used = wm.template_bones(template)
        blob = wm.build(mesh, template, used[0] if used else 0, None, log=lambda *a: None)
        return ModelInfo(blob)

    def draft(self, draft_id):
        if str(draft_id) not in self.drafts:
            raise KeyError("the draft expired: start again")
        return self.drafts[str(draft_id)]

    def draft_info(self, draft):
        donor = self.donor(draft["donor"])
        if draft["model"] is None:
            # without an uploaded model the mesh follows the base, so any base can be picked
            bones = donor.model_info(self.game).bones
            compatible = list(self.donors())
        elif draft.get("source") is not None:
            # a model converted from obj / glb follows whichever base it is baked on
            bones = donor.model_info(self.game).bones
            compatible = list(self.donors())
        else:
            bones = draft["model"].bones
            compatible = [k for k, d in self.donors().items() if d.model_info(self.game).bones == bones]
        return {"id": draft["id"], "donor": draft["donor"], "bones": bones, "compatible": compatible,
                "hasModel": draft["model"] is not None, "hasTexture": draft["texture"] is not None,
                "imported": draft.get("source") is not None, "importSize": draft.get("importSize"),
                "projection": draft.get("projection", "uv"), "fit": draft.get("fit", "contain"),
                "sideSupported": self.supports_side(donor), "category": donor.category,
                "record": draft["record"]}

    def draft_model(self, draft):
        return draft["model"] or self.donor(draft["donor"]).model_info(self.game)

    def draft_texture(self, draft):
        return draft["texture"] if draft["texture"] is not None else self.donor_color(self.donor(draft["donor"]))

    def draft_mesh(self, draft):
        return self.draft_model(draft).mesh_bytes()

    def draft_color_png(self, draft):
        out = io.BytesIO()
        Image.fromarray(self.draft_texture(draft), "RGBA").save(out, "PNG")
        return out.getvalue()

    def draft_icon(self, draft):
        if draft["icon"] is None:
            donor = self.donor(draft["donor"])
            draft["icon"] = self.draft_model(draft).drawn(self.draft_texture(draft), self.base_icon(donor))
        out = io.BytesIO()
        Image.fromarray(draft["icon"], "RGBA").save(out, "PNG")
        return out.getvalue()

    # -- build --

    def build(self, body):
        draft = self.draft(body.get("draft"))
        name = str(body.get("name", "")).strip()
        if not name:
            raise ValueError("the weapon needs a name")
        slug = str(body.get("slug", "")).strip().lower() or msm.slug(name)
        if not re.fullmatch(r"[a-z0-9_]{1,40}", slug):
            raise ValueError("the internal name is 1-40 of a-z, 0-9 and _")
        if slug in self.donors():
            raise ValueError("that internal name is a weapon of the game")
        donor = self.donor(draft["donor"])
        model = self.draft_model(draft)
        if draft.get("source") is None and model.bones != donor.model_info(self.game).bones:
            raise ValueError("the model's bones aren't the animation base's: pick a compatible base")
        rarity = str(body.get("rarity", "ancient"))
        if rarity not in RARITIES:
            raise ValueError("bad rarity")
        texture = self.draft_texture(draft)
        if draft.get("projection") == "side":
            # a gun's uv layout is islands: a whole picture drawn on it is noise, so it goes through
            # the base's position map instead
            texture = self.side_texture(donor, texture, int(body.get("size", 2048)), draft.get("fit", "contain"))
        stats = self.stats(body, donor)
        log = []
        with self.lock:
            record = self.save_weapon(slug, name, str(body.get("description", "")), donor, rarity, stats, model,
                                      texture, body, log)
        return {"slug": slug, "weaponName": record["weaponName"], "log": log, "weapons": self.list_weapons()}

    def stats(self, body, donor):
        base = donor.summary(self.game)
        return {"damage": int(_clamp(body.get("damage"), 1, 200, base["damage"])),
                "price": int(_clamp(body.get("price"), 0, 16000, base["price"])),
                "killAward": int(_clamp(body.get("killAward"), 0, 10000, base["killAward"])),
                "headshot": _clamp(body.get("headshot"), 0.0, 16.0, base["headshot"]),
                "range": _clamp(body.get("range"), 0.0, 8192.0, base["range"]),
                "cycles": [_clamp(body.get("cycleLight"), 0.01, 10.0, base["cycles"][0]),
                           _clamp(body.get("cycleHeavy"), 0.01, 10.0, base["cycles"][1])]}

    def save_weapon(self, slug, name, description, donor, rarity, stats, model, texture, body, log):
        old = self.weapons.get(slug)
        stock_slot = body.get("stockSlot") or (old and old.get("stockSlot"))
        # knives keep the game's own item name (weapon_knife_<slug>); other weapons get weapon_<slug>.
        # The name is what items_game and the weapons script key the entry by, so it must match.
        if stock_slot:
            weapon_name = donor.key
        elif donor.category == "melee":
            weapon_name = "weapon_knife_" + slug[len("knife_"):] if slug.startswith("knife_") else "weapon_knife_" + slug
        else:
            weapon_name = "weapon_" + slug
        folder = "weapons/models/custom/" + slug
        model_path = f"{folder}/{weapon_name}.vmdl"
        color_path = f"{folder}/materials/{slug}_color.vtex"
        material_path = f"{folder}/materials/{slug}.vmat"
        non_firing = bool(body.get("nonFiring") or (old and old.get("nonFiring")))
        used = {int(k) for k in self.game.items_game.get("items", {}) if k.isdigit()}
        used |= _other_defs(self.data, self.mod.dir) | {w["defIndex"] for s, w in self.weapons.items() if s != slug}
        def_index = stock_slot or (old["defIndex"] if old else next(i for i in range(FIRST_DEF, 65535) if i not in used))
        files = []

        self.write(model_path + "_c", model.with_material(material_path, model_path))
        files.append(model_path + "_c")

        size = int(body.get("size", 2048))
        if size not in (512, 1024, 2048, 4096):
            raise ValueError("bad texture size")
        rgba = np.asarray(Image.fromarray(texture, "RGBA").resize((size, size), Image.LANCZOS))
        donor_material = donor.model_info(self.game).material
        kv = s2.KV3(s2.Resource.parse(self.game.read(donor_material + "_c")).block("DATA")).decode()
        params = {t["m_name"]: t["m_pValue"] for t in kv.get("m_textureParams", [])}
        template_red2 = s2.Resource.parse(self.game.read(params["g_tColor"] + "_c")).block("RED2")
        self.write(color_path + "_c", mi.encode_color(rgba, template_red2))
        files.append(color_path + "_c")
        self.write(material_path + "_c", mi.replacement_material(self.game, donor_material, color_path))
        files.append(material_path + "_c")

        icon = model.drawn(rgba) if non_firing else self.icon_for(model, rgba, donor)
        self.write(ICON_PATH.format(name=weapon_name) + ".vtex_c", msm.encode_icon(icon, None))
        files.append(ICON_PATH.format(name=weapon_name) + ".vtex_c")

        # the HUD slot silhouette: a compiled SVG, made from the model. Without it a match shows the
        # weapon's name but no outline in the equipment slot.
        hud = self.hud_icon(model, donor, weapon_name)
        if hud:
            files.extend(hud)

        # sources for a rebuild
        os.makedirs(os.path.join(self.mod.dir, "sources"), exist_ok=True)
        with open(os.path.join(self.mod.dir, "sources", slug + ".vmdl_c"), "wb") as f:
            f.write(model.blob)
        Image.fromarray(rgba, "RGBA").save(self.color_source(slug, must_exist=False))
        os.makedirs(os.path.join(self.mod.dir, "thumbnails"), exist_ok=True)
        Image.fromarray(icon, "RGBA").save(os.path.join(self.mod.dir, "thumbnails", slug + ".png"))

        record = {"slug": slug, "name": name, "description": description, "weaponName": weapon_name,
                  "donor": donor.key, "defIndex": def_index, "rarity": rarity, "stats": stats,
                  "model": model_path, "material": material_path, "texture": color_path,
                  "files": sorted(files), "icon": ICON_PATH.format(name=weapon_name)}
        if non_firing:
            record["nonFiring"] = True
        if stock_slot:
            record["stockSlot"] = stock_slot
        self.weapons[slug] = record
        self.save_manifest()
        self.write_weapons_script()
        self.write_items()
        log.append(f"wrote {self.mod.dir}")

        if old:
            shared = {path for key, weapon in self.weapons.items() if key != slug for path in weapon.get("files", [])}
            for path in old.get("files", []):
                if path not in files and path not in shared:
                    self.remove_file(path)
        if body.get("addItem") and not stock_slot:
            if mmm.cs2_running():
                log.append("the game is running: inventory.txt not touched (close the game and build again)")
            else:
                inventory = os.path.join(self.data, "inventory.txt")
                if not os.path.exists(inventory):
                    log.append("no inventory.txt in the data folder yet: start the game once, then build again to add the item")
                elif def_index in _inventory_defs(inventory):
                    log.append(f"inventory already has item {def_index}")
                else:
                    new_id = mmm.add_inventory_item(inventory, def_index, 3, RARITY_VALUE[rarity], [],
                                                     ".before_weapon_mod")
                    log.append(f"added {weapon_name} as item {new_id} (backup: inventory.txt.before_weapon_mod)")
        log.append(f"{weapon_name}: item {def_index}, animation base {donor.key}, {len(files)} files")
        return record

    def icon_for(self, model, rgba, donor):
        return model.drawn(rgba, self.base_icon(donor))

    def hud_icon(self, model, donor, weapon_name):
        """The equip-slot silhouette (a .vsvg_c) built from the model.

        Two different files hang on this, and the game picks them by two different rules:
        - `icons/equipment/<short>.vsvg` for the kill feed and the item panels: the short name of the
          weapon (`weapon_knife_x` -> `knife_x`, like `knife_karambit`);
        - `icons/equipment/melee.vsvg` is what the loadout screen draws for the melee slot no matter
          which knife is in it (`GetDefName` returns the slot name for melee), so a knife with its own
          picture still shows that one there. Only a real knife of the game overrides it, by name.
        Both are written: the named one where the game looks the weapon up, and `melee` as well so the
        loadout slot shows our shape instead of an empty one."""
        short = weapon_name[len("weapon_"):]
        written = []
        targets = [
            (HUD_ICON.format(short=short),
             (HUD_ICON.format(short=short), HUD_ICON.format(short=donor.name[len("weapon_"):]),
              HUD_ICON.format(short="knife"), HUD_ICON.format(short="melee")))
        ]
        if donor.category == "melee":
            targets.append((HUD_ICON.format(short="melee"),
                            (HUD_ICON.format(short="melee"), HUD_ICON.format(short="knife"))))
        for target, sources in targets:
            template_path = next((name + ".vsvg_c" for name in sources if name + ".vsvg_c" in self.game.entries), None)
            if template_path is None:
                continue
            template = self.game.read(template_path)
            # the template's own canvas, so each file keeps the proportions the game gives it
            width, height = _svg_canvas(s2.Resource.parse(template).block("DATA"))
            svg = hud_silhouette(model, width, height, fill="white")
            if svg is None:
                continue
            path = target + ".vsvg_c"
            self.write(path, build_vsvg(template, svg))
            written.append(path)
        return written

    def write_weapons_script(self):
        """scripts\\weapons.vdata_c with one copy of each base's entry per custom weapon: a single
        file for all of them (the game reads one), its DATA rewritten and the RERL/FLCI kept."""
        res = s2.Resource.parse(self.game.read(WEAPONS_SCRIPT))
        kv = s2.KV3(res.block("DATA"))
        root = kv.nodes()
        for weapon in sorted(self.weapons.values(), key=lambda w: (bool(w.get("stockSlot")), w["defIndex"])):
            donor = self.donor(weapon["donor"])
            base = root.get(donor.key)
            entry = base if weapon.get("stockSlot") else _deep_copy(base)
            if entry is None:
                raise ValueError(f"the game's weapons script has no entry {donor.key}")
            if not weapon.get("stockSlot"):
                self.fill_entry(entry, weapon["weaponName"], weapon["model"], donor, weapon["stats"])
            if weapon.get("nonFiring"):
                for key in ("m_nDamage", "m_iMaxClip1", "m_iMaxClip2", "m_iDefaultClip1", "m_iDefaultClip2",
                            "m_nPrimaryReserveAmmoMax", "m_nSecondaryReserveAmmoMax"):
                    node = entry.get(key)
                    if node is not None:
                        node.set(0)
                if weapon.get("stockSlot") and donor.key == "weapon_taser":
                    shoot_sounds = entry.get("m_aShootSounds")
                    nearly_empty = shoot_sounds.get("WEAPON_SOUND_NEARLYEMPTY") if shoot_sounds else None
                    if nearly_empty is not None:
                        nearly_empty.set("Weapon_Taser.ChargeNotReady_Empty")
            if not weapon.get("stockSlot"):
                root.v.append((weapon["weaponName"], None, entry))
        res.set_block("DATA", kv.encode(root))
        blob = res.build()
        # read it back: a wrong KV3 would make the client drop the whole weapons script
        back = s2.KV3(s2.Resource.parse(blob).block("DATA")).decode()
        for weapon in self.weapons.values():
            if back.get(weapon["weaponName"], {}).get("m_szName") != weapon["weaponName"]:
                raise ValueError("the patched weapons.vdata_c didn't come out right")
        self.write(WEAPONS_SCRIPT, blob)

    def fill_entry(self, entry, weapon_name, model, donor, stats):
        entry.get("m_szName").set(weapon_name)
        entry.get("m_szWorldModel").set(model)
        entry.get("m_szAnimSkeleton").set(donor.skeleton)
        entry.get("m_nDamage").set(int(round(stats["damage"])))
        for key, value in (("m_nPrice", int(stats["price"])), ("m_nKillAward", int(stats["killAward"])),
                           ("m_flHeadshotMultiplier", float(stats["headshot"])), ("m_flRange", float(stats["range"]))):
            node = entry.get(key)
            if node is not None:
                node.set(value)
        cycles = entry.get("m_flCycleTime")
        if cycles is not None:
            value = float(stats["cycles"][0])
            if isinstance(cycles.v, list):  # a knife: (light, heavy)
                for i, item in enumerate(stats["cycles"]):
                    if i < len(cycles.v):
                        cycles.v[i].set(float(item))
            else:
                cycles.set(value)

    def write_items(self):
        """items_game.txt and localization.txt, rebuilt from weapons.json."""
        with open(os.path.join(self.mod.dir, "items_game.txt"), "w", encoding="utf-8", newline="\n") as f:
            f.write("// made by tools\\weapon_editor.py from weapons.json (edits here get overwritten)\n")
            f.write('"items_game"\n{\n\t"items"\n\t{\n')
            for slug, w in sorted(self.weapons.items(), key=lambda kv: kv[1]["defIndex"]):
                if w.get("stockSlot"):
                    continue
                donor = self.donor(w["donor"])
                # the base's own teams: an AK is terrorist-only in the game, and declaring both would
                # give CTs a weapon the client has no loadout slot for
                users = ({"terrorists": "1", "counter-terrorists": "1"}
                         if donor.category == "melee"
                         else self.game.resolved(donor.item, "used_by_classes"))
                if not isinstance(users, dict) or not users:
                    users = {"terrorists": "1", "counter-terrorists": "1"}
                # a knife is the game's unusual melee item; any other weapon copies the base's prefab
                # (so its class, type name, loadout slot and sounds are the base's)
                prefab = "melee_unusual" if donor.category == "melee" else donor.item.get("prefab", "")
                # the loadout fields the client needs to put the weapon into a slot: every gun of the
                # game carries them, and without them the item shows up but can't be equipped or
                # inspected (the base's values, so our weapon takes the base's slot: an AK still goes
                # to rifle1, a pistol to its secondary slot)
                loadout = []
                for field in ("item_class", "baseitem", "item_gear_slot", "item_gear_slot_position",
                              "inv_group_equipment", "flexible_loadout_category", "flexible_loadout_group",
                              "flexible_loadout_slot", "flexible_loadout_default", "item_shares_equip_slot"):
                    value = self.game.resolved(donor.item, field)
                    if value is not None and not isinstance(value, dict):
                        loadout.append(f'\t\t\t"{field}"\t\t"{value}"\n')
                # the camera the client uses for the inspect scene, also from the base
                camera = self.game.resolved(donor.item, "inventory_image_data")
                if isinstance(camera, dict) and camera:
                    loadout.append('\t\t\t"inventory_image_data"\n\t\t\t{\n'
                                   + _kv_block(camera, 4) + "\t\t\t}\n")
                f.write(f'\t\t"{w["defIndex"]}"\n\t\t{{\n'
                        f'\t\t\t"name"\t\t"{w["weaponName"]}"\n'
                        + (f'\t\t\t"prefab"\t\t"{prefab}"\n' if prefab else "")
                        + "".join(loadout)
                        + f'\t\t\t"item_name"\t\t"#{_token(w["weaponName"])}"\n'
                        f'\t\t\t"item_description"\t\t"#{_token(w["weaponName"])}_Desc"\n'
                        f'\t\t\t"item_quality"\t\t"normal"\n'
                        f'\t\t\t"item_rarity"\t\t"{w["rarity"]}"\n'
                        f'\t\t\t"image_inventory"\t\t"econ/weapons/base_weapons/{w["weaponName"]}"\n'
                        f'\t\t\t"model_player"\t\t"{w["model"]}"\n'
                        f'\t\t\t"model_world"\t\t"{w["model"]}"\n'
                        f'\t\t\t"used_by_classes"\n\t\t\t{{\n'
                        + "".join(f'\t\t\t\t"{team}"\t\t"{value}"\n' for team, value in users.items())
                        + "\t\t\t}\n\t\t}\n")
            f.write("\t}\n}\n")
        with open(os.path.join(self.mod.dir, "localization.txt"), "w", encoding="utf-8", newline="\n") as f:
            f.write("// made by tools\\weapon_editor.py\n\"lang\"\n{\n\t\"Tokens\"\n\t{\n")
            for slug, w in sorted(self.weapons.items(), key=lambda kv: kv[1]["defIndex"]):
                f.write(f'\t\t"{_token(w["weaponName"])}"\t\t"{mmm.kv_string(w["name"])}"\n')
                f.write(f'\t\t"{_token(w["weaponName"])}_Desc"\t\t"{mmm.kv_string(w["description"])}"\n')
            f.write("\t}\n}\n")
        write_manifest(self.mod.dir, self.mod_name, "custom weapons", 15, replace=False)

    def color_source(self, slug, must_exist=True):
        path = os.path.join(self.mod.dir, "sources", slug + "_color.png")
        return path if (os.path.exists(path) or not must_exist) else None

    def write(self, path, blob):
        out = os.path.join(self.mod.files, *path.split("/"))
        os.makedirs(os.path.dirname(out), exist_ok=True)
        with open(out, "wb") as f:
            f.write(blob)

    def remove_file(self, path):
        full = os.path.join(self.mod.files, *path.split("/"))
        if os.path.exists(full):
            os.remove(full)

    def thumbnail(self, slug):
        path = os.path.join(self.mod.dir, "thumbnails", slug + ".png")
        if not os.path.exists(path):
            raise KeyError(f"no thumbnail for '{slug}'")
        return open(path, "rb").read()

    def remove(self, slug):
        with self.lock:
            if slug not in self.weapons:
                raise KeyError(f"no weapon '{slug}'")
            record = self.weapons[slug]
            for path in record.get("files", []):
                self.remove_file(path)
            # the model folder has no files of its own left, but the empty directories would stay
            folder = os.path.join(self.mod.files, *record["model"].split("/")[:-1])
            if os.path.isdir(folder):
                shutil.rmtree(folder, ignore_errors=True)
            for path in (os.path.join(self.mod.dir, "sources", slug + ".vmdl_c"),
                         self.color_source(slug), os.path.join(self.mod.dir, "thumbnails", slug + ".png")):
                if path and os.path.exists(path):
                    os.remove(path)
            del self.weapons[slug]
            self.save_manifest()
            if self.weapons:
                self.write_weapons_script()
                self.write_items()
            else:
                self.remove_file(WEAPONS_SCRIPT)
                for name in ("items_game.txt", "localization.txt"):
                    path = os.path.join(self.mod.dir, name)
                    if os.path.exists(path):
                        os.remove(path)
            self.cache.pop(("color", slug), None)
            return {"weapons": self.list_weapons()}


def _deep_copy(node):
    """A copy of a KV3 Node tree, so set() on it doesn't touch the game's own entry."""
    children = None
    if isinstance(node.v, list):
        children = ([(key, idx, _deep_copy(child)) for key, idx, child in node.v]
                    if node.t == s2.T_OBJECT else [_deep_copy(child) for child in node.v])
    return s2.Node(node.t, children if children is not None else node.v, node.flag, node.sub, node.idx)


def _token(weapon_name):
    return "Weapon_" + weapon_name[len("weapon_"):]


def _kv_block(value, indent):
    """A nested KeyValues block from a plain dict of strings, tabbed to `indent`."""
    pad = "\t" * indent
    out = []
    for key, item in value.items():
        if isinstance(item, dict):
            out.append(f'{pad}"{key}"\n{pad}{{\n' + _kv_block(item, indent + 1) + f"{pad}}}\n")
        else:
            out.append(f'{pad}"{key}"\t\t"{item}"\n')
    return "".join(out)


def _decode(value):
    if not isinstance(value, str):
        raise ValueError("bad file")
    if value.startswith("data:"):
        value = value.split(",", 1)[1] if "," in value else ""
    try:
        return base64.b64decode(value, validate=False)
    except Exception as e:
        raise ValueError(f"bad file: {e}")


def _clamp(value, low, high, default):
    try:
        return min(high, max(low, float(value)))
    except (TypeError, ValueError):
        return default


def _other_defs(data, own_dir):
    defs = set()
    mods = os.path.join(data, "mods")
    if not os.path.isdir(mods):
        return defs
    for name in os.listdir(mods):
        path = os.path.join(mods, name, "items_game.txt")
        if os.path.join(mods, name) == own_dir or not os.path.exists(path):
            continue
        try:
            tree = msm.to_dict(msm.parse_kv(open(path, encoding="utf-8", errors="replace").read())).get("items_game", {})
        except Exception:
            continue
        defs |= {int(k) for k in tree.get("items", {}) if k.isdigit()}
    return defs


def _inventory_defs(path):
    if not os.path.exists(path):
        return set()
    return {int(v) for v in re.findall(r'"def_index"\s+"(\d+)"', open(path, encoding="utf-8", errors="replace").read())}


# ------------------------------------------------------------------------ http

def serve(editor, port, open_browser, managed=False):
    page_path = os.path.join(HERE, "weapon_editor.html")
    text_path = os.path.join(HERE, "weapon_editor_text.js")

    class Handler(http.server.BaseHTTPRequestHandler):
        def send(self, code, body, content_type):
            self.send_response(code)
            self.send_header("Content-Type", content_type)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)

        def send_json(self, obj, code=200):
            self.send(code, json.dumps(obj, ensure_ascii=False).encode("utf-8"), "application/json; charset=utf-8")

        def fail(self, e):
            print(f"error: {e}")
            self.send_json({"error": str(e)}, 400)

        def body(self):
            return json.loads(self.rfile.read(int(self.headers.get("Content-Length", 0))) or b"{}")

        def do_GET(self):
            url = urllib.parse.urlparse(self.path)
            query = urllib.parse.parse_qs(url.query)
            parts = [urllib.parse.unquote(p) for p in url.path.strip("/").split("/")]
            try:
                if url.path == "/":
                    self.send(200, open(page_path, "rb").read(), "text/html; charset=utf-8")
                elif url.path == "/text.js":
                    self.send(200, open(text_path, "rb").read(), "text/javascript; charset=utf-8")
                elif url.path == "/api/info":
                    self.send_json(editor.info(query.get("lang", ["russian"])[0]))
                elif parts[:2] == ["api", "draft"] and len(parts) == 4:
                    draft = editor.draft(parts[2])
                    if parts[3] == "mesh":
                        self.send(200, editor.draft_mesh(draft), "application/octet-stream")
                    elif parts[3] == "texture":
                        self.send(200, editor.draft_color_png(draft), "image/png")
                    elif parts[3] == "icon":
                        self.send(200, editor.draft_icon(draft), "image/png")
                    else:
                        self.send(404, b"not found", "text/plain")
                elif parts[:2] == ["api", "weapon"] and len(parts) == 4 and parts[3] == "icon":
                    self.send(200, editor.thumbnail(parts[2]), "image/png")
                else:
                    self.send(404, b"not found", "text/plain")
            except (KeyError, ValueError, OSError) as e:
                self.fail(e)

        def do_POST(self):
            origin = self.headers.get("Origin")
            if origin and urllib.parse.urlparse(origin).hostname not in ("127.0.0.1", "localhost"):
                self.send(403, b"forbidden", "text/plain")
                return
            parts = [urllib.parse.unquote(p) for p in urllib.parse.urlparse(self.path).path.strip("/").split("/")]
            try:
                data = self.body()
                if self.path == "/api/draft":
                    self.send_json(editor.new_draft(data))
                elif parts[:2] == ["api", "draft"] and len(parts) == 3:
                    data["id"] = parts[2]
                    self.send_json(editor.update_draft(data))
                elif self.path == "/api/build":
                    result = editor.build(data)
                    print("\n".join(result["log"]))
                    self.send_json(result)
                elif self.path == "/api/remove":
                    self.send_json(editor.remove(data["slug"]))
                else:
                    self.send(404, b"not found", "text/plain")
            except (KeyError, ValueError, OSError, SystemExit) as e:
                self.fail(e)

        def log_message(self, *a):
            pass

    try:
        server = http.server.ThreadingHTTPServer(("127.0.0.1", port), Handler)
    except OSError:
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        print(f"port {port} is taken (another weapon_editor.py still running?)")
    if managed:
        import gui_tools
        return gui_tools.serve(server)
    url = f"http://127.0.0.1:{server.server_address[1]}/"
    print(f"weapon editor: {url} (Ctrl+C to stop)")
    if open_browser:
        webbrowser.open(url)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass


def make_data(path):
    return msm.make_data(path)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--cs2", help="CS2 folder (found through Steam when not given)")
    ap.add_argument("--data", default=os.path.join(REPO, "release", "cs2_gc"), help="cs2_gc data folder")
    ap.add_argument("--mod-name", default="Custom weapons", help="mod name in mod.json (for a new mod)")
    ap.add_argument("--port", type=int, default=13003)
    ap.add_argument("--no-browser", action="store_true", help="don't open the page")
    ap.add_argument("--managed", action="store_true", help=argparse.SUPPRESS)
    args = ap.parse_args()
    cs2 = args.cs2 or find_cs2()
    if not cs2:
        sys.exit("CS2 not found through Steam: give --cs2 <CS2 folder>")
    if not os.path.isdir(args.data):
        print(f"no {args.data} yet, making it: the weapons go into mods\\{MOD_DIR} there")
    args.data = make_data(args.data)
    print(f"CS2: {cs2}\ndata: {args.data}")
    serve(WeaponEditor(msm.Game(cs2), args.data, args.mod_name), args.port, not args.no_browser, args.managed)


if __name__ == "__main__":
    main()
