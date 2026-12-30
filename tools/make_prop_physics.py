"""Give the prop_menu models working physics: fix the crates and replace static-only collision.

    python tools\\make_prop_physics.py --cs2 "C:\\Program Files (x86)\\Steam\\steamapps\\common\\Counter-Strike Global Offensive"

Two kinds of prop_menu models don't get a physics body from prop_physics_multiplayer:

  * the crates (csgo_drop_crate_armsdeal1, csgo_drop_crate_community_33, cs2_drop_crate_01) have no
    PHYS block at all. They get the single box hull of models/ar_baggage/baggage_luggage/
    csgo_drop_crate transplanted: a PHYS block is inserted before CTRL and
    CTRL.embedded_physics { phys_data_block: N } added. The donor crate mesh is rotated 90
    degrees around Z in these models (root bone quaternion (0, 0, .7071, .7071)), so m_bindPose is
    set to the model's own root bone transform; the skeleton root bone crate_root is renamed to
    case (DATA and the AGRP decode key), the name of the donor's physics bone;

  * ten props only have static mesh physics (part flags 2, a single triangle mesh shape) and don't
    get a collider: the steel/plastic barrels, the plastic crate, the cardboard box, the school
    chair, the patio and cache tables, the winebar standing table, the retro computer and monitor.
    Their PHYS block is replaced with the hull/capsule/sphere PHYS block of a same-shape, same-size
    model that has dynamic physics (flags 0): see STATIC_DONORS.

Any player collision exclusions on the resulting hulls are removed for the prop menu. This also
fixes the stock extinguisher, which has its own dynamic hulls but excludes players.

The patched .vmdl_c files land in <mod>\\files\\... (default mod examples\\mods\\prop_menu).
CSForge packs a mod's files\\ folder in front of the game's VPK, so the game loads these models
instead of its own. The game files are not changed.
"""
import argparse
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import source2 as s2  # noqa: E402
from vpk_extract import read_file, read_tree  # noqa: E402

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_MOD = os.path.join(REPO_ROOT, "examples", "mods", "prop_menu")
DONOR = "models/ar_baggage/baggage_luggage/csgo_drop_crate.vmdl_c"
TARGETS = [
    "models/props/crates/csgo_drop_crate_armsdeal1.vmdl_c",
    "models/props/crates/csgo_drop_crate_community_33.vmdl_c",
    "models/props/crates/cs2_drop_crate_01.vmdl_c",
]
# Models whose PHYS is static-only mesh collision (flags 2) -> a model with dynamic physics (flags 0)
# of the same shape and footprint.
STATIC_DONORS = {
    "models/props/containers/barrels/steel_drum_barrel_01a.vmdl_c":
        "models/props/containers/barrels/steel_drum_barrel_01a_lp.vmdl_c",
    "models/de_overpass/construction/plastic_barrel/plastic_barrel_1.vmdl_c":
        "models/props/de_vertigo/barrel_single_tintable_01.vmdl_c",
    "models/de_overpass/junk/plastic_crate/plastic_crate_01.vmdl_c":
        "models/de_overpass/junk/plastic_crate/plastic_crate_02.vmdl_c",
    "models/de_overpass/overpass_cardboard_box/overpass_cardboard_box_01.vmdl_c":
        "models/props/cs_office/box_office_indoor_32.vmdl_c",
    "models/de_overpass/chair/school_chair_1.vmdl_c":
        "models/props_urban/plastic_chair001.vmdl_c",
    "models/cs_italy/seating/patio/italy_patio_table.vmdl_c":
        "models/cs_italy/seating/patio/patio_wood_table_1.vmdl_c",
    "models/de_cache_s2/table_01/ch2_table_01.vmdl_c":
        "models/props_interiors/table_cafeteria.vmdl_c",
    "models/de_inferno/inferno_winebar_interior_01/inferno_winebar_standingtable_01.vmdl_c":
        "models/props/de_inferno/stone_bench.vmdl_c",
    "models/generic/retro_computer_01/retro_computer_01.vmdl_c":
        "models/props/cs_office/cardboard_box01.vmdl_c",
    "models/generic/retro_monitor_01/retro_monitor_01.vmdl_c":
        "models/generic/planter_kit_01/pk01_planter_09.vmdl_c",
}
EXTINGUISHER = "models/generic/fire_extinguisher_01/fire_extinguisher_01.vmdl_c"


def quat_matrix(q):
    """3x3 rotation of an (x, y, z, w) quaternion."""
    x, y, z, w = q
    return [
        [1 - 2 * (y * y + z * z), 2 * (x * y - w * z), 2 * (x * z + w * y)],
        [2 * (x * y + w * z), 1 - 2 * (x * x + z * z), 2 * (y * z - w * x)],
        [2 * (x * z - w * y), 2 * (y * z + w * x), 1 - 2 * (x * x + y * y)],
    ]


def multiply(a, b):
    """4x3 affine product (a after b): rows of 3 rotation values + translation."""
    out = [[0.0] * 4 for _ in range(3)]
    for i in range(3):
        for j in range(3):
            out[i][j] = sum(a[i][k] * b[k][j] for k in range(3))
        out[i][3] = sum(a[i][k] * b[k][3] for k in range(3)) + a[i][3]
    return out


def bone_world(skeleton, index):
    """Model-space transform (3 rows of rotation + translation) of a skeleton bone, in bind pose."""
    parents = skeleton.get("m_nParent", [])
    pos = skeleton.get("m_bonePosParent", [])
    quats = skeleton.get("m_boneRotParent", [])
    scales = skeleton.get("m_boneScaleParent", [])
    rot = quat_matrix(quats[index])
    scale = scales[index] if index < len(scales) else 1.0
    local = [[rot[i][0] * scale, rot[i][1] * scale, rot[i][2] * scale, pos[index][i]] for i in range(3)]
    parent = parents[index] if index < len(parents) else -1
    return local if parent < 0 else multiply(bone_world(skeleton, parent), local)


def find_or_rename_bone(skeleton, phys_bone):
    """Index of the skeleton bone the physics bone binds to. Returns (index, old_name or None):
    renamed when the model calls its root bone something else (crate_root -> case)."""
    names = skeleton.get("m_boneName", [])
    parents = skeleton.get("m_nParent", [])
    index = next((i for i, n in enumerate(names) if n.lower() == phys_bone.lower()), None)
    if index is not None:
        return index, None
    index = next(i for i, p in enumerate(parents) if p == -1)
    return index, names[index]


def phys_with_bind_pose(phys_block, bind_pose):
    """The PHYS block with its m_bindPose matrix replaced. The block has binary blobs (the hull
    geometry), so the doubles stream is patched in place instead of going through KV3.nodes()."""
    kv = s2.KV3(phys_block)
    if kv.version != 4:
        raise ValueError(f"expected a KV3 v4 PHYS block, got v{kv.version}")
    raw = bytearray(kv.buffers[0])
    decoded = kv.decode()
    old = struct.pack("<12d", *decoded["m_bindPose"][0])
    if raw.count(old) != 1:
        raise ValueError("can't find the bind pose doubles in the PHYS block")
    at = raw.index(old)
    raw[at:at + len(old)] = struct.pack("<12d", *bind_pose)
    h = list(kv.h)
    data = bytes(raw)
    if h[0] == 1:
        data = s2.lz4_literals(data)
    h[7], h[8] = len(raw), len(data)
    head = bytes([kv.version]) + s2.KV3_MAGIC + kv.format + struct.pack(f"<{len(h)}I", *h)
    out = head + data + kv.blob_tail
    return out


def ctrl_with_physics(ctrl_block, phys_block_index):
    """CTRL block with embedded_physics { phys_data_block } added."""
    kv = s2.KV3(ctrl_block)
    root = kv.nodes()
    if any(key == "embedded_physics" for key, _, _ in root.v):
        raise ValueError("model already has embedded_physics")
    item = s2.Node(s2.T_OBJECT, [("phys_data_block", None, s2.Node(s2.T_INT32, phys_block_index))])
    root.v.append(("embedded_physics", None, item))
    return kv.encode(root)


def rename_kv_string(block, old, new):
    kv = s2.KV3(block)
    if kv.replace_strings({old: new}):
        return kv.build()
    return None


def patch_model(blob, phys_block, phys_bone):
    res = s2.Resource.parse(blob)
    blocks = list(res.blocks)
    names = [n for n, _ in blocks]
    if "PHYS" in names:
        raise ValueError("model already has a PHYS block")
    data = s2.KV3(res.block("DATA")).decode()
    skeleton = data.get("m_modelSkeleton", {})
    bone, old_name = find_or_rename_bone(skeleton, phys_bone)
    world = bone_world(skeleton, bone)
    bind_pose = [world[0][0], world[0][1], world[0][2], world[0][3],
                 world[1][0], world[1][1], world[1][2], world[1][3],
                 world[2][0], world[2][1], world[2][2], world[2][3]]
    phys = phys_with_bind_pose(phys_block, bind_pose)

    ctrl_i = names.index("CTRL")
    blocks.insert(ctrl_i, ("PHYS", phys))
    blocks[ctrl_i + 1] = ("CTRL", ctrl_with_physics(blocks[ctrl_i + 1][1], ctrl_i))
    if old_name:
        renamed = 0
        for i, (name, block) in enumerate(blocks):
            if name in ("DATA", "AGRP"):
                out = rename_kv_string(block, old_name, phys_bone)
                if out is not None:
                    blocks[i] = (name, out)
                    renamed += 1
        if not renamed:
            raise ValueError(f"couldn't rename bone {old_name} to {phys_bone}")
    res.blocks = blocks
    return res.build(), bind_pose, old_name


def replace_physics(blob, phys):
    """Replace an existing PHYS block while preserving its CTRL index and the other blocks."""
    res = s2.Resource.parse(blob)
    blocks = list(res.blocks)
    names = [n for n, _ in blocks]
    if "PHYS" not in names:
        raise ValueError("model has no PHYS block")
    blocks[names.index("PHYS")] = ("PHYS", phys)
    res.blocks = blocks
    return res.build()


def phys_is_dynamic(phys_block):
    dec = s2.KV3(phys_block).decode()
    part = dec["m_parts"][0]
    shape = part.get("m_rnShape", {})
    kinds = [k for k in ("m_hulls", "m_capsules", "m_spheres") if shape.get(k)]
    return part.get("m_nFlags") == 0 and bool(kinds) and not shape.get("m_meshes") and not dec.get("m_boneNames")


def include_players(phys_block):
    kv = s2.KV3(phys_block)
    rules = kv.decode().get("m_collisionAttributes", [])
    if not any("player" in rule.get("m_InteractExcludeStrings", []) for rule in rules):
        return phys_block
    root = kv.nodes()
    for rule in root.get("m_collisionAttributes").v:
        names = rule.get("m_InteractExcludeStrings").v
        hashes = rule.get("m_InteractExclude").v
        if len(hashes) != len(names):
            raise ValueError("collision exclusion hashes do not match their names")
        remaining = [(name, value) for name, value in zip(names, hashes) if name.v != "player"]
        names[:] = [name for name, _ in remaining]
        hashes[:] = [value for _, value in remaining]
    return kv.encode(root)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--cs2", required=True, help="the game folder (contains game\\csgo\\pak01_dir.vpk)")
    ap.add_argument("--mod", default=DEFAULT_MOD, help="CSForge mod project folder (default examples\\mods\\prop_menu)")
    args = ap.parse_args()

    vpk = os.path.join(args.cs2, "game", "csgo", "pak01_dir.vpk")
    if not os.path.exists(vpk):
        sys.exit(f"no {vpk}")
    dir_data, data_start, entries = read_tree(vpk)

    def read(path):
        return read_file(vpk, entries[path], dir_data, data_start)

    donor_res = s2.Resource.parse(read(DONOR))
    phys_block = donor_res.block("PHYS")
    donor_phys = s2.KV3(phys_block).decode()
    phys_bones = donor_phys.get("m_boneNames") or []
    if len(phys_bones) != 1:
        sys.exit(f"{DONOR} has {len(phys_bones)} physics bones, expected one")
    phys_bone = phys_bones[0]

    for path in TARGETS:
        if path not in entries:
            sys.exit(f"{path} isn't in the game files")
        out_path = os.path.join(args.mod, "files", *path.split("/"))
        blob, bind_pose, old_name = patch_model(read(path), phys_block, phys_bone)

        # verify what the game will read: a valid resource, PHYS referenced, bone bound
        res = s2.Resource.parse(blob)
        names = [n for n, _ in res.blocks]
        ctrl = s2.KV3(res.block("CTRL")).decode()
        if ctrl.get("embedded_physics") != {"phys_data_block": names.index("PHYS")}:
            sys.exit(f"{path}: embedded_physics wasn't written")
        got = s2.KV3(res.block("PHYS")).decode()["m_bindPose"][0]
        if any(abs(a - b) > 1e-4 for a, b in zip(got, bind_pose)):
            sys.exit(f"{path}: bind pose wasn't written")
        skel = s2.KV3(res.block("DATA")).decode().get("m_modelSkeleton", {})
        if not any(n.lower() == phys_bone.lower() for n in skel.get("m_boneName", [])):
            sys.exit(f"{path}: skeleton bone {phys_bone} missing")
        if os.path.exists(out_path):
            os.remove(out_path)
        os.makedirs(os.path.dirname(out_path), exist_ok=True)
        with open(out_path, "wb") as f:
            f.write(blob)
        note = f", bone {old_name} -> {phys_bone}" if old_name else ""
        print(f"{path} -> {out_path} ({len(blob)} bytes, phys block {names.index('PHYS')}, {phys_bone}{note})")

    print("static mesh physics -> dynamic hull physics:")
    for path, donor_path in STATIC_DONORS.items():
        if path not in entries:
            sys.exit(f"{path} isn't in the game files")
        if donor_path not in entries:
            sys.exit(f"{donor_path} isn't in the game files")
        donor_phys = s2.Resource.parse(read(donor_path)).block("PHYS")
        if donor_phys is None or not phys_is_dynamic(donor_phys):
            sys.exit(f"{donor_path} has no dynamic (flags 0, bone-free) physics to donate")
        blob = replace_physics(read(path), include_players(donor_phys))
        res = s2.Resource.parse(blob)
        names = [n for n, _ in res.blocks]
        ctrl = s2.KV3(res.block("CTRL")).decode()
        if ctrl.get("embedded_physics") != {"phys_data_block": names.index("PHYS")}:
            sys.exit(f"{path}: embedded_physics doesn't point at PHYS")
        donor_kinds = [k[2:] for k in ("m_hulls", "m_capsules", "m_spheres")
                       if s2.KV3(res.block("PHYS")).decode()["m_parts"][0]["m_rnShape"].get(k)]
        out_path = os.path.join(args.mod, "files", *path.split("/"))
        os.makedirs(os.path.dirname(out_path), exist_ok=True)
        with open(out_path, "wb") as f:
            f.write(blob)
        print(f"{path} -> {out_path} ({len(blob)} bytes, {donor_kinds} from {donor_path})")

    extinguisher = read(EXTINGUISHER)
    extinguisher_phys = s2.Resource.parse(extinguisher).block("PHYS")
    if not extinguisher_phys or not phys_is_dynamic(extinguisher_phys):
        sys.exit(f"{EXTINGUISHER}: expected the stock dynamic hulls")
    blob = replace_physics(extinguisher, include_players(extinguisher_phys))
    out_path = os.path.join(args.mod, "files", *EXTINGUISHER.split("/"))
    os.makedirs(os.path.dirname(out_path), exist_ok=True)
    with open(out_path, "wb") as f:
        f.write(blob)
    print(f"{EXTINGUISHER} -> {out_path} (stock hulls with player collision)")


if __name__ == "__main__":
    main()
